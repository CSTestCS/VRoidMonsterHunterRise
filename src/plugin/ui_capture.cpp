#include "ui_capture.hpp"

#include <windows.h>

#include <atomic>
#include <mutex>
#include <unordered_map>

namespace vam::uicap {
namespace {

constexpr int kMaxBuf = 4;
constexpr int kListResetIndex = 10;          // ID3D12GraphicsCommandList vtable slots
constexpr int kResourceBarrierIndex = 26;
constexpr int kOmSetRenderTargetsIndex = 46;
constexpr int kExecuteCommandListsIndex = 10; // ID3D12CommandQueue vtable slot
constexpr int kRing = 8;                      // the mod's own copy command lists

struct Buf {
    std::atomic<ID3D12Resource*> res{nullptr};  // swap chain buffer (not AddRef'd: the swap chain keeps it)
    std::atomic<unsigned> presented{0};         // stamp of the present that showed it last
    ID3D12Resource* cap{nullptr};               // the copy, owned here, rests in COPY_DEST (render thread only)
};
Buf g_buf[kMaxBuf];

// What a game command list did to the screen buffers, recorded while it was recorded.
struct ListInfo {
    uint8_t mask{0};
    D3D12_RESOURCE_STATES first_before[kMaxBuf]{};
    D3D12_RESOURCE_STATES last_after[kMaxBuf]{};
};
std::mutex g_info_mtx;
std::unordered_map<void*, ListInfo> g_info;

using PFN_Barrier = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, const D3D12_RESOURCE_BARRIER*);
using PFN_OMSetRenderTargets = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, BOOL,
                                                          const D3D12_CPU_DESCRIPTOR_HANDLE*);
using PFN_Reset = HRESULT(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12CommandAllocator*, ID3D12PipelineState*);
using PFN_Execute = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
PFN_Barrier g_orig_barrier = nullptr;
PFN_OMSetRenderTargets g_orig_omset = nullptr;
PFN_Reset g_orig_reset = nullptr;
PFN_Execute g_orig_execute = nullptr;
std::atomic<bool> g_enabled{false};
std::atomic<bool> g_installed{false};
std::atomic<ID3D12CommandQueue*> g_queue{nullptr};
// frame pairing: the newest frame the game thread had handed over when the game started recording its next frame
std::atomic<uint64_t> g_latest_push{0};
std::atomic<uint64_t> g_tag{0};
std::atomic<bool> g_tag_pending{false};
std::atomic<void*> g_overlay_list{nullptr};
std::atomic<void*> g_own[8]{};
std::atomic<unsigned> g_present{1};

// the frame being submitted (g_mtx)
std::mutex g_mtx;
unsigned g_win_stamp{0};   // present stamp of the frame being counted
int g_win_buf{-1};         // the screen buffer it is drawn into
int g_cut{0};              // game lists submitted in it so far
int g_prev_cuts{0};        // the previous frame's count
D3D12_RESOURCE_STATES g_state{D3D12_RESOURCE_STATE_PRESENT}; // the buffer's state after the lists so far
int g_copy_cut{0};
int g_draw_cut{0};
DrawFn g_draw_fn{nullptr};
void* g_draw_ctx{nullptr};
int g_copied_cut{0};
int g_copied_buf{-1};
bool g_drew{false};
unsigned long long g_frames{0}, g_lists{0}, g_copies{0}, g_draws{0}, g_overlays{0};

// copy command lists (g_mtx)
ID3D12Device* g_device{nullptr};
ID3D12CommandAllocator* g_alloc[kRing]{};
ID3D12GraphicsCommandList* g_list[kRing]{};
ID3D12Fence* g_fence{nullptr};
UINT64 g_fence_value[kRing]{};
UINT64 g_fence_next{0};
int g_ring_pos{0};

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

// The first command the game records after a present belongs to the frame it renders next (not to an overlay).
void maybe_tag(void* self) {
    if (!g_tag_pending.load(std::memory_order_relaxed) || is_own(self) || self == g_overlay_list.load(std::memory_order_relaxed)) return;
    if (g_tag_pending.exchange(false)) g_tag = g_latest_push.load();
}

void STDMETHODCALLTYPE hook_barrier(ID3D12GraphicsCommandList* self, UINT n, const D3D12_RESOURCE_BARRIER* bs) {
    if (bs != nullptr && g_installed.load(std::memory_order_relaxed)) {
        // an overlay drawn after the mod (REFramework's menu) starts with the presented buffer leaving PRESENT
        for (UINT i = 0; i < n; ++i)
            if (bs[i].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION && bs[i].Transition.StateBefore == D3D12_RESOURCE_STATE_PRESENT) {
                const int bi = find_buf(bs[i].Transition.pResource);
                if (bi >= 0 && g_buf[bi].presented.load() == g_present.load()) g_overlay_list = self;
            }
        maybe_tag(self);
        if (g_enabled.load(std::memory_order_relaxed) && !is_own(self)) {
            for (UINT i = 0; i < n; ++i) {
                const auto& x = bs[i];
                if (x.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION || (x.Flags & D3D12_RESOURCE_BARRIER_FLAG_BEGIN_ONLY)) continue;
                const int bi = find_buf(x.Transition.pResource);
                if (bi < 0) continue;
                std::lock_guard lk{g_info_mtx};
                ListInfo& li = g_info[self];
                if (!(li.mask & (1u << bi))) li.first_before[bi] = x.Transition.StateBefore;
                li.mask |= (uint8_t)(1u << bi);
                li.last_after[bi] = x.Transition.StateAfter;
            }
        }
    }
    g_orig_barrier(self, n, bs);
}

void STDMETHODCALLTYPE hook_omset(ID3D12GraphicsCommandList* self, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* rts, BOOL single,
                                  const D3D12_CPU_DESCRIPTOR_HANDLE* ds) {
    if (g_installed.load(std::memory_order_relaxed)) maybe_tag(self);
    g_orig_omset(self, n, rts, single, ds);
}

HRESULT STDMETHODCALLTYPE hook_reset(ID3D12GraphicsCommandList* self, ID3D12CommandAllocator* a, ID3D12PipelineState* p) {
    if (g_enabled.load(std::memory_order_relaxed)) {
        std::lock_guard lk{g_info_mtx};
        g_info.erase(self);
    }
    return g_orig_reset(self, a, p);
}

bool ensure_ring() {
    if (g_fence) return true;
    ID3D12CommandQueue* q = g_queue.load();
    if (q == nullptr || FAILED(q->GetDevice(__uuidof(ID3D12Device), (void**)&g_device)) || g_device == nullptr) return false;
    g_device->Release(); // the game keeps the device
    if (FAILED(g_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void**)&g_fence))) {
        g_fence = nullptr;
        return false;
    }
    for (int i = 0; i < kRing; ++i) {
        if (FAILED(g_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), (void**)&g_alloc[i])) ||
            FAILED(g_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_alloc[i], nullptr, __uuidof(ID3D12GraphicsCommandList),
                                               (void**)&g_list[i])))
            return false;
        g_list[i]->Close();
        add_own_list(g_list[i]);
    }
    return true;
}

// Copies buffer b (in `state`) into its copy texture, run on the queue right now (g_mtx held).
void submit_copy(ID3D12CommandQueue* q, int b, D3D12_RESOURCE_STATES state) {
    ID3D12Resource* src = g_buf[b].res.load();
    ID3D12Resource* dst = g_buf[b].cap;
    if (src == nullptr || dst == nullptr || !ensure_ring()) return;
    const int r = g_ring_pos;
    g_ring_pos = (g_ring_pos + 1) % kRing;
    if (g_fence->GetCompletedValue() < g_fence_value[r]) return; // still running (8 frames ago): skip this one
    if (FAILED(g_alloc[r]->Reset()) || FAILED(g_list[r]->Reset(g_alloc[r], nullptr))) return;
    const bool move = state != D3D12_RESOURCE_STATE_COPY_SOURCE;
    if (move) {
        const D3D12_RESOURCE_BARRIER b0 = transition(src, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
        g_list[r]->ResourceBarrier(1, &b0);
    }
    g_list[r]->CopyResource(dst, src);
    if (move) {
        const D3D12_RESOURCE_BARRIER b1 = transition(src, D3D12_RESOURCE_STATE_COPY_SOURCE, state);
        g_list[r]->ResourceBarrier(1, &b1);
    }
    g_list[r]->Close();
    ID3D12CommandList* l[] = {g_list[r]};
    g_orig_execute(q, 1, l);
    g_fence_value[r] = ++g_fence_next;
    q->Signal(g_fence, g_fence_value[r]);
    ++g_copies;
}

void STDMETHODCALLTYPE hook_execute(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* lists) {
    if (q != g_queue.load(std::memory_order_relaxed) || !g_enabled.load(std::memory_order_relaxed) || n == 0 || lists == nullptr) {
        g_orig_execute(q, n, lists);
        return;
    }
    for (UINT i = 0; i < n; ++i)
        if (is_own(lists[i])) {
            g_orig_execute(q, n, lists);
            return;
        }
    std::unique_lock lk{g_mtx};
    UINT start = 0;
    for (UINT i = 0; i < n; ++i) {
        ListInfo li;
        {
            std::lock_guard ik{g_info_mtx};
            if (auto it = g_info.find(lists[i]); it != g_info.end()) {
                li = it->second;
                g_info.erase(it);
            }
        }
        const unsigned now = g_present.load();
        bool overlay = false;
        for (int b = 0; b < kMaxBuf; ++b)
            if ((li.mask & (1u << b)) && g_buf[b].presented.load() == now) overlay = true;
        if (overlay) {
            ++g_overlays;
            continue;
        }
        if (g_win_stamp != now) {
            if (li.mask == 0) continue; // the frame has not reached the screen buffer yet
            g_win_stamp = now;
            g_win_buf = 0;
            while (!(li.mask & (1u << g_win_buf))) ++g_win_buf;
            g_cut = 0;
            g_state = D3D12_RESOURCE_STATE_PRESENT;
            ++g_frames;
        }
        const int wb = g_win_buf;
        const int t = g_prev_cuts - g_cut; // this list's cut, counted back from the end
        ++g_cut;
        ++g_lists;
        const bool do_copy = g_copy_cut > 0 && t == g_copy_cut && g_buf[wb].cap != nullptr;
        const bool do_draw = g_draw_cut > 0 && t == g_draw_cut && g_draw_fn != nullptr && !g_drew;
        if (do_copy || do_draw) {
            const D3D12_RESOURCE_STATES state = (li.mask & (1u << wb)) ? li.first_before[wb] : g_state;
            if (i > start) g_orig_execute(q, i - start, lists + start);
            start = i;
            if (do_draw) {
                ID3D12Resource* bb = g_buf[wb].res.load();
                const DrawFn fn = g_draw_fn;
                void* ctx = g_draw_ctx;
                lk.unlock(); // the drawing submits the mod's own list through this hook
                const bool drew = bb != nullptr && fn(bb, (int)state, ctx);
                lk.lock();
                if (drew) {
                    g_drew = true;
                    ++g_draws;
                }
            }
            if (do_copy) { // after the avatar, if it was drawn here: then the rest of the frame should only add the HUD
                submit_copy(q, wb, state);
                g_copied_cut = t;
                g_copied_buf = wb;
            }
        }
        if (li.mask & (1u << wb)) g_state = li.last_after[wb];
    }
    if (start < n) g_orig_execute(q, n - start, lists + start);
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

bool install(ID3D12GraphicsCommandList* list, ID3D12CommandQueue* queue) {
    if (queue) g_queue = queue;
    if (g_installed.load()) return true;
    if (list == nullptr || queue == nullptr) return false;
    void** vt = *(void***)list;
    void** qvt = *(void***)queue;
    // set the originals before the hooks can run
    g_orig_barrier = (PFN_Barrier)vt[kResourceBarrierIndex];
    g_orig_omset = (PFN_OMSetRenderTargets)vt[kOmSetRenderTargetsIndex];
    g_orig_reset = (PFN_Reset)vt[kListResetIndex];
    g_orig_execute = (PFN_Execute)qvt[kExecuteCommandListsIndex];
    void* o = nullptr;
    if (!patch(&vt[kResourceBarrierIndex], (void*)&hook_barrier, &o)) return false;
    patch(&vt[kOmSetRenderTargetsIndex], (void*)&hook_omset, &o);
    patch(&vt[kListResetIndex], (void*)&hook_reset, &o);
    patch(&qvt[kExecuteCommandListsIndex], (void*)&hook_execute, &o);
    g_installed = true;
    return true;
}

void set_enabled(bool on) {
    const bool was = g_enabled.exchange(on && g_installed.load());
    if (was != g_enabled.load()) {
        {
            std::lock_guard ik{g_info_mtx};
            g_info.clear();
        }
        std::lock_guard lk{g_mtx};
        g_win_stamp = 0;
        g_prev_cuts = 0;
    }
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
        std::lock_guard lk{g_mtx};
        g_buf[i].res = want;
        if (g_buf[i].cap) {
            g_buf[i].cap->Release(); // GPU idle: only changes after a reset
            g_buf[i].cap = nullptr;
        }
    }
}

FrameInfo next_present(ID3D12Resource* presented) {
    FrameInfo fi;
    std::lock_guard lk{g_mtx};
    const unsigned now = g_present.load();
    const int pb = find_buf(presented);
    if (g_win_stamp == now) {
        fi.cuts = g_cut;
        g_prev_cuts = g_cut;
    }
    fi.drew = g_drew;
    if (g_copied_cut > 0 && g_copied_buf >= 0 && g_copied_buf == pb) {
        fi.copied_cut = g_copied_cut;
        fi.copy = g_buf[pb].cap;
    }
    g_copied_cut = 0;
    g_copied_buf = -1;
    g_drew = false;
    // the copy textures are made here, on the render thread
    if (g_copy_cut > 0 && g_enabled.load() && g_queue.load()) {
        if (!g_device) ensure_ring();
        for (auto& b : g_buf) {
            ID3D12Resource* r = b.res.load();
            if (r == nullptr || b.cap != nullptr || g_device == nullptr) continue;
            const auto bd = r->GetDesc();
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
            if (FAILED(g_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                         __uuidof(ID3D12Resource), (void**)&b.cap)))
                b.cap = nullptr;
        }
    }
    const unsigned next = g_present.fetch_add(1) + 1;
    if (pb >= 0) g_buf[pb].presented = next;
    g_overlay_list = nullptr;
    g_tag_pending = true;
    return fi;
}

void set_copy_cut(int cut) {
    std::lock_guard lk{g_mtx};
    g_copy_cut = cut;
}

void set_draw_cut(int cut, DrawFn fn, void* ctx) {
    std::lock_guard lk{g_mtx};
    g_draw_cut = cut;
    g_draw_fn = fn;
    g_draw_ctx = ctx;
}

void note_frame(uint64_t id) { g_latest_push = id; }
uint64_t frame_tag() { return g_tag.load(); }

void reset() {
    std::lock_guard lk{g_mtx};
    for (auto& b : g_buf) {
        b.res = nullptr;
        b.presented = 0;
        if (b.cap) b.cap->Release();
        b.cap = nullptr;
    }
    g_win_stamp = 0;
    g_prev_cuts = 0;
    g_copied_cut = 0;
    g_copied_buf = -1;
}

std::string status() {
    if (!g_installed.load()) return "not installed";
    std::lock_guard lk{g_mtx};
    return std::to_string(g_frames) + " frames, " + std::to_string(g_lists) + " game command lists after the screen buffer was first used, " +
           std::to_string(g_prev_cuts) + " in the last frame; " + std::to_string(g_copies) + " copies, " + std::to_string(g_draws) +
           " drawn between the game's lists";
}

} // namespace vam::uicap
