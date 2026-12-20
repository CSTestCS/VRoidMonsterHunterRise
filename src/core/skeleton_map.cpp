#include "skeleton_map.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <functional>

namespace vam {
namespace {

enum class Side { None, Left, Right, Any };

struct NameInfo {
    std::string flat;                // lowercase, separators and side markers removed
    std::vector<std::string> tokens; // lowercase tokens (split on separators, camelCase and digits)
    Side side{Side::None};
    bool helper{false};
};

std::vector<std::string> tokenize(const std::string& s) {
    std::vector<std::string> out;
    std::string cur;
    auto flush = [&]() {
        if (!cur.empty()) {
            out.push_back(cur);
            cur.clear();
        }
    };
    for (size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (!std::isalnum((unsigned char)c)) {
            flush();
            continue;
        }
        const bool upper = std::isupper((unsigned char)c) != 0;
        const bool digit = std::isdigit((unsigned char)c) != 0;
        if (!cur.empty()) {
            const char prev = s[i - 1];
            const bool prev_lower = std::islower((unsigned char)prev) != 0;
            const bool prev_digit = std::isdigit((unsigned char)prev) != 0;
            if ((upper && prev_lower) || (digit != prev_digit)) {
                flush();
            }
        }
        cur.push_back((char)std::tolower((unsigned char)c));
    }
    flush();
    return out;
}

bool contains(const std::string& s, const char* sub) { return s.find(sub) != std::string::npos; }

NameInfo analyze(const std::string& name) {
    NameInfo info;
    const auto tokens = tokenize(name);

    for (const auto& t : tokens) {
        if (t == "l" || t == "left" || t == "lf" || t == "lft") {
            info.side = Side::Left;
            continue;
        }
        if (t == "r" || t == "right" || t == "rt" || t == "rgt") {
            info.side = Side::Right;
            continue;
        }
        info.tokens.push_back(t);
    }
    for (const auto& t : info.tokens) {
        info.flat += t;
    }

    static const char* helper_tokens[] = {
        "twist", "roll", "helper", "ik", "end", "nub", "adj", "null", "dummy", "const", "pole", "target", "offset", "socket",
        "attach", "wp", "weapon", "cloth", "skirt", "hair", "breast", "bust", "jiggle", "phys", "sim", "spring", "eye", "brow",
        "lip", "jaw", "tongue", "cheek", "ear", "mouth", "lid", "cape", "scarf", "tail", "belt", "bag", "sheath", "armor", "pad",
        "fur", "ribbon", "muscle", "deform", "corr", "aux", "sub", "tip", "top", "dmy", "ctrl", "look", "aim", "cam", "camera",
        "effect", "fx", "prop", "mantle", "coat", "hood", "bone"};
    for (const auto& t : info.tokens) {
        for (auto h : helper_tokens) {
            if (t == h) {
                info.helper = true;
            }
        }
    }
    if (contains(info.flat, "twist") || contains(info.flat, "helper") || contains(info.flat, "roll")) {
        info.helper = true;
    }
    return info;
}

bool flat_has(const NameInfo& n, std::initializer_list<const char*> list) {
    for (auto l : list) {
        if (contains(n.flat, l)) return true;
    }
    return false;
}

bool token_is(const NameInfo& n, std::initializer_list<const char*> list) {
    for (const auto& t : n.tokens) {
        for (auto l : list) {
            if (t == l) return true;
        }
    }
    return false;
}

bool is_finger(const NameInfo& n) {
    return flat_has(n, {"thumb", "index", "middle", "ring", "little", "pinky", "finger", "pinkie"});
}

class Mapper {
public:
    explicit Mapper(const std::vector<SkeletonJoint>& j) : m_joints{j} {
        m_info.reserve(j.size());
        for (const auto& x : j) m_info.push_back(analyze(x.name));
        m_depth.assign(j.size(), 0);
        m_children.resize(j.size());
        for (size_t i = 0; i < j.size(); ++i) {
            int d = 0;
            int p = j[i].parent;
            while (p >= 0 && p < (int)j.size() && d < 1024) {
                ++d;
                p = j[p].parent;
            }
            m_depth[i] = d;
            if (j[i].parent >= 0 && j[i].parent < (int)j.size()) {
                m_children[j[i].parent].push_back((int)i);
            }
        }
        m_map.fill(-1);
    }

    HumanMap run() {
        map_torso();
        map_limbs(Side::Left);
        map_limbs(Side::Right);
        map_fingers(Side::Left);
        map_fingers(Side::Right);
        fix_unsided_limbs();
        return m_map;
    }

private:
    using H = HumanBone;

    bool is_ancestor(int anc, int j) const {
        if (anc < 0 || j < 0) return false;
        int p = m_joints[j].parent;
        int guard = 0;
        while (p >= 0 && guard++ < 1024) {
            if (p == anc) return true;
            p = m_joints[p].parent;
        }
        return false;
    }

    std::vector<int> find(const std::function<bool(const NameInfo&)>& pred, Side side, bool allow_helper = false) const {
        std::vector<int> out;
        for (size_t i = 0; i < m_joints.size(); ++i) {
            const auto& n = m_info[i];
            if (!allow_helper && n.helper) continue;
            if (side != Side::Any && n.side != side) continue;
            if (pred(n)) out.push_back((int)i);
        }
        std::stable_sort(out.begin(), out.end(), [&](int a, int b) { return m_depth[a] < m_depth[b]; });
        return out;
    }

    int first(const std::vector<int>& v) const { return v.empty() ? -1 : v.front(); }

    void set(H b, int j) {
        if (j >= 0) m_map[(size_t)b] = j;
    }
    int get(H b) const { return m_map[(size_t)b]; }

    // Nearest non-helper ancestors of j (closest first), stopping at `stop` (exclusive).
    std::vector<int> major_ancestors(int j, int stop) const {
        std::vector<int> out;
        int p = m_joints[j].parent;
        int guard = 0;
        while (p >= 0 && p != stop && guard++ < 1024) {
            if (!m_info[p].helper) out.push_back(p);
            p = m_joints[p].parent;
        }
        return out;
    }

    void map_torso() {
        // Hips / pelvis
        auto hips = find([](const NameInfo& n) { return flat_has(n, {"hips", "pelvis"}) || token_is(n, {"hip", "cog"}); }, Side::None);
        if (hips.empty()) {
            hips = find([](const NameInfo& n) { return token_is(n, {"waist", "root", "center", "centre"}) && !flat_has(n, {"leg"}); }, Side::None);
            // choose the "root"-like joint that is an ancestor of legs; resolved later
        }
        set(H::Hips, first(hips));

        // Spine chain: anything spine-like under the hips, ordered by depth.
        auto spine = find([](const NameInfo& n) {
            return flat_has(n, {"spine", "chest", "torso", "back", "waist", "abdomen", "belly", "stomach", "body"}) && !flat_has(n, {"neck"});
        }, Side::None);
        std::vector<int> spine_chain;
        for (int s : spine) {
            if (get(H::Hips) >= 0 && !is_ancestor(get(H::Hips), s)) continue;
            if (s == get(H::Hips)) continue;
            spine_chain.push_back(s);
        }

        // Neck / head
        auto neck = find([](const NameInfo& n) { return flat_has(n, {"neck"}); }, Side::None);
        auto head = find([](const NameInfo& n) { return token_is(n, {"head"}) || n.flat == "head" || (flat_has(n, {"head"}) && n.flat.size() <= 6); }, Side::None);
        set(H::Neck, first(neck));
        set(H::Head, first(head));
        if (get(H::Head) < 0 && get(H::Neck) >= 0) {
            for (int c : m_children[get(H::Neck)]) {
                if (!m_info[c].helper) {
                    set(H::Head, c);
                    break;
                }
            }
        }

        // keep only spine joints that are ancestors of the neck/head (the real chain)
        const int top = get(H::Neck) >= 0 ? get(H::Neck) : get(H::Head);
        if (top >= 0) {
            std::vector<int> chain;
            for (int s : spine_chain) {
                if (is_ancestor(s, top)) chain.push_back(s);
            }
            if (!chain.empty()) spine_chain = chain;

            // If no hips were found by name: the hips are the nearest common ancestor of the head and the thighs,
            // approximated as the shallowest ancestor of the spine chain/head with >= 3 major children.
            if (get(H::Hips) < 0) {
                const int start = spine_chain.empty() ? top : spine_chain.front();
                auto anc = major_ancestors(start, -1);
                for (int a : anc) {
                    int major_children = 0;
                    for (int c : m_children[a]) {
                        if (!m_info[c].helper) ++major_children;
                    }
                    if (major_children >= 3) {
                        set(H::Hips, a);
                        break;
                    }
                }
                if (get(H::Hips) < 0 && !anc.empty()) set(H::Hips, anc.front());
            }
        }

        // Fallback spine chain: major ancestors between head/neck and hips
        if (spine_chain.empty() && top >= 0 && get(H::Hips) >= 0) {
            auto anc = major_ancestors(top, get(H::Hips));
            std::reverse(anc.begin(), anc.end());
            spine_chain = anc;
        }

        std::stable_sort(spine_chain.begin(), spine_chain.end(), [&](int a, int b) { return m_depth[a] < m_depth[b]; });
        spine_chain.erase(std::unique(spine_chain.begin(), spine_chain.end()), spine_chain.end());

        if (!spine_chain.empty()) {
            set(H::Spine, spine_chain.front());
        }
        if (spine_chain.size() >= 2) {
            set(H::Chest, spine_chain.back());
        }
        if (spine_chain.size() >= 3) {
            set(H::Chest, spine_chain[spine_chain.size() / 2]);
            set(H::UpperChest, spine_chain.back());
        }

        // The VRM side requires a spine; if the game has none, use the hips' child towards the head.
        if (get(H::Spine) < 0 && top >= 0 && get(H::Hips) >= 0) {
            auto anc = major_ancestors(top, get(H::Hips));
            if (!anc.empty()) set(H::Spine, anc.back());
        }
    }

    void map_limbs(Side side) {
        const bool left = side == Side::Left;
        const H shoulder = left ? H::LeftShoulder : H::RightShoulder;
        const H upper_arm = left ? H::LeftUpperArm : H::RightUpperArm;
        const H lower_arm = left ? H::LeftLowerArm : H::RightLowerArm;
        const H hand = left ? H::LeftHand : H::RightHand;
        const H upper_leg = left ? H::LeftUpperLeg : H::RightUpperLeg;
        const H lower_leg = left ? H::LeftLowerLeg : H::RightLowerLeg;
        const H foot = left ? H::LeftFoot : H::RightFoot;
        const H toes = left ? H::LeftToes : H::RightToes;

        auto by = [&](std::initializer_list<const char*> flat, std::initializer_list<const char*> tokens = {}) {
            std::vector<const char*> f{flat}, t{tokens};
            return first(find([f, t](const NameInfo& n) {
                if (is_finger(n)) return false;
                for (auto x : f) if (n.flat.find(x) != std::string::npos) return true;
                for (const auto& tok : n.tokens) for (auto x : t) if (tok == x) return true;
                return false;
            }, side));
        };

        // ---- arm ----
        int j_hand = by({"hand", "wrist", "palm"});
        int j_lower = by({"forearm", "lowerarm", "lowarm", "armlower", "elbow", "ulna", "arm2"});
        int j_upper = by({"upperarm", "uparm", "armupper", "humerus", "arm1"}, {"arm"});
        int j_shoulder = by({"clavicle", "shoulder", "collar", "clav", "scapula"});

        if (j_upper == j_lower) j_upper = -1;

        // Infer missing parts from the hierarchy above the hand.
        if (j_hand >= 0) {
            auto anc = major_ancestors(j_hand, get(H::Hips));
            // drop ancestors that are torso bones
            std::vector<int> limb;
            for (int a : anc) {
                if (m_info[a].side == Side::None && !m_info[a].helper) break;
                limb.push_back(a);
            }
            if (j_lower < 0 && !limb.empty()) j_lower = limb[0];
            if (j_upper < 0 && limb.size() >= 2) j_upper = limb[1];
            if (j_shoulder < 0 && limb.size() >= 3) j_shoulder = limb[2];
        }
        // Shoulder must be an ancestor of the upper arm
        if (j_shoulder >= 0 && j_upper >= 0 && !is_ancestor(j_shoulder, j_upper)) j_shoulder = -1;

        set(shoulder, j_shoulder);
        set(upper_arm, j_upper);
        set(lower_arm, j_lower);
        set(hand, j_hand);

        // ---- leg ----
        int j_foot = by({"foot", "ankle"});
        int j_toes = by({"toe", "ball"});
        int j_lower_leg = by({"shin", "calf", "knee", "lowerleg", "lowleg", "tibia", "leglower", "leg2", "crus"});
        int j_upper_leg = by({"thigh", "upperleg", "upleg", "femur", "legupper", "leg1"}, {"leg"});
        if (j_upper_leg == j_lower_leg) j_upper_leg = -1;

        if (j_foot >= 0) {
            auto anc = major_ancestors(j_foot, get(H::Hips));
            std::vector<int> limb;
            for (int a : anc) {
                if (m_info[a].side == Side::None && !m_info[a].helper) break;
                limb.push_back(a);
            }
            if (j_lower_leg < 0 && !limb.empty()) j_lower_leg = limb[0];
            if (j_upper_leg < 0 && limb.size() >= 2) j_upper_leg = limb[1];
        }
        if (j_toes >= 0 && j_foot >= 0 && !is_ancestor(j_foot, j_toes)) j_toes = -1;
        if (j_toes < 0 && j_foot >= 0) {
            for (int c : m_children[j_foot]) {
                if (!m_info[c].helper) {
                    j_toes = c;
                    break;
                }
            }
        }

        set(upper_leg, j_upper_leg);
        set(lower_leg, j_lower_leg);
        set(foot, j_foot);
        set(toes, j_toes);
    }

    void map_fingers(Side side) {
        const bool left = side == Side::Left;
        const int hand = get(left ? H::LeftHand : H::RightHand);
        if (hand < 0) return;

        struct FingerDef {
            int first_bone;
            std::initializer_list<const char*> names;
        };
        const int base = left ? (int)H::LeftThumbProximal : (int)H::RightThumbProximal;
        const FingerDef defs[] = {
            {base + 0, {"thumb", "finger0"}},
            {base + 3, {"index", "finger1", "pointer", "fore"}},
            {base + 6, {"middle", "finger2", "mid"}},
            {base + 9, {"ring", "finger3"}},
            {base + 12, {"little", "pinky", "pinkie", "finger4", "small"}},
        };
        for (const auto& d : defs) {
            std::vector<const char*> names{d.names};
            auto cands = find([names](const NameInfo& n) {
                for (auto x : names) if (n.flat.find(x) != std::string::npos) return true;
                return false;
            }, side);
            // keep only descendants of the hand, in hierarchy order
            std::vector<int> chain;
            for (int c : cands) {
                if (is_ancestor(hand, c)) chain.push_back(c);
            }
            if (chain.empty()) continue;
            // Follow the chain starting at the shallowest candidate through its descendants
            std::vector<int> ordered{chain.front()};
            for (size_t i = 1; i < chain.size() && ordered.size() < 3; ++i) {
                if (is_ancestor(ordered.back(), chain[i])) ordered.push_back(chain[i]);
            }
            for (size_t k = 0; k < ordered.size() && k < 3; ++k) {
                set((H)(d.first_bone + (int)k), ordered[k]);
            }
        }
    }

    // Skeletons without L/R markers in names (rare): nothing reliable to do; leave unmapped.
    void fix_unsided_limbs() {}

    const std::vector<SkeletonJoint>& m_joints;
    std::vector<NameInfo> m_info;
    std::vector<int> m_depth;
    std::vector<std::vector<int>> m_children;
    HumanMap m_map{};
};

} // namespace

HumanMap auto_map_skeleton(const std::vector<SkeletonJoint>& joints) {
    Mapper m{joints};
    return m.run();
}

void apply_overrides(HumanMap& map, const std::vector<SkeletonJoint>& joints,
                     const std::unordered_map<std::string, std::string>& overrides) {
    for (const auto& [bone, joint] : overrides) {
        const int b = human_bone_from_name(bone);
        if (b < 0) continue;
        if (joint.empty() || joint == "none" || joint == "-") {
            map[b] = -1;
            continue;
        }
        for (size_t i = 0; i < joints.size(); ++i) {
            if (joints[i].name == joint) {
                map[b] = (int)i;
                break;
            }
        }
    }
}

void swap_sides(HumanMap& map) {
    using H = HumanBone;
    auto sw = [&](H a, H b) { std::swap(map[(size_t)a], map[(size_t)b]); };
    sw(H::LeftShoulder, H::RightShoulder);
    sw(H::LeftUpperArm, H::RightUpperArm);
    sw(H::LeftLowerArm, H::RightLowerArm);
    sw(H::LeftHand, H::RightHand);
    sw(H::LeftUpperLeg, H::RightUpperLeg);
    sw(H::LeftLowerLeg, H::RightLowerLeg);
    sw(H::LeftFoot, H::RightFoot);
    sw(H::LeftToes, H::RightToes);
    for (int i = 0; i < 15; ++i) {
        sw((H)((int)H::LeftThumbProximal + i), (H)((int)H::RightThumbProximal + i));
    }
}

} // namespace vam
