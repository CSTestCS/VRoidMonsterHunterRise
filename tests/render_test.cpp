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
        ID3D12Resource* preui = make_preui(bg);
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
        // with UI layering the box stays white
        f.ui_mask = true;
        f.scene_output = preui;
        long covered_after = 0;
        for (int i = 0; i < 40; ++i) {
            game_frame();
            r.render_to(f, g_target, D3D12_RESOURCE_STATE_COMMON);
            g.wait();
        }
        covered_after = non_white_in_box();
        const double l = mean_changed_luma(g, bg);
        if (!save_backbuffer(g, out + "_ui.png")) ++fails;
        std::printf("UI layering: avatar pixels over the UI box %ld before, %ld after (%s); avatar still drawn (luma %.1f)\n", covered_before,
                    covered_after, r.ui_status().c_str(), l);
        if (covered_before < 200 || covered_after > covered_before / 50 || r.ui_status().rfind("on", 0) != 0) {
            std::printf("FAIL: UI not kept in front of the avatar\n");
            ++fails;
        }
        // a "pre-UI image" that does not match the screen must be rejected, and the avatar drawn normally
        const float black[4] = {0, 0, 0, 1};
        ID3D12Resource* wrong = make_preui(black);
        f.scene_output = wrong;
        for (int i = 0; i < 15 * 8; ++i) {
            game_frame();
            r.render_to(f, g_target, D3D12_RESOURCE_STATE_COMMON);
        }
        g.wait();
        game_frame();
        r.render_to(f, g_target, D3D12_RESOURCE_STATE_COMMON);
        g.wait();
        const long covered_wrong = non_white_in_box();
        std::printf("mismatched pre-UI image: %s; avatar pixels over the box %ld\n", r.ui_status().c_str(), covered_wrong);
        if (r.ui_status().find("did not match") == std::string::npos || r.ui_rejected() != wrong || covered_wrong < covered_before / 2) {
            std::printf("FAIL: mismatched pre-UI image not rejected\n");
            ++fails;
        }
        // the game's UI layer on its own (transparent except the UI): used through its alpha
        {
            ID3D12Resource* layer = make_preui(black);
            g.begin();
            auto b0 = tr(layer, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
            g.cmd->ResourceBarrier(1, &b0);
            const float clear0[4] = {0, 0, 0, 0};
            const float ui[4] = {1, 1, 1, 1};
            const D3D12_RECT ob{(LONG)(ow * 0.30f), (LONG)(oh * 0.30f), (LONG)(ow * 0.70f), (LONG)(oh * 0.42f)};
            g.cmd->ClearRenderTargetView(heap2->GetCPUDescriptorHandleForHeapStart(), clear0, 0, nullptr);
            g.cmd->ClearRenderTargetView(heap2->GetCPUDescriptorHandleForHeapStart(), ui, 1, &ob);
            auto b1 = tr(layer, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            g.cmd->ResourceBarrier(1, &b1);
            g.submit();
            g.wait();
            f.scene_output = layer;
            for (int i = 0; i < 15 * 12; ++i) {
                game_frame();
                r.render_to(f, g_target, D3D12_RESOURCE_STATE_COMMON);
            }
            g.wait();
            game_frame();
            r.render_to(f, g_target, D3D12_RESOURCE_STATE_COMMON);
            g.wait();
            const long covered_layer = non_white_in_box();
            std::printf("UI layer image: %s; avatar pixels over the box %ld\n", r.ui_status().c_str(), covered_layer);
            if (r.ui_status().find("UI layer") == std::string::npos || covered_layer > covered_before / 20) {
                std::printf("FAIL: UI layer image not used\n");
                ++fails;
            }
        }
        // a swap chain buffer (an earlier finished frame) must be rejected at once
        {
            ID3D12Resource* scb = nullptr;
            g.sc->GetBuffer(0, __uuidof(ID3D12Resource), (void**)&scb);
            f.scene_output = scb;
            game_frame();
            r.render_to(f, g_target, D3D12_RESOURCE_STATE_COMMON);
            g.wait();
            std::printf("swap chain buffer offered: %s\n", r.ui_status().c_str());
            if (r.ui_rejected() != scb || r.ui_status().find("screen itself") == std::string::npos) {
                std::printf("FAIL: swap chain buffer not rejected\n");
                ++fails;
            }
            scb->Release();
        }
        // as in MH Rise: no image before the UI exists, the game draws the HUD straight onto the screen buffer in
        // a later pass. The mod copies the buffer when the game binds it again (ui_capture) and masks with that.
        {
            f.scene_output = nullptr;
            ID3D12DescriptorHeap* game_rtv = nullptr;
            D3D12_DESCRIPTOR_HEAP_DESC hd3{};
            hd3.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
            hd3.NumDescriptors = 4;
            g.dev->CreateDescriptorHeap(&hd3, __uuidof(ID3D12DescriptorHeap), (void**)&game_rtv);
            const UINT inc = g.dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
            D3D12_CPU_DESCRIPTOR_HANDLE hs[2], hud[2]; // the HUD pass uses another view of the buffer
            for (UINT i = 0; i < 2; ++i) {
                ID3D12Resource* b = nullptr;
                g.sc->GetBuffer(i, __uuidof(ID3D12Resource), (void**)&b);
                hs[i] = game_rtv->GetCPUDescriptorHandleForHeapStart();
                hs[i].ptr += (SIZE_T)i * inc;
                hud[i] = hs[i];
                hud[i].ptr += (SIZE_T)2 * inc;
                g.dev->CreateRenderTargetView(b, nullptr, hs[i]);
                g.dev->CreateRenderTargetView(b, nullptr, hud[i]);
                b->Release();
            }
            const UINT bi = g.sc->GetCurrentBackBufferIndex();
            ID3D12Resource* bb = nullptr;
            g.sc->GetBuffer(bi, __uuidof(ID3D12Resource), (void**)&bb);
            bool late_scene = false;
            auto game_frame_sc = [&]() {
                g.begin();
                auto b0 = tr(bb, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
                g.cmd->ResourceBarrier(1, &b0);
                g.cmd->OMSetRenderTargets(1, &hs[bi], FALSE, nullptr);
                // another pass before the scene is written: the buffer still holds the previous finished frame
                g.cmd->OMSetRenderTargets(1, &hs[bi], FALSE, nullptr); // scene / tonemap pass
                if (!late_scene) g.cmd->ClearRenderTargetView(hs[bi], bg, 0, nullptr);
                g.cmd->OMSetRenderTargets(1, &hud[bi], FALSE, nullptr); // HUD pass
                if (late_scene) g.cmd->ClearRenderTargetView(hud[bi], bg, 0, nullptr); // scene written in the HUD pass
                g.cmd->ClearRenderTargetView(hud[bi], white, 1, &box);
                auto b1 = tr(bb, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
                g.cmd->ResourceBarrier(1, &b1);
                g.submit();
            };
            f.ui_mask = true;
            int tag_ok = 0;
            for (int i = 0; i < 400; ++i) {
                uicap::note_frame(1000 + i); // the game thread hands over this frame's data
                game_frame_sc();
                if (uicap::frame_tag() == (uint64_t)(1000 + i)) ++tag_ok;
                r.begin_present(true);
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
                uicap::next_present(); // the swap chain's other buffer is presented before this one is drawn again
            }
            ID3D12Resource* keep = g_target;
            g_target = bb;
            const long covered_cap = non_white_in_box();
            const double lc = mean_changed_luma(g, bg);
            if (!save_backbuffer(g, out + "_hudcopy.png")) ++fails;
            g_target = keep;
            std::printf("HUD copy: %s [%s]; avatar pixels over the HUD box %ld; avatar still drawn (luma %.1f)\n", r.ui_status().c_str(),
                        uicap::status().c_str(), covered_cap, lc);
            std::printf("frame pairing: %d of 400 frames paired with their own data\n", tag_ok);
            if (tag_ok < 395) {
                std::printf("FAIL: frame pairing\n");
                ++fails;
            }
            if (covered_cap > covered_before / 50 || r.ui_status().find("screen copy") == std::string::npos || lc < 1.0) {
                std::printf("FAIL: HUD copy not used\n");
                ++fails;
            }
            // the game changes: the chosen pass now holds the previous frame (avatar included). The mod must notice and
            // stop hiding the avatar.
            late_scene = true;
            // avatar pixels outside the HUD box (differ from the background)
            auto avatar_px = [&]() {
                const auto px = read_target(g);
                long n = 0;
                for (UINT y = 0; y < H; ++y)
                    for (UINT x = 0; x < W; ++x) {
                        if ((LONG)x >= box.left && (LONG)x < box.right && (LONG)y >= box.top && (LONG)y < box.bottom) continue;
                        const uint8_t* q = &px[((size_t)y * W + x) * 4];
                        if (std::abs(q[0] - (int)(bg[0] * 255 + 0.5f)) > 8 || std::abs(q[1] - (int)(bg[1] * 255 + 0.5f)) > 8 ||
                            std::abs(q[2] - (int)(bg[2] * 255 + 0.5f)) > 8)
                            ++n;
                    }
                return n;
            };
            g_target = bb;
            const long px_good = avatar_px();
            g_target = keep;
            long ll = 1L << 30;
            for (int i = 0; i < 200; ++i) {
                game_frame_sc();
                r.begin_present(true);
                r.render(f);
                g.wait();
                if (i >= 190) { // the darkest of the last frames (an old frame in the copy makes the avatar blink)
                    g_target = bb;
                    ll = std::min(ll, avatar_px());
                    g_target = keep;
                }
                uicap::next_present();
            }
            std::printf("HUD copy after the game changed: %s; avatar pixels outside the HUD box %ld (fewest of the last 10 frames), %ld before\n",
                        r.ui_status().c_str(), ll, px_good);
            if (ll < px_good * 0.9) {
                std::printf("FAIL: a copy holding the previous frame hides the avatar\n");
                ++fails;
            }
            r.begin_present(false);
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

    std::printf("renderer status: %s\n", r.status().c_str());
    std::printf(fails ? "FAIL\n" : "done\n");
    r.clear_model();
    return fails;
}
