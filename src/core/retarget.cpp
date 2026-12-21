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
    m_align = align;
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

    // ---- hips height ratio ----
    // Measured from the ankles up, not from each model's origin: a skeleton's origin can be anywhere (MH Rise's
    // rest pose has the hips at the origin and the feet below it).
    const float a_hips_y = a_pos[m_hips_node].y - a_ankle_y;
    const float h_hips_y = spos(H::Hips).y - h_ankle_y;
    m_src_hips_height = std::max(h_hips_y, 1e-3f);
    m_hips_ratio = std::max(a_hips_y, 1e-3f) / m_src_hips_height; // multiplied by the scale at runtime
    if (!std::isfinite(m_hips_ratio) || m_hips_ratio < 0.2f || m_hips_ratio > 5.0f) {
        notes.push_back("Leg length ratio looked wrong (" + std::to_string(m_hips_ratio) + "); using the height ratio instead.");
        m_hips_ratio = a_height / h_height;
    }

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
    setup_springs();
    if (!m_sj.empty()) notes.push_back("Physics: " + std::to_string(m_sj.size()) + " spring bones, " + std::to_string(avatar.colliders.size()) + " colliders.");
    return true;
}

void Retargeter::setup_springs() {
    const VrmModel& avatar = *m_avatar;
    const size_t n = avatar.nodes.size();
    m_sj.clear();
    m_sj_of_node.assign(n, -1);
    for (size_t si = 0; si < avatar.springs.size(); ++si) {
        for (const auto& j : avatar.springs[si].joints) {
            if (j.node < 0 || (size_t)j.node >= n || m_sj_of_node[j.node] >= 0) continue;
            if (m_human_of_node[j.node] >= 0 || j.node == m_hips_node || m_above_hips[j.node]) continue; // never fight the animation
            SpringJointRt r;
            r.node = j.node;
            r.spring = (int)si;
            Vec3 tail = j.virtual_tail;
            if (j.tail_node >= 0 && (size_t)j.tail_node < n) {
                tail = m_rest_rot[j.node].inverse().rotate(m_rest_pos[j.tail_node] - m_rest_pos[j.node]);
            }
            r.length = length(tail);
            if (r.length < 1e-5f) continue;
            r.tail_dir = tail * (1.0f / r.length);
            r.stiffness = j.stiffness;
            r.gravity_power = j.gravity_power;
            r.gravity_dir = j.gravity_dir;
            r.drag = std::clamp(j.drag, 0.0f, 1.0f);
            r.hit_radius = std::max(j.hit_radius, 0.0f);
            m_sj_of_node[j.node] = (int)m_sj.size();
            m_sj.push_back(r);
        }
    }
    reset_springs();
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

    // Spring bone step for joint k: returns the joint's world rotation.
    const bool physics = settings.physics && !m_sj.empty();
    const float dt = std::clamp(settings.dt, 1.0f / 500.0f, 1.0f / 15.0f);
    std::vector<Mat4> collider_world; // pass-1 node transforms for colliders
    Vec3 hips_delta{};
    if (physics) {
        if (settings.physics_reset) reset_springs();
        if (m_have_prev_hips) {
            hips_delta = hips_pos - m_prev_hips;
            if (length(hips_delta) > 3.0f || settings.dt > 0.5f) { // teleport, loading screen or long pause
                reset_springs();
                hips_delta = {};
            }
        }
        m_prev_hips = hips_pos;
        m_have_prev_hips = true;
    }
    const float vel_scale = std::clamp(dt / std::max(m_prev_dt, 1e-4f), 0.5f, 2.0f);
    const Quat model_to_world = normalize(normalize(pose.root_rot) * m_align);

    // One spring bone step (UniVRM's verlet scheme, made frame-rate independent). Simulated in world space; the
    // VRM "center" node is not used: the physics_inertia setting decides how much world travel is felt instead.
    auto simulate = [&](SpringJointRt& j, const Vec3& head, const Quat& rest_rot_w) -> Quat {
        const VrmSpring& spring = avatar.springs[j.spring];
        const Vec3 rest_dir = rest_rot_w.rotate(j.tail_dir);
        const float len = j.length * s;

        if (!j.init) {
            j.cur = j.prev = head + rest_dir * len;
            j.init = true;
        } else {
            // only part of the avatar's own travel through the world is felt as inertia
            const Vec3 carry = hips_delta * (1.0f - std::clamp(settings.physics_inertia, 0.0f, 1.0f));
            j.cur = j.cur + carry;
            j.prev = j.prev + carry;
        }

        const float keep = std::pow(1.0f - j.drag, dt * 60.0f);
        const Vec3 gravity = model_to_world.rotate(j.gravity_dir);
        Vec3 next = j.cur + (j.cur - j.prev) * (keep * vel_scale) + rest_dir * (j.stiffness * settings.physics_stiffness * dt * s) +
                    gravity * (j.gravity_power * settings.physics_gravity * dt * s);
        auto constrain = [&](const Vec3& t) {
            const Vec3 d = t - head;
            const float l = length(d);
            return l > 1e-6f ? head + d * (len / l) : head + rest_dir * len;
        };
        next = constrain(next);

        // collisions with the avatar's own colliders (spheres and capsules)
        for (int ci : spring.colliders) {
            const VrmCollider& c = avatar.colliders[ci];
            if (c.node < 0) continue;
            const Mat4& cw = collider_world[c.node];
            const Vec3 a = cw.transform_point(c.offset);
            Vec3 center = a;
            if (c.capsule) {
                const Vec3 ab = cw.transform_point(c.tail) - a;
                const float l2 = dot(ab, ab);
                const float t = l2 > 1e-10f ? std::clamp(dot(next - a, ab) / l2, 0.0f, 1.0f) : 0.0f;
                center = a + ab * t;
            }
            const float r = (c.radius + j.hit_radius) * s;
            const Vec3 d = next - center;
            const float dl = length(d);
            if (dl < r) {
                next = constrain(dl > 1e-6f ? center + d * (r / dl) : center + rest_dir * r);
            }
        }

        if (!std::isfinite(next.x) || !std::isfinite(next.y) || !std::isfinite(next.z)) {
            j.init = false;
            return rest_rot_w;
        }
        j.prev = j.cur;
        j.cur = next;
        return normalize(from_to(rest_dir, normalize(next - head)) * rest_rot_w);
    };

    auto forward_kinematics = [&](bool springs) {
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
                w_pos[i] = w_pos[p] + w_rot[p].rotate(m_local_pos[i] * s);
                const Quat rest = driven ? normalize(delta[hb] * m_rest_rot[i]) : normalize(w_rot[p] * m_local_rot[i]);
                const int sj = springs ? m_sj_of_node[i] : -1;
                w_rot[i] = sj >= 0 ? simulate(m_sj[sj], w_pos[i], rest) : rest;
            }
            m_node_world[i] = Mat4::trs(w_pos[i], w_rot[i], {s, s, s});
        }
    };

    forward_kinematics(false);

    // Arm IK: the avatar keeps its own arm lengths, so its hands would not be where the hunter holds the weapon.
    // Bend elbow and shoulder (two-bone IK, keeping the arm's current bend plane) so the wrist reaches the hunter's
    // wrist. The hands keep the hunter's hand rotation.
    if (settings.hand_ik > 0.0f) {
        auto node_of = [&](H b) {
            for (size_t i = 0; i < n; ++i)
                if (m_human_of_node[i] == (int)b) return (int)i;
            return -1;
        };
        bool changed = false;
        for (int side = 0; side < 2; ++side) {
            const H bu = side ? H::RightUpperArm : H::LeftUpperArm;
            const H bl = side ? H::RightLowerArm : H::LeftLowerArm;
            const H bh = side ? H::RightHand : H::LeftHand;
            const int nu = node_of(bu), nl = node_of(bl), nh = node_of(bh);
            const int jh = m_map[(size_t)bh];
            if (nu < 0 || nl < 0 || nh < 0 || jh < 0 || !have[(size_t)bu] || !have[(size_t)bl]) continue;
            const Vec3 S = w_pos[nu], E = w_pos[nl], W = w_pos[nh];
            const Vec3 T = W + (pose.pos[jh] - W) * std::clamp(settings.hand_ik, 0.0f, 1.0f);
            const float a = length(E - S), b = length(W - E);
            if (a < 1e-4f || b < 1e-4f) continue;
            const float d = std::clamp(length(T - S), std::fabs(a - b) + 1e-3f, (a + b) * 0.999f);
            // 1) elbow: set the interior angle for the target distance
            const Vec3 u = S - E, v = W - E;
            Vec3 axis = cross(u, v);
            if (length(axis) < 1e-6f) axis = cross(u, w_rot[nl].rotate({0, 0, 1}));
            if (length(axis) < 1e-6f) continue;
            axis = normalize(axis);
            const float cur = std::acos(std::clamp(dot(normalize(u), normalize(v)), -1.0f, 1.0f));
            const float want = std::acos(std::clamp((a * a + b * b - d * d) / (2.0f * a * b), -1.0f, 1.0f));
            const Quat q1 = Quat::axis_angle(axis, want - cur);
            const Vec3 W1 = E + q1.rotate(v);
            // 2) shoulder: swing the arm so the wrist points at the target
            const Vec3 from = W1 - S, to = T - S;
            if (length(from) < 1e-5f || length(to) < 1e-5f) continue;
            const Quat q2 = from_to(normalize(from), normalize(to));
            const Quat ru = normalize(q2 * w_rot[nu]);
            const Quat rl = normalize(q2 * q1 * w_rot[nl]);
            if (!std::isfinite(ru.w) || !std::isfinite(rl.w)) continue;
            delta[(size_t)bu] = normalize(ru * m_rest_rot[nu].inverse());
            delta[(size_t)bl] = normalize(rl * m_rest_rot[nl].inverse());
            changed = true;
        }
        if (changed) forward_kinematics(false);
    }

    if (physics) {
        collider_world = m_node_world;
        forward_kinematics(true);
        m_prev_dt = dt;
    } else {
        reset_springs();
    }

    out_palette.resize(avatar.palette.size());
    for (size_t k = 0; k < avatar.palette.size(); ++k) {
        const auto& e = avatar.palette[k];
        out_palette[k] = m_node_world[e.node] * e.inverse_bind;
    }
}

} // namespace vam
