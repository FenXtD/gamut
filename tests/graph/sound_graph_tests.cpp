// SPDX-License-Identifier: Apache-2.0
// Sound graphs (ADR-2512): library, compiler, synthesiser and the file format.
#include "gamut/graph/sound_graph.hpp"

#include "doctest.h"

#include <cmath>
#include <set>

using namespace gamut;
using graph::GraphDomain;
using graph::RenderedSound;
using graph::ScriptGraph;
using json::Value;

namespace {

ScriptGraph sound_graph(double duration = 0.1) {
    ScriptGraph g;
    g.domain = GraphDomain::Sound;
    const auto out = g.add_node(std::string(graph::kSoundOutputNode), 0, 0);
    g.node(out)->inputs.set("duration", Value(duration));
    return g;
}

std::uint32_t output_of(const ScriptGraph& g) {
    for (const auto& n : g.nodes)
        if (n.type == graph::kSoundOutputNode) return n.id;
    return 0;
}

RenderedSound render(const ScriptGraph& g, std::uint32_t rate = 48000) {
    const auto c = graph::compile_sound_graph(g);
    REQUIRE_MESSAGE(c.ok(), c.error_text());
    auto r = c.program->render(rate);
    REQUIRE(r);
    return std::move(r).value();
}

std::string first_error(const ScriptGraph& g) {
    for (const auto& d : graph::validate_graph(g))
        if (d.severity == graph::GraphDiagnostic::Severity::Error) return d.message;
    return {};
}

double rms(const std::vector<float>& s, std::size_t from = 0) {
    double e = 0;
    for (std::size_t i = from; i < s.size(); ++i) e += double(s[i]) * s[i];
    return std::sqrt(e / double(s.size() - from));
}

double rms_of_difference(const std::vector<float>& s) {
    double e = 0;
    for (std::size_t i = 1; i < s.size(); ++i) e += double(s[i] - s[i - 1]) * (s[i] - s[i - 1]);
    return std::sqrt(e / double(s.size() - 1));
}

} // namespace

TEST_CASE("snd: the library has unique Number nodes (plus Text clip names) found through the shared lookup") {
    std::set<std::string> types;
    for (const auto& d : graph::sound_node_library()) {
        CHECK(types.insert(d.type).second);
        CHECK(d.type.starts_with("snd."));
        for (const auto& p : d.inputs)
            CHECK((p.type == graph::PinType::Number || (p.name == "clip" && p.type == graph::PinType::String)));
        for (const auto& p : d.outputs) CHECK(p.type == graph::PinType::Number);
        CHECK(graph::find_node_desc(d.type, GraphDomain::Sound) == &d);
    }
    CHECK(types.contains("snd.output"));
    CHECK(types.contains("snd.lowpass"));
    CHECK(graph::node_library(GraphDomain::Sound).size() == types.size());
    CHECK(graph::pin_types_compatible(graph::PinType::Number, graph::PinType::Number, GraphDomain::Sound));
    CHECK_FALSE(graph::pin_types_compatible(graph::PinType::Number, graph::PinType::Vector, GraphDomain::Sound));
}

TEST_CASE("snd: a sine renders at its frequency and amplitude, mono unless right is used") {
    ScriptGraph g = sound_graph(0.1);
    const auto sine = g.add_node("snd.sine", 0, 0);
    g.node(sine)->inputs.set("frequency", Value(1000.0));
    g.node(sine)->inputs.set("amplitude", Value(0.5));
    REQUIRE(g.connect(sine, "signal", output_of(g), "left"));
    const RenderedSound s = render(g);
    CHECK(s.channels == 1);
    CHECK(s.sample_rate == 48000);
    CHECK(s.frames() == 4800);
    CHECK(s.peak == doctest::Approx(0.5).epsilon(0.01));
    CHECK(s.clipped == 0);
    int crossings = 0;
    for (std::size_t i = 1; i < s.samples.size(); ++i)
        if ((s.samples[i - 1] < 0) != (s.samples[i] < 0)) ++crossings;
    CHECK(crossings >= 198);
    CHECK(crossings <= 201);
    CHECK(rms(s.samples) == doctest::Approx(0.5 / std::sqrt(2.0)).epsilon(0.01));

    // Saw, square and triangle at the same frequency: full-scale, no clipping beyond the BLEP overshoot.
    for (const char* type : {"snd.saw", "snd.square", "snd.triangle"}) {
        ScriptGraph w = sound_graph(0.1);
        const auto osc = w.add_node(type, 0, 0);
        w.node(osc)->inputs.set("frequency", Value(440.0));
        REQUIRE(w.connect(osc, "signal", output_of(w), "left"));
        const RenderedSound r = render(w);
        CAPTURE(type);
        CHECK(r.peak > 0.9f);
        CHECK(r.peak < 1.2f);
        CHECK(std::fabs(rms(r.samples)) > 0.5);
    }

    // A set right input makes it stereo.
    g.node(output_of(g))->inputs.set("right", Value(0.25));
    const RenderedSound st = render(g);
    CHECK(st.channels == 2);
    CHECK(st.samples.size() == 9600);
    CHECK(st.samples[1] == doctest::Approx(0.25));
    CHECK(st.samples[3] == doctest::Approx(0.25));
    CHECK(st.samples[2] != doctest::Approx(0.25));
}

TEST_CASE("snd: noise follows the seed, filters shape it and drive saturates") {
    const auto noise_graph = [](double seed, const char* filter, double cutoff) {
        ScriptGraph g = sound_graph(0.5);
        g.node(output_of(g))->inputs.set("seed", Value(seed));
        const auto noise = g.add_node("snd.noise", 0, 0);
        g.node(noise)->inputs.set("amplitude", Value(0.5));
        if (filter) {
            const auto f = g.add_node(filter, 0, 0);
            g.node(f)->inputs.set("cutoff", Value(cutoff));
            (void)g.connect(noise, "signal", f, "input");
            (void)g.connect(f, "signal", output_of(g), "left");
        } else {
            (void)g.connect(noise, "signal", output_of(g), "left");
        }
        return g;
    };
    const RenderedSound a = render(noise_graph(7, nullptr, 0));
    const RenderedSound b = render(noise_graph(7, nullptr, 0));
    const RenderedSound c = render(noise_graph(8, nullptr, 0));
    CHECK(a.samples == b.samples);
    CHECK(a.samples != c.samples);
    CHECK(rms(a.samples) == doctest::Approx(0.5 / std::sqrt(3.0)).epsilon(0.03)); // uniform in [-0.5, 0.5]

    // A 200 Hz low-pass removes most of the sample-to-sample change; a 5 kHz high-pass keeps it.
    const RenderedSound low = render(noise_graph(7, "snd.lowpass", 200));
    const RenderedSound high = render(noise_graph(7, "snd.highpass", 5000));
    CHECK(rms_of_difference(low.samples) < 0.05 * rms_of_difference(a.samples));
    CHECK(rms(low.samples) < 0.35 * rms(a.samples));
    CHECK(rms_of_difference(high.samples) > 0.8 * rms_of_difference(a.samples));
    CHECK(rms(high.samples) < rms(a.samples));

    // A high-pass blocks a constant; a low-pass passes it.
    for (const char* f : {"snd.highpass", "snd.lowpass"}) {
        ScriptGraph g = sound_graph(0.2);
        const auto filter = g.add_node(f, 0, 0);
        g.node(filter)->inputs.set("input", Value(0.5));
        g.node(filter)->inputs.set("cutoff", Value(100.0));
        (void)g.connect(filter, "signal", output_of(g), "left");
        const RenderedSound r = render(g);
        CAPTURE(f);
        CHECK(std::fabs(r.samples.back()) == doctest::Approx(std::string_view(f) == "snd.highpass" ? 0.0 : 0.5).epsilon(0.01));
    }

    // Drive: 0.5 in comes out louder but never past 1.
    ScriptGraph d = sound_graph(0.01);
    const auto drive = d.add_node("snd.drive", 0, 0);
    d.node(drive)->inputs.set("input", Value(0.5));
    d.node(drive)->inputs.set("amount", Value(1.0));
    (void)d.connect(drive, "signal", output_of(d), "left");
    const RenderedSound dr = render(d);
    CHECK(dr.samples[0] > 0.99f);
    CHECK(dr.samples[0] <= 1.0f);
    CHECK(dr.clipped == 0);
}

TEST_CASE("snd: envelopes, the delay and pitch modulation") {
    // ADSR: attack 0.1, decay 0.1 to 0.5, held until 0.5, released over 0.2.
    ScriptGraph g = sound_graph(1.0);
    const auto env = g.add_node("snd.adsr", 0, 0);
    auto& in = g.node(env)->inputs;
    in.set("attack", Value(0.1));
    in.set("decay", Value(0.1));
    in.set("sustain", Value(0.5));
    in.set("release", Value(0.2));
    in.set("length", Value(0.5));
    (void)g.connect(env, "envelope", output_of(g), "left");
    const RenderedSound e = render(g, 8000);
    CHECK(e.samples[400] == doctest::Approx(0.5));   // 0.05 s: half way up
    CHECK(e.samples[1200] == doctest::Approx(0.75)); // 0.15 s: half way down to sustain
    CHECK(e.samples[2400] == doctest::Approx(0.5));  // 0.3 s: sustain
    CHECK(e.samples[4800] == doctest::Approx(0.25)); // 0.6 s: half released
    CHECK(e.samples[6400] == doctest::Approx(0.0));  // 0.8 s: done

    // Decay with time 0 is a one-sample click; a 10 ms delay with feedback 0.5 repeats it at half level.
    ScriptGraph d = sound_graph(0.05);
    const auto click = d.add_node("snd.decay", 0, 0);
    d.node(click)->inputs.set("time", Value(0.0));
    const auto delay = d.add_node("snd.delay", 0, 0);
    d.node(delay)->inputs.set("time", Value(0.01));
    d.node(delay)->inputs.set("feedback", Value(0.5));
    d.node(delay)->inputs.set("mix", Value(1.0));
    (void)d.connect(click, "envelope", delay, "input");
    (void)d.connect(delay, "signal", output_of(d), "left");
    const RenderedSound echo = render(d, 8000);
    CHECK(echo.samples[0] == doctest::Approx(0.0));
    CHECK(echo.samples[80] == doctest::Approx(1.0));
    CHECK(echo.samples[160] == doctest::Approx(0.5));
    CHECK(echo.samples[240] == doctest::Approx(0.25));
    CHECK(echo.samples[100] == doctest::Approx(0.0));

    // Note to Hz and a ramp on the frequency: A4 = 440 Hz; a sweep from 100 to 1000 Hz crosses zero more at the end.
    ScriptGraph n = sound_graph(0.01);
    const auto note = n.add_node("snd.note", 0, 0);
    n.node(note)->inputs.set("note", Value(81.0));
    const auto scale = n.add_node("snd.multiply", 0, 0);
    n.node(scale)->inputs.set("b", Value(0.001));
    (void)n.connect(note, "frequency", scale, "a");
    (void)n.connect(scale, "result", output_of(n), "left");
    CHECK(render(n, 8000).samples[0] == doctest::Approx(0.88)); // 880 Hz x 0.001

    ScriptGraph s = sound_graph(1.0);
    const auto ramp = s.add_node("snd.ramp", 0, 0);
    s.node(ramp)->inputs.set("from", Value(100.0));
    s.node(ramp)->inputs.set("to", Value(1000.0));
    const auto sine = s.add_node("snd.sine", 0, 0);
    (void)s.connect(ramp, "value", sine, "frequency");
    (void)s.connect(sine, "signal", output_of(s), "left");
    const RenderedSound sweep = render(s, 48000);
    const auto crossings = [&](std::size_t from, std::size_t to) {
        int c = 0;
        for (std::size_t i = from + 1; i < to; ++i)
            if ((sweep.samples[i - 1] < 0) != (sweep.samples[i] < 0)) ++c;
        return c;
    };
    // First 0.1 s: about 100..190 Hz (~29 cycles); last 0.1 s: about 910..1000 Hz (~95 cycles).
    CHECK(crossings(0, 4800) == doctest::Approx(29).epsilon(0.1));
    CHECK(crossings(43200, 48000) == doctest::Approx(191).epsilon(0.05));
}

TEST_CASE("snd: diagnostics name structural and value problems") {
    ScriptGraph none;
    none.domain = GraphDomain::Sound;
    CHECK(first_error(none).find("Output node") != std::string::npos);

    ScriptGraph two = sound_graph();
    (void)two.add_node(std::string(graph::kSoundOutputNode), 0, 0);
    CHECK(first_error(two).find("only one Output") != std::string::npos);

    ScriptGraph unknown = sound_graph();
    (void)unknown.add_node("snd.wobble", 0, 0);
    CHECK(first_error(unknown).find("unknown sound node") != std::string::npos);

    ScriptGraph long_one = sound_graph(100.0);
    CHECK(first_error(long_one).find("duration") != std::string::npos);

    ScriptGraph seed = sound_graph();
    seed.node(output_of(seed))->inputs.set("seed", Value(1.5));
    CHECK(first_error(seed).find("seed") != std::string::npos);

    ScriptGraph linked = sound_graph();
    const auto num = linked.add_node("snd.number", 0, 0);
    (void)linked.connect(num, "value", output_of(linked), "duration");
    CHECK(first_error(linked).find("typed on the Output") != std::string::npos);

    ScriptGraph text = sound_graph();
    const auto sine = text.add_node("snd.sine", 0, 0);
    text.node(sine)->inputs.set("frequency", Value("loud"));
    (void)text.connect(sine, "signal", output_of(text), "left");
    CHECK(first_error(text).find("finite number") != std::string::npos);

    ScriptGraph loop = sound_graph();
    const auto a = loop.add_node("snd.add", 0, 0);
    const auto b = loop.add_node("snd.add", 0, 0);
    loop.links.push_back({a, "result", b, "a"});
    loop.links.push_back({b, "result", a, "a"});
    loop.links.push_back({b, "result", output_of(loop), "left"});
    CHECK(first_error(loop).find("loop") != std::string::npos);

    ScriptGraph stray = sound_graph();
    (void)stray.add_node("snd.sine", 0, 0);
    const auto c = graph::compile_sound_graph(stray);
    CHECK(c.ok());
    CHECK(c.diagnostics.size() == 1);

    ScriptGraph wrong;
    wrong.domain = GraphDomain::Particle;
    CHECK(graph::compile_sound_graph(wrong).error_text().find("not a sound graph") != std::string::npos);

    auto p = graph::compile_sound_graph(sound_graph()).program->render(1000);
    CHECK_FALSE(p);
}

TEST_CASE("snd: sound graphs round-trip through .vsnd text and the starter sounds like a laser") {
    const ScriptGraph starter = graph::starter_sound_graph();
    const std::string text = graph::serialize_graph(starter);
    CHECK(text.find("\"domain\": \"sound\"") != std::string::npos);
    auto parsed = graph::parse_graph(text);
    REQUIRE(parsed);
    CHECK(parsed->domain == GraphDomain::Sound);
    CHECK(graph::serialize_graph(*parsed) == text);
    CHECK(graph::validate_graph(*parsed).empty());

    auto sound = graph::render_sound_graph_text(text, 48000);
    REQUIRE(sound);
    CHECK(sound->channels == 1);
    CHECK(sound->frames() == 19200);
    CHECK(sound->peak > 0.2f);
    CHECK(sound->peak <= 1.0f);
    // Loud at the start, nearly silent at the end, the same every time.
    std::vector<float> head(sound->samples.begin(), sound->samples.begin() + 4800);
    std::vector<float> tail(sound->samples.end() - 4800, sound->samples.end());
    CHECK(rms(head) > 20.0 * rms(tail));
    CHECK(graph::render_sound_graph_text(text, 48000)->samples == sound->samples);

    ScriptGraph pfx;
    pfx.domain = GraphDomain::Particle;
    CHECK_FALSE(graph::compile_sound_graph_text(graph::serialize_graph(pfx)));
    CHECK_FALSE(graph::compile_sound_graph_text("not json"));
}

// ---- Sample and Granular (ADR-2601) ----

namespace {

// A loader serving one ramp clip ("ramp.wav": 0, 0.001, 0.002 ... at 48 kHz) and counting calls.
struct RampLoader {
    int calls = 0;
    std::size_t frames = 1000;
    graph::SoundSampleLoader fn() {
        return [this](std::string_view clip) -> Result<graph::SoundSample> {
            ++calls;
            if (clip != "ramp.wav") return make_error(ErrorCode::NotFound, "no such clip");
            graph::SoundSample s{48000, {}};
            for (std::size_t i = 0; i < frames; ++i) s.samples.push_back(static_cast<float>(i) * 0.001f);
            return s;
        };
    }
};

ScriptGraph sample_graph(const char* clip, double speed, double loop, double duration = 0.05) {
    ScriptGraph g = sound_graph(duration);
    const auto smp = g.add_node("snd.sample", 0, 0);
    g.node(smp)->inputs.set("clip", Value(std::string(clip)));
    g.node(smp)->inputs.set("speed", Value(speed));
    g.node(smp)->inputs.set("loop", Value(loop));
    REQUIRE(g.connect(smp, "signal", output_of(g), "left"));
    return g;
}

} // namespace

TEST_CASE("snd: a Sample node plays its clip at the given speed, once or looped") {
    RampLoader L;
    const auto c = graph::compile_sound_graph(sample_graph("ramp.wav", 1.0, 0.0));
    REQUIRE_MESSAGE(c.ok(), c.error_text());
    REQUIRE(c.program->sample_clips() == std::vector<std::string>{"ramp.wav"});
    auto once = c.program->render(48000, L.fn());
    REQUIRE(once);
    CHECK(once->samples[0] == doctest::Approx(0.0));
    CHECK(once->samples[500] == doctest::Approx(0.5));
    CHECK(once->samples[999] == doctest::Approx(0.999));
    CHECK(once->samples[1500] == 0.0f); // past the end: silence
    CHECK(L.calls == 1);

    // Double speed reads every other frame; the clip at 24 kHz played at 48 kHz is half speed.
    auto fast = graph::compile_sound_graph(sample_graph("ramp.wav", 2.0, 0.0)).program->render(48000, L.fn());
    REQUIRE(fast);
    CHECK(fast->samples[250] == doctest::Approx(0.5));
    const graph::SoundSampleLoader slow_clip = [](std::string_view) -> Result<graph::SoundSample> {
        return graph::SoundSample{24000, {0.0f, 1.0f, 0.0f}};
    };
    auto half = graph::compile_sound_graph(sample_graph("x.wav", 1.0, 0.0)).program->render(48000, slow_clip);
    REQUIRE(half);
    CHECK(half->samples[1] == doctest::Approx(0.5)); // interpolated between frames 0 and 1
    CHECK(half->samples[2] == doctest::Approx(1.0));

    // Looped, the ramp wraps; backwards it starts from the end.
    auto looped = graph::compile_sound_graph(sample_graph("ramp.wav", 1.0, 1.0)).program->render(48000, L.fn());
    REQUIRE(looped);
    CHECK(looped->samples[1250] == doctest::Approx(0.25));
    auto reverse = graph::compile_sound_graph(sample_graph("ramp.wav", -1.0, 1.0)).program->render(48000, L.fn());
    REQUIRE(reverse);
    CHECK(reverse->samples[1] == doctest::Approx(0.999));

    // start delays the clip, offset skips into it.
    ScriptGraph later = sample_graph("ramp.wav", 1.0, 0.0);
    for (auto& n : later.nodes)
        if (n.type == "snd.sample") {
            n.inputs.set("start", Value(0.01));  // 480 frames
            n.inputs.set("offset", Value(0.002)); // 96 frames in
        }
    auto delayed = graph::compile_sound_graph(later).program->render(48000, L.fn());
    REQUIRE(delayed);
    CHECK(delayed->samples[479] == 0.0f);
    CHECK(delayed->samples[480] == doctest::Approx(0.096));
}

TEST_CASE("snd: Sample nodes need a clip name and a loader, and share loaded clips") {
    // No clip typed, a link into the clip pin, no loader, a loader that fails.
    ScriptGraph none = sample_graph("", 1.0, 0.0);
    CHECK(first_error(none).find("choose a clip") != std::string::npos);
    ScriptGraph linked = sample_graph("ramp.wav", 1.0, 0.0);
    const auto num = linked.add_node("snd.number", 0, 100);
    for (auto& n : linked.nodes)
        if (n.type == "snd.sample") {
            CHECK_FALSE(linked.connect(num, "value", n.id, "clip")); // the editor refuses it
            linked.links.push_back({num, "value", n.id, "clip"});    // a hand-edited file
        }
    CHECK_FALSE(graph::compile_sound_graph(linked).ok());
    const auto c = graph::compile_sound_graph(sample_graph("missing.wav", 1.0, 0.0));
    REQUIRE(c.ok());
    CHECK(c.program->render(48000).error().message.find("no sample loader") != std::string::npos);
    RampLoader L;
    auto failed = c.program->render(48000, L.fn());
    REQUIRE_FALSE(failed);
    CHECK(failed.error().message.find("missing.wav") != std::string::npos);

    // Two nodes on the same clip load it once.
    ScriptGraph two = sound_graph(0.01);
    const auto a = two.add_node("snd.sample", 0, 0);
    const auto b = two.add_node("snd.granular", 0, 100);
    two.node(a)->inputs.set("clip", Value(std::string("ramp.wav")));
    two.node(b)->inputs.set("clip", Value(std::string("ramp.wav")));
    const auto add = two.add_node("snd.add", 200, 0);
    REQUIRE(two.connect(a, "signal", add, "a"));
    REQUIRE(two.connect(b, "signal", add, "b"));
    REQUIRE(two.connect(add, "result", output_of(two), "left"));
    L.calls = 0;
    const auto both = graph::compile_sound_graph(two);
    REQUIRE_MESSAGE(both.ok(), both.error_text());
    CHECK(both.program->sample_clips().size() == 1);
    REQUIRE(both.program->render(48000, L.fn()));
    CHECK(L.calls == 1);
}

TEST_CASE("snd: a Granular node makes a steady, deterministic texture from a clip") {
    const graph::SoundSampleLoader tone = [](std::string_view) -> Result<graph::SoundSample> {
        graph::SoundSample s{48000, {}};
        for (int i = 0; i < 48000; ++i) s.samples.push_back(static_cast<float>(0.5 * std::sin(6.283185307 * 220.0 * i / 48000.0)));
        return s;
    };
    ScriptGraph g = sound_graph(1.0);
    const auto gr = g.add_node("snd.granular", 0, 0);
    g.node(gr)->inputs.set("clip", Value(std::string("tone.wav")));
    g.node(gr)->inputs.set("density", Value(40.0));
    g.node(gr)->inputs.set("grain", Value(0.1));
    REQUIRE(g.connect(gr, "signal", output_of(g), "left"));
    const auto c = graph::compile_sound_graph(g);
    REQUIRE_MESSAGE(c.ok(), c.error_text());
    auto s = c.program->render(48000, tone);
    REQUIRE(s);
    // It sounds throughout (after the first grains), stays in range and repeats exactly.
    const std::vector<float> first(s->samples.begin() + 4800, s->samples.begin() + 24000);
    const std::vector<float> last(s->samples.begin() + 24000, s->samples.end());
    CHECK(rms(first) > 0.05);
    CHECK(rms(last) > 0.05);
    CHECK(s->peak < 1.5f);
    CHECK(c.program->render(48000, tone)->samples == s->samples);

    // density 0 is silence.
    g.node(gr)->inputs.set("density", Value(0.0));
    auto silent = graph::compile_sound_graph(g).program->render(48000, tone);
    REQUIRE(silent);
    CHECK(silent->peak == 0.0f);
}
