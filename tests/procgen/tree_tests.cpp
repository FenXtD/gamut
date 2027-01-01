// SPDX-License-Identifier: Apache-2.0
// Procedural trees (ADR-0243): meshes and the TreeComponent scene build.
#include "gamut/procgen/tree.hpp"

#include "gamut/procgen/city.hpp"
#include "gamut/scene/reflect.hpp"
#include "gamut/scene/scene.hpp"

#include <doctest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <format>
#include <limits>
#include <ostream>
#include <utility>
#include <vector>

using namespace gamut;
using namespace gamut::procgen;
using math::Vec3;

namespace {

// Share of triangles whose winding (counter-clockwise front faces) agrees with their vertex normals.
float outward_share(const scene::ProceduralMesh& m) {
    std::size_t ok = 0;
    const std::size_t tris = m.indices.size() / 3;
    for (std::size_t t = 0; t < tris; ++t) {
        const auto a = m.indices[t * 3], b = m.indices[t * 3 + 1], c = m.indices[t * 3 + 2];
        const Vec3 face = math::cross(m.positions[b] - m.positions[a], m.positions[c] - m.positions[a]);
        const Vec3 n = m.normals[a] + m.normals[b] + m.normals[c];
        if (math::dot(face, n) > 0.0f) ++ok;
    }
    return tris ? static_cast<float>(ok) / static_cast<float>(tris) : 0.0f;
}

float max_y(const scene::ProceduralMesh& m) {
    float y = -1e9f;
    for (const Vec3& p : m.positions) y = std::max(y, p.y);
    return y;
}

float max_radius(const scene::ProceduralMesh& m) {
    float r = 0.0f;
    for (const Vec3& p : m.positions) r = std::max(r, std::sqrt(p.x * p.x + p.z * p.z));
    return r;
}

} // namespace

TEST_CASE("trees: broadleaf and conifer meshes are deterministic, outward-facing and within budget (ADR-0243)") {
    for (const TreeKind kind : {TreeKind::Broadleaf, TreeKind::Conifer}) {
        CAPTURE(static_cast<int>(kind));
        TreeSettings st;
        st.kind = kind;
        st.seed = 7;
        st.height = 8.0f;
        st.crown_radius = 2.5f;
        const TreeMeshes a = build_tree_meshes(st);
        const TreeMeshes b = build_tree_meshes(st);
        REQUIRE(!a.trunk.indices.empty());
        REQUIRE(!a.crown.indices.empty());
        CHECK(a.crown.positions == b.crown.positions);
        CHECK(a.trunk.indices == b.trunk.indices);
        st.seed = 8;
        CHECK(build_tree_meshes(st).crown.positions != a.crown.positions);
        for (const auto* m : {&a.trunk, &a.crown}) {
            CHECK(m->normals.size() == m->positions.size());
            CHECK(m->colors.size() == m->positions.size());
            CHECK(outward_share(*m) > 0.97f); // back-face culling keeps the outside
        }
        // Scale: the crown reaches about the requested height and radius.
        const float top = std::max(max_y(a.crown), max_y(a.trunk));
        CHECK(top > 0.85f * 8.0f);
        CHECK(top < 1.15f * 8.0f);
        CHECK(max_radius(a.crown) > 0.8f * 2.5f);
        CHECK(max_radius(a.crown) < 1.6f * 2.5f);
        // Cheap enough for dozens of trees: a few thousand triangles each.
        const std::size_t tris = (a.trunk.indices.size() + a.crown.indices.size()) / 3;
        MESSAGE("triangles: " << tris);
        CHECK(tris < 4000);
    }
}

TEST_CASE("trees: TreeComponent builds transient trunk and crown meshes and rebuilds on change (ADR-0243)") {
    procgen::register_components();
    scene::Scene s;
    const scene::Entity tree = s.create("Tree");
    auto& tc = s.world().add<TreeComponent>(tree);
    Uuid leaves, bark;
    REQUIRE(Uuid::parse("a3e1f0c2-6b7d-4e58-9c14-2f8b5d7e0a32", leaves));
    REQUIRE(Uuid::parse("a3e1f0c2-6b7d-4e58-9c14-2f8b5d7e0a33", bark));
    tc.leaf_material = leaves;
    tc.bark_material = bark;
    tc.cast_shadows = false;

    const auto parts = [&] {
        std::vector<scene::Entity> out;
        for (const scene::Entity c : s.children(tree))
            if (s.world().get<scene::TransientComponent>(c) && s.world().get<scene::ProceduralMeshComponent>(c)) out.push_back(c);
        return out;
    };
    CHECK(build_trees(s) == 1);
    auto kids = parts();
    REQUIRE(kids.size() == 2);
    bool saw_leaves = false, saw_bark = false;
    for (const scene::Entity k : kids) {
        const auto* mr = s.world().get<scene::MeshRendererComponent>(k);
        REQUIRE(mr);
        CHECK_FALSE(mr->cast_shadows);
        saw_leaves |= mr->material_asset == leaves;
        saw_bark |= mr->material_asset == bark;
        CHECK(s.world().get<scene::ProceduralMeshComponent>(k)->mesh);
    }
    CHECK(saw_leaves);
    CHECK(saw_bark);
    CHECK(build_trees(s) == 0); // unchanged: no rebuild

    s.world().get<TreeComponent>(tree)->kind = TreeKind::Conifer;
    CHECK(build_trees(s) == 1);
    CHECK(parts().size() == 2); // old meshes replaced, not duplicated

    // Saved scenes keep the component but not the generated meshes; loading rebuilds them.
    const auto saved = s.save();
    scene::Scene copy;
    REQUIRE(copy.load(saved).ok());
    scene::Entity loaded{};
    copy.world().each<TreeComponent>([&](scene::Entity e, TreeComponent& c) {
        loaded = e;
        CHECK(c.kind == TreeKind::Conifer);
        CHECK(c.leaf_material == leaves);
    });
    REQUIRE(loaded != scene::Entity{});
    CHECK(copy.children(loaded).empty());
    CHECK(build_trees(copy) == 1);
    CHECK(copy.children(loaded).size() == 2);
}

TEST_CASE("trees: branched kind grows a branch hierarchy with double-sided leaves (ADR-0959)") {
    TreeSettings st;
    st.kind = TreeKind::Branched;
    st.seed = 7;
    st.height = 8.0f;
    st.crown_radius = 2.5f;
    const TreeMeshes a = build_tree_meshes(st);
    const TreeMeshes b = build_tree_meshes(st);
    REQUIRE(!a.trunk.indices.empty());
    REQUIRE(!a.crown.indices.empty());
    CHECK(a.crown.positions == b.crown.positions);
    CHECK(a.trunk.positions == b.trunk.positions);
    st.seed = 8;
    CHECK(build_tree_meshes(st).trunk.positions != a.trunk.positions);
    for (const auto* m : {&a.trunk, &a.crown}) {
        CHECK(m->normals.size() == m->positions.size());
        CHECK(m->colors.size() == m->positions.size());
        for (const auto& p : m->positions) CHECK(std::isfinite(p.x + p.y + p.z));
    }
    CHECK(outward_share(a.trunk) > 0.97f);
    // Leaves are quads drawn on both sides: 4 triangles and 8 vertices each.
    CHECK(a.crown.indices.size() % 12 == 0);
    const std::size_t leaves = a.crown.indices.size() / 12;
    MESSAGE("leaves " << leaves << ", bark triangles " << a.trunk.indices.size() / 3);
    CHECK(leaves > 400);
    const float top = std::max(max_y(a.crown), max_y(a.trunk));
    CHECK(top > 0.8f * 8.0f);
    CHECK(top < 1.25f * 8.0f);
    CHECK(max_radius(a.crown) > 0.8f * 2.5f);
    CHECK(max_radius(a.crown) < 1.8f * 2.5f);
    const std::size_t tris = (a.trunk.indices.size() + a.crown.indices.size()) / 3;
    MESSAGE("triangles: " << tris);
    CHECK(tris < 30000);
}

TEST_CASE("trees: grass kind builds a small double-sided tuft with darker roots (ADR-0969)") {
    TreeSettings st;
    st.kind = TreeKind::Grass;
    st.seed = 3;
    st.height = 0.5f;
    st.crown_radius = 0.2f;
    const TreeMeshes a = build_tree_meshes(st);
    CHECK(a.trunk.indices.empty());
    REQUIRE(!a.crown.indices.empty());
    CHECK(a.crown.positions == build_tree_meshes(st).crown.positions);
    st.seed = 4;
    CHECK(build_tree_meshes(st).crown.positions != a.crown.positions);
    CHECK(a.crown.normals.size() == a.crown.positions.size());
    CHECK(a.crown.colors.size() == a.crown.positions.size());
    float lo = 1e9f;
    std::uint32_t root_g = 0, tip_g = 0;
    for (std::size_t i = 0; i < a.crown.positions.size(); ++i) {
        const Vec3 p = a.crown.positions[i];
        CHECK(std::isfinite(p.x + p.y + p.z));
        lo = std::min(lo, p.y);
        CHECK(a.crown.normals[i].y > 0.0f); // both sides lean up: soft clump shading
        const std::uint32_t g = (a.crown.colors[i] >> 8) & 0xffu;
        if (p.y < 0.02f) root_g = std::max(root_g, g);
        if (p.y > 0.3f) tip_g = std::max(tip_g, g);
    }
    CHECK(lo == doctest::Approx(0.0f).epsilon(1e-4)); // rooted at the owner's origin
    CHECK(max_y(a.crown) > 0.4f);
    CHECK(max_y(a.crown) <= 0.5f + 1e-4f);
    CHECK(max_radius(a.crown) > 0.1f);
    CHECK(max_radius(a.crown) < 0.45f);
    CHECK(root_g < tip_g);
    // Cheap enough to scatter by the ten thousand.
    const std::size_t tris = a.crown.indices.size() / 3;
    MESSAGE("grass triangles: " << tris);
    CHECK(tris <= 256);
    // Every blade triangle is drawn from both sides, with opposite winding.
    CHECK(tris % 2 == 0);
}

TEST_CASE("trees: single_mesh builds one merged mesh on the tree entity for foliage species (ADR-0962)") {
    procgen::register_components();
    scene::Scene s;
    const scene::Entity tree = s.create("Tree");
    auto& tc = s.world().add<TreeComponent>(tree);
    tc.kind = TreeKind::Branched;
    tc.single_mesh = true;
    Uuid leaves;
    REQUIRE(Uuid::parse("a3e1f0c2-6b7d-4e58-9c14-2f8b5d7e0a32", leaves));
    tc.leaf_material = leaves;
    CHECK(build_trees(s) == 1);
    CHECK(s.children(tree).empty());
    const auto* pm = s.world().get<scene::ProceduralMeshComponent>(tree);
    const auto* mr = s.world().get<scene::MeshRendererComponent>(tree);
    REQUIRE(pm);
    REQUIRE(pm->mesh);
    REQUIRE(mr);
    CHECK(mr->material_asset == leaves);
    CHECK(mr->primitive.empty());
    // Same triangles as the trunk and crown together, every index in range, colours per vertex.
    const TreeMeshes parts = build_tree_meshes(s.world().get<TreeComponent>(tree)->settings());
    CHECK(pm->mesh->indices.size() == parts.trunk.indices.size() + parts.crown.indices.size());
    CHECK(pm->mesh->positions.size() == parts.trunk.positions.size() + parts.crown.positions.size());
    CHECK(pm->mesh->colors.size() == pm->mesh->positions.size());
    CHECK(*std::max_element(pm->mesh->indices.begin(), pm->mesh->indices.end()) < pm->mesh->positions.size());
    CHECK(pm->mesh->bounds.max.y > 3.0f);
    CHECK(build_trees(s) == 0);

    // Turning it off goes back to the two child parts and drops the merged mesh.
    s.world().get<TreeComponent>(tree)->single_mesh = false;
    CHECK(build_trees(s) == 1);
    CHECK(s.children(tree).size() == 2);
    CHECK_FALSE(s.world().has<scene::ProceduralMeshComponent>(tree));
    // And on again: the children go.
    s.world().get<TreeComponent>(tree)->single_mesh = true;
    CHECK(build_trees(s) == 1);
    CHECK(s.children(tree).empty());
    CHECK(s.world().has<scene::ProceduralMeshComponent>(tree));
}

namespace {
// A compiler-independent fingerprint of a tree mesh: topology (vertex and index counts, the
// indices themselves) must match exactly, positions only to float rounding. A bit-exact hash of
// the positions differed between GCC 13 and GCC 15, which round the same trigonometry differently.
struct MeshPrint {
    std::uint64_t topology{0xcbf29ce484222325ull};
    std::size_t vertices{0};
    double sum[3]{0, 0, 0};
    double sum_sq{0};
};

MeshPrint mesh_print(const TreeMeshes& m) {
    MeshPrint r;
    for (const auto* p : {&m.trunk, &m.crown}) {
        r.vertices += p->positions.size();
        r.topology = (r.topology ^ p->positions.size()) * 1099511628211ull;
        for (const std::uint32_t i : p->indices) r.topology = (r.topology ^ i) * 1099511628211ull;
        for (const auto& v : p->positions) {
            r.sum[0] += v.x;
            r.sum[1] += v.y;
            r.sum[2] += v.z;
            r.sum_sq += double(v.x) * v.x + double(v.y) * v.y + double(v.z) * v.z;
        }
    }
    return r;
}
} // namespace

TEST_CASE("trees: the default branched shape is unchanged by the growth presets (ADR-0977)") {
    // Fingerprints of the ADR-0959 generator before the presets were added (recorded where its
    // bit-exact checksums still matched: 13649339004897508994 for height 8, 12028238825520928543
    // for 0.8).
    struct Golden {
        float height;
        std::uint64_t topology;
        std::size_t vertices;
        double sum[3];
        double sum_sq;
    };
    const Golden golden[] = {
        {8.0f, 10500507263309946797ull, 22948, {-9757.688582, 108239.629225, -4091.455397}, 633326.623765},
        {0.8f, 10500507263309946797ull, 22948, {-7841.994471, 29009.835001, -3528.845105}, 130841.387521},
    };
    for (const Golden& g : golden) {
        CAPTURE(g.height);
        TreeSettings st;
        st.kind = TreeKind::Branched;
        st.seed = 7;
        st.height = g.height;
        st.crown_radius = 2.5f;
        const MeshPrint p = mesh_print(build_tree_meshes(st));
        if (std::getenv("GAMUT_PRINT_TREE_GOLDEN"))
            MESSAGE(std::format("{{{}f, {}ull, {}, {{{:.6f}, {:.6f}, {:.6f}}}, {:.6f}}},", g.height, p.topology, p.vertices,
                                p.sum[0], p.sum[1], p.sum[2], p.sum_sq));
        CHECK(p.topology == g.topology);
        CHECK(p.vertices == g.vertices);
        const double tol = 1e-5 * std::max<double>(1.0, double(g.vertices));
        // Absolute: about 1e-5 per vertex of float drift between compilers and libm versions
        // (doctest's Approx::scale only widens the relative margin, which failed by ~0.004 on CI).
        for (int k = 0; k < 3; ++k) {
            CAPTURE(k);
            CHECK(std::abs(p.sum[k] - g.sum[k]) <= tol + 1e-6 * std::abs(g.sum[k]));
        }
        CHECK(p.sum_sq == doctest::Approx(g.sum_sq).epsilon(1e-6));
    }
}

namespace {
float mean_y(const scene::ProceduralMesh& m) {
    double y = 0;
    for (const auto& p : m.positions) y += p.y;
    return m.positions.empty() ? 0.0f : static_cast<float>(y / static_cast<double>(m.positions.size()));
}
// Widest horizontal reach of the vertices within a height band.
float reach_between(const scene::ProceduralMesh& m, float y0, float y1) {
    float r = 0;
    for (const auto& p : m.positions)
        if (p.y >= y0 && p.y < y1) r = std::max(r, std::sqrt(p.x * p.x + p.z * p.z));
    return r;
}
TreeSettings shaped(TreeShape shape) {
    TreeSettings st;
    st.kind = TreeKind::Branched;
    st.seed = 11;
    st.height = 10.0f;
    st.crown_radius = 3.0f;
    st.shape = shape;
    return st;
}
} // namespace

TEST_CASE("trees: growth presets give oak, birch, pine, willow and bush their silhouettes (ADR-0977)") {
    const TreeMeshes def = build_tree_meshes(shaped(TreeShape::Default));
    for (const TreeShape sh : {TreeShape::Oak, TreeShape::Birch, TreeShape::Pine, TreeShape::Willow, TreeShape::Bush}) {
        CAPTURE(static_cast<int>(sh));
        const TreeMeshes m = build_tree_meshes(shaped(sh));
        REQUIRE_FALSE(m.trunk.indices.empty());
        REQUIRE_FALSE(m.crown.indices.empty());
        CHECK(m.crown.indices.size() % 12 == 0);
        for (const auto* p : {&m.trunk, &m.crown})
            for (const auto& v : p->positions) REQUIRE(std::isfinite(v.x + v.y + v.z));
        const float top = std::max(max_y(m.crown), max_y(m.trunk));
        CHECK(top > 0.7f * 10.0f);
        CHECK(top < 1.35f * 10.0f);
        const std::size_t tris = (m.trunk.indices.size() + m.crown.indices.size()) / 3;
        MESSAGE("shape " << static_cast<int>(sh) << ": " << tris << " triangles, leaves mean y " << mean_y(m.crown) << ", reach "
                         << max_radius(m.crown));
        CHECK(tris < 60000);
        CHECK(build_tree_meshes(shaped(sh)).crown.positions == m.crown.positions); // deterministic
    }
    // Pine: a cone, wider near the bottom of the crown than near the top.
    const TreeMeshes pine = build_tree_meshes(shaped(TreeShape::Pine));
    CHECK(reach_between(pine.crown, 2.0f, 5.0f) > 1.5f * reach_between(pine.crown, 7.5f, 10.0f));
    // Willow: branches hang, so its lowest leaves (5th percentile) sit below where its limbs start (4.2 m).
    {
        std::vector<float> ys;
        for (const auto& p : build_tree_meshes(shaped(TreeShape::Willow)).crown.positions) ys.push_back(p.y);
        std::nth_element(ys.begin(), ys.begin() + static_cast<std::ptrdiff_t>(ys.size() / 20), ys.end());
        CHECK(ys[ys.size() / 20] < 4.2f);
    }
    // Bush: leaves reach down to the ground; a tree's crown starts well above it.
    float bush_low = 1e9f, def_low = 1e9f;
    for (const auto& p : build_tree_meshes(shaped(TreeShape::Bush)).crown.positions) bush_low = std::min(bush_low, p.y);
    for (const auto& p : def.crown.positions) def_low = std::min(def_low, p.y);
    CHECK(bush_low < 0.25f * 10.0f);
    CHECK(def_low > bush_low + 1.0f);
    // Birch: slimmer trunk than oak.
    CHECK(max_radius(build_tree_meshes(shaped(TreeShape::Birch)).trunk) < max_radius(build_tree_meshes(shaped(TreeShape::Oak)).trunk));
}

TEST_CASE("trees: branch density, droop and leaf density adjust any preset (ADR-0977)") {
    TreeSettings st = shaped(TreeShape::Oak);
    const TreeMeshes base = build_tree_meshes(st);
    st.branch_density = 2.0f;
    CHECK(build_tree_meshes(st).trunk.indices.size() > base.trunk.indices.size() * 3 / 2);
    st = shaped(TreeShape::Oak);
    st.droop = 1.0f;
    CHECK(mean_y(build_tree_meshes(st).crown) < mean_y(base.crown));
    st = shaped(TreeShape::Oak);
    st.leaf_density = 0.0f;
    const TreeMeshes bare = build_tree_meshes(st);
    CHECK(bare.crown.indices.empty());
    CHECK_FALSE(bare.trunk.indices.empty());
    st = shaped(TreeShape::Oak);
    st.gnarliness = std::numeric_limits<float>::quiet_NaN();
    st.branch_density = std::numeric_limits<float>::infinity();
    const TreeMeshes odd = build_tree_meshes(st);
    for (const auto& v : odd.trunk.positions) REQUIRE(std::isfinite(v.x + v.y + v.z));
    CHECK(odd.trunk.indices.size() == base.trunk.indices.size()); // non-finite values fall back to the preset
}

TEST_CASE("trees: the Tree component reflects the growth controls and rebuilds on change (ADR-0977)") {
    procgen::register_tree_components();
    const auto* schema = scene::find_schema("Tree");
    REQUIRE(schema);
    for (const char* f : {"shape", "branch_density", "gnarliness", "droop", "twist", "leaf_size", "leaf_density"}) {
        CAPTURE(f);
        CHECK(std::any_of(schema->fields.begin(), schema->fields.end(), [&](const auto& x) { return x.name == f; }));
    }
    scene::Scene s;
    const auto e = s.create("Tree");
    auto& tc = s.world().add<TreeComponent>(e);
    tc.kind = TreeKind::Branched;
    tc.single_mesh = true;
    CHECK(build_trees(s) == 1);
    CHECK(build_trees(s) == 0);
    s.world().get<TreeComponent>(e)->shape = TreeShape::Pine;
    CHECK(build_trees(s) == 1);
    s.world().get<TreeComponent>(e)->droop = 0.5f;
    CHECK(build_trees(s) == 1);
}
