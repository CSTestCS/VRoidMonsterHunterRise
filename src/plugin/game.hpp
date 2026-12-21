// Everything that reads from / writes to Monster Hunter Rise through REFramework. Must run on the game thread.
#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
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
    // the camera's own transform and lens (used to cross-check / rebuild the matrices)
    bool have_transform{false};
    Vec3 tr_pos{};
    Quat tr_rot{};
    float fov{0};      // degrees
    float near_clip{0};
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
    // The skeleton with its current (animated) pose, relative to the player's root, as the rest pose. Used when the
    // game's stored rest pose is unusable.
    std::vector<SkeletonJoint> live_skeleton();
    // Restrict read_pose() to these joints (empty = all).
    void set_needed_joints(const std::vector<int>& joints) { m_needed = joints; }

    void* game_object() const { return m_game_object; }
    void* transform() const { return m_transform; }
    void* skeleton_transform() const { return m_skel_transform; }
    // What was found (for the status report)
    const std::string& diagnosis() const { return m_diag; }

private:
    bool rebuild_skeleton(void* transform);
    void* find_skeleton_transform(void* root, int& best_count, std::string& where);

    void* m_player{nullptr};
    void* m_game_object{nullptr};
    void* m_transform{nullptr};      // player root transform (position / facing)
    void* m_skel_transform{nullptr}; // transform that owns the body joints (root or a child)
    int m_search_cooldown{0};
    std::string m_diag{"not searched yet"};
    void* m_joints_array{nullptr};
    std::vector<void*> m_joints;
    std::vector<SkeletonJoint> m_skeleton;
    uint64_t m_skeleton_id{0};
    std::vector<int> m_needed;
};

// Where the game has one of the hunter's weapon objects this frame (world space).
struct WeaponPose {
    bool valid{false};
    Vec3 pos{};
    Quat rot{};
    std::string name;
};

// Hides (and restores) the hunter's own meshes, keeping weapons/kinsects etc. visible.
class MeshHider {
public:
    void set_keep_patterns(const std::vector<std::string>& lowercase_substrings) { m_keep = lowercase_substrings; }
    void set_hide_shadows(bool v) { m_hide_shadows = v; }
    // Keep meshes that are not skinned to the hunter's body (weapons, kinsect, bottles...) visible.
    void set_show_weapons(bool v) {
        if (v != m_show_weapons) m_frames_since_scan = 100000; // rescan now
        m_show_weapons = v;
    }

    // Called every frame while the avatar is shown. Rescans periodically: the player's hierarchy plus any mesh in the
    // scene that sits on the player and is skinned to a full skeleton (body parts that are not children of the player).
    void apply(void* player_game_object, const Vec3& player_pos);
    // Does the slow search for a new player object without hiding anything yet (call while the screen is dark).
    void prepare(void* player_game_object, const Vec3& player_pos);
    // How long the last searches took (status.json)
    double scene_scan_ms() const { return m_scene_scan_ms; }
    double player_scan_ms() const { return m_player_scan_ms; }
    // Shows everything hidden by apply() again (keeps what was found: hiding again needs no search)
    void restore();
    // restore() and drop everything found (new player object)
    void forget();
    // how many of the hunter's parts were found in the player's own objects, and whether the scene search was skipped
    int hierarchy_hidden() const { return m_hierarchy_hidden; }
    bool scene_search_skipped() const { return m_scene_skipped; }

    // Names of mesh-carrying game objects found under the player, with their hidden state (for the UI / logs)
    const std::vector<std::pair<std::string, bool>>& last_scan() const { return m_scan_names; }
    int hidden_count() const;
    const std::string& method() const { return m_method_name; }
    // The hunter's weapon objects found by the last scan (main hand first, then the offhand; at most 2), read now.
    int read_weapons(WeaponPose out[2]);
    const std::vector<std::string>& weapon_names() const { return m_weapon_names; }

private:
    void scan(void* game_object, const Vec3& player_pos, bool include_scene);
    bool scan_new_player(void* go, const Vec3& player_pos);
    bool is_visible(void* mesh);
    void scan_scene(const Vec3& player_pos, std::vector<void*>& found_gos);
    void set_visible(void* mesh, bool visible);

    struct Entry {
        void* mesh;
        bool hide;
    };
    std::vector<Entry> m_entries;
    std::vector<void*> m_scene_gos;
    std::vector<void*> m_weapon_gos; // game objects
    std::vector<std::string> m_weapon_names;
    std::vector<std::pair<std::string, bool>> m_scan_names;
    std::vector<std::string> m_scan_kinds;
    std::vector<std::string> m_keep;
    void* m_scanned_for{nullptr};
    int m_frames_since_scan{0};
    bool m_need_hide{false};
    struct GoInfo {
        std::string name;
        void* mesh{nullptr};
        int joints{0}; // 0: none, 1: its own (weapon...), 2: the hunter's body joints
    };
    std::unordered_map<void*, GoInfo> m_go_cache;
    int m_hierarchy_hidden{0};
    bool m_scene_skipped{false};
    double m_scene_scan_ms{0}, m_player_scan_ms{0};
    size_t m_check_index{0};
    bool m_reapply_every_frame{false};
    int m_reshown{0};
    bool m_hide_shadows{false};
    bool m_show_weapons{true};
    int m_mode{-1}; // 0 = set_DrawDefault, 1 = set_Enabled
    std::string m_method_name;
};

CameraSnapshot read_camera();

// Finds the game's scene depth buffer (used so terrain/walls/monsters can hide the avatar).
class SceneDepthFinder {
public:
    // Call on the game thread; cheap when the cached resource is still valid.
    void update(uint32_t backbuffer_w, uint32_t backbuffer_h);
    ID3D12Resource* resource() const { return m_resource; }
    const std::string& status() const { return m_status; }
    // the main scene render layer the depth was found on
    void* layer() const { return m_layer; }

private:
    ID3D12Resource* find(uint32_t bw, uint32_t bh);
    ID3D12Resource* m_resource{nullptr};
    void* m_layer{nullptr};
    void* m_texture{nullptr};
    int m_cooldown{0};
    std::string m_status{"not searched yet"};
};

// Finds the game's finished scene image from before the UI is drawn (the scene layer's output target), so the UI can
// be kept in front of the avatar. Candidates the renderer found not to match the screen are skipped.
class SceneOutputFinder {
public:
    void update(void* scene_layer, uint32_t backbuffer_w, uint32_t backbuffer_h, ID3D12Resource* rejected);
    ID3D12Resource* resource() const { return m_resource; }
    const std::string& status() const { return m_status; }

private:
    ID3D12Resource* m_resource{nullptr};
    void* m_layer{nullptr};
    int m_cooldown{0};
    std::vector<ID3D12Resource*> m_rejected; // compared only
    std::string m_status{"not searched yet"};
    std::string m_tried;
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
    // Call every frame on the game thread. Re-reads the known lights about once per second (cheap); the search of
    // the whole scene for lights (slow) runs only after request_search() (a load) or when no light is known.
    void update();
    void request_search() { m_search_requested = true; }
    const SunSnapshot& get() const { return m_sun; }
    double search_ms() const { return m_search_ms; }

private:
    void search();
    SunSnapshot evaluate();
    SunSnapshot m_sun;
    std::vector<void*> m_lights; // directional light components (referenced)
    int m_cooldown{0};
    bool m_search_requested{true};
    int m_frames_since_search{0};
    int m_empty_searches{0};
    double m_search_ms{0};
};

} // namespace vam
