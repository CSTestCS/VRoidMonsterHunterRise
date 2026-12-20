// Synthetic game skeleton shared by the tests.
#pragma once

#include <cmath>
#include <map>
#include <string>
#include <vector>

#include "../src/core/retarget.hpp"
#include "../src/core/skeleton_map.hpp"

namespace vam {

// A synthetic "game" skeleton in A-pose with RE-Engine-like names, helper bones, mirrored-looking extras and
// non-identity rest rotations. Faces +Z, left = +X. Units: meters. Proportions differ from VRoid avatars.
struct FakeSkeleton {
    std::vector<SkeletonJoint> joints;
    std::map<std::string, int> idx;

    int add(const std::string& name, const std::string& parent, Vec3 pos) {
        SkeletonJoint j;
        j.name = name;
        j.parent = parent.empty() ? -1 : idx.at(parent);
        j.rest_pos = pos;
        // deterministic pseudo random rest rotation per joint
        const float a = (float)(joints.size() * 37 % 360) * 0.0174533f;
        j.rest_rot = Quat::axis_angle(normalize(Vec3{std::sin(a), 0.7f, std::cos(a)}), a);
        idx[name] = (int)joints.size();
        joints.push_back(j);
        return idx[name];
    }

    FakeSkeleton() {
        add("root", "", {0, 0, 0});
        add("Hip", "root", {0, 1.00f, 0});
        add("Waist", "Hip", {0, 1.10f, 0});
        add("Spine_1", "Waist", {0, 1.25f, 0});
        add("Spine_2", "Spine_1", {0, 1.38f, 0});
        add("Neck_0", "Spine_2", {0, 1.52f, 0});
        add("Head", "Neck_0", {0, 1.62f, 0});
        add("Head_End", "Head", {0, 1.80f, 0});
        add("hair_01", "Head", {0, 1.75f, -0.1f});
        for (int side = 0; side < 2; ++side) {
            const std::string p = side == 0 ? "L_" : "R_";
            const float sx = side == 0 ? 1.0f : -1.0f;
            // A-pose: arms 45 degrees down
            const float c = 0.7071f;
            add(p + "Shoulder", "Spine_2", {sx * 0.04f, 1.47f, 0});
            add(p + "UpperArm", p + "Shoulder", {sx * 0.18f, 1.46f, 0});
            add(p + "UpperArmTwist", p + "UpperArm", {sx * (0.18f + 0.14f * c), 1.46f - 0.14f * c, 0});
            add(p + "Forearm", p + "UpperArmTwist", {sx * (0.18f + 0.29f * c), 1.46f - 0.29f * c, 0});
            add(p + "Hand", p + "Forearm", {sx * (0.18f + 0.55f * c), 1.46f - 0.55f * c, 0});
            const Vec3 h{sx * (0.18f + 0.55f * c), 1.46f - 0.55f * c, 0};
            add(p + "Wp_Attach", p + "Hand", h + Vec3{sx * 0.05f, -0.05f, 0.05f});
            const char* fingers[] = {"Thumb", "Index", "Middle", "Ring", "Little"};
            for (int f = 0; f < 5; ++f) {
                std::string prev = p + "Hand";
                for (int k = 1; k <= 3; ++k) {
                    const std::string nm = p + fingers[f] + std::to_string(k);
                    const float along = 0.09f + 0.03f * k;
                    add(nm, prev, h + Vec3{sx * along * c, -along * c, 0.04f - 0.02f * f});
                    prev = nm;
                }
            }
            add(p + "Thigh", "Hip", {sx * 0.10f, 0.95f, 0});
            add(p + "Knee", p + "Thigh", {sx * 0.10f, 0.52f, 0.01f});
            add(p + "Foot", p + "Knee", {sx * 0.10f, 0.09f, 0});
            add(p + "Toe", p + "Foot", {sx * 0.10f, 0.02f, 0.13f});
        }
    }

    SourcePose rest_pose(const Vec3& root_pos, const Quat& root_rot, float scale = 1.0f) const {
        SourcePose p;
        p.root_pos = root_pos;
        p.root_rot = root_rot;
        for (const auto& j : joints) {
            p.pos.push_back(root_pos + root_rot.rotate(j.rest_pos * scale));
            p.rot.push_back(normalize(root_rot * j.rest_rot));
        }
        return p;
    }

    void rotate_subtree(SourcePose& p, int joint, const Quat& q) const {
        const Vec3 pivot = p.pos[joint];
        for (size_t i = 0; i < joints.size(); ++i) {
            bool under = (int)i == joint;
            int k = joints[i].parent;
            while (!under && k >= 0) {
                if (k == joint) under = true;
                k = joints[k].parent;
            }
            if (!under) continue;
            p.rot[i] = normalize(q * p.rot[i]);
            p.pos[i] = pivot + q.rotate(p.pos[i] - pivot);
        }
    }
};


} // namespace vam
