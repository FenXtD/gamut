// SPDX-License-Identifier: Apache-2.0
// Gamut MIMIC human generator (ADR-0423): gzip, MakeHuman targets, macro weighting, detail
// modifiers, .mhm round trips, and real characters built from the vendored hm08 base mesh.
#include "gamut/human/human.hpp"

#include <doctest.h>

#include <cmath>
#include <numeric>
#include <ostream>

using namespace gamut;
using namespace gamut::human;
using math::Vec3;

namespace {

const fs::Path kDir = GAMUT_MAKEHUMAN_DIR;

float weight_of(const std::vector<WeightedTarget>& ts, std::string_view name) {
    for (const auto& t : ts)
        if (t.name == name) return t.weight;
    return 0.0f;
}

float family_sum(const std::vector<WeightedTarget>& ts, std::string_view prefix) {
    float s = 0;
    for (const auto& t : ts)
        if (t.name.starts_with(prefix)) s += t.weight;
    return s;
}

struct Base {
    BaseMesh mesh;
    std::vector<std::uint32_t> body;
};

const Base& base() {
    static const Base b = [] {
        auto m = read_obj(kDir / "base.obj");
        REQUIRE(m.ok());
        Base out{std::move(m.value()), {}};
        out.body = face_vertices(out.mesh, out.mesh.faces_in("body"));
        return out;
    }();
    return b;
}

const std::vector<Modifier>& modifiers() {
    static const std::vector<Modifier> mods = [] {
        auto text = fs::read_text(kDir / "modeling_modifiers.json");
        REQUIRE(text.ok());
        auto m = parse_modifiers(text.value());
        REQUIRE(m.ok());
        return std::move(m.value());
    }();
    return mods;
}

std::vector<Vec3> build(const HumanSpec& spec, TargetLibrary& lib) {
    auto targets = spec_targets(spec, modifiers());
    auto v = apply_targets(base().mesh.positions, lib, targets);
    REQUIRE(v.ok());
    return std::move(v.value());
}

} // namespace

TEST_CASE("human: gunzip (libdeflate) decodes vendored assets and rejects damage") {
    auto bytes = fs::read_binary(kDir / "base.obj.gz");
    REQUIRE(bytes.ok());
    const std::vector<std::uint8_t>& gz = bytes.value();
    auto out = gunzip(gz);
    REQUIRE(out.ok());
    CHECK(out->size() > gz.size() * 2);

    std::vector<std::uint8_t> bad = gz;
    bad[bad.size() / 2] ^= 0x5a; // corrupt the deflate stream or its CRC
    CHECK_FALSE(gunzip(bad).ok());
    CHECK_FALSE(gunzip(std::span(gz.data(), gz.size() / 2)).ok());
    std::vector<std::uint8_t> trailing = gz;
    trailing.push_back(0);
    CHECK_FALSE(gunzip(trailing).ok());
    const std::uint8_t not_gz[20] = {'P', 'K'};
    CHECK_FALSE(gunzip(not_gz).ok());
    CHECK(gunzip(gz, 1024).error().code == ErrorCode::LimitExceeded);

    auto t = read_target(kDir / "targets" / "universal-male-young-maxmuscle-maxweight.target");
    REQUIRE(t.ok());
    CHECK(t->index.size() > 5000);
}

TEST_CASE("human: parse_target reads MakeHuman target text") {
    auto t = parse_target("# comment\n\n12 0.1 -0.2 0.3\n7 1 2 3 extra\r\n");
    REQUIRE(t.ok());
    REQUIRE(t->index.size() == 2);
    CHECK(t->index[0] == 12);
    CHECK(t->delta[0].y == doctest::Approx(-0.2f));
    CHECK(t->index[1] == 7);
    CHECK(t->delta[1].z == doctest::Approx(3.0f));
    CHECK_FALSE(parse_target("1 2 3\n").ok());
    CHECK_FALSE(parse_target("x 1 2 3\n").ok());
    CHECK_FALSE(parse_target("1 nan 2 3\n").ok());
}

TEST_CASE("human: macro weights follow MakeHuman's breakpoints") {
    Phenotype p; // average young adult, mixed ethnicity
    auto t = macro_targets(p);
    CHECK(weight_of(t, "universal-female-young-averagemuscle-averageweight") == doctest::Approx(0.5f));
    CHECK(weight_of(t, "universal-male-young-averagemuscle-averageweight") == doctest::Approx(0.5f));
    CHECK(family_sum(t, "universal-") == doctest::Approx(1.0f));
    CHECK(weight_of(t, "asian-male-young") == doctest::Approx(0.5f / 3.0f));

    p.gender = 1;
    p.muscle = 0.75f;
    p.weight = 0.0f;
    p.age = 0.75f; // halfway from 25 to 90 years
    p.african = 1;
    p.asian = p.caucasian = 0;
    t = macro_targets(p);
    CHECK(family_sum(t, "universal-female") == 0.0f);
    CHECK(weight_of(t, "universal-male-young-averagemuscle-minweight") == doctest::Approx(0.25f));
    CHECK(weight_of(t, "universal-male-old-maxmuscle-minweight") == doctest::Approx(0.25f));
    CHECK(weight_of(t, "african-male-old") == doctest::Approx(0.5f));
    CHECK(family_sum(t, "universal-") == doctest::Approx(1.0f));

    // Children blend baby and child targets; ages map to years both ways.
    p.age = 0.1f;
    t = macro_targets(p);
    CHECK(weight_of(t, "african-male-baby") + weight_of(t, "african-male-child") == doctest::Approx(1.0f));
    CHECK(age_years(0.0f) == doctest::Approx(1.0f));
    CHECK(age_years(0.1875f) == doctest::Approx(10.0f));
    CHECK(age_years(0.5f) == doctest::Approx(25.0f));
    CHECK(age_years(1.0f) == doctest::Approx(90.0f));
    CHECK(age_from_years(40.0f) == doctest::Approx(0.5f + 15.0f / 130.0f));
    CHECK(age_from_years(age_years(0.3f)) == doctest::Approx(0.3f));
    // Bad input stays finite and normalised.
    p.gender = std::nanf("");
    p.african = p.asian = p.caucasian = 0;
    t = macro_targets(p);
    CHECK(family_sum(t, "universal-") == doctest::Approx(1.0f));
    CHECK(weight_of(t, "caucasian-female-baby") + weight_of(t, "caucasian-female-child") == doctest::Approx(0.5f / 3.0f));
}

TEST_CASE("human: detail modifiers from modeling_modifiers.json") {
    const auto& mods = modifiers();
    CHECK(mods.size() > 140);
    const auto find = [&](std::string_view name) -> const Modifier* {
        for (const auto& m : mods)
            if (m.name == name) return &m;
        return nullptr;
    };
    const Modifier* nose = find("nose/nose-trans-down|up");
    REQUIRE(nose);
    CHECK(nose->bipolar());
    CHECK(nose->group == "nose");
    auto t = modifier_targets(*nose, -0.4f);
    REQUIRE(t.size() == 1);
    CHECK(t[0].name == "nose-trans-down");
    CHECK(t[0].weight == doctest::Approx(0.4f));
    CHECK(modifier_targets(*nose, 2.0f)[0].weight == doctest::Approx(1.0f));
    CHECK(modifier_targets(*nose, 0.0f).empty());
    const Modifier* oval = find("head/head-oval");
    REQUIRE(oval);
    CHECK_FALSE(oval->bipolar());
    CHECK(modifier_targets(*oval, -1.0f).empty());
    // Every face modifier's targets are vendored.
    TargetLibrary lib(kDir / "targets");
    for (const auto& m : mods) {
        if (m.group == "genitals") continue; // not vendored
        for (float v : {-1.0f, 1.0f})
            for (const auto& wt : modifier_targets(m, v)) {
                INFO(wt.name);
                CHECK(lib.get(wt.name).ok());
            }
    }
}

TEST_CASE("human: .mhm round trip") {
    const char* mhm = "version v1.1.1\n"
                      "name Ada Example\n"
                      "skinMaterial skins/default.mhmat\n"
                      "modifier macrodetails/Gender 0.000000\n"
                      "modifier macrodetails/Age 0.687500\n"
                      "modifier macrodetails-universal/Muscle 0.721000\n"
                      "modifier macrodetails-universal/Weight 0.361000\n"
                      "modifier macrodetails/African 0.100000\n"
                      "modifier macrodetails/Asian 0.200000\n"
                      "modifier macrodetails/Caucasian 0.700000\n"
                      "modifier nose/nose-trans-down|up 0.250000\n"
                      "modifier macrodetails-height/Height 0.600000\n";
    auto spec = parse_mhm(mhm);
    REQUIRE(spec.ok());
    CHECK(spec->name == "Ada Example");
    CHECK(spec->phenotype.gender == doctest::Approx(0.0f));
    CHECK(spec->phenotype.age == doctest::Approx(0.6875f));
    CHECK(spec->phenotype.muscle == doctest::Approx(0.721f));
    CHECK(spec->phenotype.caucasian == doctest::Approx(0.7f));
    CHECK(spec->modifiers.at("nose/nose-trans-down|up") == doctest::Approx(0.25f));
    CHECK(spec->phenotype.height == doctest::Approx(0.6f));
    CHECK_FALSE(spec->modifiers.contains("macrodetails-height/Height"));
    auto again = parse_mhm(write_mhm(spec.value()));
    REQUIRE(again.ok());
    CHECK(again->name == spec->name);
    CHECK(again->phenotype.weight == doctest::Approx(spec->phenotype.weight));
    CHECK(again->phenotype.african == doctest::Approx(0.1f));
    CHECK(again->modifiers == spec->modifiers);
    CHECK(again->phenotype.height == doctest::Approx(0.6f));
    CHECK(again->phenotype.breast_size == doctest::Approx(0.5f));
    CHECK_FALSE(parse_mhm("modifier nose/nose-trans-down|up\n").ok());
    // Unknown modifiers are carried but do not add targets.
    auto targets = spec_targets(spec.value(), modifiers());
    CHECK(weight_of(targets, "nose-trans-up") == doctest::Approx(0.25f));
    CHECK(weight_of(targets, "Height") == 0.0f);
    // The four remaining macros parse into the phenotype.
    auto more = parse_mhm("modifier macrodetails-proportions/BodyProportions 0.9\nmodifier breast/BreastSize 0.25\n"
                          "modifier breast/BreastFirmness 1\n");
    REQUIRE(more.ok());
    CHECK(more->phenotype.proportions == doctest::Approx(0.9f));
    CHECK(more->phenotype.breast_size == doctest::Approx(0.25f));
    CHECK(more->phenotype.breast_firmness == doctest::Approx(1.0f));
    CHECK(more->modifiers.empty());
}

TEST_CASE("human: height, proportions and breast macros (ADR-0428)") {
    Phenotype p; // all averages: no height, proportion or breast targets
    auto t = macro_targets(p);
    CHECK(family_sum(t, "female-young-averagemuscle-averageweight-") == 0.0f);
    p.gender = 0;
    p.height = 1;
    p.proportions = 0.75f;
    p.breast_size = 0.0f;
    p.breast_firmness = 0.5f;
    t = macro_targets(p);
    CHECK(weight_of(t, "female-young-averagemuscle-averageweight-maxheight") == doctest::Approx(1.0f));
    CHECK(weight_of(t, "female-young-averagemuscle-averageweight-idealproportions") == doctest::Approx(0.5f));
    CHECK(weight_of(t, "female-young-averagemuscle-averageweight-mincup-averagefirmness") == doctest::Approx(1.0f));
    CHECK(family_sum(t, "male-") == 0.0f);
    p.gender = 1;
    t = macro_targets(p);
    for (const auto& w : t) CHECK(w.name.find("cup-") == std::string::npos); // MakeHuman has no male breast targets
    p.age = 0; // babies: height only
    t = macro_targets(p);
    CHECK(weight_of(t, "male-baby-averagemuscle-averageweight-maxheight") == doctest::Approx(1.0f));
    CHECK(family_sum(t, "male-baby-averagemuscle-averageweight-idealproportions") == 0.0f);

    // Every target they name is vendored, and they change the body the right way.
    TargetLibrary lib(kDir / "targets");
    HumanSpec avg, tall, short_, busty;
    avg.phenotype.gender = tall.phenotype.gender = short_.phenotype.gender = busty.phenotype.gender = 0;
    tall.phenotype.height = 1;
    short_.phenotype.height = 0;
    busty.phenotype.breast_size = 1;
    const Base& b = base();
    const auto ha = build(avg, lib), ht = build(tall, lib), hs = build(short_, lib), hb = build(busty, lib);
    CHECK(mesh_height(ht, b.body) > mesh_height(ha, b.body) * 1.04f);
    CHECK(mesh_height(hs, b.body) < mesh_height(ha, b.body) * 0.96f);
    float ymin = 1e9f, ymax = -1e9f;
    for (auto i : b.body) ymin = std::min(ymin, ha[i].y), ymax = std::max(ymax, ha[i].y);
    float front_a = -1e9f, front_b = -1e9f; // the bust is the front-most body point at chest height
    for (auto i : b.body)
        if (const float r = (ha[i].y - ymin) / (ymax - ymin); r > 0.66f && r < 0.78f && std::abs(ha[i].x) < 2.0f) {
            front_a = std::max(front_a, ha[i].z);
            front_b = std::max(front_b, hb[i].z);
        }
    CHECK(front_b > front_a + 0.1f);
    for (const auto& age : {0.0f, 0.1f, 0.3f, 0.5f, 0.8f})
        for (const auto& g : {0.0f, 0.4f, 1.0f}) {
            HumanSpec s;
            s.phenotype = {.gender = g, .age = age, .muscle = 0.9f, .weight = 0.2f};
            s.phenotype.height = 0.2f;
            s.phenotype.proportions = 0.1f;
            s.phenotype.breast_size = 0.8f;
            s.phenotype.breast_firmness = 0.3f;
            CHECK(apply_targets(b.mesh.positions, lib, spec_targets(s, modifiers())).ok());
        }
}

TEST_CASE("human: hm08 humans from the vendored MakeHuman library") {
    const Base& b = base();
    CHECK(b.mesh.positions.size() > 19000);
    CHECK(b.body.size() > 13000);
    TargetLibrary lib(kDir / "targets");

    HumanSpec man, woman, child, elder, heavy;
    man.phenotype.gender = 1;
    woman.phenotype.gender = 0;
    child.phenotype.gender = 0.5f;
    child.phenotype.age = age_from_years(8);
    elder.phenotype.gender = 1;
    elder.phenotype.age = age_from_years(80);
    heavy = man;
    heavy.phenotype.weight = 1;
    const auto hm = build(man, lib), hw = build(woman, lib), hc = build(child, lib), he = build(elder, lib),
               hh = build(heavy, lib);
    const float h_man = mesh_height(hm, b.body), h_woman = mesh_height(hw, b.body), h_child = mesh_height(hc, b.body);
    // hm08 is in decimetres: an average man is about 1.75 m, a woman shorter, an 8-year-old far shorter.
    CHECK(h_man > 16.0f);
    CHECK(h_man < 19.5f);
    CHECK(h_woman < h_man);
    CHECK(h_child < h_woman * 0.85f);
    CHECK(mesh_height(he, b.body) > 14.0f);

    // Weight adds volume: mean distance of torso vertices from the body's vertical axis.
    const auto girth = [&](const std::vector<Vec3>& v) {
        float ymin = 1e9f, ymax = -1e9f;
        for (auto i : b.body) {
            ymin = std::min(ymin, v[i].y);
            ymax = std::max(ymax, v[i].y);
        }
        const float y0 = ymin + 0.55f * (ymax - ymin), y1 = ymin + 0.65f * (ymax - ymin);
        double sum = 0;
        int n = 0;
        for (auto i : b.body)
            if (v[i].y > y0 && v[i].y < y1 && std::abs(v[i].x) < 1.6f) {
                sum += std::sqrt(double(v[i].x) * v[i].x + double(v[i].z) * v[i].z);
                ++n;
            }
        return n ? float(sum / n) : 0.0f;
    };
    CHECK(girth(hh) > girth(hm) * 1.05f);

    // A face modifier moves only the face: the nose moves up, the feet stay put.
    HumanSpec nosy = man;
    nosy.modifiers["nose/nose-trans-down|up"] = 1.0f;
    const auto hn = build(nosy, lib);
    float moved = 0, feet = 0;
    for (auto i : b.body) {
        const float d = math::length(hn[i] - hm[i]);
        moved = std::max(moved, d);
        if (hm[i].y < -7.0f) feet = std::max(feet, d);
    }
    CHECK(moved > 0.02f);
    CHECK(feet == doctest::Approx(0.0f));

    // OBJ output keeps the body's quads and round-trips through the parser.
    const std::string obj = write_obj(b.mesh, hm, "body");
    auto parsed = parse_obj(obj);
    REQUIRE(parsed.ok());
    CHECK(parsed->positions.size() == b.body.size());
    CHECK(parsed->faces.size() == b.mesh.faces_in("body").size());
    CHECK(mesh_height(parsed->positions, face_vertices(parsed.value(), parsed->faces_in(""))) == doctest::Approx(h_man).epsilon(1e-4));

    // Bad names and missing targets are errors, not crashes.
    CHECK_FALSE(lib.get("../base").ok());
    CHECK(lib.get("no-such-target").error().code == ErrorCode::NotFound);
    std::vector<WeightedTarget> missing{{"no-such-target", 1.0f}};
    CHECK_FALSE(apply_targets(b.mesh.positions, lib, missing).ok());
    const Vec3 tiny[1] = {};
    std::vector<WeightedTarget> big{{"nose-trans-up", 1.0f}};
    CHECK(apply_targets(tiny, lib, big).error().code == ErrorCode::InvalidArgument);
}

// ---- spectral skin complexion (ADR-0584) ---------------------------------------------------------

TEST_CASE("human: skin complexion is the identity at its defaults and follows pigment and blood") {
    const Vec3 tones[] = {{0.70f, 0.45f, 0.36f}, {0.60f, 0.40f, 0.28f}, {0.18f, 0.09f, 0.055f}};
    for (const Vec3& base : tones) {
        const Vec3 same = apply_complexion(base, SkinComplexion{});
        CHECK(same.x == doctest::Approx(base.x));
        CHECK(same.y == doctest::Approx(base.y));
        CHECK(same.z == doctest::Approx(base.z));
        const Vec3 g = complexion_gain(SkinComplexion{}, 0.8f);
        CHECK(g.x == doctest::Approx(1.0f).epsilon(1e-4));
        CHECK(g.y == doctest::Approx(1.0f).epsilon(1e-4));
        CHECK(g.z == doctest::Approx(1.0f).epsilon(1e-4));

        const auto luma = [](Vec3 c) { return 0.2126f * c.x + 0.7152f * c.y + 0.0722f * c.z; };
        SkinComplexion deeper, lighter;
        deeper.melanin = 0.8f;
        lighter.melanin = -0.8f;
        CHECK(luma(apply_complexion(base, deeper)) < luma(base));
        CHECK(luma(apply_complexion(base, lighter)) > luma(base));

        // More blood is redder relative to green; less oxygen pulls red down relative to blue.
        SkinComplexion flushed;
        flushed.blood = 1.0f;
        const Vec3 f = apply_complexion(base, flushed);
        CHECK(f.x / f.y > base.x / base.y);
        SkinComplexion venous;
        venous.oxygenation = 0.0f;
        venous.blood = 0.8f;
        const Vec3 v = apply_complexion(base, venous);
        CHECK(v.x / v.z < f.x / f.z);
        // Pheomelanin shifts toward red-yellow: red over blue rises.
        SkinComplexion red;
        red.pheomelanin = 1.0f;
        red.melanin = 0.5f;
        SkinComplexion brown = red;
        brown.pheomelanin = 0.0f;
        const Vec3 r = apply_complexion(base, red), b = apply_complexion(base, brown);
        CHECK(r.x / r.z > b.x / b.z);
    }
    // Raw model: no melanin and no blood is a near-white reflector (equal-energy white in linear
    // sRGB is about (1.2, 0.95, 0.91), red clamped to 1); reflectance stays in 0..1.
    const Vec3 bare = skin_reflectance(0, 0, 0.08f, 0, 0.76f);
    CHECK(bare.x == 1.0f);
    CHECK(bare.y == doctest::Approx(0.95f).epsilon(0.02));
    CHECK(bare.z > 0.85f);
    const Vec3 dark = skin_reflectance(0.4f, 0.1f, 0.16f, 0.05f, 0.5f);
    CHECK(dark.y < 0.1f);
    CHECK(dark.x > dark.z);
}

TEST_CASE("human: skin complexion clamps bad input and round-trips through .mhm") {
    SkinComplexion bad;
    bad.melanin = std::nanf("");
    bad.blood = 9.0f;
    bad.epidermis_mm = -1.0f;
    const SkinComplexion c = clamp_complexion(bad);
    CHECK(c.melanin == 0.0f);
    CHECK(c.blood == 1.0f);
    CHECK(c.epidermis_mm == doctest::Approx(0.035f));
    const Vec3 out = apply_complexion({0.7f, 0.45f, 0.36f}, bad);
    CHECK(std::isfinite(out.x));
    CHECK(out.x <= 1.0f);

    // Unchanged skin writes no extension lines, so the file stays plain MakeHuman.
    HumanSpec plain;
    CHECK(write_mhm(plain).find("skinComplexion") == std::string::npos);

    HumanSpec spec;
    spec.skin.melanin = -0.25f;
    spec.skin.blood = 0.6f;
    spec.skin.olive = 0.4f;
    const std::string text = write_mhm(spec);
    CHECK(text.find("skinComplexion melanin -0.250000") != std::string::npos);
    CHECK(text.find("skinComplexion pheomelanin") == std::string::npos);
    auto back = parse_mhm(text + "skinComplexion future_field 3\n");
    REQUIRE(back.ok());
    CHECK(back->skin == spec.skin);
    CHECK_FALSE(parse_mhm("skinComplexion melanin\n").ok());
}

TEST_CASE("human: obj uv indices before the start of the list are refused (ADR-1421)") {
    const std::string head = "v 0 0 0\nv 1 0 0\nv 0 1 0\nvt 0 0\nvt 1 0\n";
    // -4294967295 shifted by the two uvs is -4294967292; narrowed to int32 it became uv 3, past
    // the list, and write_obj then wrote outside its uv table.
    for (const char* f : {"f 1/-4294967295 2/1 3/2\n", "f 1/-3 2/1 3/2\n", "f 1/3 2/1 3/2\n", "f 1/0 2/1 3/2\n"})
        CHECK_FALSE(parse_obj(head + f).ok());
    auto ok = parse_obj(head + "f 1/-1 2/-2 3\n"); // relative indices and a corner without uv still work
    REQUIRE(ok.ok());
    CHECK(ok->corners[0].uv == 1);
    CHECK(ok->corners[1].uv == 0);
    CHECK(ok->corners[2].uv == -1);
    // A mesh built by hand with a bad uv index writes the corner without it instead of reading
    // or writing past the uv list.
    BaseMesh m = ok.value();
    m.corners[0].uv = 7;
    const std::string text = write_obj(m, m.positions, "");
    CHECK(text.find("vt") != std::string::npos);
    CHECK(parse_obj(text).ok());
}

TEST_CASE("human: huge race weights still blend (ADR-1423)") {
    // 3e38 + 3e38 overflowed a float sum to infinity, so every race weight became 0.
    Phenotype p;
    p.african = p.asian = 3.0e38f;
    p.caucasian = 0;
    const auto t = macro_targets(p);
    CHECK(weight_of(t, "african-female-young") == doctest::Approx(0.25f));
    CHECK(weight_of(t, "asian-male-young") == doctest::Approx(0.25f));
    CHECK(weight_of(t, "caucasian-male-young") == 0.0f);
}
