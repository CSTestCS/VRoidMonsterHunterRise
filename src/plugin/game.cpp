#include "game.hpp"

#include <windows.h>
#include <d3d12.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <functional>
#include <unordered_map>

#include "re_api.hpp"

namespace vam {
namespace {

struct JointMethods {
    REFrameworkMethodHandle get_name{}, get_parent{}, get_position{}, get_rotation{}, get_base_local_position{},
        get_base_local_rotation{};
    REFrameworkMethodHandle transform_get_joints{}, transform_get_position{}, transform_get_rotation{}, transform_get_child{},
        transform_get_next{}, transform_get_game_object{};
    bool ok{false};

    static JointMethods load() {
        JointMethods r;
        r.get_name = re::find_method("via.Joint", "get_Name");
        r.get_parent = re::find_method("via.Joint", "get_Parent");
        r.get_position = re::find_method("via.Joint", "get_Position");
        r.get_rotation = re::find_method("via.Joint", "get_Rotation");
        r.get_base_local_position = re::find_method("via.Joint", "get_BaseLocalPosition");
        r.get_base_local_rotation = re::find_method("via.Joint", "get_BaseLocalRotation");
        r.transform_get_joints = re::find_method("via.Transform", "get_Joints");
        r.transform_get_position = re::find_method("via.Transform", "get_Position");
        r.transform_get_rotation = re::find_method("via.Transform", "get_Rotation");
        r.transform_get_child = re::find_method("via.Transform", "get_Child");
        r.transform_get_next = re::find_method("via.Transform", "get_Next");
        r.transform_get_game_object = re::find_method("via.Transform", "get_GameObject");
        r.ok = r.get_name && r.get_parent && r.get_position && r.get_rotation && r.transform_get_joints && r.transform_get_position &&
               r.transform_get_rotation;
        return r;
    }

    // Retries (about every 2 seconds) until the type database answers, instead of caching a failure forever.
    static const JointMethods& get() {
        static JointMethods m;
        static int tries = 0;
        if (!m.ok && tries++ % 120 == 0) {
            m = load();
            if (!m.ok && tries == 1) re::log_error("via.Joint / via.Transform methods not found (will retry)");
        }
        return m;
    }
};

Vec3 as_vec3(const re::InvokeResult& r) {
    float f[3];
    std::memcpy(f, r.bytes, sizeof(f));
    return {f[0], f[1], f[2]};
}

Quat as_quat(const re::InvokeResult& r) {
    float f[4];
    std::memcpy(f, r.bytes, sizeof(f));
    Quat q{f[0], f[1], f[2], f[3]};
    if (!std::isfinite(q.x) || !std::isfinite(q.w) || dot(q, q) < 1e-8f) return Quat::identity();
    return normalize(q);
}

std::string lower(std::string s) {
    for (auto& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

} // namespace

// ------------------------------------------------------------------------------------------------
// Hunter
// ------------------------------------------------------------------------------------------------

bool Hunter::refresh() {
    const auto& jm = JointMethods::get();
    if (!jm.ok) {
        m_diag = "REFramework could not find via.Joint / via.Transform methods (REFramework too old or not for this game?)";
        return false;
    }

    void* pm = re::managed_singleton("snow.player.PlayerManager");
    if (pm == nullptr) {
        m_diag = "snow.player.PlayerManager not available yet (title screen / loading)";
        return false;
    }
    void* player = re::call(pm, "findMasterPlayer").ptr();
    if (!re::is_managed(player)) {
        m_player = nullptr;
        m_diag = "no local player yet (load into the village or a quest)";
        return false;
    }
    void* go = re::call(player, "get_GameObject").ptr();
    if (!re::is_managed(go)) {
        m_diag = "player has no GameObject";
        return false;
    }
    void* tr = re::call(go, "get_Transform").ptr();
    if (!re::is_managed(tr)) {
        m_diag = "player has no Transform";
        return false;
    }

    // The body joints may live on the player's own transform or on a child object: use the one with most joints.
    const bool player_changed = player != m_player || tr != m_transform;
    if (player_changed) {
        m_skel_transform = nullptr;
        m_search_cooldown = 0;
    }
    if (m_skel_transform == nullptr || !re::is_managed(m_skel_transform)) {
        m_skel_transform = nullptr;
        if (m_search_cooldown-- > 0) return false;
        m_search_cooldown = 60;
        int count = 0;
        std::string where;
        void* st = find_skeleton_transform(tr, count, where);
        const std::string player_name = re::read_string(re::call(go, "get_Name").ptr());
        if (st == nullptr || count < 20) {
            m_diag = "player '" + player_name + "' found, but no skeleton with enough joints (best: " + std::to_string(count) + " joints" +
                     (where.empty() ? std::string{} : " on '" + where + "'") + ")";
            re::log_warn("%s", m_diag.c_str());
            m_player = player;
            m_transform = tr;
            return false;
        }
        m_skel_transform = st;
        m_diag = "player '" + player_name + "', skeleton on '" + where + "' (" + std::to_string(count) + " joints)";
        re::log_info("%s", m_diag.c_str());
    }

    void* joints = re::invoke(jm.transform_get_joints, m_skel_transform).ptr();
    if (re::array_count(joints) < 20) {
        m_skel_transform = nullptr; // search again
        return false;
    }

    if (player_changed || joints != m_joints_array || (int)m_joints.size() != re::array_count(joints)) {
        m_player = player;
        m_game_object = go;
        m_transform = tr;
        m_joints_array = joints;
        if (!rebuild_skeleton(m_skel_transform)) {
            m_transform = nullptr;
            m_skel_transform = nullptr;
            return false;
        }
    }
    return true;
}

void* Hunter::find_skeleton_transform(void* root, int& best_count, std::string& where) {
    const auto& jm = JointMethods::get();
    void* best = nullptr;
    best_count = 0;
    int visited = 0;
    // breadth-first so that the player's own transform (and shallow children) win ties
    std::vector<std::pair<void*, int>> queue{{root, 0}};
    for (size_t qi = 0; qi < queue.size() && visited < 800; ++qi) {
        auto [tr, depth] = queue[qi];
        if (!re::is_managed(tr)) continue;
        ++visited;
        const int n = re::array_count(re::invoke(jm.transform_get_joints, tr).ptr());
        if (n > best_count) {
            best_count = n;
            best = tr;
        }
        if (depth >= 8 || !jm.transform_get_child || !jm.transform_get_next) continue;
        for (void* c = re::invoke(jm.transform_get_child, tr).ptr(); c != nullptr && re::is_managed(c) && visited + (int)queue.size() < 4000;
             c = re::invoke(jm.transform_get_next, c).ptr()) {
            queue.emplace_back(c, depth + 1);
        }
    }
    if (best) {
        void* go = re::invoke(jm.transform_get_game_object, best).ptr();
        where = re::read_string(re::call(go, "get_Name").ptr());
        if (best == root) where += " (player object)";
    }
    return best;
}

bool Hunter::rebuild_skeleton(void* tr) {
    const auto& jm = JointMethods::get();
    void* arr = re::invoke(jm.transform_get_joints, tr).ptr();
    const int n = re::array_count(arr);
    if (n <= 0) return false;

    m_joints.assign((size_t)n, nullptr);
    std::unordered_map<void*, int> index;
    for (int i = 0; i < n; ++i) {
        m_joints[i] = re::array_element(arr, i);
        index[m_joints[i]] = i;
    }

    std::vector<SkeletonJoint> sk((size_t)n);
    std::vector<Vec3> base_pos((size_t)n);
    std::vector<Quat> base_rot((size_t)n);
    int bad_base = 0;
    for (int i = 0; i < n; ++i) {
        void* j = m_joints[i];
        if (j == nullptr) continue;
        sk[i].name = re::read_string(re::invoke(jm.get_name, j).ptr());
        void* parent = re::invoke(jm.get_parent, j).ptr();
        auto it = index.find(parent);
        sk[i].parent = (parent != nullptr && it != index.end() && it->second != i) ? it->second : -1;

        auto bp = re::invoke(jm.get_base_local_position, j);
        auto br = re::invoke(jm.get_base_local_rotation, j);
        if (!bp.ok || !br.ok) {
            ++bad_base;
        }
        base_pos[i] = as_vec3(bp);
        base_rot[i] = as_quat(br);
    }

    // guard against cycles in parent links
    for (int i = 0; i < n; ++i) {
        int p = sk[i].parent, guard = 0;
        while (p >= 0 && guard++ < n) p = sk[p].parent;
        if (guard >= n) sk[i].parent = -1;
    }

    // rest pose in model space (forward kinematics over base local transforms)
    std::vector<int> state((size_t)n, 0);
    std::function<void(int)> solve = [&](int i) {
        if (state[i] == 2) return;
        state[i] = 1;
        const int p = sk[i].parent;
        if (p >= 0 && state[p] != 1) {
            solve(p);
            sk[i].rest_rot = normalize(sk[p].rest_rot * base_rot[i]);
            sk[i].rest_pos = sk[p].rest_pos + sk[p].rest_rot.rotate(base_pos[i]);
        } else {
            sk[i].rest_rot = base_rot[i];
            sk[i].rest_pos = base_pos[i];
        }
        state[i] = 2;
    };
    for (int i = 0; i < n; ++i) solve(i);

    if (bad_base > n / 2) {
        re::log_warn("BaseLocal transforms unavailable for %d/%d joints; rest pose may be wrong", bad_base, n);
    }

    m_skeleton = std::move(sk);
    ++m_skeleton_id;
    re::log_info("Hunter skeleton: %d joints", n);
    return true;
}

bool Hunter::read_pose(SourcePose& out) {
    const auto& jm = JointMethods::get();
    if (m_transform == nullptr || !re::is_managed(m_transform)) return false;

    out.root_pos = as_vec3(re::invoke(jm.transform_get_position, m_transform));
    out.root_rot = as_quat(re::invoke(jm.transform_get_rotation, m_transform));

    const size_t n = m_joints.size();
    out.pos.resize(n);
    out.rot.resize(n);
    auto read = [&](size_t i) {
        void* j = m_joints[i];
        if (j == nullptr) return;
        out.pos[i] = as_vec3(re::invoke(jm.get_position, j));
        out.rot[i] = as_quat(re::invoke(jm.get_rotation, j));
    };
    if (m_needed.empty()) {
        for (size_t i = 0; i < n; ++i) read(i);
    } else {
        for (int i : m_needed)
            if (i >= 0 && (size_t)i < n) read((size_t)i);
    }
    return true;
}

std::vector<SkeletonJoint> Hunter::live_skeleton() {
    std::vector<SkeletonJoint> sk = m_skeleton;
    SourcePose pose;
    const auto needed = std::move(m_needed);
    m_needed.clear();
    const bool ok = read_pose(pose);
    m_needed = needed;
    if (!ok || pose.pos.size() != sk.size()) return sk;
    const Quat inv = normalize(pose.root_rot).inverse();
    for (size_t i = 0; i < sk.size(); ++i) {
        sk[i].rest_pos = inv.rotate(pose.pos[i] - pose.root_pos);
        sk[i].rest_rot = normalize(inv * pose.rot[i]);
    }
    return sk;
}

// ------------------------------------------------------------------------------------------------
// MeshHider
// ------------------------------------------------------------------------------------------------

void MeshHider::scan(void* game_object, const Vec3& player_pos, bool include_scene) {
    const auto& jm = JointMethods::get();
    static void* mesh_type = re::system_type("via.render.Mesh");
    if (mesh_type == nullptr) mesh_type = re::system_type("via.render.Mesh");

    std::vector<Entry> found;
    m_scan_names.clear();
    auto add_go = [&](void* go) {
        if (!re::is_managed(go) || mesh_type == nullptr) return;
        void* mesh = re::call(go, "getComponent(System.Type)", mesh_type).ptr();
        if (!re::is_managed(mesh)) return;
        for (const auto& f : found)
            if (f.mesh == mesh) return;
        const std::string name = re::read_string(re::call(go, "get_Name").ptr());
        const std::string lname = lower(name);
        bool keep = false;
        for (const auto& k : m_keep) {
            if (!k.empty() && lname.find(k) != std::string::npos) keep = true;
        }
        if (m_show_weapons && !keep) {
            // Body parts (armor, face, hair) are skinned to the hunter's body joints; a weapon has its own joints
            // (or none). MH Rise weapon objects are named after the weapon type, e.g. DB_R085 for dual blades.
            void* tr = re::call(go, "get_Transform").ptr();
            void* joints = re::is_managed(tr) ? re::invoke(jm.transform_get_joints, tr).ptr() : nullptr;
            const int nj = re::array_count(joints);
            bool body = false;
            for (int i = 0; i < nj && !body; ++i) {
                const std::string jn = re::read_string(re::invoke(jm.get_name, re::array_element(joints, i)).ptr());
                body = jn == "Waist_00" || jn == "Spine_01" || jn == "Head_00" || jn == "Neck_00" || jn == "L_Leg_00" ||
                       jn == "R_Leg_00" || jn == "L_Arm_01" || jn == "R_Arm_01";
            }
            if (nj > 0) {
                keep = !body;
            } else {
                static const char* weapon_prefixes[] = {"gs_", "ls_", "ss_", "db_", "hm_", "hh_", "la_", "gl_", "sa_", "cb_",
                                                        "ig_", "lbg_", "hbg_", "lg_", "hg_", "bw_", "bow_", "wp_"};
                for (auto p : weapon_prefixes)
                    if (lname.rfind(p, 0) == 0) keep = true;
            }
        }
        found.push_back({mesh, !keep});
        m_scan_names.emplace_back(name, !keep);
    };

    // 1) the player's own hierarchy
    void* root_tr = re::call(game_object, "get_Transform").ptr();
    int visited = 0;
    std::function<void(void*, int)> visit = [&](void* tr, int depth) {
        while (tr != nullptr && re::is_managed(tr) && visited < 1024) {
            ++visited;
            add_go(re::invoke(jm.transform_get_game_object, tr).ptr());
            if (depth < 12) {
                visit(re::invoke(jm.transform_get_child, tr).ptr(), depth + 1);
            }
            if (depth == 0) break; // do not walk the root's siblings
            tr = re::invoke(jm.transform_get_next, tr).ptr();
        }
    };
    visit(root_tr, 0);

    // 2) body-part objects elsewhere in the scene that sit exactly on the player with their own full skeleton
    // (expensive: walks every mesh in the scene, so only done when the player appears and once a minute)
    if (include_scene) {
        std::vector<void*> extra;
        scan_scene(player_pos, extra);
        m_scene_gos = extra;
    }
    for (void* go : m_scene_gos) add_go(go);

    // un-hide meshes that are no longer meant to be hidden
    for (auto& old : m_entries) {
        bool still = false;
        for (auto& f : found) {
            if (f.mesh == old.mesh && f.hide) still = true;
        }
        if (!still && old.hide && re::is_managed(old.mesh)) set_visible(old.mesh, true);
    }
    m_entries = std::move(found);
}

void MeshHider::scan_scene(const Vec3& player_pos, std::vector<void*>& out) {
    const auto& jm = JointMethods::get();
    static REFrameworkMethodHandle get_current_scene = nullptr;
    if (get_current_scene == nullptr) get_current_scene = re::find_method("via.SceneManager", "get_CurrentScene");
    void* sm = re::native_singleton("via.SceneManager");
    void* mesh_type = re::system_type("via.render.Mesh");
    if (sm == nullptr || get_current_scene == nullptr || mesh_type == nullptr) return;
    void* scene = re::invoke(get_current_scene, sm).ptr();
    if (!re::is_managed(scene)) return;
    static REFrameworkMethodHandle comp_get_go = re::find_method("via.Component", "get_GameObject");
    static REFrameworkMethodHandle go_get_tr = re::find_method("via.GameObject", "get_Transform");
    if (comp_get_go == nullptr || go_get_tr == nullptr) return;
    void* meshes = re::call(scene, "findComponents(System.Type)", mesh_type).ptr();
    const int n = std::min(re::array_count(meshes), 20000);
    for (int i = 0; i < n; ++i) {
        void* mesh = nullptr;
        if (!re::safe_read((uintptr_t)meshes + 0x20 + (uintptr_t)i * sizeof(void*), mesh) || mesh == nullptr) continue;
        void* go = re::invoke(comp_get_go, mesh).ptr();
        if (go == nullptr) continue;
        void* tr = re::invoke(go_get_tr, go).ptr();
        if (tr == nullptr) continue;
        const auto pr = re::invoke(jm.transform_get_position, tr);
        if (!pr.ok) continue;
        const Vec3 p = as_vec3(pr);
        if (length(p - player_pos) > 0.05f) continue; // body parts share the player's origin
        if (re::array_count(re::invoke(jm.transform_get_joints, tr).ptr()) < 20) continue;
        out.push_back(go);
    }
}

int MeshHider::hidden_count() const {
    int n = 0;
    for (const auto& e : m_entries) n += e.hide ? 1 : 0;
    return n;
}

void MeshHider::set_visible(void* mesh, bool visible) {
    void* arg = (void*)(uintptr_t)(visible ? 1 : 0);
    if (m_mode < 0) {
        auto t = re::type_of(mesh);
        m_mode = re::find_method(t, "set_DrawDefault") != nullptr ? 0 : 1;
    }
    if (m_mode == 0) {
        re::call(mesh, "set_DrawDefault", arg);
        // verify once that it took effect; otherwise switch to disabling the component
        if (!visible && m_method_name.empty()) {
            const auto r = re::call(mesh, "get_DrawDefault");
            if (r.ok && r.boolean()) {
                m_mode = 1;
                re::call(mesh, "set_DrawDefault", (void*)(uintptr_t)1);
            } else {
                m_method_name = "set_DrawDefault";
            }
        }
    }
    if (m_mode == 1) {
        re::call(mesh, "set_Enabled", arg);
        if (!visible) m_method_name = "set_Enabled";
    }
    if (m_hide_shadows || visible) {
        re::call(mesh, "set_DrawShadowCast", arg);
    }
}

bool MeshHider::is_visible(void* mesh) {
    const auto r = re::call(mesh, m_mode == 1 ? "get_Enabled" : "get_DrawDefault");
    return r.ok && r.boolean();
}

void MeshHider::apply(void* go, const Vec3& player_pos) {
    if (go == nullptr) return;
    bool reapply = m_reapply_every_frame;
    // Rescan the player's own objects every 5 s (equipment changes); the whole scene only once a minute.
    if (go != m_scanned_for || ++m_frames_since_scan > 300) {
        const bool new_player = go != m_scanned_for;
        if (new_player) restore();
        m_scanned_for = go;
        m_frames_since_scan = 0;
        const bool scene = new_player || ++m_frames_since_scene_scan >= 12;
        if (scene) m_frames_since_scene_scan = 0;
        scan(go, player_pos, scene);
        reapply = true;
    } else if (!m_entries.empty()) {
        // Check one hidden mesh per frame; if the game showed it again, hide everything again (and from now on
        // every frame).
        auto& e = m_entries[m_check_index++ % m_entries.size()];
        if (e.hide && re::is_managed(e.mesh) && is_visible(e.mesh)) {
            reapply = true;
            if (++m_reshown > 3) m_reapply_every_frame = true;
        }
    }
    if (!reapply) return;
    for (auto& e : m_entries) {
        if (e.hide && re::is_managed(e.mesh)) set_visible(e.mesh, false);
    }
}

void MeshHider::restore() {
    for (auto& e : m_entries) {
        if (e.hide && re::is_managed(e.mesh)) set_visible(e.mesh, true);
    }
    m_entries.clear();
    m_scene_gos.clear();
    m_scanned_for = nullptr;
}

// ------------------------------------------------------------------------------------------------
// Camera
// ------------------------------------------------------------------------------------------------

CameraSnapshot read_camera() {
    CameraSnapshot c;
    static REFrameworkMethodHandle get_main_view = nullptr;
    if (get_main_view == nullptr) get_main_view = re::find_method("via.SceneManager", "get_MainView");
    static REFrameworkMethodHandle get_primary_camera = nullptr;
    if (get_primary_camera == nullptr) get_primary_camera = re::find_method("via.SceneView", "get_PrimaryCamera");
    static REFrameworkMethodHandle get_proj = nullptr;
    if (get_proj == nullptr) get_proj = re::find_method("via.Camera", "get_ProjectionMatrix");
    static REFrameworkMethodHandle get_view = nullptr;
    if (get_view == nullptr) get_view = re::find_method("via.Camera", "get_ViewMatrix");
    void* sm = re::native_singleton("via.SceneManager");
    if (sm == nullptr) sm = re::type_instance("via.SceneManager");
    if (sm == nullptr || !get_main_view || !get_primary_camera || !get_proj || !get_view) return c;
    void* mv = re::invoke(get_main_view, sm).ptr();
    if (mv == nullptr) return c;
    void* cam = re::invoke(get_primary_camera, mv).ptr();
    if (cam == nullptr) return c;
    auto p = re::invoke(get_proj, cam);
    auto v = re::invoke(get_view, cam);
    if (!p.ok || !v.ok) return c;
    std::memcpy(c.proj.m, p.bytes, 64);
    std::memcpy(c.view.m, v.bytes, 64);
    for (float f : c.proj.m) if (!std::isfinite(f)) return c;
    for (float f : c.view.m) if (!std::isfinite(f)) return c;
    c.position = c.view.inverse().get_translation();
    c.valid = true;

    void* go = re::call(cam, "get_GameObject").ptr();
    void* tr = re::is_managed(go) ? re::call(go, "get_Transform").ptr() : nullptr;
    if (re::is_managed(tr)) {
        const auto& jm = JointMethods::get();
        const auto tp = re::invoke(jm.transform_get_position, tr);
        const auto trr = re::invoke(jm.transform_get_rotation, tr);
        if (tp.ok && trr.ok) {
            c.tr_pos = as_vec3(tp);
            c.tr_rot = as_quat(trr);
            c.have_transform = std::isfinite(c.tr_pos.x) && std::isfinite(c.tr_pos.y) && std::isfinite(c.tr_pos.z);
        }
    }
    {
        // a float may come back as float or as double depending on the REFramework version
        auto read_float = [&](const char* name, float lo, float hi) {
            const auto r = re::call(cam, name);
            if (!r.ok) return 0.0f;
            float f = 0;
            std::memcpy(&f, r.bytes, 4);
            if (std::isfinite(f) && f > lo && f < hi) return f;
            double d = 0;
            std::memcpy(&d, r.bytes, 8);
            if (std::isfinite(d) && d > lo && d < hi) return (float)d;
            return 0.0f;
        };
        c.fov = read_float("get_FOV", 1.0f, 179.0f);
        c.near_clip = read_float("get_NearClipPlane", 1e-4f, 10.0f);
    }
    return c;
}

// ------------------------------------------------------------------------------------------------
// Scene depth
// ------------------------------------------------------------------------------------------------
namespace {

bool is_depth_format(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_D16_UNORM:
        return true;
    default:
        return false;
    }
}

bool in_d3d12_module(const void* addr) {
    HMODULE mod = nullptr;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)addr, &mod) ||
        mod == nullptr) {
        return false;
    }
    char path[MAX_PATH]{};
    GetModuleFileNameA(mod, path, MAX_PATH);
    return lower(path).find("d3d12") != std::string::npos;
}

ID3D12Resource* as_depth_resource(uintptr_t candidate) {
    if (!re::readable((void*)candidate, 16)) return nullptr;
    uintptr_t vt = 0;
    if (!re::safe_read(candidate, vt) || !re::readable((void*)vt, 8 * 16)) return nullptr;
    uintptr_t fn0 = 0;
    if (!re::safe_read(vt, fn0) || !in_d3d12_module((void*)fn0)) return nullptr;

    auto unk = (IUnknown*)candidate;
    ID3D12Resource* res = nullptr;
    if (FAILED(unk->QueryInterface(__uuidof(ID3D12Resource), (void**)&res)) || res == nullptr) return nullptr;
    const auto desc = res->GetDesc();
    res->Release();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || !is_depth_format(desc.Format)) return nullptr;
    if (desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) return nullptr;
    if (desc.Width < 320 || desc.Height < 180 || desc.SampleDesc.Count != 1) return nullptr;
    return res;
}

bool is_color_format(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8X8_TYPELESS:
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R11G11B10_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
        return true;
    default:
        return false;
    }
}

// A screen-sized colour texture (render target the game draws its image into)
ID3D12Resource* as_color_resource(uintptr_t candidate, uint32_t bw, uint32_t bh) {
    if (!re::readable((void*)candidate, 16)) return nullptr;
    uintptr_t vt = 0;
    if (!re::safe_read(candidate, vt) || !re::readable((void*)vt, 8 * 16)) return nullptr;
    uintptr_t fn0 = 0;
    if (!re::safe_read(vt, fn0) || !in_d3d12_module((void*)fn0)) return nullptr;
    auto unk = (IUnknown*)candidate;
    ID3D12Resource* res = nullptr;
    if (FAILED(unk->QueryInterface(__uuidof(ID3D12Resource), (void**)&res)) || res == nullptr) return nullptr;
    const auto desc = res->GetDesc();
    res->Release();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || !is_color_format(desc.Format)) return nullptr;
    if (desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) return nullptr;
    if (desc.SampleDesc.Count != 1 || desc.Width < 320 || desc.Height < 180) return nullptr;
    if (bw && bh) {
        const double rw = (double)desc.Width / bw, rh = (double)desc.Height / bh;
        if (rw < 0.3 || rw > 2.1 || rh < 0.3 || rh > 2.1 || std::fabs(rw - rh) > 0.05) return nullptr; // screen shaped
    }
    return res;
}

// via.render.TargetState -> first render target view -> texture -> native resource. The layouts differ between
// engine versions, so the pointers are searched (each step validated) instead of read at fixed offsets.
ID3D12Resource* resolve_target_state(void* ts, uint32_t bw, uint32_t bh) {
    if (ts == nullptr || !re::readable(ts, 0x40)) return nullptr;
    auto from_texture = [&](uintptr_t tex) -> ID3D12Resource* {
        if (!re::readable((void*)tex, 0x40)) return nullptr;
        if (auto r = as_color_resource(tex, bw, bh)) return r;
        for (int off = 0x10; off < 0x240; off += 8) {
            uintptr_t c = 0;
            if (!re::safe_read(tex + off, c) || c == 0) continue;
            if (auto r = as_color_resource(c, bw, bh)) return r;
            if (!re::readable((void*)c, 0x28)) continue;
            for (int roff : {0x10, 0x18, 0x20}) {
                uintptr_t n = 0;
                if (re::safe_read(c + roff, n) && n)
                    if (auto r = as_color_resource(n, bw, bh)) return r;
            }
        }
        return nullptr;
    };
    for (int rr : {0x10, 0x18, 0x20}) {
        uintptr_t rtvs = 0;
        uint32_t num = 0;
        if (!re::safe_read((uintptr_t)ts + rr, rtvs) || !re::safe_read((uintptr_t)ts + rr + 0x10, num)) continue;
        if (rtvs == 0 || num == 0 || num > 16 || !re::readable((void*)rtvs, 8)) continue;
        uintptr_t rtv = 0;
        if (!re::safe_read(rtvs, rtv) || rtv == 0 || !re::readable((void*)rtv, 0x100)) continue;
        for (int off = 0x08; off <= 0x100; off += 8) {
            uintptr_t tex = 0;
            if (!re::safe_read(rtv + off, tex) || tex == 0) continue;
            if (auto r = from_texture(tex)) return r;
        }
    }
    return nullptr;
}

ID3D12Resource* resolve_texture(void* tex) {
    static int cached_off = -1, cached_roff = -1;
    if (tex == nullptr) return nullptr;
    auto try_at = [&](int off, int roff) -> ID3D12Resource* {
        uintptr_t container = 0;
        if (!re::safe_read((uintptr_t)tex + off, container) || container == 0) return nullptr;
        uintptr_t res = 0;
        if (!re::safe_read(container + roff, res) || res == 0) return nullptr;
        return as_depth_resource(res);
    };
    if (cached_off >= 0) {
        if (auto r = try_at(cached_off, cached_roff)) return r;
    }
    // MH Rise: container at 0x98, native resource right after the 0x10-byte RenderResource header.
    const int roffs[] = {0x10, 0x18, 0x20};
    const int first[] = {0x98, 0xA0, 0xB8, 0xE0};
    for (int off : first) {
        for (int roff : roffs) {
            if (auto r = try_at(off, roff)) {
                cached_off = off;
                cached_roff = roff;
                return r;
            }
        }
    }
    for (int off = 0x10; off < 0x240; off += 8) {
        for (int roff : roffs) {
            if (auto r = try_at(off, roff)) {
                cached_off = off;
                cached_roff = roff;
                re::log_info("Depth texture resource found at +0x%x/+0x%x", off, roff);
                return r;
            }
        }
        // the texture itself may hold the native pointer
        uintptr_t direct = 0;
        if (re::safe_read((uintptr_t)tex + off, direct) && direct) {
            if (auto r = as_depth_resource(direct)) return r;
        }
    }
    return nullptr;
}

void* find_root_layer() {
    void* renderer = re::native_singleton("via.render.Renderer");
    if (renderer == nullptr) return nullptr;
    static uint32_t root_off = 0;
    if (root_off) {
        void* p = nullptr;
        if (re::safe_read((uintptr_t)renderer + root_off, p) && re::is_a(p, "via.render.RenderLayer")) return p;
    }
    for (uint32_t i = 0; i < 0x10000; i += 8) {
        void* p = nullptr;
        if (!re::safe_read((uintptr_t)renderer + i, p) || p == nullptr) continue;
        if (!re::readable(p, 0x20)) continue;
        if (re::is_a(p, "via.render.RenderLayer")) {
            root_off = i;
            re::log_info("Root render layer at renderer+0x%x", i);
            return p;
        }
    }
    return nullptr;
}

// Offset of the child layer array inside via.render.RenderLayer (validated on the first layer with children)
int g_children_off = -1;

void layer_children(void* layer, std::vector<void*>& out) {
    out.clear();
    auto read_at = [&](int off, bool validate) {
        uintptr_t data = 0;
        uint32_t count = 0;
        if (!re::safe_read((uintptr_t)layer + off, data) || !re::safe_read((uintptr_t)layer + off + 8, count)) return false;
        if (data == 0 || count == 0 || count > 1024 || !re::readable((void*)data, count * 8)) return false;
        std::vector<void*> tmp;
        for (uint32_t i = 0; i < count; ++i) {
            void* c = ((void**)data)[i];
            if (c == nullptr) continue;
            if (validate && !re::is_a(c, "via.render.RenderLayer")) return false;
            tmp.push_back(c);
        }
        if (tmp.empty()) return false;
        out = std::move(tmp);
        return true;
    };
    if (g_children_off >= 0) {
        read_at(g_children_off, true);
        return;
    }
    for (int off = 0x20; off <= 0x100; off += 8) {
        if (read_at(off, true)) {
            g_children_off = off;
            re::log_info("Render layer children at +0x%x", off);
            return;
        }
    }
}

void collect_layers(void* layer, const char* type, int depth, std::vector<void*>& out, int& budget) {
    if (layer == nullptr || depth > 10 || --budget < 0) return;
    if (re::is_a(layer, type)) out.push_back(layer);
    std::vector<void*> children;
    layer_children(layer, children);
    for (void* c : children) collect_layers(c, type, depth + 1, out, budget);
}

void collect_scene_layers(void* layer, int depth, std::vector<void*>& out, int& budget) {
    collect_layers(layer, "via.render.layer.Scene", depth, out, budget);
}

} // namespace

ID3D12Resource* SceneDepthFinder::find(uint32_t bw, uint32_t bh) {
    void* root = find_root_layer();
    if (root == nullptr) {
        m_status = "render layer root not found";
        return nullptr;
    }
    std::vector<void*> scenes;
    int budget = 4096;
    collect_scene_layers(root, 0, scenes, budget);
    if (scenes.empty()) {
        m_status = "no scene layers found";
        return nullptr;
    }

    ID3D12Resource* best = nullptr;
    uint64_t best_score = 0;
    void* best_layer = nullptr;
    void* best_tex = nullptr;
    for (void* s : scenes) {
        void* tex = nullptr;
        if (!re::get_reflection_property(s, "DepthStencilTex", &tex, sizeof(tex)) || tex == nullptr) continue;
        ID3D12Resource* r = resolve_texture(tex);
        if (r == nullptr) continue;
        const auto d = r->GetDesc();
        uint64_t score = (uint64_t)d.Width * d.Height;
        // prefer the aspect ratio of the back buffer
        if (bw && bh) {
            const double a = (double)d.Width / d.Height, b = (double)bw / bh;
            if (std::abs(a - b) < 0.02) score *= 64; // a square shadow map must never beat the screen-shaped scene depth
        }
        if (score > best_score) {
            best_score = score;
            best = r;
            best_layer = s;
            best_tex = tex;
        }
    }
    if (best == nullptr) {
        m_status = "scene layers found (" + std::to_string(scenes.size()) + ") but no usable depth texture";
        return nullptr;
    }
    m_layer = best_layer;
    m_texture = best_tex;
    const auto d = best->GetDesc();
    m_status = "ok " + std::to_string((unsigned)d.Width) + "x" + std::to_string(d.Height) + " fmt " + std::to_string((int)d.Format);
    return best;
}

void SceneDepthFinder::update(uint32_t bw, uint32_t bh) {
    if (m_cooldown > 0) {
        --m_cooldown;
        return;
    }
    // revalidate the cached texture
    if (m_resource != nullptr && m_layer != nullptr) {
        void* tex = nullptr;
        if (re::is_managed(m_layer) && re::get_reflection_property(m_layer, "DepthStencilTex", &tex, sizeof(tex)) && tex == m_texture &&
            resolve_texture(tex) == m_resource) {
            m_cooldown = 30;
            return;
        }
    }
    ID3D12Resource* r = find(bw, bh);
    if (r != m_resource) {
        if (m_resource) m_resource->Release();
        m_resource = r;
        if (m_resource) m_resource->AddRef();
    }
    m_cooldown = r ? 30 : 180;
}

// ------------------------------------------------------------------------------------------------
// Scene image before the UI
// ------------------------------------------------------------------------------------------------
void SceneOutputFinder::update(void* layer, uint32_t bw, uint32_t bh, ID3D12Resource* rejected) {
    if (rejected && std::find(m_rejected.begin(), m_rejected.end(), rejected) == m_rejected.end()) {
        m_rejected.push_back(rejected);
        m_cooldown = 0; // choose another one now
    }
    if (layer != m_layer) {
        m_rejected.clear();
        m_layer = layer;
    }

    // The overlay (UI) layers are searched a few pointers per frame: their image (before the UI is drawn on the
    // screen, or the UI on its own) is not a reflected property.
    if (m_overlays.empty() || ++m_tree_age > 1800) {
        m_tree_age = 0;
        std::vector<void*> layers;
        if (void* root = find_root_layer()) {
            int budget = 4096;
            collect_layers(root, "via.render.layer.Overlay", 0, layers, budget);
            budget = 4096;
            collect_layers(root, "via.render.layer.Output", 0, layers, budget);
        }
        if (layers != m_overlays) {
            m_overlays = layers;
            m_scan_layer = 0;
            m_scan_off = 0;
            m_scan_hits.clear();
            m_scanned = false;
        }
    }
    for (int step = 0; step < 1 && !m_scanned && !m_overlays.empty(); ++step) {
        if (m_scan_layer >= m_overlays.size()) {
            m_scanned = true;
            m_cooldown = 0;
            break;
        }
        void* l = m_overlays[m_scan_layer];
        uintptr_t p = 0;
        if (re::is_managed(l) && re::safe_read((uintptr_t)l + m_scan_off, p) && p && p != (uintptr_t)l) {
            if (resolve_target_state((void*)p, bw, bh) != nullptr) m_scan_hits.push_back({l, m_scan_off});
        }
        m_scan_off += 8;
        if (m_scan_off >= 0x400) {
            m_scan_off = 0;
            ++m_scan_layer;
        }
    }

    if (m_cooldown > 0) {
        --m_cooldown;
        return;
    }
    m_cooldown = 60;

    struct Cand {
        ID3D12Resource* res;
        std::string label;
    };
    std::vector<Cand> cands;
    auto add = [&](void* ts, const std::string& label) {
        if (ID3D12Resource* r = resolve_target_state(ts, bw, bh)) {
            for (const auto& c : cands)
                if (c.res == r) return;
            const auto d = r->GetDesc();
            cands.push_back({r, label + " " + std::to_string((unsigned)d.Width) + "x" + std::to_string(d.Height) + " fmt " +
                                    std::to_string((int)d.Format)});
        }
    };
    int oi = 0;
    for (void* o : m_overlays) {
        ++oi;
        if (!re::is_managed(o)) continue;
        const bool is_output = re::is_a(o, "via.render.layer.Output");
        const std::string name = std::string{is_output ? "Output" : "Overlay"} + "#" + std::to_string(oi);
        for (const char* prop : {"OutputTarget", "MainTarget", "TargetState"}) {
            void* ts = nullptr;
            if (re::get_reflection_property(o, prop, &ts, sizeof(ts)) && ts) add(ts, name + "." + prop);
        }
    }
    for (const auto& h : m_scan_hits) {
        uintptr_t p = 0;
        if (!re::is_managed(h.first) || !re::safe_read((uintptr_t)h.first + h.second, p) || !p) continue;
        int idx = 0;
        for (size_t i = 0; i < m_overlays.size(); ++i)
            if (m_overlays[i] == h.first) idx = (int)i + 1;
        char off[16];
        std::snprintf(off, sizeof off, "+0x%x", (unsigned)h.second);
        add((void*)p, std::string{re::is_a(h.first, "via.render.layer.Output") ? "Output" : "Overlay"} + "#" + std::to_string(idx) + off);
    }
    if (layer != nullptr && re::is_managed(layer)) {
        for (const char* prop : {"OutputTarget", "LDRTarget", "PostMainTarget"}) {
            void* ts = nullptr;
            if (re::get_reflection_property(layer, prop, &ts, sizeof(ts)) && ts) add(ts, std::string{"Scene."} + prop);
        }
    }

    ID3D12Resource* found = nullptr;
    std::string where, tried;
    for (const auto& c : cands) {
        if (std::find(m_rejected.begin(), m_rejected.end(), c.res) != m_rejected.end()) {
            tried += c.label + " (did not work); ";
            continue;
        }
        const auto f = c.res->GetDesc().Format;
        const bool hdr = f == DXGI_FORMAT_R11G11B10_FLOAT || f == DXGI_FORMAT_R16G16B16A16_FLOAT || f == DXGI_FORMAT_R16G16B16A16_TYPELESS ||
                         f == DXGI_FORMAT_R32G32B32A32_FLOAT;
        if (hdr) {
            tried += c.label + " (HDR); ";
            continue;
        }
        if (found == nullptr) {
            found = c.res;
            where = c.label;
        } else {
            tried += c.label + " (next); ";
        }
    }
    if (found != m_resource) {
        if (m_resource) m_resource->Release();
        m_resource = found;
        if (m_resource) m_resource->AddRef();
        if (found) re::log_info("UI layering: trying %s", where.c_str());
    }
    // nothing to choose from: look again only rarely (the search reads a lot of memory)
    m_cooldown = found ? 600 : (m_scanned ? 1800 : 240);
    m_status = (found ? "using " + where : std::string{"nothing usable found"}) + " [" + std::to_string(m_overlays.size()) +
               " UI/output layers" + (m_scanned ? "" : ", still searching") + "; " + tried + "]";
}

// ------------------------------------------------------------------------------------------------
// Wetness
// ------------------------------------------------------------------------------------------------
namespace {
// a float result may come back as float or as double depending on the REFramework version
bool result_float(const re::InvokeResult& r, float& out) {
    if (!r.ok) return false;
    float f = 0;
    double d = 0;
    std::memcpy(&f, r.bytes, 4);
    std::memcpy(&d, r.bytes, 8);
    const bool f_ok = std::isfinite(f) && f >= -1.0f && f <= 100.0f;
    const bool d_ok = std::isfinite(d) && d >= -1.0 && d <= 100.0;
    if (f_ok && (f != 0.0f || !d_ok || d == 0.0)) {
        out = f;
        return true;
    }
    if (d_ok) {
        out = (float)d;
        return true;
    }
    return false;
}

std::string lower_copy(std::string s) {
    for (auto& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}
} // namespace

namespace {
bool wet_name(const std::string& n) {
    const std::string l = lower_copy(n);
    return l.find("wet") != std::string::npos && l.find("color") == std::string::npos && l.find("tex") == std::string::npos;
}
bool numeric_type(const std::string& t) { return t == "System.Single" || t == "System.Boolean" || t == "System.Int32" || t == "System.Double"; }

float field_value(const re::FieldInfo& f, void* obj, bool& ok) {
    ok = false;
    void* d = re::field_data(f, obj);
    if (d == nullptr || !re::readable(d, 8)) return 0.0f;
    ok = true;
    if (f.type_name == "System.Single") return *(const float*)d;
    if (f.type_name == "System.Double") return (float)*(const double*)d;
    if (f.type_name == "System.Boolean") return *(const uint8_t*)d ? 1.0f : 0.0f;
    return (float)*(const int32_t*)d;
}
} // namespace

void HunterWetness::update(void* player, const std::vector<void*>& meshes) {
    // 1) a field on the player (snow.player.PlayerBase and its parents), or on an object it holds, named "*wet*"
    if (player != m_player) {
        m_player = player;
        m_have_field = false;
        if (player && re::is_managed(player)) {
            const auto fields = re::instance_fields(player);
            for (const auto& f : fields) {
                if (wet_name(f.name) && numeric_type(f.type_name)) {
                    m_field = f;
                    m_field_owner = player;
                    m_have_field = true;
                    break;
                }
            }
            // one level down: objects whose field or type name says "wet"
            for (const auto& f : fields) {
                if (m_have_field) break;
                if (!(wet_name(f.name) || wet_name(f.type_name)) || numeric_type(f.type_name)) continue;
                void* d = re::field_data(f, player);
                void* obj = nullptr;
                if (d == nullptr || !re::safe_read((uintptr_t)d, obj) || !re::is_managed(obj)) continue;
                for (const auto& g2 : re::instance_fields(obj)) {
                    if (numeric_type(g2.type_name) && (wet_name(g2.name) || lower_copy(g2.name).find("rate") != std::string::npos ||
                                                       lower_copy(g2.name).find("value") != std::string::npos)) {
                        m_field = g2;
                        m_field.name = f.name + "." + g2.name;
                        m_field_owner = obj;
                        m_have_field = true;
                        break;
                    }
                }
            }
            re::log_info("Wetness: %s on the player (%zu fields looked at)", m_have_field ? m_field.name.c_str() : "no wet field",
                         fields.size());
        }
    }

    // new meshes: queue them (each mesh pointer is looked through once)
    for (void* mesh : meshes) {
        if (std::find(m_known.begin(), m_known.end(), mesh) != m_known.end()) continue;
        m_known.push_back(mesh);
        if (!re::is_managed(mesh)) continue;
        const auto rn = re::call(mesh, "get_MaterialNum");
        if (!rn.ok) continue;
        uint32_t mats = 0;
        std::memcpy(&mats, rn.bytes, 4);
        if (mats > 0 && mats < 64) m_pending.push_back({mesh, mats, 0, 0, 0});
    }
    if (m_known.size() > 256) m_known.erase(m_known.begin(), m_known.begin() + 128);

    // look through at most 16 variable names per frame
    int budget = 16;
    while (budget > 0 && !m_pending.empty()) {
        auto& p = m_pending.front();
        if (!re::is_managed(p.mesh) || p.material >= p.materials) {
            m_pending.erase(m_pending.begin());
            continue;
        }
        if (p.vars == 0) {
            void* a1[] = {(void*)(uintptr_t)p.material};
            const auto rv = re::call_args(p.mesh, "getMaterialVariableNum", a1, 1);
            uint32_t n = 0;
            if (rv.ok) std::memcpy(&n, rv.bytes, 4);
            if (n == 0 || n > 512) {
                ++p.material;
                continue;
            }
            p.vars = n;
            p.var = 0;
            --budget;
        }
        void* a2[] = {(void*)(uintptr_t)p.material, (void*)(uintptr_t)p.var};
        const std::string name = re::read_string(re::call_args(p.mesh, "getMaterialVariableName", a2, 2).ptr());
        --budget;
        const std::string ln = lower_copy(name);
        bool next_material = false;
        if (ln.find("wet") != std::string::npos && ln.find("color") == std::string::npos && ln.find("map") == std::string::npos &&
            ln.find("tex") == std::string::npos) {
            m_vars.push_back({p.mesh, p.material, p.var, name});
            re::log_info("Wetness: hunter material value '%s'", name.c_str());
            next_material = true; // one per material is enough
        }
        if (next_material || ++p.var >= p.vars) {
            ++p.material;
            p.vars = 0;
        }
    }
    m_vars.erase(std::remove_if(m_vars.begin(), m_vars.end(), [](const Var& v) { return !re::is_managed(v.mesh); }), m_vars.end());

    if (--m_cooldown > 0) return;
    m_cooldown = 10;
    float best = 0.0f;
    bool any = false;
    if (m_have_field && re::is_managed(m_field_owner)) {
        bool ok = false;
        float v = field_value(m_field, m_field_owner, ok);
        if (ok && std::isfinite(v)) {
            if (v > 1.0f && v <= 100.0f) v /= 100.0f; // percent
            m_value = std::clamp(v, 0.0f, 1.0f);
            m_source = "from the player's '" + m_field.name + "'";
            return;
        }
    }
    for (const auto& v : m_vars) {
        void* a2[] = {(void*)(uintptr_t)v.material, (void*)(uintptr_t)v.index};
        float f = 0;
        if (result_float(re::call_args(v.mesh, "getMaterialFloat", a2, 2), f)) {
            best = std::max(best, f);
            any = true;
        }
    }
    if (!m_vars.empty()) {
        m_source = any ? "from the hunter's '" + m_vars[0].name + "'" : "the hunter's wetness value could not be read";
    } else if (!m_pending.empty()) {
        m_source = "looking through the hunter's materials";
    } else {
        m_source = meshes.empty() ? "hunter's meshes not found yet" : "the hunter's materials have no wetness value";
    }
    m_value = std::clamp(best, 0.0f, 1.0f);
}

// ------------------------------------------------------------------------------------------------
// Sun
// ------------------------------------------------------------------------------------------------
namespace {

// Approximate black body color (linear RGB, max channel 1) for 1000-40000 K.
Vec3 kelvin_to_rgb(float kelvin) {
    const float t = std::clamp(kelvin, 1000.0f, 40000.0f) / 100.0f;
    float r, g, b;
    if (t <= 66.0f) {
        r = 255.0f;
        g = 99.4708025861f * std::log(t) - 161.1195681661f;
        b = t <= 19.0f ? 0.0f : 138.5177312231f * std::log(t - 10.0f) - 305.0447927307f;
    } else {
        r = 329.698727446f * std::pow(t - 60.0f, -0.1332047592f);
        g = 288.1221695283f * std::pow(t - 60.0f, -0.0755148492f);
        b = 255.0f;
    }
    auto lin = [](float v) {
        v = std::clamp(v / 255.0f, 0.0f, 1.0f);
        return v <= 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f);
    };
    return {lin(r), lin(g), lin(b)};
}

float luminance(const Vec3& c) { return c.x * 0.2126f + c.y * 0.7152f + c.z * 0.0722f; }

} // namespace

void GameSun::update() {
    if (m_cooldown-- > 0) return;
    m_cooldown = 240; // a scene-wide search: keep it rare

    SunSnapshot best;
    static REFrameworkMethodHandle get_current_scene = nullptr;
    if (get_current_scene == nullptr) get_current_scene = re::find_method("via.SceneManager", "get_CurrentScene");
    void* sm = re::native_singleton("via.SceneManager");
    void* type = re::system_type("via.render.DirectionalLight");
    if (sm == nullptr || get_current_scene == nullptr || type == nullptr) {
        m_sun = best;
        return;
    }
    void* scene = re::invoke(get_current_scene, sm).ptr();
    if (!re::is_managed(scene)) {
        m_sun = best;
        return;
    }
    void* lights = re::call(scene, "findComponents(System.Type)", type).ptr();
    const int n = std::min(re::array_count(lights), 64);
    float best_score = -1.0f;
    for (int i = 0; i < n; ++i) {
        void* light = re::array_element(lights, i);
        if (!re::is_managed(light)) continue;
        const auto en = re::call(light, "get_Enabled");
        if (en.ok && !en.boolean()) continue;
        void* go = re::call(light, "get_GameObject").ptr();
        if (!re::is_managed(go)) continue;
        if (const auto dr = re::call(go, "get_Draw"); dr.ok && !dr.boolean()) continue;
        void* xf = re::call(go, "get_Transform").ptr();
        if (!re::is_managed(xf)) continue;
        const auto rr = re::call(xf, "get_Rotation");
        if (!rr.ok) continue;
        float q[4];
        std::memcpy(q, rr.bytes, sizeof(q));
        Quat rot{q[0], q[1], q[2], q[3]};
        if (!std::isfinite(rot.x) || !std::isfinite(rot.w) || std::fabs(rot.x * rot.x + rot.y * rot.y + rot.z * rot.z + rot.w * rot.w - 1.0f) > 0.1f) continue;
        rot = normalize(rot);
        ++best.lights;

        Vec3 color{1, 1, 1};
        if (const auto c = re::call(light, "get_Color"); c.ok) {
            float f[3];
            std::memcpy(f, c.bytes, sizeof(f));
            if (std::isfinite(f[0]) && std::isfinite(f[1]) && std::isfinite(f[2]) && f[0] >= 0 && f[1] >= 0 && f[2] >= 0 && f[0] + f[1] + f[2] > 1e-4f) {
                color = {f[0], f[1], f[2]};
            }
        }
        if (const auto bb = re::call(light, "get_BlackBodyRadiation"); bb.ok && bb.boolean()) {
            if (const auto t = re::call(light, "get_Temperature"); t.ok) {
                const Vec3 k = kelvin_to_rgb(t.as<float>());
                color = {color.x * k.x, color.y * k.y, color.z * k.z};
            }
        }
        float intensity = 1.0f;
        if (const auto it = re::call(light, "get_Intensity"); it.ok) {
            const float v = it.as<float>();
            if (std::isfinite(v) && v >= 0.0f) intensity = v;
        }
        const float score = intensity * luminance(color);
        if (score <= best_score) continue;
        best_score = score;

        // lights shine along their local -Z (like cameras); the sun is above the horizon
        Vec3 to_light = normalize(rot.rotate({0, 0, 1}));
        if (to_light.y < 0.0f) to_light = to_light * -1.0f;
        const float lum = luminance(color);
        best.valid = true;
        best.to_light = to_light;
        best.color = lum > 1e-5f ? color * (1.0f / lum) : Vec3{1, 1, 1};
        best.color = {std::min(best.color.x, 3.0f), std::min(best.color.y, 3.0f), std::min(best.color.z, 3.0f)};
        best.intensity = intensity;
        best.name = re::read_string(re::call(go, "get_Name").ptr());
    }
    m_sun = best;
}

} // namespace vam
