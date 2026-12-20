// Humanoid bone set shared by VRM and the hunter skeleton mapping.
#pragma once

#include <cstddef>
#include <string_view>

namespace vam {

enum class HumanBone : int {
    Hips,
    Spine,
    Chest,
    UpperChest,
    Neck,
    Head,
    LeftShoulder,
    LeftUpperArm,
    LeftLowerArm,
    LeftHand,
    RightShoulder,
    RightUpperArm,
    RightLowerArm,
    RightHand,
    LeftUpperLeg,
    LeftLowerLeg,
    LeftFoot,
    LeftToes,
    RightUpperLeg,
    RightLowerLeg,
    RightFoot,
    RightToes,
    LeftThumbProximal, LeftThumbIntermediate, LeftThumbDistal,
    LeftIndexProximal, LeftIndexIntermediate, LeftIndexDistal,
    LeftMiddleProximal, LeftMiddleIntermediate, LeftMiddleDistal,
    LeftRingProximal, LeftRingIntermediate, LeftRingDistal,
    LeftLittleProximal, LeftLittleIntermediate, LeftLittleDistal,
    RightThumbProximal, RightThumbIntermediate, RightThumbDistal,
    RightIndexProximal, RightIndexIntermediate, RightIndexDistal,
    RightMiddleProximal, RightMiddleIntermediate, RightMiddleDistal,
    RightRingProximal, RightRingIntermediate, RightRingDistal,
    RightLittleProximal, RightLittleIntermediate, RightLittleDistal,
    Count
};

constexpr size_t kHumanBoneCount = (size_t)HumanBone::Count;

// VRM 1.0 names. VRM 0.x uses the same names except the thumb bones
// (thumbProximal/Intermediate/Distal in 0.x == thumbMetacarpal/Proximal/Distal in 1.0),
// which the loader translates.
constexpr std::string_view kHumanBoneNames[kHumanBoneCount] = {
    "hips", "spine", "chest", "upperChest", "neck", "head",
    "leftShoulder", "leftUpperArm", "leftLowerArm", "leftHand",
    "rightShoulder", "rightUpperArm", "rightLowerArm", "rightHand",
    "leftUpperLeg", "leftLowerLeg", "leftFoot", "leftToes",
    "rightUpperLeg", "rightLowerLeg", "rightFoot", "rightToes",
    "leftThumbProximal", "leftThumbIntermediate", "leftThumbDistal",
    "leftIndexProximal", "leftIndexIntermediate", "leftIndexDistal",
    "leftMiddleProximal", "leftMiddleIntermediate", "leftMiddleDistal",
    "leftRingProximal", "leftRingIntermediate", "leftRingDistal",
    "leftLittleProximal", "leftLittleIntermediate", "leftLittleDistal",
    "rightThumbProximal", "rightThumbIntermediate", "rightThumbDistal",
    "rightIndexProximal", "rightIndexIntermediate", "rightIndexDistal",
    "rightMiddleProximal", "rightMiddleIntermediate", "rightMiddleDistal",
    "rightRingProximal", "rightRingIntermediate", "rightRingDistal",
    "rightLittleProximal", "rightLittleIntermediate", "rightLittleDistal",
};

inline std::string_view human_bone_name(HumanBone b) { return kHumanBoneNames[(size_t)b]; }

inline int human_bone_from_name(std::string_view name) {
    for (size_t i = 0; i < kHumanBoneCount; ++i) {
        if (kHumanBoneNames[i] == name) {
            return (int)i;
        }
    }
    return -1;
}

// Parent in the humanoid hierarchy (used for ordering / fallback chains). -1 for hips.
inline HumanBone human_bone_parent(HumanBone b) {
    using H = HumanBone;
    switch (b) {
    case H::Hips: return H::Count;
    case H::Spine: return H::Hips;
    case H::Chest: return H::Spine;
    case H::UpperChest: return H::Chest;
    case H::Neck: return H::UpperChest;
    case H::Head: return H::Neck;
    case H::LeftShoulder: return H::UpperChest;
    case H::LeftUpperArm: return H::LeftShoulder;
    case H::LeftLowerArm: return H::LeftUpperArm;
    case H::LeftHand: return H::LeftLowerArm;
    case H::RightShoulder: return H::UpperChest;
    case H::RightUpperArm: return H::RightShoulder;
    case H::RightLowerArm: return H::RightUpperArm;
    case H::RightHand: return H::RightLowerArm;
    case H::LeftUpperLeg: return H::Hips;
    case H::LeftLowerLeg: return H::LeftUpperLeg;
    case H::LeftFoot: return H::LeftLowerLeg;
    case H::LeftToes: return H::LeftFoot;
    case H::RightUpperLeg: return H::Hips;
    case H::RightLowerLeg: return H::RightUpperLeg;
    case H::RightFoot: return H::RightLowerLeg;
    case H::RightToes: return H::RightFoot;
    default: break;
    }
    const int i = (int)b;
    const int left_first = (int)H::LeftThumbProximal;
    const int right_first = (int)H::RightThumbProximal;
    const bool left = i < right_first;
    const int rel = i - (left ? left_first : right_first);
    if (rel % 3 == 0) {
        return left ? H::LeftHand : H::RightHand;
    }
    return (H)(i - 1);
}

// The child bone that defines a bone's "pointing direction" (used to match rest poses,
// e.g. a hunter A-pose vs a VRM T-pose). Count = none.
inline HumanBone human_bone_aim_child(HumanBone b) {
    using H = HumanBone;
    switch (b) {
    case H::LeftShoulder: return H::LeftUpperArm;
    case H::LeftUpperArm: return H::LeftLowerArm;
    case H::LeftLowerArm: return H::LeftHand;
    case H::LeftHand: return H::LeftMiddleProximal;
    case H::RightShoulder: return H::RightUpperArm;
    case H::RightUpperArm: return H::RightLowerArm;
    case H::RightLowerArm: return H::RightHand;
    case H::RightHand: return H::RightMiddleProximal;
    case H::LeftUpperLeg: return H::LeftLowerLeg;
    case H::LeftLowerLeg: return H::LeftFoot;
    case H::LeftFoot: return H::LeftToes;
    case H::RightUpperLeg: return H::RightLowerLeg;
    case H::RightLowerLeg: return H::RightFoot;
    case H::RightFoot: return H::RightToes;
    default: break;
    }
    const int i = (int)b;
    if (i >= (int)H::LeftThumbProximal && i < (int)H::Count) {
        const int left_first = (int)H::LeftThumbProximal;
        const int right_first = (int)H::RightThumbProximal;
        const int rel = i - (i < right_first ? left_first : right_first);
        if (rel % 3 != 2) {
            return (H)(i + 1);
        }
    }
    return H::Count;
}

} // namespace vam
