// MIMIC character soft tissue (ADR-1750, ADR-1751): breasts and buttocks on the starter clips.
#include "gamut/anatomy/anatomy.hpp"
#include "gamut/anatomy/capture.hpp"
#include "gamut/anatomy/mimic.hpp"
#include "gamut/anatomy/tissue.hpp"
#include <doctest.h>
#include <algorithm>
#include <cmath>
#include <fstream>
#include <iterator>
#include <limits>
#include <ostream>
#include <string>
#include <vector>

using namespace gamut;
using namespace gamut::anatomy;
using math::Vec3;

namespace {

std::vector<std::uint8_t> mannequin_glb() {
    std::ifstream f(std::string(GAMUT_SOURCE_DIR) + "/engine/project/data/characters/gamut_mannequin_m.glb",
                    std::ios::binary);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

const MotionClip* clip(const std::vector<MotionClip>& clips, std::string_view name) {
    for (const MotionClip& c : clips)
        if (c.name == name) return &c;
    return nullptr;
}

Body preset(std::string_view id) { return mimic::generate(mimic::find_preset(id)->design.resolve()); }

// A frame sequence: indices into the clips at 60 fps.
struct Frame {
    const MotionClip* clip;
    std::size_t frame;
};
std::vector<Frame> loop(const MotionClip& c, int cycles) {
    std::vector<Frame> f;
    const std::size_t n = c.frames() > 1 ? c.frames() - 1 : 1; // the last key repeats the first
    for (int k = 0; k < cycles; ++k)
        for (std::size_t i = 0; i < n; ++i)
            f.push_back({&c, i});
    return f;
}
void hold(std::vector<Frame>& f, const MotionClip& c, std::size_t frame, int count) {
    for (int i = 0; i < count; ++i)
        f.push_back({&c, frame});
}

struct Trace {
    std::array<std::vector<Vec3>, 2> nipple, buttock; // tissue offsets per frame
    std::vector<float> chest_y;                       // the Chest joint's height per frame
    bool finite{true};
};

Trace run(const Body& b, const tissue::CharacterTissue& ct, const std::vector<Frame>& frames) {
    tissue::Simulator sim(b, ct);
    Trace t;
    std::vector<Vec3> pos, nrm;
    int chest = -1;
    for (std::size_t j = 0; j < b.joints.size(); ++j)
        if (b.joints[j].name == "Chest") chest = int(j);
    for (std::size_t i = 0; i < frames.size(); ++i) {
        const Pose p = capture::pose_at(b, *frames[i].clip, frames[i].frame);
        skin(b, p, pos, nrm);
        sim.step(i == 0 ? 0.0f : 1.0f / 60.0f, pos, nrm);
        const auto& o = sim.offsets();
        for (int s = 0; s < 2; ++s) {
            t.nipple[std::size_t(s)].push_back(ct.nipple[std::size_t(s)] < o.size() ? o[ct.nipple[std::size_t(s)]] : Vec3{});
            t.buttock[std::size_t(s)].push_back(ct.buttock[std::size_t(s)] < o.size() ? o[ct.buttock[std::size_t(s)]] : Vec3{});
        }
        t.chest_y.push_back(chest >= 0 ? p.world_position[std::size_t(chest)].y : 0.0f);
        for (const Vec3& v : o)
            if (!std::isfinite(v.x + v.y + v.z)) t.finite = false;
    }
    return t;
}

// Peak-to-peak of one axis over [from, to).
float p2p(const std::vector<Vec3>& v, std::size_t from, std::size_t to, int axis) {
    float lo = 1e9f, hi = -1e9f;
    for (std::size_t i = from; i < std::min(to, v.size()); ++i) {
        const float x = axis == 0 ? v[i].x : axis == 1 ? v[i].y : v[i].z;
        lo = std::min(lo, x);
        hi = std::max(hi, x);
    }
    return hi - lo;
}
float resultant_max(const std::vector<Vec3>& v, std::size_t from, std::size_t to) {
    float m = 0;
    for (std::size_t i = from; i < std::min(to, v.size()); ++i)
        m = std::max(m, std::sqrt(math::dot(v[i], v[i])));
    return m;
}

// Mean delay in seconds from each of the chest's low points (one per step of `step` frames) to the
// tissue's lowest vertical offset within half a step of it (positive: the tissue keeps falling
// after the trunk turns up).
float lag_seconds(const std::vector<float>& chest_y, const std::vector<Vec3>& off, std::size_t from, std::size_t to,
                  std::size_t step) {
    float sum = 0;
    int n = 0;
    const std::size_t half = step / 2;
    for (std::size_t c0 = from; c0 + step <= to; c0 += step) {
        std::size_t lc = c0;
        for (std::size_t i = c0; i < c0 + step; ++i)
            if (chest_y[i] < chest_y[lc]) lc = i;
        if (lc < half || lc + half >= off.size()) continue;
        std::size_t lo = lc - half;
        for (std::size_t i = lc - half; i <= lc + half; ++i)
            if (off[i].y < off[lo].y) lo = i;
        sum += float(lo) - float(lc);
        ++n;
    }
    return n ? sum / float(n) / 60.0f : 0.0f;
}

// Seconds after `from` until the offset stays within `tol` of its final value.
float settle_seconds(const std::vector<Vec3>& v, std::size_t from, float tol) {
    const Vec3 last = v.back();
    std::size_t at = from;
    for (std::size_t i = from; i < v.size(); ++i) {
        const Vec3 d = v[i] - last;
        if (std::sqrt(math::dot(d, d)) > tol) at = i + 1;
    }
    return float(at - from) / 60.0f;
}

// The Jump clip's take-off, a ballistic flight `flight` seconds long (the root rises and falls
// under gravity, the body held in the take-off's last pose), the Land clip, then standing still.
// Returns the clip and the frames where the flight and the landing start.
struct Jump {
    MotionClip clip;
    std::size_t flight{0}, land{0};
};
Jump jump(const Body& b, const MotionClip& up, const MotionClip& down, float flight) {
    Jump j;
    j.clip.name = "JumpFlightLand";
    const std::size_t J = b.joints.size();
    const auto add = [&](const MotionClip& c, std::size_t f, float lift) {
        j.clip.times.push_back(float(j.clip.times.size()) / 60.0f);
        j.clip.rotations.insert(j.clip.rotations.end(), c.rotations.begin() + std::ptrdiff_t(f * J),
                                c.rotations.begin() + std::ptrdiff_t((f + 1) * J));
        j.clip.root_translation.push_back(c.root_translation[f] + Vec3{0, lift, 0});
    };
    for (std::size_t f = 0; f < up.frames(); ++f)
        add(up, f, 0);
    j.flight = j.clip.frames();
    const int n = int(std::lround(flight * 60));
    const float v0 = 9.81f * flight * 0.5f;
    for (int i = 1; i < n; ++i) {
        const float t = float(i) / 60.0f;
        add(up, up.frames() - 1, v0 * t - 0.5f * 9.81f * t * t);
    }
    j.land = j.clip.frames();
    for (std::size_t f = 0; f < down.frames(); ++f)
        add(down, f, 0);
    for (int i = 0; i < 120; ++i)
        add(down, down.frames() - 1, 0);
    return j;
}

} // namespace

TEST_CASE("Tissue: starter clips read back from the mannequin GLB (ADR-1750)") {
    const auto glb = mannequin_glb();
    REQUIRE(glb.size() > 1000);
    const Body b = preset("average_female");
    const auto clips = read_clips(b, glb);
    MESSAGE(clips.size() << " clips");
    for (const std::string name : {"Walk", "Run", "Jump", "Land"}) {
        CAPTURE(name);
        const MotionClip* c = clip(clips, name);
        REQUIRE(c);
        CHECK(c->frames() > 10);
        CHECK(c->rotations.size() == c->frames() * b.joints.size());
        REQUIRE(c->root_translation.size() == c->frames());
        float lo = 1e9f, hi = -1e9f;
        for (const Vec3& r : c->root_translation) {
            lo = std::min(lo, r.y);
            hi = std::max(hi, r.y);
        }
        MESSAGE(name << ": " << c->times.back() << " s, " << c->frames() << " frames, hips " << lo << " .. " << hi);
        for (const math::Quat& q : c->rotations)
            CHECK(std::fabs(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w - 1.0f) < 1e-3f);
    }
    const std::string_view only[] = {"Run"};
    const auto one = read_clips(b, glb, 30.0f, only);
    REQUIRE(one.size() == 1);
    CHECK(one[0].name == "Run");
    CHECK(read_clips(b, std::vector<std::uint8_t>(10, 0)).empty());
    // Truncated and bit-flipped copies load or come back empty, never crash (untrusted input).
    const std::vector<std::uint8_t> full = mannequin_glb();
    for (std::size_t cut = 0; cut < full.size(); cut += full.size() / 23 + 1) {
        const std::vector<std::uint8_t> part(full.begin(), full.begin() + std::ptrdiff_t(cut));
        for (const MotionClip& c : read_clips(b, part)) CHECK(c.rotations.size() == c.frames() * b.joints.size());
    }
    std::uint32_t r = 12345;
    for (int k = 0; k < 24; ++k) {
        std::vector<std::uint8_t> bad = full;
        for (int f = 0; f < 64; ++f) {
            r = r * 1664525u + 1013904223u;
            bad[r % bad.size()] ^= std::uint8_t(1u << (r >> 29));
        }
        for (const MotionClip& c : read_clips(b, bad)) CHECK(c.rotations.size() == c.frames() * b.joints.size());
    }
}

TEST_CASE("Tissue: a character's breasts and buttocks are measured and masked (ADR-1751)") {
    float female_bust = 1, male_bust = 0;
    for (const std::string id : {"average_female", "slim_female", "heavy_female", "athletic_female", "average_male", "athletic_male"}) {
        CAPTURE(id);
        const Body b = preset(id);
        const tissue::CharacterTissue ct = tissue::character_tissue(b);
        MESSAGE(id << ": bust projection " << ct.bust_projection * 100 << " cm (size " << ct.bust << "), seat "
                   << ct.seat_projection * 100 << " cm (size " << ct.seat << ")");
        const bool female = id.ends_with("_female");
        if (female) female_bust = std::min(female_bust, ct.bust);
        else male_bust = std::max(male_bust, ct.bust);
        REQUIRE(ct.nipple[0] < b.positions.size());
        REQUIRE(ct.nipple[1] < b.positions.size());
        REQUIRE(ct.buttock[0] < b.positions.size());
        REQUIRE(ct.buttock[1] < b.positions.size());
        // Mirror sides: the apexes sit either side of the midline, the nipples in front, the
        // buttocks behind.
        CHECK(b.positions[ct.nipple[0]].x > 0.04f);
        CHECK(b.positions[ct.nipple[1]].x < -0.04f);
        CHECK(b.positions[ct.buttock[0]].x > 0.03f);
        CHECK(b.positions[ct.buttock[1]].x < -0.03f);
        CHECK(b.positions[ct.nipple[0]].z > 0.0f);
        CHECK(b.positions[ct.buttock[0]].z < 0.0f);
        REQUIRE(ct.masks.size() == 6);
        std::vector<std::string> names;
        for (const tissue::Mask& m : ct.masks) {
            names.push_back(m.name);
            CHECK(std::is_sorted(m.vertices.begin(), m.vertices.end()));
            CHECK(m.vertices.size() == m.weights.size());
        }
        CHECK(names == std::vector<std::string>{"breast_l", "breast_r", "glute_l", "glute_r", "chest_wall", "pelvis_rest"});
        // The mask is full at the apex, and the masks text round-trips.
        const tissue::Mask& bl = ct.masks[0];
        const auto at = std::lower_bound(bl.vertices.begin(), bl.vertices.end(), ct.nipple[0]);
        REQUIRE(at != bl.vertices.end());
        CHECK(*at == ct.nipple[0]);
        CHECK(bl.weights[std::size_t(at - bl.vertices.begin())] > 0.9f);
        const auto back = tissue::parse_mask(tissue::to_text(bl));
        REQUIRE(back.mask);
        CHECK(back.mask->vertices == bl.vertices);
        // The profile text keeps the new regions (frequency_below included).
        const auto prof = tissue::parse_profile(tissue::to_text(ct.profile));
        REQUIRE(prof.profile);
        CHECK(tissue::to_text(*prof.profile) == tissue::to_text(ct.profile));
        bool below = false;
        for (const tissue::Region& r : prof.profile->regions)
            if (r.name == "breast_l") below = r.frequency_below > r.frequency_hz;
        CHECK(below);
        tissue::Simulator sim(b, ct);
        CHECK(sim.stats().handles <= ct.profile.max_handles);
        if (female) CHECK(sim.mobility()[ct.nipple[0]] > 0.8f);
    }
    CHECK(female_bust > 0.3f);
    CHECK(male_bust < 0.1f);
    // Off, and zero amount: no motion.
    const Body b = preset("average_female");
    tissue::Physique off;
    off.enabled = false;
    CHECK(tissue::character_tissue(b, off).profile.quality == tissue::Quality::Off);
    tissue::Physique none;
    none.amount = 0;
    CHECK(tissue::character_tissue(b, none).profile.quality == tissue::Quality::Off);
    tissue::Physique wild;
    wild.amount = 9;
    wild.support = -3;
    wild.breast_firmness = std::numeric_limits<float>::quiet_NaN();
    const tissue::Physique c = wild.clamped();
    CHECK(c.amount == 2.0f);
    CHECK(c.support == 0.0f);
    CHECK(c.breast_firmness == 0.0f);
}

TEST_CASE("Tissue: breasts and buttocks on walk, run and jump clips (ADR-1751)") {
    // Published bare-breast nipple travel relative to the trunk: about 4 cm resultant while
    // walking (vertical about half of it) and 4.2-9.9 cm vertical while running across A-G cups.
    const auto glb = mannequin_glb();
    for (const std::string id : {"average_female", "heavy_female", "average_male"}) {
        CAPTURE(id);
        const Body b = preset(id);
        const auto clips = read_clips(b, glb);
        const MotionClip* walk = clip(clips, "Walk");
        const MotionClip* runc = clip(clips, "Run");
        REQUIRE(walk);
        REQUIRE(runc);
        const tissue::CharacterTissue ct = tissue::character_tissue(b);
        std::array<float, 2> vert{}, seat{};
        for (int k = 0; k < 2; ++k) {
            const MotionClip* c = k == 0 ? walk : runc;
            auto frames = loop(*c, 5);
            const std::size_t moving = frames.size();
            const std::size_t cyc = c->frames() - 1;
            hold(frames, *c, 0, 90);
            const Trace t = run(b, ct, frames);
            CHECK(t.finite);
            const std::size_t from = moving - 2 * cyc;
            const float v = p2p(t.nipple[0], from, moving, 1), z = p2p(t.nipple[0], from, moving, 2),
                        x = p2p(t.nipple[0], from, moving, 0), r = resultant_max(t.nipple[0], from, moving);
            const float vr = p2p(t.nipple[1], from, moving, 1);
            const float g = p2p(t.buttock[0], from, moving, 1);
            const float lag = lag_seconds(t.chest_y, t.nipple[0], from, moving, cyc / 2);
            const float settle = settle_seconds(t.nipple[0], moving, 0.1f * v);
            MESSAGE(id << " " << c->name << ": nipple vertical " << v * 100 << " cm (other side " << vr * 100
                       << "), a/p " << z * 100 << " cm, m/l " << x * 100 << " cm, peak offset " << r * 100
                       << " cm, low point " << lag * 1000 << " ms after the chest's, settles in " << settle
                       << " s after stopping; buttock vertical " << g * 100 << " cm");
            vert[std::size_t(k)] = v;
            seat[std::size_t(k)] = g;
            CHECK(x > 0.0001f * (k + 1));
            CHECK(z > 0.0001f * (k + 1));
            CHECK(settle < 1.0f);
            CHECK(std::fabs(v - vr) < 0.25f * v + 0.002f); // both sides alike on a symmetric body
            if (id != "average_male") {
                CHECK(lag >= -0.02f);
                CHECK(lag <= 0.15f);
            }
        }
        CHECK(vert[1] > 1.8f * vert[0]); // running moves the bust far more than walking
        CHECK(seat[1] > 1.5f * seat[0]);
        CHECK(seat[1] > 0.005f);
        CHECK(seat[1] < 0.05f);
        if (id == "average_female") {
            CHECK(vert[0] > 0.01f);
            CHECK(vert[0] < 0.04f);
            CHECK(vert[1] > 0.042f);
            CHECK(vert[1] < 0.099f);
        } else if (id == "heavy_female") {
            CHECK(vert[1] > 0.025f);
            CHECK(vert[1] < 0.099f);
        } else {
            CHECK(vert[1] < 0.012f); // a flat chest: a firm pectoral layer
        }
    }
}

TEST_CASE("Tissue: firmness, support, amount and size change the breast response (ADR-1751)") {
    const auto glb = mannequin_glb();
    const Body b = preset("average_female");
    const auto clips = read_clips(b, glb);
    const MotionClip* runc = clip(clips, "Run");
    REQUIRE(runc);
    const auto frames = loop(*runc, 4);
    const std::size_t cyc = runc->frames() - 1, from = frames.size() - 2 * cyc;
    const auto vertical = [&](const tissue::Physique& ph) {
        const tissue::CharacterTissue ct = tissue::character_tissue(b, ph);
        const Trace t = run(b, ct, frames);
        return p2p(t.nipple[0], from, frames.size(), 1);
    };
    struct Case {
        const char* name;
        tissue::Physique ph;
    };
    tissue::Physique soft, firm, bra, half, more;
    soft.breast_firmness = -1;
    firm.breast_firmness = 1;
    bra.support = 1;
    half.amount = 0.5f;
    more.amount = 1.5f;
    std::vector<float> v;
    for (const Case& c : {Case{"default", {}}, Case{"soft", soft}, Case{"firm", firm}, Case{"sports bra", bra},
                          Case{"amount 0.5", half}, Case{"amount 1.5", more}}) {
        v.push_back(vertical(c.ph));
        MESSAGE(std::string(c.name) << ": run vertical " << v.back() * 100 << " cm");
    }
    CHECK(v[1] > 1.15f * v[0]); // soft moves more
    CHECK(v[2] < 0.85f * v[0]); // firm less
    // A sports bra: published reductions of 50-75 % in running breast displacement.
    CHECK(v[3] < 0.5f * v[0]);
    CHECK(v[3] > 0.2f * v[0]);
    CHECK(v[4] < 0.65f * v[0]);
    CHECK(v[5] > 1.3f * v[0]);
}

TEST_CASE("Tissue: a jump lifts the breasts in flight, the landing throws them down, overshoots and settles (ADR-1751)") {
    const auto glb = mannequin_glb();
    for (const std::string id : {"average_female", "average_male"}) {
        CAPTURE(id);
        const Body b = preset(id);
        const auto clips = read_clips(b, glb);
        const MotionClip* up = clip(clips, "Jump");
        const MotionClip* down = clip(clips, "Land");
        REQUIRE(up);
        REQUIRE(down);
        const Jump j = jump(b, *up, *down, 0.45f);
        std::vector<Frame> frames;
        for (std::size_t f = 0; f < j.clip.frames(); ++f)
            frames.push_back({&j.clip, f});
        const tissue::CharacterTissue ct = tissue::character_tissue(b);
        const Trace t = run(b, ct, frames);
        CHECK(t.finite);
        const auto& n = t.nipple[0];
        const float flight_lift = n[j.flight + 13].y; // mid-flight
        std::size_t lo = j.land;
        for (std::size_t i = j.land; i < j.land + 30; ++i)
            if (n[i].y < n[lo].y) lo = i;
        float over = -1e9f;
        for (std::size_t i = lo; i < lo + 30; ++i)
            over = std::max(over, n[i].y);
        const float down_peak = n[lo].y - n.back().y, overshoot = over - n.back().y;
        const float settle = settle_seconds(n, lo, 0.1f * std::fabs(down_peak));
        MESSAGE(id << " jump: mid-flight lift " << flight_lift * 100 << " cm, landing drop " << down_peak * 100
                   << " cm at " << float(lo - j.land) * 1000 / 60.0f << " ms, overshoot " << overshoot * 100
                   << " cm (" << (down_peak != 0 ? -overshoot / down_peak * 100 : 0) << " %), settles in " << settle
                   << " s; buttock drop " << (t.buttock[0][lo].y - t.buttock[0].back().y) * 100 << " cm");
        CHECK(settle < 1.0f);
        CHECK(flight_lift > 0.0005f); // weightless: the tissue floats up
        CHECK(down_peak < -0.001f);
        if (id == "average_female") {
            CHECK(flight_lift > 0.01f);
            CHECK(down_peak < -0.015f);
            CHECK(overshoot > 0.2f * -down_peak); // under-damped (damping ratio about 0.2)
            CHECK(overshoot < 1.0f * -down_peak);
        }
        CHECK(t.buttock[0][lo].y - t.buttock[0].back().y < -0.002f);
    }
}
