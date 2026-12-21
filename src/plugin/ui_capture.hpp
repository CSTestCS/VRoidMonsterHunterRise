// Keeps the game's HUD in front of the avatar: MH Rise draws its HUD straight onto the swap chain buffer after the
// scene, and keeps no copy of the picture without the HUD. So the mod takes that copy itself, inside the game's own
// command list, while the game is drawing into the screen buffer.
//
// Two ID3D12GraphicsCommandList methods are hooked (the vtable is shared by every command list):
//   ResourceBarrier     the game moves a swap chain buffer into the render target state: from then on, in that
//                       command list, the buffer is being drawn into. The barrier names the buffer itself, so nothing
//                       has to be matched or looked up in the game's own objects.
//   OMSetRenderTargets  each new pass in that list is a "pass boundary" (numbered from 0 in each frame).
// The buffer is copied at one chosen boundary per frame. The renderer tries the boundaries one after the other and
// keeps the one just before the HUD (AvatarRenderer::begin_present).
//
// The same hooks pair the game's frames with the mod's: the first command the game records after a present
// belongs to the frame it renders next, and the newest frame data handed over by the game thread at that moment
// is the one that frame was made from.
#pragma once
#include <d3d12.h>

#include <cstdint>
#include <string>
#include <vector>

namespace vam::uicap {

constexpr int kSlots = 64; // pass boundaries that can be copied (0..63)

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
// The boundary to copy at (-1: none).
void set_only_slot(int slot);

// Frame pairing. Game thread: the id of the frame data just handed over. Render thread: the id of the frame data
// the frame being presented was made from (0: not known yet).
void note_frame(uint64_t id);
uint64_t frame_tag();

// Render thread, once per present before the mod draws: creates the copy texture (once per buffer) and returns the
// copy of `bb` taken at boundary `slot` in this frame, or nullptr if there was none. `boundaries` gets the number of
// pass boundaries on `bb` in this frame. The copy rests in COPY_DEST.
ID3D12Resource* take_capture(ID3D12Device* dev, ID3D12Resource* bb, int slot, int& boundaries);

void reset(); // device reset / resize (GPU idle): forget the buffers and textures
std::string status();

} // namespace vam::uicap
