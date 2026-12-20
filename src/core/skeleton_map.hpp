// Automatic mapping of an arbitrary game skeleton (joint names + hierarchy) to the humanoid bone set.
#pragma once

#include <array>
#include <string>
#include <unordered_map>
#include <vector>

#include "humanoid.hpp"
#include "math.hpp"

namespace vam {

struct SkeletonJoint {
    std::string name;
    int parent{-1};
    Vec3 rest_pos{};   // model space (rest/base pose)
    Quat rest_rot{};   // model space (rest/base pose)
};

using HumanMap = std::array<int, kHumanBoneCount>; // joint index or -1

// Guesses the humanoid mapping from joint names and hierarchy.
HumanMap auto_map_skeleton(const std::vector<SkeletonJoint>& joints);

// Applies "humanBoneName" -> "jointName" overrides (e.g. from bone_map.json). Unknown names are ignored.
void apply_overrides(HumanMap& map, const std::vector<SkeletonJoint>& joints,
                     const std::unordered_map<std::string, std::string>& overrides);

// Swap every left bone with its right counterpart.
void swap_sides(HumanMap& map);

} // namespace vam
