// SPDX-License-Identifier: Apache-2.0
// Asset size audit (ADR-1145): packed bytes per asset and kind, unused assets through chains of
// references, model files naming textures beside them, and kinds that are never unused.
#include "gamut/assets/size_audit.hpp"
#include "gamut/core/fs.hpp"

#include "doctest.h"

#include <algorithm>
#include <filesystem>
#include <ostream>

using namespace gamut;
namespace sfs = std::filesystem;

namespace {

struct Proj {
    fs::Path root;
    Proj() {
        root = sfs::temp_directory_path() / ("gamut_size_" + Uuid::generate().to_string().substr(0, 8));
        sfs::create_directories(root / "assets");
        sfs::create_directories(root / "scenes");
    }
    ~Proj() {
        std::error_code ec;
        sfs::remove_all(root, ec);
    }
    Proj(const Proj&) = delete;
    Proj& operator=(const Proj&) = delete;
    void write(const std::string& rel, const std::string& text) const {
        sfs::create_directories((root / rel).parent_path());
        REQUIRE(fs::write_text_atomic(root / rel, text).ok());
    }
};

const assets::AssetSize* entry(const assets::SizeAudit& a, std::string_view path) {
    for (const auto& s : a.assets)
        if (s.path == path) return &s;
    return nullptr;
}

std::string mat(const Uuid& texture) { return "{\"gamut_material\":1,\"base_color_texture\":\"" + texture.to_string() + "\"}"; }

} // namespace

TEST_CASE("asset size audit: packed sizes, unused chains, model siblings and totals (ADR-1145)") {
    Proj p;
    p.write("assets/textures/brick.png", std::string(4000, 'b'));
    p.write("assets/textures/lonely.png", std::string(3000, 'l'));
    p.write("assets/models/ship.gltf", "{\"images\":[{\"uri\":\"ship_albedo.png\"}]}");
    p.write("assets/models/ship_albedo.png", std::string(2000, 's'));
    p.write("assets/audio/hit.wav", std::string(500, 'h'));
    p.write("assets/audio/unused.wav", std::string(100, 'u'));
    auto db = assets::AssetDatabase::open(p.root);
    REQUIRE(db.ok());
    auto& d = **db;
    const Uuid brick = d.find_path("textures/brick.png")->uuid;
    const Uuid lonely = d.find_path("textures/lonely.png")->uuid;
    const Uuid ship = d.find_path("models/ship.gltf")->uuid;

    // scene -> wall.vmat -> brick.png; orphan.vmat -> lonely.png with nothing using orphan.vmat;
    // loop_a.vmat <-> loop_b.vmat refer to each other only.
    p.write("assets/materials/wall.vmat", mat(brick));
    p.write("assets/materials/orphan.vmat", mat(lonely));
    REQUIRE(d.refresh().errors.empty());
    const Uuid wall = d.find_path("materials/wall.vmat")->uuid;
    const Uuid orphan = d.find_path("materials/orphan.vmat")->uuid;
    p.write("assets/materials/loop_a.vmat", mat(orphan));
    REQUIRE(d.refresh().errors.empty());
    const Uuid loop_a = d.find_path("materials/loop_a.vmat")->uuid;
    p.write("assets/materials/loop_b.vmat", mat(loop_a));
    REQUIRE(d.refresh().errors.empty());
    const Uuid loop_b = d.find_path("materials/loop_b.vmat")->uuid;
    p.write("assets/materials/loop_a.vmat", mat(loop_b));
    p.write("scenes/main.vscene", "{\"entities\":[{\"material\":\"" + wall.to_string() + "\",\"model\":\"" + ship.to_string() +
                                      "\",\"sound\":\"audio/hit.wav\"}]}");
    REQUIRE(d.refresh().errors.empty());

    const assets::SizeAudit a = assets::audit_sizes(d);
    REQUIRE(a.assets.size() == d.records().size());
    for (std::size_t i = 1; i < a.assets.size(); ++i) CHECK(a.assets[i - 1].packed_bytes >= a.assets[i].packed_bytes);

    const auto* b = entry(a, "textures/brick.png");
    REQUIRE(b);
    CHECK(b->source_bytes == 4000);
    CHECK(b->cooked);
    CHECK(b->not_imported); // never imported here: counted at its source size
    CHECK(b->packed_bytes == 4000);
    CHECK(b->users == 1);
    CHECK_FALSE(b->unused);
    CHECK(a.assets.front().path == "textures/brick.png");

    const auto* l = entry(a, "textures/lonely.png");
    REQUIRE(l);
    CHECK(l->unused);
    CHECK(l->used_only_by_unused);
    CHECK(entry(a, "materials/orphan.vmat")->unused);
    CHECK(entry(a, "materials/loop_a.vmat")->unused); // a cycle with no way in
    CHECK(entry(a, "materials/loop_b.vmat")->unused);
    CHECK_FALSE(entry(a, "materials/wall.vmat")->unused);

    // The glTF names its texture by a folder-relative URI.
    const auto* albedo = entry(a, "models/ship_albedo.png");
    REQUIRE(albedo);
    CHECK(albedo->users == 1);
    CHECK_FALSE(albedo->unused);

    const auto* hit = entry(a, "audio/hit.wav");
    REQUIRE(hit);
    CHECK_FALSE(hit->cooked);
    CHECK(hit->packed_bytes == 500);
    CHECK_FALSE(hit->unused);
    const auto* unused = entry(a, "audio/unused.wav");
    REQUIRE(unused);
    CHECK(unused->unused);
    CHECK_FALSE(unused->used_only_by_unused);

    // Totals: every asset counted once, by kind too.
    std::uint64_t sum = 0, dead = 0;
    std::size_t dead_n = 0;
    for (const auto& s : a.assets) {
        sum += s.packed_bytes;
        if (s.unused) {
            dead += s.packed_bytes;
            ++dead_n;
        }
    }
    CHECK(a.packed_bytes == sum);
    CHECK(a.unused_bytes == dead);
    CHECK(a.unused == dead_n);
    CHECK(a.unused == 5); // lonely.png, orphan, loop_a, loop_b, unused.wav
    std::uint64_t by_kind = 0;
    for (const auto k : a.kind_bytes) by_kind += k;
    CHECK(by_kind == a.packed_bytes);
    CHECK(a.kind_count[static_cast<std::size_t>(assets::AssetKind::Audio)] == 2);
    CHECK(a.not_imported >= 3);
}
