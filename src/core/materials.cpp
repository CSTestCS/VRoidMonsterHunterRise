#include "materials.hpp"

#include <algorithm>
#include <cctype>

namespace vam {

const std::vector<SurfacePreset>& surface_presets() {
    //                 name           description                                                    toon  rough spec  metal sheen sss  opacity unlit
    static const std::vector<SurfacePreset> p = {
        {"VRoid toon", "The avatar's own flat anime shading (faces, eyes)",            1.00f, 0.60f, 0.00f, 0.0f, 0.00f, 0.0f, 1.00f, false},
        {"Skin", "Soft light, light glows through the edges",                          0.35f, 0.55f, 0.20f, 0.0f, 0.05f, 0.6f, 1.00f, false},
        {"Cloth", "Matte fabric",                                                       0.30f, 0.90f, 0.04f, 0.0f, 0.35f, 0.1f, 1.00f, false},
        {"Thin cloth", "Light fabric (shirts, stockings); a little light through",      0.30f, 0.85f, 0.04f, 0.0f, 0.30f, 0.35f, 1.00f, false},
        {"Leather", "Boots, belts, gloves; satin highlights",                           0.25f, 0.45f, 0.35f, 0.0f, 0.05f, 0.0f, 1.00f, false},
        {"Metal", "Armour, buckles, jewellery; coloured reflections",                   0.15f, 0.30f, 1.00f, 1.0f, 0.00f, 0.0f, 1.00f, false},
        {"Hair", "Hair highlights",                                                      0.50f, 0.40f, 0.35f, 0.0f, 0.10f, 0.2f, 1.00f, false},
        {"Glossy", "Plastic, latex, lacquer",                                           0.30f, 0.20f, 0.60f, 0.0f, 0.00f, 0.0f, 1.00f, false},
        {"Fur / wool", "Very soft and fuzzy",                                           0.20f, 1.00f, 0.00f, 0.0f, 0.60f, 0.3f, 1.00f, false},
        {"Glass", "Clear, tinted by the colour; reflects at the edges (visors, lenses)", 0.00f, 0.05f, 1.00f, 0.0f, 0.00f, 0.0f, 0.25f, false},
        {"Unlit", "No lighting at all (glowing parts, decals)",                         1.00f, 1.00f, 0.00f, 0.0f, 0.00f, 0.0f, 1.00f, true},
    };
    return p;
}

namespace {
std::string lower(std::string s) {
    for (auto& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}
bool has(const std::string& s, const char* w) { return s.find(w) != std::string::npos; }
} // namespace

int surface_preset_index(const std::string& name) {
    const auto n = lower(name);
    const auto& p = surface_presets();
    for (size_t i = 0; i < p.size(); ++i)
        if (lower(p[i].name) == n) return (int)i;
    return -1;
}

int guess_surface_preset(const std::string& material_name, bool unlit) {
    auto idx = [](const char* n) { return surface_preset_index(n); };
    if (unlit) return idx("Unlit");
    const auto n = lower(material_name);
    if (has(n, "_eye") || has(n, "eye") || has(n, "brow") || has(n, "lash") || has(n, "mouth") || has(n, "_face") ||
        has(n, "highlight") || has(n, "iris"))
        return idx("VRoid toon");
    if (has(n, "skin")) return idx("Skin");
    if (has(n, "hair")) return idx("Hair");
    if (has(n, "metal") || has(n, "armor") || has(n, "armour") || has(n, "buckle") || has(n, "chain") || has(n, "jewel")) return idx("Metal");
    if (has(n, "shoe") || has(n, "boot") || has(n, "leather") || has(n, "belt") || has(n, "glove")) return idx("Leather");
    if (has(n, "sock") || has(n, "stocking") || has(n, "tights") || has(n, "lace") || has(n, "veil")) return idx("Thin cloth");
    if (has(n, "fur") || has(n, "wool")) return idx("Fur / wool");
    if (has(n, "glass") || has(n, "lens") || has(n, "visor")) return idx("Glass");
    if (has(n, "cloth") || has(n, "tops") || has(n, "bottoms") || has(n, "onepiece") || has(n, "dress") || has(n, "skirt") || has(n, "shirt"))
        return idx("Cloth");
    return idx("VRoid toon");
}

} // namespace vam
