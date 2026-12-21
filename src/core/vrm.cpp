#include "vrm.hpp"

#include <cstring>
#include <fstream>
#include <functional>
#include <stdexcept>
#include <unordered_map>

#include "../../third_party/json.hpp"

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_ONLY_TGA
#define STBI_ONLY_BMP
#define STBI_NO_STDIO
#include "../../third_party/stb_image.h"

#ifdef _WIN32
#include <windows.h>
#endif

using json = nlohmann::json;

namespace vam {
namespace {

float srgb_to_linear(float c) {
    if (c <= 0.04045f) {
        return c / 12.92f;
    }
    return std::pow((c + 0.055f) / 1.055f, 2.4f);
}

struct Glb {
    json doc;
    std::vector<uint8_t> bin;
};

uint32_t read_u32(const uint8_t* p) {
    uint32_t v;
    std::memcpy(&v, p, 4);
    return v;
}

Glb parse_glb(const std::vector<uint8_t>& data) {
    if (data.size() < 20 || read_u32(data.data()) != 0x46546C67u) { // 'glTF'
        throw std::runtime_error("Not a VRM/GLB file (bad magic). Export your avatar from VRoid Studio as .vrm.");
    }
    if (read_u32(data.data() + 4) != 2) {
        throw std::runtime_error("Unsupported glTF container version");
    }

    Glb glb;
    size_t off = 12;
    bool have_json = false;

    while (off + 8 <= data.size()) {
        const uint32_t len = read_u32(data.data() + off);
        const uint32_t type = read_u32(data.data() + off + 4);
        off += 8;
        if (off + len > data.size()) {
            throw std::runtime_error("Truncated VRM file");
        }
        if (type == 0x4E4F534Au) { // JSON
            glb.doc = json::parse(data.begin() + off, data.begin() + off + len);
            have_json = true;
        } else if (type == 0x004E4942u) { // BIN
            glb.bin.assign(data.begin() + off, data.begin() + off + len);
        }
        off += (len + 3) & ~3u;
    }

    if (!have_json) {
        throw std::runtime_error("VRM file has no JSON chunk");
    }
    return glb;
}

class AccessorReader {
public:
    explicit AccessorReader(const Glb& g) : m_glb{g}, m_doc{g.doc} {}

    // Reads an accessor into floats (num_components per element). Applies normalization.
    std::vector<float> read_floats(int accessor_index, int& out_components) const {
        const auto& acc = m_doc.at("accessors").at(accessor_index);
        const int count = acc.at("count").get<int>();
        const int comp_type = acc.at("componentType").get<int>();
        const bool normalized = acc.value("normalized", false);
        const int ncomp = num_components(acc.at("type").get<std::string>());
        out_components = ncomp;

        std::vector<float> out((size_t)count * ncomp, 0.0f);

        if (acc.contains("bufferView")) {
            const auto [base, stride] = view_ptr(acc.at("bufferView").get<int>(), acc.value("byteOffset", 0), comp_type, ncomp, count);
            for (int i = 0; i < count; ++i) {
                const uint8_t* e = base + (size_t)i * stride;
                for (int c = 0; c < ncomp; ++c) {
                    out[(size_t)i * ncomp + c] = read_component(e, c, comp_type, normalized);
                }
            }
        }

        // sparse accessors (used by some exporters for morph targets; handled for completeness)
        if (acc.contains("sparse")) {
            const auto& sp = acc.at("sparse");
            const int scount = sp.at("count").get<int>();
            const auto& si = sp.at("indices");
            const auto& sv = sp.at("values");
            const int itype = si.at("componentType").get<int>();
            const auto [ibase, istride] = view_ptr(si.at("bufferView").get<int>(), si.value("byteOffset", 0), itype, 1, scount);
            const auto [vbase, vstride] = view_ptr(sv.at("bufferView").get<int>(), sv.value("byteOffset", 0), comp_type, ncomp, scount);
            for (int i = 0; i < scount; ++i) {
                const uint32_t idx = (uint32_t)read_component(ibase + (size_t)i * istride, 0, itype, false);
                if (idx >= (uint32_t)count) {
                    continue;
                }
                for (int c = 0; c < ncomp; ++c) {
                    out[(size_t)idx * ncomp + c] = read_component(vbase + (size_t)i * vstride, c, comp_type, normalized);
                }
            }
        }
        return out;
    }

    std::vector<uint32_t> read_uints(int accessor_index) const {
        int nc = 0;
        const auto& acc = m_doc.at("accessors").at(accessor_index);
        const int count = acc.at("count").get<int>();
        const int comp_type = acc.at("componentType").get<int>();
        const int ncomp = num_components(acc.at("type").get<std::string>());
        std::vector<uint32_t> out((size_t)count * ncomp, 0);
        if (!acc.contains("bufferView")) {
            (void)nc;
            return out;
        }
        const auto [base, stride] = view_ptr(acc.at("bufferView").get<int>(), acc.value("byteOffset", 0), comp_type, ncomp, count);
        for (int i = 0; i < count; ++i) {
            for (int c = 0; c < ncomp; ++c) {
                out[(size_t)i * ncomp + c] = (uint32_t)read_component(base + (size_t)i * stride, c, comp_type, false);
            }
        }
        return out;
    }

    std::pair<const uint8_t*, size_t> buffer_view_bytes(int view_index) const {
        const auto& bv = m_doc.at("bufferViews").at(view_index);
        if (bv.value("buffer", 0) != 0) {
            throw std::runtime_error("External buffers are not supported (VRM files embed everything)");
        }
        const size_t off = bv.value("byteOffset", 0);
        const size_t len = bv.at("byteLength").get<size_t>();
        if (off + len > m_glb.bin.size()) {
            throw std::runtime_error("bufferView out of range");
        }
        return {m_glb.bin.data() + off, len};
    }

private:
    static int num_components(const std::string& t) {
        if (t == "SCALAR") return 1;
        if (t == "VEC2") return 2;
        if (t == "VEC3") return 3;
        if (t == "VEC4") return 4;
        if (t == "MAT4") return 16;
        if (t == "MAT3") return 9;
        if (t == "MAT2") return 4;
        throw std::runtime_error("Unknown accessor type " + t);
    }

    static int comp_size(int ct) {
        switch (ct) {
        case 5120: case 5121: return 1;
        case 5122: case 5123: return 2;
        case 5125: case 5126: return 4;
        default: throw std::runtime_error("Unknown component type");
        }
    }

    std::pair<const uint8_t*, size_t> view_ptr(int view, int byte_offset, int comp_type, int ncomp, int count) const {
        const auto& bv = m_doc.at("bufferViews").at(view);
        const size_t elem = (size_t)comp_size(comp_type) * ncomp;
        const size_t stride = bv.value("byteStride", 0) ? (size_t)bv.value("byteStride", 0) : elem;
        auto [p, len] = buffer_view_bytes(view);
        if (count > 0 && (size_t)byte_offset + stride * (count - 1) + elem > len) {
            throw std::runtime_error("accessor out of range");
        }
        return {p + byte_offset, stride};
    }

    static float read_component(const uint8_t* e, int c, int ct, bool normalized) {
        switch (ct) {
        case 5126: { float f; std::memcpy(&f, e + c * 4, 4); return f; }
        case 5125: { uint32_t v; std::memcpy(&v, e + c * 4, 4); return (float)v; }
        case 5123: { uint16_t v; std::memcpy(&v, e + c * 2, 2); return normalized ? v / 65535.0f : (float)v; }
        case 5122: { int16_t v; std::memcpy(&v, e + c * 2, 2); return normalized ? std::max(v / 32767.0f, -1.0f) : (float)v; }
        case 5121: { uint8_t v = e[c]; return normalized ? v / 255.0f : (float)v; }
        case 5120: { int8_t v = (int8_t)e[c]; return normalized ? std::max(v / 127.0f, -1.0f) : (float)v; }
        default: return 0.0f;
        }
    }

    const Glb& m_glb;
    const json& m_doc;
};

void load_nodes(const json& doc, VrmModel& m) {
    const auto& nodes = doc.value("nodes", json::array());
    m.nodes.resize(nodes.size());
    for (size_t i = 0; i < nodes.size(); ++i) {
        const auto& n = nodes[i];
        auto& out = m.nodes[i];
        out.name = n.value("name", std::string{});
        if (n.contains("matrix")) {
            // decompose (VRoid never writes matrices, but be tolerant)
            Mat4 mat;
            for (int k = 0; k < 16; ++k) mat.m[k] = n["matrix"][k].get<float>();
            out.translation = mat.get_translation();
            Vec3 c0{mat.m[0], mat.m[1], mat.m[2]}, c1{mat.m[4], mat.m[5], mat.m[6]}, c2{mat.m[8], mat.m[9], mat.m[10]};
            out.scale = {length(c0), length(c1), length(c2)};
            c0 = normalize(c0); c1 = normalize(c1); c2 = normalize(c2);
            // rotation matrix -> quaternion
            const float tr = c0.x + c1.y + c2.z;
            Quat q;
            if (tr > 0) {
                float s = std::sqrt(tr + 1.0f) * 2;
                q = {(c1.z - c2.y) / s, (c2.x - c0.z) / s, (c0.y - c1.x) / s, 0.25f * s};
            } else if (c0.x > c1.y && c0.x > c2.z) {
                float s = std::sqrt(1.0f + c0.x - c1.y - c2.z) * 2;
                q = {0.25f * s, (c1.x + c0.y) / s, (c2.x + c0.z) / s, (c1.z - c2.y) / s};
            } else if (c1.y > c2.z) {
                float s = std::sqrt(1.0f + c1.y - c0.x - c2.z) * 2;
                q = {(c1.x + c0.y) / s, 0.25f * s, (c2.y + c1.z) / s, (c2.x - c0.z) / s};
            } else {
                float s = std::sqrt(1.0f + c2.z - c0.x - c1.y) * 2;
                q = {(c2.x + c0.z) / s, (c2.y + c1.z) / s, 0.25f * s, (c0.y - c1.x) / s};
            }
            out.rotation = normalize(q);
        } else {
            if (n.contains("translation")) {
                const auto& t = n["translation"];
                out.translation = {t[0].get<float>(), t[1].get<float>(), t[2].get<float>()};
            }
            if (n.contains("rotation")) {
                const auto& r = n["rotation"];
                out.rotation = normalize(Quat{r[0].get<float>(), r[1].get<float>(), r[2].get<float>(), r[3].get<float>()});
            }
            if (n.contains("scale")) {
                const auto& s = n["scale"];
                out.scale = {s[0].get<float>(), s[1].get<float>(), s[2].get<float>()};
            }
        }
        for (const auto& c : n.value("children", json::array())) {
            out.children.push_back(c.get<int>());
        }
    }
    for (size_t i = 0; i < m.nodes.size(); ++i) {
        for (int c : m.nodes[i].children) {
            if (c >= 0 && (size_t)c < m.nodes.size()) {
                m.nodes[c].parent = (int)i;
            }
        }
    }
    for (size_t i = 0; i < m.nodes.size(); ++i) {
        if (m.nodes[i].parent < 0) {
            m.roots.push_back((int)i);
        }
    }
}

void load_images(const Glb& glb, const AccessorReader& reader, VrmModel& m) {
    const auto& doc = glb.doc;
    const auto& images = doc.value("images", json::array());
    m.images.resize(images.size());
    for (size_t i = 0; i < images.size(); ++i) {
        const auto& im = images[i];
        if (!im.contains("bufferView")) {
            continue; // external image (not in VRM) -> leave empty, renderer uses white
        }
        auto [p, len] = reader.buffer_view_bytes(im["bufferView"].get<int>());
        int w = 0, h = 0, n = 0;
        stbi_uc* px = stbi_load_from_memory(p, (int)len, &w, &h, &n, 4);
        if (px == nullptr) {
            continue;
        }
        m.images[i].width = w;
        m.images[i].height = h;
        m.images[i].rgba.assign(px, px + (size_t)w * h * 4);
        stbi_image_free(px);
    }
}

int texture_to_image(const json& doc, const json& texinfo) {
    if (!texinfo.is_object() || !texinfo.contains("index")) {
        return -1;
    }
    const int t = texinfo["index"].get<int>();
    const auto& textures = doc.value("textures", json::array());
    if (t < 0 || (size_t)t >= textures.size()) {
        return -1;
    }
    const auto& tex = textures[t];
    if (tex.contains("source")) {
        return tex["source"].get<int>();
    }
    return -1;
}

int vrm0_texture_to_image(const json& doc, const json& texprops, const char* name) {
    if (!texprops.is_object() || !texprops.contains(name)) {
        return -1;
    }
    json fake = {{"index", texprops[name].get<int>()}};
    return texture_to_image(doc, fake);
}

void load_materials(const json& doc, VrmModel& m) {
    const auto& mats = doc.value("materials", json::array());
    m.materials.resize(mats.size());

    // VRM 0.x MToon properties live in a separate array, matched by material index.
    json vrm0_props = json::array();
    if (doc.contains("extensions") && doc["extensions"].contains("VRM")) {
        vrm0_props = doc["extensions"]["VRM"].value("materialProperties", json::array());
    }

    for (size_t i = 0; i < mats.size(); ++i) {
        const auto& mj = mats[i];
        auto& out = m.materials[i];
        out.name = mj.value("name", std::string{});

        if (mj.contains("pbrMetallicRoughness")) {
            const auto& pbr = mj["pbrMetallicRoughness"];
            if (pbr.contains("baseColorFactor")) {
                for (int k = 0; k < 4; ++k) out.base_color[k] = pbr["baseColorFactor"][k].get<float>();
            }
            out.base_texture = texture_to_image(doc, pbr.value("baseColorTexture", json{}));
        }
        if (mj.contains("emissiveFactor")) {
            for (int k = 0; k < 3; ++k) out.emissive[k] = mj["emissiveFactor"][k].get<float>();
        }
        out.emissive_texture = texture_to_image(doc, mj.value("emissiveTexture", json{}));

        const std::string am = mj.value("alphaMode", std::string{"OPAQUE"});
        out.alpha_mode = am == "MASK" ? AlphaMode::Mask : (am == "BLEND" ? AlphaMode::Blend : AlphaMode::Opaque);
        out.alpha_cutoff = mj.value("alphaCutoff", 0.5f);
        out.double_sided = mj.value("doubleSided", false);
        out.render_queue = out.alpha_mode == AlphaMode::Blend ? 3000 : (out.alpha_mode == AlphaMode::Mask ? 2450 : 2000);
        out.z_write = out.alpha_mode != AlphaMode::Blend;

        // shade color defaults to the lit color (no visible shadow) unless MToon says otherwise
        for (int k = 0; k < 3; ++k) out.shade_color[k] = out.base_color[k];

        const auto& ext = mj.value("extensions", json::object());
        if (ext.contains("KHR_materials_unlit")) {
            out.unlit = true;
        }

        // ---------------- VRM 1.0 MToon ----------------
        if (ext.contains("VRMC_materials_mtoon")) {
            const auto& mt = ext["VRMC_materials_mtoon"];
            out.mtoon = true;
            out.unlit = false;
            if (mt.contains("shadeColorFactor")) {
                for (int k = 0; k < 3; ++k) out.shade_color[k] = mt["shadeColorFactor"][k].get<float>();
            }
            out.shade_texture = texture_to_image(doc, mt.value("shadeMultiplyTexture", json{}));
            out.shading_shift = mt.value("shadingShiftFactor", 0.0f);
            out.shading_toony = mt.value("shadingToonyFactor", 0.9f);
            out.render_queue += mt.value("renderQueueOffsetNumber", 0);
            if (out.alpha_mode == AlphaMode::Blend && mt.value("transparentWithZWrite", false)) {
                out.z_write = true;
            }
        }

        // ---------------- VRM 0.x MToon ----------------
        if (i < vrm0_props.size()) {
            const auto& p = vrm0_props[i];
            const std::string shader = p.value("shader", std::string{});
            const auto& fp = p.value("floatProperties", json::object());
            const auto& vp = p.value("vectorProperties", json::object());
            const auto& tp = p.value("textureProperties", json::object());
            if (shader == "VRM/MToon") {
                out.mtoon = true;
                out.unlit = false;
                auto color = [&](const char* name, float* dst, bool is_srgb) {
                    if (vp.contains(name) && vp[name].is_array() && vp[name].size() >= 3) {
                        for (int k = 0; k < 3; ++k) {
                            const float v = vp[name][k].get<float>();
                            dst[k] = is_srgb ? srgb_to_linear(v) : v;
                        }
                        return true;
                    }
                    return false;
                };
                // Unity stores material colors in gamma space.
                if (vp.contains("_Color") && vp["_Color"].size() >= 4) {
                    color("_Color", out.base_color, true);
                    out.base_color[3] = vp["_Color"][3].get<float>();
                }
                color("_ShadeColor", out.shade_color, true);
                color("_EmissionColor", out.emissive, true);
                if (const int t = vrm0_texture_to_image(doc, tp, "_MainTex"); t >= 0) out.base_texture = t;
                out.shade_texture = vrm0_texture_to_image(doc, tp, "_ShadeTexture");
                if (const int t = vrm0_texture_to_image(doc, tp, "_EmissionMap"); t >= 0) out.emissive_texture = t;

                // The shader uses the 0.x parameters directly (MToon 0.x and 1.0 share the same
                // shift/toony idea; the visual difference for VRoid exports is negligible).
                const float shade_shift = fp.value("_ShadeShift", 0.0f);
                const float shade_toony = fp.value("_ShadeToony", 0.9f);
                out.shading_toony = std::clamp(shade_toony, 0.0f, 1.0f);
                out.shading_shift = std::clamp(shade_shift, -1.0f, 1.0f);

                const int blend = (int)fp.value("_BlendMode", 0.0f);
                switch (blend) {
                case 1: out.alpha_mode = AlphaMode::Mask; out.z_write = true; break;
                case 2: out.alpha_mode = AlphaMode::Blend; out.z_write = false; break;
                case 3: out.alpha_mode = AlphaMode::Blend; out.z_write = true; break;
                default: out.alpha_mode = AlphaMode::Opaque; out.z_write = true; break;
                }
                out.alpha_cutoff = fp.value("_Cutoff", out.alpha_cutoff);
                out.double_sided = (int)fp.value("_CullMode", 2.0f) == 0;
                out.render_queue = p.value("renderQueue", out.render_queue);
            } else if (shader == "VRM/UnlitTexture" || shader == "VRM/UnlitCutout" || shader == "VRM/UnlitTransparent" ||
                       shader == "VRM/UnlitTransparentZWrite") {
                out.unlit = true;
            }
        }
    }
}

void load_humanoid(const json& doc, VrmModel& m) {
    const auto& ext = doc.value("extensions", json::object());

    if (ext.contains("VRMC_vrm")) {
        m.vrm_version = 1;
        const auto& v = ext["VRMC_vrm"];
        if (v.contains("meta")) {
            m.title = v["meta"].value("name", std::string{});
            const auto& authors = v["meta"].value("authors", json::array());
            if (!authors.empty()) m.author = authors[0].get<std::string>();
        }
        const auto& hb = v.value("humanoid", json::object()).value("humanBones", json::object());
        for (auto it = hb.begin(); it != hb.end(); ++it) {
            std::string name = it.key();
            // VRM 1.0 thumbs: Metacarpal/Proximal/Distal -> our Proximal/Intermediate/Distal
            auto replace = [&](const char* from, const char* to) {
                if (auto pos = name.find(from); pos != std::string::npos) {
                    name = name.substr(0, pos) + to;
                    return true;
                }
                return false;
            };
            if (!replace("ThumbMetacarpal", "ThumbProximal")) {
                replace("ThumbProximal", "ThumbIntermediate");
            }
            const int b = human_bone_from_name(name);
            if (b >= 0 && it.value().contains("node")) {
                m.human_bones[b] = it.value()["node"].get<int>();
            }
        }
    } else if (ext.contains("VRM")) {
        m.vrm_version = 0;
        const auto& v = ext["VRM"];
        if (v.contains("meta")) {
            m.title = v["meta"].value("title", std::string{});
            m.author = v["meta"].value("author", std::string{});
        }
        for (const auto& b : v.value("humanoid", json::object()).value("humanBones", json::array())) {
            const int idx = human_bone_from_name(b.value("bone", std::string{}));
            if (idx >= 0 && b.contains("node")) {
                m.human_bones[idx] = b["node"].get<int>();
            }
        }
    } else {
        throw std::runtime_error("This file has no VRM humanoid data. Please export it from VRoid Studio as a .vrm (not a plain .glb).");
    }

    for (auto& b : m.human_bones) {
        if (b >= (int)m.nodes.size()) b = -1;
    }

    const HumanBone required[] = {HumanBone::Hips, HumanBone::Spine, HumanBone::Head, HumanBone::LeftUpperArm, HumanBone::LeftLowerArm,
                                  HumanBone::LeftHand, HumanBone::RightUpperArm, HumanBone::RightLowerArm, HumanBone::RightHand,
                                  HumanBone::LeftUpperLeg, HumanBone::LeftLowerLeg, HumanBone::LeftFoot, HumanBone::RightUpperLeg,
                                  HumanBone::RightLowerLeg, HumanBone::RightFoot};
    for (auto r : required) {
        if (m.bone(r) < 0) {
            throw std::runtime_error("The avatar is missing the required humanoid bone '" + std::string{human_bone_name(r)} + "'");
        }
    }
}

// ---- spring bones ----------------------------------------------------------------------------------------
Vec3 read_xyz(const json& v, const Vec3& def) {
    if (v.is_array() && v.size() >= 3) return {v[0].get<float>(), v[1].get<float>(), v[2].get<float>()};
    if (v.is_object()) return {v.value("x", def.x), v.value("y", def.y), v.value("z", def.z)};
    return def;
}

void load_springs(const json& doc, VrmModel& m) {
    const auto& ext = doc.value("extensions", json::object());
    const int n = (int)m.nodes.size();
    auto valid_node = [&](const json& v) { return v.is_number_integer() && v.get<int>() >= 0 && v.get<int>() < n; };

    if (ext.contains("VRMC_springBone")) {
        const auto& sb = ext["VRMC_springBone"];
        for (const auto& c : sb.value("colliders", json::array())) {
            VrmCollider col;
            if (!c.contains("node") || !valid_node(c["node"])) {
                m.colliders.push_back(col); // keep indices aligned; node -1 is ignored
                continue;
            }
            col.node = c["node"].get<int>();
            const auto& shape = c.value("shape", json::object());
            if (shape.contains("capsule")) {
                const auto& cap = shape["capsule"];
                col.capsule = true;
                col.offset = read_xyz(cap.value("offset", json::array()), {});
                col.tail = read_xyz(cap.value("tail", json::array()), {});
                col.radius = cap.value("radius", 0.0f);
            } else if (shape.contains("sphere")) {
                const auto& sp = shape["sphere"];
                col.offset = read_xyz(sp.value("offset", json::array()), {});
                col.radius = sp.value("radius", 0.0f);
            }
            m.colliders.push_back(col);
        }
        std::vector<std::vector<int>> groups;
        for (const auto& g : sb.value("colliderGroups", json::array())) {
            std::vector<int> ids;
            for (const auto& c : g.value("colliders", json::array())) {
                if (c.is_number_integer() && c.get<int>() >= 0 && c.get<int>() < (int)m.colliders.size()) ids.push_back(c.get<int>());
            }
            groups.push_back(std::move(ids));
        }
        for (const auto& sp : sb.value("springs", json::array())) {
            VrmSpring spring;
            if (sp.contains("center") && valid_node(sp["center"])) spring.center = sp["center"].get<int>();
            for (const auto& g : sp.value("colliderGroups", json::array())) {
                if (g.is_number_integer() && g.get<int>() >= 0 && g.get<int>() < (int)groups.size()) {
                    for (int c : groups[g.get<int>()]) spring.colliders.push_back(c);
                }
            }
            const auto& joints = sp.value("joints", json::array());
            // each joint except the last is simulated, with the next joint as its tail and its own parameters
            for (size_t k = 0; k + 1 < joints.size(); ++k) {
                const auto& j = joints[k];
                const auto& t = joints[k + 1];
                if (!j.contains("node") || !valid_node(j["node"]) || !t.contains("node") || !valid_node(t["node"])) break;
                VrmSpringJoint sj;
                sj.node = j["node"].get<int>();
                sj.tail_node = t["node"].get<int>();
                sj.stiffness = j.value("stiffness", 1.0f);
                sj.gravity_power = j.value("gravityPower", 0.0f);
                sj.gravity_dir = normalize(read_xyz(j.value("gravityDir", json::array()), {0, -1, 0}));
                sj.drag = j.value("dragForce", 0.5f);
                sj.hit_radius = j.value("hitRadius", 0.0f);
                spring.joints.push_back(sj);
            }
            if (!spring.joints.empty()) m.springs.push_back(std::move(spring));
        }
    } else if (ext.contains("VRM") && ext["VRM"].contains("secondaryAnimation")) {
        // VRM 0.x values are in Unity coordinates: z is reversed relative to glTF
        const auto& sa = ext["VRM"]["secondaryAnimation"];
        std::vector<std::vector<int>> groups;
        for (const auto& g : sa.value("colliderGroups", json::array())) {
            std::vector<int> ids;
            if (g.contains("node") && valid_node(g["node"])) {
                for (const auto& c : g.value("colliders", json::array())) {
                    VrmCollider col;
                    col.node = g["node"].get<int>();
                    const Vec3 o = read_xyz(c.value("offset", json::object()), {});
                    col.offset = {o.x, o.y, -o.z};
                    col.radius = c.value("radius", 0.0f);
                    ids.push_back((int)m.colliders.size());
                    m.colliders.push_back(col);
                }
            }
            groups.push_back(std::move(ids));
        }
        for (const auto& bg : sa.value("boneGroups", json::array())) {
            VrmSpring spring;
            if (bg.contains("center") && valid_node(bg["center"])) spring.center = bg["center"].get<int>();
            for (const auto& g : bg.value("colliderGroups", json::array())) {
                if (g.is_number_integer() && g.get<int>() >= 0 && g.get<int>() < (int)groups.size()) {
                    for (int c : groups[g.get<int>()]) spring.colliders.push_back(c);
                }
            }
            VrmSpringJoint proto;
            proto.stiffness = bg.value("stiffiness", bg.value("stiffness", 1.0f));
            proto.gravity_power = bg.value("gravityPower", 0.0f);
            const Vec3 gd = read_xyz(bg.value("gravityDir", json::object()), {0, -1, 0});
            proto.gravity_dir = normalize(Vec3{gd.x, gd.y, -gd.z});
            proto.drag = bg.value("dragForce", 0.4f);
            proto.hit_radius = bg.value("hitRadius", 0.02f);
            // every node below each root bone is simulated, with its first child as the tail (UniVRM 0.x behavior)
            std::function<void(int)> rec = [&](int node) {
                VrmSpringJoint sj = proto;
                sj.node = node;
                const auto& nd = m.nodes[node];
                if (!nd.children.empty()) {
                    sj.tail_node = nd.children.front();
                } else {
                    // virtual tail 7 cm further along the parent -> node direction (in the node's local space)
                    Vec3 dir = nd.translation;
                    if (length(dir) < 1e-6f) dir = {0, 0.07f, 0};
                    dir = normalize(dir) * 0.07f;
                    sj.virtual_tail = nd.rotation.inverse().rotate(dir);
                    const Vec3 sc = nd.scale;
                    if (sc.x > 1e-6f && sc.y > 1e-6f && sc.z > 1e-6f) sj.virtual_tail = {sj.virtual_tail.x / sc.x, sj.virtual_tail.y / sc.y, sj.virtual_tail.z / sc.z};
                }
                spring.joints.push_back(sj);
                for (int c : nd.children) rec(c);
            };
            for (const auto& b : bg.value("bones", json::array())) {
                if (valid_node(b)) rec(b.get<int>());
            }
            if (!spring.joints.empty()) m.springs.push_back(std::move(spring));
        }
    }
}

void load_meshes(const Glb& glb, const AccessorReader& reader, VrmModel& m) {
    const auto& doc = glb.doc;
    const auto& nodes = doc.value("nodes", json::array());
    const auto& meshes = doc.value("meshes", json::array());
    const auto& skins = doc.value("skins", json::array());

    // palette slots for each skin, created on demand
    std::unordered_map<int, int> skin_base;

    auto palette_for_skin = [&](int skin) -> int {
        if (auto it = skin_base.find(skin); it != skin_base.end()) {
            return it->second;
        }
        const auto& s = skins.at(skin);
        const auto& joints = s.at("joints");
        const int base = (int)m.palette.size();
        std::vector<float> ibm;
        int nc = 0;
        if (s.contains("inverseBindMatrices")) {
            ibm = reader.read_floats(s["inverseBindMatrices"].get<int>(), nc);
        }
        for (size_t j = 0; j < joints.size(); ++j) {
            VrmPaletteEntry e;
            e.node = joints[j].get<int>();
            if (nc == 16 && (j + 1) * 16 <= ibm.size()) {
                std::memcpy(e.inverse_bind.m, &ibm[j * 16], sizeof(float) * 16);
            }
            m.palette.push_back(e);
        }
        skin_base[skin] = base;
        return base;
    };

    std::unordered_map<int, int> static_node_slot;

    for (size_t ni = 0; ni < nodes.size(); ++ni) {
        const auto& n = nodes[ni];
        if (!n.contains("mesh")) {
            continue;
        }
        const auto& mesh = meshes.at(n["mesh"].get<int>());
        const bool skinned = n.contains("skin");
        int base = 0;
        if (skinned) {
            base = palette_for_skin(n["skin"].get<int>());
        } else {
            if (auto it = static_node_slot.find((int)ni); it != static_node_slot.end()) {
                base = it->second;
            } else {
                VrmPaletteEntry e;
                e.node = (int)ni;
                base = (int)m.palette.size();
                m.palette.push_back(e);
                static_node_slot[(int)ni] = base;
            }
        }

        for (const auto& prim : mesh.value("primitives", json::array())) {
            if (prim.value("mode", 4) != 4) {
                continue; // only triangle lists
            }
            const auto& attrs = prim.at("attributes");
            if (!attrs.contains("POSITION")) {
                continue;
            }
            int nc = 0;
            const auto pos = reader.read_floats(attrs["POSITION"].get<int>(), nc);
            const size_t vcount = pos.size() / 3;

            std::vector<float> nrm, uv, wgt;
            std::vector<uint32_t> jnt;
            if (attrs.contains("NORMAL")) nrm = reader.read_floats(attrs["NORMAL"].get<int>(), nc);
            if (attrs.contains("TEXCOORD_0")) uv = reader.read_floats(attrs["TEXCOORD_0"].get<int>(), nc);
            if (skinned && attrs.contains("JOINTS_0") && attrs.contains("WEIGHTS_0")) {
                jnt = reader.read_uints(attrs["JOINTS_0"].get<int>());
                wgt = reader.read_floats(attrs["WEIGHTS_0"].get<int>(), nc);
            }

            VrmPrimitive out;
            out.material = prim.value("material", -1);
            out.vertices.resize(vcount);
            for (size_t v = 0; v < vcount; ++v) {
                auto& vx = out.vertices[v];
                std::memcpy(vx.pos, &pos[v * 3], sizeof(float) * 3);
                if (nrm.size() >= (v + 1) * 3) {
                    std::memcpy(vx.normal, &nrm[v * 3], sizeof(float) * 3);
                } else {
                    vx.normal[0] = 0; vx.normal[1] = 1; vx.normal[2] = 0;
                }
                if (uv.size() >= (v + 1) * 2) {
                    vx.uv[0] = uv[v * 2];
                    vx.uv[1] = uv[v * 2 + 1];
                } else {
                    vx.uv[0] = vx.uv[1] = 0;
                }
                if (!jnt.empty() && jnt.size() >= (v + 1) * 4 && wgt.size() >= (v + 1) * 4) {
                    float sum = 0;
                    for (int k = 0; k < 4; ++k) {
                        vx.joints[k] = (uint16_t)(base + (int)jnt[v * 4 + k]);
                        vx.weights[k] = wgt[v * 4 + k];
                        sum += vx.weights[k];
                    }
                    if (sum > 1e-6f) {
                        for (int k = 0; k < 4; ++k) vx.weights[k] /= sum;
                    } else {
                        vx.weights[0] = 1; vx.weights[1] = vx.weights[2] = vx.weights[3] = 0;
                    }
                } else {
                    vx.joints[0] = vx.joints[1] = vx.joints[2] = vx.joints[3] = (uint16_t)base;
                    vx.weights[0] = 1; vx.weights[1] = vx.weights[2] = vx.weights[3] = 0;
                }
                for (int k = 0; k < 4; ++k) {
                    if (vx.joints[k] >= m.palette.size()) {
                        vx.joints[k] = (uint16_t)base;
                        vx.weights[k] = 0;
                    }
                }
            }

            if (prim.contains("indices")) {
                out.indices = reader.read_uints(prim["indices"].get<int>());
            } else {
                out.indices.resize(vcount);
                for (size_t v = 0; v < vcount; ++v) out.indices[v] = (uint32_t)v;
            }
            for (auto& idx : out.indices) {
                if (idx >= vcount) idx = 0;
            }
            if (!out.indices.empty()) {
                m.primitives.push_back(std::move(out));
            }
        }
    }

    if (m.palette.size() > 65535) {
        throw std::runtime_error("Avatar has too many bones");
    }
    if (m.primitives.empty()) {
        throw std::runtime_error("The avatar contains no meshes");
    }
}

} // namespace

VrmModel load_vrm(const std::vector<uint8_t>& file_bytes) {
    Glb glb = parse_glb(file_bytes);
    AccessorReader reader{glb};
    VrmModel m;
    load_nodes(glb.doc, m);
    load_humanoid(glb.doc, m);
    load_springs(glb.doc, m);
    load_materials(glb.doc, m);
    load_images(glb, reader, m);
    load_meshes(glb, reader, m);
    for (auto& mat : m.materials) {
        auto valid = [&](int& t) { if (t >= (int)m.images.size() || (t >= 0 && m.images[t].rgba.empty())) t = -1; };
        valid(mat.base_texture);
        valid(mat.shade_texture);
        valid(mat.emissive_texture);
    }
    return m;
}

VrmModel load_vrm_file(const std::string& path_utf8) {
    std::vector<uint8_t> bytes;
#ifdef _WIN32
    const int wlen = MultiByteToWideChar(CP_UTF8, 0, path_utf8.c_str(), -1, nullptr, 0);
    std::wstring wpath(wlen > 0 ? wlen - 1 : 0, L'\0');
    if (wlen > 0) MultiByteToWideChar(CP_UTF8, 0, path_utf8.c_str(), -1, wpath.data(), wlen);
    std::ifstream f(wpath.c_str(), std::ios::binary);
#else
    std::ifstream f(path_utf8, std::ios::binary);
#endif
    if (!f) {
        throw std::runtime_error("Could not open " + path_utf8);
    }
    f.seekg(0, std::ios::end);
    const auto size = (size_t)f.tellg();
    f.seekg(0, std::ios::beg);
    bytes.resize(size);
    f.read((char*)bytes.data(), (std::streamsize)size);
    return load_vrm(bytes);
}

} // namespace vam
