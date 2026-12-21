#include "renderer.hpp"

#include <string_view>

#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>

#include "re_api.hpp"
#include "ui_capture.hpp"

namespace vam {
namespace {

template <typename T>
void safe_release(T*& p) {
    if (p) {
        p->Release();
        p = nullptr;
    }
}

const char* kShader = R"HLSL(
cbuffer Frame : register(b0) {
    float4 g_vp0;            // view-projection matrix columns (column-major, v' = M * v)
    float4 g_vp1;
    float4 g_vp2;
    float4 g_vp3;
    float4 g_camera_pos;
    float4 g_light_dir;      // xyz: direction towards the light
    float4 g_light;          // x: brightness, y: ambient, z: shade strength, w: 1 = blend under the game's UI layer
    float4 g_screen;         // back buffer w,h, scene depth w,h
    float4 g_flags;          // x: occlusion, y: occlusion margin (m), z: encode sRGB, w: relative depth tolerance
    float4 g_sun;            // rgb: game sun color (luminance 1), w: 1 = light from the game
    float4 g_env;            // x: exposure, y: color saturation kept, z: env texel size u, w: env texel size v
    float4 g_depth_mode;     // x: 1 = compare 1 - z with the game's depth (the game's buffer uses the other depth direction)
                             // y: UI mask colour threshold, z/w: our projection's P10 / P14 (depth -> distance)
};

cbuffer Material : register(b1) {
    float4 m_base_color;
    float4 m_shade_toony;    // rgb shade color, w: shading toony
    float4 m_emissive_shift; // rgb emissive, w: shading shift
    float4 m_params;         // x: alpha mode (0 opaque, 1 mask, 2 blend), y: cutoff, z: unlit
    float4 m_surf0;          // surface preset: x toon amount, y roughness, z specular, w metal
    float4 m_surf1;          // x sheen, y subsurface
    float4 m_surf2;          // x opacity (1 = as made; lower = see-through, drawn blended), y 1 = glass
};

// Bone matrices: a 4096x1 RGBA32F texture, 4 texels (matrix columns) per bone. A texture is used instead of
// a constant buffer array because some HLSL compilers (Wine/Proton) copy dynamically indexed constant
// arrays into temporaries, which is extremely slow and produced broken geometry.
Texture2D<float4> g_bones : register(t0);
Texture2D g_base : register(t1);
Texture2D g_shade : register(t2);
Texture2D g_emissive : register(t3);
Texture2D<float> g_scene_depth : register(t4);
Texture2D g_env_light : register(t5); // small, linear copy of the game's frame (light around the avatar)
Texture2D g_ui_layer : register(t6);  // the game's UI layer (its alpha: how much UI covers each pixel)
Texture2D g_final : register(t7);     // the finished frame, before the avatar
SamplerState g_samp : register(s0);

struct VSIn {
    float3 pos : POSITION;
    float3 nrm : NORMAL;
    float2 uv : TEXCOORD0;
    uint4 joints : BLENDINDICES;
    float4 weights : BLENDWEIGHT;
};

struct VSOut {
    float4 pos : SV_Position;
    float3 wpos : TEXCOORD1;
    float3 nrm : TEXCOORD2;
    float2 uv : TEXCOORD0;
};

float3 bone_col(uint b, uint c) {
    return g_bones.Load(int3(b * 4 + c, 0, 0)).xyz;
}

float3 skin_point(uint b, float3 p) {
    return bone_col(b, 0) * p.x + bone_col(b, 1) * p.y + bone_col(b, 2) * p.z + bone_col(b, 3);
}

float3 skin_dir(uint b, float3 d) {
    return bone_col(b, 0) * d.x + bone_col(b, 1) * d.y + bone_col(b, 2) * d.z;
}

VSOut vs_main(VSIn i) {
    float3 wp = skin_point(i.joints.x, i.pos) * i.weights.x + skin_point(i.joints.y, i.pos) * i.weights.y +
                skin_point(i.joints.z, i.pos) * i.weights.z + skin_point(i.joints.w, i.pos) * i.weights.w;
    float3 wn = skin_dir(i.joints.x, i.nrm) * i.weights.x + skin_dir(i.joints.y, i.nrm) * i.weights.y +
                skin_dir(i.joints.z, i.nrm) * i.weights.z + skin_dir(i.joints.w, i.nrm) * i.weights.w;
    VSOut o;
    o.wpos = wp;
    o.pos = g_vp0 * wp.x + g_vp1 * wp.y + g_vp2 * wp.z + g_vp3;
    o.nrm = wn;
    o.uv = i.uv;
    return o;
}

float3 encode_srgb(float3 c) {
    c = saturate(c);
    return lerp(1.055 * pow(c, 1.0 / 2.4) - 0.055, c * 12.92, step(c, 0.0031308));
}

float3 decode_srgb(float3 c) {
    c = saturate(c);
    return lerp(pow((c + 0.055) / 1.055, 2.4), c / 12.92, step(c, 0.04045));
}

float luminance(float3 c) {
    return dot(c, float3(0.2126, 0.7152, 0.0722));
}

// ---- environment pass: game frame -> small linear light map ----
struct FSOut {
    float4 pos : SV_Position;
    float2 uv : TEXCOORD0;
};

FSOut vs_fullscreen(uint id : SV_VertexID) {
    FSOut o;
    float2 t = float2((id << 1) & 2, id & 2);
    o.uv = t;
    o.pos = float4(t * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    return o;
}

float4 ps_env(FSOut i) : SV_Target {
    // average a 6x6 grid of bilinear taps covering this texel's block of the screen (g_base = frame copy)
    float3 sum = 0;
    float2 cell = g_env.zw;
    float2 corner = floor(i.uv / cell) * cell;
    for (int y = 0; y < 6; ++y) {
        for (int x = 0; x < 6; ++x) {
            float2 uv = corner + (float2(x, y) + 0.5) / 6.0 * cell;
            float3 c = g_base.SampleLevel(g_samp, uv, 0).rgb;
            if (g_flags.z > 0.5) c = decode_srgb(c);
            sum += c;
        }
    }
    return float4(sum / 36.0, 1.0);
}

// ---- UI measurements (finding the moment before the HUD): counts where the finished frame (g_base) differs from
// a copy of the screen taken earlier (g_shade). A pixel differs when it is outside the colour range of the copy's
// 3x3 neighbourhood (so upscaling and sharpening do not count).
float4 ps_uimask(FSOut i) : SV_Target {
    int2 p = int2(i.pos.xy);
    float3 b = g_base.Load(int3(p, 0)).rgb;
    uint ow, oh;
    g_shade.GetDimensions(ow, oh);
    int2 c = int2(i.uv * float2(ow, oh));
    float3 mn = 10.0;
    float3 mx = -10.0;
    for (int y = -1; y <= 1; ++y) {
        for (int x = -1; x <= 1; ++x) {
            int2 q = clamp(c + int2(x, y), int2(0, 0), int2((int)ow - 1, (int)oh - 1));
            float3 o = g_shade.Load(int3(q, 0)).rgb;
            mn = min(mn, o);
            mx = max(mx, o);
        }
    }
    float3 d = max(mn - b, b - mx);
    if (max(d.x, max(d.y, d.z)) < g_depth_mode.y) discard;
    return float4(0, 0, 0, 0);
}

// Tests a copy (g_shade) as the game's UI layer: transparent where there is no UI. g_flags.x: 0 counts its
// transparent pixels, 1 its opaque pixels whose colour is not in the finished frame (g_base) there, 2 its opaque pixels.
float4 ps_uitest(FSOut i) : SV_Target {
    int2 p = int2(i.pos.xy);
    float4 u = g_shade.Load(int3(p, 0));
    if (g_flags.x < 0.5) {
        if (u.a >= 0.02) discard;
        return float4(0, 0, 0, 0);
    }
    if (u.a <= 0.98) discard;
    if (g_flags.x > 1.5) return float4(0, 0, 0, 0);
    uint w, h;
    g_base.GetDimensions(w, h);
    float best = 10.0;
    for (int y = -1; y <= 1; ++y) {
        for (int x = -1; x <= 1; ++x) {
            int2 q = clamp(p + int2(x, y), int2(0, 0), int2((int)w - 1, (int)h - 1));
            float3 d = abs(g_base.Load(int3(q, 0)).rgb - u.rgb);
            best = min(best, max(d.x, max(d.y, d.z)));
        }
    }
    if (best < g_depth_mode.y) discard;
    return float4(0, 0, 0, 0);
}

// Light arriving at a screen position, estimated from the game's own image around it.
float3 game_light_at(float2 uv) {
    float3 near = 0;
    float3 wide = 0;
    for (int y = -1; y <= 1; ++y) {
        for (int x = -1; x <= 1; ++x) {
            float2 o = float2(x, y);
            near += g_env_light.SampleLevel(g_samp, saturate(uv + o * g_env.zw * 3.0), 0).rgb;
            wide += g_env_light.SampleLevel(g_samp, saturate(uv + o * g_env.zw * 12.0), 0).rgb;
        }
    }
    float3 seen = (near * 0.6 + wide * 0.4) / 9.0;
    // seen = surroundings' albedo * light; assume a typical albedo of 0.3, keep only part of the color
    float3 light = seen / 0.3 * g_env.x;
    float grey = luminance(light);
    light = lerp(float3(grey, grey, grey), light, g_env.y);
    return min(light, 4.0);
}

float4 ps_main(VSOut i, bool front : SV_IsFrontFace) : SV_Target {
    // occlusion against the game's depth buffer
    if (g_flags.x > 0.5) {
        float2 uv = i.pos.xy / g_screen.xy;
        int2 dp = int2(uv * g_screen.zw);
        float sd = g_scene_depth.Load(int3(dp, 0));
        // Compare real distances, not depth values: the game's depth is turned back into a distance with our
        // projection (z_ndc = -P10 + P14 / d), read the other way round when the game's buffer uses the other depth
        // direction. Surfaces less than a margin in front of the avatar do not hide it (the hidden hunter may still
        // be in the game's depth buffer).
        float ndc = g_depth_mode.x > 0.5 ? 1.0 - sd : sd;
        float den = ndc + g_depth_mode.z;
        float ds = abs(den) > 1e-12 ? g_depth_mode.w / den : -1.0;
        float da = i.pos.w;
        if (ds > 0.0 && ds < da * (1.0 - g_flags.w) - g_flags.y) discard;
    }

    float4 tex = g_base.Sample(g_samp, i.uv);
    float4 base = m_base_color * tex;
    if (m_params.x > 0.5 && m_params.x < 1.5) {
        clip(base.a - m_params.y);
        base.a = 1.0;
    } else if (m_params.x < 0.5) {
        base.a = 1.0;
    }
    base.a *= m_surf2.x;

    float3 color;
    if (m_params.z > 0.5) {
        color = base.rgb;
    } else {
        float3 n = normalize(i.nrm);
        if (!front) n = -n;
        float3 l = normalize(g_light_dir.xyz);
        float toony = m_shade_toony.w;
        float shading = dot(n, l) + m_emissive_shift.w;
        shading = saturate((shading - (-1.0 + toony)) / max(1e-4, (1.0 - toony) - (-1.0 + toony)));
        float3 shade = m_shade_toony.rgb * g_shade.Sample(g_samp, i.uv).rgb;
        shade = lerp(base.rgb, shade, g_light.z);
        float3 key, amb, env;
        if (g_sun.w > 0.5) {
            // lit like the game: direct light colored by the game's sun, ambient from the surroundings;
            // both scaled by how bright the game currently renders the area around the avatar
            env = game_light_at(i.pos.xy / g_screen.xy);
            key = luminance(env) * g_sun.rgb * 0.75 * g_light.x;
            amb = env * 0.45 * (g_light.y * 4.0);
        } else {
            env = float3(0.6, 0.62, 0.65);
            key = g_light.x;
            amb = g_light.y;
        }
        float3 toon_col = lerp(shade, base.rgb, shading) * key + base.rgb * amb;

        // surface preset: shading closer to the game's own materials
        float toon_amt = m_surf0.x;
        float metal = m_surf0.w;
        float3 v = normalize(g_camera_pos.xyz - i.wpos);
        float ndl = dot(n, l);
        float ndv = saturate(dot(n, v));
        float sss = m_surf1.y;
        float diff = saturate((ndl + sss * 0.5) / (1.0 + sss * 0.5));
        float3 sss_tint = lerp(float3(1, 1, 1), float3(1.0, 0.55, 0.45), sss * (1.0 - diff) * saturate(ndl + 0.6));
        float3 game_col = base.rgb * (1.0 - 0.85 * metal) * (diff * key * sss_tint + amb);
        float sheen = m_surf1.x * pow(1.0 - ndv, 4.0) * (0.4 + 0.6 * diff);
        game_col += sheen * lerp(base.rgb, float3(1, 1, 1), 0.4) * (key + amb);

        float rough = saturate(m_surf0.y);
        float spec_amt = m_surf0.z;
        float3 h = normalize(l + v);
        float pw = exp2(11.0 * (1.0 - rough) + 1.0);
        float fres = 0.04 + 0.96 * pow(1.0 - ndv, 5.0);
        float3 spec_col = lerp(float3(1, 1, 1), base.rgb, metal);
        float highlight = pow(saturate(dot(n, h)), pw) * (pw + 8.0) / 25.0 * saturate(ndl * 4.0);
        float3 specular = spec_col * spec_amt * (highlight * key * lerp(fres, 1.0, metal * 0.7 + 0.3) +
                                                env * lerp(fres, 1.0, metal) * (1.0 - rough) * 0.8);
        color = lerp(game_col, toon_col, toon_amt) + specular * (1.0 - toon_amt);
        if (m_surf2.y > 0.5) {
            // glass: mostly what is behind it, tinted; reflections and edges more opaque
            color = base.rgb * (key * 0.25 + amb) * 0.5 + specular;
            base.a = saturate(lerp(base.a, 1.0, fres * 0.85) + luminance(specular) * 0.5);
        }
    }
    color += m_emissive_shift.rgb * g_emissive.Sample(g_samp, i.uv).rgb;

    if (g_flags.z > 0.5) color = encode_srgb(color);
    if (g_light.w > 0.5) {
        // behind the game's UI layer: where it covers the pixel, the finished frame (UI over the scene) shows instead
        int2 sp = int2(i.pos.xy);
        float ua = saturate(g_ui_layer.Load(int3(sp, 0)).a);
        color = lerp(color, g_final.Load(int3(sp, 0)).rgb, ua);
    }
    return float4(color, base.a);
}
)HLSL";

struct Vertex {
    float pos[3];
    float nrm[3];
    float uv[2];
    uint16_t joints[4];
    float weights[4];
};
static_assert(sizeof(Vertex) == 56);

struct FrameConstants {
    float view_proj[16];
    float camera_pos[4];
    float light_dir[4];
    float light[4];
    float screen[4];
    float flags[4];
    float sun[4];
    float env[4];
    float depth_mode[4];
    float pad[16]; // 256-byte alignment
};
static_assert(sizeof(FrameConstants) == 256);

struct MaterialConstants {
    float base_color[4];
    float shade_toony[4];
    float emissive_shift[4];
    float params[4];
    float surf0[4];
    float surf1[4];
    float surf2[4];
};

using PFN_D3DCompile = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT,
                                         ID3DBlob**, ID3DBlob**);

constexpr int kFrames = 3;
constexpr size_t kMaxBones = 1024; // bone texture is kMaxBones * 4 texels wide
constexpr uint64_t kUploadRingSize = 4 * 1024 * 1024;

DXGI_FORMAT srv_format_for_depth(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_D16_UNORM: return DXGI_FORMAT_R16_UNORM;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}

DXGI_FORMAT rtv_format_for(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default: return f;
    }
}

// Plain UNORM view of an 8/10-bit colour format (values as stored, no sRGB decode); UNKNOWN if not such a format.
DXGI_FORMAT unorm_view_for(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8X8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_UNORM: return DXGI_FORMAT_R10G10B10A2_UNORM;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}

bool is_srgb_format(DXGI_FORMAT f) {
    return f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
}

D3D12_RESOURCE_BARRIER transition(ID3D12Resource* r, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    return b;
}

ID3D12Resource* create_buffer(ID3D12Device* dev, uint64_t size, D3D12_HEAP_TYPE heap, D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = heap;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = std::max<uint64_t>(size, 256);
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* r = nullptr;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr, __uuidof(ID3D12Resource), (void**)&r))) {
        return nullptr;
    }
    return r;
}

// Box-filter mip chain (RGBA8)
std::vector<std::vector<uint8_t>> build_mips(const VrmImage& im, std::vector<std::pair<int, int>>& sizes) {
    std::vector<std::vector<uint8_t>> mips;
    mips.push_back(im.rgba);
    sizes.push_back({im.width, im.height});
    int w = im.width, h = im.height;
    while ((w > 1 || h > 1) && mips.size() < 13) {
        const int nw = std::max(1, w / 2), nh = std::max(1, h / 2);
        const auto& src = mips.back();
        std::vector<uint8_t> dst((size_t)nw * nh * 4);
        for (int y = 0; y < nh; ++y) {
            for (int x = 0; x < nw; ++x) {
                for (int c = 0; c < 4; ++c) {
                    int sum = 0, cnt = 0;
                    for (int dy = 0; dy < 2; ++dy) {
                        for (int dx = 0; dx < 2; ++dx) {
                            const int sx = std::min(w - 1, x * 2 + dx), sy = std::min(h - 1, y * 2 + dy);
                            sum += src[((size_t)sy * w + sx) * 4 + c];
                            ++cnt;
                        }
                    }
                    dst[((size_t)y * nw + x) * 4 + c] = (uint8_t)(sum / cnt);
                }
            }
        }
        mips.push_back(std::move(dst));
        sizes.push_back({nw, nh});
        w = nw;
        h = nh;
    }
    return mips;
}

} // namespace

struct AvatarRenderer::Impl {
    ID3D12Device* device{};
    ID3D12CommandQueue* queue{};
    IDXGISwapChain3* swapchain{};
    std::string status{"waiting for the game's first frame"};
    bool device_ok{false};

    ID3D12RootSignature* root_sig{};
    ID3DBlob* vs_blob{};
    ID3DBlob* ps_blob{};
    ID3DBlob* fs_vs_blob{};
    ID3DBlob* env_ps_blob{};
    ID3D12PipelineState* env_pso{};
    ID3DBlob* mask_ps_blob{};
    ID3DBlob* uitest_ps_blob{};
    ID3D12PipelineState* count_pso{}; // ps_uitest: counts pixels, writes nothing
    ID3D12PipelineState* mask_pso{};
    bool mask_pso_failed{false};

    // UI layering: the game's image before its UI, and the verdict on it
    uint32_t ui_slot{0};                 // kFrames 5-slot tables: frame copy, pre-UI image, white, dummy depth, white
    uint32_t comp_slot{0};               // kFrames 2-slot tables: UI layer, frame copy (t6, t7)
    ID3D12Resource* bound_ui_source{};
    ID3D12Resource* ui_rejected{};       // not AddRef'd: only compared
    std::vector<double> ui_samples;
    int ui_mode{0};
    ID3D12Resource* ui_sc_checked{}; // last image compared with the swap chain buffers (not AddRef'd)
    uintptr_t ui_family{0};          // what bound_ui_source is (the captures of the different buffers count as one)
    // HUD (ui_capture.hpp). The avatar goes behind the game's HUD in one of two ways:
    //   1: drawn between the game's command lists, at the "cut" just before the HUD is drawn;
    //   2: drawn at the end of the frame, blended under the game's UI layer: a copy of the screen buffer taken while
    //      it holds only the UI (transparent where there is none), whose transparency says how much UI covers a pixel.
    // The cut is found by copying the screen buffer at each cut in turn and comparing the copies with the finished
    // frame (search_finish), then kept and checked every few frames.
    int ui_way{0};                       // 0: not found (the avatar is drawn over everything), 1 or 2: see above
    int ui_cut{0};                       // the cut of way 1 / 2
    bool searching{true};
    int search_cut{1};                   // the cut being tried
    int search_wait{0};                  // presents until the search starts (again)
    int search_missing{0};               // presents in a row without the copy that was asked for
    int search_max{0};                   // most cuts in a frame seen during this search
    int frame_cuts{0};                   // cuts in the frame being presented
    int failed_searches{0};
    uint32_t cap_check{0};
    uint32_t present_count{0};
    struct CutStats {
        double diff{0}, av{0}, in{0}, transparent{0}, opaque{0}, mismatch{0};
        int n{0}, av_n{0};
    };
    CutStats cut_stats[uicap::kCuts + 1];
    uint8_t cut_bad[uicap::kCuts + 1]{}; // chosen once and found wrong later (bit 1: for way 1, bit 2: for way 2)
    std::vector<double> check_samples;   // checks of the chosen way: 1 = looked wrong
    int no_draw{0};                      // presents in a row the avatar was not drawn at the cut (way 1)
    bool drew_at_cut{false};             // in the frame being presented
    uicap::DrawFn cut_fn{nullptr};
    void* cut_ctx{nullptr};
    // this frame's copy of the screen buffer, and the cut it was taken at
    ID3D12Resource* cur_capture{};
    ID3D12Resource* cur_capture_bb{};
    int cur_capture_cut{0};
    int ui_probe_cut[kFrames]{};         // the cut whose copy the frame's measurement used
    int ui_probe_kind[kFrames]{};        // 0 search, 1 check of way 1, 2 check of way 2
    bool ui_layer_pending[kFrames]{};    // queries 7-9 were recorded
    std::string cap_status{"looking for the moment before the HUD"};
    std::string cap_table;               // the last search's measurements (for status.json)

    void search_restart(int wait, const std::string& why) {
        searching = true;
        ui_way = 0;
        ui_cut = 0;
        search_cut = 1;
        while (search_cut <= uicap::kCuts && cut_bad[search_cut] == 3) ++search_cut;
        search_missing = 0;
        search_wait = wait;
        search_max = 0;
        for (auto& c : cut_stats) c = CutStats{};
        check_samples.clear();
        no_draw = 0;
        cap_status = why;
    }
    void search_next() {
        search_missing = 0;
        ++search_cut;
        while (search_cut <= uicap::kCuts && cut_bad[search_cut] == 3) ++search_cut;
        if (search_cut <= std::min(search_max, uicap::kCuts)) return;
        search_finish();
    }
    // A copy that still holds an earlier finished frame (with the avatar drawn into it): it differs from the new
    // frame mostly inside the avatar.
    static bool looks_stale(double av_frac, double inside_share) { return av_frac > 0.3 && inside_share > 0.6; }
    // The cuts in the order the GPU runs them: from the earliest (cut search_max) to the last (cut 1).
    //   Way 1, the moment before the HUD: the finished frame = that picture + the HUD drawn over it. From there on
    //   the share of the screen that differs from the finished frame only shrinks, cut by cut; the avatar is mostly
    //   not under the HUD; and it differs a little (the HUD), not nearly everywhere (an unfinished or old picture).
    //   Way 2, the game's UI layer: mostly transparent, and where it is opaque it shows what the finished frame shows.
    void search_finish() {
        const int n = std::min(search_max, uicap::kCuts);
        double d[uicap::kCuts + 1]{}, av[uicap::kCuts + 1]{}, in[uicap::kCuts + 1]{}, tr[uicap::kCuts + 1]{}, op[uicap::kCuts + 1]{},
            mm[uicap::kCuts + 1]{};
        bool have[uicap::kCuts + 1]{}, have_av[uicap::kCuts + 1]{};
        cap_table.clear();
        for (int t = n; t >= 1; --t) {
            const auto& c = cut_stats[t];
            have[t] = c.n > 0;
            have_av[t] = c.av_n > 0;
            if (have[t]) {
                d[t] = c.diff / c.n;
                tr[t] = c.transparent / c.n;
                op[t] = c.opaque / c.n;
                mm[t] = c.mismatch / c.n;
            }
            if (have_av[t]) {
                av[t] = c.av / c.av_n;
                in[t] = c.in / c.av_n;
            }
            char b[120];
            if (!have[t]) std::snprintf(b, sizeof b, "%s#%d -", cap_table.empty() ? "" : ", ", t);
            else
                std::snprintf(b, sizeof b, "%s#%d %.1f%% (avatar %s, UI layer test %.0f%%/%.0f%%)", cap_table.empty() ? "" : ", ", t, d[t] * 100.0,
                              have_av[t] ? (std::to_string((int)std::lround(av[t] * 100.0)) + "%").c_str() : "-", tr[t] * 100.0,
                              mm[t] * 100.0);
            cap_table += b;
        }
        int way1 = 0;
        bool ok_after = true; // the share never grows from the next measured cut on
        double next = 0.0;
        bool have_next = false;
        for (int t = 1; t <= n; ++t) { // from the last cut back to the earliest
            if (!have[t]) continue;
            const bool ok_here = ok_after && (!have_next || d[t] + 0.005 + 0.15 * d[t] >= next);
            if (ok_here && !(cut_bad[t] & 1) && have_av[t] && av[t] < 0.6 && !looks_stale(av[t], in[t]) && d[t] > 0.002 && d[t] < 0.9) way1 = t;
            ok_after = ok_here;
            next = d[t];
            have_next = true;
        }
        int way2 = 0;
        for (int t = n; t >= 1; --t)
            if (have[t] && !(cut_bad[t] & 2) && tr[t] > 0.3 && tr[t] < 0.995 && op[t] > 0.0005 && mm[t] < 0.25) way2 = t; // the latest one
        searching = false;
        check_samples.clear();
        no_draw = 0;
        search_missing = 0;
        if (way1 > 0) {
            ui_way = 1;
            ui_cut = way1;
            failed_searches = 0;
            cap_status = "on: the avatar is drawn just before the game's HUD (cut " + std::to_string(way1) + ")";
        } else if (way2 > 0) {
            ui_way = 2;
            ui_cut = way2;
            failed_searches = 0;
            cap_status = "on: the avatar is blended under the game's UI layer (copied at cut " + std::to_string(way2) + ")";
        } else if (cap_table.find('%') == std::string::npos) {
            search_restart(600, "off: no copy of the screen could be taken (" + uicap::status() + ")");
        } else {
            if (++failed_searches >= 3) {
                failed_searches = 0;
                for (auto& b : cut_bad) b = 0; // the game may have changed: try everything again
            }
            search_restart(300, "waiting: the moment before the HUD was not found yet; trying again (the HUD must be on screen)");
        }
    }
    void evaluate_cut(int kind, int cut, uint64_t diff_px, bool have_av, uint64_t av_diff, uint64_t av_px, bool have_layer, uint64_t transparent,
                      uint64_t mismatch, uint64_t opaque) {
        const double screen = (double)std::max<uint64_t>((uint64_t)bb_w * bb_h, 1);
        const double frac = (double)diff_px / screen;
        const bool av_ok = have_av && av_px >= 300;
        const double av_frac = av_ok ? (double)av_diff / (double)av_px : 0.0;
        const double inside = av_ok && diff_px > 0 ? std::min(1.0, (double)av_diff / (double)diff_px) : 0.0;
        if (kind == 0) {
            if (!searching || cut != search_cut) return; // measured with an earlier choice
            auto& c = cut_stats[cut];
            c.diff += frac;
            if (have_layer) {
                c.transparent += (double)transparent / screen;
                c.opaque += (double)opaque / screen;
                c.mismatch += opaque ? (double)mismatch / (double)opaque : 1.0;
            }
            if (av_ok) {
                c.av += av_frac;
                c.in += inside;
                ++c.av_n;
            }
            if (++c.n >= 3) search_next();
            if (searching && search_wait == 0)
                cap_status = "searching for the moment before the HUD (cut " + std::to_string(search_cut) + " of " + std::to_string(search_max) + ")";
            return;
        }
        if (searching || cut != ui_cut) return;
        bool wrong = false;
        char b[200];
        if (kind == 1) {
            // way 1: the copy is taken just after the avatar was drawn, so the finished frame should differ from it only
            // by the HUD. Most of the screen and nearly all of the avatar: the picture was drawn over after the cut.
            const double outside = (double)(diff_px - std::min(diff_px, av_ok ? av_diff : 0)) / screen;
            wrong = outside > 0.75 && (!av_ok || av_frac > 0.85);
            std::snprintf(b, sizeof b, "on: the avatar is drawn just before the game's HUD (cut %d; %.0f%% of the screen is HUD)", ui_cut, outside * 100.0);
        } else {
            const double tr = (double)transparent / screen;
            const double mmr = opaque ? (double)mismatch / (double)opaque : 0.0;
            wrong = !(tr > 0.3 && tr < 0.995) || (opaque > 0 && mmr > 0.4);
            std::snprintf(b, sizeof b, "on: the avatar is blended under the game's UI layer (copied at cut %d; %.0f%% of the screen without UI)", ui_cut,
                          tr * 100.0);
        }
        check_samples.push_back(wrong ? 1.0 : 0.0);
        if (check_samples.size() > 6) check_samples.erase(check_samples.begin());
        double bad = 0;
        for (double v : check_samples) bad += v;
        if (check_samples.size() >= 6 && bad >= 3) {
            cut_bad[ui_cut] |= (uint8_t)ui_way;
            search_restart(0, "the chosen moment stopped matching the screen; searching again");
            return;
        }
        cap_status = b;
    }
    std::string ui_status{"not measured yet"};

    // game light: copy of the game's frame and the small light map made from it
    ID3D12Resource* scene_copy{};   // same format/size as the back buffer, rests in COPY_DEST
    ID3D12Resource* env_rt{};       // R16G16B16A16_FLOAT, rests in PIXEL_SHADER_RESOURCE
    uint32_t env_w{0}, env_h{0};
    uint32_t env_failed_w{0}, env_failed_h{0};
    uint32_t env_pass_slot{0};      // 5-slot table: scene copy, white, white, dummy depth, white
    std::map<uint32_t, ID3D12PipelineState*> psos;

    struct Frame {
        ID3D12CommandAllocator* alloc{};
        uint64_t fence_value{0};
        int probes{0}; // occlusion queries recorded in this frame (results read when the frame slot comes round again)
    };

    // Depth self-check: every few frames the avatar is also drawn invisibly with occlusion queries, without the
    // game's depth (all its pixels), against the game's depth as is, and against it with the other depth direction.
    // The mode that leaves the avatar visible is used; if the game's depth hides nearly all of it either way the
    // depth buffer is unusable and the check against it is switched off.
    ID3D12QueryHeap* query_heap{};
    ID3D12Resource* query_readback{};
    int probe_counter{0};
    static constexpr float kTightMargin = 0.02f;
    // occlusion queries per frame: 0-3 depth self-check; copy of the screen buffer: 4 pixels differing from the
    // finished frame, 5 of them inside the avatar, 6 avatar pixels, 7 transparent, 8 opaque not matching, 9 opaque
    static constexpr int kQueries = 10;
    bool ui_av_pending[kFrames]{};
    ID3D12PipelineState* avmask_pso{};
    struct ProbeSample {
        uint64_t total, natural, flipped, tight;
    };
    bool tight_margin{true}; // see render_to
    uint64_t last_visible{0};
    std::vector<ProbeSample> probe_samples;
    int depth_mode{0}; // 0 natural, 1 flipped direction, 2 off (unusable)
    ID3D12Resource* probed_depth{};
    uint64_t last_pixels{0};
    bool ui_probe_pending[kFrames]{};
    int empty_probes{0};
    std::string check_status{"not measured yet"};

    void evaluate_probe(const ProbeSample& p, bool with_depth) {
        last_pixels = p.total;
        if (!with_depth) last_visible = p.total;
        empty_probes = p.total == 0 ? empty_probes + 1 : 0;
        char buf[400];
        if (!with_depth) {
            std::snprintf(buf, sizeof buf, "avatar covers %llu pixels (scenery check off)", (unsigned long long)p.total);
            check_status = buf;
            return;
        }
        if (p.total >= 300) {
            probe_samples.push_back(p);
            if (probe_samples.size() > 16) probe_samples.erase(probe_samples.begin());
        }
        uint64_t t = 0, a = 0, b = 0, ti = 0;
        for (const auto& s : probe_samples) {
            t += s.total;
            a += s.natural;
            b += s.flipped;
            ti += s.tight;
        }
        const double va = t ? (double)a / (double)t : 1.0, vb = t ? (double)b / (double)t : 0.0;
        const size_t n = probe_samples.size();
        if (n >= 4) {
            const int best = (vb > va + 0.2) ? 1 : 0;
            const double bv = best ? vb : va;
            if (bv >= 0.4) {
                if (depth_mode != best) {
                    depth_mode = best;
                }
            } else if (bv < 0.12 && n >= 12) {
                depth_mode = 2;
            }
        }
        // tight margin: keep it unless it hides more than half of what the loose margin leaves visible
        const uint64_t cur = depth_mode == 1 ? b : a;
        // avatar pixels that pass the scenery check, without the UI mask (for checking the UI copy)
        last_visible = depth_mode == 2 ? p.total : (tight_margin ? p.tight : (depth_mode == 1 ? p.flipped : p.natural));
        double vt = cur ? (double)ti / (double)cur : 1.0;
        if (n >= 4 && depth_mode != 2) {
            if (tight_margin && vt < 0.5) tight_margin = false;
            else if (!tight_margin && vt > 0.7) tight_margin = true;
        }
        static const char* names[] = {"on", "on (other depth direction)", "OFF: the game's depth buffer hid the whole avatar"};
        std::snprintf(buf, sizeof buf,
                      "avatar covers %llu pixels; visible with game depth %.0f%%, other direction %.0f%%; scenery check %s; "
                      "close objects (weapon on the back) %s (tight margin leaves %.0f%%)",
                      (unsigned long long)p.total, va * 100.0, vb * 100.0, names[depth_mode],
                      tight_margin ? "drawn in front of the avatar" : "NOT in front: the hidden hunter seems to be in the game's depth", vt * 100.0);
        check_status = buf;
    }
    Frame frames[kFrames];
    int frame_index{0};
    ID3D12GraphicsCommandList* cmd{};
    ID3D12Fence* fence{};
    HANDLE fence_event{};
    uint64_t fence_counter{0};

    ID3D12Resource* ring{};
    ID3D12Resource* bone_tex[kFrames]{}; // RGBA32F, kMaxBones*4 x 1, kept in COPY_DEST between frames
    uint8_t* ring_ptr{};
    uint64_t ring_head{0};

    ID3D12DescriptorHeap* rtv_heap{};
    ID3D12DescriptorHeap* dsv_heap{};
    ID3D12DescriptorHeap* srv_heap{};
    ID3D12DescriptorHeap* sampler_heap{};
    uint32_t srv_inc{0}, rtv_inc{0};
    uint32_t srv_capacity{0};
    uint32_t bone_slot_base{0}; // first of kFrames bone texture SRVs in srv_heap

    ID3D12Resource* depth{};
    uint32_t depth_w{0}, depth_h{0};
    DXGI_FORMAT bb_format{DXGI_FORMAT_UNKNOWN};
    DXGI_FORMAT rtv_format{DXGI_FORMAT_UNKNOWN};
    uint32_t bb_w{0}, bb_h{0};

    // model
    struct Prim {
        ID3D12Resource* vb{};
        ID3D12Resource* ib{};
        uint32_t index_count{0};
        uint32_t vertex_count{0};
        int material{-1};
    };
    std::vector<Prim> prims;
    std::vector<ID3D12Resource*> textures;
    ID3D12Resource* white{};
    ID3D12Resource* dummy_depth{};
    std::vector<VrmMaterial> materials;
    std::vector<int> material_slots; // descriptor table index per material (+1 slot for "no material")
    std::vector<int> material_tex[3];
    ID3D12Resource* bound_scene_depth{};
    bool model_loaded{false};
    size_t palette_size{0};
    size_t avatar_bones{0}; // the avatar's own entries; weapon entries the frame lacks are drawn collapsed (zero)

    // frame brightness: a 64x64 box in the middle of the game's finished frame (before the avatar), read back
    // a few frames later. Used to wait for loading screens / fades to end.
    static constexpr UINT kLumBox = 64;
    ID3D12CommandAllocator* lum_alloc[2]{};
    ID3D12GraphicsCommandList* lum_cmd{};
    ID3D12Resource* lum_rb[2]{};
    uint64_t lum_fence[2]{};
    DXGI_FORMAT lum_format[2]{};
    bool lum_pending[2]{};
    int lum_slot{0};
    int lum_counter{0};
    float frame_luma{-1.0f};
    float frame_peak{-1.0f};

    ~Impl() { release_all(); }

    void wait_idle() {
        if (!fence || !queue) return;
        const uint64_t v = ++fence_counter;
        if (SUCCEEDED(queue->Signal(fence, v)) && fence->GetCompletedValue() < v) {
            fence->SetEventOnCompletion(v, fence_event);
            WaitForSingleObject(fence_event, 2000);
        }
    }

    void release_model() {
        wait_idle();
        for (auto& p : prims) {
            safe_release(p.vb);
            safe_release(p.ib);
        }
        prims.clear();
        for (auto& t : textures) safe_release(t);
        textures.clear();
        materials.clear();
        model_loaded = false;
        safe_release(srv_heap);
        safe_release(bound_scene_depth);
    }

    void release_swapchain_objects() {
        safe_release(scene_copy);
        safe_release(env_rt);
        env_w = env_h = 0;
        env_failed_w = env_failed_h = 0;
        write_env_descriptors();
        safe_release(depth);
        depth_w = depth_h = 0;
    }

    void release_all() {
        release_model();
        release_swapchain_objects();
        for (auto& [k, p] : psos) safe_release(p);
        psos.clear();
        safe_release(root_sig);
        safe_release(vs_blob);
        safe_release(ps_blob);
        safe_release(fs_vs_blob);
        safe_release(env_ps_blob);
        safe_release(env_pso);
        safe_release(mask_ps_blob);
        safe_release(uitest_ps_blob);
        safe_release(count_pso);
        safe_release(mask_pso);
        safe_release(avmask_pso);
        mask_pso_failed = false;
        for (auto& f : frames) safe_release(f.alloc);
        safe_release(cmd);
        safe_release(fence);
        if (fence_event) {
            CloseHandle(fence_event);
            fence_event = nullptr;
        }
        if (ring) ring->Unmap(0, nullptr);
        safe_release(ring);
        for (auto& t : bone_tex) safe_release(t);
        safe_release(query_heap);
        safe_release(query_readback);
        for (auto& a : lum_alloc) safe_release(a);
        for (auto& r : lum_rb) safe_release(r);
        safe_release(lum_cmd);
        lum_pending[0] = lum_pending[1] = false;
        safe_release(bound_ui_source);
        for (auto& f : frames) f.probes = 0;
        safe_release(rtv_heap);
        safe_release(dsv_heap);
        safe_release(sampler_heap);
        safe_release(white);
        safe_release(dummy_depth);
        device_ok = false;
    }

    bool compile_shaders() {
        HMODULE dll = LoadLibraryA("d3dcompiler_47.dll");
        if (!dll) {
            status = "d3dcompiler_47.dll not found";
            return false;
        }
        auto compile = (PFN_D3DCompile)GetProcAddress(dll, "D3DCompile");
        if (!compile) {
            status = "D3DCompile not found";
            return false;
        }
        ID3DBlob* err = nullptr;
        if (FAILED(compile(kShader, std::strlen(kShader), "vroid_avatar.hlsl", nullptr, nullptr, "vs_main", "vs_5_0",
                           D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &vs_blob, &err))) {
            status = std::string{"vertex shader: "} + (err ? (const char*)err->GetBufferPointer() : "?");
            safe_release(err);
            return false;
        }
        safe_release(err);
        if (FAILED(compile(kShader, std::strlen(kShader), "vroid_avatar.hlsl", nullptr, nullptr, "ps_main", "ps_5_0",
                           D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &ps_blob, &err))) {
            status = std::string{"pixel shader: "} + (err ? (const char*)err->GetBufferPointer() : "?");
            safe_release(err);
            return false;
        }
        safe_release(err);
        if (FAILED(compile(kShader, std::strlen(kShader), "vroid_avatar.hlsl", nullptr, nullptr, "vs_fullscreen", "vs_5_0",
                           D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &fs_vs_blob, &err))) {
            status = std::string{"fullscreen shader: "} + (err ? (const char*)err->GetBufferPointer() : "?");
            safe_release(err);
            return false;
        }
        safe_release(err);
        if (FAILED(compile(kShader, std::strlen(kShader), "vroid_avatar.hlsl", nullptr, nullptr, "ps_env", "ps_5_0",
                           D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &env_ps_blob, &err))) {
            status = std::string{"light map shader: "} + (err ? (const char*)err->GetBufferPointer() : "?");
            safe_release(err);
            return false;
        }
        safe_release(err);
        if (FAILED(compile(kShader, std::strlen(kShader), "vroid_avatar.hlsl", nullptr, nullptr, "ps_uimask", "ps_5_0",
                           D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &mask_ps_blob, &err))) {
            // not fatal: the UI simply stays behind the avatar
            ui_status = std::string{"off (UI mask shader: "} + (err ? (const char*)err->GetBufferPointer() : "?") + ")";
            mask_ps_blob = nullptr;
        }
        safe_release(err);
        if (FAILED(compile(kShader, std::strlen(kShader), "vroid_avatar.hlsl", nullptr, nullptr, "ps_uitest", "ps_5_0",
                           D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &uitest_ps_blob, &err)))
            uitest_ps_blob = nullptr;
        safe_release(err);
        return true;
    }

    ID3D12PipelineState* get_env_pso() {
        if (env_pso) return env_pso;
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
        d.pRootSignature = root_sig;
        d.VS = {fs_vs_blob->GetBufferPointer(), fs_vs_blob->GetBufferSize()};
        d.PS = {env_ps_blob->GetBufferPointer(), env_ps_blob->GetBufferSize()};
        d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        d.NumRenderTargets = 1;
        d.RTVFormats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
        d.SampleDesc.Count = 1;
        d.SampleMask = 0xFFFFFFFF;
        d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        d.RasterizerState.DepthClipEnable = FALSE; // the game projection may map depth outside 0..1; clamp instead of dropping
        auto& bt = d.BlendState.RenderTarget[0];
        bt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        bt.SrcBlend = D3D12_BLEND_ONE;
        bt.DestBlend = D3D12_BLEND_ZERO;
        bt.BlendOp = D3D12_BLEND_OP_ADD;
        bt.SrcBlendAlpha = D3D12_BLEND_ONE;
        bt.DestBlendAlpha = D3D12_BLEND_ZERO;
        bt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        bt.LogicOp = D3D12_LOGIC_OP_NOOP;
        d.DepthStencilState.DepthEnable = FALSE;
        if (FAILED(device->CreateGraphicsPipelineState(&d, __uuidof(ID3D12PipelineState), (void**)&env_pso))) {
            status = "light map pipeline creation failed";
            env_pso = nullptr;
        }
        return env_pso;
    }

    ID3D12PipelineState* get_mask_pso() {
        if (mask_pso || mask_pso_failed || !mask_ps_blob) return mask_pso;
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
        d.pRootSignature = root_sig;
        d.VS = {fs_vs_blob->GetBufferPointer(), fs_vs_blob->GetBufferSize()};
        d.PS = {mask_ps_blob->GetBufferPointer(), mask_ps_blob->GetBufferSize()};
        d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        d.NumRenderTargets = 1;
        d.RTVFormats[0] = rtv_format;
        d.DSVFormat = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
        d.SampleDesc.Count = 1;
        d.SampleMask = 0xFFFFFFFF;
        d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        d.RasterizerState.DepthClipEnable = TRUE;
        auto& bt = d.BlendState.RenderTarget[0];
        bt.RenderTargetWriteMask = 0;
        bt.SrcBlend = D3D12_BLEND_ONE;
        bt.DestBlend = D3D12_BLEND_ZERO;
        bt.BlendOp = D3D12_BLEND_OP_ADD;
        bt.SrcBlendAlpha = D3D12_BLEND_ONE;
        bt.DestBlendAlpha = D3D12_BLEND_ZERO;
        bt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        bt.LogicOp = D3D12_LOGIC_OP_NOOP;
        auto& ds = d.DepthStencilState;
        ds.DepthEnable = FALSE;
        ds.StencilEnable = TRUE;
        ds.StencilReadMask = 1;
        ds.StencilWriteMask = 1;
        ds.FrontFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_REPLACE, D3D12_COMPARISON_FUNC_ALWAYS};
        ds.BackFace = ds.FrontFace;
        if (FAILED(device->CreateGraphicsPipelineState(&d, __uuidof(ID3D12PipelineState), (void**)&mask_pso))) {
            mask_pso = nullptr;
            mask_pso_failed = true;
            ui_status = "off (UI mask pipeline creation failed)";
            return nullptr;
        }
        // the same test, counted only where the avatar was drawn (stencil bit 2), writing nothing
        ds.StencilReadMask = 2;
        ds.StencilWriteMask = 0;
        ds.FrontFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_EQUAL};
        ds.BackFace = ds.FrontFace;
        if (FAILED(device->CreateGraphicsPipelineState(&d, __uuidof(ID3D12PipelineState), (void**)&avmask_pso))) avmask_pso = nullptr;
        if (uitest_ps_blob) {
            d.PS = {uitest_ps_blob->GetBufferPointer(), uitest_ps_blob->GetBufferSize()};
            ds.StencilEnable = FALSE;
            if (FAILED(device->CreateGraphicsPipelineState(&d, __uuidof(ID3D12PipelineState), (void**)&count_pso))) count_pso = nullptr;
        }
        return mask_pso;
    }

    // One 5-slot UI table per frame in flight: the image before the UI changes every frame when it is a capture.
    void write_ui_table(int frame) {
        if (!srv_heap || !white || !dummy_depth || ui_slot == 0) return;
        const int base = (int)ui_slot + frame * 5;
        const DXGI_FORMAT cf = scene_copy ? unorm_view_for(scene_copy->GetDesc().Format) : DXGI_FORMAT_UNKNOWN;
        write_srv(base + 0, (scene_copy && cf != DXGI_FORMAT_UNKNOWN) ? scene_copy : white, cf);
        const DXGI_FORMAT uf = bound_ui_source ? unorm_view_for(bound_ui_source->GetDesc().Format) : DXGI_FORMAT_UNKNOWN;
        write_srv(base + 1, (bound_ui_source && uf != DXGI_FORMAT_UNKNOWN) ? bound_ui_source : white, uf);
        write_srv(base + 2, white);
        write_srv(base + 3, dummy_depth, DXGI_FORMAT_R32_FLOAT);
        write_srv(base + 4, white);
        // t6/t7 for blending the avatar under the game's UI layer
        const int cb = (int)comp_slot + frame * 2;
        write_srv(cb + 0, (bound_ui_source && uf != DXGI_FORMAT_UNKNOWN) ? bound_ui_source : white, uf);
        write_srv(cb + 1, (scene_copy && cf != DXGI_FORMAT_UNKNOWN) ? scene_copy : white, cf);
    }
    void write_ui_descriptors() {
        for (int i = 0; i < kFrames; ++i) write_ui_table(i);
    }

    // `family` names the source across frames (the captures of the different screen buffers are one family), so
    // the UI statistics carry on. The descriptors are written per frame (write_ui_table), after its fence wait.
    void bind_ui_source(ID3D12Resource* src, uintptr_t family) {
        if (src != bound_ui_source) {
            if (bound_ui_source) bound_ui_source->Release();
            bound_ui_source = src;
            if (bound_ui_source) bound_ui_source->AddRef();
        }
        if (family != ui_family) {
            ui_family = family;
            ui_samples.clear();
            ui_mode = 0;
        }
    }

    // (Re)writes the descriptors that point at the game-light resources.
    void write_env_descriptors() {
        if (!srv_heap || !white || !dummy_depth) return;
        ID3D12Resource* env = env_rt ? env_rt : white;
        for (int slot : material_slots) write_srv(slot + 4, env);
        write_srv((int)env_pass_slot + 0, scene_copy ? scene_copy : white,
                  scene_copy ? rtv_format_for(scene_copy->GetDesc().Format) : DXGI_FORMAT_UNKNOWN);
        write_srv((int)env_pass_slot + 1, white);
        write_srv((int)env_pass_slot + 2, white);
        write_srv((int)env_pass_slot + 3, dummy_depth, DXGI_FORMAT_R32_FLOAT);
        write_srv((int)env_pass_slot + 4, white);
        write_ui_descriptors();
    }

    bool ensure_env_targets() {
        const uint32_t w = 64;
        const uint32_t h = std::clamp<uint32_t>((uint32_t)(64.0 * bb_h / std::max<uint32_t>(bb_w, 1) + 0.5), 8, 128);
        if (scene_copy && env_rt && env_w == w && env_h == h) {
            const auto cd = scene_copy->GetDesc();
            if (cd.Width == bb_w && cd.Height == bb_h && cd.Format == bb_format) return true;
        }
        if (env_failed_w == bb_w && env_failed_h == bb_h) return false; // don't retry every frame
        wait_idle();
        safe_release(scene_copy);
        safe_release(env_rt);
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = bb_w;
        rd.Height = bb_h;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.Format = bb_format;
        rd.SampleDesc.Count = 1;
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                   __uuidof(ID3D12Resource), (void**)&scene_copy))) {
            scene_copy = nullptr;
        }
        rd.Width = w;
        rd.Height = h;
        rd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        D3D12_CLEAR_VALUE cv{};
        cv.Format = rd.Format;
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, &cv,
                                                   __uuidof(ID3D12Resource), (void**)&env_rt))) {
            env_rt = nullptr;
        }
        if (!scene_copy || !env_rt) {
            env_failed_w = bb_w;
            env_failed_h = bb_h;
            status = "game light unavailable (texture creation failed)";
            safe_release(scene_copy);
            safe_release(env_rt);
            write_env_descriptors();
            return false;
        }
        env_w = w;
        env_h = h;
        D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtv_heap->GetCPUDescriptorHandleForHeapStart();
        rtv.ptr += rtv_inc;
        device->CreateRenderTargetView(env_rt, nullptr, rtv);
        write_env_descriptors();
        return true;
    }

    bool create_root_signature() {
        D3D12_DESCRIPTOR_RANGE range{};
        range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        range.NumDescriptors = 5; // t1..t5: base, shade, emissive, scene depth, game light map
        range.BaseShaderRegister = 1;
        range.OffsetInDescriptorsFromTableStart = 0;

        D3D12_DESCRIPTOR_RANGE bone_range{};
        bone_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        bone_range.NumDescriptors = 1;
        bone_range.BaseShaderRegister = 0;
        bone_range.OffsetInDescriptorsFromTableStart = 0;

        D3D12_DESCRIPTOR_RANGE samp_range{};
        samp_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
        samp_range.NumDescriptors = 1;
        samp_range.BaseShaderRegister = 0;

        D3D12_DESCRIPTOR_RANGE comp_range{};
        comp_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        comp_range.NumDescriptors = 2; // t6, t7: the game's UI layer, the finished frame
        comp_range.BaseShaderRegister = 6;
        comp_range.OffsetInDescriptorsFromTableStart = 0;

        D3D12_ROOT_PARAMETER params[6]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        params[0].Descriptor.ShaderRegister = 0;
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[1].Constants.ShaderRegister = 1;
        params[1].Constants.Num32BitValues = sizeof(MaterialConstants) / 4;
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[2].DescriptorTable.NumDescriptorRanges = 1;
        params[2].DescriptorTable.pDescriptorRanges = &bone_range;
        params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
        params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[3].DescriptorTable.NumDescriptorRanges = 1;
        params[3].DescriptorTable.pDescriptorRanges = &range;
        params[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        // A sampler table instead of a static sampler: some D3D12-on-Vulkan layers reject static samplers
        // combined with root constant buffers.
        params[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[4].DescriptorTable.NumDescriptorRanges = 1;
        params[4].DescriptorTable.pDescriptorRanges = &samp_range;
        params[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        params[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[5].DescriptorTable.NumDescriptorRanges = 1;
        params[5].DescriptorTable.pDescriptorRanges = &comp_range;
        params[5].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

        D3D12_ROOT_SIGNATURE_DESC desc{};
        desc.NumParameters = 6;
        desc.pParameters = params;
        desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

        ID3DBlob* blob = nullptr;
        ID3DBlob* err = nullptr;
        if (FAILED(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err))) {
            status = "root signature serialization failed";
            safe_release(err);
            return false;
        }
        const HRESULT hr = device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature),
                                                       (void**)&root_sig);
        safe_release(blob);
        safe_release(err);
        if (FAILED(hr)) {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "CreateRootSignature failed (0x%08lx)", (unsigned long)hr);
            status = buf;
            return false;
        }
        return true;
    }

    // key: bit0 cull back, bit1 blend, bit2 depth write, bit3 reverse z, bit4 flip winding
    ID3D12PipelineState* pso(uint32_t key) {
        if (auto it = psos.find(key); it != psos.end()) return it->second;

        static const D3D12_INPUT_ELEMENT_DESC layout[] = {
            {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
            {"NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
            {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 24, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
            {"BLENDINDICES", 0, DXGI_FORMAT_R16G16B16A16_UINT, 0, 32, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
            {"BLENDWEIGHT", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 40, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        };

        D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
        d.pRootSignature = root_sig;
        d.VS = {vs_blob->GetBufferPointer(), vs_blob->GetBufferSize()};
        d.PS = {ps_blob->GetBufferPointer(), ps_blob->GetBufferSize()};
        d.InputLayout = {layout, 5};
        d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        d.NumRenderTargets = 1;
        d.RTVFormats[0] = rtv_format;
        d.DSVFormat = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
        d.SampleDesc.Count = 1;
        d.SampleMask = 0xFFFFFFFF;

        d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        d.RasterizerState.CullMode = (key & 1) ? D3D12_CULL_MODE_BACK : D3D12_CULL_MODE_NONE;
        // glTF front faces are counter-clockwise; the game's projection keeps handedness.
        d.RasterizerState.FrontCounterClockwise = (key & 16) ? FALSE : TRUE;
        d.RasterizerState.DepthClipEnable = FALSE; // the game projection may map depth outside 0..1; clamp instead of dropping

        auto& bt = d.BlendState.RenderTarget[0];
        bt.RenderTargetWriteMask = (key & 32) ? 0 : (D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN | D3D12_COLOR_WRITE_ENABLE_BLUE);
        if (key & 2) {
            bt.BlendEnable = TRUE;
            bt.SrcBlend = D3D12_BLEND_SRC_ALPHA;
            bt.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
            bt.BlendOp = D3D12_BLEND_OP_ADD;
            bt.SrcBlendAlpha = D3D12_BLEND_ZERO;
            bt.DestBlendAlpha = D3D12_BLEND_ONE;
            bt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        } else {
            bt.SrcBlend = D3D12_BLEND_ONE;
            bt.DestBlend = D3D12_BLEND_ZERO;
            bt.BlendOp = D3D12_BLEND_OP_ADD;
            bt.SrcBlendAlpha = D3D12_BLEND_ONE;
            bt.DestBlendAlpha = D3D12_BLEND_ZERO;
            bt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        }
        bt.LogicOp = D3D12_LOGIC_OP_NOOP;

        d.DepthStencilState.DepthEnable = TRUE;
        d.DepthStencilState.DepthWriteMask = (key & 4) ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
        d.DepthStencilState.DepthFunc = (key & 8) ? D3D12_COMPARISON_FUNC_GREATER_EQUAL : D3D12_COMPARISON_FUNC_LESS_EQUAL;
        // stencil 1 = game UI on this pixel (see ps_uimask): the avatar is not drawn there
        d.DepthStencilState.StencilEnable = TRUE;
        d.DepthStencilState.StencilReadMask = 1;
        // stencil 2: the avatar was drawn on this pixel (written with stencil ref 2; used to check the UI copy)
        d.DepthStencilState.StencilWriteMask = 2;
        d.DepthStencilState.FrontFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_REPLACE, D3D12_COMPARISON_FUNC_EQUAL};
        d.DepthStencilState.BackFace = d.DepthStencilState.FrontFace;

        ID3D12PipelineState* p = nullptr;
        if (FAILED(device->CreateGraphicsPipelineState(&d, __uuidof(ID3D12PipelineState), (void**)&p))) {
            status = "CreateGraphicsPipelineState failed";
            p = nullptr;
        }
        psos[key] = p;
        return p;
    }

    bool init_device() {
        if (!compile_shaders() || !create_root_signature()) return false;

        for (auto& f : frames) {
            if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), (void**)&f.alloc))) {
                status = "CreateCommandAllocator failed";
                return false;
            }
        }
        if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, frames[0].alloc, nullptr, __uuidof(ID3D12GraphicsCommandList),
                                             (void**)&cmd))) {
            status = "CreateCommandList failed";
            return false;
        }
        cmd->Close();
        if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void**)&fence))) {
            status = "CreateFence failed";
            return false;
        }
        fence_event = CreateEventA(nullptr, FALSE, FALSE, nullptr);

        {
            D3D12_QUERY_HEAP_DESC qd{};
            qd.Type = D3D12_QUERY_HEAP_TYPE_OCCLUSION;
            qd.Count = kFrames * kQueries;
            if (FAILED(device->CreateQueryHeap(&qd, __uuidof(ID3D12QueryHeap), (void**)&query_heap))) query_heap = nullptr;
            query_readback = create_buffer(device, kFrames * kQueries * sizeof(uint64_t), D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
        }
        ring = create_buffer(device, kUploadRingSize * kFrames, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        if (!ring) {
            status = "upload ring allocation failed";
            return false;
        }
        D3D12_RANGE none{0, 0};
        ring->Map(0, &none, (void**)&ring_ptr);
        for (auto& t : bone_tex) {
            t = create_texture_resource((uint32_t)kMaxBones * 4, 1, 1, DXGI_FORMAT_R32G32B32A32_FLOAT);
            if (!t) {
                status = "bone texture allocation failed";
                return false;
            }
        }

        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        hd.NumDescriptors = 2; // back buffer, light map
        device->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void**)&rtv_heap);
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
        hd.NumDescriptors = 1;
        device->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void**)&dsv_heap);
        if (!rtv_heap || !dsv_heap) {
            status = "descriptor heap creation failed";
            return false;
        }
        {
            D3D12_DESCRIPTOR_HEAP_DESC sh{};
            sh.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
            sh.NumDescriptors = 1;
            sh.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            if (FAILED(device->CreateDescriptorHeap(&sh, __uuidof(ID3D12DescriptorHeap), (void**)&sampler_heap))) {
                status = "sampler heap creation failed";
                return false;
            }
            D3D12_SAMPLER_DESC sd{};
            sd.Filter = D3D12_FILTER_ANISOTROPIC;
            sd.AddressU = sd.AddressV = sd.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
            sd.MaxAnisotropy = 8;
            sd.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
            sd.MinLOD = 0.0f;
            sd.MaxLOD = D3D12_FLOAT32_MAX;
            device->CreateSampler(&sd, sampler_heap->GetCPUDescriptorHandleForHeapStart());
        }
        srv_inc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        rtv_inc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

        // 1x1 white texture and a 1x1 "far" depth texture used when the game's depth is unavailable
        const uint8_t white_px[4] = {255, 255, 255, 255};
        VrmImage w;
        w.width = w.height = 1;
        w.rgba.assign(white_px, white_px + 4);
        std::vector<ID3D12Resource*> uploads;
        if (!begin_upload()) return false;
        white = upload_texture(w, uploads);
        dummy_depth = create_dummy_depth(uploads);
        end_upload(uploads);
        if (!white || !dummy_depth) {
            status = "default texture creation failed";
            return false;
        }
        status = "ready";
        return true;
    }

    // --- one-shot upload helpers ---
    bool begin_upload() {
        wait_idle();
        if (FAILED(frames[0].alloc->Reset()) || FAILED(cmd->Reset(frames[0].alloc, nullptr))) {
            status = "command list reset failed";
            return false;
        }
        return true;
    }

    void end_upload(std::vector<ID3D12Resource*>& uploads) {
        cmd->Close();
        ID3D12CommandList* lists[] = {cmd};
        queue->ExecuteCommandLists(1, lists);
        wait_idle();
        for (auto& u : uploads) safe_release(u);
        uploads.clear();
    }

    ID3D12Resource* create_texture_resource(uint32_t w, uint32_t h, uint16_t mips, DXGI_FORMAT fmt) {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = w;
        rd.Height = h;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = mips;
        rd.Format = fmt;
        rd.SampleDesc.Count = 1;
        ID3D12Resource* tex = nullptr;
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                   __uuidof(ID3D12Resource), (void**)&tex))) {
            return nullptr;
        }
        return tex;
    }

    ID3D12Resource* upload_subresources(ID3D12Resource* tex, const std::vector<const uint8_t*>& data, const std::vector<std::pair<int, int>>& sizes,
                                        uint32_t bpp, std::vector<ID3D12Resource*>& uploads) {
        const auto desc = tex->GetDesc();
        const UINT n = (UINT)data.size();
        std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> fp(n);
        std::vector<UINT> rows(n);
        std::vector<UINT64> row_size(n);
        UINT64 total = 0;
        device->GetCopyableFootprints(&desc, 0, n, 0, fp.data(), rows.data(), row_size.data(), &total);
        ID3D12Resource* up = create_buffer(device, total, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        if (!up) {
            tex->Release();
            return nullptr;
        }
        uint8_t* mapped = nullptr;
        up->Map(0, nullptr, (void**)&mapped);
        for (UINT i = 0; i < n; ++i) {
            const size_t src_pitch = (size_t)sizes[i].first * bpp;
            for (UINT y = 0; y < rows[i]; ++y) {
                std::memcpy(mapped + fp[i].Offset + (size_t)y * fp[i].Footprint.RowPitch, data[i] + y * src_pitch, src_pitch);
            }
        }
        up->Unmap(0, nullptr);
        for (UINT i = 0; i < n; ++i) {
            D3D12_TEXTURE_COPY_LOCATION dst{};
            dst.pResource = tex;
            dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dst.SubresourceIndex = i;
            D3D12_TEXTURE_COPY_LOCATION src{};
            src.pResource = up;
            src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            src.PlacedFootprint = fp[i];
            cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        }
        auto b = transition(tex, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        cmd->ResourceBarrier(1, &b);
        uploads.push_back(up);
        return tex;
    }

    ID3D12Resource* upload_texture(const VrmImage& im, std::vector<ID3D12Resource*>& uploads) {
        std::vector<std::pair<int, int>> sizes;
        auto mips = build_mips(im, sizes);
        ID3D12Resource* tex = create_texture_resource(im.width, im.height, (uint16_t)mips.size(), DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
        if (!tex) return nullptr;
        std::vector<const uint8_t*> ptrs;
        for (auto& m : mips) ptrs.push_back(m.data());
        // keep mip data alive until the copy commands are recorded (they are copied into the upload buffer immediately)
        return upload_subresources(tex, ptrs, sizes, 4, uploads);
    }

    ID3D12Resource* create_dummy_depth(std::vector<ID3D12Resource*>& uploads) {
        ID3D12Resource* tex = create_texture_resource(1, 1, 1, DXGI_FORMAT_R32_FLOAT);
        if (!tex) return nullptr;
        static const float v = 0.0f;
        std::vector<const uint8_t*> ptrs{(const uint8_t*)&v};
        std::vector<std::pair<int, int>> sizes{{1, 1}};
        return upload_subresources(tex, ptrs, sizes, 4, uploads);
    }

    void write_srv(int slot, ID3D12Resource* tex, DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN) {
        D3D12_CPU_DESCRIPTOR_HANDLE h = srv_heap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += (SIZE_T)slot * srv_inc;
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        const auto desc = tex->GetDesc();
        sd.Format = fmt != DXGI_FORMAT_UNKNOWN ? fmt : desc.Format;
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2D.MipLevels = desc.MipLevels;
        device->CreateShaderResourceView(tex, &sd, h);
    }

    void bind_scene_depth(ID3D12Resource* scene_depth) {
        if (scene_depth == bound_scene_depth || !srv_heap) return;
        wait_idle(); // descriptors may be in use by in-flight frames
        ID3D12Resource* use = dummy_depth;
        DXGI_FORMAT fmt = DXGI_FORMAT_R32_FLOAT;
        if (scene_depth) {
            const DXGI_FORMAT f = srv_format_for_depth(scene_depth->GetDesc().Format);
            if (f != DXGI_FORMAT_UNKNOWN) {
                use = scene_depth;
                fmt = f;
            }
        }
        for (size_t m = 0; m < material_slots.size(); ++m) {
            D3D12_CPU_DESCRIPTOR_HANDLE h = srv_heap->GetCPUDescriptorHandleForHeapStart();
            h.ptr += (SIZE_T)(material_slots[m] + 3) * srv_inc;
            D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
            sd.Format = fmt;
            sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            sd.Texture2D.MipLevels = 1;
            device->CreateShaderResourceView(use, &sd, h);
        }
        if (bound_scene_depth) bound_scene_depth->Release();
        bound_scene_depth = scene_depth;
        if (bound_scene_depth) bound_scene_depth->AddRef();
    }

    bool ensure_targets(ID3D12Resource* bb) {
        const auto desc = bb->GetDesc();
        bb_w = (uint32_t)desc.Width;
        bb_h = desc.Height;
        const DXGI_FORMAT rf = rtv_format_for(desc.Format);
        bb_format = desc.Format;
        if (rf != rtv_format) {
            for (auto& [k, p] : psos) safe_release(p);
            psos.clear();
            rtv_format = rf;
        }
        if (depth && depth_w == bb_w && depth_h == bb_h) return true;
        wait_idle();
        safe_release(depth);
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = bb_w;
        rd.Height = bb_h;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
        rd.SampleDesc.Count = 1;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        D3D12_CLEAR_VALUE cv{};
        cv.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
        cv.DepthStencil.Depth = 0.0f;
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_DEPTH_WRITE, &cv,
                                                   __uuidof(ID3D12Resource), (void**)&depth))) {
            status = "depth buffer creation failed";
            return false;
        }
        depth_w = bb_w;
        depth_h = bb_h;
        D3D12_DEPTH_STENCIL_VIEW_DESC dd{};
        dd.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
        dd.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        device->CreateDepthStencilView(depth, &dd, dsv_heap->GetCPUDescriptorHandleForHeapStart());
        return true;
    }

    // returns GPU VA of the allocation
    D3D12_GPU_VIRTUAL_ADDRESS ring_alloc(const void* data, uint64_t size, uint64_t align = 256) {
        const uint64_t base = (uint64_t)frame_index * kUploadRingSize;
        uint64_t off = (ring_head + align - 1) & ~(align - 1);
        if (off + size > kUploadRingSize) return 0;
        std::memcpy(ring_ptr + base + off, data, size);
        ring_head = off + size;
        return ring->GetGPUVirtualAddress() + base + off;
    }
};

AvatarRenderer::AvatarRenderer() : m{std::make_unique<Impl>()} {}
AvatarRenderer::~AvatarRenderer() = default;

const std::string& AvatarRenderer::status() const { return m->status; }
std::string AvatarRenderer::check_status() const { return m->check_status; }
uint64_t AvatarRenderer::visible_pixels() const { return m->last_pixels; }
int AvatarRenderer::empty_probes() const { return m->empty_probes; }
std::string AvatarRenderer::ui_status() const { return m->ui_status; }
ID3D12Resource* AvatarRenderer::ui_rejected() const { return m->ui_rejected; }
uint32_t AvatarRenderer::backbuffer_width() const { return m->bb_w; }
uint32_t AvatarRenderer::backbuffer_height() const { return m->bb_h; }
bool AvatarRenderer::has_model() const { return m->model_loaded; }

bool AvatarRenderer::ensure_device(ID3D12Device* device, ID3D12CommandQueue* queue, IDXGISwapChain3* swapchain) {
    if (device == nullptr || queue == nullptr || swapchain == nullptr) {
        m->status = "game device not available";
        return false;
    }
    if (m->device_ok && device == m->device && queue == m->queue) {
        m->swapchain = swapchain;
        return true;
    }
    if (m->device != nullptr) {
        m->release_all();
    }
    m->device = device;
    m->queue = queue;
    m->swapchain = swapchain;
    m->device_ok = m->init_device();
    if (!m->device_ok) re::log_error("renderer init failed: %s", m->status.c_str());
    return m->device_ok;
}

void AvatarRenderer::on_device_reset() {
    if (!m->device_ok) return;
    m->wait_idle();
    m->release_swapchain_objects();
    m->ui_sc_checked = nullptr;
    uicap::reset();
    for (auto& b : m->cut_bad) b = 0;
    m->search_restart(0, "looking for the moment before the HUD (after a resize)");
}

void AvatarRenderer::clear_model() {
    if (m->device_ok) m->release_model();
}

bool AvatarRenderer::set_model(const VrmModel& model, std::string& error, const WeaponModel* weapon, int weapon_copies) {
    if (!m->device_ok) {
        error = "renderer not ready: " + m->status;
        return false;
    }
    if (model.palette.size() + 2 > kMaxBones) {
        error = "The avatar has " + std::to_string(model.palette.size()) + " skinning joints; at most " + std::to_string(kMaxBones) +
                " are supported. Reduce bones in VRoid Studio (e.g. fewer hair bones) and export again.";
        return false;
    }
    m->release_model();

    std::vector<ID3D12Resource*> uploads;
    if (!m->begin_upload()) {
        error = m->status;
        return false;
    }

    if (!weapon) weapon_copies = 0;
    const size_t img_base = model.images.size();
    const size_t mat_base = model.materials.size();
    // textures (the avatar's, then the weapon's)
    m->textures.assign(model.images.size() + (weapon ? weapon->images.size() : 0), nullptr);
    for (size_t i = 0; i < m->textures.size(); ++i) {
        const auto& im = i < img_base ? model.images[i] : weapon->images[i - img_base];
        if (im.rgba.empty() || im.width <= 0 || im.height <= 0) continue;
        m->textures[i] = m->upload_texture(im, uploads);
        // flush periodically to bound upload memory
        if (uploads.size() >= 8) {
            m->end_upload(uploads);
            if (!m->begin_upload()) {
                error = m->status;
                return false;
            }
        }
    }
    m->end_upload(uploads);

    // geometry (upload heap: small and simple); each copy of the weapon on its own palette entry after the avatar's
    std::vector<std::pair<const VrmPrimitive*, int>> all; // primitive, weapon copy (-1: the avatar)
    for (const auto& p : model.primitives) all.push_back({&p, -1});
    for (int c = 0; c < weapon_copies; ++c)
        for (const auto& p : weapon->primitives) all.push_back({&p, c});
    for (const auto& [pp, copy] : all) {
        const VrmPrimitive& p = *pp;
        Impl::Prim out;
        out.material = copy < 0 ? p.material : (p.material < 0 ? -1 : p.material + (int)mat_base);
        out.vertex_count = (uint32_t)p.vertices.size();
        out.index_count = (uint32_t)p.indices.size();
        const uint64_t vb_size = (uint64_t)p.vertices.size() * sizeof(Vertex);
        const uint64_t ib_size = (uint64_t)p.indices.size() * sizeof(uint32_t);
        out.vb = create_buffer(m->device, vb_size, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        out.ib = create_buffer(m->device, ib_size, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        if (!out.vb || !out.ib) {
            safe_release(out.vb);
            safe_release(out.ib);
            error = "out of GPU memory for the avatar mesh";
            m->release_model();
            return false;
        }
        Vertex* vp = nullptr;
        out.vb->Map(0, nullptr, (void**)&vp);
        for (size_t i = 0; i < p.vertices.size(); ++i) {
            const auto& s = p.vertices[i];
            auto& d = vp[i];
            std::memcpy(d.pos, s.pos, sizeof(d.pos));
            std::memcpy(d.nrm, s.normal, sizeof(d.nrm));
            std::memcpy(d.uv, s.uv, sizeof(d.uv));
            std::memcpy(d.joints, s.joints, sizeof(d.joints));
            std::memcpy(d.weights, s.weights, sizeof(d.weights));
            if (copy >= 0) {
                d.joints[0] = (uint16_t)(model.palette.size() + (size_t)copy);
                d.joints[1] = d.joints[2] = d.joints[3] = 0;
                d.weights[0] = 1.0f;
                d.weights[1] = d.weights[2] = d.weights[3] = 0.0f;
            }
        }
        out.vb->Unmap(0, nullptr);
        void* ip = nullptr;
        out.ib->Map(0, nullptr, &ip);
        std::memcpy(ip, p.indices.data(), ib_size);
        out.ib->Unmap(0, nullptr);
        m->prims.push_back(out);
    }

    // descriptor tables: one 4-slot table per material + one for "no material"
    m->materials = model.materials;
    if (weapon)
        for (VrmMaterial wm : weapon->materials) {
            if (wm.base_texture >= 0) wm.base_texture += (int)img_base;
            if (wm.shade_texture >= 0) wm.shade_texture += (int)img_base;
            if (wm.emissive_texture >= 0) wm.emissive_texture += (int)img_base;
            m->materials.push_back(wm);
        }
    const size_t tables = m->materials.size() + 1;
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = (UINT)(tables * 5 + 10 + kFrames + kFrames * 5 + kFrames * 2);
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(m->device->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void**)&m->srv_heap))) {
        error = "descriptor heap creation failed";
        m->release_model();
        return false;
    }
    m->material_slots.clear();
    auto tex_or_white = [&](int idx) -> ID3D12Resource* {
        if (idx >= 0 && (size_t)idx < m->textures.size() && m->textures[idx]) return m->textures[idx];
        return m->white;
    };
    for (size_t t = 0; t < tables; ++t) {
        const int slot = (int)(t * 5);
        m->material_slots.push_back(slot);
        const VrmMaterial* mat = t < m->materials.size() ? &m->materials[t] : nullptr;
        m->write_srv(slot + 0, tex_or_white(mat ? mat->base_texture : -1));
        m->write_srv(slot + 1, tex_or_white(mat ? mat->shade_texture : -1));
        m->write_srv(slot + 2, tex_or_white(mat ? mat->emissive_texture : -1));
        m->write_srv(slot + 3, m->dummy_depth, DXGI_FORMAT_R32_FLOAT);
    }
    m->env_pass_slot = (uint32_t)(tables * 5);
    m->ui_slot = (uint32_t)(tables * 5 + 10 + kFrames); // kFrames tables of 5, after the bone slots
    m->comp_slot = m->ui_slot + kFrames * 5;             // kFrames tables of 2
    m->bone_slot_base = (uint32_t)(tables * 5 + 10);
    m->write_env_descriptors();
    for (int i = 0; i < kFrames; ++i) m->write_srv((int)m->bone_slot_base + i, m->bone_tex[i]);
    m->bound_scene_depth = nullptr;
    m->palette_size = model.palette.size() + (size_t)weapon_copies;
    m->avatar_bones = model.palette.size();
    m->model_loaded = true;
    m->status = "avatar uploaded";
    return true;
}

void AvatarRenderer::render(const FrameData& f) {
    auto& s = *m;
    if (!s.device_ok || !s.model_loaded || !f.draw || f.palette.size() < s.avatar_bones || !s.swapchain) return;

    const UINT bb_index = s.swapchain->GetCurrentBackBufferIndex();
    ID3D12Resource* bb = nullptr;
    if (FAILED(s.swapchain->GetBuffer(bb_index, __uuidof(ID3D12Resource), (void**)&bb)) || !bb) return;
    if (!s.drew_at_cut) render_to(f, bb, D3D12_RESOURCE_STATE_PRESENT, kPassNormal);
    else if (s.cur_capture) render_to(f, bb, D3D12_RESOURCE_STATE_PRESENT, kPassMeasure); // check of the chosen cut
    bb->Release();
}

void AvatarRenderer::set_cut_drawer(uicap::DrawFn fn, void* ctx) {
    m->cut_fn = fn;
    m->cut_ctx = ctx;
}

bool AvatarRenderer::render_at_cut(const FrameData& f, ID3D12Resource* bb, int state) {
    return render_to(f, bb, state, kPassAtCut);
}

void AvatarRenderer::begin_present(bool ui_capture) {
    auto& s = *m;
    s.cur_capture = nullptr;
    s.cur_capture_bb = nullptr;
    s.cur_capture_cut = 0;
    s.drew_at_cut = false;
    if (!s.device_ok || !s.swapchain || !s.cmd) return;
    // the hooks also pair the game's frames with the mod's frame data, so they are installed either way
    uicap::install(s.cmd, s.queue);
    uicap::add_own_list(s.cmd);
    if (s.lum_cmd) uicap::add_own_list(s.lum_cmd);
    ID3D12Resource* bb = nullptr;
    if (FAILED(s.swapchain->GetBuffer(s.swapchain->GetCurrentBackBufferIndex(), __uuidof(ID3D12Resource), (void**)&bb))) bb = nullptr;
    if (bb) bb->Release(); // the swap chain keeps it; only compared
    const uicap::FrameInfo fi = uicap::next_present(bb);
    s.drew_at_cut = fi.drew;
    if (++s.cap_check % 60 == 1) {
        DXGI_SWAP_CHAIN_DESC scd{};
        if (SUCCEEDED(s.swapchain->GetDesc(&scd))) {
            std::vector<ID3D12Resource*> bufs;
            for (UINT i = 0; i < scd.BufferCount && i < 4; ++i) {
                ID3D12Resource* b = nullptr;
                if (SUCCEEDED(s.swapchain->GetBuffer(i, __uuidof(ID3D12Resource), (void**)&b)) && b) {
                    bufs.push_back(b);
                    b->Release(); // the swap chain keeps them
                }
            }
            uicap::set_buffers(bufs);
        }
    }
    uicap::set_enabled(ui_capture);
    if (!ui_capture) {
        // nothing is copied, compared or drawn in between: the hooks only pass the game's work on
        uicap::set_copy_cut(0);
        uicap::set_draw_cut(0, nullptr, nullptr);
        return;
    }
    ++s.present_count;
    s.frame_cuts = fi.cuts;
    if (fi.copy && bb) {
        s.cur_capture = fi.copy;
        s.cur_capture_bb = bb;
        s.cur_capture_cut = fi.copied_cut;
    }
    if (s.searching) {
        uicap::set_draw_cut(0, nullptr, nullptr);
        if (s.search_wait > 0) {
            --s.search_wait;
            uicap::set_copy_cut(0);
            return;
        }
        s.search_max = std::max(s.search_max, std::min(fi.cuts, uicap::kCuts));
        if (s.search_max == 0) {
            uicap::set_copy_cut(0);
            if (++s.search_missing > 120)
                s.search_restart(600, "off: the game was not seen drawing into the screen buffer (" + uicap::status() + ")");
            return;
        }
        if (s.search_cut > s.search_max) {
            s.search_finish();
            return;
        }
        uicap::set_copy_cut(s.search_cut);
        if (fi.copied_cut == s.search_cut) s.search_missing = 0;
        else if (++s.search_missing > 30) s.search_next(); // this cut does not come round (fewer lists now)
        return;
    }
    if (s.ui_way == 1) {
        uicap::set_draw_cut(s.ui_cut, s.cut_fn, s.cut_ctx);
        uicap::set_copy_cut(s.present_count % 8 == 0 ? s.ui_cut : 0); // checked every 8 frames
        s.no_draw = fi.drew ? 0 : s.no_draw + 1;
        if (s.no_draw > 120) {
            s.cut_bad[s.ui_cut] |= 1;
            s.search_restart(0, "the avatar could no longer be drawn at the chosen moment; searching again");
            uicap::set_draw_cut(0, nullptr, nullptr);
        }
    } else if (s.ui_way == 2) {
        uicap::set_draw_cut(0, nullptr, nullptr);
        uicap::set_copy_cut(s.ui_cut);
        if (fi.copied_cut == s.ui_cut) s.search_missing = 0;
        else if (++s.search_missing > 60) {
            s.cut_bad[s.ui_cut] |= 2;
            s.search_restart(0, "the UI layer copy is no longer made; searching again");
        }
    }
}

void AvatarRenderer::measure_frame() {
    auto& s = *m;
    if (!s.device_ok || !s.swapchain || !s.fence) return;
    if (++s.lum_counter % 6 != 0) return;
    const UINT box = Impl::kLumBox;
    const UINT pitch = box * 4; // 256: the required row alignment
    // read the oldest finished measurement
    const int slot = s.lum_slot;
    s.lum_slot ^= 1;
    if (s.lum_pending[slot]) {
        if (s.fence->GetCompletedValue() < s.lum_fence[slot]) return; // not done yet: try again later
        uint8_t* p = nullptr;
        D3D12_RANGE rr{0, (SIZE_T)pitch * box};
        if (SUCCEEDED(s.lum_rb[slot]->Map(0, &rr, (void**)&p)) && p) {
            const DXGI_FORMAT fmt = s.lum_format[slot];
            double sum = 0;
            float peak = 0;
            for (UINT i = 0; i < box * box; ++i) {
                const uint8_t* q = p + (size_t)i * 4;
                float r, g, b;
                if (fmt == DXGI_FORMAT_R10G10B10A2_UNORM || fmt == DXGI_FORMAT_R10G10B10A2_TYPELESS) {
                    uint32_t v;
                    std::memcpy(&v, q, 4);
                    r = (float)(v & 1023) / 1023.0f;
                    g = (float)((v >> 10) & 1023) / 1023.0f;
                    b = (float)((v >> 20) & 1023) / 1023.0f;
                } else {
                    r = q[0] / 255.0f;
                    g = q[1] / 255.0f;
                    b = q[2] / 255.0f;
                }
                const float l = std::max(r, std::max(g, b));
                sum += l;
                peak = std::max(peak, l);
            }
            s.frame_luma = (float)(sum / (box * box));
            s.frame_peak = peak;
            D3D12_RANGE none{0, 0};
            s.lum_rb[slot]->Unmap(0, &none);
        }
        s.lum_pending[slot] = false;
    }

    const UINT bb_index = s.swapchain->GetCurrentBackBufferIndex();
    ID3D12Resource* bb = nullptr;
    if (FAILED(s.swapchain->GetBuffer(bb_index, __uuidof(ID3D12Resource), (void**)&bb)) || !bb) return;
    const auto d = bb->GetDesc();
    const DXGI_FORMAT fmt = d.Format;
    const bool supported = fmt == DXGI_FORMAT_R8G8B8A8_UNORM || fmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || fmt == DXGI_FORMAT_R8G8B8A8_TYPELESS ||
                           fmt == DXGI_FORMAT_B8G8R8A8_UNORM || fmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB || fmt == DXGI_FORMAT_B8G8R8A8_TYPELESS ||
                           fmt == DXGI_FORMAT_R10G10B10A2_UNORM || fmt == DXGI_FORMAT_R10G10B10A2_TYPELESS;
    if (!supported || d.Width < box * 2 || d.Height < box * 2) {
        s.frame_luma = -1.0f; // unknown: never wait on it
        bb->Release();
        return;
    }
    if (!s.lum_cmd) {
        for (auto& a : s.lum_alloc) {
            if (FAILED(s.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), (void**)&a))) a = nullptr;
        }
        for (auto& r : s.lum_rb) r = create_buffer(s.device, (uint64_t)pitch * box, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
        if (s.lum_alloc[0] && s.lum_alloc[1] && s.lum_rb[0] && s.lum_rb[1] &&
            SUCCEEDED(s.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, s.lum_alloc[0], nullptr, __uuidof(ID3D12GraphicsCommandList),
                                                  (void**)&s.lum_cmd))) {
            s.lum_cmd->Close();
        } else {
            safe_release(s.lum_cmd);
        }
    }
    if (!s.lum_cmd || s.lum_pending[slot]) {
        bb->Release();
        return;
    }
    if (FAILED(s.lum_alloc[slot]->Reset()) || FAILED(s.lum_cmd->Reset(s.lum_alloc[slot], nullptr))) {
        bb->Release();
        return;
    }
    auto b0 = transition(bb, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE);
    s.lum_cmd->ResourceBarrier(1, &b0);
    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource = s.lum_rb[slot];
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint.Offset = 0;
    dst.PlacedFootprint.Footprint.Format = fmt;
    dst.PlacedFootprint.Footprint.Width = box;
    dst.PlacedFootprint.Footprint.Height = box;
    dst.PlacedFootprint.Footprint.Depth = 1;
    dst.PlacedFootprint.Footprint.RowPitch = pitch;
    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = bb;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = 0;
    const UINT x0 = (UINT)(d.Width / 2 - box / 2), y0 = d.Height / 2 - box / 2;
    D3D12_BOX sb{x0, y0, 0, x0 + box, y0 + box, 1};
    s.lum_cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, &sb);
    auto b1 = transition(bb, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT);
    s.lum_cmd->ResourceBarrier(1, &b1);
    s.lum_cmd->Close();
    ID3D12CommandList* lists[] = {s.lum_cmd};
    s.queue->ExecuteCommandLists(1, lists);
    s.lum_fence[slot] = ++s.fence_counter;
    s.queue->Signal(s.fence, s.lum_fence[slot]);
    s.lum_format[slot] = fmt;
    s.lum_pending[slot] = true;
    bb->Release();
}

float AvatarRenderer::frame_brightness() const { return m->frame_luma; }
float AvatarRenderer::frame_peak() const { return m->frame_peak; }

bool AvatarRenderer::render_to(const FrameData& f, ID3D12Resource* bb, int target_state, int pass) {
    auto& s = *m;
    if (!s.device_ok || !s.model_loaded || !f.draw || f.palette.size() < s.avatar_bones) return false;
    const auto rest_state = (D3D12_RESOURCE_STATES)target_state;
    if (!s.ensure_targets(bb)) {
        return false;
    }
    const bool at_cut = pass == kPassAtCut;
    const bool measure_only = pass == kPassMeasure;

    s.bind_scene_depth(f.occlusion ? f.scene_depth : nullptr);
    // A swap chain buffer holds an earlier finished frame (with the avatar in it): never a usable image before the
    // UI, and using it makes the avatar flicker between drawn and masked.
    if (f.scene_output && f.scene_output != s.ui_rejected && f.scene_output != s.ui_sc_checked && s.swapchain) {
        s.ui_sc_checked = f.scene_output;
        DXGI_SWAP_CHAIN_DESC scd{};
        if (SUCCEEDED(s.swapchain->GetDesc(&scd))) {
            for (UINT i = 0; i < scd.BufferCount && i < 8; ++i) {
                ID3D12Resource* b = nullptr;
                if (FAILED(s.swapchain->GetBuffer(i, __uuidof(ID3D12Resource), (void**)&b)) || !b) continue;
                const bool same = b == f.scene_output;
                b->Release();
                if (same) {
                    s.ui_rejected = f.scene_output;
                    s.ui_status = "off: the image found is the screen itself (an earlier frame), not the game's image before the UI";
                    break;
                }
            }
        }
    }
    // The copy of the screen buffer taken at a cut this frame (ui_capture): measured while the moment before the HUD
    // is searched or checked, and used as the game's UI layer (way 2).
    ID3D12Resource* capture = (!at_cut && f.ui_mask && s.cur_capture && s.cur_capture_bb == bb) ? s.cur_capture : nullptr;
    bool ui_active = capture && unorm_view_for(capture->GetDesc().Format) != DXGI_FORMAT_UNKNOWN &&
                     unorm_view_for(s.bb_format) != DXGI_FORMAT_UNKNOWN && s.get_mask_pso() != nullptr;
    if (ui_active && !s.ensure_env_targets()) ui_active = false;
    s.bind_ui_source(ui_active ? capture : nullptr, ui_active ? 1 : 0);
    const bool composite = ui_active && pass == kPassNormal && !s.searching && s.ui_way == 2 && s.cur_capture_cut == s.ui_cut;
    const bool measure = ui_active && (s.searching ? pass == kPassNormal : (measure_only || (composite && s.present_count % 8 == 0)));
    const bool measure_basic = measure && (s.searching || measure_only); // queries 4-6
    const bool measure_layer = measure && s.count_pso && (s.searching || composite); // queries 7-9
    const int ui_kind = s.searching ? 0 : measure_only ? 1 : 2;
    if (measure_only && !measure) return false;
    if (!at_cut) {
        if (!f.ui_mask) {
            s.ui_status = "off (setting)";
        } else if (capture && !ui_active && unorm_view_for(s.bb_format) == DXGI_FORMAT_UNKNOWN) {
            s.ui_status = "off: unsupported colour format (HDR output?) " + std::to_string((int)s.bb_format);
        } else {
            s.ui_status = s.cap_status + " [" + uicap::status() +
                          (s.cap_table.empty() ? std::string{}
                                               : "; last search, per cut counted back from the end of the frame: share of the screen "
                                                 "differing from the finished frame (and of the avatar), UI layer test (transparent / "
                                                 "opaque but not matching): " +
                                                     s.cap_table) +
                          "]";
        }
    }

    // frame context
    s.frame_index = (s.frame_index + 1) % kFrames;
    auto& fr = s.frames[s.frame_index];
    if (s.fence->GetCompletedValue() < fr.fence_value) {
        s.fence->SetEventOnCompletion(fr.fence_value, s.fence_event);
        WaitForSingleObject(s.fence_event, 1000);
    }
    if ((fr.probes > 0 || s.ui_probe_pending[s.frame_index]) && s.query_readback) {
        uint64_t* q = nullptr;
        const SIZE_T off = (SIZE_T)s.frame_index * Impl::kQueries * sizeof(uint64_t);
        D3D12_RANGE rr{off, off + Impl::kQueries * sizeof(uint64_t)};
        if (SUCCEEDED(s.query_readback->Map(0, &rr, (void**)&q)) && q) {
            const uint64_t* v = q + (size_t)s.frame_index * Impl::kQueries;
            if (fr.probes > 0) {
                const bool wd = fr.probes == 4;
                Impl::ProbeSample ps{v[0], wd ? v[1] : v[0], wd ? v[2] : 0, wd ? v[3] : 0};
                s.evaluate_probe(ps, wd);
            }
            if (s.ui_probe_pending[s.frame_index]) {
                const int fi = s.frame_index;
                s.evaluate_cut(s.ui_probe_kind[fi], s.ui_probe_cut[fi], v[4], s.ui_av_pending[fi], v[5], v[6], s.ui_layer_pending[fi], v[7], v[8], v[9]);
            }
            D3D12_RANGE none{0, 0};
            s.query_readback->Unmap(0, &none);
        }
    }
    fr.probes = 0;
    s.ui_probe_pending[s.frame_index] = false;
    s.ui_av_pending[s.frame_index] = false;
    s.ui_layer_pending[s.frame_index] = false;
    s.write_ui_table(s.frame_index);
    s.ring_head = 0;
    if (FAILED(fr.alloc->Reset()) || FAILED(s.cmd->Reset(fr.alloc, nullptr))) {
        return false;
    }

    // constants
    FrameConstants fc{};
    std::memcpy(fc.view_proj, f.view_proj.m, sizeof(fc.view_proj));
    fc.camera_pos[0] = f.camera_pos.x;
    fc.camera_pos[1] = f.camera_pos.y;
    fc.camera_pos[2] = f.camera_pos.z;
    const Vec3 ld = normalize(f.light_dir);
    fc.light_dir[0] = ld.x;
    fc.light_dir[1] = ld.y;
    fc.light_dir[2] = ld.z;
    fc.light[0] = f.brightness;
    fc.light[1] = f.ambient;
    fc.light[2] = f.shade_strength;
    fc.light[3] = composite ? 1.0f : 0.0f;
    fc.screen[0] = (float)s.bb_w;
    fc.screen[1] = (float)s.bb_h;
    if (s.bound_scene_depth) {
        const auto dd = s.bound_scene_depth->GetDesc();
        fc.screen[2] = (float)dd.Width;
        fc.screen[3] = (float)dd.Height;
    } else {
        fc.screen[2] = fc.screen[3] = 1.0f;
    }
    if (s.bound_scene_depth != s.probed_depth) {
        // new depth buffer: measure again
        s.probed_depth = s.bound_scene_depth;
        s.probe_samples.clear();
        s.depth_mode = 0;
    }
    const bool depth_usable = f.occlusion && s.bound_scene_depth;
    fc.flags[0] = (depth_usable && s.depth_mode != 2) ? 1.0f : 0.0f;
    // Surfaces just in front of the avatar (the weapon on the hunter's back) hide it with a tight margin. Only if
    // the hidden hunter still is in the game's depth (it would then hide most of the avatar) is a loose one used.
    const float tight_tol = 0.003f + f.depth_bias * 2.0f;
    const float loose_tol = 0.01f + f.depth_bias * 10.0f;
    fc.flags[1] = s.tight_margin ? Impl::kTightMargin : f.occlusion_margin;
    fc.depth_mode[0] = s.depth_mode == 1 ? 1.0f : 0.0f;
    fc.depth_mode[2] = f.proj_p10;
    fc.depth_mode[3] = f.proj_p14;
    fc.depth_mode[1] = 0.07f; // UI mask threshold
    fc.flags[2] = (is_srgb_format(s.bb_format) || s.rtv_format == DXGI_FORMAT_R16G16B16A16_FLOAT) ? 0.0f : 1.0f;
    fc.flags[3] = s.tight_margin ? tight_tol : loose_tol;
    const bool game_light = !measure_only && f.game_light && s.ensure_env_targets() && s.get_env_pso();
    fc.sun[0] = f.sun_color.x;
    fc.sun[1] = f.sun_color.y;
    fc.sun[2] = f.sun_color.z;
    fc.sun[3] = game_light ? 1.0f : 0.0f;
    fc.env[0] = f.env_exposure;
    fc.env[1] = f.env_saturation;
    fc.env[2] = s.env_w ? 1.0f / (float)s.env_w : 1.0f;
    fc.env[3] = s.env_h ? 1.0f / (float)s.env_h : 1.0f;
    const auto cb = s.ring_alloc(&fc, sizeof(fc));
    // weapon entries the frame does not have (no weapon in the hunter's hands yet) are zero: nothing is drawn
    std::vector<Mat4> padded;
    const Mat4* pal = f.palette.data();
    size_t bone_count = std::min<size_t>(f.palette.size(), kMaxBones);
    if (f.palette.size() < s.palette_size) {
        padded = f.palette;
        Mat4 zero{};
        std::memset(zero.m, 0, sizeof(zero.m));
        padded.resize(s.palette_size, zero);
        pal = padded.data();
        bone_count = std::min<size_t>(padded.size(), kMaxBones);
    }
    const auto bones = s.ring_alloc(pal, std::max<size_t>(bone_count, 1) * sizeof(Mat4), D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
    if (!cb || !bones) {
        s.cmd->Close();
        return false;
    }
    // depth self-check constants: 0 = no game depth, 1 = game depth as is, 2 = other depth direction
    const bool probe = !measure_only && s.query_heap && s.query_readback && (++s.probe_counter % 15) == 0;
    const int probe_count = probe ? (depth_usable ? 4 : 1) : 0;
    D3D12_GPU_VIRTUAL_ADDRESS probe_cb[4]{};
    for (int i = 0; i < probe_count; ++i) {
        FrameConstants pc = fc;
        pc.flags[0] = i == 0 ? 0.0f : 1.0f;
        pc.depth_mode[0] = i == 2 ? 1.0f : 0.0f;
        if (i == 3) { // the depth direction in use, with the tight margin
            pc.depth_mode[0] = s.depth_mode == 1 ? 1.0f : 0.0f;
            pc.flags[1] = Impl::kTightMargin;
            pc.flags[3] = tight_tol;
        } else {
            pc.flags[1] = f.occlusion_margin;
            pc.flags[3] = loose_tol;
        }
        probe_cb[i] = s.ring_alloc(&pc, sizeof(pc));
        if (!probe_cb[i]) {
            s.cmd->Close();
            return false;
        }
    }

    // render target view for this back buffer
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = s.rtv_heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_RENDER_TARGET_VIEW_DESC rd{};
    rd.Format = s.rtv_format;
    rd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    s.device->CreateRenderTargetView(bb, &rd, rtv);
    D3D12_CPU_DESCRIPTOR_HANDLE dsv = s.dsv_heap->GetCPUDescriptorHandleForHeapStart();

    // bone matrices: ring -> this frame's bone texture
    ID3D12Resource* bone_tex = s.bone_tex[s.frame_index];
    {
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = s.ring;
        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint.Offset = bones - s.ring->GetGPUVirtualAddress();
        src.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        src.PlacedFootprint.Footprint.Width = (UINT)std::max<size_t>(bone_count, 1) * 4;
        src.PlacedFootprint.Footprint.Height = 1;
        src.PlacedFootprint.Footprint.Depth = 1;
        src.PlacedFootprint.Footprint.RowPitch =
            (UINT)((src.PlacedFootprint.Footprint.Width * 16 + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) & ~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1));
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = bone_tex;
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.SubresourceIndex = 0;
        s.cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }

    ID3D12DescriptorHeap* heaps[] = {s.srv_heap, s.sampler_heap};
    auto bind_common = [&]() {
        s.cmd->SetGraphicsRootSignature(s.root_sig);
        s.cmd->SetDescriptorHeaps(2, heaps);
        s.cmd->SetGraphicsRootDescriptorTable(4, s.sampler_heap->GetGPUDescriptorHandleForHeapStart());
        s.cmd->SetGraphicsRootConstantBufferView(0, cb);
        D3D12_GPU_DESCRIPTOR_HANDLE bh = s.srv_heap->GetGPUDescriptorHandleForHeapStart();
        bh.ptr += (UINT64)(s.bone_slot_base + s.frame_index) * s.srv_inc;
        s.cmd->SetGraphicsRootDescriptorTable(2, bh);
        D3D12_GPU_DESCRIPTOR_HANDLE ch = s.srv_heap->GetGPUDescriptorHandleForHeapStart();
        ch.ptr += (UINT64)(s.comp_slot + (uint32_t)s.frame_index * 2) * s.srv_inc;
        s.cmd->SetGraphicsRootDescriptorTable(5, ch);
    };

    // barriers, leaving out transitions to the state a resource is already in (between the game's command lists the
    // screen buffer can already be a render target or a copy source)
    auto barriers = [&](std::initializer_list<D3D12_RESOURCE_BARRIER> l) {
        D3D12_RESOURCE_BARRIER v[4];
        UINT n = 0;
        for (const auto& x : l)
            if (x.Transition.StateBefore != x.Transition.StateAfter && n < 4) v[n++] = x;
        if (n) s.cmd->ResourceBarrier(n, v);
    };
    const bool copy_frame = game_light || ui_active;
    if (copy_frame) {
        // copy the game's finished frame (before the avatar is drawn): light map source and UI measurement input
        barriers({transition(bb, rest_state, D3D12_RESOURCE_STATE_COPY_SOURCE),
                  transition(bone_tex, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)});
        s.cmd->CopyResource(s.scene_copy, bb);
        if (game_light)
            barriers({transition(bb, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET),
                      transition(s.scene_copy, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
                      transition(s.env_rt, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET)});
        else
            barriers({transition(bb, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET),
                      transition(s.scene_copy, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE)});
    } else {
        barriers({transition(bb, rest_state, D3D12_RESOURCE_STATE_RENDER_TARGET),
                  transition(bone_tex, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)});
    }
    if (game_light) {
        // shrink the frame copy into the light map
        D3D12_CPU_DESCRIPTOR_HANDLE env_rtv = s.rtv_heap->GetCPUDescriptorHandleForHeapStart();
        env_rtv.ptr += s.rtv_inc;
        s.cmd->OMSetRenderTargets(1, &env_rtv, FALSE, nullptr);
        D3D12_VIEWPORT evp{0, 0, (float)s.env_w, (float)s.env_h, 0.0f, 1.0f};
        D3D12_RECT esc{0, 0, (LONG)s.env_w, (LONG)s.env_h};
        s.cmd->RSSetViewports(1, &evp);
        s.cmd->RSSetScissorRects(1, &esc);
        bind_common();
        s.cmd->SetPipelineState(s.env_pso);
        D3D12_GPU_DESCRIPTOR_HANDLE et = s.srv_heap->GetGPUDescriptorHandleForHeapStart();
        et.ptr += (UINT64)s.env_pass_slot * s.srv_inc;
        s.cmd->SetGraphicsRootDescriptorTable(3, et);
        s.cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        s.cmd->DrawInstanced(3, 1, 0, 0);
        D3D12_RESOURCE_BARRIER c2 = transition(s.env_rt, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        s.cmd->ResourceBarrier(1, &c2);
    }
    s.cmd->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
    s.cmd->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, f.reverse_z ? 0.0f : 1.0f, 0, 0, nullptr);
    s.cmd->OMSetStencilRef(0);

    D3D12_VIEWPORT vp{0, 0, (float)s.bb_w, (float)s.bb_h, 0.0f, 1.0f};
    D3D12_RECT sc{0, 0, (LONG)s.bb_w, (LONG)s.bb_h};
    s.cmd->RSSetViewports(1, &vp);
    s.cmd->RSSetScissorRects(1, &sc);
    bind_common();
    s.cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    // draw order: opaque/mask by render queue, then transparent by render queue
    std::vector<size_t> order(s.prims.size());
    for (size_t i = 0; i < order.size(); ++i) order[i] = i;
    auto queue_of = [&](size_t i) {
        const int mi = s.prims[i].material;
        return (mi >= 0 && (size_t)mi < s.materials.size()) ? s.materials[mi].render_queue : 2000;
    };
    std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) { return queue_of(a) < queue_of(b); });

    // see-through presets (glass) are drawn blended, after the opaque parts so what is behind them shows through
    auto see_through = [&](const Impl::Prim& p) {
        if (p.material < 0 || (size_t)p.material >= f.surfaces.size() || (size_t)p.material >= s.materials.size()) return false;
        return f.surfaces[p.material].opacity < 0.999f && s.materials[p.material].alpha_mode != AlphaMode::Blend;
    };
    std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
        const int qa = queue_of(a) + (see_through(s.prims[a]) ? 500 : 0), qb = queue_of(b) + (see_through(s.prims[b]) ? 500 : 0);
        return qa < qb;
    });

    auto draw_prims = [&](uint32_t extra_key, bool opaque_only) {
    for (size_t oi : order) {
        const auto& p = s.prims[oi];
        const VrmMaterial def{};
        const bool has_mat = p.material >= 0 && (size_t)p.material < s.materials.size();
        const VrmMaterial& mat = has_mat ? s.materials[p.material] : def;
        const int table = has_mat ? s.material_slots[p.material] : s.material_slots.back();

        const bool blend = mat.alpha_mode == AlphaMode::Blend || see_through(p);
        if (opaque_only && blend) continue;
        uint32_t key = 0;
        if (!mat.double_sided) key |= 1;
        if (blend) key |= 2;
        if (!blend || mat.z_write) key |= 4;
        if (f.reverse_z) key |= 8;
        if (f.flip_winding) key |= 16;
        key |= extra_key;
        ID3D12PipelineState* pso = s.pso(key);
        if (!pso) continue;
        s.cmd->SetPipelineState(pso);

        MaterialConstants mc{};
        std::memcpy(mc.base_color, mat.base_color, sizeof(mc.base_color));
        mc.shade_toony[0] = mat.shade_color[0];
        mc.shade_toony[1] = mat.shade_color[1];
        mc.shade_toony[2] = mat.shade_color[2];
        mc.shade_toony[3] = std::clamp(mat.shading_toony, 0.0f, 0.999f);
        mc.emissive_shift[0] = mat.emissive[0];
        mc.emissive_shift[1] = mat.emissive[1];
        mc.emissive_shift[2] = mat.emissive[2];
        mc.emissive_shift[3] = mat.shading_shift;
        mc.params[0] = (float)(int)mat.alpha_mode;
        mc.params[1] = mat.alpha_cutoff;
        mc.params[2] = mat.unlit ? 1.0f : 0.0f;
        {
            const SurfacePreset sp = (has_mat && (size_t)p.material < f.surfaces.size()) ? f.surfaces[p.material] : surface_presets()[0];
            if (sp.unlit) mc.params[2] = 1.0f;
            mc.surf0[0] = sp.toon;
            mc.surf0[1] = sp.roughness;
            mc.surf0[2] = sp.specular;
            mc.surf0[3] = sp.metal;
            mc.surf1[0] = sp.sheen;
            mc.surf1[1] = sp.subsurface;
            mc.surf2[0] = std::clamp(sp.opacity, 0.0f, 1.0f);
            mc.surf2[1] = std::string_view{sp.name} == "Glass" ? 1.0f : 0.0f;
        }
        s.cmd->SetGraphicsRoot32BitConstants(1, sizeof(mc) / 4, &mc, 0);

        D3D12_GPU_DESCRIPTOR_HANDLE th = s.srv_heap->GetGPUDescriptorHandleForHeapStart();
        th.ptr += (UINT64)table * s.srv_inc;
        s.cmd->SetGraphicsRootDescriptorTable(3, th);

        D3D12_VERTEX_BUFFER_VIEW vbv{p.vb->GetGPUVirtualAddress(), p.vertex_count * (UINT)sizeof(Vertex), (UINT)sizeof(Vertex)};
        D3D12_INDEX_BUFFER_VIEW ibv{p.ib->GetGPUVirtualAddress(), p.index_count * 4u, DXGI_FORMAT_R32_UINT};
        s.cmd->IASetVertexBuffers(0, 1, &vbv);
        s.cmd->IASetIndexBuffer(&ibv);
        s.cmd->DrawIndexedInstanced(p.index_count, 1, 0, 0, 0);
    }
    };

    // depth self-check (invisible: no color writes), then clear our depth for the real draw
    if (probe_count > 0) {
        const UINT q0 = (UINT)s.frame_index * Impl::kQueries;
        for (int i = 0; i < probe_count; ++i) {
            s.cmd->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, f.reverse_z ? 0.0f : 1.0f, 0, 0, nullptr);
            s.cmd->SetGraphicsRootConstantBufferView(0, probe_cb[i]);
            s.cmd->BeginQuery(s.query_heap, D3D12_QUERY_TYPE_OCCLUSION, q0 + i);
            draw_prims(32, false);
            s.cmd->EndQuery(s.query_heap, D3D12_QUERY_TYPE_OCCLUSION, q0 + i);
        }
        s.cmd->ResolveQueryData(s.query_heap, D3D12_QUERY_TYPE_OCCLUSION, q0, (UINT)probe_count, s.query_readback,
                                (UINT64)q0 * sizeof(uint64_t));
        fr.probes = probe_count;
        s.cmd->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, f.reverse_z ? 0.0f : 1.0f, 0, 0, nullptr);
        s.cmd->SetGraphicsRootConstantBufferView(0, cb);
    }
    // Measurements of the copy of the screen buffer (search and checks of the moment before the HUD): where the
    // finished frame differs from it, inside the avatar's outline too, and how it looks as a UI layer.
    D3D12_GPU_DESCRIPTOR_HANDLE ut = s.srv_heap->GetGPUDescriptorHandleForHeapStart();
    ut.ptr += (UINT64)(s.ui_slot + (uint32_t)s.frame_index * 5) * s.srv_inc;
    if (ui_active) {
        const auto cb0 = transition(capture, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        s.cmd->ResourceBarrier(1, &cb0);
    }
    const UINT qb = (UINT)s.frame_index * Impl::kQueries;
    auto counted = [&](UINT q, D3D12_GPU_VIRTUAL_ADDRESS c) {
        s.cmd->SetGraphicsRootConstantBufferView(0, c);
        s.cmd->BeginQuery(s.query_heap, D3D12_QUERY_TYPE_OCCLUSION, q);
        s.cmd->DrawInstanced(3, 1, 0, 0);
        s.cmd->EndQuery(s.query_heap, D3D12_QUERY_TYPE_OCCLUSION, q);
        s.cmd->ResolveQueryData(s.query_heap, D3D12_QUERY_TYPE_OCCLUSION, q, 1, s.query_readback, (UINT64)q * sizeof(uint64_t));
    };
    // the avatar's outline (where it passes the scenery check) into stencil bit 2
    const bool footprint = measure_basic && s.avmask_pso && s.query_heap;
    if (footprint) {
        s.cmd->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, f.reverse_z ? 0.0f : 1.0f, 0, 0, nullptr);
        s.cmd->OMSetStencilRef(2);
        s.cmd->SetGraphicsRootConstantBufferView(0, cb);
        draw_prims(32, false);
        s.cmd->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, f.reverse_z ? 0.0f : 1.0f, 0, 0, nullptr);
    }
    if (!measure_only) {
        s.cmd->SetGraphicsRootConstantBufferView(0, cb);
        s.cmd->OMSetStencilRef(2);
        draw_prims(0, false);
    }
    if (measure_basic && s.query_heap) {
        s.cmd->SetPipelineState(s.mask_pso);
        s.cmd->SetGraphicsRootDescriptorTable(3, ut);
        s.cmd->OMSetStencilRef(1);
        counted(qb + 4, cb);
    }
    if (footprint) {
        FrameConstants all = fc;
        all.depth_mode[1] = -1.0f; // nothing discarded: counts every pixel of the outline
        const auto cb_all = s.ring_alloc(&all, sizeof(all));
        if (cb_all) {
            s.cmd->SetPipelineState(s.avmask_pso);
            s.cmd->SetGraphicsRootDescriptorTable(3, ut);
            s.cmd->OMSetStencilRef(2);
            counted(qb + 5, cb);
            counted(qb + 6, cb_all);
            s.ui_av_pending[s.frame_index] = true;
        }
    }
    if (measure_layer && s.query_heap) {
        D3D12_GPU_VIRTUAL_ADDRESS tc[3]{};
        for (int k = 0; k < 3; ++k) {
            FrameConstants t = fc;
            t.flags[0] = (float)k;
            tc[k] = s.ring_alloc(&t, sizeof(t));
        }
        if (tc[0] && tc[1] && tc[2]) {
            s.cmd->SetPipelineState(s.count_pso);
            s.cmd->SetGraphicsRootDescriptorTable(3, ut);
            for (int k = 0; k < 3; ++k) counted(qb + 7 + k, tc[k]);
            s.ui_layer_pending[s.frame_index] = true;
        }
    }
    if (measure && s.query_heap) {
        s.ui_probe_pending[s.frame_index] = true;
        s.ui_probe_cut[s.frame_index] = s.cur_capture_cut; // the copy actually used
        s.ui_probe_kind[s.frame_index] = ui_kind;
    }
    if (ui_active) {
        const auto cb1 = transition(capture, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        s.cmd->ResourceBarrier(1, &cb1);
    }

    if (copy_frame)
        barriers({transition(bb, D3D12_RESOURCE_STATE_RENDER_TARGET, rest_state),
                  transition(bone_tex, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST),
                  transition(s.scene_copy, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST)});
    else
        barriers({transition(bb, D3D12_RESOURCE_STATE_RENDER_TARGET, rest_state),
                  transition(bone_tex, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST)});
    s.cmd->Close();
    ID3D12CommandList* lists[] = {s.cmd};
    s.queue->ExecuteCommandLists(1, lists);
    fr.fence_value = ++s.fence_counter;
    s.queue->Signal(s.fence, fr.fence_value);
    return true;
}

} // namespace vam
