// Surface presets the player assigns to the avatar's materials (saved per avatar), and how wet each one gets.
#pragma once
#include <string>
#include <vector>

namespace vam {

struct SurfacePreset {
    const char* name;
    const char* description;
    float toon;         // 1 = the avatar's own flat (toon) shading, 0 = shaded like the game's surfaces
    float roughness;    // 0 mirror .. 1 matte
    float specular;     // highlight strength
    float metal;        // 1 = highlights and reflections take the surface colour, little diffuse light
    float sheen;        // soft rim light (fabric fuzz)
    float subsurface;   // light wrapping around (skin)
    float wet_darken;   // how much darker the colour gets when soaked (0..1)
    float wet_gloss;    // how much shinier it gets when wet (0..1)
    float wet_clear;    // how see-through it gets when soaked (0..1, thin fabric)
    bool unlit;         // no lighting at all
};

const std::vector<SurfacePreset>& surface_presets();
// Index into surface_presets() by name (case-insensitive); -1 if unknown.
int surface_preset_index(const std::string& name);
// Best preset for a material, from its name (VRoid names end in _SKIN, _HAIR, _CLOTH, _FACE, _EYE...).
int guess_surface_preset(const std::string& material_name, bool unlit);

} // namespace vam
