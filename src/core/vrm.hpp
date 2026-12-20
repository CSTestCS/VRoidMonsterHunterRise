// VRM (glTF 2.0 binary) loader. Supports VRM 0.x and VRM 1.0 avatars as exported by VRoid Studio.
#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "math.hpp"
#include "humanoid.hpp"

namespace vam {

struct VrmImage {
    int width{0};
    int height{0};
    std::vector<uint8_t> rgba; // width * height * 4
};

enum class AlphaMode : int { Opaque = 0, Mask = 1, Blend = 2 };

struct VrmMaterial {
    std::string name;
    float base_color[4]{1, 1, 1, 1}; // linear
    int base_texture{-1};            // index into VrmModel::images (sRGB)
    float shade_color[3]{1, 1, 1};   // linear
    int shade_texture{-1};
    float emissive[3]{0, 0, 0};      // linear
    int emissive_texture{-1};
    AlphaMode alpha_mode{AlphaMode::Opaque};
    float alpha_cutoff{0.5f};
    bool double_sided{false};
    bool mtoon{false};
    bool unlit{false};
    float shading_shift{0.0f}; // MToon 1.0 semantics
    float shading_toony{0.9f};
    int render_queue{2000};
    bool z_write{true};
};

struct VrmVertex {
    float pos[3];
    float normal[3];
    float uv[2];
    uint16_t joints[4]; // indices into VrmModel::palette
    float weights[4];
};

struct VrmPrimitive {
    std::vector<VrmVertex> vertices;
    std::vector<uint32_t> indices;
    int material{-1};
};

struct VrmNode {
    std::string name;
    int parent{-1};
    std::vector<int> children;
    Vec3 translation{0, 0, 0};
    Quat rotation{};
    Vec3 scale{1, 1, 1};
};

// One skinning matrix slot = world(node) * inverse_bind
struct VrmPaletteEntry {
    int node{-1};
    Mat4 inverse_bind{};
};

// Spring bones (VRM 0.x secondaryAnimation / VRM 1.0 VRMC_springBone), converted to glTF node space.
struct VrmCollider {
    int node{-1};
    Vec3 offset{};       // node local
    float radius{0.0f};
    bool capsule{false};
    Vec3 tail{};         // node local, capsule only
};

struct VrmSpringJoint {
    int node{-1};        // simulated node (its rotation is driven)
    int tail_node{-1};   // node at the end of the bone, or -1 for a virtual tail
    Vec3 virtual_tail{}; // node local tail position when tail_node < 0
    float stiffness{1.0f};
    float gravity_power{0.0f};
    Vec3 gravity_dir{0, -1, 0}; // model space
    float drag{0.4f};
    float hit_radius{0.02f};
};

struct VrmSpring {
    std::vector<VrmSpringJoint> joints; // parents before children
    std::vector<int> colliders;         // indices into VrmModel::colliders
    int center{-1};                     // VRM "center" node (parsed, not used: see Retargeter)
};

struct VrmModel {
    int vrm_version{0}; // 0 = VRM 0.x, 1 = VRM 1.0
    std::string title;
    std::string author;
    std::vector<VrmNode> nodes;
    std::vector<int> roots;
    std::vector<VrmPrimitive> primitives;
    std::vector<VrmMaterial> materials;
    std::vector<VrmImage> images;
    std::vector<VrmPaletteEntry> palette;
    std::array<int, (size_t)HumanBone::Count> human_bones{}; // node index or -1
    std::vector<VrmCollider> colliders;
    std::vector<VrmSpring> springs;

    VrmModel() { human_bones.fill(-1); }

    int bone(HumanBone b) const { return human_bones[(size_t)b]; }
};

// Throws std::runtime_error with a readable message on failure.
VrmModel load_vrm(const std::vector<uint8_t>& file_bytes);
VrmModel load_vrm_file(const std::string& path_utf8);

} // namespace vam
