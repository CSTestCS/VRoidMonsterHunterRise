// VRoid Avatar for Monster Hunter Rise - REFramework plugin entry point.
//
// Game thread  (pre "BeginRendering"): settings, hunter skeleton, retargeting, camera, depth lookup, mesh hiding.
// Render thread (on_present):           D3D12 upload + drawing of the avatar into the back buffer.
#include <algorithm>
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <thread>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <map>
#include <mutex>
#include <sstream>

#include "../../third_party/json.hpp"
#include "../core/retarget.hpp"
#include "../core/skeleton_map.hpp"
#include "../core/vrm.hpp"
#include "../core/fbx.hpp"
#include "game.hpp"
#include "re_api.hpp"
#include "renderer.hpp"
#include "ui_capture.hpp"

namespace fs = std::filesystem;
using json = nlohmann::json;
using namespace vam;

namespace {

constexpr const char* kVersion = "1.5.3";

// ----------------------------------------------------------------------------------------------
// Settings
// ----------------------------------------------------------------------------------------------
struct Settings {
    bool enabled{true};
    std::string avatar;
    float scale{1.0f};
    float height_offset{0.0f};
    float brightness{1.0f};
    float ambient{0.25f};
    float shade_strength{1.0f};
    bool occlusion{true};
    bool hide_hunter{true};
    bool hide_hunter_shadow{false};
    bool show_weapons{true};
    bool ui_over_avatar{true};
    std::vector<std::string> keep_visible{"wp", "weapon", "insect", "bottle", "kinsect", "shell"};
    bool fingers{true};
    bool match_rest_pose{true};
    bool flip_winding{false};
    int latency_frames{0};
    float depth_bias{0.0005f};
    int reload{0};
    std::string toggle_key{"F7"};
    // lighting
    bool game_lighting{true};
    float light_exposure{1.0f};
    float light_saturation{0.35f};
    // physics
    bool physics{true};
    float physics_inertia{0.5f};
    float physics_gravity{1.0f};
    float physics_stiffness{1.0f};
    // materials: avatar (or weapon) file -> { material name -> surface preset name }
    json materials = json::object();
    // weapon models (.fbx), shown instead of the hunter's weapon when "Show the hunter's weapon" is off
    std::string weapon_model; // file name, "" = none
    json weapon_adjust = json::object(); // weapon file -> {x, y, z (cm), rx, ry, rz (degrees), scale}

    void from_json(const json& j) {
        enabled = j.value("enabled", enabled);
        avatar = j.value("avatar", avatar);
        scale = std::clamp(j.value("scale", scale), 0.1f, 5.0f);
        height_offset = std::clamp(j.value("height_offset", height_offset), -2.0f, 2.0f);
        brightness = std::clamp(j.value("brightness", brightness), 0.0f, 4.0f);
        ambient = std::clamp(j.value("ambient", ambient), 0.0f, 2.0f);
        shade_strength = std::clamp(j.value("shade_strength", shade_strength), 0.0f, 1.0f);
        occlusion = j.value("occlusion", occlusion);
        hide_hunter = j.value("hide_hunter", hide_hunter);
        hide_hunter_shadow = j.value("hide_hunter_shadow", hide_hunter_shadow);
        show_weapons = j.value("show_weapons", show_weapons);
        ui_over_avatar = j.value("ui_over_avatar", ui_over_avatar);
        if (j.contains("keep_visible") && j["keep_visible"].is_array()) {
            keep_visible.clear();
            for (const auto& k : j["keep_visible"]) {
                if (k.is_string()) {
                    std::string s = k.get<std::string>();
                    for (auto& c : s) c = (char)std::tolower((unsigned char)c);
                    keep_visible.push_back(s);
                }
            }
        }
        fingers = j.value("fingers", fingers);
        match_rest_pose = j.value("match_rest_pose", match_rest_pose);
        flip_winding = j.value("flip_winding", flip_winding);
        latency_frames = std::clamp(j.value("latency_frames", latency_frames), 0, 3);
        depth_bias = std::clamp(j.value("depth_bias", depth_bias), 0.0f, 0.05f);
        reload = j.value("reload", reload);
        toggle_key = j.value("toggle_key", toggle_key);
        game_lighting = j.value("game_lighting", game_lighting);
        light_exposure = std::clamp(j.value("light_exposure", light_exposure), 0.1f, 4.0f);
        light_saturation = std::clamp(j.value("light_saturation", light_saturation), 0.0f, 1.0f);
        physics = j.value("physics", physics);
        physics_inertia = std::clamp(j.value("physics_inertia", physics_inertia), 0.0f, 1.0f);
        physics_gravity = std::clamp(j.value("physics_gravity", physics_gravity), 0.0f, 5.0f);
        physics_stiffness = std::clamp(j.value("physics_stiffness", physics_stiffness), 0.0f, 5.0f);
        if (j.contains("materials")) materials = j["materials"].is_object() ? j["materials"] : json::object(); // Lua writes {} as []
        weapon_model = j.value("weapon_model", weapon_model);
        if (j.contains("weapon_adjust")) weapon_adjust = j["weapon_adjust"].is_object() ? j["weapon_adjust"] : json::object();
    }

    json to_json() const {
        return json{{"enabled", enabled},
                    {"avatar", avatar},
                    {"scale", scale},
                    {"height_offset", height_offset},
                    {"brightness", brightness},
                    {"ambient", ambient},
                    {"shade_strength", shade_strength},
                    {"occlusion", occlusion},
                    {"hide_hunter", hide_hunter},
                    {"hide_hunter_shadow", hide_hunter_shadow},
                    {"show_weapons", show_weapons},
                    {"ui_over_avatar", ui_over_avatar},
                    {"keep_visible", keep_visible},
                    {"fingers", fingers},
                    {"match_rest_pose", match_rest_pose},
                    {"flip_winding", flip_winding},
                    {"latency_frames", latency_frames},
                    {"depth_bias", depth_bias},
                    {"reload", reload},
                    {"toggle_key", toggle_key},
                    {"game_lighting", game_lighting},
                    {"light_exposure", light_exposure},
                    {"light_saturation", light_saturation},
                    {"physics", physics},
                    {"physics_inertia", physics_inertia},
                    {"physics_gravity", physics_gravity},
                    {"physics_stiffness", physics_stiffness},
                    {"materials", materials},
                    {"weapon_model", weapon_model},
                    {"weapon_adjust", weapon_adjust}};
    }
};

int vk_from_name(const std::string& n) {
    if (n.size() >= 2 && (n[0] == 'F' || n[0] == 'f')) {
        const int f = std::atoi(n.c_str() + 1);
        if (f >= 1 && f <= 24) return VK_F1 + f - 1;
    }
    if (n.size() == 1 && std::isalnum((unsigned char)n[0])) return std::toupper((unsigned char)n[0]);
    return 0;
}

// ----------------------------------------------------------------------------------------------
// Paths / files
// ----------------------------------------------------------------------------------------------
fs::path g_data_dir;   // <game>/reframework/data/VRoidAvatar
fs::path g_avatar_dir; // <game>/reframework/data/VRoidAvatar/avatars
fs::path g_weapon_dir; // <game>/reframework/data/VRoidAvatar/weapons

std::string utf8(const fs::path& p) {
    auto u = p.u8string();
    return std::string(u.begin(), u.end());
}

fs::path from_utf8(const std::string& s) { return fs::path(std::u8string(s.begin(), s.end())); }

bool write_file_atomic(const fs::path& p, const std::string& text) {
    std::error_code ec;
    fs::path tmp = p;
    tmp += ".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) return false;
        f << text;
    }
    fs::rename(tmp, p, ec);
    if (ec) {
        fs::remove(p, ec);
        fs::rename(tmp, p, ec);
    }
    return !ec;
}

std::string read_file(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return {};
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

// files with the given lowercase extension (".vrm") in a folder, sorted
std::vector<std::string> list_files(const fs::path& dir, const char* want_ext) {
    std::vector<std::string> out;
    std::error_code ec;
    for (auto it = fs::directory_iterator(dir, ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
        std::error_code fec;
        if (!it->is_regular_file(fec)) continue;
        // compare in the native (wide) encoding: narrow conversion fails for non-ASCII names
        auto ext = it->path().extension().native();
        for (auto& c : ext) c = static_cast<std::remove_reference_t<decltype(c)>>((c >= 'A' && c <= 'Z') ? c - 'A' + 'a' : c);
        bool match = ext.size() == std::strlen(want_ext);
        for (size_t i = 0; match && i < ext.size(); ++i) match = (unsigned)ext[i] == (unsigned)(unsigned char)want_ext[i];
        if (match) {
            try {
                out.push_back(utf8(it->path().filename()));
            } catch (...) {
            }
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}
std::vector<std::string> list_avatars() { return list_files(g_avatar_dir, ".vrm"); }
std::vector<std::string> list_weapons() { return list_files(g_weapon_dir, ".fbx"); }

// ---- disk work off the game thread: status.json writes and the folder listings (a write or a listing can take
// tens of milliseconds, e.g. while an antivirus scans the file) ----
struct DiskWorker {
    std::mutex m;
    std::condition_variable cv;
    std::string status_text;
    bool status_pending{false};
    bool relist{false};
    std::vector<std::string> avatars, weapons;
} g_disk;
bool g_disk_started{false};

void disk_thread() {
    ULONGLONG listed_at = GetTickCount64();
    for (;;) {
        std::string text;
        bool write = false, relist = false;
        {
            std::unique_lock lk{g_disk.m};
            g_disk.cv.wait_for(lk, std::chrono::seconds(1), [] { return g_disk.status_pending || g_disk.relist; });
            if (g_disk.status_pending) {
                text = std::move(g_disk.status_text);
                g_disk.status_pending = false;
                write = true;
            }
            relist = g_disk.relist;
            g_disk.relist = false;
        }
        if (write) write_file_atomic(g_data_dir / "status.json", text);
        const ULONGLONG now = GetTickCount64();
        if (relist || now - listed_at > 4000) {
            listed_at = now;
            auto a = list_avatars();
            auto w = list_weapons();
            std::lock_guard lk{g_disk.m};
            g_disk.avatars = std::move(a);
            g_disk.weapons = std::move(w);
        }
    }
}

std::vector<std::string> cached_avatars() {
    std::lock_guard lk{g_disk.m};
    return g_disk.avatars;
}
std::vector<std::string> cached_weapons() {
    std::lock_guard lk{g_disk.m};
    return g_disk.weapons;
}
void request_relist() {
    {
        std::lock_guard lk{g_disk.m};
        g_disk.relist = true;
    }
    g_disk.cv.notify_one();
}

// ----------------------------------------------------------------------------------------------
// State
// ----------------------------------------------------------------------------------------------
struct LoadedAvatar {
    std::string file;
    std::shared_ptr<VrmModel> model;
    uint64_t id{0};
};

struct LoadedWeapon {
    std::string file;
    std::shared_ptr<WeaponModel> model;
    uint64_t id{0};
};

struct State {
    Settings settings;
    fs::file_time_type settings_mtime{};
    int settings_poll{0};
    int status_poll{0};
    int settings_rev{0};

    // avatar loading (game thread owns these)
    std::string requested_avatar;
    int requested_reload{-1};
    std::future<LoadedAvatar> loading;
    bool is_loading{false};
    LoadedAvatar avatar;
    std::string load_error;
    uint64_t next_avatar_id{1};
    // weapon model loading (game thread)
    std::string requested_weapon;
    int requested_weapon_reload{-1};
    std::future<LoadedWeapon> weapon_loading;
    bool weapon_is_loading{false};
    LoadedWeapon weapon;
    std::string weapon_error;
    std::vector<SurfacePreset> weapon_surfaces;
    std::vector<std::string> weapon_surface_names, weapon_surface_auto;
    int weapon_bone[2]{-1, -1}; // human bone each weapon copy follows
    std::string weapon_parts;   // what was found in the game (status)

    // retargeting
    Hunter hunter;
    Retargeter retargeter;
    uint64_t rt_avatar_id{0};
    uint64_t rt_skeleton_id{0};
    bool rt_settings_fingers{true};
    int rt_reload{0};
    bool rt_ok{false};
    std::string rt_error;
    std::string map_method;
    std::string stage{"starting"};
    std::string last_logged_stage;
    std::vector<std::string> rt_notes;
    bool hunter_present{false};

    MeshHider hider;
    std::vector<SurfacePreset> surfaces; // per avatar material
    std::vector<std::string> surface_names;
    std::vector<std::string> surface_auto;
    int surfaces_age{1000};
    SceneDepthFinder depth;
    GameSun sun;
    Vec3 sun_dir_smoothed{0, 0, 0};
    Vec3 sun_color_smoothed{1, 1, 1};
    LARGE_INTEGER last_tick{};
    bool hidden_applied{false};
    bool key_down{false};
    std::vector<Mat4> palette;
    int timing_frames{0};
    std::string slowest_steps{"measuring"};

    // shared with the render thread
    std::mutex mtx;
    std::recursive_mutex render_mtx; // the renderer: present callback and drawing before the HUD
    std::atomic<bool> ui_on{false};  // "UI in front of the avatar" (read on the render thread)
    std::deque<FrameData> frames;
    uint64_t frame_counter{0};
    uint64_t paired_same{0}, paired_older{0}, paired_unknown{0}; // frame pairing statistics
    std::shared_ptr<VrmModel> gpu_wanted; // model the render thread should upload
    std::shared_ptr<WeaponModel> gpu_wanted_weapon; // with this weapon model (may be null)
    uint64_t gpu_wanted_id{0};      // avatar id
    uint64_t gpu_wanted_weapon_id{0};
    std::atomic<uint64_t> gpu_ready_id{0};        // avatar id on the GPU
    std::atomic<uint64_t> gpu_ready_weapon_id{0}; // weapon id on the GPU (0: none)
    std::atomic<uint32_t> bb_w{0}, bb_h{0};
    std::string gpu_error;
    std::string renderer_status;
    std::string check_status;
    int empty_probes{0};
    std::string ui_status;
    ID3D12Resource* ui_rejected{nullptr};
    SceneOutputFinder scene_out;
    int cam_choice{0};
    bool cam_locked{false};
    int cam_alt{-1};
    int cam_alt_frames{0};
    bool hunter_on_screen{false};
    // loading screens: the middle of the game's frame (render thread -> game thread), and the wait for it
    float frame_luma{-1.0f};
    float frame_peak{-1.0f};
    bool scene_visible{false};
    int bright_frames{0};
    int dark_frames{0};
    uint64_t gate_skeleton_id{0};
    int settle_frames{0};
    uint64_t settle_skeleton_id{0};
    int cam_miss{0};
    uint64_t seen_skeleton_id{0}; // the picture was visible since this skeleton (load) appeared
    int cam_debug_tick{0};
    json cam_debug;

    AvatarRenderer renderer; // render thread only
    uint64_t gpu_uploaded_id{0};
    uint64_t gpu_uploaded_weapon_id{0};
    std::atomic<int> renderer_type{-1};
};

State* g{nullptr};

// ---- step timing: the slowest steps of the last ~10 s go into status.json ("slowest_steps") ----
double now_ms() {
    LARGE_INTEGER t, f;
    QueryPerformanceCounter(&t);
    QueryPerformanceFrequency(&f);
    return (double)t.QuadPart * 1000.0 / (double)f.QuadPart;
}
std::mutex g_time_mtx;
std::map<std::string, double> g_step_max;
void note_time(const char* name, double ms) {
    std::lock_guard lk{g_time_mtx};
    double& m = g_step_max[name];
    m = std::max(m, ms);
}
struct Timed {
    const char* name;
    double t0{now_ms()};
    ~Timed() { note_time(name, now_ms() - t0); }
};
std::string take_slowest_steps() {
    std::lock_guard lk{g_time_mtx};
    std::vector<std::pair<double, std::string>> v;
    for (const auto& [n, ms] : g_step_max) v.push_back({ms, n});
    g_step_max.clear();
    std::sort(v.rbegin(), v.rend());
    std::string out;
    for (size_t i = 0; i < v.size() && i < 4; ++i) {
        if (v[i].first < 2.0) break;
        if (!out.empty()) out += ", ";
        out += v[i].second + " " + std::to_string((int)std::lround(v[i].first)) + " ms";
    }
    return out.empty() ? "nothing over 2 ms" : out;
}

// ----------------------------------------------------------------------------------------------
// Settings & status files
// ----------------------------------------------------------------------------------------------
void save_settings() {
    write_file_atomic(g_data_dir / "settings.json", g->settings.to_json().dump(2));
    std::error_code ec;
    g->settings_mtime = fs::last_write_time(g_data_dir / "settings.json", ec);
    ++g->settings_rev;
}

void poll_settings(bool force = false) {
    if (!force && ++g->settings_poll < 30) return;
    g->settings_poll = 0;
    const fs::path p = g_data_dir / "settings.json";
    std::error_code ec;
    if (!fs::exists(p, ec)) {
        save_settings();
        return;
    }
    const auto mt = fs::last_write_time(p, ec);
    if (ec || (!force && mt == g->settings_mtime)) return;
    g->settings_mtime = mt;
    try {
        const auto text = read_file(p);
        if (!text.empty()) g->settings.from_json(json::parse(text));
    } catch (const std::exception& e) {
        re::log_warn("settings.json: %s", e.what());
    }
}

std::unordered_map<std::string, std::string> load_bone_overrides() {
    std::unordered_map<std::string, std::string> out;
    const fs::path p = g_data_dir / "bone_map.json";
    std::error_code ec;
    if (!fs::exists(p, ec)) {
        json tmpl = {{"_help",
                      "Optional. Map VRM humanoid bone names to hunter joint names if the automatic matching gets one wrong. "
                      "Joint names are listed in hunter_skeleton.txt. Example: \"leftUpperArm\": \"L_Arm_01\". Use \"none\" to unmap."}};
        write_file_atomic(p, tmpl.dump(2));
        return out;
    }
    try {
        const auto j = json::parse(read_file(p));
        for (auto it = j.begin(); it != j.end(); ++it) {
            if (it.key().rfind('_', 0) == 0 || !it.value().is_string()) continue;
            out[it.key()] = it.value().get<std::string>();
        }
    } catch (const std::exception& e) {
        re::log_warn("bone_map.json: %s", e.what());
    }
    return out;
}

void write_skeleton_dump(const std::vector<SkeletonJoint>& sk, const HumanMap& map) {
    std::ostringstream o;
    o << "Hunter skeleton (" << sk.size() << " joints). Use these names in bone_map.json if needed.\n\n";
    o << "Automatic humanoid mapping:\n";
    for (size_t b = 0; b < kHumanBoneCount; ++b) {
        o << "  " << kHumanBoneNames[b] << " = " << (map[b] >= 0 ? sk[map[b]].name : std::string{"(none)"}) << "\n";
    }
    o << "\nAll joints (index, name, parent, rest position):\n";
    for (size_t i = 0; i < sk.size(); ++i) {
        o << "  " << i << "\t" << sk[i].name << "\t" << (sk[i].parent >= 0 ? sk[sk[i].parent].name : std::string{"-"}) << "\t"
          << sk[i].rest_pos.x << ", " << sk[i].rest_pos.y << ", " << sk[i].rest_pos.z << "\n";
    }
    write_file_atomic(g_data_dir / "hunter_skeleton.txt", o.str());
}

void write_status() {
    json s;
    s["version"] = kVersion;
    s["settings_rev"] = g->settings_rev;
    // the folders are listed by the disk thread every few seconds
    s["avatars"] = cached_avatars();
    s["weapons"] = cached_weapons();
    s["avatar_file"] = g->avatar.file;
    s["weapon_file"] = g->weapon.file;
    s["weapon_loading"] = g->weapon_is_loading;
    s["weapon_error"] = g->weapon_error;
    s["weapon_parts"] = g->weapon_parts;
    if (g->weapon.model) {
        const auto& wm = *g->weapon.model;
        char b[160];
        std::snprintf(b, sizeof b, "%zu triangles, %.0f x %.0f x %.0f cm around the handle", wm.triangles, (wm.bounds_max.x - wm.bounds_min.x) * 100.0f,
                      (wm.bounds_max.y - wm.bounds_min.y) * 100.0f, (wm.bounds_max.z - wm.bounds_min.z) * 100.0f);
        s["weapon_size"] = b;
        s["weapon_notes"] = wm.notes;
    } else {
        s["weapon_size"] = "";
        s["weapon_notes"] = json::array();
    }
    s["avatar_title"] = g->avatar.model ? g->avatar.model->title : "";
    s["avatar_author"] = g->avatar.model ? g->avatar.model->author : "";
    s["loading"] = g->is_loading;
    s["load_error"] = g->load_error;
    s["stage"] = g->stage;
    s["hunter_found"] = g->hunter_present;
    s["hunter_search"] = g->hunter.diagnosis();
    s["bone_matching"] = g->map_method;
    s["hidden_meshes"] = g->hider.hidden_count();
    s["hide_method"] = g->hider.method();
    {
        char b[260];
        std::snprintf(b, sizeof b,
                      "first search %.0f ms (once per load; %d parts found on the player object, scene-wide search %s), "
                      "re-check of the hunter's own parts %.1f ms (every 5 s)",
                      g->hider.scene_scan_ms(), g->hider.hierarchy_hidden(), g->hider.scene_search_skipped() ? "not needed" : "done",
                      g->hider.player_scan_ms());
        s["hunter_parts_search"] = b;
    }
    s["hunter_joints"] = g->hunter.skeleton().size();
    s["retarget_ok"] = g->rt_ok;
    s["retarget_error"] = g->rt_error;
    s["notes"] = g->rt_notes;
    s["scale"] = g->rt_ok ? g->retargeter.last_scale() : 0.0f;
    s["depth"] = g->depth.status();
    s["camera"] = g->cam_debug;
    s["slowest_steps"] = g->slowest_steps;
    {
        std::lock_guard lk{g->mtx};
        const double tot = (double)std::max<uint64_t>(g->paired_same + g->paired_older + g->paired_unknown, 1);
        char b[200];
        std::snprintf(b, sizeof b, "drew the newest data %.0f%%, older data %.0f%%, pairing not known %.0f%% of presents", g->paired_same * 100.0 / tot,
                      g->paired_older * 100.0 / tot, g->paired_unknown * 100.0 / tot);
        s["frame_pairing"] = b;
    }
    {
        const auto& sun = g->sun.get();
        s["sun"] = json{{"found", sun.valid},
                        {"lights", sun.lights},
                        {"search_ms", g->sun.search_ms()},
                        {"name", sun.name},
                        {"intensity", sun.intensity},
                        {"color", {sun.color.x, sun.color.y, sun.color.z}},
                        {"to_light", {sun.to_light.x, sun.to_light.y, sun.to_light.z}}};
    }
    s["spring_bones"] = g->rt_ok ? g->retargeter.spring_joint_count() : 0;
    {
        std::lock_guard lk{g->mtx};
        s["renderer"] = g->renderer_status;
        s["avatar_check"] = g->check_status;
        s["ui_layering"] = g->ui_status;
        {
            json mats = json::array();
            if (g->avatar.model) {
                const auto& ms = g->avatar.model->materials;
                for (size_t i = 0; i < ms.size() && i < g->surface_names.size(); ++i)
                    mats.push_back(json{{"name", ms[i].name}, {"preset", g->surface_names[i]}, {"auto", g->surface_auto[i]}});
            }
            s["materials"] = mats;
            json wmats = json::array();
            if (g->weapon.model) {
                const auto& ms = g->weapon.model->materials;
                for (size_t i = 0; i < ms.size() && i < g->weapon_surface_names.size(); ++i)
                    wmats.push_back(json{{"name", ms[i].name}, {"preset", g->weapon_surface_names[i]}, {"auto", g->weapon_surface_auto[i]}});
            }
            s["weapon_materials"] = wmats;
            json presets = json::array();
            for (const auto& p : surface_presets()) presets.push_back(json{{"name", p.name}, {"description", p.description}});
            s["surface_presets"] = presets;
        }
        s["game_picture"] = std::string{g->scene_visible ? "visible" : "waiting for the loading screen / fade to end"} +
                            (g->frame_luma < 0 ? " (brightness not measurable)" : "");
        s["gpu_error"] = g->gpu_error;
    }
    s["gpu_ready"] = g->gpu_ready_id.load() != 0 && g->gpu_ready_id.load() == g->avatar.id;
    json meshes = json::array();
    for (const auto& [name, hidden] : g->hider.last_scan()) meshes.push_back(json{{"name", name}, {"hidden", hidden}});
    s["hunter_meshes"] = meshes;
    if (g->rt_ok) {
        json m = json::object();
        const auto& sk = g->hunter.skeleton();
        const auto& map = g->retargeter.map();
        for (size_t b = 0; b < kHumanBoneCount; ++b) {
            if (map[b] >= 0 && (size_t)map[b] < sk.size()) m[std::string{kHumanBoneNames[b]}] = sk[map[b]].name;
        }
        s["mapping"] = m;
    }
    // only touch the disk when something changed
    std::string text = s.dump(2);
    static std::string last;
    if (text == last) return;
    last = text;
    if (!g_disk_started) {
        write_file_atomic(g_data_dir / "status.json", text);
        return;
    }
    {
        std::lock_guard lk{g_disk.m};
        g_disk.status_text = std::move(text);
        g_disk.status_pending = true;
    }
    g_disk.cv.notify_one();
}

// ----------------------------------------------------------------------------------------------
// Game thread
// ----------------------------------------------------------------------------------------------
// hands the avatar and the weapon model to the render thread for the GPU
void request_gpu() {
    auto& st = *g;
    std::lock_guard lk{st.mtx};
    st.gpu_wanted = st.avatar.model;
    st.gpu_wanted_id = st.avatar.id;
    st.gpu_wanted_weapon = st.weapon.model;
    st.gpu_wanted_weapon_id = st.weapon.model ? st.weapon.id : 0;
}

void start_loading(const std::string& file) {
    g->is_loading = true;
    g->load_error.clear();
    const uint64_t id = g->next_avatar_id++;
    const fs::path path = g_avatar_dir / from_utf8(file);
    g->loading = std::async(std::launch::async, [file, path, id]() {
        LoadedAvatar out;
        out.file = file;
        out.id = id;
        out.model = std::make_shared<VrmModel>(load_vrm_file(utf8(path)));
        return out;
    });
}

void update_avatar_loading() {
    auto& st = *g;
    // choose the avatar file
    std::string want = st.settings.avatar;
    {
        const auto list = cached_avatars(); // no disk access on the game thread
        if (want.empty() || std::find(list.begin(), list.end(), want) == list.end()) want = list.empty() ? std::string{} : list.front();
    }
    if (st.settings.reload != st.requested_reload) request_relist();

    if (st.is_loading) {
        if (st.loading.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
        st.is_loading = false;
        try {
            st.avatar = st.loading.get();
            st.load_error.clear();
            re::log_info("Loaded avatar %s (%s)", st.avatar.file.c_str(), st.avatar.model->title.c_str());
            request_gpu();
        } catch (const std::exception& e) {
            st.load_error = e.what();
            st.avatar = {};
            re::log_error("Failed to load avatar: %s", e.what());
        }
        return;
    }

    if (want.empty()) {
        if (st.requested_avatar != want) {
            st.requested_avatar = want;
            st.load_error = "No avatar found. Put a .vrm file into reframework\\data\\VRoidAvatar\\avatars";
        }
        return;
    }

    if (want != st.requested_avatar || st.settings.reload != st.requested_reload) {
        st.requested_avatar = want;
        st.requested_reload = st.settings.reload;
        start_loading(want);
    }
}

// The weapon model the player picked (reframework/data/VRoidAvatar/weapons), loaded in the background.
void update_weapon_loading() {
    auto& st = *g;
    std::string want = st.settings.weapon_model;
    if (st.weapon_is_loading) {
        if (st.weapon_loading.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
        st.weapon_is_loading = false;
        try {
            st.weapon = st.weapon_loading.get();
            st.weapon_error.clear();
            re::log_info("Loaded weapon model %s (%zu triangles)", st.weapon.file.c_str(), st.weapon.model->triangles);
        } catch (const std::exception& e) {
            st.weapon = {};
            st.weapon_error = e.what();
            re::log_error("Failed to load weapon model: %s", e.what());
        }
        st.weapon_surfaces.clear(); // rebuilt for the new model
        request_gpu();
        return;
    }
    if (want == st.requested_weapon && st.settings.reload == st.requested_weapon_reload) return;
    st.requested_weapon = want;
    st.requested_weapon_reload = st.settings.reload;
    if (want.empty()) {
        st.weapon_error.clear();
        if (st.weapon.model) {
            st.weapon = {};
            st.weapon_surfaces.clear();
            request_gpu();
        }
        return;
    }
    const fs::path path = g_weapon_dir / from_utf8(want);
    std::error_code ec;
    if (!fs::exists(path, ec)) {
        st.weapon_error = "The file " + want + " is not in reframework\\data\\VRoidAvatar\\weapons";
        if (st.weapon.model) {
            st.weapon = {};
            request_gpu();
        }
        return;
    }
    st.weapon_is_loading = true;
    st.weapon_error.clear();
    const uint64_t id = st.next_avatar_id++;
    st.weapon_loading = std::async(std::launch::async, [want, path, id]() {
        LoadedWeapon out;
        out.file = want;
        out.id = id;
        out.model = std::make_shared<WeaponModel>(load_fbx_file(utf8(path)));
        out.model->file = want;
        return out;
    });
}

bool is_reverse_z(const Mat4& proj) {
    float a[4], b[4];
    proj.transform4({0, 0, -1}, a);
    proj.transform4({0, 0, -100}, b);
    if (a[3] <= 0 && b[3] <= 0) {
        proj.transform4({0, 0, 1}, a);
        proj.transform4({0, 0, 100}, b);
    }
    if (std::fabs(a[3]) < 1e-6f || std::fabs(b[3]) < 1e-6f) return true;
    return a[2] / a[3] > b[2] / b[3];
}

using H = HumanBone;

// ---- weapon models ----
// Two entries after the avatar's: the weapon in the main hand and its copy for the offhand. The game's weapon
// objects give the rotation; the position is moved from the hunter's body to the avatar's: the weapon keeps its
// offset from the nearest hunter joint, measured from the matching avatar bone (so it stays in the avatar's hands
// and on its back). Zero matrices (nothing drawn) when there is no weapon model or no game weapon.
void place_weapons(const SourcePose& pose, std::vector<Mat4>& palette) {
    auto& st = *g;
    Mat4 zero{};
    std::memset(zero.m, 0, sizeof(zero.m));
    Mat4 w[2]{zero, zero};
    WeaponPose wp[2];
    const bool wanted = st.weapon.model && st.gpu_ready_weapon_id.load() == st.weapon.id && st.settings.hide_hunter && st.hidden_applied;
    const int found = wanted ? st.hider.read_weapons(wp) : 0;
    if (!st.weapon.model) {
        st.weapon_parts = "no weapon model chosen";
    } else if (!st.settings.hide_hunter) {
        st.weapon_parts = "not used: \"Hide the hunter's own model\" is off";
    } else if (st.gpu_ready_weapon_id.load() != st.weapon.id) {
        st.weapon_parts = "preparing the weapon model on the GPU";
    } else if (!st.hidden_applied) {
        st.weapon_parts = "waiting for the hunter to be hidden";
    } else {
        st.weapon_parts = st.hider.weapon_names().empty() ? std::string{"no weapon object of the hunter found yet"} : std::string{};
        for (const auto& n : st.hider.weapon_names()) st.weapon_parts += (st.weapon_parts.empty() ? "" : ", ") + n;
    }
    if (found > 0) {
        // the player's adjustment for this weapon model. Rotation: a quaternion built by the menu from turns about
        // the model's own axes (qx, qy, qz, qw); older settings with angles (rx, ry, rz) still work. Movement is
        // along the model's own (turned) axes. The offhand has its own values ("l" prefix); without them it uses the
        // main hand's. One size for both.
        Mat4 adjust[2];
        {
            json a = json::object();
            if (st.settings.weapon_adjust.contains(st.weapon.file) && st.settings.weapon_adjust[st.weapon.file].is_object())
                a = st.settings.weapon_adjust[st.weapon.file];
            auto has = [&](const std::string& k) { return a.contains(k) && a[k].is_number(); };
            auto num = [&](const std::string& k, float d) { return has(k) ? a[k].get<float>() : d; };
            const float scale = std::clamp(num("scale", 1.0f), 0.01f, 100.0f);
            const float deg = 3.14159265f / 180.0f;
            for (int h = 0; h < 2; ++h) {
                const std::string pre = (h == 1 && (has("lqw") || has("lx") || has("ly") || has("lz") || has("lrx") || has("lry") || has("lrz")))
                                            ? "l" : "";
                Quat q = Quat::identity();
                if (has(pre + "qw")) {
                    q = normalize(Quat{num(pre + "qx", 0), num(pre + "qy", 0), num(pre + "qz", 0), num(pre + "qw", 1)});
                } else {
                    q = Quat::axis_angle({0, 0, 1}, num(pre + "rz", 0) * deg) * Quat::axis_angle({0, 1, 0}, num(pre + "ry", 0) * deg) *
                        Quat::axis_angle({1, 0, 0}, num(pre + "rx", 0) * deg);
                }
                const Vec3 pos = Vec3{num(pre + "x", 0), num(pre + "y", 0), num(pre + "z", 0)} * 0.01f; // cm
                adjust[h] = Mat4::rotation(q) * Mat4::translation(pos) * Mat4::scale(scale);
            }
        }
        const auto& map = st.retargeter.map();
        const auto& nodes = st.retargeter.node_world();
        for (int i = 0; i < 2; ++i) {
            if (!wp[i].valid) continue;
            // nearest hunter joint that has an avatar bone (switches only when another is clearly closer)
            int best = -1;
            float best_d = 1e30f, cur_d = 1e30f;
            for (size_t b = 0; b < kHumanBoneCount; ++b) {
                const int j = map[b];
                const int node = st.avatar.model->bone((HumanBone)b);
                if (j < 0 || (size_t)j >= pose.pos.size() || node < 0 || (size_t)node >= nodes.size()) continue;
                const float d = length(pose.pos[j] - wp[i].pos);
                if (d < best_d) {
                    best_d = d;
                    best = (int)b;
                }
                if ((int)b == st.weapon_bone[i]) cur_d = d;
            }
            if (best < 0) continue;
            if (st.weapon_bone[i] < 0 || cur_d > best_d * 1.25f + 0.02f) st.weapon_bone[i] = best;
            const int b = st.weapon_bone[i];
            const Vec3 hunter_joint = pose.pos[map[b]];
            const Vec3 avatar_bone = nodes[st.avatar.model->bone((HumanBone)b)].get_translation();
            const Vec3 pos = avatar_bone + (wp[i].pos - hunter_joint);
            // the game's main-hand weapon is listed first; with one weapon object only the main hand is used
            w[i] = Mat4::translation(pos) * Mat4::rotation(wp[i].rot) * adjust[i];
        }
    }
    palette.push_back(w[0]);
    palette.push_back(w[1]);
}

// surface presets of the weapon model's materials: the player's choice, else a guess (metal by default)
void update_weapon_surfaces() {
    auto& st = *g;
    if (!st.weapon.model) {
        if (!st.weapon_surfaces.empty()) {
            std::lock_guard lk{st.mtx};
            st.weapon_surfaces.clear();
            st.weapon_surface_names.clear();
            st.weapon_surface_auto.clear();
        }
        return;
    }
    if (st.surfaces_age != 0 && st.weapon_surfaces.size() == st.weapon.model->materials.size()) return; // with the avatar's, every 30 frames
    const json* chosen = nullptr;
    if (st.settings.materials.contains(st.weapon.file) && st.settings.materials[st.weapon.file].is_object())
        chosen = &st.settings.materials[st.weapon.file];
    std::vector<SurfacePreset> sv;
    std::vector<std::string> names, autos;
    for (const auto& m : st.weapon.model->materials) {
        int guess = guess_surface_preset(m.name, m.unlit);
        if (surface_presets()[guess].name == std::string{"VRoid toon"}) guess = std::max(0, surface_preset_index("Metal"));
        int idx = guess;
        if (chosen && chosen->contains(m.name) && (*chosen)[m.name].is_string()) {
            const int c = surface_preset_index((*chosen)[m.name].get<std::string>());
            if (c >= 0) idx = c;
        }
        sv.push_back(surface_presets()[idx]);
        names.push_back(surface_presets()[idx].name);
        autos.push_back(surface_presets()[guess].name);
    }
    std::lock_guard lk{st.mtx};
    st.weapon_surfaces = std::move(sv);
    st.weapon_surface_names = std::move(names);
    st.weapon_surface_auto = std::move(autos);
}

// ---- camera calibration ----
// The game's view / projection matrices are read raw; their memory layout (row or column order, view or camera
// world matrix) is checked against the hunter: in third person the hunter is on screen nearly all the time.
// Every interpretation is tried, plus a camera built from the camera object's transform and field of view, and the
// first one that puts the hunter on screen is kept until it stops doing so for a while.
Mat4 transposed(const Mat4& a) {
    Mat4 r;
    for (int c = 0; c < 4; ++c)
        for (int rr = 0; rr < 4; ++rr) r.at(c, rr) = a.at(rr, c);
    return r;
}

Mat4 reverse_infinite_proj(float fovy_rad, float aspect, float znear) {
    Mat4 p;
    for (float& v : p.m) v = 0;
    const float f = 1.0f / std::tan(fovy_rad * 0.5f);
    p.at(0, 0) = f / aspect;
    p.at(1, 1) = f;
    p.at(2, 3) = -1.0f;
    p.at(3, 2) = znear;
    return p;
}

struct CamCandidate {
    std::string name;
    Mat4 view, proj;
};

std::vector<CamCandidate> camera_candidates(const CameraSnapshot& c, float aspect) {
    std::vector<CamCandidate> out;
    const Mat4 ps[2] = {c.proj, transposed(c.proj)};
    const Mat4 vs[4] = {c.view, transposed(c.view), c.view.inverse(), transposed(c.view).inverse()};
    const char* pn[2] = {"proj", "proj^T"};
    const char* vn[4] = {"view", "view^T", "view^-1", "(view^T)^-1"};
    for (int v = 0; v < 4; ++v)
        for (int p = 0; p < 2; ++p) out.push_back({std::string{pn[p]} + " * " + vn[v], vs[v], ps[p]});
    if (c.have_transform) {
        const Mat4 view = Mat4::trs(c.tr_pos, c.tr_rot, {1, 1, 1}).inverse();
        out.push_back({"proj * camera transform", view, c.proj});
        if (c.fov > 0) {
            // MH Rise's FOV is horizontal
            const float n = c.near_clip > 0 ? c.near_clip : 0.1f;
            const float fov = c.fov * 3.14159265f / 180.0f;
            const float vfov = 2.0f * std::atan(std::tan(fov * 0.5f) / std::max(aspect, 0.1f));
            out.push_back({"camera transform, horizontal FOV", view, reverse_infinite_proj(vfov, aspect, n)});
            out.push_back({"camera transform, vertical FOV", view, reverse_infinite_proj(fov, aspect, n)});
        }
    }
    return out;
}

// x, y in NDC and depth, or false when behind the camera
bool project(const Mat4& vp, const Vec3& p, float ndc[3]) {
    float o[4];
    vp.transform4(p, o);
    if (!(o[3] > 0.01f) || !std::isfinite(o[3])) return false;
    ndc[0] = o[0] / o[3];
    ndc[1] = o[1] / o[3];
    ndc[2] = o[2] / o[3];
    return std::isfinite(ndc[0]) && std::isfinite(ndc[1]) && std::isfinite(ndc[2]);
}

bool on_screen(const Mat4& vp, const std::vector<Vec3>& pts) {
    for (const auto& p : pts) {
        float n[3];
        if (!project(vp, p, n)) return false;
        if (std::fabs(n[0]) > 1.2f || std::fabs(n[1]) > 1.2f || n[2] < -0.05f || n[2] > 1.05f) return false;
    }
    return !pts.empty();
}

void restore_hunter() {
    if (g->hidden_applied) {
        g->hider.restore();
        g->hidden_applied = false;
    }
}

// Frames own one reference to their scene depth resource.
void push_frame(FrameData&& fd) {
    std::lock_guard lk{g->mtx};
    fd.id = ++g->frame_counter;
    g->frames.push_back(std::move(fd));
    uicap::note_frame(g->frame_counter);
    // a few frames are kept: the render thread draws the one the game is presenting (see on_present)
    const size_t keep = (size_t)g->settings.latency_frames + 4;
    while (g->frames.size() > keep) {
        if (g->frames.front().scene_depth) g->frames.front().scene_depth->Release();
        if (g->frames.front().scene_output) g->frames.front().scene_output->Release();
        g->frames.pop_front();
    }
}

void on_begin_rendering() {
    if (g == nullptr) return;
    auto& st = *g;
    try {
        poll_settings();

        // hotkey toggle
        if (const int vk = vk_from_name(st.settings.toggle_key)) {
            const bool down = (GetAsyncKeyState(vk) & 0x8000) != 0;
            if (down && !st.key_down) {
                st.settings.enabled = !st.settings.enabled;
                save_settings();
            }
            st.key_down = down;
        }

        if (++st.timing_frames >= 600) {
            st.timing_frames = 0;
            st.slowest_steps = take_slowest_steps();
        }
        {
            Timed t{"avatar file"};
            update_avatar_loading();
            update_weapon_loading();
        }

        if (++st.status_poll >= 30) {
            st.status_poll = 0;
            Timed t{"status.json"};
            write_status();
        }

        const bool gpu_ready = st.avatar.model && st.gpu_ready_id.load() == st.avatar.id;
        {
            Timed t{"hunter search"};
            st.hunter_present = st.hunter.refresh();
        }

        // one line describing what the mod is doing / waiting for (menu + log)
        auto set_stage = [&](const std::string& text) {
            st.stage = text;
            if (st.stage != st.last_logged_stage) {
                st.last_logged_stage = st.stage;
                re::log_info("Status: %s", st.stage.c_str());
            }
        };
        if (!st.settings.enabled) {
            set_stage("Avatar turned off (press " + st.settings.toggle_key + " or tick \"Show avatar\")");
        } else if (st.is_loading) {
            set_stage("Loading the avatar file...");
        } else if (!st.avatar.model) {
            set_stage(st.load_error.empty() ? "No avatar loaded" : "Avatar could not be loaded: " + st.load_error);
        } else if (!st.hunter_present) {
            set_stage("Waiting for the hunter: " + st.hunter.diagnosis());
        }

        if (!st.settings.enabled || !st.avatar.model || !st.hunter_present) {
            restore_hunter();
            push_frame(FrameData{});
            return;
        }

        // (re)build the retargeter when the avatar, skeleton or bone settings change
        if (st.rt_avatar_id != st.avatar.id || st.rt_skeleton_id != st.hunter.skeleton_id() || st.rt_settings_fingers != st.settings.fingers ||
            st.settings.reload != st.rt_reload) {
            st.rt_reload = st.settings.reload;
            st.rt_avatar_id = st.avatar.id;
            st.rt_skeleton_id = st.hunter.skeleton_id();
            st.rt_settings_fingers = st.settings.fingers;
            std::vector<SkeletonJoint> sk = st.hunter.skeleton();
            HumanMap map = auto_map_skeleton(sk, &st.map_method);
            apply_overrides(map, sk, load_bone_overrides());
            st.rt_notes.clear();
            st.rt_error.clear();
            std::string why;
            bool live_rest = false;
            if (!mapping_plausible(map, sk, &why) && why.rfind("missing", 0) != 0) {
                // the bones are all there but the stored rest pose does not look like a body: use the live pose
                auto live = st.hunter.live_skeleton();
                if (mapping_plausible(map, live)) {
                    re::log_warn("Hunter rest pose unusable (%s); using the current pose instead", why.c_str());
                    sk = std::move(live);
                    live_rest = true;
                }
            }
            write_skeleton_dump(sk, map);
            st.rt_ok = st.retargeter.setup(*st.avatar.model, sk, map, st.rt_error, st.rt_notes);
            if (!st.rt_ok && !live_rest && st.rt_error.rfind("Could not find", 0) != 0) {
                // e.g. invalid rest pose heights: retry once with the live pose
                auto live = st.hunter.live_skeleton();
                std::string err2;
                std::vector<std::string> notes2;
                if (st.retargeter.setup(*st.avatar.model, live, map, err2, notes2)) {
                    st.rt_ok = true;
                    st.rt_error.clear();
                    st.rt_notes = std::move(notes2);
                    live_rest = true;
                }
            }
            if (live_rest) st.rt_notes.insert(st.rt_notes.begin(), "The game's rest pose was unusable; the hunter's pose at load time is used instead.");
            st.rt_notes.insert(st.rt_notes.begin(), "Hunter bones matched by " + st.map_method + " (" + std::to_string(sk.size()) + " joints).");
            if (!st.rt_ok) re::log_error("%s", st.rt_error.c_str());
            st.hunter.set_needed_joints(st.rt_ok ? st.retargeter.used_joints() : std::vector<int>{});
            write_status();
        }

        if (!st.rt_ok) {
            set_stage("Bone matching failed: " + st.rt_error);
            restore_hunter();
            push_frame(FrameData{});
            return;
        }

        SourcePose pose;
        bool pose_ok;
        {
            Timed t{"hunter pose"};
            pose_ok = st.hunter.read_pose(pose);
        }
        if (!pose_ok) {
            restore_hunter();
            push_frame(FrameData{});
            return;
        }

        RetargetSettings rs;
        rs.user_scale = st.settings.scale;
        rs.height_offset = st.settings.height_offset;
        rs.match_rest_pose = st.settings.match_rest_pose;
        rs.retarget_fingers = st.settings.fingers;
        rs.physics = st.settings.physics;
        rs.physics_inertia = st.settings.physics_inertia;
        rs.physics_gravity = st.settings.physics_gravity;
        rs.physics_stiffness = st.settings.physics_stiffness;
        {
            LARGE_INTEGER now, freq;
            QueryPerformanceCounter(&now);
            QueryPerformanceFrequency(&freq);
            rs.dt = st.last_tick.QuadPart ? (float)((double)(now.QuadPart - st.last_tick.QuadPart) / (double)freq.QuadPart) : 1.0f / 60.0f;
            st.last_tick = now;
        }
        {
            Timed t{"retarget + physics"};
            st.retargeter.update(pose, rs, st.palette);
        }

        const CameraSnapshot cam = read_camera();
        if (!cam.valid) {
            // (cutscene cameras and the like) the avatar is not drawn, but the hunter stays hidden and everything
            // stays loaded, so the avatar is back at once
            set_stage("Game camera not found");
            push_frame(FrameData{});
            return;
        }

        // pick the camera interpretation that shows the hunter (see camera_candidates)
        Mat4 cam_view = cam.view, cam_proj = cam.proj;
        {
            const float aspect = (st.bb_w.load() && st.bb_h.load()) ? (float)st.bb_w.load() / (float)st.bb_h.load() : 16.0f / 9.0f;
            const auto cands = camera_candidates(cam, aspect);
            std::vector<Vec3> pts;
            const auto& map = st.retargeter.map();
            for (H b : {H::Hips, H::Head}) {
                const int j = map[(size_t)b];
                if (j >= 0 && (size_t)j < pose.pos.size()) pts.push_back(pose.pos[j]);
            }
            // The game's own matrices ("proj * view") win whenever they show the hunter. Another reading is only
            // used after it alone has shown the hunter for 2 seconds. When nothing shows the hunter (loading
            // screens, cutscene cameras) the choice is kept and the avatar is not drawn.
            int first_ok = -1;
            for (int i = 0; i < (int)cands.size() && first_ok < 0; ++i)
                if (on_screen(cands[i].proj * cands[i].view, pts)) first_ok = i;
            st.hunter_on_screen = first_ok >= 0;
            if (first_ok == 0) {
                if (st.cam_choice != 0) re::log_info("Camera: using %s", cands[0].name.c_str());
                st.cam_choice = 0;
                st.cam_locked = true;
                st.cam_alt_frames = 0;
            } else if (first_ok > 0 && first_ok != st.cam_choice) {
                if (first_ok == st.cam_alt) {
                    if (++st.cam_alt_frames >= 120) {
                        re::log_info("Camera: using %s", cands[first_ok].name.c_str());
                        st.cam_choice = first_ok;
                        st.cam_locked = true;
                        st.cam_alt_frames = 0;
                    }
                } else {
                    st.cam_alt = first_ok;
                    st.cam_alt_frames = 0;
                }
            }
            const auto& use = cands[std::clamp(st.cam_choice, 0, (int)cands.size() - 1)];
            cam_view = use.view;
            cam_proj = use.proj;
            // diagnostics for status.json
            if (++st.cam_debug_tick >= 30) {
                st.cam_debug_tick = 0;
                json d;
                d["using"] = use.name;
                d["found_a_match"] = st.cam_locked;
                d["fov"] = cam.fov;
                d["near"] = cam.near_clip;
                d["camera_object_pos"] = {cam.tr_pos.x, cam.tr_pos.y, cam.tr_pos.z};
                d["camera_pos_from_view"] = {cam.position.x, cam.position.y, cam.position.z};
                d["player_pos"] = {pose.root_pos.x, pose.root_pos.y, pose.root_pos.z};
                if (!pts.empty()) d["hunter_hips"] = {pts[0].x, pts[0].y, pts[0].z};
                if (st.avatar.model) {
                    const int hb = st.avatar.model->bone(H::Hips);
                    if (hb >= 0 && (size_t)hb < st.retargeter.node_world().size()) {
                        const Vec3 a = st.retargeter.node_world()[hb].get_translation();
                        d["avatar_hips"] = {a.x, a.y, a.z};
                    }
                }
                {
                    int bad = 0;
                    for (const auto& m : st.palette)
                        for (float v : m.m) bad += std::isfinite(v) ? 0 : 1;
                    d["avatar_nonfinite_values"] = bad;
                }
                d["view_raw"] = std::vector<float>(cam.view.m, cam.view.m + 16);
                d["proj_raw"] = std::vector<float>(cam.proj.m, cam.proj.m + 16);
                json cj = json::array();
                for (const auto& c : cands) {
                    float n[3]{};
                    const bool f = !pts.empty() && project(c.proj * c.view, pts[0], n);
                    cj.push_back(json{{"name", c.name}, {"hips_on_screen", on_screen(c.proj * c.view, pts)},
                                      {"hips_ndc", f ? json{n[0], n[1], n[2]} : json("behind camera")}});
                }
                d["candidates"] = cj;
                st.cam_debug = d;
            }
        }

        if (st.settings.occlusion || st.settings.ui_over_avatar) {
            Timed t{"depth search"};
            st.depth.update(st.bb_w.load(), st.bb_h.load());
        }
        // (The game keeps no picture without its HUD: the renderer copies one itself, see ui_capture.hpp. The search
        // for an image the game keeps is no longer needed.)

        // Loading screens and fades: the game can wait on the hunter's meshes while its picture is black. Keep
        // the hunter as the game made it (and draw no avatar) until the picture has been back for a moment.
        {
            float luma, peak;
            {
                std::lock_guard lk{st.mtx};
                luma = st.frame_luma;
                peak = st.frame_peak;
            }
            const bool dark = luma >= 0.0f && luma < 0.012f && peak < 0.05f;
            if (st.gate_skeleton_id != st.hunter.skeleton_id()) {
                st.gate_skeleton_id = st.hunter.skeleton_id();
                st.scene_visible = false;
                st.bright_frames = 0;
            }
            st.dark_frames = dark ? st.dark_frames + 1 : 0;
            if (st.dark_frames > 30) { // about half a second of a black picture
                st.scene_visible = false;
                st.bright_frames = 0;
            }
            // after a load: wait a moment for the picture; later dark moments (cutscene fades, menus) only pause
            // the drawing, so the avatar is back after a few frames
            const bool seen = st.seen_skeleton_id == st.hunter.skeleton_id();
            if (!st.scene_visible && !dark && ++st.bright_frames >= (seen ? 5 : 75)) st.scene_visible = true;
            if (st.scene_visible) st.seen_skeleton_id = st.hunter.skeleton_id();
        }

        // Only hide the hunter once the avatar can actually be drawn. Once the picture was visible after a load,
        // the hunter stays hidden through dark moments (no swapping back and forth).
        const bool may_hide = st.scene_visible || st.seen_skeleton_id == st.hunter.skeleton_id();
        if (gpu_ready && st.settings.hide_hunter && may_hide) {
            st.hider.set_keep_patterns(st.settings.keep_visible);
            st.hider.set_hide_shadows(st.settings.hide_hunter_shadow);
            st.hider.set_show_weapons(st.settings.show_weapons);
            Timed t{"hide hunter"};
            st.hider.apply(st.hunter.game_object(), pose.root_pos);
            st.hidden_applied = true;
        } else {
            restore_hunter();
            if (st.settings.hide_hunter && !may_hide) {
                // loading screen / fade: do the slow search for the hunter's parts now, not once the game is visible
                Timed t{"hunter parts search (loading screen)"};
                st.hider.set_keep_patterns(st.settings.keep_visible);
                st.hider.set_show_weapons(st.settings.show_weapons);
                st.hider.prepare(st.hunter.game_object(), pose.root_pos);
            }
        }

        if (!gpu_ready) {
            std::string rs, ge;
            {
                std::lock_guard lk{st.mtx};
                rs = st.renderer_status;
                ge = st.gpu_error;
            }
            if (st.renderer_type >= 0 && st.renderer_type != REFRAMEWORK_RENDERER_D3D12) {
                set_stage("The game runs in DirectX 11: switch to DirectX 12 in the game's graphics settings");
            } else if (!ge.empty()) {
                set_stage("The avatar could not be sent to the GPU: " + ge);
            } else if (rs.empty()) {
                set_stage("Waiting for REFramework's DirectX 12 renderer (no frame presented to the mod yet)");
            } else {
                set_stage("Preparing the avatar on the GPU (" + rs + ")");
            }
        } else if ([&] {
                       std::lock_guard lk{st.mtx};
                       return st.empty_probes >= 4;
                   }()) {
            set_stage("The avatar is drawn but none of it lands on screen (camera or position problem); please send status.json (it includes camera details)");
        } else if (!st.scene_visible) {
            set_stage("Waiting for the game's picture (loading screen or fade); the hunter stays visible until it ends");
        } else if (st.settings.hide_hunter && st.hider.hidden_count() == 0) {
            set_stage("Avatar is drawn, but none of the hunter's meshes were found to hide (see Hunter parts)");
        } else {
            set_stage("Active: avatar drawn" +
                      (st.settings.hide_hunter ? ", " + std::to_string(st.hider.hidden_count()) + " hunter parts hidden with " + st.hider.method()
                                               : std::string{}));
        }

        FrameData fd;
        // After a load (new skeleton / player object) wait a moment before drawing, and never draw while the
        // hunter is not on screen with the chosen camera (loading screens).
        if (st.settle_skeleton_id != st.hunter.skeleton_id()) {
            st.settle_skeleton_id = st.hunter.skeleton_id();
            st.sun.request_search(); // new area: find its lights once (slow), while the picture is still settling
            st.settle_frames = 30;
        }
        const bool settled = st.settle_frames <= 0 || --st.settle_frames <= 0;
        fd.draw = gpu_ready && settled && st.hunter_on_screen && st.scene_visible;
        // Camera-relative rendering: the game's world coordinates are large (often over 1000), which costs the
        // GPU's 32-bit floats about 0.1 mm per vertex and makes close layers (skin and tight clothes) fight. The
        // bone matrices are moved so the camera sits at the origin and the view keeps only its rotation.
        const Vec3 cam_pos = cam_view.inverse().get_translation();
        fd.view_proj = cam_proj * (cam_view * Mat4::translation(cam_pos));
        fd.camera_pos = {0, 0, 0};
        fd.reverse_z = is_reverse_z(cam_proj);
        fd.palette = st.palette;
        {
            Timed t{"weapon models"};
            place_weapons(pose, fd.palette);
        }
        for (auto& m : fd.palette) {
            m.m[12] -= cam_pos.x * m.m[15];
            m.m[13] -= cam_pos.y * m.m[15];
            m.m[14] -= cam_pos.z * m.m[15];
        }
        // our projection's depth terms, to turn the game's depth back into a distance (z_ndc = -p10 + p14 / d)
        if (std::fabs(cam_proj.m[11]) > 1e-6f && std::fabs(cam_proj.m[15]) < 1e-4f) {
            fd.proj_p10 = cam_proj.m[10] / -cam_proj.m[11];
            fd.proj_p14 = cam_proj.m[14];
        } else {
            fd.proj_p10 = -1.0f;
            fd.proj_p14 = -0.1f;
        }
        fd.scene_depth = st.settings.occlusion ? st.depth.resource() : nullptr;
        fd.ui_mask = st.settings.ui_over_avatar;
        st.ui_on = st.settings.ui_over_avatar;
        fd.scene_output = nullptr;
        fd.occlusion = st.settings.occlusion;
        fd.brightness = st.settings.brightness;
        fd.ambient = st.settings.ambient;
        fd.shade_strength = st.settings.shade_strength;
        fd.flip_winding = st.settings.flip_winding;
        fd.depth_bias = st.settings.depth_bias;
        // surface presets: the player's choice for this avatar, else a guess from the material's name
        if (++st.surfaces_age > 30 || st.surfaces.size() != st.avatar.model->materials.size()) {
            st.surfaces_age = 0;
            const json* chosen = nullptr;
            if (st.settings.materials.contains(st.avatar.file) && st.settings.materials[st.avatar.file].is_object())
                chosen = &st.settings.materials[st.avatar.file];
            std::vector<SurfacePreset> sv;
            std::vector<std::string> names, autos;
            for (const auto& m : st.avatar.model->materials) {
                const int guess = guess_surface_preset(m.name, m.unlit);
                int idx = guess;
                if (chosen && chosen->contains(m.name) && (*chosen)[m.name].is_string()) {
                    const int c = surface_preset_index((*chosen)[m.name].get<std::string>());
                    if (c >= 0) idx = c;
                }
                sv.push_back(surface_presets()[idx]);
                names.push_back(surface_presets()[idx].name);
                autos.push_back(surface_presets()[guess].name);
            }
            std::lock_guard lk{st.mtx};
            st.surfaces = std::move(sv);
            st.surface_names = std::move(names);
            st.surface_auto = std::move(autos);
        }
        fd.surfaces = st.surfaces;
        update_weapon_surfaces();
        fd.surfaces.insert(fd.surfaces.end(), st.weapon_surfaces.begin(), st.weapon_surfaces.end());
        {
            // default: light from above, slightly behind and to the left of the camera
            const Mat4 inv_view = cam_view.inverse();
            const Vec3 right = normalize(inv_view.transform_dir({1, 0, 0}));
            const Vec3 back = normalize(inv_view.transform_dir({0, 0, 1}));
            Vec3 dir = normalize(Vec3{0, 1, 0} * 0.8f + back * 0.55f - right * 0.3f);
            Vec3 color{1, 1, 1};
            if (st.settings.game_lighting) {
                Timed t{"sun"};
                st.sun.update();
                const auto& sun = st.sun.get();
                if (sun.valid) {
                    dir = sun.to_light;
                    color = sun.color;
                }
            }
            // smooth changes (light switches between areas, time of day)
            if (length(st.sun_dir_smoothed) < 0.5f) {
                st.sun_dir_smoothed = dir;
                st.sun_color_smoothed = color;
            } else {
                st.sun_dir_smoothed = normalize(st.sun_dir_smoothed + (dir - st.sun_dir_smoothed) * 0.05f);
                st.sun_color_smoothed = st.sun_color_smoothed + (color - st.sun_color_smoothed) * 0.05f;
            }
            fd.light_dir = st.settings.game_lighting ? st.sun_dir_smoothed : dir;
            fd.game_light = st.settings.game_lighting;
            fd.sun_color = st.sun_color_smoothed;
            fd.env_exposure = st.settings.light_exposure;
            fd.env_saturation = st.settings.light_saturation;
        }
        if (fd.scene_depth) fd.scene_depth->AddRef(); // owned by the queued frame
        if (fd.scene_output) fd.scene_output->AddRef();
        push_frame(std::move(fd));
    } catch (const std::exception& e) {
        re::log_error("frame update failed: %s", e.what());
    }
}

// ----------------------------------------------------------------------------------------------
// Render thread
// ----------------------------------------------------------------------------------------------
// The frame data the frame being drawn was made from (found through the command list hooks), or else the newest;
// "Frame delay" goes further back. Holds st.mtx. The resources get a reference.
bool pick_frame(FrameData& frame, bool count) {
    auto& st = *g;
    if (st.frames.empty()) return false;
    // The game can already have handed over the next frame's data while the current one is being presented.
    const uint64_t tag = uicap::frame_tag();
    const int lat = st.settings.latency_frames;
    int pick = (int)st.frames.size() - 1;
    int found = -1;
    for (int i = 0; i < (int)st.frames.size(); ++i)
        if (tag != 0 && st.frames[i].id == tag) found = i;
    if (found >= 0) {
        pick = found;
        if (count) (found == (int)st.frames.size() - 1 ? st.paired_same : st.paired_older)++;
    } else if (count) {
        st.paired_unknown++;
    }
    pick = std::max(0, pick - lat);
    frame = st.frames[pick];
    if (frame.scene_depth) frame.scene_depth->AddRef();
    if (frame.scene_output) frame.scene_output->AddRef();
    return true;
}

// Called between the game's command lists, just before its HUD (ui_capture.hpp), on the thread that submits them.
bool draw_at_cut(ID3D12Resource* bb, int state, void*) {
    if (g == nullptr) return false;
    auto& st = *g;
    std::lock_guard rl{st.render_mtx};
    FrameData frame;
    {
        std::lock_guard lk{st.mtx};
        if (!pick_frame(frame, false)) return false;
    }
    bool drew = false;
    if (st.gpu_ready_id.load() != 0) {
        Timed t{"drawing before the HUD"};
        drew = st.renderer.render_at_cut(frame, bb, state);
    }
    if (frame.scene_depth) frame.scene_depth->Release();
    if (frame.scene_output) frame.scene_output->Release();
    return drew;
}

void on_present() {
    if (g == nullptr) return;
    auto& st = *g;
    std::lock_guard rl{st.render_mtx}; // the drawing before the HUD runs on another thread
    const auto* rd = re::param()->renderer_data;
    if (rd == nullptr) return;
    st.renderer_type = rd->renderer_type;
    if (rd->renderer_type != REFRAMEWORK_RENDERER_D3D12) {
        std::lock_guard lk{st.mtx};
        st.renderer_status = "The game is running in DirectX 11 mode. Switch Graphics > \"DirectX\" to DX12 in the game's display settings.";
        return;
    }

    IDXGISwapChain3* sc = nullptr;
    if (rd->swapchain) ((IUnknown*)rd->swapchain)->QueryInterface(__uuidof(IDXGISwapChain3), (void**)&sc);
    if (!sc) return;
    const bool ok = st.renderer.ensure_device((ID3D12Device*)rd->device, (ID3D12CommandQueue*)rd->command_queue, sc);
    sc->Release(); // the swap chain outlives us; the renderer keeps a non-owning pointer

    std::shared_ptr<VrmModel> upload;
    std::shared_ptr<WeaponModel> upload_weapon;
    uint64_t upload_id = 0, upload_weapon_id = 0;
    FrameData frame;
    bool have_frame = false;
    {
        std::lock_guard lk{st.mtx};
        st.renderer_status = st.renderer.status();
        st.check_status = st.renderer.check_status();
        st.empty_probes = st.renderer.empty_probes();
        st.ui_status = st.renderer.ui_status();
        st.ui_rejected = st.renderer.ui_rejected();
        st.frame_luma = st.renderer.frame_brightness();
        st.frame_peak = st.renderer.frame_peak();
        if (st.gpu_wanted && (st.gpu_wanted_id != st.gpu_uploaded_id || st.gpu_wanted_weapon_id != st.gpu_uploaded_weapon_id)) {
            upload = st.gpu_wanted;
            upload_id = st.gpu_wanted_id;
            upload_weapon = st.gpu_wanted_weapon;
            upload_weapon_id = st.gpu_wanted_weapon_id;
        }
        have_frame = pick_frame(frame, true);
    }
    if (!ok) {
        if (frame.scene_depth) frame.scene_depth->Release();
        if (frame.scene_output) frame.scene_output->Release();
        return;
    }

    if (upload) {
        std::string err;
        const uint64_t attempted_weapon_id = upload_weapon_id;
        bool ok_up = st.renderer.set_model(*upload, err, upload_weapon.get(), 2);
        if (!ok_up && upload_weapon) {
            // never lose the avatar because of the weapon model
            std::string err2;
            ok_up = st.renderer.set_model(*upload, err2);
            if (ok_up) err = "weapon model not used: " + err;
            upload_weapon.reset();
        }
        if (ok_up) {
            st.gpu_ready_id = upload_id;
            st.gpu_ready_weapon_id = upload_weapon ? upload_weapon_id : 0;
        } else {
            st.gpu_ready_id = 0;
            st.gpu_ready_weapon_id = 0;
        }
        {
            std::lock_guard lk{st.mtx};
            st.gpu_error = err;
        }
        st.gpu_uploaded_id = upload_id;
        st.gpu_uploaded_weapon_id = attempted_weapon_id;
    }

    st.renderer.set_cut_drawer(draw_at_cut, nullptr);
    st.renderer.begin_present(st.ui_on.load()); // finds / keeps the moment before the HUD (nothing when off)
    {
        Timed t{"brightness check (render thread)"};
        st.renderer.measure_frame(); // before the avatar is drawn into the frame
    }
    if (have_frame) {
        Timed t{"drawing (render thread)"};
        st.renderer.render(frame);
        st.bb_w = st.renderer.backbuffer_width();
        st.bb_h = st.renderer.backbuffer_height();
    }
    if (frame.scene_depth) frame.scene_depth->Release();
    if (frame.scene_output) frame.scene_output->Release();
}

void on_device_reset() {
    if (!g) return;
    std::lock_guard rl{g->render_mtx};
    g->renderer.on_device_reset();
}

fs::path game_dir() {
    wchar_t buf[MAX_PATH * 2]{};
    GetModuleFileNameW(nullptr, buf, (DWORD)std::size(buf));
    return fs::path{buf}.parent_path();
}

} // namespace

extern "C" __declspec(dllexport) void reframework_plugin_required_version(REFrameworkPluginVersion* version) {
    // Only APIs that exist since plugin API 1.5 (2023) are used.
    version->major = REFRAMEWORK_PLUGIN_VERSION_MAJOR;
    version->minor = 5;
    version->patch = 0;
}

extern "C" __declspec(dllexport) bool reframework_plugin_initialize(const REFrameworkPluginInitializeParam* param) {
    re::init(param);

    g_data_dir = game_dir() / "reframework" / "data" / "VRoidAvatar";
    g_avatar_dir = g_data_dir / "avatars";
    g_weapon_dir = g_data_dir / "weapons";
    std::error_code ec;
    fs::create_directories(g_avatar_dir, ec);
    fs::create_directories(g_weapon_dir, ec);
    g_disk.avatars = list_avatars();
    g_disk.weapons = list_weapons();

    g = new State();
    poll_settings(true);
    write_status(); // written at once: the disk thread starts below
    g_disk_started = true;
    std::thread(disk_thread).detach();

    const auto* f = param->functions;
    f->on_pre_application_entry("BeginRendering", on_begin_rendering);
    f->on_present(on_present);
    f->on_device_reset(on_device_reset);

    re::log_info("VRoid Avatar %s loaded. Avatars folder: %s", kVersion, utf8(g_avatar_dir).c_str());
    return true;
}
