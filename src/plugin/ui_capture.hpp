// Keeps the game's HUD in front of the avatar: MH Rise draws its HUD straight onto the swap chain buffer after the
// scene, and keeps no copy of the picture without the HUD. This hooks ID3D12GraphicsCommandList::OMSetRenderTargets
// (the vtable is shared by every command list) and, when the game binds a swap chain buffer as a render target again
// later in a frame (the HUD pass after the scene was written), records a copy of the buffer into the mod's own
// texture right there in the game's command list. That copy is the picture without the HUD.
//
// The game's render target view handles are matched to swap chain buffers through the game's own render target
// objects (via.render.layer.Output "OutputTarget"), which hold both.
#pragma once
#include <d3d12.h>

#include <cstdint>
#include <string>
#include <vector>

namespace vam::uicap {

constexpr int kSlots = 2; // captures per buffer: before the 2nd and before the 3rd bind of the frame

// Render thread. Installs the hook once (from any command list of the game's device).
bool install(ID3D12GraphicsCommandList* sample_list);
void set_enabled(bool on);
// Command lists of the mod itself (never captured from).
void add_own_list(void* list);

// Game thread: render target view handles the game bound recently (first target), to match against.
std::vector<uint64_t> recent_handles();
// Game thread: the game uses `handle` to draw into swap chain buffer `buffer`.
void map_handle(uint64_t handle, ID3D12Resource* buffer);
int mapped_count();
// Render thread: the swap chain's buffer count; handles stop being collected once that many are matched.
void set_buffer_count(int n);

// Render thread, once per present (before the mod draws): creates capture textures for mapped buffers and returns
// the capture of `bb` from this frame at `slot`, or nullptr if the game did not bind `bb` that often. Resets the
// frame's bind count of `bb`. The capture rests in COPY_DEST.
ID3D12Resource* take_capture(ID3D12Device* dev, ID3D12Resource* bb, int slot, int& binds_this_frame);

void reset(); // device reset / resize: forget mappings and textures
std::string status();

} // namespace vam::uicap
