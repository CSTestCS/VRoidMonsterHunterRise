#include "retarget.hpp"

#include <algorithm>
#include <cmath>
#include <functional>

namespace vam {
namespace {

using H = HumanBone;

Quat yaw_between(const Vec3& from, const Vec3& to) {
    const float a = std::atan2(from.x, from.z);
    const float b = std::atan2(to.x, to.z);
    return Quat::axis_angle({0, 1, 0}, b - a);
}

Vec3 horizontal(const Vec3& v) { return normalize(Vec3{v.x, 0, v.z}); }

bool is_finger(H b) { return (int)b >= (int)H::LeftThumbProximal; }

} // namespace

bool Retargeter::setup(const VrmModel& avatar, const std::vector<SkeletonJoint>& skeleton, HumanMap map, std::string& error,
                       std::vector<std::string>& notes) {
    m_avatar = &avatar;
    m_skel = skeleton;
    m_map = map;
    m_sides_swapped = false;

    auto src = [&](H b) { return m_map[(size_t)b]; };
    auto dst = [&](H b) { return avatar.bone(b); };

    // ---- validate the game-side mapping ----
    const H required[] = {H::Hips, H::Head, H::LeftUpperArm, H::LeftLowerArm, H::LeftHand, H::RightUpperArm, H::RightLowerArm,
                          H::RightHand, H::LeftUpperLeg, H::LeftLowerLeg, H::LeftFoot, H::RightUpperLeg, H::RightLowerLeg, H::RightFoot};
    std::string missing;
    for (auto r : required) {
        if (src(r) < 0 || src(r) >= (int)m_skel.size()) {
            if (!missing.empty()) missing += ", ";
            missing += std::string{human_bone_name(r)};
        }
    }
    if (!missing.empty()) {
        error = "Could not find these hunter bones: " + missing + ". Add them to bone_map.json (see hunter_skeleton.txt for names).";
        return false;
    }

    // ---- avatar rest pose (avatar model space) ----
    const size_t n = avatar.nodes.size();
    std::vector<Quat> a_rot(n);
    std::vector<Vec3> a_pos(n);
    std::vector<Vec3> a_scl(n);
    m_order.clear();
    {
        std::function<void(int)> visit = [&](int i) {
            const auto& nd = avatar.nodes[i];
            if (nd.parent >= 0) {
                const int p = nd.parent;
                const Vec3 t{nd.translation.x * a_scl[p].x, nd.translation.y * a_scl[p].y, nd.translation.z * a_scl[p].z};
                a_pos[i] = a_pos[p] + a_rot[p].rotate(t);
                a_rot[i] = normalize(a_rot[p] * nd.rotation);
                a_scl[i] = {a_scl[p].x * nd.scale.x, a_scl[p].y * nd.scale.y, a_scl[p].z * nd.scale.z};
            } else {
                a_pos[i] = nd.translation;
                a_rot[i] = nd.rotation;
                a_scl[i] = nd.scale;
            }
            m_order.push_back(i);
            for (int c : nd.children) visit(c);
        };
        for (int r : avatar.roots) visit(r);
    }

    // ---- facing / handedness ----
    const Vec3 up{0, 1, 0};
    auto avg = [](const Vec3& a, const Vec3& b) { return (a + b) * 0.5f; };

    Vec3 a_fwd = avatar.vrm_version == 0 ? Vec3{0, 0, -1} : Vec3{0, 0, 1};
    if (dst(H::LeftToes) >= 0 && dst(H::RightToes) >= 0) {
        const Vec3 f = horizontal(avg(a_pos[dst(H::LeftToes)], a_pos[dst(H::RightToes)]) - avg(a_pos[dst(H::LeftFoot)], a_pos[dst(H::RightFoot)]));
        if (length(f) > 0.5f) a_fwd = f;
    }
    // Trust the VRM's left/right labels over the toes if they disagree strongly
    {
        const Vec3 a_left = horizontal(a_pos[dst(H::LeftUpperArm)] - a_pos[dst(H::RightUpperArm)]);
        const Vec3 from_names = horizontal(cross(a_left, up));
        if (length(from_names) > 0.5f) a_fwd = from_names;
    }

    auto spos = [&](H b) { return m_skel[src(b)].rest_pos; };

    Vec3 h_left = horizontal(spos(H::LeftUpperArm) - spos(H::RightUpperArm));
    Vec3 h_fwd{0, 0, 1};
    bool have_toes = src(H::LeftToes) >= 0 && src(H::RightToes) >= 0;
    if (have_toes) {
        const Vec3 f = horizontal(avg(spos(H::LeftToes), spos(H::RightToes)) - avg(spos(H::LeftFoot), spos(H::RightFoot)));
        if (length(f) > 0.5f) {
            h_fwd = f;
        } else {
            have_toes = false;
        }
    }
    if (have_toes) {
        // left must be cross(up, forward) in a right-handed, Y-up world
        if (dot(h_left, cross(up, h_fwd)) < 0.0f) {
            swap_sides(m_map);
            m_sides_swapped = true;
            notes.push_back("The hunter's left/right bone names look mirrored; sides were swapped automatically.");
            h_left = -h_left;
        }
    } else {
        const Vec3 f = horizontal(cross(h_left, up));
        if (length(f) > 0.5f) h_fwd = f;
        notes.push_back("No toe bones found on the hunter; facing direction derived from the arms.");
    }

    const Quat align = yaw_between(a_fwd, h_fwd);
    for (size_t i = 0; i < n; ++i) {
        a_rot[i] = normalize(align * a_rot[i]);
        a_pos[i] = align.rotate(a_pos[i]);
    }

    // ---- heights / scale ----
    const float a_ankle_y = (a_pos[dst(H::LeftFoot)].y + a_pos[dst(H::RightFoot)].y) * 0.5f;
    const float h_ankle_y = (spos(H::LeftFoot).y + spos(H::RightFoot).y) * 0.5f;
    const float a_height = a_pos[dst(H::Head)].y - a_ankle_y;
    const float h_height = spos(H::Head).y - h_ankle_y;
    if (a_height <= 1e-4f || h_height <= 1e-4f) {
        error = "Rest pose heights are invalid (avatar " + std::to_string(a_height) + ", hunter " + std::to_string(h_height) + ")";
        return false;
    }
    m_base_scale = h_height / a_height;

    // ---- match the avatar's rest pose to the game's rest pose (limb directions) ----
    std::vector<std::vector<int>> a_children(n);
    for (size_t i = 0; i < n; ++i) {
        if (avatar.nodes[i].parent >= 0) a_children[avatar.nodes[i].parent].push_back((int)i);
    }
    auto rotate_subtree = [&](int node, const Quat& q, const Vec3& pivot) {
        std::function<void(int)> rec = [&](int k) {
            a_rot[k] = normalize(q * a_rot[k]);
            a_pos[k] = pivot + q.rotate(a_pos[k] - pivot);
            for (int c : a_children[k]) rec(c);
        };
        rec(node);
    };

    int matched = 0;
    for (size_t bi = 0; bi < kHumanBoneCount; ++bi) {
        const H b = (H)bi;
        const H c = human_bone_aim_child(b);
        if (c == H::Count) continue;
        if (src(b) < 0 || src(c) < 0 || dst(b) < 0 || dst(c) < 0) continue;
        const Vec3 a_dir = a_pos[dst(c)] - a_pos[dst(b)];
        const Vec3 h_dir = spos(c) - spos(b);
        if (length(a_dir) < 1e-5f || length(h_dir) < 1e-5f) continue;
        const Quat q = from_to(a_dir, h_dir);
        rotate_subtree(dst(b), q, a_pos[dst(b)]);
        ++matched;
    }
    (void)matched;

    // ---- per-node data ----
    m_rest_rot = a_rot;
    m_rest_pos = a_pos;
    m_local_rot.assign(n, Quat{});
    m_local_pos.assign(n, Vec3{});
    for (size_t i = 0; i < n; ++i) {
        const int p = avatar.nodes[i].parent;
        if (p >= 0) {
            const Quat inv = a_rot[p].inverse();
            m_local_rot[i] = normalize(inv * a_rot[i]);
            m_local_pos[i] = inv.rotate(a_pos[i] - a_pos[p]);
        } else {
            m_local_rot[i] = a_rot[i];
            m_local_pos[i] = a_pos[i];
        }
    }

    m_hips_node = dst(H::Hips);
    m_human_of_node.assign(n, -1);
    for (size_t bi = 0; bi < kHumanBoneCount; ++bi) {
        const int node = avatar.human_bones[bi];
        if (node >= 0 && m_map[bi] >= 0) m_human_of_node[node] = (int)bi;
    }

    // nodes that are not below the hips are placed relative to the character root
    m_above_hips.assign(n, true);
    {
        std::function<void(int)> rec = [&](int k) {
            m_above_hips[k] = false;
            for (int c : a_children[k]) rec(c);
        };
        rec(m_hips_node);
    }

    m_src_rest_inv.assign(kHumanBoneCount, Quat{});
    for (size_t bi = 0; bi < kHumanBoneCount; ++bi) {
        if (m_map[bi] >= 0) m_src_rest_inv[bi] = normalize(m_skel[m_map[bi]].rest_rot).inverse();
    }

    // ---- hips height ratio (absolute heights above each model's origin) ----
    const float a_hips_y = a_pos[m_hips_node].y;
    const float h_hips_y = spos(H::Hips).y;
    m_src_hips_height = std::max(h_hips_y, 1e-3f);
    m_hips_ratio = std::max(a_hips_y, 1e-3f) / m_src_hips_height; // multiplied by the scale at runtime

    // ---- chain used to detect the hunter's live height (character creator height slider, object scale) ----
    m_chain_segments.clear();
    const H chain[] = {H::LeftFoot, H::LeftLowerLeg, H::LeftUpperLeg, H::Hips, H::Spine, H::Chest, H::UpperChest, H::Neck, H::Head};
    int prev = -1;
    m_src_chain_rest = 0.0f;
    for (auto b : chain) {
        const int j = src(b);
        if (j < 0) continue;
        if (prev >= 0) {
            m_chain_segments.emplace_back(prev, j);
            m_src_chain_rest += length(m_skel[j].rest_pos - m_skel[prev].rest_pos);
        }
        prev = j;
    }
    if (m_src_chain_rest < 1e-4f) m_src_chain_rest = 1.0f;
    m_live_factor_smoothed = -1.0f;

    m_node_world.assign(n, Mat4{});
    return true;
}

void Retargeter::update(const SourcePose& pose, const RetargetSettings& settings, std::vector<Mat4>& out_palette) {
    const VrmModel& avatar = *m_avatar;
    const size_t n = avatar.nodes.size();

    // live height factor
    float live = 0.0f;
    for (const auto& [a, b] : m_chain_segments) {
        live += length(pose.pos[b] - pose.pos[a]);
    }
    float factor = live > 1e-4f ? live / m_src_chain_rest : 1.0f;
    if (!std::isfinite(factor) || factor < 0.2f || factor > 5.0f) factor = 1.0f;
    if (m_live_factor_smoothed < 0.0f) {
        m_live_factor_smoothed = factor;
    } else {
        m_live_factor_smoothed += (factor - m_live_factor_smoothed) * 0.05f;
    }

    const float s = m_base_scale * m_live_factor_smoothed * settings.user_scale;
    m_last_scale = s;

    // per human bone world deltas
    Quat delta[kHumanBoneCount];
    bool have[kHumanBoneCount];
    for (size_t bi = 0; bi < kHumanBoneCount; ++bi) {
        const int j = m_map[bi];
        have[bi] = j >= 0 && (settings.retarget_fingers || !is_finger((H)bi));
        if (have[bi]) {
            delta[bi] = normalize(pose.rot[j] * m_src_rest_inv[bi]);
        }
    }

    std::vector<Quat> w_rot(n);
    std::vector<Vec3> w_pos(n);

    // hips position: hunter hips relative to the root, scaled by the hips height ratio
    Vec3 hips_pos;
    {
        const int hj = m_map[(size_t)H::Hips];
        const Quat root_inv = normalize(pose.root_rot).inverse();
        Vec3 rel = root_inv.rotate(pose.pos[hj] - pose.root_pos);
        const float k = m_hips_ratio * s / (m_live_factor_smoothed > 1e-4f ? m_live_factor_smoothed : 1.0f) * 1.0f;
        // k maps hunter hips height (live) -> avatar hips height (live):
        // avatar = a_hips_y * s ; hunter = h_hips_y * live  =>  ratio = (a/h) * s / live
        rel = rel * k;
        rel.y += settings.height_offset;
        hips_pos = pose.root_pos + normalize(pose.root_rot).rotate(rel);
    }

    for (int i : m_order) {
        const int p = avatar.nodes[i].parent;
        const int hb = m_human_of_node[i];
        const bool driven = hb >= 0 && have[hb];

        if (i == m_hips_node) {
            w_rot[i] = driven ? normalize(delta[hb] * m_rest_rot[i]) : normalize(pose.root_rot * m_rest_rot[i]);
            w_pos[i] = hips_pos;
        } else if (m_above_hips[i] || p < 0) {
            w_rot[i] = normalize(pose.root_rot * m_rest_rot[i]);
            w_pos[i] = pose.root_pos + pose.root_rot.rotate(m_rest_pos[i] * s);
        } else {
            w_rot[i] = driven ? normalize(delta[hb] * m_rest_rot[i]) : normalize(w_rot[p] * m_local_rot[i]);
            w_pos[i] = w_pos[p] + w_rot[p].rotate(m_local_pos[i] * s);
        }
        m_node_world[i] = Mat4::trs(w_pos[i], w_rot[i], {s, s, s});
    }

    out_palette.resize(avatar.palette.size());
    for (size_t k = 0; k < avatar.palette.size(); ++k) {
        const auto& e = avatar.palette[k];
        out_palette[k] = m_node_world[e.node] * e.inverse_bind;
    }
}

} // namespace vam
