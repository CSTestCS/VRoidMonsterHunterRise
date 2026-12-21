// Host-side tests for the VRM loader, skeleton auto-mapping and retargeting.
// Build: see tests/build_and_run.sh (Linux). Usage: core_test <avatar.vrm> [out_prefix]
#include <cstdio>
#include <cmath>
#include <unordered_map>
#include <fstream>
#include <map>
#include <string>
#include <vector>

#include "../src/core/retarget.hpp"
#include "../src/core/materials.hpp"
#include "../src/core/skeleton_map.hpp"
#include "../src/core/vrm.hpp"
#include "fake_skeleton.hpp"

using namespace vam;

static int g_fail = 0;
#define CHECK(cond, ...)                                  \
    do {                                                  \
        if (!(cond)) {                                    \
            std::printf("  FAIL: " __VA_ARGS__);          \
            std::printf("\n");                            \
            ++g_fail;                                     \
        }                                                 \
    } while (0)

static float angle_deg(const Vec3& a, const Vec3& b) {
    const float d = std::clamp(dot(normalize(a), normalize(b)), -1.0f, 1.0f);
    return std::acos(d) * 57.29578f;
}

// Skin all vertices on the CPU (same math as the GPU shader).
static std::vector<Vec3> skin(const VrmModel& m, const std::vector<Mat4>& pal) {
    std::vector<Vec3> out;
    for (const auto& prim : m.primitives) {
        for (const auto& v : prim.vertices) {
            Vec3 acc{};
            for (int k = 0; k < 4; ++k) {
                if (v.weights[k] <= 0) continue;
                acc += pal[v.joints[k]].transform_point({v.pos[0], v.pos[1], v.pos[2]}) * v.weights[k];
            }
            out.push_back(acc);
        }
    }
    return out;
}

// Tiny z-buffered rasterizer writing a PPM, front view (looking down -Z at a character facing +Z).
static void render_ppm(const VrmModel& m, const std::vector<Mat4>& pal, const std::string& path, const Quat& view_rot, const Vec3& origin) {
    const int W = 400, Hh = 600;
    std::vector<float> zb(W * Hh, -1e9f);
    std::vector<unsigned char> img(W * Hh * 3, 30);
    const auto pos = skin(m, pal);
    const Quat inv = view_rot.inverse();
    auto proj = [&](const Vec3& p, float& x, float& y, float& z) {
        const Vec3 q = inv.rotate(p - origin);
        x = W * 0.5f + q.x * 280.0f;
        y = Hh - 20 - q.y * 280.0f;
        z = q.z;
    };
    size_t base = 0;
    for (const auto& prim : m.primitives) {
        Vec3 col{0.8f, 0.8f, 0.8f};
        if (prim.material >= 0) {
            const auto& mat = m.materials[prim.material];
            col = {std::pow(mat.base_color[0], 0.45f), std::pow(mat.base_color[1], 0.45f), std::pow(mat.base_color[2], 0.45f)};
            if (mat.base_texture >= 0) {
                const auto& im = m.images[mat.base_texture];
                // average texture color as a cheap stand-in
                double r = 0, g = 0, b = 0;
                const size_t npx = (size_t)im.width * im.height;
                for (size_t i = 0; i < npx; i += 97) { r += im.rgba[i * 4]; g += im.rgba[i * 4 + 1]; b += im.rgba[i * 4 + 2]; }
                const double cnt = (double)(npx / 97 + 1) * 255.0;
                col = {col.x * (float)(r / cnt), col.y * (float)(g / cnt), col.z * (float)(b / cnt)};
            }
        }
        for (size_t t = 0; t + 2 < prim.indices.size(); t += 3) {
            const Vec3 a = pos[base + prim.indices[t]], b = pos[base + prim.indices[t + 1]], c = pos[base + prim.indices[t + 2]];
            float ax, ay, az, bx, by, bz, cx, cy, cz;
            proj(a, ax, ay, az); proj(b, bx, by, bz); proj(c, cx, cy, cz);
            const Vec3 nrm = normalize(cross(inv.rotate(b - a), inv.rotate(c - a)));
            const float shade = 0.35f + 0.65f * std::fabs(nrm.z);
            const int minx = std::max(0, (int)std::floor(std::min({ax, bx, cx})));
            const int maxx = std::min(W - 1, (int)std::ceil(std::max({ax, bx, cx})));
            const int miny = std::max(0, (int)std::floor(std::min({ay, by, cy})));
            const int maxy = std::min(Hh - 1, (int)std::ceil(std::max({ay, by, cy})));
            const float area = (bx - ax) * (cy - ay) - (by - ay) * (cx - ax);
            if (std::fabs(area) < 1e-6f) continue;
            for (int y = miny; y <= maxy; ++y) {
                for (int x = minx; x <= maxx; ++x) {
                    const float px = x + 0.5f, py = y + 0.5f;
                    float w0 = ((bx - px) * (cy - py) - (by - py) * (cx - px)) / area;
                    float w1 = ((cx - px) * (ay - py) - (cy - py) * (ax - px)) / area;
                    float w2 = 1 - w0 - w1;
                    if (w0 < 0 || w1 < 0 || w2 < 0) continue;
                    const float z = w0 * az + w1 * bz + w2 * cz;
                    if (z <= zb[y * W + x]) continue;
                    zb[y * W + x] = z;
                    img[(y * W + x) * 3 + 0] = (unsigned char)std::min(255.0f, col.x * shade * 255);
                    img[(y * W + x) * 3 + 1] = (unsigned char)std::min(255.0f, col.y * shade * 255);
                    img[(y * W + x) * 3 + 2] = (unsigned char)std::min(255.0f, col.z * shade * 255);
                }
            }
        }
        base += prim.vertices.size();
    }
    std::ofstream f(path, std::ios::binary);
    f << "P6\n" << W << " " << Hh << "\n255\n";
    f.write((const char*)img.data(), (std::streamsize)img.size());
}

int main(int argc, char** argv) {
    if (argc < 2) {
        std::printf("usage: core_test <avatar.vrm> [out_prefix]\n");
        return 2;
    }
    const std::string out_prefix = argc >= 3 ? argv[2] : "";

    std::printf("== load %s\n", argv[1]);
    VrmModel m;
    try {
        m = load_vrm_file(argv[1]);
    } catch (const std::exception& e) {
        std::printf("  FAIL: load: %s\n", e.what());
        return 1;
    }
    size_t verts = 0, tris = 0;
    for (const auto& p : m.primitives) { verts += p.vertices.size(); tris += p.indices.size() / 3; }
    std::printf("  VRM %d.x '%s' nodes=%zu prims=%zu verts=%zu tris=%zu mats=%zu images=%zu palette=%zu\n", m.vrm_version,
                m.title.c_str(), m.nodes.size(), m.primitives.size(), verts, tris, m.materials.size(), m.images.size(), m.palette.size());
    int mtoon = 0, blend = 0, mask = 0;
    for (const auto& mat : m.materials) {
        mtoon += mat.mtoon; blend += mat.alpha_mode == AlphaMode::Blend; mask += mat.alpha_mode == AlphaMode::Mask;
    }
    std::printf("  materials: mtoon=%d mask=%d blend=%d\n", mtoon, mask, blend);
    CHECK(verts > 1000, "too few vertices");

    // ---- auto mapping ----
    std::printf("== auto map fake hunter skeleton\n");
    FakeSkeleton fk;
    HumanMap map = auto_map_skeleton(fk.joints);
    const std::map<HumanBone, std::string> expect = {
        {HumanBone::Hips, "Hip"}, {HumanBone::Spine, "Waist"}, {HumanBone::Neck, "Neck_0"}, {HumanBone::Head, "Head"},
        {HumanBone::LeftShoulder, "L_Shoulder"}, {HumanBone::LeftUpperArm, "L_UpperArm"}, {HumanBone::LeftLowerArm, "L_Forearm"},
        {HumanBone::LeftHand, "L_Hand"}, {HumanBone::RightUpperArm, "R_UpperArm"}, {HumanBone::RightLowerArm, "R_Forearm"},
        {HumanBone::RightHand, "R_Hand"}, {HumanBone::LeftUpperLeg, "L_Thigh"}, {HumanBone::LeftLowerLeg, "L_Knee"},
        {HumanBone::LeftFoot, "L_Foot"}, {HumanBone::LeftToes, "L_Toe"}, {HumanBone::RightUpperLeg, "R_Thigh"},
        {HumanBone::RightLowerLeg, "R_Knee"}, {HumanBone::RightFoot, "R_Foot"}, {HumanBone::LeftIndexProximal, "L_Index1"},
        {HumanBone::LeftIndexDistal, "L_Index3"}, {HumanBone::RightThumbIntermediate, "R_Thumb2"},
    };
    for (const auto& [b, name] : expect) {
        const int j = map[(size_t)b];
        const std::string got = j >= 0 ? fk.joints[j].name : "<none>";
        CHECK(got == name, "%s -> %s (expected %s)", std::string{human_bone_name(b)}.c_str(), got.c_str(), name.c_str());
    }
    for (size_t b = 0; b < kHumanBoneCount; ++b) {
        if (map[b] >= 0) std::printf("  %-24s %s\n", std::string{kHumanBoneNames[b]}.c_str(), fk.joints[map[b]].name.c_str());
    }

    // ---- retarget ----
    std::printf("== retarget\n");
    Retargeter rt;
    std::string err;
    std::vector<std::string> notes;
    if (!rt.setup(m, fk.joints, map, err, notes)) {
        std::printf("  FAIL: setup: %s\n", err.c_str());
        return 1;
    }
    for (auto& n : notes) std::printf("  note: %s\n", n.c_str());
    std::printf("  base scale %.3f\n", rt.base_scale());

    RetargetSettings settings;
    settings.hand_ik = 0.0f; // the direction checks below compare plain pose transfer; arm IK is tested separately
    const Vec3 root_pos{10, 2, -5};
    const Quat root_rot = Quat::axis_angle({0, 1, 0}, 0.6f);
    std::vector<Mat4> pal;

    // warm up the live height smoothing
    auto pose = fk.rest_pose(root_pos, root_rot);
    for (int i = 0; i < 200; ++i) rt.update(pose, settings, pal);

    auto node_pos = [&](HumanBone b) { return rt.node_world()[m.bone(b)].get_translation(); };
    auto src_pos = [&](const SourcePose& p, const char* name) { return p.pos[fk.idx.at(name)]; };

    // Height: avatar ankle-to-head == hunter ankle-to-head
    const float a_h = node_pos(HumanBone::Head).y - (node_pos(HumanBone::LeftFoot).y + node_pos(HumanBone::RightFoot).y) * 0.5f;
    const float h_h = src_pos(pose, "Head").y - (src_pos(pose, "L_Foot").y + src_pos(pose, "R_Foot").y) * 0.5f;
    std::printf("  ankle->head avatar %.3f hunter %.3f\n", a_h, h_h);
    CHECK(std::fabs(a_h - h_h) < 0.01f, "height mismatch");

    // Feet: avatar ankle height above the root similar to the avatar's own (scaled) ankle height
    const float foot_y = node_pos(HumanBone::LeftFoot).y - root_pos.y;
    std::printf("  avatar ankle height above ground %.3f\n", foot_y);
    CHECK(foot_y > 0.0f && foot_y < 0.2f, "feet not on the ground");

    // Facing: avatar toes in front of the feet in the hunter's facing direction
    const Vec3 fwd = root_rot.rotate({0, 0, 1});
    if (m.bone(HumanBone::LeftToes) >= 0) {
        const Vec3 d = node_pos(HumanBone::LeftToes) - node_pos(HumanBone::LeftFoot);
        CHECK(dot(d, fwd) > 0, "avatar faces the wrong way");
    }
    // Left side: avatar left hand on the hunter's left
    {
        const Vec3 d = node_pos(HumanBone::LeftHand) - node_pos(HumanBone::RightHand);
        CHECK(dot(d, root_rot.rotate({1, 0, 0})) > 0, "left/right mirrored");
    }
    // A-pose matched: avatar upper arm direction == hunter upper arm direction
    {
        const Vec3 a = node_pos(HumanBone::LeftLowerArm) - node_pos(HumanBone::LeftUpperArm);
        const Vec3 h = src_pos(pose, "L_Forearm") - src_pos(pose, "L_UpperArm");
        std::printf("  rest arm angle diff %.2f deg\n", angle_deg(a, h));
        CHECK(angle_deg(a, h) < 1.0f, "rest arm direction mismatch");
    }
    if (!out_prefix.empty()) render_ppm(m, pal, out_prefix + "_rest.ppm", root_rot, root_pos);

    // Pose: raise the left arm, bend the right elbow, kick the left leg, turn the head
    auto posed = fk.rest_pose(root_pos, root_rot);
    fk.rotate_subtree(posed, fk.idx["L_UpperArm"], root_rot * Quat::axis_angle({0, 0, 1}, 1.3f) * root_rot.inverse());
    fk.rotate_subtree(posed, fk.idx["R_Forearm"], root_rot * Quat::axis_angle({1, 0, 0}, -1.4f) * root_rot.inverse());
    fk.rotate_subtree(posed, fk.idx["L_Thigh"], root_rot * Quat::axis_angle({1, 0, 0}, -1.0f) * root_rot.inverse());
    fk.rotate_subtree(posed, fk.idx["Head"], root_rot * Quat::axis_angle({0, 1, 0}, 0.8f) * root_rot.inverse());
    rt.update(posed, settings, pal);

    struct Seg { HumanBone a, b; const char* ha; const char* hb; };
    const Seg segs[] = {
        {HumanBone::LeftUpperArm, HumanBone::LeftLowerArm, "L_UpperArm", "L_Forearm"},
        {HumanBone::LeftLowerArm, HumanBone::LeftHand, "L_Forearm", "L_Hand"},
        {HumanBone::RightLowerArm, HumanBone::RightHand, "R_Forearm", "R_Hand"},
        {HumanBone::LeftUpperLeg, HumanBone::LeftLowerLeg, "L_Thigh", "L_Knee"},
        {HumanBone::LeftLowerLeg, HumanBone::LeftFoot, "L_Knee", "L_Foot"},
        {HumanBone::RightUpperLeg, HumanBone::RightLowerLeg, "R_Thigh", "R_Knee"},
    };
    for (const auto& s : segs) {
        const Vec3 a = node_pos(s.b) - node_pos(s.a);
        const Vec3 h = src_pos(posed, s.hb) - src_pos(posed, s.ha);
        const float d = angle_deg(a, h);
        std::printf("  posed %-14s->%-14s diff %.2f deg\n", s.ha, s.hb, d);
        CHECK(d < 1.0f, "posed direction mismatch %s", s.ha);
    }
    // proportions kept: avatar segment lengths unchanged by posing (scaled rest lengths)
    {
        const float l_rest = rt.base_scale();
        (void)l_rest;
        Retargeter tmp = rt;
        std::vector<Mat4> pal2;
        tmp.update(pose, settings, pal2);
        const float len_rest = length(tmp.node_world()[m.bone(HumanBone::LeftHand)].get_translation() -
                                      tmp.node_world()[m.bone(HumanBone::LeftLowerArm)].get_translation());
        const float len_posed = length(node_pos(HumanBone::LeftHand) - node_pos(HumanBone::LeftLowerArm));
        CHECK(std::fabs(len_rest - len_posed) < 1e-3f, "bone length changed with pose");
    }
    // head turn transferred: avatar head forward rotates with the hunter's
    {
        const Quat a_head = normalize(Quat{});
        (void)a_head;
    }
    if (!out_prefix.empty()) render_ppm(m, pal, out_prefix + "_posed.ppm", root_rot, root_pos);

    // Arm IK: with hand_ik the avatar's wrists reach the hunter's wrists (weapon grip); hand rotation unchanged
    {
        Retargeter ik = rt;
        RetargetSettings si = settings;
        si.hand_ik = 1.0f;
        std::vector<Mat4> pi;
        ik.update(posed, si, pi);
        for (int side = 0; side < 2; ++side) {
            const HumanBone hb = side ? HumanBone::RightHand : HumanBone::LeftHand;
            const HumanBone ub = side ? HumanBone::RightUpperArm : HumanBone::LeftUpperArm;
            const Vec3 target = src_pos(posed, side ? "R_Hand" : "L_Hand");
            const Vec3 wrist = ik.node_world()[m.bone(hb)].get_translation();
            const Vec3 shoulder = ik.node_world()[m.bone(ub)].get_translation();
            const float reach = length(ik.node_world()[m.bone(side ? HumanBone::RightLowerArm : HumanBone::LeftLowerArm)].get_translation() - shoulder) +
                                length(wrist - ik.node_world()[m.bone(side ? HumanBone::RightLowerArm : HumanBone::LeftLowerArm)].get_translation());
            const float err_ik = length(wrist - target);
            const float err_fk = length(node_pos(hb) - target);
            std::printf("  arm IK %s: wrist %.1f cm from the hunter's (without IK %.1f cm)\n", side ? "right" : "left", err_ik * 100, err_fk * 100);
            if (length(target - shoulder) < reach * 0.98f) CHECK(err_ik < 0.01f, "arm IK misses the hunter's wrist");
            // hand orientation is the hunter's either way
            const Vec3 hx_ik = normalize(ik.node_world()[m.bone(hb)].transform_dir({1, 0, 0}));
            const Vec3 hx_fk = normalize(rt.node_world()[m.bone(hb)].transform_dir({1, 0, 0}));
            CHECK(angle_deg(hx_ik, hx_fk) < 0.5f, "arm IK changed the hand rotation");
            // bone lengths kept
            const float l_ik = length(wrist - ik.node_world()[m.bone(side ? HumanBone::RightLowerArm : HumanBone::LeftLowerArm)].get_translation());
            const float l_fk = length(node_pos(hb) - node_pos(side ? HumanBone::RightLowerArm : HumanBone::LeftLowerArm));
            CHECK(std::fabs(l_ik - l_fk) < 1e-3f, "arm IK stretched the forearm");
        }
    }

    // Height slider: hunter scaled 1.1 -> avatar becomes 1.1x taller
    {
        Retargeter tmp = rt;
        auto big = fk.rest_pose(root_pos, root_rot, 1.1f);
        std::vector<Mat4> pal3;
        for (int i = 0; i < 400; ++i) tmp.update(big, settings, pal3);
        std::printf("  scale for 1.1x hunter: %.3f (base %.3f)\n", tmp.last_scale(), tmp.base_scale());
        CHECK(std::fabs(tmp.last_scale() / tmp.base_scale() - 1.1f) < 0.01f, "live height not followed");
    }

    // Mirrored hunter naming: swap the L_/R_ labels and expect automatic correction
    {
        FakeSkeleton mir = fk;
        for (auto& j : mir.joints) {
            if (j.name.rfind("L_", 0) == 0) j.name[0] = 'R';
            else if (j.name.rfind("R_", 0) == 0) j.name[0] = 'L';
        }
        HumanMap mm = auto_map_skeleton(mir.joints);
        Retargeter r2;
        std::vector<std::string> n2;
        CHECK(r2.setup(m, mir.joints, mm, err, n2), "mirrored setup failed: %s", err.c_str());
        CHECK(r2.sides_swapped(), "mirrored names not detected");
    }

    // Unrecognizable joint names: the shape-based mapping must find the same body parts
    {
        FakeSkeleton anon = fk;
        for (size_t i = 0; i < anon.joints.size(); ++i) anon.joints[i].name = "bone_" + std::to_string(1000 + (i * 7919) % 997);
        std::string method;
        const HumanMap gm = auto_map_skeleton(anon.joints, &method);
        std::printf("  anonymous skeleton mapped by: %s\n", method.c_str());
        CHECK(method == "shape", "shape-based mapping not used for unnamed bones");
        const std::pair<HumanBone, const char*> expect[] = {
            {HumanBone::Hips, "Hip"},           {HumanBone::Head, "Head"},           {HumanBone::Neck, "Neck_0"},
            {HumanBone::LeftUpperLeg, "L_Thigh"}, {HumanBone::LeftLowerLeg, "L_Knee"}, {HumanBone::LeftFoot, "L_Foot"},
            {HumanBone::LeftToes, "L_Toe"},     {HumanBone::RightUpperLeg, "R_Thigh"}, {HumanBone::RightLowerLeg, "R_Knee"},
            {HumanBone::RightFoot, "R_Foot"},   {HumanBone::LeftShoulder, "L_Shoulder"}, {HumanBone::LeftUpperArm, "L_UpperArm"},
            {HumanBone::LeftLowerArm, "L_Forearm"}, {HumanBone::LeftHand, "L_Hand"}, {HumanBone::RightUpperArm, "R_UpperArm"},
            {HumanBone::RightLowerArm, "R_Forearm"}, {HumanBone::RightHand, "R_Hand"}};
        for (const auto& [b, name] : expect) {
            const int got = gm[(size_t)b];
            CHECK(got == fk.idx.at(name), "shape mapping: %s -> %s, expected %s", std::string{human_bone_name(b)}.c_str(),
                  got >= 0 ? fk.joints[got].name.c_str() : "(none)", name);
        }
        // and it retargets correctly
        Retargeter ra;
        std::vector<std::string> na;
        CHECK(ra.setup(m, anon.joints, gm, err, na), "anonymous setup failed: %s", err.c_str());
        auto posed2 = fk.rest_pose(root_pos, root_rot);
        fk.rotate_subtree(posed2, fk.idx["L_UpperArm"], Quat::axis_angle({0, 0, 1}, 1.2f));
        fk.rotate_subtree(posed2, fk.idx["R_Thigh"], Quat::axis_angle({1, 0, 0}, -0.8f));
        std::vector<Mat4> pa;
        for (int i = 0; i < 50; ++i) ra.update(posed2, settings, pa);
        auto apos = [&](HumanBone b) { return ra.node_world()[m.bone(b)].get_translation(); };
        const float d1 = angle_deg(apos(HumanBone::LeftLowerArm) - apos(HumanBone::LeftUpperArm),
                                   posed2.pos[fk.idx["L_Forearm"]] - posed2.pos[fk.idx["L_UpperArm"]]);
        const float d2 = angle_deg(apos(HumanBone::RightLowerLeg) - apos(HumanBone::RightUpperLeg),
                                   posed2.pos[fk.idx["R_Knee"]] - posed2.pos[fk.idx["R_Thigh"]]);
        std::printf("  anonymous skeleton posed limb diffs: arm %.2f deg, leg %.2f deg\n", d1, d2);
        CHECK(d1 < 1.0f && d2 < 1.0f, "anonymous skeleton retargets wrong");
        // same, facing along X
        FakeSkeleton turned = anon;
        for (auto& j : turned.joints) j.rest_pos = {-j.rest_pos.z, j.rest_pos.y, j.rest_pos.x};
        std::string m2;
        const HumanMap tm = auto_map_skeleton(turned.joints, &m2);
        CHECK(m2 == "shape" && tm[(size_t)HumanBone::LeftLowerArm] >= 0 && tm[(size_t)HumanBone::RightLowerLeg] >= 0,
              "shape mapping fails for a skeleton facing along X (%s)", m2.c_str());
        std::string why;
        CHECK(mapping_plausible(auto_map_skeleton(fk.joints), fk.joints, &why), "named mapping implausible: %s", why.c_str());
    }

    // Monster Hunter Rise hunter skeleton names (Root > Cog > Waist_00 ..., L_Arm_00..03, L_Leg_00..03, IK targets on the root)
    {
        std::vector<SkeletonJoint> J;
        std::unordered_map<std::string, int> ix;
        auto add = [&](const std::string& name, const std::string& parent, Vec3 p) {
            SkeletonJoint j;
            j.name = name;
            j.parent = parent.empty() ? -1 : ix.at(parent);
            j.rest_pos = p;
            ix[name] = (int)J.size();
            J.push_back(j);
        };
        add("Root", "", {0, 0, 0});
        add("Cog", "Root", {0, 1.05f, 0});
        add("Waist_00", "Cog", {0, 1.05f, 0});
        add("Spine_00", "Waist_00", {0, 1.05f, 0});
        add("Spine_01", "Spine_00", {0, 1.2f, 0});
        add("Neck_00", "Spine_01", {0, 1.43f, -0.05f});
        add("Neck_00_S", "Neck_00", {0, 1.43f, -0.05f});
        add("Head_00", "Neck_00", {0, 1.55f, -0.02f});
        for (int side = 0; side < 2; ++side) {
            const std::string s = side ? "R_" : "L_";
            const float x = side ? -1.0f : 1.0f;
            add(s + "Arm_00", "Spine_01", {0.04f * x, 1.4f, -0.02f});
            add(s + "Arm_01", s + "Arm_00", {0.185f * x, 1.42f, -0.02f});
            add(s + "Arm_01_T", s + "Arm_01", {0.184f * x, 1.42f, -0.02f});
            add(s + "Arm_02", s + "Arm_01", {0.46f * x, 1.42f, -0.02f});
            add(s + "Arm_02_T", s + "Arm_02", {0.65f * x, 1.42f, -0.02f});
            add(s + "Arm_03", s + "Arm_02", {0.72f * x, 1.42f, -0.02f});
            add(s + "Weapon_00", s + "Arm_03", {0.72f * x, 1.42f, -0.02f});
            for (int f = 0; f < 15; ++f) {
                char nm[32];
                std::snprintf(nm, sizeof nm, "%sFinger_%02d", s.c_str(), f);
                add(nm, f % 3 == 0 ? s + "Arm_03" : J.back().name, {(0.75f + 0.03f * (f % 3)) * x, 1.42f, 0.02f * (f / 3) - 0.04f});
            }
            add(s + "Leg_00", "Waist_00", {0.1f * x, 0.86f, 0});
            add(s + "Leg_00_W", "Waist_00", {0.1f * x, 0.86f, 0});
            add(s + "Leg_01", s + "Leg_00", {0.1f * x, 0.46f, 0});
            add(s + "Leg_02", s + "Leg_01", {0.1f * x, 0.1f, 0});
            add(s + "Leg_03", s + "Leg_02", {0.1f * x, 0.0f, 0.11f});
            add(s + "Foot_IK", "Root", {0.02f * x, 0, 0});
        }
        add("LookAt", "Root", {0, 0, 0});
        add("PL_Cam", "Root", {0, 0, 0});
        std::string method;
        const HumanMap mh = auto_map_skeleton(J, &method);
        std::printf("  MH Rise skeleton mapped by: %s\n", method.c_str());
        CHECK(method == "Monster Hunter Rise bone names", "MH Rise names not recognised (%s)", method.c_str());
        const std::pair<HumanBone, const char*> expect[] = {
            {HumanBone::Hips, "Waist_00"},       {HumanBone::Spine, "Spine_00"},      {HumanBone::Chest, "Spine_01"},
            {HumanBone::Neck, "Neck_00"},        {HumanBone::Head, "Head_00"},        {HumanBone::LeftShoulder, "L_Arm_00"},
            {HumanBone::LeftUpperArm, "L_Arm_01"}, {HumanBone::LeftLowerArm, "L_Arm_02"}, {HumanBone::LeftHand, "L_Arm_03"},
            {HumanBone::RightHand, "R_Arm_03"},  {HumanBone::LeftUpperLeg, "L_Leg_00"}, {HumanBone::LeftLowerLeg, "L_Leg_01"},
            {HumanBone::LeftFoot, "L_Leg_02"},   {HumanBone::RightToes, "R_Leg_03"},  {HumanBone::LeftRingProximal, "L_Finger_10"},
            {HumanBone::RightRingProximal, "R_Finger_09"}, {HumanBone::RightLittleDistal, "R_Finger_14"}};
        for (const auto& [b, name] : expect) {
            const int got = mh[(size_t)b];
            CHECK(got == ix.at(name), "MH Rise mapping: %s -> %s, expected %s", std::string{human_bone_name(b)}.c_str(),
                  got >= 0 ? J[got].name.c_str() : "(none)", name);
        }
        Retargeter rm;
        std::vector<std::string> nm;
        CHECK(rm.setup(m, J, mh, err, nm), "MH Rise setup failed: %s", err.c_str());
        CHECK(!rm.sides_swapped(), "MH Rise sides wrongly swapped");
        // MH Rise's rest pose has the hips at the model origin and the feet ~1 m below it: the avatar must still
        // stand where the hunter stands (this once put the avatar's hips 1 km up).
        {
            auto origin_hips = J;
            const float hy = J[ix.at("Waist_00")].rest_pos.y;
            for (auto& j : origin_hips) j.rest_pos.y -= hy;
            Retargeter ro;
            std::vector<std::string> no;
            CHECK(ro.setup(m, origin_hips, mh, err, no), "MH Rise (hips at origin) setup failed: %s", err.c_str());
            SourcePose sp;
            sp.root_pos = {-1498.9f, -0.25f, -1491.4f};
            sp.root_rot = Quat::axis_angle({0, 1, 0}, 0.8f);
            for (const auto& j : J) {
                sp.pos.push_back(sp.root_pos + sp.root_rot.rotate(j.rest_pos));
                sp.rot.push_back(sp.root_rot);
            }
            std::vector<Mat4> pal;
            for (int i = 0; i < 30; ++i) ro.update(sp, settings, pal);
            const Vec3 ah = ro.node_world()[m.bone(HumanBone::Hips)].get_translation();
            const Vec3 hh = sp.pos[ix.at("Waist_00")];
            const Vec3 af = ro.node_world()[m.bone(HumanBone::LeftFoot)].get_translation();
            std::printf("  MH Rise hips-at-origin: hunter hips y %.2f, avatar hips y %.2f, avatar foot y %.2f (ground %.2f)\n", hh.y, ah.y,
                        af.y, sp.root_pos.y);
            CHECK(std::fabs(ah.y - hh.y) < 0.25f && length(Vec3{ah.x - hh.x, 0, ah.z - hh.z}) < 0.1f, "avatar hips not at the hunter's hips");
            CHECK(af.y > sp.root_pos.y - 0.05f && af.y < sp.root_pos.y + 0.3f, "avatar feet not on the ground");
        }
        // with the names hidden, the shape fallback must not take the root IK targets for feet
        auto anon = J;
        for (size_t i = 0; i < anon.size(); ++i) anon[i].name = "j" + std::to_string(i);
        std::string m3;
        const HumanMap am = auto_map_skeleton(anon, &m3);
        CHECK(m3 == "shape" && am[(size_t)HumanBone::LeftFoot] == ix.at("L_Leg_02") && am[(size_t)HumanBone::RightUpperLeg] == ix.at("R_Leg_00"),
              "shape mapping of the MH Rise skeleton wrong (%s, left foot %d)", m3.c_str(), am[(size_t)HumanBone::LeftFoot]);
    }

    // ---- spring bone physics ----
    if (!m.springs.empty()) {
        std::printf("  springs: %zu chains, %zu simulated joints, %zu colliders\n", m.springs.size(), rt.spring_joint_count(), m.colliders.size());
        CHECK(rt.spring_joint_count() > 0, "no spring joints set up");

        // tails = child nodes of simulated joints
        std::vector<std::pair<int, int>> bones; // (spring index, tail node)
        for (size_t si = 0; si < m.springs.size(); ++si)
            for (const auto& j : m.springs[si].joints)
                if (j.tail_node >= 0) bones.emplace_back((int)si, j.tail_node);
        auto tails = [&](Retargeter& r) {
            std::vector<Vec3> t;
            for (auto& [si, node] : bones) t.push_back(r.node_world()[node].get_translation());
            return t;
        };

        RetargetSettings ps = settings;
        ps.physics = true;
        ps.dt = 1.0f / 60.0f;
        Retargeter r = rt;
        auto rest = fk.rest_pose(root_pos, root_rot);
        std::vector<Mat4> pp;
        for (int i = 0; i < 600; ++i) r.update(rest, ps, pp);
        bool finite = true;
        for (const auto& mm : pp)
            for (float v : mm.m) finite = finite && std::isfinite(v);
        CHECK(finite, "physics produced NaN/inf");

        // settled: no jitter
        const auto t0 = tails(r);
        r.update(rest, ps, pp);
        const auto t1 = tails(r);
        float jitter = 0;
        for (size_t i = 0; i < t0.size(); ++i) jitter = std::max(jitter, length(t1[i] - t0[i]));
        std::printf("  settled spring jitter %.2f mm\n", jitter * 1000);
        CHECK(jitter < 0.002f, "springs do not settle");

        // colliders keep tails out (5 mm tolerance)
        int inside = 0, tested = 0;
        const float sc = r.last_scale();
        for (size_t bi = 0; bi < bones.size(); ++bi) {
            const auto& spring = m.springs[bones[bi].first];
            for (int ci : spring.colliders) {
                const auto& c = m.colliders[ci];
                if (c.node < 0 || c.capsule) continue;
                const Vec3 cp = r.node_world()[c.node].transform_point(c.offset);
                float hit = 0;
                for (const auto& j : spring.joints) if (j.tail_node == m.nodes[bones[bi].second].parent || j.node == m.nodes[bones[bi].second].parent) hit = j.hit_radius;
                ++tested;
                if (length(t1[bi] - cp) < (c.radius + hit) * sc - 0.005f) ++inside;
            }
        }
        std::printf("  spring tails inside colliders: %d of %d tests\n", inside, tested);
        CHECK(inside == 0, "spring bones penetrate colliders");

        // inertia: running sideways makes the tips trail behind, scaled by physics_inertia
        auto trail = [&](float inertia) {
            Retargeter rr = r;
            RetargetSettings s2 = ps;
            s2.physics_inertia = inertia;
            const Vec3 side = root_rot.rotate({1, 0, 0});
            for (int i = 1; i <= 20; ++i) rr.update(fk.rest_pose(root_pos + side * (0.06f * i), root_rot), s2, pp);
            const Vec3 moved = side * (0.06f * 20);
            const auto tm = tails(rr);
            float sum = 0;
            for (size_t i = 0; i < tm.size(); ++i) sum += dot(tm[i] - moved - t1[i], side);
            return sum / (float)tm.size();
        };
        const float lag_full = trail(1.0f), lag_none = trail(0.0f);
        std::printf("  tip offset while running at 3.6 m/s: inertia 1 -> %.1f mm, inertia 0 -> %.1f mm\n", lag_full * 1000, lag_none * 1000);
        CHECK(lag_full < -0.003f, "springs do not trail behind movement");
        CHECK(std::fabs(lag_none) < std::fabs(lag_full) * 0.25f, "physics_inertia 0 still swings springs");

        // physics off: exact rest pose
        RetargetSettings off = ps;
        off.physics = false;
        Retargeter ro = r;
        ro.update(rest, off, pp);
        Retargeter rn = rt;
        RetargetSettings off2 = off;
        std::vector<Mat4> pn;
        rn.update(rest, off2, pn);
        float diff = 0;
        for (size_t i = 0; i < pp.size(); ++i)
            for (int k = 0; k < 16; ++k) diff = std::max(diff, std::fabs(pp[i].m[k] - pn[i].m[k]));
        CHECK(diff < 1e-4f, "physics off does not restore the rest pose");
        if (!out_prefix.empty()) render_ppm(m, pp, out_prefix + "_physics_off.ppm", root_rot, root_pos);
    }

    // surface presets: names round-trip, VRoid material names get sensible guesses
    {
        for (size_t i = 0; i < surface_presets().size(); ++i)
            CHECK(surface_preset_index(surface_presets()[i].name) == (int)i, "preset %s does not round-trip", surface_presets()[i].name);
        CHECK(surface_preset_index("cloth") == surface_preset_index("Cloth"), "preset names are case sensitive");
        CHECK(surface_preset_index("nonsense") == -1, "unknown preset accepted");
        struct G {
            const char* mat;
            const char* want;
        } gs[] = {{"N00_000_00_Body_00_SKIN (Instance)", "Skin"},
                  {"N00_000_00_Face_00_SKIN (Instance)", "VRoid toon"},
                  {"N00_000_00_EyeIris_00_EYE (Instance)", "VRoid toon"},
                  {"N00_000_Hair_00_HAIR_01 (Instance)", "Hair"},
                  {"N00_010_01_Onepiece_00_CLOTH_01 (Instance)", "Cloth"},
                  {"N00_008_01_Shoes_01_CLOTH (Instance)", "Leather"},
                  {"Stockings", "Thin cloth"},
                  {"ArmorPlate", "Metal"},
                  {"Glasses_Lens", "Glass"}};
        for (const auto& g : gs) {
            const int gi = guess_surface_preset(g.mat, false);
            CHECK(gi >= 0 && std::string(surface_presets()[gi].name) == g.want, "material %s guessed as %s, expected %s", g.mat,
                  gi >= 0 ? surface_presets()[gi].name : "?", g.want);
        }
        CHECK(std::string(surface_presets()[guess_surface_preset("Body_SKIN", true)].name) == "Unlit", "unlit material not kept unlit");
        for (const auto& p : surface_presets())
            CHECK(p.toon >= 0 && p.toon <= 1 && p.opacity > 0.05f && p.opacity <= 1.0f, "preset %s out of range", p.name);
    }

    std::printf(g_fail ? "== %d FAILURES\n" : "== all checks passed\n", g_fail);
    return g_fail ? 1 : 0;
}
