#include "fbx.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <functional>
#include <map>
#include <stdexcept>
#include <unordered_map>

#include "../../third_party/stb_image.h" // implementation in vrm.cpp

#ifdef _WIN32
#include <windows.h>
#endif

namespace vam {
namespace {

// ---------------------------------------------------------------------------------------------
// Generic node tree (both encodings)
// ---------------------------------------------------------------------------------------------
struct Prop {
    char type{0}; // 'I' integer, 'D' number, 'S' string, 'R' raw bytes, 'i' integer array, 'd' number array, '*' ASCII array count
    int64_t i{0};
    double d{0};
    std::string s; // string or raw bytes
    std::vector<int64_t> ia;
    std::vector<double> da;

    double num() const { return type == 'I' ? (double)i : type == 'D' ? d : 0.0; }
    int64_t integer() const { return type == 'I' ? i : type == 'D' ? (int64_t)d : 0; }
};

struct Node {
    std::string name;
    std::vector<Prop> props;
    std::vector<Node> children;

    const Node* child(const char* n) const {
        for (const auto& c : children)
            if (c.name == n) return &c;
        return nullptr;
    }
    std::string str(size_t k) const { return k < props.size() && props[k].type == 'S' ? props[k].s : std::string{}; }
    int64_t integer(size_t k) const { return k < props.size() ? props[k].integer() : 0; }
    double num(size_t k) const { return k < props.size() ? props[k].num() : 0.0; }
    std::vector<double> numbers() const { // the node's array (or its numbers)
        if (!props.empty() && props[0].type == 'd') return props[0].da;
        if (!props.empty() && props[0].type == 'i') return std::vector<double>(props[0].ia.begin(), props[0].ia.end());
        std::vector<double> v;
        for (const auto& p : props)
            if (p.type == 'I' || p.type == 'D') v.push_back(p.num());
        return v;
    }
    std::vector<int64_t> integers() const {
        if (!props.empty() && props[0].type == 'i') return props[0].ia;
        if (!props.empty() && props[0].type == 'd') {
            std::vector<int64_t> v;
            for (double x : props[0].da) v.push_back((int64_t)std::llround(x));
            return v;
        }
        std::vector<int64_t> v;
        for (const auto& p : props)
            if (p.type == 'I' || p.type == 'D') v.push_back(p.integer());
        return v;
    }
};

// ---- binary ----
class BinaryReader {
public:
    BinaryReader(const std::vector<uint8_t>& b) : m_b(b) {}

    Node parse() {
        if (m_b.size() < 27) throw std::runtime_error("the file is too short to be an FBX file");
        std::memcpy(&m_version, &m_b[23], 4);
        m_wide = m_version >= 7500;
        Node root;
        size_t pos = 27;
        while (pos < m_b.size()) {
            Node n;
            const size_t end = read_node(pos, n);
            if (end == 0) break;
            root.children.push_back(std::move(n));
            pos = end;
        }
        return root;
    }
    uint32_t version() const { return m_version; }

private:
    const std::vector<uint8_t>& m_b;
    uint32_t m_version{0};
    bool m_wide{false};

    void need(size_t pos, size_t n) const {
        if (pos + n > m_b.size() || pos + n < pos) throw std::runtime_error("the FBX file is cut short or damaged");
    }
    template <typename T>
    T rd(size_t& pos) const {
        need(pos, sizeof(T));
        T v;
        std::memcpy(&v, &m_b[pos], sizeof(T));
        pos += sizeof(T);
        return v;
    }
    uint64_t rd_len(size_t& pos) const { return m_wide ? rd<uint64_t>(pos) : rd<uint32_t>(pos); }

    // returns the node's end offset (0 for the null record that ends a list)
    size_t read_node(size_t pos, Node& out) {
        const uint64_t end = rd_len(pos);
        const uint64_t nprops = rd_len(pos);
        const uint64_t plen = rd_len(pos);
        const uint8_t nlen = rd<uint8_t>(pos);
        if (end == 0) return 0;
        if (end > m_b.size() || end < pos) throw std::runtime_error("the FBX file is damaged (bad node size)");
        need(pos, nlen);
        out.name.assign((const char*)&m_b[pos], nlen);
        pos += nlen;
        const size_t props_end = pos + (size_t)plen;
        for (uint64_t k = 0; k < nprops && pos < props_end; ++k) out.props.push_back(read_prop(pos));
        pos = props_end;
        const size_t null_len = m_wide ? 25 : 13;
        while (pos + null_len <= end) {
            Node c;
            const size_t ce = read_node(pos, c);
            if (ce == 0) break;
            out.children.push_back(std::move(c));
            pos = ce;
        }
        return (size_t)end;
    }

    Prop read_prop(size_t& pos) {
        Prop p;
        const char t = (char)rd<uint8_t>(pos);
        switch (t) {
        case 'Y': p.type = 'I'; p.i = rd<int16_t>(pos); break;
        case 'C': p.type = 'I'; p.i = rd<uint8_t>(pos); break;
        case 'I': p.type = 'I'; p.i = rd<int32_t>(pos); break;
        case 'L': p.type = 'I'; p.i = rd<int64_t>(pos); break;
        case 'F': p.type = 'D'; p.d = rd<float>(pos); break;
        case 'D': p.type = 'D'; p.d = rd<double>(pos); break;
        case 'S':
        case 'R': {
            const uint32_t n = rd<uint32_t>(pos);
            need(pos, n);
            p.type = t;
            p.s.assign((const char*)&m_b[pos], n);
            pos += n;
            break;
        }
        case 'f': case 'd': case 'l': case 'i': case 'b': {
            const uint32_t count = rd<uint32_t>(pos);
            const uint32_t enc = rd<uint32_t>(pos);
            const uint32_t clen = rd<uint32_t>(pos);
            need(pos, clen);
            const size_t elem = (t == 'd' || t == 'l') ? 8 : (t == 'b' ? 1 : 4);
            std::vector<uint8_t> raw;
            if (enc == 1) {
                int outlen = 0;
                char* dec = stbi_zlib_decode_malloc_guesssize_headerflag((const char*)&m_b[pos], (int)clen, (int)(count * elem + 1), &outlen, 1);
                if (dec == nullptr || (size_t)outlen < count * elem) {
                    if (dec) free(dec);
                    throw std::runtime_error("a compressed array in the FBX file could not be unpacked");
                }
                raw.assign((uint8_t*)dec, (uint8_t*)dec + count * elem);
                free(dec);
            } else {
                if ((size_t)clen < count * elem) throw std::runtime_error("the FBX file is damaged (short array)");
                raw.assign(&m_b[pos], &m_b[pos] + count * elem);
            }
            pos += clen;
            if (t == 'f' || t == 'd') {
                p.type = 'd';
                p.da.resize(count);
                for (uint32_t k = 0; k < count; ++k) {
                    if (t == 'f') {
                        float v;
                        std::memcpy(&v, &raw[k * 4], 4);
                        p.da[k] = v;
                    } else {
                        std::memcpy(&p.da[k], &raw[k * 8], 8);
                    }
                }
            } else {
                p.type = 'i';
                p.ia.resize(count);
                for (uint32_t k = 0; k < count; ++k) {
                    if (t == 'l') {
                        std::memcpy(&p.ia[k], &raw[k * 8], 8);
                    } else if (t == 'i') {
                        int32_t v;
                        std::memcpy(&v, &raw[k * 4], 4);
                        p.ia[k] = v;
                    } else {
                        p.ia[k] = raw[k];
                    }
                }
            }
            break;
        }
        default: throw std::runtime_error(std::string{"the FBX file has an unknown property type '"} + t + "'");
        }
        return p;
    }
};

// ---- ASCII ----
class AsciiReader {
public:
    AsciiReader(const std::vector<uint8_t>& b) : m_s((const char*)b.data(), b.size()) {}

    Node parse() {
        Node root;
        while (true) {
            skip_ws();
            if (m_p >= m_s.size()) break;
            if (m_s[m_p] == '}') { ++m_p; continue; } // stray
            Node n;
            if (!read_node(n)) break;
            root.children.push_back(std::move(n));
        }
        return root;
    }

private:
    std::string m_s;
    size_t m_p{0};

    void skip_ws() {
        while (m_p < m_s.size()) {
            const char c = m_s[m_p];
            if (c == ';') {
                while (m_p < m_s.size() && m_s[m_p] != '\n') ++m_p;
            } else if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                ++m_p;
            } else {
                break;
            }
        }
    }

    bool read_node(Node& n) {
        // name ':'
        const size_t start = m_p;
        while (m_p < m_s.size() && m_s[m_p] != ':' && m_s[m_p] != '\n' && m_s[m_p] != '{' && m_s[m_p] != '}') ++m_p;
        if (m_p >= m_s.size() || m_s[m_p] != ':') {
            // not a node line: skip it
            while (m_p < m_s.size() && m_s[m_p] != '\n') ++m_p;
            return m_p < m_s.size();
        }
        n.name = trim(m_s.substr(start, m_p - start));
        ++m_p;
        // properties up to the end of the line (strings may not span lines) or '{'
        while (true) {
            while (m_p < m_s.size() && (m_s[m_p] == ' ' || m_s[m_p] == '\t' || m_s[m_p] == '\r')) ++m_p;
            if (m_p >= m_s.size()) break;
            const char c = m_s[m_p];
            if (c == '\n' || c == ';') {
                // a property list may go on after a trailing comma on the next line
                size_t q = m_p;
                bool comma_before = false;
                for (size_t k = m_p; k > start; --k) {
                    const char b = m_s[k - 1];
                    if (b == ' ' || b == '\t' || b == '\r') continue;
                    comma_before = b == ',';
                    break;
                }
                if (comma_before) {
                    skip_ws();
                    continue;
                }
                m_p = q;
                break;
            }
            if (c == ',') {
                ++m_p;
                continue;
            }
            if (c == '{') break;
            if (c == '}') break;
            n.props.push_back(read_value());
        }
        skip_ws();
        if (m_p < m_s.size() && m_s[m_p] == '{') {
            ++m_p;
            while (true) {
                skip_ws();
                if (m_p >= m_s.size()) break;
                if (m_s[m_p] == '}') {
                    ++m_p;
                    break;
                }
                Node c;
                if (!read_node(c)) break;
                if (!c.name.empty()) n.children.push_back(std::move(c));
            }
        }
        // "Name: *N { a: v, v, ... }" -> an array
        if (!n.props.empty() && n.props[0].type == '*') {
            Prop arr;
            arr.type = 'd';
            if (const Node* a = n.child("a")) {
                bool all_int = true;
                for (const auto& p : a->props) {
                    arr.da.push_back(p.num());
                    if (p.type != 'I') all_int = false;
                }
                if (all_int) {
                    arr.type = 'i';
                    for (const auto& p : a->props) arr.ia.push_back(p.i);
                    arr.da.clear();
                }
            }
            n.props.assign(1, arr);
            n.children.clear();
        }
        return true;
    }

    Prop read_value() {
        Prop p;
        const char c = m_s[m_p];
        if (c == '"') {
            ++m_p;
            const size_t s0 = m_p;
            while (m_p < m_s.size() && m_s[m_p] != '"') ++m_p;
            p.type = 'S';
            p.s = m_s.substr(s0, m_p - s0);
            if (m_p < m_s.size()) ++m_p;
            // the binary encoding's "name\x00\x01class" is "class::name" here
            const size_t sep = p.s.find("::");
            if (sep != std::string::npos) p.s = p.s.substr(sep + 2) + std::string("\x00\x01", 2) + p.s.substr(0, sep);
            return p;
        }
        if (c == '*') {
            ++m_p;
            p.type = '*';
            p.i = std::strtoll(m_s.c_str() + m_p, nullptr, 10);
            while (m_p < m_s.size() && std::isdigit((unsigned char)m_s[m_p])) ++m_p;
            return p;
        }
        const size_t s0 = m_p;
        while (m_p < m_s.size() && m_s[m_p] != ',' && m_s[m_p] != '\n' && m_s[m_p] != '\r' && m_s[m_p] != '{' && m_s[m_p] != '}' &&
               m_s[m_p] != ';')
            ++m_p;
        const std::string tok = trim(m_s.substr(s0, m_p - s0));
        char* e = nullptr;
        const double v = std::strtod(tok.c_str(), &e);
        if (!tok.empty() && e && *e == 0) {
            if (tok.find_first_of(".eE") == std::string::npos) {
                p.type = 'I';
                p.i = std::strtoll(tok.c_str(), nullptr, 10);
            } else {
                p.type = 'D';
                p.d = v;
            }
        } else {
            p.type = 'S';
            p.s = tok;
        }
        return p;
    }

    static std::string trim(const std::string& s) {
        size_t a = 0, b = s.size();
        while (a < b && std::isspace((unsigned char)s[a])) ++a;
        while (b > a && std::isspace((unsigned char)s[b - 1])) --b;
        return s.substr(a, b - a);
    }
};

// ---------------------------------------------------------------------------------------------
// Scene
// ---------------------------------------------------------------------------------------------
std::string object_name(const std::string& s) {
    const size_t k = s.find(std::string("\x00\x01", 2));
    return k == std::string::npos ? s : s.substr(0, k);
}

// Properties70 / Properties60 values by name
struct Props {
    std::map<std::string, const Node*> p;
    explicit Props(const Node* obj) {
        if (!obj) return;
        const Node* list = obj->child("Properties70");
        if (!list) list = obj->child("Properties60");
        if (!list) return;
        for (const auto& c : list->children)
            if ((c.name == "P" || c.name == "Property") && !c.props.empty()) p[c.str(0)] = &c;
    }
    // the values start after name, type, label (and flags in Properties70)
    std::vector<double> values(const std::string& n) const {
        auto it = p.find(n);
        if (it == p.end()) return {};
        std::vector<double> v;
        const Node& c = *it->second;
        for (size_t k = 1; k < c.props.size(); ++k)
            if (c.props[k].type == 'I' || c.props[k].type == 'D') v.push_back(c.props[k].num());
        return v;
    }
    Vec3 vec3(const std::string& n, Vec3 def) const {
        const auto v = values(n);
        return v.size() >= 3 ? Vec3{(float)v[0], (float)v[1], (float)v[2]} : def;
    }
    double number(const std::string& n, double def) const {
        const auto v = values(n);
        return v.empty() ? def : v[0];
    }
    bool has(const std::string& n) const { return p.count(n) != 0; }
};

const float kDeg = 3.14159265358979f / 180.0f;

Mat4 euler(const Vec3& deg, int order) {
    const Quat qx = Quat::axis_angle({1, 0, 0}, deg.x * kDeg);
    const Quat qy = Quat::axis_angle({0, 1, 0}, deg.y * kDeg);
    const Quat qz = Quat::axis_angle({0, 0, 1}, deg.z * kDeg);
    Quat q;
    switch (order) { // "XYZ": X is applied first
    case 1: q = qy * qz * qx; break; // XZY
    case 2: q = qx * qz * qy; break; // YZX
    case 3: q = qz * qx * qy; break; // YXZ
    case 4: q = qy * qx * qz; break; // ZXY
    case 5: q = qx * qy * qz; break; // ZYX
    default: q = qz * qy * qx; break; // XYZ
    }
    return Mat4::rotation(normalize(q));
}

float srgb_to_linear(double c) {
    c = std::clamp(c, 0.0, 1.0);
    return (float)(c <= 0.04045 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4));
}

std::vector<uint8_t> read_file(const std::string& path_utf8) {
    std::vector<uint8_t> bytes;
#ifdef _WIN32
    const int wlen = MultiByteToWideChar(CP_UTF8, 0, path_utf8.c_str(), -1, nullptr, 0);
    std::wstring wpath(wlen > 0 ? wlen - 1 : 0, L'\0');
    if (wlen > 0) MultiByteToWideChar(CP_UTF8, 0, path_utf8.c_str(), -1, wpath.data(), wlen);
    std::ifstream f(wpath.c_str(), std::ios::binary);
#else
    std::ifstream f(path_utf8, std::ios::binary);
#endif
    if (!f) return bytes;
    f.seekg(0, std::ios::end);
    const auto size = (size_t)f.tellg();
    f.seekg(0, std::ios::beg);
    bytes.resize(size);
    f.read((char*)bytes.data(), (std::streamsize)size);
    return bytes;
}

std::vector<uint8_t> base64(const std::string& s) {
    std::vector<uint8_t> out;
    uint32_t acc = 0;
    int bits = 0;
    for (char c : s) {
        int v;
        if (c >= 'A' && c <= 'Z') v = c - 'A';
        else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
        else if (c >= '0' && c <= '9') v = c - '0' + 52;
        else if (c == '+') v = 62;
        else if (c == '/') v = 63;
        else continue;
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back((uint8_t)(acc >> bits));
        }
    }
    return out;
}

std::string base_name(const std::string& p) {
    const size_t k = p.find_last_of("/\\");
    return k == std::string::npos ? p : p.substr(k + 1);
}

} // namespace

WeaponModel load_fbx(const std::vector<uint8_t>& bytes, const std::string& dir) {
    static const char kMagic[] = "Kaydara FBX Binary  ";
    Node root;
    uint32_t version = 0;
    if (bytes.size() >= 20 && std::memcmp(bytes.data(), kMagic, 20) == 0) {
        BinaryReader r(bytes);
        root = r.parse();
        version = r.version();
    } else {
        AsciiReader r(bytes);
        root = r.parse();
        if (const Node* h = root.child("FBXHeaderExtension"))
            if (const Node* v = h->child("FBXVersion")) version = (uint32_t)v->integer(0);
        if (root.child("Objects") == nullptr) throw std::runtime_error("this is not an FBX file");
    }
    if (version != 0 && version < 7000)
        throw std::runtime_error("FBX version " + std::to_string(version) + " is too old: export it again as FBX 7 (2011 or newer)");
    const Node* objects = root.child("Objects");
    const Node* conns = root.child("Connections");
    if (objects == nullptr) throw std::runtime_error("the FBX file has no objects");

    WeaponModel out;
    // axes and units
    Mat4 axes = Mat4::identity();
    float unit = 0.01f; // centimeters
    if (const Node* gs = root.child("GlobalSettings")) {
        const Props gp(gs);
        const int up = (int)gp.number("UpAxis", 1), up_s = (int)gp.number("UpAxisSign", 1);
        const int front = (int)gp.number("FrontAxis", 2), front_s = (int)gp.number("FrontAxisSign", 1);
        const int coord = (int)gp.number("CoordAxis", 0), coord_s = (int)gp.number("CoordAxisSign", 1);
        if (up >= 0 && up < 3 && front >= 0 && front < 3 && coord >= 0 && coord < 3 && up != front && up != coord && front != coord) {
            for (float& v : axes.m) v = 0;
            axes.at(3, 3) = 1;
            axes.at(coord, 0) = coord_s < 0 ? -1.0f : 1.0f; // new x
            axes.at(up, 1) = up_s < 0 ? -1.0f : 1.0f;       // new y
            axes.at(front, 2) = front_s < 0 ? -1.0f : 1.0f; // new z
        }
        const double usf = gp.number("UnitScaleFactor", 1.0);
        if (usf > 0) unit = (float)(usf / 100.0);
    }

    // objects by id
    std::unordered_map<int64_t, const Node*> by_id;
    for (const auto& o : objects->children)
        if (!o.props.empty()) by_id[o.props[0].integer()] = &o;
    // connections: child -> parents, parent -> children (in order)
    struct Conn {
        int64_t child, parent;
        std::string prop;
    };
    std::vector<Conn> cs;
    if (conns)
        for (const auto& c : conns->children) {
            if (c.name != "C" && c.name != "Connect") continue;
            if (c.props.size() < 3) continue;
            cs.push_back({c.props[1].integer(), c.props[2].integer(), c.str(3)});
        }
    auto parents_of = [&](int64_t id, const char* kind) {
        std::vector<const Node*> v;
        for (const auto& c : cs)
            if (c.child == id)
                if (auto it = by_id.find(c.parent); it != by_id.end() && it->second->name == kind) v.push_back(it->second);
        return v;
    };
    auto children_of = [&](int64_t id, const char* kind, std::vector<std::string>* props = nullptr) {
        std::vector<const Node*> v;
        for (const auto& c : cs)
            if (c.parent == id)
                if (auto it = by_id.find(c.child); it != by_id.end() && it->second->name == kind) {
                    v.push_back(it->second);
                    if (props) props->push_back(c.prop);
                }
        return v;
    };

    // model world transforms (with the FBX pivot / offset chain)
    std::unordered_map<const Node*, Mat4> world_cache;
    std::function<Mat4(const Node*, int)> model_world = [&](const Node* m, int depth) -> Mat4 {
        if (auto it = world_cache.find(m); it != world_cache.end()) return it->second;
        const Props p(m);
        const int order = (int)p.number("RotationOrder", 0);
        const Vec3 t = p.vec3("Lcl Translation", {0, 0, 0});
        const Vec3 r = p.vec3("Lcl Rotation", {0, 0, 0});
        const Vec3 s = p.vec3("Lcl Scaling", {1, 1, 1});
        const Vec3 roff = p.vec3("RotationOffset", {0, 0, 0}), rp = p.vec3("RotationPivot", {0, 0, 0});
        const Vec3 soff = p.vec3("ScalingOffset", {0, 0, 0}), sp = p.vec3("ScalingPivot", {0, 0, 0});
        const Mat4 pre = euler(p.vec3("PreRotation", {0, 0, 0}), 0);
        const Mat4 post = euler(p.vec3("PostRotation", {0, 0, 0}), 0);
        Mat4 local = Mat4::translation(t) * Mat4::translation(roff) * Mat4::translation(rp) * pre * euler(r, order) * post.inverse() *
                     Mat4::translation(-rp) * Mat4::translation(soff) * Mat4::translation(sp) * Mat4::scale(s) * Mat4::translation(-sp);
        Mat4 w = local;
        if (depth < 64) {
            const auto ps = parents_of(m->props[0].integer(), "Model");
            if (!ps.empty()) w = model_world(ps[0], depth + 1) * local;
        }
        world_cache[m] = w;
        return w;
    };

    // materials and textures (shared between meshes)
    std::unordered_map<const Node*, int> mat_index;
    std::unordered_map<std::string, int> image_by_key;
    auto load_image = [&](const Node* tex) -> int {
        const auto vids = children_of(tex->props[0].integer(), "Video");
        std::vector<uint8_t> data;
        std::string fname;
        for (const char* key : {"RelativeFilename", "FileName", "Filename"})
            if (const Node* f = tex->child(key); f && !f->str(0).empty()) {
                fname = f->str(0);
                break;
            }
        for (const Node* v : vids) {
            if (const Node* c = v->child("Content")) {
                for (const auto& p : c->props) {
                    if (p.type == 'R' && p.s.size() > 8) data.assign(p.s.begin(), p.s.end());
                    else if (p.type == 'S' && p.s.size() > 8) {
                        const auto d = base64(p.s);
                        data.insert(data.end(), d.begin(), d.end());
                    }
                }
            }
            if (fname.empty())
                for (const char* key : {"RelativeFilename", "Filename", "FileName"})
                    if (const Node* f = v->child(key); f && !f->str(0).empty()) {
                        fname = f->str(0);
                        break;
                    }
            if (!data.empty()) break;
        }
        const std::string key = data.empty() ? "file:" + fname : "embedded:" + std::to_string(tex->props[0].integer());
        if (auto it = image_by_key.find(key); it != image_by_key.end()) return it->second;
        if (data.empty() && !fname.empty()) {
            std::string f = fname;
            std::replace(f.begin(), f.end(), '\\', '/');
            const std::string sep = dir.empty() ? "" : "/";
            for (const std::string& cand : {dir + sep + f, dir + sep + base_name(f), dir + sep + "textures/" + base_name(f), f}) {
                data = read_file(cand);
                if (!data.empty()) break;
            }
            if (data.empty()) out.notes.push_back("texture not found: " + base_name(fname) + " (put it next to the .fbx file)");
        }
        int idx = -1;
        if (!data.empty()) {
            int w = 0, h = 0, n = 0;
            stbi_uc* px = stbi_load_from_memory(data.data(), (int)data.size(), &w, &h, &n, 4);
            if (px) {
                VrmImage im;
                im.width = w;
                im.height = h;
                im.rgba.assign(px, px + (size_t)w * h * 4);
                stbi_image_free(px);
                out.images.push_back(std::move(im));
                idx = (int)out.images.size() - 1;
            } else {
                out.notes.push_back("texture could not be read (only PNG, JPEG, TGA and BMP are supported): " + base_name(fname));
            }
        }
        image_by_key[key] = idx;
        return idx;
    };
    auto material_for = [&](const Node* mat) -> int {
        if (mat == nullptr) {
            if (auto it = mat_index.find(nullptr); it != mat_index.end()) return it->second;
            VrmMaterial m;
            m.name = "default";
            m.base_color[0] = m.base_color[1] = m.base_color[2] = 0.6f;
            m.double_sided = true;
            m.mtoon = false;
            out.materials.push_back(m);
            return mat_index[nullptr] = (int)out.materials.size() - 1;
        }
        if (auto it = mat_index.find(mat); it != mat_index.end()) return it->second;
        const Props p(mat);
        VrmMaterial m;
        m.name = object_name(mat->str(1));
        if (m.name.empty()) m.name = "material " + std::to_string(out.materials.size() + 1);
        Vec3 dc = p.vec3("DiffuseColor", p.vec3("Diffuse", {0.8f, 0.8f, 0.8f}));
        std::vector<std::string> props;
        const auto texs = children_of(mat->props[0].integer(), "Texture", &props);
        const Node* diffuse_tex = nullptr;
        for (size_t k = 0; k < texs.size(); ++k)
            if (props[k] == "DiffuseColor" || props[k] == "Diffuse" || props[k] == "Maya|baseColor" || props[k] == "3dsMax|Parameters|base_color_map")
                diffuse_tex = texs[k];
        if (!diffuse_tex) {
            for (size_t k = 0; k < texs.size(); ++k) {
                const std::string& pr = props[k];
                if (pr.find("Normal") == std::string::npos && pr.find("Bump") == std::string::npos && pr.find("Specular") == std::string::npos &&
                    pr.find("Emissive") == std::string::npos && pr.find("Reflection") == std::string::npos && pr.find("Transparent") == std::string::npos)
                    diffuse_tex = texs[k];
                if (diffuse_tex) break;
            }
        }
        if (diffuse_tex) {
            m.base_texture = load_image(diffuse_tex);
            if (m.base_texture >= 0) dc = {1, 1, 1}; // the texture carries the colour
        }
        m.base_color[0] = srgb_to_linear(dc.x);
        m.base_color[1] = srgb_to_linear(dc.y);
        m.base_color[2] = srgb_to_linear(dc.z);
        double opacity = p.number("Opacity", 1.0);
        if (!p.has("Opacity") && p.has("TransparencyFactor") && p.has("TransparentColor")) {
            const Vec3 tc = p.vec3("TransparentColor", {0, 0, 0});
            const double tf = p.number("TransparencyFactor", 0.0);
            if (tc.x + tc.y + tc.z > 0.0f) opacity = 1.0 - tf * (tc.x + tc.y + tc.z) / 3.0;
        }
        m.base_color[3] = (float)std::clamp(opacity, 0.0, 1.0);
        const Vec3 ec = p.vec3("EmissiveColor", {0, 0, 0});
        const float ef = (float)p.number("EmissiveFactor", 1.0);
        m.emissive[0] = srgb_to_linear(ec.x) * ef;
        m.emissive[1] = srgb_to_linear(ec.y) * ef;
        m.emissive[2] = srgb_to_linear(ec.z) * ef;
        m.alpha_mode = m.base_color[3] < 0.99f ? AlphaMode::Blend : AlphaMode::Opaque;
        if (m.alpha_mode == AlphaMode::Opaque && m.base_texture >= 0) {
            const auto& im = out.images[m.base_texture];
            size_t cut = 0;
            for (size_t k = 3; k < im.rgba.size(); k += 4) cut += im.rgba[k] < 128 ? 1 : 0;
            if (cut > 0) {
                m.alpha_mode = AlphaMode::Mask;
                m.alpha_cutoff = 0.5f;
            }
        }
        // the shadow side: the same colour, darker (used by the toon shading presets)
        m.shade_texture = m.base_texture;
        for (int k = 0; k < 3; ++k) m.shade_color[k] = m.base_color[k] * 0.45f;
        m.render_queue = m.alpha_mode == AlphaMode::Blend ? 3000 : (m.alpha_mode == AlphaMode::Mask ? 2450 : 2000);
        m.z_write = m.alpha_mode != AlphaMode::Blend;
        m.double_sided = true; // weapons are often made of single-sided cards and open shapes
        m.mtoon = false;
        m.shading_toony = 0.5f;
        out.materials.push_back(m);
        return mat_index[mat] = (int)out.materials.size() - 1;
    };

    // meshes
    const Mat4 to_game = Mat4::scale(unit) * axes;
    float det;
    {
        const Mat4& a = axes;
        det = a.at(0, 0) * (a.at(1, 1) * a.at(2, 2) - a.at(2, 1) * a.at(1, 2)) - a.at(1, 0) * (a.at(0, 1) * a.at(2, 2) - a.at(2, 1) * a.at(0, 2)) +
              a.at(2, 0) * (a.at(0, 1) * a.at(1, 2) - a.at(1, 1) * a.at(0, 2));
    }
    std::map<std::pair<const Node*, int>, size_t> prim_of; // (model, material index) -> primitive
    bool first_vertex = true;
    size_t meshes = 0;
    for (const auto& obj : objects->children) {
        if (obj.name != "Geometry" || obj.props.empty()) continue;
        if (obj.props.size() >= 3 && obj.str(2) != "Mesh") continue; // shapes (blend shapes), NURBS ...
        const Node* vn = obj.child("Vertices");
        const Node* pn = obj.child("PolygonVertexIndex");
        if (!vn || !pn) continue;
        const auto verts = vn->numbers();
        const auto poly = pn->integers();
        if (verts.size() < 9 || poly.size() < 3) continue;
        const auto models = parents_of(obj.props[0].integer(), "Model");
        if (models.empty()) continue;
        ++meshes;

        // layer elements
        auto layer = [&](const char* name, const char* data_name, const char* index_name, std::vector<double>& data, std::vector<int64_t>& index,
                         std::string& mapping, std::string& ref) {
            const Node* le = obj.child(name);
            if (!le) return false;
            if (const Node* d = le->child(data_name)) data = d->numbers();
            if (const Node* d = le->child(index_name)) index = d->integers();
            if (const Node* d = le->child("MappingInformationType")) mapping = d->str(0);
            if (const Node* d = le->child("ReferenceInformationType")) ref = d->str(0);
            return !data.empty();
        };
        std::vector<double> nrm, uv;
        std::vector<int64_t> nrm_i, uv_i;
        std::string nrm_map, nrm_ref, uv_map, uv_ref;
        const bool has_n = layer("LayerElementNormal", "Normals", "NormalsIndex", nrm, nrm_i, nrm_map, nrm_ref);
        const bool has_uv = layer("LayerElementUV", "UV", "UVIndex", uv, uv_i, uv_map, uv_ref);
        std::vector<int64_t> pmat;
        std::string mat_map = "AllSame";
        if (const Node* le = obj.child("LayerElementMaterial")) {
            if (const Node* d = le->child("Materials")) pmat = d->integers();
            if (const Node* d = le->child("MappingInformationType")) mat_map = d->str(0);
        }
        // which element of a layer belongs to polygon vertex pv (of control point cp, polygon pi)
        auto element = [](const std::string& map, const std::string& ref, const std::vector<int64_t>& index, size_t pv, int64_t cp, size_t pi) -> int64_t {
            int64_t e;
            if (map == "ByPolygonVertex") e = (int64_t)pv;
            else if (map == "ByVertice" || map == "ByVertex" || map == "ByControlPoint") e = cp;
            else if (map == "ByPolygon") e = (int64_t)pi;
            else e = 0; // AllSame
            if (ref == "IndexToDirect" || ref == "Index") e = (e >= 0 && (size_t)e < index.size()) ? index[(size_t)e] : -1;
            return e;
        };

        for (const Node* model : models) {
            const Mat4 world = to_game * model_world(model, 0);
            const Props mp(model);
            const Mat4 geo = Mat4::translation(mp.vec3("GeometricTranslation", {0, 0, 0})) * euler(mp.vec3("GeometricRotation", {0, 0, 0}), 0) *
                             Mat4::scale(mp.vec3("GeometricScaling", {1, 1, 1}));
            const Mat4 m = world * geo;
            Mat4 nm = m.inverse();
            {
                Mat4 t;
                for (int c = 0; c < 4; ++c)
                    for (int r = 0; r < 4; ++r) t.at(c, r) = nm.at(r, c);
                nm = t; // inverse transpose for normals
            }
            const float mdet = m.at(0, 0) * (m.at(1, 1) * m.at(2, 2) - m.at(2, 1) * m.at(1, 2)) -
                               m.at(1, 0) * (m.at(0, 1) * m.at(2, 2) - m.at(2, 1) * m.at(0, 2)) +
                               m.at(2, 0) * (m.at(0, 1) * m.at(1, 2) - m.at(1, 1) * m.at(0, 2));
            const bool flip = mdet < 0.0f;
            (void)det;
            const auto mats = children_of(model->props[0].integer(), "Material");

            size_t pv0 = 0, pi = 0;
            std::vector<size_t> pvs;
            for (size_t k = 0; k < poly.size(); ++k) {
                pvs.push_back(k);
                if (poly[k] >= 0) continue;
                // polygon pi: polygon vertices pv0..k
                int slot = 0;
                if (!pmat.empty()) slot = (int)(mat_map == "AllSame" ? pmat[0] : (pi < pmat.size() ? pmat[pi] : 0));
                const Node* mat = (slot >= 0 && (size_t)slot < mats.size()) ? mats[(size_t)slot] : (mats.empty() ? nullptr : mats[0]);
                const int mi = material_for(mat);
                auto key = std::make_pair(model, mi);
                size_t prim;
                if (auto it = prim_of.find(key); it != prim_of.end()) prim = it->second;
                else {
                    out.primitives.push_back({});
                    out.primitives.back().material = mi;
                    prim = prim_of[key] = out.primitives.size() - 1;
                }
                auto& P = out.primitives[prim];
                std::vector<uint32_t> ids;
                for (size_t pv : pvs) {
                    int64_t cp = poly[pv] < 0 ? ~poly[pv] : poly[pv];
                    if (cp < 0 || (size_t)cp * 3 + 2 >= verts.size()) cp = 0;
                    VrmVertex v{};
                    const Vec3 lp{(float)verts[(size_t)cp * 3], (float)verts[(size_t)cp * 3 + 1], (float)verts[(size_t)cp * 3 + 2]};
                    const Vec3 wp = m.transform_point(lp);
                    v.pos[0] = wp.x;
                    v.pos[1] = wp.y;
                    v.pos[2] = wp.z;
                    if (has_n) {
                        const int64_t e = element(nrm_map, nrm_ref, nrm_i, pv, cp, pi);
                        if (e >= 0 && (size_t)e * 3 + 2 < nrm.size()) {
                            const Vec3 n = normalize(nm.transform_dir({(float)nrm[(size_t)e * 3], (float)nrm[(size_t)e * 3 + 1], (float)nrm[(size_t)e * 3 + 2]}));
                            v.normal[0] = n.x;
                            v.normal[1] = n.y;
                            v.normal[2] = n.z;
                        }
                    }
                    if (has_uv) {
                        const int64_t e = element(uv_map, uv_ref, uv_i, pv, cp, pi);
                        if (e >= 0 && (size_t)e * 2 + 1 < uv.size()) {
                            v.uv[0] = (float)uv[(size_t)e * 2];
                            v.uv[1] = 1.0f - (float)uv[(size_t)e * 2 + 1];
                        }
                    }
                    v.weights[0] = 1.0f;
                    if (first_vertex) {
                        out.bounds_min = out.bounds_max = wp;
                        first_vertex = false;
                    }
                    out.bounds_min = {std::min(out.bounds_min.x, wp.x), std::min(out.bounds_min.y, wp.y), std::min(out.bounds_min.z, wp.z)};
                    out.bounds_max = {std::max(out.bounds_max.x, wp.x), std::max(out.bounds_max.y, wp.y), std::max(out.bounds_max.z, wp.z)};
                    ids.push_back((uint32_t)P.vertices.size());
                    P.vertices.push_back(v);
                }
                // fan
                for (size_t t = 1; t + 1 < ids.size(); ++t) {
                    if (flip) {
                        P.indices.insert(P.indices.end(), {ids[0], ids[t + 1], ids[t]});
                    } else {
                        P.indices.insert(P.indices.end(), {ids[0], ids[t], ids[t + 1]});
                    }
                    ++out.triangles;
                }
                if (!has_n) { // flat normals
                    Vec3 n{0, 0, 0};
                    for (size_t t = 1; t + 1 < ids.size(); ++t) {
                        const auto& a = P.vertices[ids[0]].pos;
                        const auto& b = P.vertices[ids[t]].pos;
                        const auto& c = P.vertices[ids[t + 1]].pos;
                        n = n + cross(Vec3{b[0] - a[0], b[1] - a[1], b[2] - a[2]}, Vec3{c[0] - a[0], c[1] - a[1], c[2] - a[2]});
                    }
                    n = normalize(flip ? -n : n);
                    for (uint32_t id : ids) {
                        P.vertices[id].normal[0] = n.x;
                        P.vertices[id].normal[1] = n.y;
                        P.vertices[id].normal[2] = n.z;
                    }
                }
                pvs.clear();
                pv0 = k + 1;
                ++pi;
            }
            (void)pv0;
        }
    }
    // primitives with nothing in them
    out.primitives.erase(std::remove_if(out.primitives.begin(), out.primitives.end(), [](const VrmPrimitive& p) { return p.indices.empty(); }),
                         out.primitives.end());
    if (out.primitives.empty()) throw std::runtime_error(meshes ? "the FBX file's meshes have no polygons" : "the FBX file has no meshes");
    return out;
}

WeaponModel load_fbx_file(const std::string& path_utf8) {
    const auto bytes = read_file(path_utf8);
    if (bytes.empty()) throw std::runtime_error("Could not open " + path_utf8);
    std::string dir = path_utf8;
    const size_t k = dir.find_last_of("/\\");
    dir = k == std::string::npos ? std::string{} : dir.substr(0, k);
    WeaponModel m = load_fbx(bytes, dir);
    m.file = base_name(path_utf8);
    return m;
}

} // namespace vam
