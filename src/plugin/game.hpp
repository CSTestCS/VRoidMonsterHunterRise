// Everything that reads from / writes to Monster Hunter Rise through REFramework. Must run on the game thread.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "../core/math.hpp"
#include "../core/retarget.hpp"
#include "../core/skeleton_map.hpp"

struct ID3D12Resource;

namespace vam {

struct CameraSnapshot {
    bool valid{false};
    Mat4 view{};
    Mat4 proj{};
    Vec3 position{};
};

// Locates the local player's hunter and reads its skeleton.
class Hunter {
public:
    // Re-finds the master player. Returns true when a hunter with joints is present.
    bool refresh();

    // Skeleton description (names, hierarchy, rest pose). Valid after refresh() returned true.
    const std::vector<SkeletonJoint>& skeleton() const { return m_skeleton; }
    // Changes whenever the player object / skeleton changes (load screens, equipment changes ...)
    uint64_t skeleton_id() const { return m_skeleton_id; }

    // Reads the current world pose. Returns false if the hunter disappeared.
    bool read_pose(SourcePose& out);

    void* game_object() const { return m_game_object; }
    void* transform() const { return m_transform; }

private:
    bool rebuild_skeleton(void* transform);

    void* m_player{nullptr};
    void* m_game_object{nullptr};
    void* m_transform{nullptr};
    void* m_joints_array{nullptr};
    std::vector<void*> m_joints;
    std::vector<SkeletonJoint> m_skeleton;
    uint64_t m_skeleton_id{0};
};

// Hides (and restores) the hunter's own meshes, keeping weapons/kinsects etc. visible.
class MeshHider {
public:
    void set_keep_patterns(const std::vector<std::string>& lowercase_substrings) { m_keep = lowercase_substrings; }
    void set_hide_shadows(bool v) { m_hide_shadows = v; }

    // Called every frame while the avatar is shown. Rescans the hierarchy periodically.
    void apply(void* player_game_object);
    // Restores everything hidden by apply()
    void restore();

    // Names of mesh-carrying game objects found under the player, with their hidden state (for the UI / logs)
    const std::vector<std::pair<std::string, bool>>& last_scan() const { return m_scan_names; }

private:
    void scan(void* game_object);
    void set_visible(void* mesh, bool visible);

    struct Entry {
        void* mesh;
        bool hide;
    };
    std::vector<Entry> m_entries;
    std::vector<std::pair<std::string, bool>> m_scan_names;
    std::vector<std::string> m_keep;
    void* m_scanned_for{nullptr};
    int m_frames_since_scan{0};
    bool m_hide_shadows{false};
};

CameraSnapshot read_camera();

// Finds the game's scene depth buffer (used so terrain/walls/monsters can hide the avatar).
class SceneDepthFinder {
public:
    // Call on the game thread; cheap when the cached resource is still valid.
    void update(uint32_t backbuffer_w, uint32_t backbuffer_h);
    ID3D12Resource* resource() const { return m_resource; }
    const std::string& status() const { return m_status; }

private:
    ID3D12Resource* find(uint32_t bw, uint32_t bh);
    ID3D12Resource* m_resource{nullptr};
    void* m_layer{nullptr};
    void* m_texture{nullptr};
    int m_cooldown{0};
    std::string m_status{"not searched yet"};
};

// The game's main directional light (sun / moon), read from the scene's via.render.DirectionalLight components.
struct SunSnapshot {
    bool valid{false};
    Vec3 to_light{0.3f, 0.8f, 0.5f}; // world space, unit, pointing towards the light
    Vec3 color{1, 1, 1};             // linear, normalized to luminance 1
    float intensity{0.0f};           // game units (only compared between lights)
    int lights{0};                   // enabled directional lights seen
    std::string name;                // game object name of the chosen light
};

class GameSun {
public:
    // Call every frame on the game thread; rescans about once per second.
    void update();
    const SunSnapshot& get() const { return m_sun; }

private:
    SunSnapshot m_sun;
    int m_cooldown{0};
};

} // namespace vam
