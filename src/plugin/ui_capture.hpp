// Puts the avatar behind the game's HUD.
//
// The GPU runs the game's command lists in the order they are submitted (ExecuteCommandLists), which is not the
// order they are recorded in: the game records on several threads. So the mod watches the submissions and can run
// its own command list *between* two of the game's lists: a "cut". Cuts are counted back from the end of the game's
// frame (cut 1 = just before the last command list of the frame, cut 2 = before the one before it, ...), using the
// previous frame's count, so they keep their meaning when the scene before them needs more or fewer lists.
//
// At a cut the mod can copy the screen buffer (to find out what the game has drawn into it by then) or draw the
// avatar into it: drawn just before the game's HUD lists, the avatar is simply behind the HUD, as if the game had
// drawn it. The renderer searches the cut (AvatarRenderer::begin_present).
//
// Hooks (vtables are shared by every object of a type):
//   ID3D12CommandQueue::ExecuteCommandLists    the submissions; cuts happen here
//   ID3D12GraphicsCommandList::ResourceBarrier which lists touch a screen buffer, and the buffer's state between lists
//   ID3D12GraphicsCommandList::Reset           forgets what a reused list recorded before
//   ID3D12GraphicsCommandList::OMSetRenderTargets (frame pairing only)
// With UI layering off, the hooks only pair frames (below) and pass everything straight on.
//
// Frame pairing: the first command the game records after a present belongs to the frame it renders next, and
// the newest frame data handed over by the game thread at that moment is the one that frame was made from.
#pragma once
#include <d3d12.h>

#include <cstdint>
#include <string>
#include <vector>

namespace vam::uicap {

constexpr int kCuts = 64; // cuts that can be used (1..64, counted back from the end of the frame)

// Draws the avatar at a cut: `bb` is in `state` (a D3D12_RESOURCE_STATES value) and must be left in it. Runs on the
// thread that submits the game's command lists. Returns true if it drew.
using DrawFn = bool (*)(ID3D12Resource* bb, int state, void* ctx);

// Render thread. Installs the hooks once; `queue` is the queue the game presents with.
bool install(ID3D12GraphicsCommandList* sample_list, ID3D12CommandQueue* queue);
void set_enabled(bool on);
// Command lists of the mod itself (never counted).
void add_own_list(void* list);
// The swap chain's buffers (render thread, on every present; cheap when unchanged).
void set_buffers(const std::vector<ID3D12Resource*>& buffers);

// What happened in the frame that is being presented.
struct FrameInfo {
    int cuts{0};                    // command lists the game ran in it after it first touched the screen buffer
    int copied_cut{0};              // the cut the copy was taken at (0: none)
    ID3D12Resource* copy{nullptr};  // that copy (rests in COPY_DEST), if it is of `presented`
    bool drew{false};               // the draw callback drew at its cut
};
// Render thread, at the start of every present callback, before the mod draws anything. `presented` is the buffer
// being presented: anything drawn into it from now on (REFramework's menu) is an overlay, not the game.
FrameInfo next_present(ID3D12Resource* presented);
// For the next frames: copy the screen buffer at this cut (0: none) / draw at this cut (0: none). At the same cut the
// avatar is drawn first, then copied.
void set_copy_cut(int cut);
void set_draw_cut(int cut, DrawFn fn, void* ctx);

// Frame pairing. Game thread: the id of the frame data just handed over. Render thread: the id of the frame data
// the frame being presented was made from (0: not known yet).
void note_frame(uint64_t id);
uint64_t frame_tag();

void reset(); // device reset / resize (GPU idle): forget the buffers and textures
std::string status();

} // namespace vam::uicap
