// SPDX-License-Identifier: Apache-2.0
// First-party Gamut Library prop pack (ADR-0280, library/props): every catalogued prop imports
// cleanly with textured PBR materials, its triangle count matches the catalogue, and every
// listed interaction clip exists, animates named pivot nodes and samples to finite poses.
#include "doctest.h"
#include "gamut/animation/animation.hpp"
#include "gamut/assets/cooked.hpp"
#include "gamut/assets/importers.hpp"
#include "gamut/core/fs.hpp"
#include "gamut/core/json.hpp"

#include <cmath>
#include <ostream>
#include <set>
#include <string>

using namespace gamut;

namespace {
fs::Path library_dir() { return fs::Path(GAMUT_SOURCE_DIR) / "library"; }
} // namespace

TEST_CASE("library props: catalogued props import with textured materials and working clips") {
    auto text = fs::read_text(library_dir() / "catalogue.json", 1u << 22);
    REQUIRE(text.ok());
    auto cat = json::parse(*text);
    REQUIRE(cat.ok());

    std::size_t props = 0, animated = 0, clips_total = 0;
    std::set<std::string> categories;
    for (const auto& a : (*cat)["assets"].as_array()) {
        if (a["type"].as_string() != "model") continue;
        const std::string id = a["id"].as_string();
        if (id.rfind("gamut_prop_", 0) != 0) continue;
        INFO(id);
        ++props;
        categories.insert(a["category"].as_string());
        CHECK(a["licence"].as_string() == "CC0-1.0");
        REQUIRE(a["files"].as_array().size() == 1);
        const std::string rel = a["files"][0]["path"].as_string();
        CHECK(fs::exists(library_dir() / a["preview"].as_string()));

        assets::ImportResult result;
        auto model = assets::import_gltf(library_dir() / rel, {}, library_dir(), &result);
        REQUIRE(model.ok());
        for (const auto& w : result.warnings) MESSAGE(w);
        CHECK(!model->meshes.empty());
        CHECK(model->triangle_count() == static_cast<std::size_t>(a["triangles"].as_number(0)));
        CHECK(model->triangle_count() > 1000); // detailed, bevelled geometry

        // Every prop has at least one fully textured PBR material.
        bool textured = false;
        for (const auto& m : model->materials)
            if (m.base_color_texture >= 0 && m.normal_texture >= 0 && m.metallic_roughness_texture >= 0) textured = true;
        CHECK(textured);
        for (const auto& m : model->materials) {
            CHECK(m.roughness >= 0.0f);
            CHECK(m.metallic <= 1.0f);
        }

        // Every listed clip is present and samples to finite node poses.
        const auto set = assets::make_animation_set(*model);
        const auto& listed = a["clips"].as_array();
        CHECK(listed.size() == set.clips.size());
        if (!listed.empty()) ++animated;
        for (const auto& name : listed) {
            INFO(name.as_string());
            const auto idx = set.find_clip(name.as_string());
            REQUIRE(idx >= 0);
            const auto& clip = set.clips[static_cast<std::size_t>(idx)];
            CHECK(clip.duration > 0.05f);
            CHECK(clip.duration < 10.0f);
            CHECK(!clip.channels.empty());
            ++clips_total;
            for (int s = 0; s <= 6; ++s) {
                std::vector<animation::NodePose> pose(set.nodes.size());
                for (std::size_t i = 0; i < pose.size(); ++i) pose[i] = set.nodes[i].rest;
                animation::sample(clip, clip.duration * static_cast<float>(s) / 6.0f, pose);
                for (const auto& p : pose) {
                    REQUIRE(std::isfinite(p.translation.x));
                    REQUIRE(std::isfinite(p.translation.y));
                    REQUIRE(std::isfinite(p.translation.z));
                    REQUIRE(std::isfinite(p.rotation.w));
                    CHECK(std::abs(p.translation.x) < 10.0f); // pivots stay near the prop
                }
            }
        }
    }
    CHECK(props >= 28);
    CHECK(animated >= 15);
    CHECK(clips_total >= 55);
    CHECK(categories.size() >= 5);
}
