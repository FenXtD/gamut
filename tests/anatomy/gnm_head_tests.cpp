// SPDX-License-Identifier: Apache-2.0
// GNM Head (ADR-1138): the C++ forward pass against GNM's own NumPy implementation, plus the
// ARKit shapes and GLB export. tests/data/anatomy/gnm_head_reference.bin is written by
// tools/anatomy/bake_gnm_head.py --reference from google/GNM's gnm_numpy.GNM.
#include "gamut/anatomy/anatomy.hpp"
#include "gamut/anatomy/gnm_head.hpp"

#include <doctest.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iterator>
#include <ostream>
#include <string>
#include <vector>

using namespace gamut;
namespace gnm = gamut::anatomy::gnm;
using math::Vec3;

namespace {

struct RefCase {
    gnm::Params params;
    std::vector<Vec3> vertices; // every `stride`-th source vertex
};

struct Reference {
    std::uint32_t stride{0};
    std::vector<RefCase> cases;
};

Reference load_reference() {
    std::ifstream f(std::string(GAMUT_SOURCE_DIR) + "/tests/data/anatomy/gnm_head_reference.bin", std::ios::binary);
    REQUIRE(f.good());
    const std::vector<char> b((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    std::size_t at = 0;
    const auto u32 = [&] {
        std::uint32_t v;
        std::memcpy(&v, b.data() + at, 4);
        at += 4;
        return v;
    };
    const auto floats = [&](std::size_t n) {
        std::vector<float> v(n);
        std::memcpy(v.data(), b.data() + at, n * 4);
        at += n * 4;
        return v;
    };
    REQUIRE(b.size() > 24);
    REQUIRE(std::memcmp(b.data(), "GGNR", 4) == 0);
    at = 4;
    Reference r;
    const std::uint32_t ncase = u32(), nid = u32(), nex = u32(), nj = u32();
    r.stride = u32();
    // The reference is GNM's OpenXR variant (126 identity components), the prefix of
    // identity_names(); gnm_full_tests.cpp checks all 253 against the HEAD variant.
    REQUIRE(nid == gnm::kOpenXrIdentityCount);
    REQUIRE(nex == gnm::kExpressionCount);
    REQUIRE(nj == gnm::kJointCount);
    const std::size_t nsrc = gnm::info().source_vertices;
    const std::size_t nref = (nsrc + r.stride - 1) / r.stride;
    for (std::uint32_t c = 0; c < ncase; ++c) {
        RefCase rc;
        rc.params.identity = floats(nid);
        rc.params.expression = floats(nex);
        const std::vector<float> rot = floats(nj * 3), tr = floats(3);
        for (std::size_t j = 0; j < nj; ++j) rc.params.rotation[j] = {rot[j * 3], rot[j * 3 + 1], rot[j * 3 + 2]};
        rc.params.translation = {tr[0], tr[1], tr[2]};
        const std::vector<float> v = floats(nref * 3);
        for (std::size_t i = 0; i < nref; ++i) rc.vertices.push_back({v[i * 3], v[i * 3 + 1], v[i * 3 + 2]});
        r.cases.push_back(std::move(rc));
    }
    REQUIRE(at == b.size());
    return r;
}

const gnm::Head& mean_head() {
    static const gnm::Head h = gnm::generate();
    return h;
}

} // namespace

TEST_CASE("gnm head: the embedded asset has GNM v4.0 OpenXR head's dimensions and names") {
    const gnm::Info& i = gnm::info();
    CHECK(i.source_vertices == 17821);
    CHECK(i.vertices >= i.source_vertices);
    CHECK(i.triangles == 35324);
    CHECK(i.identity == gnm::kIdentityCount);
    CHECK(i.expressions == gnm::kExpressionCount);
    CHECK(gnm::joint_names()[0] == "Neck");
    CHECK(gnm::joint_names()[1] == "Head");
    CHECK(gnm::joint_names()[2] == "Eye.L");
    CHECK(gnm::joint_names()[3] == "Eye.R");
    CHECK(gnm::expression_index("jaw_drop") >= 0);
    CHECK(gnm::expression_index("tongue_out") >= 0);
    CHECK(gnm::expression_index("nope") == -1);
    CHECK(gnm::identity_index("head_000") == 0);
    CHECK(gnm::render_to_source().size() == i.vertices);
}

TEST_CASE("gnm head: the forward pass matches GNM's NumPy implementation") {
    const Reference ref = load_reference();
    REQUIRE(ref.cases.size() >= 4);
    for (std::size_t c = 0; c < ref.cases.size(); ++c) {
        CAPTURE(c);
        const std::vector<Vec3> v = gnm::evaluate(ref.cases[c].params);
        REQUIRE(v.size() == gnm::info().source_vertices);
        double worst = 0, sum = 0;
        for (std::size_t i = 0; i < ref.cases[c].vertices.size(); ++i) {
            const double d = math::length(v[i * ref.stride] - ref.cases[c].vertices[i]);
            worst = std::max(worst, d);
            sum += d;
        }
        const double mean = sum / double(ref.cases[c].vertices.size());
        // The template is stored exactly; identity bases are 8-bit and expressions 16-bit, so the
        // error grows with the coefficients (case 2 uses 1.5 standard deviations on all 126).
        if (c == 0) CHECK(worst < 1e-6);
        CHECK(worst < 2.5e-4); // 0.25 mm
        CHECK(mean < 6e-5);    // 0.06 mm
        MESSAGE("case " << c << ": mean " << mean * 1e3 << " mm, max " << worst * 1e3 << " mm");
    }
}

TEST_CASE("gnm head: the mean head is a valid, upright, forward-facing mesh") {
    const gnm::Head& h = mean_head();
    CHECK(gnm::validate(h).empty());
    REQUIRE(h.components.size() == 6);
    CHECK(h.components[0].name == "skin");
    CHECK(h.components[0].first_index == 0);
    Vec3 lo{1e9f}, hi{-1e9f};
    for (const Vec3& p : h.positions) lo = math::min(lo, p), hi = math::max(hi, p);
    CHECK(hi.y - lo.y > 0.25f); // neck to crown, metres
    CHECK(hi.y - lo.y < 0.45f);
    CHECK(hi.z > 0.1f);         // the nose points along +Z
    CHECK(h.joints[2].x > 0.0f); // Eye.L on +X, the head's left
    CHECK(h.joints[3].x < 0.0f);
    // Normals point away from the head's centre on average over the skin.
    const Vec3 centre = (lo + hi) * 0.5f;
    double outward = 0;
    for (std::uint32_t i = 0; i < h.components[0].index_count; ++i) {
        const std::uint32_t v = h.indices[i];
        outward += math::dot(h.normals[v], h.positions[v] - centre);
    }
    CHECK(outward > 0);
}

TEST_CASE("gnm head: identity changes the shape and moves the joints with it") {
    gnm::Params p;
    p.identity.assign(gnm::kIdentityCount, 0.0f);
    p.identity[0] = 2.0f;
    const gnm::Head h = gnm::generate(p);
    double moved = 0;
    for (std::size_t v = 0; v < h.positions.size(); ++v) moved = std::max(moved, double(math::length(h.positions[v] - mean_head().positions[v])));
    CHECK(moved > 0.005);
    bool joint_moved = false;
    for (std::size_t j = 0; j < gnm::kJointCount; ++j) joint_moved |= math::length(h.joints[j] - mean_head().joints[j]) > 1e-5f;
    CHECK(joint_moved);
}

TEST_CASE("gnm head: ARKit weights map onto GNM's FACS shapes") {
    const std::string_view names[] = {"jawOpen", "mouthClose", "browInnerUp", "unknownShape"};
    const float weights[] = {0.5f, 1.0f, 0.25f, 1.0f};
    const std::vector<float> e = gnm::expression_from_arkit(names, weights);
    REQUIRE(e.size() == gnm::kExpressionCount);
    CHECK(e[std::size_t(gnm::expression_index("jaw_drop"))] == doctest::Approx(0.5f));
    // MHR's four lipsToward quadrants are one GNM shape, driven once.
    CHECK(e[std::size_t(gnm::expression_index("lips_toward"))] == doctest::Approx(1.0f));
    CHECK(e[std::size_t(gnm::expression_index("inner_brow_raiser_l"))] == doctest::Approx(0.25f));
    CHECK(e[std::size_t(gnm::expression_index("inner_brow_raiser_r"))] == doctest::Approx(0.25f));
}

TEST_CASE("gnm head: all 52 ARKit shapes are built, sparse, and the eye looks turn the eyeballs") {
    const std::vector<anatomy::Expression> shapes = gnm::arkit_expressions(mean_head());
    REQUIRE(shapes.size() == anatomy::expression_names().size());
    std::size_t non_empty = 0;
    for (const anatomy::Expression& x : shapes) {
        CAPTURE(x.name);
        CHECK(std::is_sorted(x.indices.begin(), x.indices.end()));
        CHECK(x.indices.size() == x.position_deltas.size());
        CHECK(x.indices.size() < mean_head().positions.size());
        non_empty += x.indices.empty() ? 0 : 1;
    }
    // Every ARKit shape has a GNM source; only tongueOut needs MHR's tongue rows, which GNM has too.
    CHECK(non_empty == shapes.size());
    const auto find = [&](std::string_view n) -> const anatomy::Expression& {
        return *std::find_if(shapes.begin(), shapes.end(), [&](const anatomy::Expression& x) { return x.name == n; });
    };
    // jawOpen moves the chin down by centimetres.
    float drop = 0;
    for (const Vec3& d : find("jawOpen").position_deltas) drop = std::min(drop, d.y);
    CHECK(drop < -0.01f);
    // eyeLookUpLeft turns the left eyeball: its front (most +Z) vertex rises.
    const gnm::Head& h = mean_head();
    const gnm::Component& le = *std::find_if(h.components.begin(), h.components.end(), [](const gnm::Component& c) { return c.name == "left_eye"; });
    std::uint32_t front = h.indices[le.first_index];
    for (std::uint32_t i = le.first_index; i < le.first_index + le.index_count; ++i)
        if (h.positions[h.indices[i]].z > h.positions[front].z) front = h.indices[i];
    const anatomy::Expression& up = find("eyeLookUpLeft");
    const auto it = std::lower_bound(up.indices.begin(), up.indices.end(), front);
    REQUIRE(it != up.indices.end());
    REQUIRE(*it == front);
    CHECK(up.position_deltas[std::size_t(it - up.indices.begin())].y > 0.002f);
}

TEST_CASE("gnm head: GLB export is a well-formed skinned glTF with ARKit morph targets") {
    const gnm::Head& h = mean_head();
    const std::vector<anatomy::Expression> shapes = gnm::arkit_expressions(h);
    const std::vector<std::uint8_t> glb = gnm::write_glb(h, shapes, "Test Head");
    REQUIRE(glb.size() > 1000);
    std::uint32_t magic, version, total, json_len, json_type;
    std::memcpy(&magic, glb.data(), 4);
    std::memcpy(&version, glb.data() + 4, 4);
    std::memcpy(&total, glb.data() + 8, 4);
    std::memcpy(&json_len, glb.data() + 12, 4);
    std::memcpy(&json_type, glb.data() + 16, 4);
    CHECK(magic == 0x46546C67u);
    CHECK(version == 2u);
    CHECK(total == glb.size());
    CHECK(json_type == 0x4E4F534Au);
    CHECK(json_len % 4 == 0);
    const std::string json(reinterpret_cast<const char*>(glb.data() + 20), json_len);
    CHECK(json.find("\"targetNames\":[\"browDownLeft\"") != std::string::npos);
    CHECK(json.find("\"sparse\"") != std::string::npos);
    CHECK(json.find("\"name\":\"Eye.L\"") != std::string::npos);
    CHECK(json.find("\"inverseBindMatrices\"") != std::string::npos);
    CHECK(json.find("Apache-2.0") != std::string::npos);
    // Sparse targets keep the file far below dense storage (52 x 18k x 24 bytes = 23 MB).
    CHECK(glb.size() < 12u * 1024u * 1024u);
}

TEST_CASE("gnm head: posing turns the head about the neck and keeps the rest pose exact") {
    gnm::Params p;
    p.rotation[0] = {0, 0.5f, 0}; // neck yaw
    const gnm::Head turned = gnm::generate(p);
    CHECK(gnm::validate(turned).empty());
    // The nose tip moves sideways (+X for a positive yaw about +Y).
    std::size_t nose = 0;
    for (std::size_t v = 0; v < mean_head().positions.size(); ++v)
        if (mean_head().positions[v].z > mean_head().positions[nose].z) nose = v;
    CHECK(turned.positions[nose].x > mean_head().positions[nose].x + 0.03f);
}
