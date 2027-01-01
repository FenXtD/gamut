// SPDX-License-Identifier: Apache-2.0
// First-party Gamut Library animation packs (ADR-0279, library/animations): every pack imports
// cleanly, carries the GamutHumanoid skeleton and its clip metadata, and every clip retargets
// onto the Mannequin M starter character by bone name (ADR-0075) with finite, grounded poses.
#include "doctest.h"
#include "gamut/animation/animation.hpp"
#include "gamut/animation/retarget.hpp"
#include "gamut/assets/cooked.hpp"
#include "gamut/assets/importers.hpp"
#include "gamut/core/fs.hpp"
#include "gamut/core/json.hpp"
#include "gamut/project/characters.hpp"

#include <algorithm>
#include <cmath>
#include <ostream>
#include <set>
#include <string>

using namespace gamut;

namespace {

const char* kPacks[] = {"interaction", "reactions", "combat", "locomotion", "emotes"};

fs::Path library_dir() { return fs::Path(GAMUT_SOURCE_DIR) / "library"; }

// World positions of every node of `set` in `pose`.
std::vector<math::Vec3> world_positions(const animation::AnimationSet& set, const std::vector<animation::NodePose>& pose) {
    std::vector<math::Quat> r(pose.size());
    std::vector<math::Vec3> p(pose.size());
    for (std::size_t i = 0; i < pose.size(); ++i) {
        const auto pa = set.nodes[i].parent;
        if (pa < 0) {
            r[i] = pose[i].rotation;
            p[i] = pose[i].translation;
        } else {
            const auto k = static_cast<std::size_t>(pa);
            r[i] = math::normalize(r[k] * pose[i].rotation);
            p[i] = p[k] + r[k].rotate(pose[i].translation);
        }
    }
    return p;
}

} // namespace

TEST_CASE("library animations: packs import, share the humanoid skeleton and retarget onto Mannequin M") {
    const auto& mm_def = project::starter_characters().front();
    auto mannequin_m = assets::import_gltf_memory(project::starter_character_glb(mm_def), "mannequin_m", {});
    REQUIRE(mannequin_m.ok());
    const auto target = assets::make_animation_set(*mannequin_m);
    std::int32_t foot_l = -1, foot_r = -1, head = -1;
    for (std::size_t i = 0; i < target.nodes.size(); ++i) {
        if (target.nodes[i].name == "Foot.L") foot_l = static_cast<std::int32_t>(i);
        if (target.nodes[i].name == "Foot.R") foot_r = static_cast<std::int32_t>(i);
        if (target.nodes[i].name == "Head") head = static_cast<std::int32_t>(i);
    }
    REQUIRE(foot_l >= 0);
    REQUIRE(head >= 0);

    std::size_t total = 0;
    std::set<std::string> names;
    for (const char* pack : kPacks) {
        INFO(pack);
        const auto path = library_dir() / (std::string("animations/gamut_anim_") + pack + ".glb");
        assets::ImportResult result;
        auto model = assets::import_gltf(path, {}, library_dir(), &result);
        REQUIRE(model.ok());
        for (const auto& w : result.warnings) MESSAGE(w);
        CHECK(model->meshes.size() == 3); // Gamut Puppet: shell, joints, accent
        const auto source = assets::make_animation_set(*model);
        CHECK(source.clips.size() >= 40);
        total += source.clips.size();

        animation::RetargetReport report;
        auto merged = animation::retarget_set(source, target, {}, &report);
        REQUIRE(merged);
        CHECK(report.mapped_bones >= 60); // every GamutHumanoid joint maps by name
        for (const auto& clip : source.clips) {
            INFO(clip.name);
            CHECK(names.insert(clip.name).second); // clip names unique across the library
            CHECK(clip.duration > 0.2f);
            CHECK(clip.duration < 12.0f);
            const auto idx = merged->find_clip(clip.name);
            if (idx < 0) continue; // Mannequin M already has a clip of that name (its own wins)
            const auto& rc = merged->clips[static_cast<std::size_t>(idx)];
            float lowest = 1e9f, highest_head = -1e9f;
            for (int s = 0; s <= 8; ++s) {
                std::vector<animation::NodePose> pose(merged->nodes.size());
                for (std::size_t i = 0; i < pose.size(); ++i) pose[i] = merged->nodes[i].rest;
                animation::sample(rc, rc.duration * static_cast<float>(s) / 8.0f, pose);
                const auto wp = world_positions(*merged, pose);
                for (const auto& v : wp) {
                    REQUIRE(std::isfinite(v.x));
                    REQUIRE(std::isfinite(v.y));
                    REQUIRE(std::isfinite(v.z));
                }
                lowest = std::min({lowest, wp[static_cast<std::size_t>(foot_l)].y, wp[static_cast<std::size_t>(foot_r)].y});
                highest_head = std::max(highest_head, wp[static_cast<std::size_t>(head)].y);
            }
            // Ankles never sink far below the floor, and the character never flies off.
            CHECK(lowest > -0.08f);
            CHECK(highest_head < 4.6f);
        }
    }
    CHECK(total >= 300);

    // The catalogue lists every pack with its clips and a CC0 licence.
    auto text = fs::read_text(library_dir() / "catalogue.json", 1u << 22);
    REQUIRE(text.ok());
    auto cat = json::parse(*text);
    REQUIRE(cat.ok());
    std::size_t listed = 0;
    for (const auto& a : (*cat)["assets"].as_array()) {
        if (a["type"].as_string() != "animation") continue;
        CHECK(a["licence"].as_string() == "CC0-1.0");
        listed += a["clips"].as_array().size();
    }
    CHECK(listed == total);
}
