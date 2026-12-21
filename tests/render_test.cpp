// Windows test: drives the real D3D12 avatar renderer with a fake "game" frame and saves PNGs.
// Runs on Windows or under Wine (vkd3d). Usage: render_test.exe <avatar.vrm> <out_prefix>
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "../third_party/stb_image_write.h"

#include "../src/core/retarget.hpp"
#include "../src/core/vrm.hpp"
#include "../src/plugin/renderer.hpp"
#include "../src/core/fbx.hpp"
#include "../src/plugin/ui_capture.hpp"
#include "../src/core/materials.hpp"
#include "fake_skeleton.hpp"

using namespace vam;

static UINT W = 640, H = 900; // optional argv[4]: scale divisor for a quick low-resolution run

struct Gfx {
    ID3D12Device* dev{};
    ID3D12CommandQueue* queue{};
    IDXGISwapChain3* sc{};
    ID3D12CommandAllocator* alloc{};
    ID3D12GraphicsCommandList* cmd{};
    ID3D12Fence* fence{};
    UINT64 fv{0};
    HANDLE ev{};

    void wait() {
        queue->Signal(fence, ++fv);
        if (fence->GetCompletedValue() < fv) {
            fence->SetEventOnCompletion(fv, ev);
            WaitForSingleObject(ev, 10000);
        }
    }
    void begin() {
        alloc->Reset();
        cmd->Reset(alloc, nullptr);
    }
    void submit() {
        cmd->Close();
        ID3D12CommandList* l[] = {cmd};
        queue->ExecuteCommandLists(1, l);
        wait();
    }
};

static D3D12_RESOURCE_BARRIER tr(ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
    D3D12_RESOURCE_BARRIER x{};
    x.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    x.Transition.pResource = r;
    x.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    x.Transition.StateBefore = a;
    x.Transition.StateAfter = b;
    return x;
}

static ID3D12Resource* g_target = nullptr; // offscreen stand-in for the game's back buffer

static void clear_backbuffer(Gfx& g, ID3D12DescriptorHeap* rtv_heap, const float* color = nullptr) {
    ID3D12Resource* bb = g_target;
    bb->AddRef();
    auto h = rtv_heap->GetCPUDescriptorHandleForHeapStart();
    g.dev->CreateRenderTargetView(bb, nullptr, h);
    g.begin();
    auto b0 = tr(bb, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
    g.cmd->ResourceBarrier(1, &b0);
    const float def[4] = {0.35f, 0.45f, 0.55f, 1.0f};
    g.cmd->ClearRenderTargetView(h, color ? color : def, 0, nullptr);
    auto b1 = tr(bb, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
    g.cmd->ResourceBarrier(1, &b1);
    g.submit();
    bb->Release();
}

static bool save_backbuffer(Gfx& g, const std::string& path) {
    ID3D12Resource* bb = g_target;
    bb->AddRef();
    const auto desc = bb->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT64 total = 0;
    g.dev->GetCopyableFootprints(&desc, 0, 1, 0, &fp, nullptr, nullptr, &total);
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = total;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* rb = nullptr;
    g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), (void**)&rb);
    g.begin();
    auto b0 = tr(bb, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g.cmd->ResourceBarrier(1, &b0);
    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource = rb;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = fp;
    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = bb;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    g.cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    auto b1 = tr(bb, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT);
    g.cmd->ResourceBarrier(1, &b1);
    g.submit();
    uint8_t* p = nullptr;
    rb->Map(0, nullptr, (void**)&p);
    std::vector<uint8_t> px((size_t)W * H * 4);
    for (UINT y = 0; y < H; ++y) memcpy(&px[(size_t)y * W * 4], p + fp.Offset + (size_t)y * fp.Footprint.RowPitch, W * 4);
    rb->Unmap(0, nullptr);
    rb->Release();
    bb->Release();
    for (size_t i = 0; i < px.size(); i += 4) px[i + 3] = 255;
    return stbi_write_png(path.c_str(), W, H, 4, px.data(), W * 4) != 0;
}

// Mean luma (0..255) of pixels that differ from the clear color = the avatar.
static long g_changed_count = 0; // pixel count of the last mean_changed_luma call
static double mean_changed_luma(Gfx& g, const float* clear) {
    ID3D12Resource* bb = g_target;
    const auto desc = bb->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT64 total = 0;
    g.dev->GetCopyableFootprints(&desc, 0, 1, 0, &fp, nullptr, nullptr, &total);
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = total;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* rb = nullptr;
    g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), (void**)&rb);
    g.begin();
    auto b0 = tr(bb, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g.cmd->ResourceBarrier(1, &b0);
    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource = rb;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = fp;
    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = bb;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    g.cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    auto b1 = tr(bb, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT);
    g.cmd->ResourceBarrier(1, &b1);
    g.submit();
    uint8_t* p = nullptr;
    rb->Map(0, nullptr, (void**)&p);
    int cr = (int)std::lround(clear[0] * 255), cg = (int)std::lround(clear[1] * 255), cb = (int)std::lround(clear[2] * 255);
    double sum = 0;
    long count = 0;
    for (UINT y = 0; y < H; ++y) {
        const uint8_t* row = p + fp.Offset + (size_t)y * fp.Footprint.RowPitch;
        for (UINT x = 0; x < W; ++x) {
            const uint8_t* q = row + x * 4;
            if (std::abs(q[0] - cr) + std::abs(q[1] - cg) + std::abs(q[2] - cb) <= 3) continue;
            sum += 0.2126 * q[0] + 0.7152 * q[1] + 0.0722 * q[2];
            ++count;
        }
    }
    rb->Unmap(0, nullptr);
    rb->Release();
    g_changed_count = count;
    return count ? sum / (double)count : 0.0;
}

// The target's pixels, tightly packed RGBA8.
static std::vector<uint8_t> read_target(Gfx& g) {
    ID3D12Resource* bb = g_target;
    const auto desc = bb->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT64 total = 0;
    g.dev->GetCopyableFootprints(&desc, 0, 1, 0, &fp, nullptr, nullptr, &total);
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = total;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* rb = nullptr;
    g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource), (void**)&rb);
    g.begin();
    auto b0 = tr(bb, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g.cmd->ResourceBarrier(1, &b0);
    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource = rb;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = fp;
    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = bb;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    g.cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    auto b1 = tr(bb, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT);
    g.cmd->ResourceBarrier(1, &b1);
    g.submit();
    uint8_t* p = nullptr;
    rb->Map(0, nullptr, (void**)&p);
    std::vector<uint8_t> out((size_t)W * H * 4);
    for (UINT y = 0; y < H; ++y) std::memcpy(&out[(size_t)y * W * 4], p + fp.Offset + (size_t)y * fp.Footprint.RowPitch, (size_t)W * 4);
    rb->Unmap(0, nullptr);
    rb->Release();
    return out;
}

// Right-handed view looking down -Z, reverse-Z infinite projection (like RE Engine).
static Mat4 make_proj(float fovy, float aspect, float znear) {
    Mat4 p{};
    for (float& v : p.m) v = 0;
    const float f = 1.0f / std::tan(fovy * 0.5f);
    p.at(0, 0) = f / aspect;
    p.at(1, 1) = f;
    p.at(2, 3) = -1.0f;
    p.at(3, 2) = znear;
    return p;
}

int main(int argc, char** argv) {
    if (argc < 3) {
        std::printf("usage: render_test <avatar.vrm> <out_prefix>\n");
        return 2;
    }
    const std::string out = argv[2];
    if (argc > 4) {
        const int d = std::max(1, std::atoi(argv[4]));
        W /= d;
        H /= d;
    }
    const DWORD t0 = GetTickCount();
    auto stamp = [&](const char* what) {
        std::printf("[%6.1fs] %s\n", (GetTickCount() - t0) / 1000.0, what);
        std::fflush(stdout);
    };

    WNDCLASSA wc{};
    wc.lpfnWndProc = DefWindowProcA;
    wc.hInstance = GetModuleHandleA(nullptr);
    wc.lpszClassName = "vam_test";
    RegisterClassA(&wc);
    HWND hwnd = CreateWindowA("vam_test", "vam_test", WS_OVERLAPPEDWINDOW, 0, 0, W, H, nullptr, nullptr, wc.hInstance, nullptr);

    Gfx g;
    if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), (void**)&g.dev))) {
        std::printf("FAIL: D3D12CreateDevice\n");
        return 1;
    }
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    g.dev->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), (void**)&g.queue);
    IDXGIFactory4* fac = nullptr;
    CreateDXGIFactory1(__uuidof(IDXGIFactory4), (void**)&fac);
    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Width = W;
    sd.Height = H;
    sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 2;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    IDXGISwapChain1* sc1 = nullptr;
    if (FAILED(fac->CreateSwapChainForHwnd(g.queue, hwnd, &sd, nullptr, nullptr, &sc1))) {
        std::printf("FAIL: CreateSwapChainForHwnd\n");
        return 1;
    }
    sc1->QueryInterface(__uuidof(IDXGISwapChain3), (void**)&g.sc);
    g.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), (void**)&g.alloc);
    g.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g.alloc, nullptr, __uuidof(ID3D12GraphicsCommandList), (void**)&g.cmd);
    g.cmd->Close();
    g.dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void**)&g.fence);
    g.ev = CreateEventA(nullptr, FALSE, FALSE, nullptr);

    ID3D12DescriptorHeap* rtv_heap = nullptr;
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    hd.NumDescriptors = 1;
    g.dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void**)&rtv_heap);
    ID3D12DescriptorHeap* dsv_heap = nullptr;
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    g.dev->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void**)&dsv_heap);

    {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = W;
        rd.Height = H;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        rd.SampleDesc.Count = 1;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        if (FAILED(g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                  __uuidof(ID3D12Resource), (void**)&g_target))) {
            std::printf("FAIL: target\n");
            return 1;
        }
    }

    if (argc > 3 && std::string(argv[3]) == "clearonly") { // readback self-check without the avatar renderer
        clear_backbuffer(g, rtv_heap);
        const bool ok = save_backbuffer(g, out + "_clear.png");
        std::printf("clearonly %s\n", ok ? "saved" : "FAIL");
        return ok ? 0 : 1;
    }

    // ---- avatar ----
    VrmModel model;
    try {
        model = load_vrm_file(argv[1]);
    } catch (const std::exception& e) {
        std::printf("FAIL: load %s\n", e.what());
        return 1;
    }
    FakeSkeleton fk;
    Retargeter rt;
    std::string err;
    std::vector<std::string> notes;
    if (!rt.setup(model, fk.joints, auto_map_skeleton(fk.joints), err, notes)) {
        std::printf("FAIL: setup %s\n", err.c_str());
        return 1;
    }

    AvatarRenderer r;
    if (!r.ensure_device(g.dev, g.queue, g.sc)) {
        std::printf("FAIL: ensure_device: %s\n", r.status().c_str());
        return 1;
    }
    if (!r.set_model(model, err)) {
        std::printf("FAIL: set_model: %s\n", err.c_str());
        return 1;
    }
    std::printf("renderer: %s\n", r.status().c_str());
    stamp("model uploaded");

    // ---- fake game frame ----
    const Vec3 root_pos{0, 0, 0};
    const Quat root_rot = Quat::axis_angle({0, 1, 0}, 0.35f);
    auto pose = fk.rest_pose(root_pos, root_rot);
    fk.rotate_subtree(pose, fk.idx["L_UpperArm"], Quat::axis_angle({0, 0, 1}, 1.2f));
    fk.rotate_subtree(pose, fk.idx["R_Forearm"], Quat::axis_angle({1, 0, 0}, -1.3f));
    fk.rotate_subtree(pose, fk.idx["L_Thigh"], Quat::axis_angle({1, 0, 0}, -0.9f));
    std::vector<Mat4> pal;
    RetargetSettings rs;
    for (int i = 0; i < 100; ++i) rt.update(pose, rs, pal);

    const float znear = 0.1f;
    Mat4 cam_world = Mat4::translation({0, 0.95f, 3.0f});
    Mat4 view = cam_world.inverse();
    Mat4 proj = make_proj(0.75f, (float)W / H, znear);

    // scene depth: a "wall" covering the lower left quadrant at 2.4 m from the camera (in front of the avatar)
    ID3D12Resource* scene_depth = nullptr;
    {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = W;
        rd.Height = H;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.Format = DXGI_FORMAT_R32_TYPELESS;
        rd.SampleDesc.Count = 1;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        D3D12_CLEAR_VALUE cv{};
        cv.Format = DXGI_FORMAT_D32_FLOAT;
        g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_DEPTH_WRITE, &cv, __uuidof(ID3D12Resource),
                                       (void**)&scene_depth);
        D3D12_DEPTH_STENCIL_VIEW_DESC dd{};
        dd.Format = DXGI_FORMAT_D32_FLOAT;
        dd.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        auto dh = dsv_heap->GetCPUDescriptorHandleForHeapStart();
        g.dev->CreateDepthStencilView(scene_depth, &dd, dh);
        g.begin();
        g.cmd->ClearDepthStencilView(dh, D3D12_CLEAR_FLAG_DEPTH, 0.0f, 0, 0, nullptr);
        D3D12_RECT rect{0, (LONG)(H * 0.55f), (LONG)(W / 2), (LONG)H};
        g.cmd->ClearDepthStencilView(dh, D3D12_CLEAR_FLAG_DEPTH, znear / 2.4f, 0, 1, &rect);
        auto b = tr(scene_depth, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        g.cmd->ResourceBarrier(1, &b);
        g.submit();
    }

    FrameData f;
    f.draw = true;
    f.view_proj = proj * view;
    f.camera_pos = cam_world.get_translation();
    f.reverse_z = true;
    f.proj_p10 = 0.0f; // reverse infinite projection: z_ndc = znear / distance
    f.proj_p14 = znear;
    f.palette = pal;
    f.light_dir = normalize(Vec3{-0.3f, 0.8f, 0.55f});
    f.game_light = false;

    int fails = 0;
    // 1) without occlusion
    clear_backbuffer(g, rtv_heap);
    f.occlusion = false;
    f.scene_depth = nullptr;
    r.render_to(f, g_target, D3D12_RESOURCE_STATE_COMMON);
    g.wait();
    stamp("rendered");
    if (!save_backbuffer(g, out + "_render.png")) ++fails;
    std::printf("saved %s_render.png\n", out.c_str());
    std::fflush(stdout);

    // 2) with the fake wall occluding the lower left
    clear_backbuffer(g, rtv_heap);
    f.occlusion = true;
    f.scene_depth = scene_depth;
    r.render_to(f, g_target, D3D12_RESOURCE_STATE_COMMON);
    g.wait();
    if (!save_backbuffer(g, out + "_occluded.png")) ++fails;
    std::printf("saved %s_occluded.png\n", out.c_str());
    std::fflush(stdout);

    // 3) game lighting: the same avatar over a bright daytime frame and a dark night frame
    f.occlusion = false;
    f.scene_depth = nullptr;
    f.game_light = true;
    double luma[2]{};
    const float day[4] = {0.62f, 0.66f, 0.55f, 1.0f};  // sRGB-encoded values as the game would present them
    const float night[4] = {0.07f, 0.08f, 0.13f, 1.0f};
    const float* bgs[2] = {day, night};
    const char* names[2] = {"_day.png", "_night.png"};
    for (int k = 0; k < 2; ++k) {
        f.env_saturation = 0.35f;
        f.sun_color = k == 0 ? Vec3{1.15f, 1.0f, 0.8f} : Vec3{0.7f, 0.9f, 1.4f};
        clear_backbuffer(g, rtv_heap, bgs[k]);
        r.render_to(f, g_target, D3D12_RESOURCE_STATE_COMMON);
        g.wait();
        if (!save_backbuffer(g, out + names[k])) ++fails;
        luma[k] = mean_changed_luma(g, bgs[k]);
        std::printf("saved %s%s (avatar mean luma %.1f)\n", out.c_str(), names[k], luma[k]);
    }
    if (!(luma[1] < luma[0] * 0.6)) {
        std::printf("FAIL: game lighting does not darken the avatar at night\n");
        ++fails;
    }

    // 4) depth self-check: the renderer must keep a usable game depth, detect one stored in the other direction,
    //    and stop using one that hides the whole avatar.
    {
        auto make_depth = [&](float clear) {
            ID3D12Resource* res = nullptr;
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC rd{};
            rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            rd.Width = W;
            rd.Height = H;
            rd.DepthOrArraySize = 1;
            rd.MipLevels = 1;
            rd.Format = DXGI_FORMAT_R32_TYPELESS;
            rd.SampleDesc.Count = 1;
            rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
            D3D12_CLEAR_VALUE cv{};
            cv.Format = DXGI_FORMAT_D32_FLOAT;
            g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_DEPTH_WRITE, &cv, __uuidof(ID3D12Resource),
                                           (void**)&res);
            D3D12_DEPTH_STENCIL_VIEW_DESC dd{};
            dd.Format = DXGI_FORMAT_D32_FLOAT;
            dd.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
            auto dh = dsv_heap->GetCPUDescriptorHandleForHeapStart();
            g.dev->CreateDepthStencilView(res, &dd, dh);
            g.begin();
            g.cmd->ClearDepthStencilView(dh, D3D12_CLEAR_FLAG_DEPTH, clear, 0, 0, nullptr);
            auto b = tr(res, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            g.cmd->ResourceBarrier(1, &b);
            g.submit();
            g.wait();
            return res;
        };
        struct Case {
            const char* name;
            ID3D12Resource* depth;
            const char* expect;
        } cases[] = {
            {"usable depth (wall in one corner)", scene_depth, "scenery check on;"},
            {"depth in the other direction", make_depth(1.0f), "scenery check on (other depth direction)"},
            {"depth that hides everything", make_depth(0.5f), "scenery check OFF"},
        };
        f.game_light = false;
        f.occlusion = true;
        for (auto& c : cases) {
            f.scene_depth = c.depth;
            for (int i = 0; i < 15 * 14; ++i) r.render_to(f, g_target, D3D12_RESOURCE_STATE_COMMON);
            g.wait();
            const std::string st = r.check_status() + ";";
            const bool ok = st.find(c.expect) != std::string::npos;
            std::printf("depth check, %s: %s%s\n", c.name, r.check_status().c_str(), ok ? "" : "  <-- FAIL");
            if (!ok) ++fails;
        }
        // the final image with the unusable depth must still show the avatar
        clear_backbuffer(g, rtv_heap);
        r.render_to(f, g_target, D3D12_RESOURCE_STATE_COMMON);
        g.wait();
        const float def_bg[4] = {0.35f, 0.45f, 0.55f, 1.0f};
        const double l = mean_changed_luma(g, def_bg);
        std::printf("avatar visible after the unusable depth was dropped: mean luma %.1f\n", l);
        if (!(l > 1.0)) {
            std::printf("FAIL: avatar not drawn\n");
            ++fails;
        }
    }

    // 4b) as in the game: our camera uses a standard projection (near 0.1, far 5000) far from the world origin,
    //     while the game's depth buffer is reverse-Z. Ground just behind the avatar, 7 m away, must not hide any
    //     of it, and a wall 1 m in front of it must hide all of it.
    {
        const Vec3 world{1480.0f, 36.0f, -1210.0f};
        const float n = 0.1f, fa = 5000.0f;
        Mat4 sp = make_proj(0.75f, (float)W / H, n);
        sp.m[10] = -fa / (fa - n);
        sp.m[14] = -fa * n / (fa - n);
        const Mat4 cam_w = Mat4::translation(world + Vec3{0, 0.95f, 7.0f});
        const Mat4 v = cam_w.inverse();
        // what the plugin does: camera-relative bone matrices and view
        const Vec3 cpos = cam_w.get_translation();
        FrameData g2 = f;
        g2.view_proj = sp * (v * Mat4::translation(cpos));
        g2.camera_pos = {0, 0, 0};
        g2.reverse_z = false;
        g2.proj_p10 = sp.m[10];
        g2.proj_p14 = sp.m[14];
        for (auto& m : g2.palette) {
            m.m[12] += world.x - cpos.x;
            m.m[13] += world.y - cpos.y;
            m.m[14] += world.z - cpos.z;
        }
        g2.game_light = false;
        const float def_bg[4] = {0.35f, 0.45f, 0.55f, 1.0f};
        g2.occlusion = false;
        g2.scene_depth = nullptr;
        clear_backbuffer(g, rtv_heap);
        r.render_to(g2, g_target, D3D12_RESOURCE_STATE_COMMON);
        g.wait();
        mean_changed_luma(g, def_bg);
        const long free_px = g_changed_count;
        if (!save_backbuffer(g, out + "_far.png")) ++fails;
        auto run = [&](float dist, bool wall) {
            ID3D12Resource* d = nullptr;
            {
                D3D12_HEAP_PROPERTIES hp{};
                hp.Type = D3D12_HEAP_TYPE_DEFAULT;
                D3D12_RESOURCE_DESC rd{};
                rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                rd.Width = W;
                rd.Height = H;
                rd.DepthOrArraySize = 1;
                rd.MipLevels = 1;
                rd.Format = DXGI_FORMAT_R32_TYPELESS;
                rd.SampleDesc.Count = 1;
                rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
                D3D12_CLEAR_VALUE cv{};
                cv.Format = DXGI_FORMAT_D32_FLOAT;
                g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_DEPTH_WRITE, &cv,
                                               __uuidof(ID3D12Resource), (void**)&d);
                D3D12_DEPTH_STENCIL_VIEW_DESC dd{};
                dd.Format = DXGI_FORMAT_D32_FLOAT;
                dd.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
                auto dh = dsv_heap->GetCPUDescriptorHandleForHeapStart();
                g.dev->CreateDepthStencilView(d, &dd, dh);
                g.begin();
                g.cmd->ClearDepthStencilView(dh, D3D12_CLEAR_FLAG_DEPTH, n / dist, 0, 0, nullptr); // reverse-Z
                if (wall) { // lower half: a wall 1 m in front of the avatar
                    D3D12_RECT rect{0, (LONG)(H / 2), (LONG)W, (LONG)H};
                    g.cmd->ClearDepthStencilView(dh, D3D12_CLEAR_FLAG_DEPTH, n / 6.0f, 0, 1, &rect);
                }
                auto b = tr(d, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                g.cmd->ResourceBarrier(1, &b);
                g.submit();
                g.wait();
            }
            g2.occlusion = true;
            g2.scene_depth = d;
            for (int i = 0; i < 15 * 14; ++i) r.render_to(g2, g_target, D3D12_RESOURCE_STATE_COMMON);
            g.wait();
            clear_backbuffer(g, rtv_heap);
            r.render_to(g2, g_target, D3D12_RESOURCE_STATE_COMMON);
            g.wait();
            mean_changed_luma(g, def_bg);
            d->Release();
            return g_changed_count;
        };
        // first a usable depth so the self-check settles on this direction
        const long behind = run(7.6f, false);
        const std::string st_behind = r.check_status();
        const long front = run(7.6f, true);
        std::printf("game-like camera at 7 m, world offset ~1900 m: %ld pixels without depth, %ld with ground behind (%s), %ld with a "
                    "wall in front of the lower half\n",
                    free_px, behind, st_behind.c_str(), front);
        if (free_px < 500 || behind < free_px * 0.995 || front > free_px * 0.75 || front < free_px * 0.1) {
            std::printf("FAIL: game-like depth comparison\n");
            ++fails;
        }
        f.occlusion = false;
        f.scene_depth = nullptr;
    }

    // 5) UI layering: a white "UI" box drawn over the avatar's middle must stay in front of it. The game's image
    //    before the UI is a separate, slightly smaller texture (render scale 98%) without the box.
    {
        f.scene_depth = nullptr;
        f.occlusion = false;
        f.game_light = false;
        const float bg[4] = {0.35f, 0.45f, 0.55f, 1.0f};
        const float white[4] = {1, 1, 1, 1};
        const UINT ow = (UINT)(W * 0.98f), oh = (UINT)(H * 0.98f);
        ID3D12DescriptorHeap* heap2 = nullptr;
        D3D12_DESCRIPTOR_HEAP_DESC hd2{};
        hd2.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        hd2.NumDescriptors = 1;
        g.dev->CreateDescriptorHeap(&hd2, __uuidof(ID3D12DescriptorHeap), (void**)&heap2);
        auto make_preui = [&](const float* color) {
            ID3D12Resource* res = nullptr;
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC rd{};
            rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            rd.Width = ow;
            rd.Height = oh;
            rd.DepthOrArraySize = 1;
            rd.MipLevels = 1;
            rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
            rd.SampleDesc.Count = 1;
            rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
            g.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, __uuidof(ID3D12Resource),
                                           (void**)&res);
            D3D12_RENDER_TARGET_VIEW_DESC rv{};
            rv.Format = DXGI_FORMAT_R8G8B8A8_UNORM; // store the same bytes as the back buffer clear
            rv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
            g.dev->CreateRenderTargetView(res, &rv, heap2->GetCPUDescriptorHandleForHeapStart());
            g.begin();
            g.cmd->ClearRenderTargetView(heap2->GetCPUDescriptorHandleForHeapStart(), color, 0, nullptr);
            auto b = tr(res, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            g.cmd->ResourceBarrier(1, &b);
            g.submit();
            return res;
        };
        const D3D12_RECT box{(LONG)(W * 0.30f), (LONG)(H * 0.30f), (LONG)(W * 0.70f), (LONG)(H * 0.42f)};
        auto game_frame = [&]() {
            clear_backbuffer(g, rtv_heap, bg);
            auto h = rtv_heap->GetCPUDescriptorHandleForHeapStart();
            g.dev->CreateRenderTargetView(g_target, nullptr, h);
            g.begin();
            auto b0 = tr(g_target, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
            g.cmd->ResourceBarrier(1, &b0);
            g.cmd->ClearRenderTargetView(h, white, 1, &box);
            auto b1 = tr(g_target, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
            g.cmd->ResourceBarrier(1, &b1);
            g.submit();
        };
        auto non_white_in_box = [&]() {
            const auto px = read_target(g);
            long n = 0;
            for (LONG y = box.top; y < box.bottom; ++y)
                for (LONG x = box.left; x < box.right; ++x) {
                    const uint8_t* q = &px[((size_t)y * W + x) * 4];
                    if (q[0] < 250 || q[1] < 250 || q[2] < 250) ++n;
                }
            return n;
        };
        // without UI layering the avatar covers part of the box
        f.ui_mask = false;
        f.scene_output = nullptr;
        game_frame();
        r.render_to(f, g_target, D3D12_RESOURCE_STATE_COMMON);
        g.wait();
        const long covered_before = non_white_in_box();
        std::printf("avatar pixels over the HUD box with nothing done about the HUD: %ld\n", covered_before);
        if (covered_before < 200) {
            std::printf("FAIL: the test's HUD box does not overlap the avatar\n");
            ++fails;
        }
        // As in the game: there is no image before the HUD. The game records its frame in several command lists (on
        // several threads, so not in the order they run) and the mod puts the avatar behind the HUD between them
        // (ui_capture). Two games: (1) the HUD drawn by its own last command list over the finished scene; (2) the
        // UI drawn first into the screen buffer (transparent elsewhere), then the last list composes scene + UI.
        {
            f.scene_output = nullptr;
            ID3D12DescriptorHeap* game_rtv = nullptr;
            D3D12_DESCRIPTOR_HEAP_DESC hd3{};
            hd3.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
            hd3.NumDescriptors = 2;
            g.dev->CreateDescriptorHeap(&hd3, __uuidof(ID3D12DescriptorHeap), (void**)&game_rtv);
            const UINT inc = g.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
            D3D12_CPU_DESCRIPTOR_HANDLE hs[2];
            for (UINT i = 0; i < 2; ++i) {
                ID3D12Resource* b = nullptr;
                g.sc->GetBuffer(i, __uuidof(ID3D12Resource), (void**)&b);
                hs[i] = game_rtv->GetCPUDescriptorHandleForHeapStart();
                hs[i].ptr += (SIZE_T)i * inc;
                g.dev->CreateRenderTargetView(b, nullptr, hs[i]);
                b->Release();
            }
            const UINT bi = g.sc->GetCurrentBackBufferIndex();
            ID3D12Resource* bb = nullptr;
            g.sc->GetBuffer(bi, __uuidof(ID3D12Resource), (void**)&bb);
            // the game's command lists: 0 unrelated work, 1 scene, 2 more unrelated work, 3 HUD / composition
            ID3D12CommandAllocator* ga[4]{};
            ID3D12GraphicsCommandList* gl[4]{};
            for (int i = 0; i < 4; ++i) {
                g.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), (void**)&ga[i]);
                g.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, ga[i], nullptr, __uuidof(ID3D12GraphicsCommandList), (void**)&gl[i]);
                gl[i]->Close();
            }
            ID3D12Resource* other = make_preui(bg); // something unrelated the game draws into
            const float transparent[4] = {0, 0, 0, 0};
            const float half[4] = {0.5f, 0.5f, 0.5f, 0.5f}; // a half transparent white panel (premultiplied)
            const D3D12_RECT panel{(LONG)(W * 0.30f), (LONG)(H * 0.55f), (LONG)(W * 0.70f), (LONG)(H * 0.62f)};
            float mixed[4];
            for (int c = 0; c < 3; ++c) mixed[c] = 0.5f + 0.5f * bg[c];
            mixed[3] = 1.0f;
            int game = 1;
            int tag_ok = 0, frame_no = 0;
            auto game_frame_lists = [&]() {
                ++frame_no;
                uicap::note_frame(1000 + frame_no); // the game thread hands over this frame's data
                for (int i = 0; i < 4; ++i) {
                    ga[i]->Reset();
                    gl[i]->Reset(ga[i], nullptr);
                }
                // recorded first, runs last
                if (game == 1) {
                    gl[3]->OMSetRenderTargets(1, &hs[bi], FALSE, nullptr);
                    gl[3]->ClearRenderTargetView(hs[bi], white, 1, &box);
                    gl[3]->ClearRenderTargetView(hs[bi], mixed, 1, &panel);
                    auto x = tr(bb, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
                    gl[3]->ResourceBarrier(1, &x);
                } else {
                    gl[3]->OMSetRenderTargets(1, &hs[bi], FALSE, nullptr);
                    gl[3]->ClearRenderTargetView(hs[bi], bg, 0, nullptr); // scene and UI composed
                    gl[3]->ClearRenderTargetView(hs[bi], white, 1, &box);
                    gl[3]->ClearRenderTargetView(hs[bi], mixed, 1, &panel);
                    auto x = tr(bb, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
                    gl[3]->ResourceBarrier(1, &x);
                }
                if (uicap::frame_tag() == (uint64_t)(1000 + frame_no)) ++tag_ok;
                {
                    auto x = tr(other, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
                    gl[0]->ResourceBarrier(1, &x);
                    auto y = tr(other, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                    gl[0]->ResourceBarrier(1, &y);
                    gl[2]->ResourceBarrier(1, &x);
                    gl[2]->ResourceBarrier(1, &y);
                }
                auto b0 = tr(bb, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
                gl[1]->ResourceBarrier(1, &b0);
                gl[1]->OMSetRenderTargets(1, &hs[bi], FALSE, nullptr);
                if (game == 1) {
                    gl[1]->ClearRenderTargetView(hs[bi], bg, 0, nullptr); // the finished scene
                } else {
                    gl[1]->ClearRenderTargetView(hs[bi], transparent, 0, nullptr); // the UI layer
                    gl[1]->ClearRenderTargetView(hs[bi], white, 1, &box);
                    gl[1]->ClearRenderTargetView(hs[bi], half, 1, &panel);
                }
                for (int i = 0; i < 4; ++i) gl[i]->Close();
                ID3D12CommandList* l0[] = {gl[0]};
                g.queue->ExecuteCommandLists(1, l0);
                ID3D12CommandList* l12[] = {gl[1], gl[2]};
                g.queue->ExecuteCommandLists(2, l12);
                ID3D12CommandList* l3[] = {gl[3]};
                g.queue->ExecuteCommandLists(1, l3);
            };
            struct CutCtx {
                vam::AvatarRenderer* r;
                const vam::FrameData* f;
            } cctx{&r, &f};
            r.set_cut_drawer([](ID3D12Resource* target, int state, void* c) {
                auto* x = (CutCtx*)c;
                return x->r->render_at_cut(*x->f, target, state);
            },
                             &cctx);
            auto present = [&](bool ui) {
                r.begin_present(ui);
                r.render(f);
                // an overlay drawn onto the same buffer after the mod (like REFramework's menu)
                g.wait();
                g.begin();
                auto o0 = tr(bb, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
                g.cmd->ResourceBarrier(1, &o0);
                g.cmd->OMSetRenderTargets(1, &hs[bi], FALSE, nullptr);
                auto o1 = tr(bb, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
                g.cmd->ResourceBarrier(1, &o1);
                g.submit();
                g.wait();
                uicap::next_present(nullptr); // the swap chain's other buffer is presented before this one is drawn again
            };
            // avatar pixels outside the HUD (differ from the background) and in the half transparent panel
            auto count_px = [&](long& outside, long& in_box, long& in_panel) {
                const auto px = read_target(g);
                outside = in_box = in_panel = 0;
                auto close_to = [&](const uint8_t* q, const float* c) {
                    return std::abs(q[0] - (int)(c[0] * 255 + 0.5f)) <= 8 && std::abs(q[1] - (int)(c[1] * 255 + 0.5f)) <= 8 &&
                           std::abs(q[2] - (int)(c[2] * 255 + 0.5f)) <= 8;
                };
                for (UINT y = 0; y < H; ++y)
                    for (UINT x = 0; x < W; ++x) {
                        const uint8_t* q = &px[((size_t)y * W + x) * 4];
                        const bool ib = (LONG)x >= box.left && (LONG)x < box.right && (LONG)y >= box.top && (LONG)y < box.bottom;
                        const bool ip = (LONG)x >= panel.left && (LONG)x < panel.right && (LONG)y >= panel.top && (LONG)y < panel.bottom;
                        if (ib) in_box += (q[0] < 250 || q[1] < 250 || q[2] < 250) ? 1 : 0;
                        else if (ip) in_panel += close_to(q, mixed) ? 0 : 1;
                        else outside += close_to(q, bg) ? 0 : 1;
                    }
            };
            ID3D12Resource* keep = g_target;
            auto run = [&](int frames, bool ui, const char* name, const char* want, bool check_panel) {
                for (int i = 0; i < frames; ++i) {
                    game_frame_lists();
                    present(ui);
                }
                game_frame_lists();
                r.begin_present(ui);
                r.render(f);
                g.wait();
                g_target = bb;
                long outside, in_box, in_panel;
                count_px(outside, in_box, in_panel);
                if (!save_backbuffer(g, out + "_hud" + std::to_string(game) + (ui ? "" : "_off") + ".png")) ++fails;
                g_target = keep;
                uicap::next_present(nullptr);
                std::printf("%s: %s; avatar pixels outside the HUD %ld, over the opaque HUD box %ld, showing through the half "
                            "transparent panel %ld\n",
                            name, r.ui_status().c_str(), outside, in_box, in_panel);
                const bool behind = in_box <= 20 && outside > 500 && (!check_panel || in_panel > 200);
                if ((want != nullptr) != behind || (want && r.ui_status().find(want) == std::string::npos)) {
                    std::printf("FAIL: %s\n", name);
                    ++fails;
                }
            };
            f.ui_mask = true;
            run(400, true, "HUD in its own command list", "drawn just before the game's HUD", false);
            std::printf("frame pairing: %d of %d frames paired with their own data\n", tag_ok, frame_no);
            if (tag_ok < frame_no - 5) {
                std::printf("FAIL: frame pairing\n");
                ++fails;
            }
            game = 2; // the game changes: the chosen moment no longer comes before the HUD
            run(500, true, "UI layer composed at the end", "blended under the game's UI layer", true);
            // off: nothing is copied or drawn in between
            auto work = [] {
                const std::string st = uicap::status();
                return st.substr(st.rfind("; ") + 2); // copies and drawing in between
            };
            run(1, false, "UI layering switched off", nullptr, false); // the frame in flight while it is switched off
            const std::string before = work();
            run(60, false, "UI layering off", nullptr, false);
            const std::string after = work();
            std::printf("hooks with UI layering off: %s -> %s\n", before.c_str(), after.c_str());
            if (before != after) {
                std::printf("FAIL: UI layering off still copies or draws\n");
                ++fails;
            }
            r.set_cut_drawer(nullptr, nullptr);
            for (int i = 0; i < 4; ++i) {
                gl[i]->Release();
                ga[i]->Release();
            }
            other->Release();
            bb->Release();
            game_rtv->Release();
        }
        f.scene_output = nullptr;
    }

    // 7) surface presets: the avatar's own look, the guessed presets, and the top turned into glass
    {
        f.scene_depth = nullptr;
        f.occlusion = false;
        f.game_light = false;
        f.ui_mask = false;
        f.scene_output = nullptr;
        const float bg[4] = {0.35f, 0.45f, 0.55f, 1.0f};
        std::vector<SurfacePreset> guessed;
        for (const auto& m : model.materials) {
            const int gi = guess_surface_preset(m.name, m.unlit);
            guessed.push_back(surface_presets()[gi]);
            std::printf("  material %-45s -> %s\n", m.name.c_str(), surface_presets()[gi].name);
        }
        double l[3]{};
        const char* nm[3] = {"_toon.png", "_presets.png", "_glass.png"};
        for (int k = 0; k < 3; ++k) {
            f.surfaces.clear();
            if (k >= 1) f.surfaces = guessed;
            if (k == 2) {
                for (size_t i = 0; i < model.materials.size(); ++i)
                    if (model.materials[i].name.find("Tops") != std::string::npos ||
                        model.materials[i].name.find("Onepiece") != std::string::npos)
                        f.surfaces[i] = surface_presets()[surface_preset_index("Glass")];
            }
            clear_backbuffer(g, rtv_heap, bg);
            r.render_to(f, g_target, D3D12_RESOURCE_STATE_COMMON);
            g.wait();
            l[k] = mean_changed_luma(g, bg);
            if (!save_backbuffer(g, out + nm[k])) ++fails;
        }
        std::printf("materials: mean luma toon %.1f, presets %.1f, glass top %.1f\n", l[0], l[1], l[2]);
        if (!(l[0] > 1.0 && l[1] > 1.0 && std::fabs(l[1] - l[0]) > 0.3 && std::fabs(l[2] - l[1]) > 0.3)) {
            std::printf("FAIL: presets have no visible effect\n");
            ++fails;
        }
        f.surfaces.clear();
    }

    // 6) loading screen detection: the brightness of the middle of the swap chain's current back buffer
    {
        auto clear_sc = [&](const float* c) {
            ID3D12Resource* bb = nullptr;
            g.sc->GetBuffer(g.sc->GetCurrentBackBufferIndex(), __uuidof(ID3D12Resource), (void**)&bb);
            ID3D12Resource* keep = g_target;
            g_target = bb;
            clear_backbuffer(g, rtv_heap, c);
            g_target = keep;
            bb->Release();
        };
        const float black[4] = {0, 0, 0, 1};
        const float grey[4] = {0.4f, 0.4f, 0.4f, 1};
        float lum[2]{};
        const float* cs[2] = {black, grey};
        for (int k = 0; k < 2; ++k) {
            clear_sc(cs[k]);
            for (int i = 0; i < 40; ++i) {
                r.measure_frame();
                g.wait();
            }
            lum[k] = r.frame_brightness();
        }
        std::printf("frame brightness: black %.3f, grey %.3f\n", lum[0], lum[1]);
        if (!(lum[0] >= 0 && lum[0] < 0.01f && lum[1] > 0.3f && lum[1] < 0.5f)) {
            std::printf("FAIL: frame brightness\n");
            ++fails;
        }
    }

    // 8) weapon models: two copies after the avatar's bones; a frame without their matrices draws no weapon, each
    //    matrix places one copy, a zero matrix hides it, and the avatar looks the same as without the weapon.
    {
        WeaponModel wm;
        wm.file = "test_blade.fbx";
        VrmMaterial mat;
        mat.name = "blade";
        mat.base_color[0] = 0.9f;
        mat.base_color[1] = 0.1f;
        mat.base_color[2] = 0.1f;
        for (int c = 0; c < 3; ++c) mat.shade_color[c] = mat.base_color[c] * 0.45f; // as load_fbx does
        mat.double_sided = true;
        wm.materials.push_back(mat);
        VrmPrimitive pr;
        pr.material = 0;
        // a 4 x 4 x 70 cm bar standing up from the handle
        const float bx[2] = {-0.02f, 0.02f}, by[2] = {0.0f, 0.7f}, bz[2] = {-0.02f, 0.02f};
        for (int c = 0; c < 8; ++c) {
            VrmVertex v{};
            v.pos[0] = bx[c & 1];
            v.pos[1] = by[(c >> 1) & 1];
            v.pos[2] = bz[(c >> 2) & 1];
            v.normal[0] = v.pos[0] * 25.0f;
            v.normal[2] = v.pos[2] * 25.0f;
            v.weights[0] = 1.0f;
            pr.vertices.push_back(v);
        }
        const uint32_t quads[6][4] = {{0, 1, 3, 2}, {4, 6, 7, 5}, {0, 4, 5, 1}, {2, 3, 7, 6}, {0, 2, 6, 4}, {1, 5, 7, 3}};
        for (auto& q : quads) {
            pr.indices.insert(pr.indices.end(), {q[0], q[1], q[2], q[0], q[2], q[3]});
        }
        wm.primitives.push_back(pr);
        wm.triangles = 12;

        f.scene_depth = nullptr;
        f.occlusion = false;
        f.game_light = false;
        f.ui_mask = false;
        f.surfaces.clear();
        const float bg[4] = {0.35f, 0.45f, 0.55f, 1.0f};
        auto shot = [&](const std::vector<Mat4>& palette) {
            f.palette = palette;
            clear_backbuffer(g, rtv_heap, bg);
            r.render_to(f, g_target, D3D12_RESOURCE_STATE_COMMON);
            g.wait();
            return read_target(g);
        };
        const auto plain = shot(pal); // avatar only (still the model without a weapon)
        if (!r.set_model(model, err, &wm, 2)) {
            std::printf("FAIL: set_model with a weapon: %s\n", err.c_str());
            ++fails;
        } else {
            auto diff = [&](const std::vector<uint8_t>& a, long& left, long& right) {
                left = right = 0;
                for (UINT y = 0; y < H; ++y)
                    for (UINT x = 0; x < W; ++x) {
                        const size_t i = ((size_t)y * W + x) * 4;
                        if (std::abs(a[i] - plain[i]) + std::abs(a[i + 1] - plain[i + 1]) + std::abs(a[i + 2] - plain[i + 2]) > 30)
                            (x < W / 2 ? left : right)++;
                    }
            };
            Mat4 zero{};
            std::memset(zero.m, 0, sizeof(zero.m));
            auto p_none = pal;
            auto p_one = pal;
            p_one.push_back(Mat4::translation({0.55f, 0.7f, 0.2f}));
            p_one.push_back(zero);
            auto p_two = pal;
            p_two.push_back(Mat4::translation({0.55f, 0.7f, 0.2f}));
            p_two.push_back(Mat4::translation({-0.55f, 0.7f, 0.2f}) * Mat4::rotation(Quat::axis_angle({0, 0, 1}, 0.4f)));
            long l0, r0, l1, r1, l2, r2;
            diff(shot(p_none), l0, r0);
            diff(shot(p_one), l1, r1);
            const auto two = shot(p_two);
            diff(two, l2, r2);
            if (!save_backbuffer(g, out + "_weapons.png")) ++fails;
            std::printf("weapon models: changed pixels left/right: no matrices %ld/%ld, main hand %ld/%ld, both hands %ld/%ld\n", l0, r0, l1,
                        r1, l2, r2);
            if (!(l0 + r0 == 0 && l1 < 20 && r1 > 300 && l2 > 300 && r2 > 300)) {
                std::printf("FAIL: weapon models\n");
                ++fails;
            }
            // weapon materials come after the avatar's: a preset for them changes only the weapon
            f.surfaces.assign(model.materials.size(), surface_presets()[0]);
            f.surfaces.push_back(surface_presets()[surface_preset_index("Metal")]);
            long l3, r3;
            diff(shot(p_two), l3, r3);
            const auto metal = read_target(g);
            long changed = 0;
            for (size_t i = 0; i < metal.size(); i += 4)
                if (std::abs(metal[i] - two[i]) + std::abs(metal[i + 1] - two[i + 1]) + std::abs(metal[i + 2] - two[i + 2]) > 20) ++changed;
            std::printf("weapon material preset Metal: %ld pixels changed\n", changed);
            if (changed < 50) {
                std::printf("FAIL: weapon material preset\n");
                ++fails;
            }
            f.surfaces.clear();
        }
    }

    std::printf("renderer status: %s\n", r.status().c_str());
    std::printf(fails ? "FAIL\n" : "done\n");
    r.clear_model();
    return fails;
}
