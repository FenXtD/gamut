// SPDX-License-Identifier: Apache-2.0
// Morphology analysis (ADR-1300): limbs and their roles from the rest layout of a ragdoll, so one
// controller drives bipeds, quadrupeds and invented bodies without bone-name conventions.
#include "gamut/embody/embody.hpp"

#include <algorithm>
#include <cmath>

namespace gamut::embody {

std::size_t Morphology::count(LimbKind kind) const {
    return static_cast<std::size_t>(std::count_if(limbs.begin(), limbs.end(), [kind](const Limb& l) { return l.kind == kind; }));
}

Morphology analyse_morphology(const std::vector<physics::RagdollBoneState>& bones, math::Vec3 up, math::Vec3 front) {
    Morphology m;
    const std::size_t n = bones.size();
    m.limb_of.assign(n, -1);
    if (n == 0) return m;
    up = math::normalize(up);
    front = math::normalize(front - up * math::dot(front, up));
    const math::Vec3 left = math::cross(up, front);

    std::vector<std::vector<int>> children(n);
    for (std::size_t i = 0; i < n; ++i) {
        const int p = bones[i].parent;
        if (p >= 0 && static_cast<std::size_t>(p) < n) children[static_cast<std::size_t>(p)].push_back(static_cast<int>(i));
        else if (m.root < 0) m.root = static_cast<int>(i);
    }
    auto tip = [&](int i) { return bones[static_cast<std::size_t>(i)].pivot + bones[static_cast<std::size_t>(i)].axis * bones[static_cast<std::size_t>(i)].length; };
    float lowest = 1e30f, highest = -1e30f;
    math::Vec3 com;
    for (std::size_t i = 0; i < n; ++i) {
        const float a = math::dot(tip(static_cast<int>(i)), up), b = math::dot(bones[i].pivot, up);
        lowest = std::min({lowest, a, b});
        highest = std::max({highest, a, b});
        com = com + bones[i].center_of_mass * bones[i].mass;
        m.total_mass += bones[i].mass;
    }
    if (m.total_mass > 0) com = com * (1.0f / m.total_mass);
    m.com_height = math::dot(com, up) - lowest;
    const float height = std::max(highest - lowest, 1e-3f);
    const math::Vec3 root_pos = bones[static_cast<std::size_t>(m.root)].pivot;

    // Limbs: from each leaf up to (not including) the nearest branching bone or the root.
    for (std::size_t leaf = 0; leaf < n; ++leaf) {
        if (!children[leaf].empty() || static_cast<int>(leaf) == m.root) continue;
        Limb limb;
        int b = static_cast<int>(leaf);
        limb.chain.push_back(b);
        for (int p = bones[static_cast<std::size_t>(b)].parent; p >= 0 && p != m.root && children[static_cast<std::size_t>(p)].size() == 1;
             p = bones[static_cast<std::size_t>(b)].parent) {
            limb.chain.insert(limb.chain.begin(), p);
            b = p;
        }
        limb.base = bones[static_cast<std::size_t>(limb.chain.front())].parent;
        if (limb.base < 0) continue;
        const math::Vec3 start = bones[static_cast<std::size_t>(limb.chain.front())].pivot;
        const math::Vec3 end = tip(limb.effector());
        limb.length = math::length(end - start);
        limb.side = math::dot(end - root_pos, left);
        const float tip_h = math::dot(end, up) - lowest, start_h = math::dot(start, up) - lowest;
        const math::Vec3 reach = end - start;
        const float lateral = std::abs(math::dot(reach, left)), forward = math::dot(reach, front);
        if (tip_h < 0.12f * height && start_h > 0.25f * height && limb.chain.size() >= 2) limb.kind = LimbKind::Support;
        else if (lateral > 0.5f * limb.length && std::abs(limb.side) > 0.05f * height) limb.kind = LimbKind::Reach;
        else if (forward < -0.3f * limb.length && math::dot(reach, up) < 0.5f * limb.length) limb.kind = LimbKind::Tail;
        else limb.kind = LimbKind::Other;
        if (std::abs(limb.side) < 0.02f * height) limb.side = 0;
        m.limbs.push_back(std::move(limb));
    }
    // Head: the highest, most forward free centre-line limb.
    int head = -1;
    float best = -1e30f;
    for (std::size_t i = 0; i < m.limbs.size(); ++i) {
        const Limb& l = m.limbs[i];
        if (l.kind != LimbKind::Other) continue;
        const math::Vec3 d = tip(l.effector()) - root_pos;
        const float score = math::dot(d, up) + math::dot(d, front);
        if (score > best) {
            best = score;
            head = static_cast<int>(i);
        }
    }
    if (head >= 0) m.limbs[static_cast<std::size_t>(head)].kind = LimbKind::Head;
    float legs = 0;
    int nlegs = 0;
    for (std::size_t i = 0; i < m.limbs.size(); ++i) {
        for (const int b : m.limbs[i].chain) m.limb_of[static_cast<std::size_t>(b)] = static_cast<int>(i);
        if (m.limbs[i].kind == LimbKind::Support) {
            const Limb& l = m.limbs[i];
            legs += math::dot(bones[static_cast<std::size_t>(l.chain.front())].pivot - bones[static_cast<std::size_t>(l.effector())].pivot, up);
            ++nlegs;
        }
    }
    m.leg_length = nlegs > 0 ? legs / static_cast<float>(nlegs) : m.com_height;
    return m;
}

} // namespace gamut::embody
