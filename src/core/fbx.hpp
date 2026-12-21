// .fbx loader for weapon models: the static meshes of a file (binary or ASCII FBX 7.x), with their materials and
// textures, converted to meters, Y up, right-handed. The file's origin is the handle: it is put where the game
// holds its weapon.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "math.hpp"
#include "vrm.hpp"

namespace vam {

struct WeaponModel {
    std::string file;
    std::vector<VrmPrimitive> primitives; // every vertex on joint 0 with weight 1
    std::vector<VrmMaterial> materials;
    std::vector<VrmImage> images;
    Vec3 bounds_min{}, bounds_max{};     // meters, around the handle
    size_t triangles{0};
    std::vector<std::string> notes;      // things the player may want to know (missing textures ...)
};

// Throws std::runtime_error with a readable message on failure. `dir_utf8`: folder of the file (external textures).
WeaponModel load_fbx(const std::vector<uint8_t>& bytes, const std::string& dir_utf8);
WeaponModel load_fbx_file(const std::string& path_utf8);

} // namespace vam
