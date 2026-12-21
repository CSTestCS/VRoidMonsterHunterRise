// Draws a skinned VRM avatar into the game's back buffer with D3D12 (MToon-style toon shading).
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "../core/math.hpp"
#include "../core/vrm.hpp"
#include "../core/materials.hpp"
#include "../core/fbx.hpp"

struct ID3D12Device;
struct ID3D12CommandQueue;
struct IDXGISwapChain3;
struct ID3D12Resource;

namespace vam {

struct FrameData {
    uint64_t id{0}; // set when handed to the render thread (frame pairing)
    bool draw{false};
    Mat4 view_proj{};
    Vec3 camera_pos{};
    bool reverse_z{true};
    std::vector<Mat4> palette;
    ID3D12Resource* scene_depth{nullptr}; // may be null (no occlusion)
    // The game's image before its UI is drawn (may be null). Where the finished frame differs from it, there is UI,
    // and the avatar is not drawn there so the UI stays in front.
    ID3D12Resource* scene_output{nullptr};
    bool ui_mask{true};
    bool occlusion{true};
    float brightness{1.0f};
    float ambient{0.25f};
    float shade_strength{1.0f};
    Vec3 light_dir{0.3f, 0.8f, 0.5f}; // towards the light, world space
    bool flip_winding{false};
    float depth_bias{0.0005f};
    // surface preset per avatar material (by material index; missing = the avatar's own toon look)
    std::vector<SurfacePreset> surfaces;
    // scene depth comparison: our projection's z terms (z_ndc = -p10 + p14 / distance) and how far in front of the
    // avatar a surface must be to hide it
    float proj_p10{-1.0f};
    float proj_p14{-0.1f};
    float occlusion_margin{0.15f};

    // lighting from the game: the avatar is lit by the game's sun color and by light estimated from the game's own
    // frame around it (follows time of day, weather, caves, shade, fire...). Off: fixed toon lighting.
    bool game_light{true};
    Vec3 sun_color{1, 1, 1};   // linear, luminance ~1
    float env_exposure{1.0f};  // multiplies the light estimated from the frame
    float env_saturation{0.35f};// 0: grey light, 1: full color of the surroundings
};

class AvatarRenderer {
public:
    AvatarRenderer();
    ~AvatarRenderer();

    // Must be called from the present callback with the game's device objects.
    bool ensure_device(ID3D12Device* device, ID3D12CommandQueue* queue, IDXGISwapChain3* swapchain);

    // Uploads a model (call from the present thread). Replaces the previous one. With a weapon model, it is uploaded
    // too, `weapon_copies` times: copy k is placed by palette entry model.palette.size() + k (after the avatar's).
    bool set_model(const VrmModel& model, std::string& error, const WeaponModel* weapon = nullptr, int weapon_copies = 2);
    void clear_model();
    bool has_model() const;

    // Call on every present, before measure_frame() and render(): finds and keeps the moment before the game's HUD
    // (ui_capture.hpp), installing those hooks on first use. With ui_capture off, nothing of that runs.
    void begin_present(bool ui_capture);

    // Draws the avatar at the end of the frame (unless it was already drawn before the HUD in this frame).
    void render(const FrameData& frame);
    // Drawing before the HUD: `fn` is called between the game's command lists (on the thread that submits them) and
    // should call render_at_cut() with the frame data for the frame being drawn. Calls into the renderer from
    // there and from the present callback must not overlap (the caller locks).
    using CutDrawFn = bool (*)(ID3D12Resource* bb, int state, void* ctx);
    void set_cut_drawer(CutDrawFn fn, void* ctx);
    bool render_at_cut(const FrameData& frame, ID3D12Resource* bb, int state);
    // Call on every present, before render(): samples the brightness of the middle of the game's frame.
    void measure_frame();
    // Mean and brightest value (0..1, max of r,g,b) of the last sample; -1 when unknown (unsupported format).
    float frame_brightness() const;
    float frame_peak() const;
    // Renders into any RGBA render target that is in `target_state` (a D3D12_RESOURCE_STATES value) before and after.
    // kPassAtCut: drawn before the game's HUD (no UI handling); kPassMeasure: nothing drawn, the check of the moment
    // before the HUD is measured. Returns true if it recorded and submitted its work.
    static constexpr int kPassNormal = 0, kPassAtCut = 1, kPassMeasure = 2;
    bool render_to(const FrameData& frame, ID3D12Resource* target, int target_state, int pass = kPassNormal);

    // Release everything that references swapchain buffers (device reset / resize).
    void on_device_reset();

    const std::string& status() const;
    // Result of the depth self-check: how many pixels the avatar covers and whether the game's depth is used.
    std::string check_status() const;
    uint64_t visible_pixels() const;
    // Consecutive self-checks in which the avatar covered no pixels at all (off screen / wrong camera).
    int empty_probes() const;
    // UI layering state, and the pre-UI image that was found not to match the screen (to try another one)
    std::string ui_status() const;
    ID3D12Resource* ui_rejected() const;
    uint32_t backbuffer_width() const;
    uint32_t backbuffer_height() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m;
};

} // namespace vam
