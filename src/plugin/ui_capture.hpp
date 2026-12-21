// Keeps the game's HUD in front of the avatar: MH Rise draws its HUD straight onto the swap chain buffer after the
// scene, and keeps no copy of the picture without the HUD. So the mod takes that copy itself, inside the game's own
// command list, while the game is drawing into the screen buffer.
//
// Two ID3D12GraphicsCommandList methods are hooked (the vtable is shared by every command list):
//   ResourceBarrier     the game moves a swap chain buffer into the render target state: from then on, in that
//                       command list, the buffer is being drawn into. The barrier names the buffer itself, so nothing
//                       has to be matched or looked up in the game's own objects.
//   OMSetRenderTargets  each new pass in that list is a "pass boundary": the buffer holds everything drawn so far.
// At the first few pass boundaries (and when the buffer leaves the render target state) a copy of the buffer is
// recorded into one of the mod's textures. One of those copies is the finished picture just before the HUD pass;
// the renderer tries them and keeps the one that fits (AvatarRenderer::begin_present).
#pragma once
#include <d3d12.h>

#include <string>
#include <vector>

namespace vam::uicap {

constexpr int kSlots = 6; // copies per frame while searching: pass boundaries 0..5

// Render thread. Installs the hooks once (from any command list of the game's device).
bool install(ID3D12GraphicsCommandList* sample_list);
void set_enabled(bool on);
// Command lists of the mod itself (never copied from).
void add_own_list(void* list);
// The swap chain's buffers (render thread, on every present; cheap when unchanged).
void set_buffers(const std::vector<ID3D12Resource*>& buffers);
// Render thread, at the start of every present callback (before the mod draws): drawing into a buffer after this
// and before the game's next frame on it is an overlay (REFramework's menu), not the game.
void next_present();
// -1: copy at every boundary up to kSlots (searching); else only at that boundary.
void set_only_slot(int slot);

// Render thread, once per present before the mod draws: creates the copy textures (once per buffer) and returns the
// copy of `bb` taken at boundary `slot` since its last present, or nullptr if there was none. `boundaries` gets the
// number of pass boundaries on `bb` since then. The copy rests in COPY_DEST.
ID3D12Resource* take_capture(ID3D12Device* dev, ID3D12Resource* bb, int slot, int& boundaries);

void reset(); // device reset / resize (GPU idle): forget the buffers and textures
std::string status();

} // namespace vam::uicap
