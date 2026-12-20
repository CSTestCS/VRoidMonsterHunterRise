#include "skeleton_map.hpp"

#include <cmath>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <unordered_map>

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

bool mapping_plausible(const HumanMap& map, const std::vector<SkeletonJoint>& joints, std::string* why) {
    using H = HumanBone;
    auto fail = [&](const std::string& w) {
        if (why) *why = w;
        return false;
    };
    const H required[] = {H::Hips, H::Head, H::LeftUpperArm, H::LeftLowerArm, H::LeftHand, H::RightUpperArm, H::RightLowerArm,
                          H::RightHand, H::LeftUpperLeg, H::LeftLowerLeg, H::LeftFoot, H::RightUpperLeg, H::RightLowerLeg, H::RightFoot};
    for (auto r : required) {
        const int j = map[(size_t)r];
        if (j < 0 || j >= (int)joints.size()) return fail(std::string{"missing "} + std::string{human_bone_name(r)});
    }
    auto P = [&](H b) { return joints[map[(size_t)b]].rest_pos; };
    float min_y = 1e9f, max_y = -1e9f;
    for (const auto& j : joints) {
        min_y = std::min(min_y, j.rest_pos.y);
        max_y = std::max(max_y, j.rest_pos.y);
    }
    const float h = max_y - min_y;
    if (h < 0.2f) return fail("skeleton has no height");
    if (!(P(H::Head).y > P(H::Hips).y + 0.15f * h)) return fail("head not above hips");
    for (int side = 0; side < 2; ++side) {
        const H up = side ? H::RightUpperLeg : H::LeftUpperLeg, lo = side ? H::RightLowerLeg : H::LeftLowerLeg,
                ft = side ? H::RightFoot : H::LeftFoot;
        if (!(P(up).y > P(lo).y && P(lo).y > P(ft).y)) return fail("leg joints not ordered top to bottom");
        if (P(ft).y > min_y + 0.25f * h) return fail("feet not near the ground");
        if (P(H::Hips).y < P(lo).y) return fail("hips below the knees");
    }
    if (length(P(H::LeftHand) - P(H::RightHand)) < 0.15f * h) return fail("both hands at the same place");
    if (length(P(H::LeftFoot) - P(H::RightFoot)) < 0.03f * h) return fail("both feet at the same place");
    // left and right limbs must be on opposite sides of the body
    const Vec3 hips = P(H::Hips);
    const Vec3 lr = P(H::LeftUpperArm) - P(H::RightUpperArm);
    if (dot(P(H::LeftHand) - hips, lr) * dot(P(H::RightHand) - hips, lr) > 0) return fail("both hands on one side");
    if (dot(P(H::LeftFoot) - hips, lr) * dot(P(H::RightFoot) - hips, lr) > 0) return fail("both feet on one side");
    return true;
}

HumanMap geometric_map_skeleton(const std::vector<SkeletonJoint>& J) {
    using H = HumanBone;
    HumanMap map;
    map.fill(-1);
    const int n = (int)J.size();
    if (n < 15) return map;

    std::vector<std::vector<int>> children(n);
    for (int i = 0; i < n; ++i)
        if (J[i].parent >= 0 && J[i].parent < n) children[J[i].parent].push_back(i);
    auto ancestors = [&](int i) {
        std::vector<int> a;
        for (int k = i, guard = 0; k >= 0 && guard <= n; k = J[k].parent, ++guard) a.push_back(k);
        return a; // i ... root
    };
    auto lca = [&](int a, int b) {
        const auto aa = ancestors(a);
        const auto bb = ancestors(b);
        for (int x : aa)
            for (int y : bb)
                if (x == y) return x;
        return -1;
    };
    // path from `from` (exclusive) down to `to` (inclusive); empty if `from` is not an ancestor of `to`
    auto path = [&](int from, int to) {
        std::vector<int> p;
        for (int k = to, guard = 0; k >= 0 && guard <= n; k = J[k].parent, ++guard) {
            if (k == from) {
                std::reverse(p.begin(), p.end());
                return p;
            }
            p.push_back(k);
        }
        return std::vector<int>{};
    };
    auto pos = [&](int i) { return J[i].rest_pos; };
    // the joint in chain[lo..hi) whose distance to a and b is most balanced
    auto middle = [&](const std::vector<int>& c, size_t lo, size_t hi, const Vec3& a, const Vec3& b) {
        int best = -1;
        float best_d = 1e9f;
        for (size_t k = lo; k < hi; ++k) {
            const float d = std::fabs(length(pos(c[k]) - a) - length(pos(c[k]) - b));
            if (d < best_d) {
                best_d = d;
                best = c[k];
            }
        }
        return best;
    };

    float min_y = 1e9f, max_y = -1e9f, cx = 0;
    for (const auto& j : J) {
        min_y = std::min(min_y, j.rest_pos.y);
        max_y = std::max(max_y, j.rest_pos.y);
        cx += j.rest_pos.x;
    }
    cx /= (float)n;
    const float h = max_y - min_y;
    if (h < 0.2f) return map;

    // ---- feet: lowest joint on each side ----
    // Joints hanging directly off the root (IK targets, camera, look-at helpers) sit on the ground but are not feet.
    auto depth = [&](int i) {
        int d = 0;
        for (int k = J[i].parent; k >= 0 && d <= n; k = J[k].parent) ++d;
        return d;
    };
    int l_end = -1, r_end = -1;
    for (int i = 0; i < n; ++i) {
        if (depth(i) < 3) continue;
        const float dx = pos(i).x - cx;
        if (dx > 0.02f * h && (l_end < 0 || pos(i).y < pos(l_end).y)) l_end = i;
        if (dx < -0.02f * h && (r_end < 0 || pos(i).y < pos(r_end).y)) r_end = i;
    }
    if (l_end < 0 || r_end < 0) return map;
    const int hips = lca(l_end, r_end);
    if (hips < 0) return map;
    std::vector<bool> leg(n, false);

    auto map_leg = [&](int end, H upper, H lower, H foot, H toes) {
        const auto c = path(hips, end);
        for (int k : c) leg[k] = true;
        if (c.size() < 3) return false;
        // drop zero-length tail segments
        size_t last = c.size() - 1;
        // toes: the last segment points forward and stays low
        int foot_idx = (int)last;
        if (c.size() >= 4) {
            const Vec3 d = pos(c[last]) - pos(c[last - 1]);
            if (std::fabs(d.y) < 0.08f * h && std::sqrt(d.x * d.x + d.z * d.z) > 0.03f * h) {
                map[(size_t)toes] = c[last];
                foot_idx = (int)last - 1;
            }
        }
        map[(size_t)foot] = c[foot_idx];
        // upper leg: first joint that is clearly to the side of the hips
        size_t up = 0;
        for (size_t k = 0; k < (size_t)foot_idx; ++k) {
            if (std::fabs(pos(c[k]).x - pos(hips).x) > 0.025f * h) {
                up = k;
                break;
            }
        }
        map[(size_t)upper] = c[up];
        if ((size_t)foot_idx <= up + 1) return false;
        map[(size_t)lower] = middle(c, up + 1, (size_t)foot_idx, pos(c[up]), pos(c[foot_idx]));
        return map[(size_t)lower] >= 0;
    };
    if (!map_leg(l_end, H::LeftUpperLeg, H::LeftLowerLeg, H::LeftFoot, H::LeftToes)) return map;
    if (!map_leg(r_end, H::RightUpperLeg, H::RightLowerLeg, H::RightFoot, H::RightToes)) return map;
    map[(size_t)H::Hips] = hips;

    // ---- spine and head: highest joint outside the legs ----
    int top = -1;
    for (int i = 0; i < n; ++i) {
        if (leg[i]) continue;
        if (path(hips, i).empty()) continue;
        if (top < 0 || pos(i).y > pos(top).y) top = i;
    }
    if (top < 0) return map;
    const auto spine = path(hips, top);
    const float hy = pos(hips).y, span = pos(top).y - hy;
    if (span < 0.1f * h) return map;
    struct Target {
        H bone;
        float f;
    };
    const Target targets[] = {{H::Spine, 0.15f}, {H::Chest, 0.36f}, {H::Neck, 0.66f}, {H::Head, 0.78f}};
    size_t next = 0;
    for (const auto& t : targets) {
        int best = -1;
        size_t best_k = 0;
        float best_d = 1e9f;
        for (size_t k = next; k < spine.size(); ++k) {
            const float d = std::fabs(pos(spine[k]).y - (hy + t.f * span));
            if (d < best_d) {
                best_d = d;
                best = spine[k];
                best_k = k;
            }
        }
        if (best < 0) break;
        map[(size_t)t.bone] = best;
        next = best_k + 1;
    }
    if (map[(size_t)H::Head] < 0) return map;

    // ---- arms: the widest joints on each side, outside the legs ----
    std::vector<bool> on_spine(n, false);
    for (int k : spine) on_spine[k] = true;
    int l_hand_end = -1, r_hand_end = -1;
    for (int i = 0; i < n; ++i) {
        if (leg[i] || on_spine[i]) continue;
        if (path(hips, i).empty()) continue;
        const float dx = pos(i).x - cx;
        if (l_hand_end < 0 || dx > pos(l_hand_end).x - cx) l_hand_end = i;
        if (r_hand_end < 0 || dx < pos(r_hand_end).x - cx) r_hand_end = i;
    }
    auto map_arm = [&](int end, H shoulder, H upper, H lower, H hand) {
        if (end < 0) return false;
        const int branch = lca(end, map[(size_t)H::Head]);
        if (branch < 0) return false;
        const auto c = path(branch, end);
        if (c.size() < 3) return false;
        // hand: the joint where the fingers branch off, else ~80% along the chain
        int hand_k = -1;
        for (size_t k = 1; k < c.size(); ++k) {
            if (children[c[k]].size() >= 3) {
                hand_k = (int)k;
                break;
            }
        }
        if (hand_k < 0) hand_k = std::max(2, (int)std::lround((c.size() - 1) * 0.8));
        if (hand_k >= (int)c.size()) hand_k = (int)c.size() - 1;
        // shoulder (clavicle): the first joint if it stays close to the body
        size_t up = 0;
        if (std::fabs(pos(c[0]).x - pos(branch).x) < 0.06f * h && hand_k >= 3) {
            map[(size_t)shoulder] = c[0];
            up = 1;
        }
        map[(size_t)upper] = c[up];
        map[(size_t)hand] = c[hand_k];
        if ((size_t)hand_k <= up + 1) return false;
        map[(size_t)lower] = middle(c, up + 1, (size_t)hand_k, pos(c[up]), pos(c[hand_k]));
        return map[(size_t)lower] >= 0;
    };
    map_arm(l_hand_end, H::LeftShoulder, H::LeftUpperArm, H::LeftLowerArm, H::LeftHand);
    map_arm(r_hand_end, H::RightShoulder, H::RightUpperArm, H::RightLowerArm, H::RightHand);
    return map;
}

HumanMap mhrise_map_skeleton(const std::vector<SkeletonJoint>& joints) {
    using H = HumanBone;
    HumanMap map;
    map.fill(-1);
    auto low = [](std::string s) {
        for (auto& c : s) c = (char)std::tolower((unsigned char)c);
        return s;
    };
    std::unordered_map<std::string, int> by_name;
    for (size_t i = 0; i < joints.size(); ++i) by_name.emplace(low(joints[i].name), (int)i);
    auto set = [&](H b, const char* name) {
        auto it = by_name.find(low(name));
        if (it != by_name.end()) map[(size_t)b] = it->second;
    };
    // Monster Hunter Rise / Sunbreak hunter skeleton (Root > Cog > Waist_00 > Spine_00 > Spine_01 > Neck_00 > Head_00).
    // The _W / _T / _S joints are twist and helper joints and are left alone.
    set(H::Hips, "Waist_00");
    set(H::Spine, "Spine_00");
    set(H::Chest, "Spine_01");
    set(H::Neck, "Neck_00");
    set(H::Head, "Head_00");
    for (int side = 0; side < 2; ++side) {
        const std::string s = side == 0 ? "L_" : "R_";
        auto sb = [&](H left, H right) { return side == 0 ? left : right; };
        set(sb(H::LeftShoulder, H::RightShoulder), (s + "Arm_00").c_str());
        set(sb(H::LeftUpperArm, H::RightUpperArm), (s + "Arm_01").c_str());
        set(sb(H::LeftLowerArm, H::RightLowerArm), (s + "Arm_02").c_str());
        set(sb(H::LeftHand, H::RightHand), (s + "Arm_03").c_str());
        set(sb(H::LeftUpperLeg, H::RightUpperLeg), (s + "Leg_00").c_str());
        set(sb(H::LeftLowerLeg, H::RightLowerLeg), (s + "Leg_01").c_str());
        set(sb(H::LeftFoot, H::RightFoot), (s + "Leg_02").c_str());
        set(sb(H::LeftToes, H::RightToes), (s + "Leg_03").c_str());
        // fingers: thumb 00-02, index 03-05, middle 06-08. The left hand has a palm joint at 09 (ring 10-12,
        // little 13-15); the right hand's palm is R_Grip_00, so its ring is 09-11 and little 12-14.
        const int ring0 = side == 0 ? 10 : 9;
        const int first[5] = {0, 3, 6, ring0, ring0 + 3};
        const H base = side == 0 ? H::LeftThumbProximal : H::RightThumbProximal;
        for (int f = 0; f < 5; ++f) {
            for (int k = 0; k < 3; ++k) {
                char name[32];
                std::snprintf(name, sizeof name, "%sFinger_%02d", s.c_str(), first[f] + k);
                set((H)((int)base + f * 3 + k), name);
            }
        }
    }
    return map;
}

HumanMap auto_map_skeleton(const std::vector<SkeletonJoint>& joints, std::string* method) {
    {
        // Known game skeleton first: exact joint names are more reliable than any guess.
        HumanMap mh = mhrise_map_skeleton(joints);
        std::string why;
        if (mapping_plausible(mh, joints, &why) || why.rfind("missing", 0) != 0) {
            if (method) *method = "Monster Hunter Rise bone names";
            return mh;
        }
    }
    Mapper m{joints};
    HumanMap by_name = m.run();
    if (mapping_plausible(by_name, joints)) {
        if (method) *method = "names";
        return by_name;
    }
    HumanMap by_shape = geometric_map_skeleton(joints);
    if (mapping_plausible(by_shape, joints)) {
        if (method) *method = "shape";
        return by_shape;
    }
    // the shape mapping assumes the body's left-right axis is X; try a skeleton facing along X too
    {
        std::vector<SkeletonJoint> turned = joints;
        for (auto& j : turned) j.rest_pos = {j.rest_pos.z, j.rest_pos.y, -j.rest_pos.x};
        HumanMap t = geometric_map_skeleton(turned);
        if (mapping_plausible(t, joints)) {
            if (method) *method = "shape";
            return t;
        }
    }
    if (method) *method = "names (incomplete)";
    return by_name;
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
