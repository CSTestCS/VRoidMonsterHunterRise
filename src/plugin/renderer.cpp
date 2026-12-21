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
    float4 g_light;          // x: brightness, y: ambient, z: shade strength, w: UI mask from the UI layer's alpha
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

// ---- UI mask: where the finished frame differs from the game's image before the UI was drawn, there is UI.
// g_base = copy of the finished frame, g_shade = the game's image before the UI (may be lower resolution).
// A pixel counts as UI when it is outside the colour range of the 3x3 neighbourhood of the pre-UI image (so
// upscaling and sharpening do not count). Writes stencil 1 there; the avatar is not drawn on those pixels.
// With g_light.w = 1, g_shade is instead the game's UI layer itself (transparent where there is no UI): its
// alpha is the mask.
float4 ps_uimask(FSOut i) : SV_Target {
    int2 p = int2(i.pos.xy);
    float3 b = g_base.Load(int3(p, 0)).rgb;
    uint ow, oh;
    g_shade.GetDimensions(ow, oh);
    int2 c = int2(i.uv * float2(ow, oh));
    if (g_light.w > 0.5) {
        float a = 0.0;
        for (int ay = -1; ay <= 1; ++ay) {
            for (int ax = -1; ax <= 1; ++ax) {
                int2 q = clamp(c + int2(ax, ay), int2(0, 0), int2((int)ow - 1, (int)oh - 1));
                a = max(a, g_shade.Load(int3(q, 0)).a);
            }
        }
        if (a < 0.02) discard;
        return float4(0, 0, 0, 0);
    }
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
    ID3D12PipelineState* mask_pso{};
    bool mask_pso_failed{false};

    // UI layering: the game's image before its UI, and the verdict on it
    uint32_t ui_slot{0};                 // kFrames 5-slot tables: frame copy, pre-UI image, white, dummy depth, white
    ID3D12Resource* bound_ui_source{};
    ID3D12Resource* ui_rejected{};       // not AddRef'd: only compared
    std::vector<double> ui_samples;
    int ui_mode{0};
    ID3D12Resource* ui_sc_checked{}; // last image compared with the swap chain buffers (not AddRef'd)
    uintptr_t ui_family{0};          // what bound_ui_source is (the captures of the different buffers count as one)
    // HUD capture (ui_capture.hpp): this frame's copy of the screen from before the HUD pass
    ID3D12Resource* cur_capture{};
    ID3D12Resource* cur_capture_bb{};
    int cur_capture_slot{-1};
    // Which pass boundary's copy is the picture before the HUD: found by trying them one after the other (search),
    // then kept and re-checked.
    int cap_slot{0};
    bool cap_selected{false};
    int cap_wait{0};                     // presents until the search starts (again)
    int cap_missing{0};                  // presents in a row without a copy at cap_slot
    int cap_boundaries{0};               // pass boundaries on the screen buffer in the last frame
    int cap_max_boundaries{0};           // most seen during this search
    uint32_t cap_check{0};
    double cap_sum[uicap::kSlots]{};
    int cap_n[uicap::kSlots]{};
    double cap_av_sum[uicap::kSlots]{};  // share of the avatar the copy would hide
    double cap_in_sum[uicap::kSlots]{};  // share of the differing pixels that are inside the avatar
    int cap_av_n[uicap::kSlots]{};
    std::vector<std::pair<double, double>> av_samples;
    bool cap_bad[uicap::kSlots]{};       // chosen once and found wrong later: skipped
    int ui_probe_slot[kFrames]{};        // the slot whose copy the frame's UI measurement used (-1: not a copy)
    std::string cap_status{"looking for the picture before the HUD"};
    std::string cap_table;               // the last search's measurements (for status.json)

    void cap_restart(int wait, const std::string& why) {
        cap_selected = false;
        cap_slot = 0;
        cap_missing = 0;
        cap_wait = wait;
        cap_max_boundaries = 0;
        for (int k = 0; k < uicap::kSlots; ++k) cap_sum[k] = 0, cap_n[k] = 0, cap_av_sum[k] = 0, cap_in_sum[k] = 0, cap_av_n[k] = 0;
        ui_samples.clear();
        av_samples.clear();
        cap_status = why;
    }
    void cap_next_slot() {
        cap_missing = 0;
        ++cap_slot;
        while (cap_slot < uicap::kSlots && cap_bad[cap_slot]) ++cap_slot;
        if (cap_slot < uicap::kSlots && cap_slot < std::max(cap_max_boundaries, 1)) return;
        cap_finish();
    }
    // The finished frame = the picture before the HUD + HUD elements drawn over it. So from the boundary just before
    // the HUD on, the share of the screen that differs from the finished frame can only shrink, pass by pass, down to
    // nothing. Before that boundary (scene not composed yet, or the buffer still holding an old frame) it is anything.
    // The choice: the earliest boundary from which the share never grows again, and which still differs a little.
    void cap_finish() {
        const int n = std::min(uicap::kSlots, std::max(cap_max_boundaries, 1));
        double a[uicap::kSlots];
        bool have[uicap::kSlots];
        bool stale[uicap::kSlots];
        cap_table.clear();
        for (int k = 0; k < n; ++k) {
            have[k] = cap_n[k] > 0;
            a[k] = have[k] ? cap_sum[k] / cap_n[k] : 0.0;
            const double av = cap_av_n[k] ? cap_av_sum[k] / cap_av_n[k] : -1.0;
            const double in = cap_av_n[k] ? cap_in_sum[k] / cap_av_n[k] : 0.0;
            stale[k] = av >= 0 && looks_stale(av, in);
            char b[64];
            if (!have[k]) std::snprintf(b, sizeof b, "%s#%d -", cap_table.empty() ? "" : ", ", k);
            else if (av < 0) std::snprintf(b, sizeof b, "%s#%d %.1f%%", cap_table.empty() ? "" : ", ", k, a[k] * 100.0);
            else std::snprintf(b, sizeof b, "%s#%d %.1f%% (avatar %.0f%%)%s", cap_table.empty() ? "" : ", ", k, a[k] * 100.0, av * 100.0,
                               stale[k] ? " old frame" : "");
            cap_table += b;
        }
        int best = -1;
        bool ok_after = true; // the share never grows from the next measured boundary on
        double next = 0.0;    // the share at the next measured boundary
        bool have_next = false;
        for (int k = n - 1; k >= 0; --k) {
            if (!have[k]) continue;
            const bool ok_here = ok_after && (!have_next || a[k] + 0.005 + 0.15 * a[k] >= next);
            if (ok_here && !cap_bad[k] && !stale[k] && a[k] > 0.002 && a[k] < 0.9) best = k;
            ok_after = ok_here;
            next = a[k];
            have_next = true;
        }
        if (best >= 0) {
            cap_selected = true;
            cap_slot = best;
            cap_missing = 0;
            ui_samples.clear();
            cap_status = "on, screen copy before the HUD (pass " + std::to_string(best) + ")";
        } else if (cap_table.find('%') == std::string::npos) {
            cap_restart(600, "off: no copy of the screen could be taken (" + uicap::status() + ")");
        } else {
            cap_restart(300, cap_table.find("old frame") != std::string::npos
                                 ? "waiting: the usable copies held an earlier frame (they would hide the avatar); trying again"
                                 : "waiting: no copy showed the HUD yet; trying again (the HUD must be on screen)");
        }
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
    // occlusion queries per frame: 0-3 depth self-check, 4 UI mask, 5 UI mask inside the avatar, 6 avatar pixels
    static constexpr int kQueries = 7;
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

    // A copy that still holds an earlier finished frame (with the avatar drawn into it): it differs from the new
    // frame mostly inside the avatar. (A HUD panel over the avatar differs inside it too, but mostly elsewhere.)
    static bool looks_stale(double av_frac, double inside_share) { return av_frac > 0.3 && inside_share > 0.6; }

    void evaluate_capture(int slot, uint64_t ui_pixels, bool have_av, uint64_t av_diff, uint64_t av_pixels) {
        const double screen = (double)std::max<uint64_t>((uint64_t)bb_w * bb_h, 1);
        const double frac = (double)ui_pixels / screen;
        if (slot < 0 || slot >= uicap::kSlots || slot != cap_slot) return; // measured with an earlier choice
        const bool av_ok = have_av && av_pixels >= 300;
        const double av_frac = av_ok ? (double)av_diff / (double)av_pixels : 0.0;
        const double inside = av_ok && ui_pixels > 0 ? std::min(1.0, (double)av_diff / (double)ui_pixels) : 0.0;
        if (!cap_selected) {
            cap_sum[slot] += frac;
            if (av_ok) {
                cap_av_sum[slot] += av_frac;
                cap_in_sum[slot] += inside;
                ++cap_av_n[slot];
            }
            if (++cap_n[slot] >= 3) cap_next_slot();
            if (!cap_selected && cap_wait == 0)
                cap_status = "searching for the picture before the HUD (pass " + std::to_string(cap_slot) + " of " +
                             std::to_string(cap_max_boundaries) + ")";
            return;
        }
        ui_samples.push_back(frac);
        if (ui_samples.size() > 6) ui_samples.erase(ui_samples.begin());
        if (av_ok) {
            av_samples.push_back({looks_stale(av_frac, inside) ? 1.0 : 0.0, av_frac});
            if (av_samples.size() > 6) av_samples.erase(av_samples.begin());
        }
        double avg = 0;
        for (double v : ui_samples) avg += v;
        avg /= (double)ui_samples.size();
        double aa = 0, ai = 0;
        for (const auto& v : av_samples) aa += v.first, ai += v.second;
        if (!av_samples.empty()) aa /= (double)av_samples.size(), ai /= (double)av_samples.size();
        if (ui_samples.size() >= 6 && avg > 0.9) {
            cap_bad[cap_slot] = true;
            cap_restart(0, "the chosen copy stopped matching the screen; searching again");
            return;
        }
        // An old frame in the copy hides the avatar every other frame (the next copy then holds a frame without it):
        // 2 of the last 6 checks are enough. A copy taken before the HUD does not look like this.
        if (av_samples.size() >= 6 && aa >= 0.3) {
            cap_bad[cap_slot] = true;
            cap_restart(0, "the chosen copy held an earlier frame (it would hide the avatar); searching again");
            return;
        }
        char b[160];
        std::snprintf(b, sizeof b, "on, screen copy before the HUD (pass %d, %.0f%% of the screen is UI, %.0f%% of the avatar under UI)",
                      cap_slot, frac * 100.0, av_ok ? av_frac * 100.0 : 0.0);
        cap_status = b;
    }

    void evaluate_ui(uint64_t ui_pixels) {
        const double screen = (double)std::max<uint64_t>((uint64_t)bb_w * bb_h, 1);
        const double frac = (double)ui_pixels / screen;
        ui_samples.push_back(frac);
        if (ui_samples.size() > 8) ui_samples.erase(ui_samples.begin());
        double avg = 0;
        for (double v : ui_samples) avg += v;
        avg /= (double)ui_samples.size();
        char buf[200];
        if (ui_family == 1) {
            ui_status = cap_status;
            return; // copies: see evaluate_capture
        } else if (ui_samples.size() >= 4 && avg > 0.45 && ui_mode == 0) {
            // most of the screen "differs": maybe this is the UI layer itself (transparent where there is no UI)
            ui_mode = 1;
            ui_samples.clear();
            std::snprintf(buf, sizeof buf, "testing the image as the game's UI layer");
        } else if (ui_samples.size() >= 4 && avg > 0.45) {
            // neither the game's image before the UI nor a UI layer
            ui_rejected = bound_ui_source;
            std::snprintf(buf, sizeof buf, "off: the image found did not match the screen (%.0f%% differed)", avg * 100.0);
        } else {
            std::snprintf(buf, sizeof buf, "on, %s (%.0f%% of the screen is UI)", ui_mode ? "UI layer" : "image before the UI", frac * 100.0);
        }
        ui_status = buf;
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

        D3D12_ROOT_PARAMETER params[5]{};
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

        D3D12_ROOT_SIGNATURE_DESC desc{};
        desc.NumParameters = 5;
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
    m->cap_restart(0, "looking for the picture before the HUD (after a resize)");
    for (bool& b : m->cap_bad) b = false;
}

void AvatarRenderer::clear_model() {
    if (m->device_ok) m->release_model();
}

bool AvatarRenderer::set_model(const VrmModel& model, std::string& error) {
    if (!m->device_ok) {
        error = "renderer not ready: " + m->status;
        return false;
    }
    if (model.palette.size() > kMaxBones) {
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

    // textures
    m->textures.assign(model.images.size(), nullptr);
    for (size_t i = 0; i < model.images.size(); ++i) {
        const auto& im = model.images[i];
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

    // geometry (upload heap: small and simple)
    for (const auto& p : model.primitives) {
        Impl::Prim out;
        out.material = p.material;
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
    const size_t tables = m->materials.size() + 1;
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = (UINT)(tables * 5 + 10 + kFrames + kFrames * 5);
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
    m->bone_slot_base = (uint32_t)(tables * 5 + 10);
    m->write_env_descriptors();
    for (int i = 0; i < kFrames; ++i) m->write_srv((int)m->bone_slot_base + i, m->bone_tex[i]);
    m->bound_scene_depth = nullptr;
    m->palette_size = model.palette.size();
    m->model_loaded = true;
    m->status = "avatar uploaded";
    return true;
}

void AvatarRenderer::render(const FrameData& f) {
    auto& s = *m;
    if (!s.device_ok || !s.model_loaded || !f.draw || f.palette.size() != s.palette_size || !s.swapchain) return;

    const UINT bb_index = s.swapchain->GetCurrentBackBufferIndex();
    ID3D12Resource* bb = nullptr;
    if (FAILED(s.swapchain->GetBuffer(bb_index, __uuidof(ID3D12Resource), (void**)&bb)) || !bb) return;
    render_to(f, bb, D3D12_RESOURCE_STATE_PRESENT);
    bb->Release();
}

void AvatarRenderer::begin_present(bool ui_capture) {
    auto& s = *m;
    s.cur_capture = nullptr;
    s.cur_capture_bb = nullptr;
    if (!s.device_ok || !s.swapchain || !s.cmd) return;
    // the hooks also pair the game's frames with the mod's frame data, so they are installed either way
    uicap::install(s.cmd);
    uicap::add_own_list(s.cmd);
    if (s.lum_cmd) uicap::add_own_list(s.lum_cmd);
    uicap::next_present();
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
        uicap::set_only_slot(-1);
        return;
    }
    if (s.cap_wait > 0) {
        --s.cap_wait;
        uicap::set_only_slot(-1);
        return;
    }
    uicap::set_only_slot(s.cap_slot);
    ID3D12Resource* bb = nullptr;
    if (FAILED(s.swapchain->GetBuffer(s.swapchain->GetCurrentBackBufferIndex(), __uuidof(ID3D12Resource), (void**)&bb)) || !bb) return;
    s.cur_capture = uicap::take_capture(s.device, bb, s.cap_slot, s.cap_boundaries);
    s.cur_capture_slot = s.cap_slot;
    s.cur_capture_bb = bb;
    bb->Release(); // only compared
    s.cap_max_boundaries = std::max(s.cap_max_boundaries, std::min(s.cap_boundaries, uicap::kSlots));
    if (s.cur_capture) {
        s.cap_missing = 0;
    } else if (++s.cap_missing > 20) {
        if (s.cap_selected) {
            s.cap_restart(0, "the copy is no longer made; searching again");
        } else if (s.cap_max_boundaries == 0) {
            s.cap_restart(600, "off: the game did not draw into the screen buffer in a way the mod could copy (" + uicap::status() + ")");
        } else {
            s.cap_next_slot(); // the game has fewer passes than this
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

void AvatarRenderer::render_to(const FrameData& f, ID3D12Resource* bb, int target_state) {
    auto& s = *m;
    if (!s.device_ok || !s.model_loaded || !f.draw || f.palette.size() != s.palette_size) return;
    const auto rest_state = (D3D12_RESOURCE_STATES)target_state;
    if (!s.ensure_targets(bb)) {
        return;
    }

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
    // UI layering needs the game's image before the UI, a copy of the finished frame and the mask pipeline
    // Prefer the mod's own copy of the screen from before the HUD pass (ui_capture), else an image the game keeps.
    ID3D12Resource* capture = (f.ui_mask && s.cur_capture && s.cur_capture_bb == bb) ? s.cur_capture : nullptr;
    ID3D12Resource* ui_src = capture ? capture : f.scene_output;
    bool ui_active = f.ui_mask && ui_src && (capture || f.scene_output != s.ui_rejected) &&
                     unorm_view_for(ui_src->GetDesc().Format) != DXGI_FORMAT_UNKNOWN &&
                     unorm_view_for(s.bb_format) != DXGI_FORMAT_UNKNOWN && s.get_mask_pso() != nullptr;
    if (ui_active && !s.ensure_env_targets()) ui_active = false;
    s.bind_ui_source(ui_active ? ui_src : nullptr, !ui_active ? 0 : capture ? 1 : (uintptr_t)ui_src);
    if (!f.ui_mask) {
        s.ui_status = "off (setting)";
    } else if (capture || !f.scene_output) {
        s.ui_status = s.cap_status + " [" + uicap::status() + "; " + std::to_string(s.cap_boundaries) + " passes on the screen buffer" +
                      (s.cap_table.empty() ? std::string{} : "; last search, share of the screen differing per pass: " + s.cap_table) + "]";
    } else if (f.scene_output == s.ui_rejected) {
        // keep the rejection message
    } else if (unorm_view_for(f.scene_output->GetDesc().Format) == DXGI_FORMAT_UNKNOWN ||
               unorm_view_for(s.bb_format) == DXGI_FORMAT_UNKNOWN) {
        s.ui_status = "off: unsupported colour format (HDR output?) " + std::to_string((int)f.scene_output->GetDesc().Format) + "/" +
                      std::to_string((int)s.bb_format);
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
                if (s.ui_probe_slot[s.frame_index] >= 0)
                    s.evaluate_capture(s.ui_probe_slot[s.frame_index], v[4], s.ui_av_pending[s.frame_index], v[5], v[6]);
                else
                    s.evaluate_ui(v[4]);
            }
            D3D12_RANGE none{0, 0};
            s.query_readback->Unmap(0, &none);
        }
    }
    fr.probes = 0;
    s.ui_probe_pending[s.frame_index] = false;
    s.ui_av_pending[s.frame_index] = false;
    if (ui_active) s.write_ui_table(s.frame_index);
    s.ring_head = 0;
    if (FAILED(fr.alloc->Reset()) || FAILED(s.cmd->Reset(fr.alloc, nullptr))) {
        return;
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
    fc.light[3] = s.ui_mode == 1 ? 1.0f : 0.0f;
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
    const bool game_light = f.game_light && s.ensure_env_targets() && s.get_env_pso();
    fc.sun[0] = f.sun_color.x;
    fc.sun[1] = f.sun_color.y;
    fc.sun[2] = f.sun_color.z;
    fc.sun[3] = game_light ? 1.0f : 0.0f;
    fc.env[0] = f.env_exposure;
    fc.env[1] = f.env_saturation;
    fc.env[2] = s.env_w ? 1.0f / (float)s.env_w : 1.0f;
    fc.env[3] = s.env_h ? 1.0f / (float)s.env_h : 1.0f;
    const auto cb = s.ring_alloc(&fc, sizeof(fc));
    const size_t bone_count = std::min<size_t>(f.palette.size(), kMaxBones);
    const auto bones = s.ring_alloc(f.palette.data(), std::max<size_t>(bone_count, 1) * sizeof(Mat4), D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
    if (!cb || !bones) {
        s.cmd->Close();
        return;
    }
    // depth self-check constants: 0 = no game depth, 1 = game depth as is, 2 = other depth direction
    const bool probe = s.query_heap && s.query_readback && (++s.probe_counter % 15) == 0;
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
            return;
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
    };

    const bool copy_frame = game_light || ui_active;
    if (copy_frame) {
        // copy the game's finished frame (before the avatar is drawn): light map source and UI mask input
        D3D12_RESOURCE_BARRIER c0[2] = {transition(bb, rest_state, D3D12_RESOURCE_STATE_COPY_SOURCE),
                                        transition(bone_tex, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)};
        s.cmd->ResourceBarrier(2, c0);
        s.cmd->CopyResource(s.scene_copy, bb);
        D3D12_RESOURCE_BARRIER c1[3] = {transition(bb, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET),
                                        transition(s.scene_copy, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
                                        transition(s.env_rt, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET)};
        s.cmd->ResourceBarrier(game_light ? 3 : 2, c1);
    } else {
        D3D12_RESOURCE_BARRIER b0[2] = {transition(bb, rest_state, D3D12_RESOURCE_STATE_RENDER_TARGET),
                                        transition(bone_tex, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)};
        s.cmd->ResourceBarrier(2, b0);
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
    // UI mask: stencil 1 where the game's UI is (the avatar's pipelines only draw where stencil is 0). While the
    // copies are still being tried, the mask is only measured (after the avatar is drawn), not used.
    const bool cap_searching = capture != nullptr && !s.cap_selected;
    const bool measure = ui_active && (probe || capture != nullptr); // copies: every frame
    D3D12_GPU_DESCRIPTOR_HANDLE ut = s.srv_heap->GetGPUDescriptorHandleForHeapStart();
    ut.ptr += (UINT64)(s.ui_slot + (uint32_t)s.frame_index * 5) * s.srv_inc;
    if (ui_active && capture) {
        const auto cb0 = transition(capture, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        s.cmd->ResourceBarrier(1, &cb0);
    }
    // the avatar's outline (where it passes the scenery check) into stencil bit 2, for checking the copy
    const bool footprint = ui_active && capture && s.avmask_pso && measure;
    if (footprint) {
        s.cmd->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, f.reverse_z ? 0.0f : 1.0f, 0, 0, nullptr);
        s.cmd->OMSetStencilRef(2);
        s.cmd->SetGraphicsRootConstantBufferView(0, cb);
        draw_prims(32, false);
        s.cmd->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, f.reverse_z ? 0.0f : 1.0f, 0, 0, nullptr);
    }
    auto mask_pass = [&]() {
        s.cmd->SetPipelineState(s.mask_pso);
        s.cmd->SetGraphicsRootConstantBufferView(0, cb);
        s.cmd->SetGraphicsRootDescriptorTable(3, ut);
        s.cmd->OMSetStencilRef(1);
        const UINT qi = (UINT)s.frame_index * Impl::kQueries + 4;
        if (measure) s.cmd->BeginQuery(s.query_heap, D3D12_QUERY_TYPE_OCCLUSION, qi);
        s.cmd->DrawInstanced(3, 1, 0, 0);
        if (measure) {
            s.cmd->EndQuery(s.query_heap, D3D12_QUERY_TYPE_OCCLUSION, qi);
            s.cmd->ResolveQueryData(s.query_heap, D3D12_QUERY_TYPE_OCCLUSION, qi, 1, s.query_readback, (UINT64)qi * sizeof(uint64_t));
            s.ui_probe_pending[s.frame_index] = true;
            s.ui_probe_slot[s.frame_index] = capture ? s.cur_capture_slot : -1; // the copy actually used
        }
    };
    if (ui_active && !cap_searching) mask_pass();
    s.cmd->SetGraphicsRootConstantBufferView(0, cb);
    s.cmd->OMSetStencilRef(2); // drawn where stencil bit 1 is clear
    draw_prims(0, false);
    if (ui_active && cap_searching) mask_pass(); // measured only: the avatar is already drawn
    // A copy still holding an earlier finished frame contains the avatar drawn into it then, so it differs from the
    // new frame mostly inside the avatar's outline. Count the differing pixels inside the outline, and the outline.
    if (footprint) {
        FrameConstants all = fc;
        all.depth_mode[1] = -1.0f; // nothing discarded: counts every pixel of the outline
        const auto cb_all = s.ring_alloc(&all, sizeof(all));
        if (cb_all) {
            s.cmd->SetPipelineState(s.avmask_pso);
            s.cmd->SetGraphicsRootDescriptorTable(3, ut);
            s.cmd->OMSetStencilRef(2);
            const UINT q5 = (UINT)s.frame_index * Impl::kQueries + 5;
            s.cmd->SetGraphicsRootConstantBufferView(0, cb);
            s.cmd->BeginQuery(s.query_heap, D3D12_QUERY_TYPE_OCCLUSION, q5);
            s.cmd->DrawInstanced(3, 1, 0, 0);
            s.cmd->EndQuery(s.query_heap, D3D12_QUERY_TYPE_OCCLUSION, q5);
            s.cmd->SetGraphicsRootConstantBufferView(0, cb_all);
            s.cmd->BeginQuery(s.query_heap, D3D12_QUERY_TYPE_OCCLUSION, q5 + 1);
            s.cmd->DrawInstanced(3, 1, 0, 0);
            s.cmd->EndQuery(s.query_heap, D3D12_QUERY_TYPE_OCCLUSION, q5 + 1);
            s.cmd->ResolveQueryData(s.query_heap, D3D12_QUERY_TYPE_OCCLUSION, q5, 2, s.query_readback, (UINT64)q5 * sizeof(uint64_t));
            s.ui_av_pending[s.frame_index] = true;
        }
    }
    if (ui_active && capture) {
        const auto cb1 = transition(capture, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        s.cmd->ResourceBarrier(1, &cb1);
    }

    D3D12_RESOURCE_BARRIER b1[3] = {transition(bb, D3D12_RESOURCE_STATE_RENDER_TARGET, rest_state),
                                    transition(bone_tex, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST),
                                    transition(s.scene_copy, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST)};
    s.cmd->ResourceBarrier(copy_frame ? 3 : 2, b1);
    s.cmd->Close();
    ID3D12CommandList* lists[] = {s.cmd};
    s.queue->ExecuteCommandLists(1, lists);
    fr.fence_value = ++s.fence_counter;
    s.queue->Signal(s.fence, fr.fence_value);
}

} // namespace vam
