// SPDX-License-Identifier: Apache-2.0
// Virtualised geometry (ADR-0700): cluster hierarchy build and the per-view cluster cut.
#if defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define GAMUT_VG_UNDER_SANITIZER 1
#endif
#endif
#ifndef GAMUT_VG_UNDER_SANITIZER
#define GAMUT_VG_UNDER_SANITIZER 0
#endif
#include "doctest.h"
#include "gamut/render/virtual_geometry.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <ostream>
#include <set>

using namespace gamut;
using namespace gamut::render;
using math::Vec3;

namespace {

// A closed, seam-free sphere: subdivided icosahedron with shared vertices.
MeshData make_icosphere(std::uint32_t subdivisions, float radius = 1.0f) {
    const float t = (1.0f + std::sqrt(5.0f)) / 2.0f;
    std::vector<Vec3> p = {{-1, t, 0}, {1, t, 0}, {-1, -t, 0}, {1, -t, 0}, {0, -1, t}, {0, 1, t},
                           {0, -1, -t}, {0, 1, -t}, {t, 0, -1}, {t, 0, 1}, {-t, 0, -1}, {-t, 0, 1}};
    std::vector<std::uint32_t> f = {0, 11, 5, 0, 5, 1, 0, 1, 7, 0, 7, 10, 0, 10, 11, 1, 5, 9, 5, 11, 4,
                                    11, 10, 2, 10, 7, 6, 7, 1, 8, 3, 9, 4, 3, 4, 2, 3, 2, 6, 3, 6, 8,
                                    3, 8, 9, 4, 9, 5, 2, 4, 11, 6, 2, 10, 8, 6, 7, 9, 8, 1};
    for (std::uint32_t s = 0; s < subdivisions; ++s) {
        std::map<std::pair<std::uint32_t, std::uint32_t>, std::uint32_t> mid;
        auto midpoint = [&](std::uint32_t a, std::uint32_t b) {
            const auto key = std::minmax(a, b);
            if (auto it = mid.find(key); it != mid.end()) return it->second;
            p.push_back((p[a] + p[b]) * 0.5f);
            return mid[key] = static_cast<std::uint32_t>(p.size() - 1);
        };
        std::vector<std::uint32_t> g;
        for (std::size_t i = 0; i < f.size(); i += 3) {
            const std::uint32_t a = f[i], b = f[i + 1], c = f[i + 2];
            const std::uint32_t ab = midpoint(a, b), bc = midpoint(b, c), ca = midpoint(c, a);
            g.insert(g.end(), {a, ab, ca, b, bc, ab, c, ca, bc, ab, bc, ca});
        }
        f = std::move(g);
    }
    MeshData m;
    for (const Vec3& v : p) {
        Vertex3D vx;
        vx.position = normalize(v) * radius;
        vx.normal = normalize(v);
        m.vertices.push_back(vx);
    }
    m.indices = std::move(f);
    return m;
}

// Undirected edges keyed by welded position; a closed surface uses every edge exactly twice.
// With `holes_only`, only edges used an odd number of times count (a crack or hole); an edge used
// four times is a fold, which the simplifier can make near complex vertices such as pole fans.
std::size_t open_edges(const MeshData& m, const std::vector<std::uint32_t>& idx, bool holes_only = false) {
    std::map<std::array<long, 3>, std::uint32_t> weld;
    auto id = [&](std::uint32_t v) {
        const Vec3 p = m.vertices[v].position;
        const std::array<long, 3> k{std::lround(p.x * 1e5f), std::lround(p.y * 1e5f), std::lround(p.z * 1e5f)};
        return weld.emplace(k, static_cast<std::uint32_t>(weld.size())).first->second;
    };
    std::map<std::pair<std::uint32_t, std::uint32_t>, int> edges;
    for (std::size_t t = 0; t + 2 < idx.size(); t += 3) {
        const std::uint32_t a = id(idx[t]), b = id(idx[t + 1]), c = id(idx[t + 2]);
        if (a == b || b == c || c == a) continue; // degenerate after welding
        for (auto e : {std::minmax(a, b), std::minmax(b, c), std::minmax(c, a)}) ++edges[e];
    }
    std::size_t open = 0;
    for (const auto& [e, n] : edges)
        if (holes_only ? n % 2 != 0 : n != 2) {
            ++open;
            if (std::getenv("VG_DEBUG")) std::printf("edge %u-%u used %d times\n", e.first, e.second, n);
        }
    return open;
}

ClusterView view_from(Vec3 eye, float error_pixels = 1.0f) {
    ClusterView v;
    v.eye = eye;
    v.pixels_per_unit = 1080.0f / (2.0f * std::tan(math::radians(60.0f) * 0.5f));
    v.error_pixels = error_pixels;
    return v;
}

} // namespace

TEST_CASE("virtual geometry: hierarchy of a closed mesh is valid and coarsens level by level (ADR-0700)") {
    const MeshData mesh = make_icosphere(6); // 81,920 triangles
    auto built = build_virtual_geometry(mesh);
    REQUIRE(built);
    const VirtualGeometry& vg = *built;
    CHECK(validate_virtual_geometry(vg).empty());
    CHECK(vg.triangle_count(0) == mesh.triangle_count());
    CHECK(vg.level_count >= 6);
    for (std::uint32_t l = 1; l < vg.level_count; ++l) CHECK(vg.triangle_count(l) < vg.triangle_count(l - 1));
    CHECK(vg.root_triangle_count() < mesh.triangle_count() / 50);
    for (const VirtualCluster& c : vg.clusters) {
        CHECK(c.triangle_count() <= 124);
        if (!c.root()) CHECK(c.parent_error >= c.error);
    }
    // Total storage stays a small multiple of the mesh (a halving series: about 2x plus clusters).
    CHECK(vg.indices.size() < mesh.indices.size() * 25 / 10);
    std::printf("virtual geometry: %zu triangles -> %zu clusters, %u levels, %zu root triangles, %zu KiB\n",
                mesh.triangle_count(), vg.clusters.size(), vg.level_count, vg.root_triangle_count(),
                vg.memory_bytes() / 1024);
}

TEST_CASE("virtual geometry: a zero budget draws every original triangle, a far view only the roots (ADR-0700)") {
    const MeshData mesh = make_icosphere(5);
    auto vg = build_virtual_geometry(mesh);
    REQUIRE(vg);
    std::vector<std::uint32_t> sel;
    ClusterSelectionStats st;
    select_clusters(*vg, view_from({0, 0, 5}, 0.0f), sel, &st);
    CHECK(st.triangles == mesh.triangle_count());
    std::vector<std::uint32_t> idx;
    gather_cluster_indices(*vg, sel, idx);
    std::multiset<std::array<std::uint32_t, 3>> a, b;
    for (std::size_t t = 0; t < idx.size(); t += 3) {
        std::array<std::uint32_t, 3> k{idx[t], idx[t + 1], idx[t + 2]};
        std::rotate(k.begin(), std::min_element(k.begin(), k.end()), k.end());
        a.insert(k);
    }
    for (std::size_t t = 0; t < mesh.indices.size(); t += 3) {
        std::array<std::uint32_t, 3> k{mesh.indices[t], mesh.indices[t + 1], mesh.indices[t + 2]};
        std::rotate(k.begin(), std::min_element(k.begin(), k.end()), k.end());
        b.insert(k);
    }
    CHECK(a == b); // same triangles with the same winding

    sel.clear();
    select_clusters(*vg, view_from({0, 0, 1e6f}), sel, &st);
    CHECK(st.triangles == vg->root_triangle_count());
    for (std::uint32_t id : sel) CHECK(vg->clusters[id].root());
}

TEST_CASE("virtual geometry: every cut is watertight and detail falls with distance (ADR-0700)") {
    const MeshData mesh = make_icosphere(6);
    auto vg = build_virtual_geometry(mesh);
    REQUIRE(vg);
    std::size_t previous = mesh.triangle_count() + 1;
    for (float distance : {1.05f, 1.5f, 3.0f, 8.0f, 20.0f, 60.0f, 200.0f, 1000.0f, 1e5f}) {
        std::vector<std::uint32_t> sel, idx;
        ClusterSelectionStats st;
        select_clusters(*vg, view_from({0, 0.3f * distance, distance}), sel, &st);
        gather_cluster_indices(*vg, sel, idx);
        INFO("distance " << distance << ": " << st.triangles << " triangles");
        CHECK(open_edges(mesh, idx) == 0);
        CHECK(st.triangles <= previous);
        previous = st.triangles;
    }
    CHECK(previous < mesh.triangle_count() / 50);
    {
        // Merged runs cover exactly the selected triangles, in far fewer ranges than clusters.
        std::vector<std::uint32_t> sel;
        std::vector<ClusterRun> runs;
        select_clusters(*vg, view_from({0, 0.9f, 3.0f}), sel);
        const std::size_t tris = cluster_runs(*vg, sel, 1000, runs);
        std::size_t covered = 0;
        for (const ClusterRun& r : runs) {
            CHECK(r.first_index >= 1000);
            covered += r.index_count / 3;
        }
        CHECK(covered == tris);
        CHECK(runs.size() < sel.size());
        std::printf("virtual geometry runs: %zu clusters in %zu ranges at 3 m\n", sel.size(), runs.size());
    }
    // Mixed levels in one cut: a camera grazing the surface draws near parts fine and far parts coarse.
    std::vector<std::uint32_t> sel, idx;
    select_clusters(*vg, view_from({0, 0, 1.02f}, 2.0f), sel);
    std::set<int> levels;
    for (std::uint32_t id : sel) levels.insert(vg->clusters[id].level);
    CHECK(levels.size() >= 3);
    gather_cluster_indices(*vg, sel, idx);
    CHECK(open_edges(mesh, idx) == 0);
}

TEST_CASE("virtual geometry: open meshes and uv seams stay crack-free (ADR-0700)") {
    // A UV sphere has duplicated seam vertices (u = 0 and u = 1) and pole fans. make_uv_sphere's
    // copies differ in the last bits (sin(2 pi) != 0), which makes them separate borders rather
    // than a seam; snap them so they share positions exactly, as an importer's welded mesh would.
    MeshData sphere = make_uv_sphere(1.0f, 128, 64);
    for (std::uint32_t r = 0; r <= 64; ++r) {
        Vertex3D* row = &sphere.vertices[r * 129];
        row[128].position = row[0].position;
        if (r == 0 || r == 64)
            for (std::uint32_t k = 0; k <= 128; ++k) row[k].position = {0, r == 0 ? 1.0f : -1.0f, 0};
    }
    auto vs = build_virtual_geometry(sphere);
    REQUIRE(vs);
    CHECK(validate_virtual_geometry(*vs).empty());
    REQUIRE(open_edges(sphere, sphere.indices) == 0);
    for (float distance : {1.2f, 2.0f, 10.0f, 40.0f, 300.0f}) {
        std::vector<std::uint32_t> sel, idx;
        select_clusters(*vs, view_from({0.5f, distance, 0.25f * distance}), sel);
        gather_cluster_indices(*vs, sel, idx);
        INFO("sphere, distance " << distance);
        CHECK(open_edges(sphere, idx, true) == 0);
    }
    // Dense planes: the outer border may be simplified, but no crack may open inside. Flat regions
    // let the simplifier emit zero-area slivers over collinear locked border vertices on both sides
    // of a group border; such an overlap uses its edges an even number of times and draws nothing,
    // so only odd-use edges (holes) count. The resolutions and sub-micron height jitter reproduce
    // the cases that differed between compilers (ADR-0710); folds are removed at build time.
    for (const auto& [res, jitter] : std::array<std::pair<std::uint32_t, float>, 5>{
             {{160u, 0.0f}, {150u, 1e-6f}, {180u, 1e-6f}, {150u, 1e-8f}, {200u, 3e-6f}}}) {
        MeshData plane = make_plane({10, 10}, res);
        std::uint32_t k = 0;
        for (Vertex3D& v : plane.vertices) v.position.y += jitter * static_cast<float>((k++ * 2654435761u) % 7u);
        auto vp = build_virtual_geometry(plane);
        REQUIRE(vp);
        CHECK(validate_virtual_geometry(*vp).empty());
        for (float distance : {1.0f, 2.0f, 5.0f, 10.0f, 40.0f, 300.0f}) {
            std::vector<std::uint32_t> sel, idx;
            select_clusters(*vp, view_from({0.5f, distance, 0.25f * distance}), sel);
            gather_cluster_indices(*vp, sel, idx);
            std::map<std::pair<std::uint32_t, std::uint32_t>, int> edges;
            for (std::size_t t = 0; t < idx.size(); t += 3)
                for (int e = 0; e < 3; ++e) ++edges[std::minmax(idx[t + e], idx[t + (e + 1) % 3])];
            std::size_t inner_open = 0;
            for (const auto& [e, n] : edges) {
                if (n % 2 == 0) continue;
                const Vec3 a = plane.vertices[e.first].position, b = plane.vertices[e.second].position;
                const auto on_border = [](Vec3 p) { return std::abs(std::abs(p.x) - 5.0f) < 1e-4f || std::abs(std::abs(p.z) - 5.0f) < 1e-4f; };
                if (!(on_border(a) && on_border(b))) ++inner_open;
            }
            INFO("plane " << res << " jitter " << jitter << ", distance " << distance);
            CHECK(inner_open == 0);
        }
    }
}

TEST_CASE("virtual geometry: frustum and backface culling reject clusters without touching the cut (ADR-0700)") {
    const MeshData mesh = make_icosphere(5);
    auto vg = build_virtual_geometry(mesh);
    REQUIRE(vg);
    ClusterView v = view_from({0, 0, 4});
    const math::Mat4 proj = math::Mat4::perspective(math::radians(60.0f), 16.0f / 9.0f, 0.1f, 100.0f);
    const math::Frustum toward = math::Frustum::from_matrix(proj * math::Mat4::look_at({0, 0, 4}, {0, 0, 0}, {0, 1, 0}));
    const math::Frustum away = math::Frustum::from_matrix(proj * math::Mat4::look_at({0, 0, 4}, {0, 0, 8}, {0, 1, 0}));
    std::vector<std::uint32_t> all, sel;
    ClusterSelectionStats base, st;
    select_clusters(*vg, v, all, &base);
    v.frustum = &away;
    select_clusters(*vg, v, sel, &st);
    CHECK(sel.empty());
    // The hierarchy (ADR-1650) rejects whole branches before their clusters are counted; the
    // linear reference path tests each cluster, so it counts every one the cut would have drawn.
    v.linear = true;
    select_clusters(*vg, v, sel, &st);
    CHECK(sel.empty());
    CHECK(st.frustum_culled == base.selected);
    v.linear = false;
    sel.clear();
    v.frustum = &toward;
    v.backface_culling = true;
    select_clusters(*vg, v, sel, &st);
    CHECK(st.frustum_culled == 0);
    CHECK(st.backface_culled > base.selected / 5); // the far hemisphere
    CHECK(st.selected + st.backface_culled == base.selected);
    // Every culled cluster really faces away: no triangle of it points at the eye.
    std::set<std::uint32_t> kept(sel.begin(), sel.end());
    for (std::uint32_t id : all) {
        if (kept.count(id)) continue;
        const VirtualCluster& c = vg->clusters[id];
        for (std::uint32_t k = 0; k < c.index_count; k += 3) {
            const Vec3 a = mesh.vertices[vg->indices[c.first_index + k]].position;
            const Vec3 b = mesh.vertices[vg->indices[c.first_index + k + 1]].position;
            const Vec3 d = mesh.vertices[vg->indices[c.first_index + k + 2]].position;
            const Vec3 n = cross(b - a, d - a);
            CHECK(dot(n, Vec3{0, 0, 4} - a) <= 1e-6f);
        }
    }
    // A scaled, moved instance selects what the equivalent camera move selects.
    ClusterView scaled = view_from({0, 0, 40});
    scaled.model = math::Mat4::translation({0, 0, 0}) * math::Mat4::scale({10, 10, 10});
    std::vector<std::uint32_t> a, b;
    select_clusters(*vg, scaled, a);
    select_clusters(*vg, view_from({0, 0, 4}), b);
    CHECK(a == b);
}

TEST_CASE("virtual geometry: binary form round-trips and rejects damage (ADR-0700)") {
    auto vg = build_virtual_geometry(make_icosphere(4));
    REQUIRE(vg);
    const auto bytes = serialize_virtual_geometry(*vg);
    auto back = deserialize_virtual_geometry(bytes);
    REQUIRE(back);
    CHECK(back->indices == vg->indices);
    REQUIRE(back->clusters.size() == vg->clusters.size());
    CHECK(serialize_virtual_geometry(*back) == bytes);
    auto truncated = bytes;
    truncated.resize(bytes.size() - 3);
    CHECK_FALSE(deserialize_virtual_geometry(truncated));
    auto bad_version = bytes;
    bad_version[4] = 99;
    auto r = deserialize_virtual_geometry(bad_version);
    REQUIRE_FALSE(r);
    CHECK(r.error().code == ErrorCode::VersionMismatch);
    auto bad_index = bytes;
    bad_index[bad_index.size() - 1] = 0xFF; // last index far beyond the vertex count
    CHECK_FALSE(deserialize_virtual_geometry(bad_index));
    CHECK_FALSE(deserialize_virtual_geometry({}));
    // Deterministic build.
    auto again = build_virtual_geometry(make_icosphere(4));
    REQUIRE(again);
    CHECK(serialize_virtual_geometry(*again) == bytes);
}

TEST_CASE("virtual geometry: refuses unusable input (ADR-0700)") {
    MeshData empty;
    CHECK_FALSE(build_virtual_geometry(empty));
    MeshData skinned = make_icosphere(1);
    skinned.skin.resize(skinned.vertices.size());
    CHECK(build_virtual_geometry(skinned).error().code == ErrorCode::Unsupported);
    MeshData broken = make_icosphere(1);
    broken.indices[0] = 100000;
    CHECK_FALSE(build_virtual_geometry(broken));
    VirtualGeometrySettings s;
    s.max_triangles = 400;
    CHECK_FALSE(build_virtual_geometry(make_icosphere(1), s));
    // A single cluster mesh is its own root.
    auto tiny = build_virtual_geometry(make_cube());
    REQUIRE(tiny);
    CHECK(tiny->clusters.size() == 1);
    CHECK(tiny->clusters[0].root());
    CHECK(validate_virtual_geometry(*tiny).empty());
}

TEST_CASE("virtual geometry: build and selection budget on a 1.3M-triangle mesh (ADR-0700)") {
    const MeshData mesh = make_icosphere(8); // 1,310,720 triangles
    const auto t0 = std::chrono::steady_clock::now();
    auto vg = build_virtual_geometry(mesh);
    const auto t1 = std::chrono::steady_clock::now();
    REQUIRE(vg);
    std::vector<std::uint32_t> sel;
    sel.reserve(vg->clusters.size());
    ClusterSelectionStats st;
    constexpr int kRuns = 20;
    const auto t2 = std::chrono::steady_clock::now();
    for (int i = 0; i < kRuns; ++i) {
        sel.clear();
        select_clusters(*vg, view_from({0, 0.5f, 3.0f}), sel, &st);
    }
    const auto t3 = std::chrono::steady_clock::now();
    // The linear reference scan the hierarchy replaced (ADR-1650), for the record.
    ClusterView linear = view_from({0, 0.5f, 3.0f});
    linear.linear = true;
    std::vector<std::uint32_t> reference;
    ClusterSelectionStats lst;
    const auto t4 = std::chrono::steady_clock::now();
    for (int i = 0; i < kRuns; ++i) {
        reference.clear();
        select_clusters(*vg, linear, reference, &lst);
    }
    const auto t5 = std::chrono::steady_clock::now();
    CHECK(reference == sel);
    CHECK(st.tested < lst.tested);
    std::printf("virtual geometry budget: linear scan %.3f ms testing %zu clusters, hierarchy tested %zu clusters "
                "and %zu nodes\n",
                std::chrono::duration<double, std::milli>(t5 - t4).count() / kRuns, lst.tested, st.tested,
                st.nodes_visited);
    const double build_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    const double select_ms = std::chrono::duration<double, std::milli>(t3 - t2).count() / kRuns;
    std::printf("virtual geometry budget: build %.0f ms for %zu triangles (%zu clusters); select %.3f ms, %zu of %zu "
                "triangles drawn at 3 m\n",
                build_ms, mesh.triangle_count(), vg->clusters.size(), select_ms, st.triangles, mesh.triangle_count());
    CHECK(st.triangles < mesh.triangle_count() / 4);
    // Linear scan over ~22k clusters: 20 ms in optimised builds; instrumented builds (Debug,
    // sanitizers) only get a sanity bound, they ran 26 ms under ASan+UBSan in CI.
#if !defined(NDEBUG) || defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__) || GAMUT_VG_UNDER_SANITIZER
    CHECK(select_ms < 200.0);
#else
    CHECK(select_ms < 20.0);
#endif
}

namespace {

// Deterministic generator for the equivalence sweep.
struct Lcg {
    std::uint32_t s;
    float next() {
        s = s * 1664525u + 1013904223u;
        return static_cast<float>(s >> 8) / 16777216.0f;
    }
    float range(float a, float b) { return a + (b - a) * next(); }
};

} // namespace

TEST_CASE("virtual geometry: the culling hierarchy gives exactly the linear cut for any view (ADR-1650)") {
    MeshData mesh = make_icosphere(6);
    // An uneven surface so groups differ in error and size, not only in place.
    for (Vertex3D& v : mesh.vertices)
        v.position = v.position * (1.0f + 0.15f * std::sin(7.0f * v.position.x) * std::cos(5.0f * v.position.z));
    auto vg = build_virtual_geometry(mesh);
    REQUIRE(vg);
    REQUIRE_FALSE(vg->nodes.empty());
    CHECK(vg->node_clusters.size() == vg->clusters.size());
    CHECK(vg->node_roots.size() == vg->level_count);
    {
        // Every cluster sits in exactly one leaf, and every node's spheres contain its clusters'.
        std::vector<int> seen(vg->clusters.size(), 0);
        for (std::uint32_t id : vg->node_clusters) ++seen[id];
        CHECK(std::all_of(seen.begin(), seen.end(), [](int n) { return n == 1; }));
        const auto inside = [](math::Vec4 outer, math::Vec4 inner) {
            return length(inner.xyz() - outer.xyz()) + inner.w <= outer.w + 1e-6f;
        };
        for (const VirtualClusterNode& n : vg->nodes) {
            if (!n.leaf()) continue;
            for (std::uint32_t k = 0; k < n.count; ++k) {
                const VirtualCluster& c = vg->clusters[vg->node_clusters[n.first + k]];
                CHECK(inside(n.bounds, c.bounds));
                CHECK(inside(n.lod_bounds, c.lod_bounds));
                if (!c.root()) CHECK(inside(n.parent_bounds, c.parent_bounds));
                CHECK(n.min_error <= c.error);
                CHECK(n.max_parent_error >= c.parent_error);
            }
        }
    }
    const math::Mat4 proj = math::Mat4::perspective(math::radians(60.0f), 16.0f / 9.0f, 0.1f, 1e5f);
    Lcg rng{12345u};
    std::size_t tested = 0, linear_tested = 0, mismatches = 0;
    for (int i = 0; i < 400; ++i) {
        const float distance = std::exp(rng.range(std::log(1.2f), std::log(5e4f)));
        Vec3 dir{rng.range(-1, 1), rng.range(-1, 1), rng.range(-1, 1)};
        if (length(dir) < 1e-3f) dir = {0, 0, 1};
        ClusterView v = view_from(normalize(dir) * distance, rng.range(0.25f, 4.0f));
        const float scale = rng.range(0.2f, 3.0f);
        const bool stretched = i % 5 == 0;
        v.model = math::Mat4::translation({rng.range(-2, 2), rng.range(-2, 2), rng.range(-2, 2)}) *
                  math::Mat4::rotation(math::Quat::axis_angle({0, 1, 0}, rng.range(0.0f, 6.28f))) *
                  math::Mat4::scale(stretched ? Vec3{scale, scale * 0.5f, scale * 1.7f} : Vec3{scale});
        v.eye = v.eye * scale;
        math::Frustum frustum;
        if (i % 3 != 0) {
            const Vec3 target{rng.range(-1, 1) * scale, rng.range(-1, 1) * scale, rng.range(-1, 1) * scale};
            frustum = math::Frustum::from_matrix(proj * math::Mat4::look_at(v.eye, target + Vec3{0, 0, 1e-3f}, {0, 1, 0}));
            v.frustum = &frustum;
        }
        v.backface_culling = i % 2 == 0;
        v.orthographic = i % 17 == 0;
        if (v.orthographic) v.pixels_per_unit = rng.range(10.0f, 4000.0f);
        std::vector<std::uint32_t> a, b{7u}; // b starts non-empty: select appends
        ClusterSelectionStats sa, sb;
        select_clusters(*vg, v, a, &sa);
        ClusterView lin = v;
        lin.linear = true;
        select_clusters(*vg, lin, b, &sb);
        b.erase(b.begin());
        if (a != b) ++mismatches;
        CHECK(sa.selected == sb.selected);
        CHECK(sa.triangles == sb.triangles);
        tested += sa.tested + sa.nodes_visited;
        linear_tested += sb.tested;
    }
    CHECK(mismatches == 0);
    CHECK(tested * 2 < linear_tested); // the hierarchy does less than half the work over the sweep
    std::printf("virtual geometry hierarchy: %zu nodes over %zu clusters; sweep tested %zu nodes+clusters vs %zu linear\n",
                vg->nodes.size(), vg->clusters.size(), tested, linear_tested);
}

TEST_CASE("virtual geometry: the hierarchy survives the binary form and hand edits fall back to the scan (ADR-1650)") {
    auto vg = build_virtual_geometry(make_icosphere(4));
    REQUIRE(vg);
    auto back = deserialize_virtual_geometry(serialize_virtual_geometry(*vg));
    REQUIRE(back);
    CHECK(back->nodes.size() == vg->nodes.size());
    CHECK(back->node_clusters == vg->node_clusters);
    std::vector<std::uint32_t> a, b;
    select_clusters(*vg, view_from({0, 0.4f, 2.5f}), a);
    select_clusters(*back, view_from({0, 0.4f, 2.5f}), b);
    CHECK(a == b);
    // A hierarchy left stale by editing clusters is not trusted: selection scans every cluster.
    VirtualGeometry edited = *vg;
    edited.clusters.pop_back();
    ClusterSelectionStats st;
    std::vector<std::uint32_t> c;
    select_clusters(edited, view_from({0, 0.4f, 2.5f}), c, &st);
    CHECK(st.nodes_visited == 0);
    CHECK(st.tested == edited.clusters.size());
    build_cluster_hierarchy(edited);
    c.clear();
    select_clusters(edited, view_from({0, 0.4f, 2.5f}), c, &st);
    CHECK(st.nodes_visited > 0);
    // An empty hierarchy is harmless.
    VirtualGeometry none;
    build_cluster_hierarchy(none);
    CHECK(none.nodes.empty());
    c.clear();
    select_clusters(none, view_from({0, 0, 3}), c);
    CHECK(c.empty());
}
