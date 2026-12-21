#include "ui_capture.hpp"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <mutex>

namespace vam::uicap {
namespace {

constexpr int kMaxBuf = 4;
constexpr int kOmSetRenderTargetsIndex = 46; // ID3D12GraphicsCommandList vtable slot

struct Buf {
    std::atomic<uint64_t> handle{0};
    std::atomic<ID3D12Resource*> res{nullptr};      // swap chain buffer (not AddRef'd: lives as long as the swap chain)
    std::atomic<ID3D12Resource*> cap[kSlots]{};     // captures, owned here, rest in COPY_DEST
    std::atomic<int> binds{0};                      // binds recorded since the last present of this buffer
    std::atomic<int> captured{0};                   // copies recorded since the last present
};
Buf g_buf[kMaxBuf];

using PFN_OMSetRenderTargets = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, BOOL,
                                                          const D3D12_CPU_DESCRIPTOR_HANDLE*);
PFN_OMSetRenderTargets g_orig = nullptr;
std::atomic<bool> g_enabled{false};
std::atomic<bool> g_installed{false};
std::atomic<void*> g_own[4]{};
std::atomic<uint64_t> g_calls{0};
std::atomic<uint64_t> g_copies{0};

// Distinct handles the game bound, in a lock-free open-addressed table (the hook runs thousands of times a frame).
// Only collected until the swap chain buffers are mapped.
constexpr int kSeen = 1024;
std::atomic<uint64_t> g_seen[kSeen]{};
std::atomic<bool> g_collect{true};
std::atomic<int> g_need{2}; // swap chain buffer count

void remember(uint64_t h) {
    uint64_t x = h * 0x9E3779B97F4A7C15ull;
    for (int probe = 0; probe < 8; ++probe) {
        auto& slot = g_seen[(x >> 54) & (kSeen - 1)];
        uint64_t cur = slot.load(std::memory_order_relaxed);
        if (cur == h) return;
        if (cur == 0 && slot.compare_exchange_strong(cur, h, std::memory_order_relaxed)) return;
        if (cur == h) return;
        x += 0x9E3779B97F4A7C15ull;
    }
}

bool is_own(void* list) {
    for (auto& o : g_own)
        if (o.load(std::memory_order_relaxed) == list) return true;
    return false;
}

D3D12_RESOURCE_BARRIER transition(ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b) {
    D3D12_RESOURCE_BARRIER x{};
    x.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    x.Transition.pResource = r;
    x.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    x.Transition.StateBefore = a;
    x.Transition.StateAfter = b;
    return x;
}

void STDMETHODCALLTYPE hook(ID3D12GraphicsCommandList* self, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* rts, BOOL single,
                            const D3D12_CPU_DESCRIPTOR_HANDLE* ds) {
    if (g_enabled.load(std::memory_order_relaxed) && n >= 1 && rts != nullptr && !is_own(self)) {
        const uint64_t h = rts[0].ptr;
        g_calls.fetch_add(1, std::memory_order_relaxed);
        int bi = -1;
        for (int i = 0; i < kMaxBuf; ++i)
            if (h != 0 && g_buf[i].handle.load(std::memory_order_relaxed) == h) bi = i;
        if (bi >= 0) {
            Buf& b = g_buf[bi];
            const int c = b.binds.fetch_add(1);
            // the 2nd and 3rd binds of the frame: the buffer was a render target in an earlier pass of this frame and
            // is still one now, so it can be copied without knowing anything else about the game's state
            if (c >= 1 && c <= kSlots && self->GetType() == D3D12_COMMAND_LIST_TYPE_DIRECT) {
                ID3D12Resource* src = b.res.load();
                ID3D12Resource* dst = b.cap[c - 1].load();
                if (src && dst) {
                    const auto b0 = transition(src, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
                    const auto b1 = transition(src, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
                    self->ResourceBarrier(1, &b0);
                    self->CopyResource(dst, src);
                    self->ResourceBarrier(1, &b1);
                    b.captured.fetch_add(1);
                    g_copies.fetch_add(1, std::memory_order_relaxed);
                }
            }
        } else if (h != 0 && g_collect.load(std::memory_order_relaxed)) {
            remember(h);
        }
    }
    g_orig(self, n, rts, single, ds);
}

} // namespace

bool install(ID3D12GraphicsCommandList* list) {
    if (g_installed.load()) return true;
    if (list == nullptr) return false;
    void** vtable = *(void***)list;
    void** slot = &vtable[kOmSetRenderTargetsIndex];
    DWORD old = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) return false;
    g_orig = (PFN_OMSetRenderTargets)*slot;
    InterlockedExchangePointer(slot, (void*)&hook);
    DWORD tmp = 0;
    VirtualProtect(slot, sizeof(void*), old, &tmp);
    FlushInstructionCache(GetCurrentProcess(), slot, sizeof(void*));
    g_installed = true;
    return true;
}

void set_enabled(bool on) { g_enabled = on && g_installed.load(); }

void add_own_list(void* list) {
    for (auto& o : g_own) {
        void* expected = nullptr;
        if (o.load() == list) return;
        if (o.compare_exchange_strong(expected, list)) return;
    }
}

std::vector<uint64_t> recent_handles() {
    std::vector<uint64_t> out;
    for (auto& v : g_seen) {
        const uint64_t h = v.load(std::memory_order_relaxed);
        if (h != 0) out.push_back(h);
    }
    return out;
}

void map_handle(uint64_t handle, ID3D12Resource* buffer) {
    if (handle == 0 || buffer == nullptr) return;
    for (auto& b : g_buf)
        if (b.handle.load() == handle && b.res.load() == buffer) return;
    // a handle now pointing at another buffer, or a buffer with another handle: replace that entry
    for (auto& b : g_buf) {
        if (b.handle.load() == handle || b.res.load() == buffer) {
            b.handle = 0;
            b.res = buffer;
            b.binds = 0;
            b.handle = handle;
            return;
        }
    }
    for (auto& b : g_buf) {
        if (b.handle.load() == 0 && b.res.load() == nullptr) {
            b.res = buffer;
            b.binds = 0;
            b.handle = handle;
            return;
        }
    }
}

int mapped_count() {
    int n = 0;
    for (auto& b : g_buf) n += b.handle.load() != 0 ? 1 : 0;
    return n;
}

ID3D12Resource* take_capture(ID3D12Device* dev, ID3D12Resource* bb, int slot, int& binds_this_frame) {
    binds_this_frame = 0;
    for (auto& b : g_buf) {
        if (b.res.load() != bb || b.handle.load() == 0) continue;
        binds_this_frame = b.binds.exchange(0);
        const int captured = b.captured.exchange(0);
        // capture textures, created once (same size and format as the buffer)
        for (auto& c : b.cap) {
            if (c.load() != nullptr) continue;
            const auto bd = bb->GetDesc();
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC rd{};
            rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            rd.Width = bd.Width;
            rd.Height = bd.Height;
            rd.DepthOrArraySize = 1;
            rd.MipLevels = 1;
            rd.Format = bd.Format;
            rd.SampleDesc.Count = 1;
            ID3D12Resource* r = nullptr;
            if (SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                       __uuidof(ID3D12Resource), (void**)&r)))
                c = r;
        }
        if (slot < 0 || slot >= kSlots || captured <= slot) return nullptr;
        return b.cap[slot].load();
    }
    return nullptr;
}

void reset() {
    for (auto& b : g_buf) {
        b.handle = 0;
        b.res = nullptr;
        b.binds = 0;
        b.captured = 0;
    }
    // called after the renderer waited for the GPU on a device reset / resize (the game waits as well)
    for (auto& b : g_buf)
        for (auto& c : b.cap) {
            if (ID3D12Resource* r = c.exchange(nullptr)) r->Release();
        }
    for (auto& v : g_seen) v = 0;
    g_collect = true;
}

void set_buffer_count(int n) {
    g_need = std::clamp(n, 1, kMaxBuf);
    g_collect = mapped_count() < g_need.load();
}

std::string status() {
    if (!g_installed.load()) return "not installed";
    return std::to_string(mapped_count()) + " screen buffer(s) matched, " + std::to_string(g_copies.load()) + " copies";
}

} // namespace vam::uicap
