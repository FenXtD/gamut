// SPDX-License-Identifier: Apache-2.0
// ADR-1127: a MIMIC Human's hairstyle as an engine strand groom in one call.
#include "gamut/anatomy/mimic.hpp"
#include "gamut/groom/field.hpp"
#include "gamut/groom/mimic.hpp"
#include "gamut/groom/simulation.hpp"
#include "gamut/core/json.hpp"

#include <doctest.h>

#include <chrono>
#include <algorithm>
#include <cmath>
#include <ostream>
#include <string>
#include <vector>

using namespace gamut;
using namespace gamut::groom;
using math::Vec3;
namespace mimic = gamut::anatomy::mimic;

namespace {
// Sanitizer builds run this code 10-40x slower, so the timing budget scales with them
// (as in groom_sim_tests.cpp).
#if defined(__SANITIZE_THREAD__) || defined(__SANITIZE_ADDRESS__)
constexpr double kTimeScale = 10.0;
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer) || __has_feature(address_sanitizer)
constexpr double kTimeScale = 10.0;
#else
constexpr double kTimeScale = 1.0;
#endif
#else
constexpr double kTimeScale = 1.0;
#endif

// Arc length over end-to-end distance of a polyline.
// Arc length: the guide keeps the lock's path (curl) when it samples densely enough. Chord-based
// ratios are useless here: tight afro locks have chords of a few mm, which the root snap moves.
float curliness(std::span<const Vec3> p) {
    float arc = 0;
    for (std::size_t i = 1; i < p.size(); ++i) arc += math::length(p[i] - p[i - 1]);
    return arc;
}
} // namespace

TEST_CASE("groom mimic (ADR-1127): every MIMIC hairstyle becomes a valid, simulated strand groom on the body") {
    const anatomy::Body body = mimic::generate();
    CHECK_FALSE(mimic_groom(body, mimic::HairOptions{.style = mimic::HairStyle::None}).ok());
    for (const mimic::HairStyle style : {mimic::HairStyle::Long, mimic::HairStyle::Curly, mimic::HairStyle::Afro, mimic::HairStyle::Wavy,
                                         mimic::HairStyle::Crop}) {
        mimic::HairOptions h;
        h.style = style;
        h.shape.roots = 0.6f;
        MimicGroomOptions o;
        o.strands_per_cm2 = 40; // test size
        const auto t0 = std::chrono::steady_clock::now();
        auto r = mimic_groom(body, h, o);
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        REQUIRE(r.ok());
        const MimicGroom& m = r.value();
        REQUIRE(m.groom.layers.size() == 1);
        const Layer& l = m.groom.layers[0];
        CHECK(validate(m.groom).ok());
        CHECK(l.guides.size() == m.locks);
        const double want = double(o.strands_per_cm2) * m.scalp_area_cm2;
        std::size_t subbed = 0;
        for (const Strand& s : l.strands) subbed += s.sub_seed != kNoSubSeed;
        const mimic::HairTexture tex = mimic::hair_texture(h);
        // Lock curl survives the resampling to guides.
        double lock_curl = 0, guide_curl = 0;
        mimic::HairLocks locks;
        REQUIRE(mimic::grow_hair_locks(body, h, locks));
        for (std::size_t c = 0; c < locks.locks(); ++c) {
            lock_curl += curliness(std::span(locks.points).subspan(locks.first[c], locks.first[c + 1] - locks.first[c]));
            guide_curl += curliness(l.guides[c].points);
        }
        lock_curl /= double(locks.locks()), guide_curl /= double(locks.locks());
        MESSAGE(mimic::hair_style_names()[std::size_t(style)] << ": " << m.locks << " locks, " << l.strands.size() << " strands (want "
                                                              << want << ") over " << m.scalp_area_cm2 << " cm2, " << l.style.segments
                                                              << " segments, " << subbed << " in sub-clumps, strand curl "
                                                              << l.style.curl_radius * 1000 << " mm, path length locks " << lock_curl
                                                              << " guides " << guide_curl << ", " << ms << " ms");
        CHECK(m.scalp_area_cm2 > 200);
        CHECK(m.scalp_area_cm2 < 900);
        CHECK(double(l.strands.size()) == doctest::Approx(want).epsilon(0.05));
        CHECK(guide_curl / lock_curl > 0.95); // linear resampling cuts a few corners
        CHECK(guide_curl / lock_curl < 1.01);
        if (l.style.sub_clump > 0.3f) CHECK(subbed > l.strands.size() / 5); // about 11 strands per lock at the test density
        CHECK(subbed > 0);
        CHECK(l.style.root_color.x < l.style.tip_color.x); // darker roots
        if (tex.curl > 0.5f) CHECK(l.style.sub_clump >= 0.4f);
        if (style == mimic::HairStyle::Afro) {
            CHECK(l.style.curl_radius > 0); // fibres coil inside the locks
            CHECK(strand_segments(l.style) > l.style.segments);
        } else {
            CHECK(l.style.curl_radius == 0.0f);
        }
        if (style == mimic::HairStyle::Wavy) CHECK(tex.flatness > 0.5f);
        // It renders and simulates on the head.
        StrandBuffer buf;
        deform_strands(l, guide_points(l), Lod{}, buf);
        bool finite = buf.strands == l.strands.size();
        for (const math::Vec4 p : buf.points) finite = finite && std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z);
        CHECK(finite);
        auto bind = bind_layer(l, m.scalp.surface);
        CHECK(bind.ok());
        GuideSim sim;
        sim.reset(l, Attachment{});
        sim.settle_rest(SimSettings{});
        for (int i = 0; i < 20; ++i) sim.step(1.0f / 60.0f, Attachment{}, SimSettings{});
        CHECK(sim.stats().max_stretch < 0.05f);
    }
}

TEST_CASE("groom mimic (ADR-1128): MIMIC brows, lashes and beard become strand layers on their authored paths") {
    anatomy::Body body = mimic::generate();
    CHECK_FALSE(mimic_face_groom(body, MimicFaceGroomOptions{.brows = false, .lashes = false, .beard = false}).ok());
    REQUIRE(mimic::add_beard(body, mimic::BeardOptions{.style = mimic::BeardStyle::Full}));
    const CardCurves brows = card_curves(body, "eye_brows");
    const CardCurves lashes = card_curves(body, "eye_lashes");
    const CardCurves beard = card_curves(body, "hair_beard");
    MESSAGE("cards: " << brows.cards() << " brow hairs, " << lashes.cards() << " lashes, " << beard.cards() << " beard cards");
    CHECK(brows.cards() > 600);
    CHECK(lashes.cards() > 200);
    CHECK(beard.cards() > 100);
    CHECK(brows.first[1] == 4); // three segments per brow hair
    const auto t0 = std::chrono::steady_clock::now();
    auto r = mimic_face_groom(body);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    REQUIRE(r.ok());
    const MimicFaceGroom& f = r.value();
    REQUIRE(f.groom.layers.size() == 3);
    CHECK(validate(f.groom).ok());
    const CardCurves* src[] = {&brows, &lashes, &beard};
    for (std::size_t i = 0; i < 3; ++i) {
        const Layer& l = f.groom.layers[i];
        CHECK(l.region == f.layers[i].region);
        CHECK(l.guides.size() == src[i]->cards());
        // Roots land on the skin within a millimetre and the tips stay where the cards end.
        double root_err = 0, tip_err = 0;
        for (std::size_t g = 0; g < l.guides.size(); ++g) {
            root_err = std::max<double>(root_err, math::length(l.guides[g].root - src[i]->points[src[i]->first[g]]));
            tip_err = std::max<double>(tip_err, math::length(l.guides[g].points.back() - src[i]->points[src[i]->first[g + 1] - 1]));
        }
        StrandBuffer buf;
        deform_strands(l, guide_points(l), Lod{}, buf);
        bool finite = buf.strands == l.strands.size();
        for (const math::Vec4 p : buf.points) finite = finite && std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z);
        MESSAGE(l.name << ": " << l.guides.size() << " guides, " << l.strands.size() << " strands, root error " << root_err * 1000
                       << " mm, tip error " << tip_err * 1000 << " mm, " << f.layers[i].surface.surface.indices.size() / 3 << " skin triangles");
        CHECK(finite);
        CHECK(root_err < (i == 0 ? 0.001 : 0.0015)); // lashes grow off the lid margin, beard cards start 0.5 mm under the skin
        CHECK(tip_err < 1e-5);
        if (i < 2) {
            CHECK(l.strands.size() == l.guides.size()); // one strand per authored hair
            // ... exactly on it.
            double off = 0;
            const std::uint32_t pp = buf.points_per_strand;
            for (std::size_t s = 0; s < l.strands.size(); ++s) {
                const Guide& g = l.guides[l.strands[s].guides[0]];
                const math::Vec4 tip = buf.points[s * pp + pp - 1];
                off = std::max<double>(off, math::length(Vec3{tip.x, tip.y, tip.z} - g.points.back()));
            }
            CHECK(off < 2e-4);
        } else {
            CHECK(l.strands.size() > 3 * l.guides.size());
        }
        CHECK(bind_layer(l, f.layers[i].surface.surface).ok());
    }
    MESSAGE("face groom built in " << ms << " ms");
    // MSVC Debug builds (no inlining, checked iterators) measured 7.2 s on the shared Windows
    // runner (run 51840691010), so they get three times the budget. GCC and Clang Debug builds
    // measured 5.7 s on the Linux runner with one test process per core (run 52092414239,
    // ADR-1331), so they get twice the budget.
#if defined(_MSC_VER) && !defined(__clang__) && !defined(NDEBUG)
    constexpr double kMsvcDebugScale = 3.0;
#elif !defined(NDEBUG)
    constexpr double kMsvcDebugScale = 2.0;
#else
    constexpr double kMsvcDebugScale = 1.0;
#endif
    CHECK(ms < 5000 * kTimeScale * kMsvcDebugScale);
}

TEST_CASE("groom mimic (ADR-1130): a MIMIC scalp and face groom round-trips through .vgroom") {
    anatomy::Body body = mimic::generate();
    REQUIRE(mimic::add_beard(body, mimic::BeardOptions{.style = mimic::BeardStyle::Short}));
    mimic::HairOptions h;
    h.style = mimic::HairStyle::Afro; // 128-segment guides
    auto scalp = mimic_groom(body, h, MimicGroomOptions{.strands_per_cm2 = 20});
    auto face = mimic_face_groom(body);
    REQUIRE(scalp.ok());
    REQUIRE(face.ok());
    Groom all;
    all.name = "mimic";
    for (Layer& l : scalp.value().groom.layers) all.layers.push_back(std::move(l));
    for (Layer& l : face.value().groom.layers) all.layers.push_back(std::move(l));
    REQUIRE(all.layers.size() == 4);
    const std::string text = json::stringify(to_json(all));
    auto doc = json::parse(text);
    REQUIRE(doc.ok());
    auto back = from_json(doc.value());
    REQUIRE(back.ok());
    REQUIRE(back.value().layers.size() == 4);
    for (std::size_t i = 0; i < 4; ++i) {
        const Layer& a = all.layers[i];
        const Layer& b = back.value().layers[i];
        CHECK(b.region == a.region);
        CHECK(b.guides.size() == a.guides.size());
        CHECK(b.style.segments == a.style.segments);
        CHECK(b.style.sub_clump == doctest::Approx(a.style.sub_clump));
        CHECK(b.style.curl_flatness == doctest::Approx(a.style.curl_flatness));
        CHECK(b.guides.back().points.back().x == doctest::Approx(a.guides.back().points.back().x).epsilon(1e-5));
    }
    CHECK(back.value().layers[0].style.segments == kMaxGuideSegments);
    MESSAGE(".vgroom of " << text.size() / 1024 << " KiB, " << stats(back.value()).guides << " guides");
}

TEST_CASE("groom mimic (ADR-1504): the cranium fit keeps scalp hair off a character's face") {
    const anatomy::Body body = mimic::generate();
    const std::vector<float> truth = mimic::scalp_mask(body);
    // Select the skin the Head joint subtree drives, as a character mesh's head selection does:
    // it holds the face, jaw and some neck, which drag a plain sphere fit down and forward.
    std::vector<char> tree(body.joints.size(), 0);
    for (std::size_t j = 0; j < body.joints.size(); ++j) {
        for (int k = static_cast<int>(j); k >= 0; k = body.joints[static_cast<std::size_t>(k)].parent) {
            if (body.joints[static_cast<std::size_t>(k)].name == "Head") {
                tree[j] = 1;
                break;
            }
        }
    }
    std::vector<float> w(body.positions.size(), 0.0f);
    for (std::size_t v = 0; v < w.size(); ++v)
        for (std::size_t k = 0; k < body.skin_joints[v].size(); ++k)
            if (tree[body.skin_joints[v][k]]) w[v] += body.skin_weights[v][k];
    std::vector<std::uint32_t> idx;
    for (const auto& p : body.parts)
        if (p.name == "skin")
            idx.insert(idx.end(), body.indices.begin() + p.first_index,
                       body.indices.begin() + p.first_index + p.index_count);
    auto sel = select_surface(body.positions, body.normals, idx, w, 0.5f);
    REQUIRE(sel.ok());
    const Surface& s = sel->surface;
    float eye_y = 0;
    for (const auto& j : body.joints)
        if (j.name.find("Eye") != std::string::npos) eye_y = std::max(eye_y, j.world_position.y);
    REQUIRE(eye_y > 0);

    struct Score {
        double outside{0}, inside{0};
        float hairline{9};
    };
    const auto score = [&](const Sphere& sp) {
        const std::vector<float> m = region_mask(s, Region::Scalp, sp, {0, 0, 1});
        Score r;
        for (std::size_t i = 0; i < m.size(); ++i) {
            const float t = truth[sel->source_vertices[i]];
            r.inside += std::min(m[i], t);
            r.outside += std::max(m[i] - t, 0.0f);
            if (m[i] > 0.5f && s.positions[i].z - sp.centre.z > 0.6f * sp.radius)
                r.hairline = std::min(r.hairline, s.positions[i].y);
        }
        return r;
    };
    const Score plain = score(fit_sphere(s.positions));
    const Score cranium = score(fit_head_sphere(s));
    MESSAGE("hair outside the scalp " << plain.outside << " -> " << cranium.outside << ", inside " << plain.inside
                                      << " -> " << cranium.inside << ", front hairline y " << plain.hairline << " -> "
                                      << cranium.hairline << " (eyes " << eye_y << ")");
    CHECK(cranium.outside < 0.3 * plain.outside);
    CHECK(cranium.inside > 0.9 * plain.inside);
    CHECK(cranium.hairline > eye_y + 0.03f); // above the brows, not down on them
}

TEST_CASE("groom mimic (ADR-1505): scalp guides grown against the head's field lie on it instead of leaving it") {
    const anatomy::Body body = mimic::generate();
    std::vector<char> tree(body.joints.size(), 0);
    for (std::size_t j = 0; j < body.joints.size(); ++j) {
        for (int k = static_cast<int>(j); k >= 0; k = body.joints[static_cast<std::size_t>(k)].parent) {
            if (body.joints[static_cast<std::size_t>(k)].name == "Head") {
                tree[j] = 1;
                break;
            }
        }
    }
    std::vector<float> w(body.positions.size(), 0.0f);
    for (std::size_t v = 0; v < w.size(); ++v)
        for (std::size_t k = 0; k < body.skin_joints[v].size(); ++k)
            if (tree[body.skin_joints[v][k]]) w[v] += body.skin_weights[v][k];
    std::vector<std::uint32_t> idx;
    for (const auto& p : body.parts)
        if (p.name == "skin")
            idx.insert(idx.end(), body.indices.begin() + p.first_index,
                       body.indices.begin() + p.first_index + p.index_count);
    auto sel = select_surface(body.positions, body.normals, idx, w, 0.5f);
    REQUIRE(sel.ok());
    Surface s = sel->surface;
    // An exact reference for measuring: finer than the field the groom grows against.
    const DistanceField reference = build_distance_field(s, {96, 0.12f});
    const auto t0 = std::chrono::steady_clock::now();
    const DistanceField grow = build_distance_field(s, {40, 0.03f}); // as build_surface_groom builds it
    MESSAGE(
        "growth field of " << s.indices.size() / 3 << " triangles in "
                           << std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count()
                           << " ms");
    s.mask = region_mask(s, Region::Scalp, fit_head_sphere(s), {0, 0, 1});
    Style st = region_style(Region::Scalp);
    st.sweep = 0.8f;
    st.lift = 0.25f;
    struct Spread {
        float p95{0};    // 95th percentile of the guide points' height above the head
        float inside{0}; // fraction of guide points more than 1 mm inside it
    };
    const auto measure = [&](const Layer& l) {
        std::vector<float> h;
        std::size_t in = 0;
        for (const Guide& g : l.guides) {
            for (std::size_t k = 1; k < g.points.size(); ++k) {
                const float d = reference.sample(g.points[k]);
                h.push_back(d);
                if (d < -0.001f) ++in;
            }
        }
        std::sort(h.begin(), h.end());
        return Spread{h[h.size() * 95 / 100], static_cast<float>(in) / static_cast<float>(h.size())};
    };
    auto sphere = grow_layer(s, Region::Scalp, st, 7, "scalp");
    auto field = grow_layer(s, Region::Scalp, st, 7, "scalp", &grow);
    REQUIRE(sphere.ok());
    REQUIRE(field.ok());
    REQUIRE(sphere->guides.size() == field->guides.size()); // same roots: only the shapes differ
    const Spread a = measure(*sphere), b = measure(*field);
    MESSAGE("guide points above the head, 95th percentile: sphere " << a.p95 * 1000 << " mm, field " << b.p95 * 1000
                                                                    << " mm; inside: " << a.inside * 100 << " % -> "
                                                                    << b.inside * 100 << " %");
    CHECK(b.p95 < 0.65f * a.p95); // the tips keep a lift-sized band of volume (about 16 mm here)
    CHECK(b.p95 < 0.02f);
    CHECK(b.inside < 0.01f);
    CHECK(b.inside <= a.inside + 0.002f);
}

TEST_CASE("groom mimic (ADR-1506): brows and lashes placed from the eyes sit on MIMIC's own brows and lids") {
    const anatomy::Body body = mimic::generate();
    std::vector<char> tree(body.joints.size(), 0);
    for (std::size_t j = 0; j < body.joints.size(); ++j) {
        for (int k = static_cast<int>(j); k >= 0; k = body.joints[static_cast<std::size_t>(k)].parent) {
            if (body.joints[static_cast<std::size_t>(k)].name == "Head") {
                tree[j] = 1;
                break;
            }
        }
    }
    std::vector<float> w(body.positions.size(), 0.0f);
    for (std::size_t v = 0; v < w.size(); ++v)
        for (std::size_t k = 0; k < body.skin_joints[v].size(); ++k)
            if (tree[body.skin_joints[v][k]]) w[v] += body.skin_weights[v][k];
    // MIMIC's own brow hairs (the "eye_brows" part), left side: the reference.
    std::vector<std::uint32_t> idx;
    math::Vec3 lo{9, 9, 9}, hi{-9, -9, -9}, sum{};
    int count = 0;
    for (const auto& p : body.parts) {
        if (p.name == "skin")
            idx.insert(idx.end(), body.indices.begin() + p.first_index,
                       body.indices.begin() + p.first_index + p.index_count);
        if (p.name != "eye_brows") continue;
        for (std::uint32_t i = p.first_index; i < p.first_index + p.index_count; ++i) {
            const math::Vec3 q = body.positions[body.indices[i]];
            if (q.x < 0) continue;
            lo = {std::min(lo.x, q.x), std::min(lo.y, q.y), std::min(lo.z, q.z)};
            hi = {std::max(hi.x, q.x), std::max(hi.y, q.y), std::max(hi.z, q.z)};
            sum = sum + q;
            ++count;
        }
    }
    REQUIRE(count > 0);
    const math::Vec3 brow = sum * (1.0f / static_cast<float>(count));
    Eyes eyes{};
    for (const auto& j : body.joints) {
        if (j.name == "Eye.L") eyes.a = j.world_position;
        if (j.name == "Eye.R") eyes.b = j.world_position;
    }
    REQUIRE(math::length(eyes.a - eyes.b) > 0.03f);
    auto sel = select_surface(body.positions, body.normals, idx, w, 0.5f);
    REQUIRE(sel.ok());
    const Surface& s = sel->surface;
    struct Box {
        math::Vec3 lo{9, 9, 9}, hi{-9, -9, -9}, mean{};
    };
    const auto left = [&](const std::vector<float>& m) {
        Box b;
        int n = 0;
        for (std::size_t i = 0; i < m.size(); ++i) {
            const math::Vec3 q = s.positions[i];
            if (m[i] < 0.5f || q.x < 0) continue;
            b.lo = {std::min(b.lo.x, q.x), std::min(b.lo.y, q.y), std::min(b.lo.z, q.z)};
            b.hi = {std::max(b.hi.x, q.x), std::max(b.hi.y, q.y), std::max(b.hi.z, q.z)};
            b.mean = b.mean + q;
            ++n;
        }
        if (n) b.mean = b.mean * (1.0f / static_cast<float>(n));
        return b;
    };
    const Box sphere = left(region_mask(s, Region::Eyebrows, fit_sphere(s.positions), {0, 0, 1}));
    const Box brows = left(eye_region_mask(s, Region::Eyebrows, eyes, {0, 0, 1}));
    const Box lashes = left(eye_region_mask(s, Region::Eyelashes, eyes, {0, 0, 1}));
    MESSAGE("MIMIC brow y " << lo.y << ".." << hi.y << ", x " << lo.x << ".." << hi.x << "; sphere mask y "
                            << sphere.lo.y << ".." << sphere.hi.y << ", eye mask y " << brows.lo.y << ".." << brows.hi.y
                            << ", x " << brows.lo.x << ".." << brows.hi.x << "; lashes y " << lashes.lo.y << ".."
                            << lashes.hi.y << " (eye " << eyes.a.y << ")");
    CHECK(std::abs(brows.mean.y - brow.y) < 0.004f);
    CHECK(std::abs(sphere.mean.y - brow.y) > 0.015f); // the head-sphere mask sits at the eyes
    CHECK(std::abs(brows.lo.x - lo.x) < 0.005f);
    CHECK(std::abs(brows.hi.x - hi.x) < 0.006f);
    CHECK(lashes.mean.y > eyes.a.y);
    CHECK(lashes.hi.y < lo.y + 0.004f);       // below the brows
    CHECK(lashes.mean.z > eyes.a.z + 0.008f); // on the lid in front of the eyeball
    CHECK(eye_region_mask(s, Region::Beard, eyes).empty());
}

// ADR-2629: the Character studio's "Strands" hair: a design and look become a bald model and a
// scalp strand groom grown on it, with no scalp cards left to draw under the strands.
TEST_CASE("groom mimic (ADR-2629): a MIMIC look's hairstyle becomes a scalp strand groom on its bald model") {
    const mimic::Design design;
    mimic::Look look;
    CHECK_FALSE(mimic_look_groom(design, look).ok()); // no hairstyle
    look.hair_style = mimic::HairStyle::Bob;
    look.hair_seed = 5;
    auto r = mimic_look_groom(design, look, "hero", MimicGroomOptions{.strands_per_cm2 = 30});
    REQUIRE(r.ok());
    const MimicLookGroom& g = r.value();
    CHECK(g.groom.name == "hero");
    REQUIRE(g.groom.layers.size() == 1);
    CHECK(g.groom.layers[0].name == "scalp");
    CHECK(g.groom.layers[0].strands.size() > 1000);
    CHECK(g.locks > 50);
    CHECK(validate(g.groom).ok());
    for (const anatomy::BodyPart& p : g.body.parts) CHECK(p.name != "hair_scalp");
    // The same look grows the same hair.
    auto again = mimic_look_groom(design, look, "hero", MimicGroomOptions{.strands_per_cm2 = 30});
    REQUIRE(again.ok());
    CHECK(again.value().groom.layers[0].guides[7].points.back().x == g.groom.layers[0].guides[7].points.back().x);
}
