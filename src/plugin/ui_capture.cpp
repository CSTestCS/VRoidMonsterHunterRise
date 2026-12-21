#include "ui_capture.hpp"

#include <windows.h>

#include <atomic>

namespace vam::uicap {
namespace {

constexpr int kMaxBuf = 4;
constexpr int kResourceBarrierIndex = 26;     // ID3D12GraphicsCommandList vtable slots
constexpr int kOmSetRenderTargetsIndex = 46;

struct Buf {
    std::atomic<ID3D12Resource*> res{nullptr};   // swap chain buffer (not AddRef'd: the swap chain keeps it)
    std::atomic<void*> active_list{nullptr};     // command list in which it is in the render target state
    std::atomic<bool> fresh{false};              // made a render target, no pass started yet (nothing drawn)
    // Pass boundaries of the game's frame on this buffer. A "use" starts with a barrier out of PRESENT; each use is
    // stamped with the present count. Overlays drawn onto the buffer after the mod's own drawing (REFramework's menu)
    // carry the same stamp as the mod's drawing and are ignored; a use with a newer stamp starts a new frame.
    std::atomic<int> boundaries{0};
    std::atomic<unsigned> window{0};             // stamp of the frame being counted
    std::atomic<unsigned> own_stamp{~0u};        // stamp of the mod's own last drawing into it
    std::atomic<bool> ignored{false};            // the current use is an overlay after the mod's drawing
    std::atomic<unsigned> copied{0};             // bit k: a copy was recorded at boundary k
    std::atomic<ID3D12Resource*> cap[kSlots]{};  // copies, owned here, rest in COPY_DEST
};
Buf g_buf[kMaxBuf];

using PFN_Barrier = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, const D3D12_RESOURCE_BARRIER*);
using PFN_OMSetRenderTargets = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, BOOL,
                                                          const D3D12_CPU_DESCRIPTOR_HANDLE*);
PFN_Barrier g_orig_barrier = nullptr;
PFN_OMSetRenderTargets g_orig_omset = nullptr;
std::atomic<bool> g_enabled{false};
std::atomic<bool> g_installed{false};
std::atomic<int> g_only{-1};
int g_trim_in{-1}; // render thread: presents until the copies of the other slots are released
std::atomic<void*> g_own[4]{};
std::atomic<unsigned long long> g_starts{0};   // frames started on a screen buffer (barrier out of PRESENT)
std::atomic<unsigned long long> g_rt{0};       // screen buffer moved to render target
std::atomic<unsigned long long> g_copies{0};
std::atomic<unsigned> g_present{1};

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

int find_buf(ID3D12Resource* r) {
    if (r == nullptr) return -1;
    for (int i = 0; i < kMaxBuf; ++i)
        if (g_buf[i].res.load(std::memory_order_relaxed) == r) return i;
    return -1;
}

// A pass boundary in `self` while buffer b is a render target there: copy it (it is in RENDER_TARGET now).
void boundary(ID3D12GraphicsCommandList* self, Buf& b) {
    const int k = b.boundaries.fetch_add(1);
    if (k >= kSlots) return;
    const int only = g_only.load(std::memory_order_relaxed);
    if (only >= 0 && only != k) return;
    ID3D12Resource* src = b.res.load();
    ID3D12Resource* dst = b.cap[k].load();
    if (src == nullptr || dst == nullptr) return;
    const D3D12_RESOURCE_BARRIER b0 = transition(src, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    const D3D12_RESOURCE_BARRIER b1 = transition(src, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    g_orig_barrier(self, 1, &b0); // the original: our own hook must not see these
    self->CopyResource(dst, src);
    g_orig_barrier(self, 1, &b1);
    b.copied.fetch_or(1u << k);
    g_copies.fetch_add(1, std::memory_order_relaxed);
}

void STDMETHODCALLTYPE hook_barrier(ID3D12GraphicsCommandList* self, UINT n, const D3D12_RESOURCE_BARRIER* bs) {
    if (g_enabled.load(std::memory_order_relaxed) && bs != nullptr) {
        const bool own = is_own(self);
        for (UINT i = 0; i < n; ++i) {
            const auto& x = bs[i];
            if (x.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION || x.Flags != D3D12_RESOURCE_BARRIER_FLAG_NONE) continue;
            const int bi = find_buf(x.Transition.pResource);
            if (bi < 0) continue;
            Buf& b = g_buf[bi];
            const unsigned now = g_present.load();
            if (own) {
                b.own_stamp = now;
                continue;
            }
            if (x.Transition.StateBefore == D3D12_RESOURCE_STATE_PRESENT) {
                g_starts.fetch_add(1, std::memory_order_relaxed);
                b.active_list = nullptr;
                b.ignored = now == b.own_stamp.load();
                if (!b.ignored && b.window.load() != now) {
                    b.window = now; // the game's next frame on this buffer
                    b.boundaries = 0;
                    b.copied = 0;
                }
            }
            if (b.ignored.load()) continue;
            if (x.Transition.StateBefore == D3D12_RESOURCE_STATE_RENDER_TARGET && b.active_list.load() == self) {
                if (!b.fresh.exchange(false)) boundary(self, b); // last chance: still a render target until this runs
                b.active_list = nullptr;
            }
            if (x.Transition.StateAfter == D3D12_RESOURCE_STATE_RENDER_TARGET && x.Transition.StateBefore != D3D12_RESOURCE_STATE_RENDER_TARGET) {
                b.active_list = self;
                b.fresh = true;
                g_rt.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    g_orig_barrier(self, n, bs);
}

void STDMETHODCALLTYPE hook_omset(ID3D12GraphicsCommandList* self, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* rts, BOOL single,
                                  const D3D12_CPU_DESCRIPTOR_HANDLE* ds) {
    if (g_enabled.load(std::memory_order_relaxed) && !is_own(self)) {
        for (auto& b : g_buf)
            if (b.active_list.load(std::memory_order_relaxed) == self) {
                // the first pass after the buffer became a render target starts drawing into it: nothing to copy yet
                if (!b.fresh.exchange(false)) boundary(self, b);
            }
    }
    g_orig_omset(self, n, rts, single, ds);
}

bool patch(void** slot, void* fn, void** orig) {
    DWORD old = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) return false;
    *orig = *slot;
    InterlockedExchangePointer(slot, fn);
    DWORD tmp = 0;
    VirtualProtect(slot, sizeof(void*), old, &tmp);
    FlushInstructionCache(GetCurrentProcess(), slot, sizeof(void*));
    return true;
}

} // namespace

bool install(ID3D12GraphicsCommandList* list) {
    if (g_installed.load()) return true;
    if (list == nullptr) return false;
    void** vtable = *(void***)list;
    void* ob = nullptr;
    void* oo = nullptr;
    // set the originals before the hooks can run
    g_orig_barrier = (PFN_Barrier)vtable[kResourceBarrierIndex];
    g_orig_omset = (PFN_OMSetRenderTargets)vtable[kOmSetRenderTargetsIndex];
    if (!patch(&vtable[kResourceBarrierIndex], (void*)&hook_barrier, &ob)) return false;
    if (!patch(&vtable[kOmSetRenderTargetsIndex], (void*)&hook_omset, &oo)) {
        void* dummy = nullptr;
        patch(&vtable[kResourceBarrierIndex], ob, &dummy);
        return false;
    }
    g_installed = true;
    return true;
}

void set_enabled(bool on) {
    const bool was = g_enabled.exchange(on && g_installed.load());
    if (was && !on)
        for (auto& b : g_buf) b.active_list = nullptr;
}

void add_own_list(void* list) {
    for (auto& o : g_own) {
        void* expected = nullptr;
        if (o.load() == list) return;
        if (o.compare_exchange_strong(expected, list)) return;
    }
}

void set_buffers(const std::vector<ID3D12Resource*>& buffers) {
    for (int i = 0; i < kMaxBuf; ++i) {
        ID3D12Resource* want = i < (int)buffers.size() ? buffers[i] : nullptr;
        if (g_buf[i].res.load() == want) continue;
        g_buf[i].active_list = nullptr;
        g_buf[i].boundaries = 0;
        g_buf[i].copied = 0;
        g_buf[i].res = want;
    }
}

void next_present() { g_present.fetch_add(1); }

void set_only_slot(int slot) {
    if (g_only.exchange(slot) != slot && slot >= 0) g_trim_in = 30; // after the game's lists using them have run
}

ID3D12Resource* take_capture(ID3D12Device* dev, ID3D12Resource* bb, int slot, int& boundaries) {
    boundaries = 0;
    const int bi = find_buf(bb);
    if (bi < 0) return nullptr;
    Buf& b = g_buf[bi];
    boundaries = b.boundaries.load();
    const unsigned copied = b.copied.exchange(0);
    if (g_trim_in > 0 && --g_trim_in == 0) {
        const int only = g_only.load();
        for (auto& x : g_buf)
            for (int k = 0; k < kSlots; ++k)
                if (k != only)
                    if (ID3D12Resource* r = x.cap[k].exchange(nullptr)) r->Release();
    }
    const auto bd = bb->GetDesc();
    for (int k = 0; k < kSlots; ++k) {
        ID3D12Resource* c = b.cap[k].load();
        if (c != nullptr) continue;
        if (g_only.load() >= 0 && g_only.load() != k) continue; // not needed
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
            b.cap[k] = r;
    }
    if (slot < 0 || slot >= kSlots || (copied & (1u << slot)) == 0) return nullptr;
    ID3D12Resource* c = b.cap[slot].load();
    if (c == nullptr) return nullptr;
    const auto cd = c->GetDesc();
    if (cd.Width != bd.Width || cd.Height != bd.Height || cd.Format != bd.Format) return nullptr;
    return c;
}

void reset() {
    for (auto& b : g_buf) {
        b.res = nullptr;
        b.active_list = nullptr;
        b.boundaries = 0;
        b.copied = 0;
        for (auto& c : b.cap)
            if (ID3D12Resource* r = c.exchange(nullptr)) r->Release();
    }
}

std::string status() {
    if (!g_installed.load()) return "not installed";
    return std::to_string(g_starts.load()) + " frames started on the screen buffers, " + std::to_string(g_rt.load()) +
           " drawn into, " + std::to_string(g_copies.load()) + " copies";
}

} // namespace vam::uicap
