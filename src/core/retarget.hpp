// Drives a VRM avatar from a game skeleton.
//
// Rotations are transferred per humanoid bone as deltas from each skeleton's rest pose, after the avatar's
// rest pose has been bent to match the game's rest pose (T-pose vs A-pose etc). Bone *lengths* are never copied
// from the game, so the avatar keeps its own proportions. The avatar is uniformly scaled so that its
// ankle-to-head height equals the hunter's, and the hips height is scaled by the leg-length ratio so feet stay on
// the ground.
#pragma once

#include <string>
#include <vector>

#include "math.hpp"
#include "skeleton_map.hpp"
#include "vrm.hpp"

namespace vam {

struct RetargetSettings {
    float user_scale{1.0f};      // multiplies the automatic height match
    float height_offset{0.0f};   // meters, added to the avatar's vertical position
    bool match_rest_pose{true};  // bend the avatar's rest pose to the game rest pose (A-pose vs T-pose)
    bool retarget_fingers{true};
};

struct SourcePose {
    // World-space transforms of every skeleton joint, same order as the joints given to Retargeter::setup.
    std::vector<Vec3> pos;
    std::vector<Quat> rot;
    Vec3 root_pos{};  // world position of the character (game object)
    Quat root_rot{};  // world rotation of the character
};

class Retargeter {
public:
    // Returns false (and fills error) if the mapping is unusable.
    bool setup(const VrmModel& avatar, const std::vector<SkeletonJoint>& skeleton, HumanMap map, std::string& error,
               std::vector<std::string>& notes);

    // Computes skinning matrices (one per VrmModel::palette entry) in world space.
    void update(const SourcePose& pose, const RetargetSettings& settings, std::vector<Mat4>& out_palette);

    // Bone world matrices of the last update (one per avatar node), for debugging.
    const std::vector<Mat4>& node_world() const { return m_node_world; }

    const HumanMap& map() const { return m_map; }
    bool sides_swapped() const { return m_sides_swapped; }
    float base_scale() const { return m_base_scale; }
    float last_scale() const { return m_last_scale; }

private:
    const VrmModel* m_avatar{nullptr};
    std::vector<SkeletonJoint> m_skel;
    HumanMap m_map{};
    bool m_sides_swapped{false};

    // per avatar node
    std::vector<int> m_order;          // parents before children
    std::vector<int> m_human_of_node;  // HumanBone index driving this node or -1
    std::vector<Quat> m_rest_rot;      // matched rest world rotation (hunter model space orientation)
    std::vector<Vec3> m_rest_pos;      // matched rest world position (unscaled, hunter model space orientation)
    std::vector<Quat> m_local_rot;     // matched rest local rotation
    std::vector<Vec3> m_local_pos;     // matched rest local offset (unscaled)
    std::vector<bool> m_above_hips;    // ancestors of the hips (placed at the root)
    int m_hips_node{-1};

    // per human bone: inverse rest rotation of the game joint (model space)
    std::vector<Quat> m_src_rest_inv;

    float m_base_scale{1.0f};      // hunter ankle-to-head height / avatar ankle-to-head height (rest)
    float m_hips_ratio{1.0f};      // avatar hips height / hunter hips height, both above the ankles, at rest (unscaled)
    float m_src_hips_height{1.0f}; // hunter hips height above model origin at rest
    float m_src_chain_rest{1.0f};  // rest length of the hunter's leg+spine chain (for live height detection)
    std::vector<std::pair<int, int>> m_chain_segments;
    float m_live_factor_smoothed{1.0f};
    float m_last_scale{1.0f};

    std::vector<Mat4> m_node_world;
};

} // namespace vam
