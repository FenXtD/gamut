// SPDX-License-Identifier: Apache-2.0
// Sound graphs (ADR-2512): library, compiler and the per-sample synthesiser.
#include "gamut/graph/sound_graph.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <map>
#include <set>
#include <unordered_map>
#include <utility>

namespace gamut::graph {

using json::Value;

namespace {

using T = PinType;

enum Op : std::uint16_t {
    kTime, kProgress, kNoteHz,
    kSine, kSaw, kSquare, kTriangle, kNoise,
    kAdsr, kDecay, kRamp,
    kLowpass, kHighpass, kBandpass, kDelay, kDrive,
    kAdd, kSub, kMul, kMix, kMin, kMax, kAbs, kClamp, kMapRange,
    kSample, kGranular,
};

constexpr double kTau = 6.283185307179586;

PinDesc pin(std::string name, double def = 0.0) { return {std::move(name), T::Number, Value(def), {}}; }
PinDesc clip_pin() { return {"clip", T::String, Value(std::string()), {}}; }

struct Library {
    std::vector<NodeDesc> nodes;
    std::unordered_map<std::string, std::vector<Op>> ops; // one op per output
};

Library build() {
    Library L;
    auto node = [&](std::string type, std::string category, std::string title, std::vector<PinDesc> ins,
                    std::vector<std::string> outs, std::vector<Op> ops, std::string tip) {
        std::vector<PinDesc> out_pins;
        for (auto& o : outs) out_pins.push_back({std::move(o), T::Number, {}, {}});
        L.ops[type] = std::move(ops);
        L.nodes.push_back({std::move(type), std::move(category), std::move(title), std::move(tip), NodeKind::Pure, std::move(ins),
                           std::move(out_pins), {}, {}, {}});
    };

    node(std::string(kSoundOutputNode), "Output", "Output", {pin("left"), pin("right"), pin("duration", 1.0), pin("seed", 0.0)}, {},
         {},
         "The sound. left and right are the two channels (leave right unlinked and unset for a mono sound); duration "
         "(0.01..30 s) and seed (for Noise nodes) are typed on the node. Samples outside -1..1 are clipped.");

    // Inputs.
    node("snd.time", "Input", "Time", {}, {"time", "progress"}, {kTime, kProgress},
         "Seconds since the sound started, and progress = time / duration (0..1).");
    node("snd.number", "Input", "Number", {pin("value")}, {"value"}, {kAdd}, "A constant number.");
    node("snd.note", "Input", "Note to Hz", {pin("note", 69.0)}, {"frequency"}, {kNoteHz},
         "The frequency of a MIDI note number (69 = A4 = 440 Hz, 60 = middle C; fractions bend the pitch).");

    // Oscillators.
    node("snd.sine", "Oscillator", "Sine", {pin("frequency", 440.0), pin("amplitude", 1.0)}, {"signal"}, {kSine},
         "A sine wave. The frequency (Hz) may be a signal: link another oscillator to modulate it (FM, vibrato).");
    node("snd.saw", "Oscillator", "Saw", {pin("frequency", 220.0), pin("amplitude", 1.0)}, {"signal"}, {kSaw},
         "A band-limited sawtooth (bright, buzzy; lasers, engines, synth leads).");
    node("snd.square", "Oscillator", "Square", {pin("frequency", 220.0), pin("amplitude", 1.0), pin("width", 0.5)}, {"signal"},
         {kSquare}, "A band-limited pulse wave; width 0.5 is square (hollow, retro), smaller is thinner.");
    node("snd.triangle", "Oscillator", "Triangle", {pin("frequency", 220.0), pin("amplitude", 1.0)}, {"signal"}, {kTriangle},
         "A triangle wave (soft, flute-like).");
    node("snd.noise", "Oscillator", "Noise", {pin("amplitude", 1.0)}, {"signal"}, {kNoise},
         "White noise from the Output's seed (wind, explosions, hits; filter it to shape the colour).");

    // Envelopes.
    node("snd.adsr", "Envelope", "ADSR",
         {pin("attack", 0.01), pin("decay", 0.1), pin("sustain", 0.7), pin("release", 0.3), pin("length", 0.5), pin("start", 0.0)},
         {"envelope"}, {kAdsr},
         "0..1: rises over attack, falls to sustain over decay, holds until length (seconds after start), then fades out "
         "over release. Multiply a signal by it.");
    node("snd.decay", "Envelope", "Decay", {pin("time", 0.2), pin("start", 0.0)}, {"envelope"}, {kDecay},
         "1 at start, then an exponential fade (time = seconds to fall to about 37%): hits, plucks and clicks.");
    node("snd.ramp", "Envelope", "Ramp", {pin("from", 1.0), pin("to", 0.0), pin("start", 0.0), pin("length", 1.0)}, {"value"},
         {kRamp}, "from before start, to after start + length, a straight line between: pitch sweeps and fades.");

    // Filters and effects.
    node("snd.lowpass", "Filter", "Low-pass", {pin("input"), pin("cutoff", 1000.0), pin("resonance", 0.707)}, {"signal"},
         {kLowpass}, "Keeps frequencies below cutoff (Hz, may be a signal for sweeps); resonance (Q) above 1 rings at the cutoff.");
    node("snd.highpass", "Filter", "High-pass", {pin("input"), pin("cutoff", 1000.0), pin("resonance", 0.707)}, {"signal"},
         {kHighpass}, "Keeps frequencies above cutoff (Hz).");
    node("snd.bandpass", "Filter", "Band-pass", {pin("input"), pin("cutoff", 1000.0), pin("resonance", 2.0)}, {"signal"},
         {kBandpass}, "Keeps a band around cutoff (Hz); higher resonance makes it narrower.");
    node("snd.delay", "Effect", "Delay", {pin("input"), pin("time", 0.25), pin("feedback", 0.4), pin("mix", 0.5)}, {"signal"},
         {kDelay},
         "An echo: time in seconds (up to 2; a slowly moving time gives chorus and flanging), feedback -0.95..0.95 for "
         "repeats, mix 0 = dry, 1 = only the echo.");
    node("snd.drive", "Effect", "Drive", {pin("input"), pin("amount", 0.5)}, {"signal"}, {kDrive},
         "Soft saturation, amount 0..1 (0 = clean, 1 = heavily distorted), at about the same loudness.");

    // Samples (ADR-2601).
    node("snd.sample", "Sample", "Sample", {clip_pin(), pin("speed", 1.0), pin("start", 0.0), pin("offset", 0.0), pin("loop", 0.0),
                                            pin("amplitude", 1.0)},
         {"signal"}, {kSample},
         "Plays a recorded clip (mono mix; path relative to this .vsnd) from start seconds, offset seconds into the clip. "
         "speed is the playback rate (2 = an octave up, negative plays backwards; it may be a signal for scratches and "
         "tape stops); loop 1 repeats the clip, 0 plays it once.");
    node("snd.granular", "Sample", "Granular", {clip_pin(), pin("position", 0.5), pin("grain", 0.08), pin("density", 30.0),
                                                pin("pitch", 1.0), pin("jitter", 0.1)},
         {"signal"}, {kGranular},
         "Granular synthesis: density short grains per second (grain seconds long, Hann-windowed) read from position "
         "(0..1 through the clip, +/- jitter at random) at pitch times the clip's speed. A slowly moving position "
         "stretches time; a still one freezes it into a texture. The output is normalised for the grain overlap.");

    // Math.
    const auto binary = [&](std::string type, std::string title, Op op, std::string tip, double a = 0, double b = 0) {
        node(std::move(type), "Math", std::move(title), {pin("a", a), pin("b", b)}, {"result"}, {op}, std::move(tip));
    };
    binary("snd.add", "Add", kAdd, "a + b (mixes two signals)");
    binary("snd.subtract", "Subtract", kSub, "a - b");
    binary("snd.multiply", "Multiply", kMul, "a x b (a signal times an envelope, ring modulation)", 1, 1);
    node("snd.mix", "Math", "Mix", {pin("a"), pin("b"), pin("t", 0.5)}, {"result"}, {kMix}, "a + (b - a) x t (crossfade)");
    binary("snd.min", "Min", kMin, "The smaller of a and b");
    binary("snd.max", "Max", kMax, "The larger of a and b");
    node("snd.abs", "Math", "Abs", {pin("x")}, {"result"}, {kAbs}, "|x| (full-wave rectify)");
    node("snd.clamp", "Math", "Clamp", {pin("value"), pin("min", -1.0), pin("max", 1.0)}, {"result"}, {kClamp},
         "value kept between min and max (hard clip)");
    node("snd.map_range", "Math", "Map Range",
         {pin("value"), pin("in_min", -1.0), pin("in_max", 1.0), pin("out_min", 0.0), pin("out_max", 1.0)}, {"result"}, {kMapRange},
         "Maps value from in_min..in_max to out_min..out_max: turn a -1..1 oscillator into a frequency or cutoff range.");
    return L;
}

const Library& lib() {
    static const Library l = build();
    return l;
}

const NodeDesc* find(std::string_view type) {
    static const auto index = [] {
        std::unordered_map<std::string_view, const NodeDesc*> idx;
        for (const NodeDesc& d : lib().nodes) idx.emplace(d.type, &d);
        return idx;
    }();
    const auto it = index.find(type);
    return it == index.end() ? nullptr : it->second;
}

bool literal_value(const Value& v, float& out) {
    if (!v.is_number() || !std::isfinite(v.as_number())) return false;
    out = v.as_float();
    return true;
}

std::uint64_t splitmix(std::uint64_t x) noexcept {
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

// PolyBLEP residual for a discontinuity at phase 0 (t in [0, 1), dt = phase step).
double blep(double t, double dt) noexcept {
    if (t < dt) {
        t /= dt;
        return t + t - t * t - 1.0;
    }
    if (t > 1.0 - dt) {
        t = (t - 1.0) / dt;
        return t * t + t + t + 1.0;
    }
    return 0.0;
}

} // namespace

// ---- compiler ----

class SoundCompiler {
public:
    explicit SoundCompiler(const ScriptGraph& g) : g_(g) {}

    SoundGraphCompiled run() {
        SoundGraphCompiled out;
        auto program = std::make_shared<SoundProgram>();
        program_ = program.get();
        check();
        if (!has_errors()) emit();
        out.diagnostics = std::move(diags_);
        if (!has_errors(out.diagnostics)) out.program = std::move(program);
        return out;
    }

private:
    void error(std::uint32_t node, std::string pin_name, std::string message) {
        diags_.push_back({GraphDiagnostic::Severity::Error, node, std::move(pin_name), std::move(message)});
    }
    void warning(std::uint32_t node, std::string message) {
        diags_.push_back({GraphDiagnostic::Severity::Warning, node, {}, std::move(message)});
    }
    static bool has_errors(const std::vector<GraphDiagnostic>& d) {
        return std::any_of(d.begin(), d.end(), [](const GraphDiagnostic& x) { return x.severity == GraphDiagnostic::Severity::Error; });
    }
    [[nodiscard]] bool has_errors() const { return has_errors(diags_); }
    static const PinDesc* find_pin(const std::vector<PinDesc>& pins, std::string_view name) {
        for (const PinDesc& p : pins)
            if (p.name == name) return &p;
        return nullptr;
    }

    void check() {
        if (g_.domain != GraphDomain::Sound) {
            error(0, {}, "this is not a sound graph");
            return;
        }
        for (const GraphNode& n : g_.nodes) {
            const NodeDesc* d = find(n.type);
            if (!d) {
                error(n.id, {}, std::format("unknown sound node type '{}'", n.type));
                continue;
            }
            desc_[n.id] = d;
            if (n.type == kSoundOutputNode) outputs_nodes_.push_back(n.id);
        }
        for (const GraphLink& l : g_.links) check_link(l);
        if (outputs_nodes_.empty()) error(0, {}, "the graph needs an Output node");
        for (std::size_t i = 1; i < outputs_nodes_.size(); ++i) error(outputs_nodes_[i], {}, "only one Output node is allowed");
        for (const GraphNode& n : g_.nodes) {
            const auto it = desc_.find(n.id);
            if (it == desc_.end()) continue;
            for (const PinDesc& p : it->second->inputs) {
                if (links_.contains({n.id, p.name})) continue;
                const Value* v = n.inputs.find(p.name);
                if (p.type == T::String) {
                    if (!v || !v->is_string() || v->as_string().empty())
                        error(n.id, p.name, "choose a clip (a path relative to this .vsnd)");
                    continue;
                }
                float tmp = 0;
                if (v && !literal_value(*v, tmp)) error(n.id, p.name, std::format("'{}' must be a finite number", p.name));
            }
        }
        if (has_errors()) return;
        const GraphNode& out = *g_.node(outputs_nodes_.front());
        for (const char* name : {"duration", "seed"})
            if (links_.contains({out.id, name})) error(out.id, name, std::format("'{}' must be typed on the Output node, not linked", name));
        float duration = 1.0f, seed = 0.0f;
        if (const Value* v = out.inputs.find("duration")) (void)literal_value(*v, duration);
        if (const Value* v = out.inputs.find("seed")) (void)literal_value(*v, seed);
        if (!(duration >= 0.01f && duration <= kMaxSoundSeconds))
            error(out.id, "duration", std::format("duration must be between 0.01 and {} seconds", kMaxSoundSeconds));
        if (!(seed >= 0.0f && seed <= 4294967295.0f && std::floor(seed) == seed))
            error(out.id, "seed", "seed must be a whole number from 0 to 4294967295");
        program_->duration_ = duration;
        program_->seed_ = static_cast<std::uint64_t>(seed);
        if (has_errors()) return;
        order_from(out.id);
        for (const GraphNode& n : g_.nodes)
            if (!placed_.contains(n.id) && !has_errors()) warning(n.id, "not connected to the Output node; it is not heard");
    }

    void check_link(const GraphLink& l) {
        const GraphNode* from = g_.node(l.from_node);
        const GraphNode* to = g_.node(l.to_node);
        if (!from || !to) {
            error(from ? l.to_node : l.from_node, {}, "a link points at a node that does not exist");
            return;
        }
        const NodeDesc* fd = find(from->type);
        const NodeDesc* td = find(to->type);
        if (!fd || !td) return;
        const PinDesc* o = find_pin(fd->outputs, l.from_pin);
        const PinDesc* i = find_pin(td->inputs, l.to_pin);
        if (!o) {
            error(l.from_node, l.from_pin, std::format("{} has no output '{}'", fd->title, l.from_pin));
            return;
        }
        if (!i) {
            error(l.to_node, l.to_pin, std::format("{} has no input '{}'", td->title, l.to_pin));
            return;
        }
        if (i->type != o->type) {
            error(l.to_node, l.to_pin, std::format("'{}' takes a clip name typed on the node, not a link", l.to_pin));
            return;
        }
        const std::pair<std::uint32_t, std::string> key{l.to_node, l.to_pin};
        if (links_.contains(key)) error(l.to_node, l.to_pin, "this input has more than one link");
        links_[key] = &l;
    }

    // Post-order from the Output node (iterative; a node on the stack reached again is a loop).
    void order_from(std::uint32_t root) {
        std::map<std::uint32_t, int> state;
        std::vector<std::pair<std::uint32_t, std::size_t>> stack{{root, 0}};
        state[root] = 1;
        while (!stack.empty()) {
            auto& [id, next] = stack.back();
            const NodeDesc& d = *desc_.at(id);
            if (next == d.inputs.size()) {
                state[id] = 2;
                order_.push_back(id);
                placed_.insert(id);
                stack.pop_back();
                continue;
            }
            const auto it = links_.find({id, d.inputs[next++].name});
            if (it == links_.end()) continue;
            const std::uint32_t up = it->second->from_node;
            if (state[up] == 1) {
                error(up, {}, "this node feeds itself through a loop of links (use a Delay's feedback for echoes)");
                return;
            }
            if (state[up] == 0) {
                state[up] = 1;
                stack.emplace_back(up, 0);
            }
        }
    }

    std::uint16_t new_register(float initial = 0) {
        program_->constants_.push_back(initial);
        return static_cast<std::uint16_t>(program_->constants_.size() - 1);
    }

    std::uint16_t input_register(const GraphNode& n, const PinDesc& p) {
        if (p.type == T::String) return 0;
        if (const auto it = links_.find({n.id, p.name}); it != links_.end()) {
            const GraphLink& l = *it->second;
            return outputs_.at({l.from_node, l.from_pin});
        }
        float v = 0;
        const Value* lit = n.inputs.find(p.name);
        if (!(lit && literal_value(*lit, v))) (void)literal_value(p.default_value, v);
        return new_register(v);
    }

    void emit() {
        SoundProgram& P = *program_;
        new_register(); // register 0: silence
        for (std::uint32_t id : order_) {
            const GraphNode& n = *g_.node(id);
            const NodeDesc& d = *desc_.at(id);
            if (n.type == kSoundOutputNode) {
                P.left_ = input_register(n, d.inputs[0]);
                P.stereo_ = links_.contains({n.id, "right"}) || n.inputs.find("right") != nullptr;
                P.right_ = P.stereo_ ? input_register(n, d.inputs[1]) : P.left_;
                continue;
            }
            std::array<std::uint16_t, 6> src{};
            for (std::size_t i = 0; i < d.inputs.size() && i < src.size(); ++i) src[i] = input_register(n, d.inputs[i]);
            const std::vector<Op>& ops = lib().ops.at(n.type);
            for (std::size_t o = 0; o < d.outputs.size(); ++o) {
                if (n.type == "snd.number") {
                    outputs_[{id, d.outputs[o].name}] = src[0];
                    continue;
                }
                const std::uint16_t dst = new_register();
                P.code_.push_back({static_cast<std::uint16_t>(ops[o]), dst, id, src});
                if (ops[o] == kSample || ops[o] == kGranular) P.code_.back().sample = clip_index(n);
                outputs_[{id, d.outputs[o].name}] = dst;
            }
        }
        if (P.code_.size() > kMaxSoundInstructions)
            error(0, {}, std::format("the graph makes {} instructions; the limit is {}", P.code_.size(), kMaxSoundInstructions));
        if (P.constants_.size() > 65535) error(0, {}, "the graph is too large");
        if (P.clips_.size() > kMaxSoundSamples)
            error(0, {}, std::format("the graph plays {} different clips; the limit is {}", P.clips_.size(), kMaxSoundSamples));
    }

    std::uint16_t clip_index(const GraphNode& n) {
        const std::string clip = n.inputs.find("clip")->as_string();
        auto& clips = program_->clips_;
        const auto it = std::find(clips.begin(), clips.end(), clip);
        if (it != clips.end()) return static_cast<std::uint16_t>(it - clips.begin());
        clips.push_back(clip);
        return static_cast<std::uint16_t>(clips.size() - 1);
    }

    const ScriptGraph& g_;
    SoundProgram* program_{nullptr};
    std::vector<GraphDiagnostic> diags_;
    std::map<std::uint32_t, const NodeDesc*> desc_;
    std::map<std::pair<std::uint32_t, std::string>, const GraphLink*> links_;
    std::map<std::pair<std::uint32_t, std::string>, std::uint16_t> outputs_;
    std::vector<std::uint32_t> outputs_nodes_;
    std::vector<std::uint32_t> order_;
    std::set<std::uint32_t> placed_;
};

// ---- synthesiser ----

Result<RenderedSound> SoundProgram::render(std::uint32_t sample_rate, const SoundSampleLoader& loader) const {
    if (sample_rate < 8000 || sample_rate > 192000)
        return make_error(ErrorCode::InvalidArgument, std::format("sample rate {} is outside 8000..192000 Hz", sample_rate));
    std::vector<SoundSample> clips;
    if (!clips_.empty() && !loader)
        return make_error(ErrorCode::InvalidArgument, "the graph plays clips (Sample or Granular nodes) but no sample loader was given");
    for (const std::string& name : clips_) {
        auto loaded = loader(name);
        if (!loaded) return make_error(loaded.error().code, std::format("clip '{}': {}", name, loaded.error().message));
        if (loaded->sample_rate == 0 || loaded->samples.empty())
            return make_error(ErrorCode::ParseError, std::format("clip '{}' has no samples", name));
        clips.push_back(std::move(loaded).value());
    }
    const double rate = sample_rate;
    const auto frames = static_cast<std::uint64_t>(std::llround(duration_ * rate));
    RenderedSound out;
    out.sample_rate = sample_rate;
    out.channels = channels();
    out.samples.resize(frames * out.channels);

    struct Slot {
        double phase{0};
        double ic1{0}, ic2{0};
        std::uint64_t rng{0};
        std::size_t delay_base{0};
        double head{0};      // Sample: read position in clip frames
        bool started{false}; // Sample: passed its start time
        std::vector<std::array<double, 4>> grains; // Granular: {read position, age, length, step}
    };
    std::vector<Slot> slot(code_.size());
    const std::size_t delay_len = static_cast<std::size_t>(std::ceil(kMaxSoundDelaySeconds * rate)) + 4;
    std::size_t delays = 0;
    for (std::size_t i = 0; i < code_.size(); ++i) {
        if (code_[i].op == kNoise) slot[i].rng = splitmix(seed_ ^ (static_cast<std::uint64_t>(code_[i].node) << 32)) | 1u;
        if (code_[i].op == kDelay) slot[i].delay_base = delay_len * delays++;
        if (code_[i].op == kGranular) {
            slot[i].rng = splitmix(seed_ ^ 0xA5A5ull ^ (static_cast<std::uint64_t>(code_[i].node) << 32)) | 1u;
            slot[i].grains.reserve(kMaxSoundGrains);
        }
    }
    std::vector<float> delay(delay_len * delays, 0.0f);
    std::size_t write = 0; // shared write position in every delay line
    std::vector<float> r = constants_;
    const double nyquist = 0.49 * rate;

    const auto finite = [](double v) { return std::isfinite(v) ? v : 0.0; };
    const auto step = [&](double f) { return std::min(std::fabs(finite(f)) / rate, 0.5); };
    // Linear interpolation into a clip; outside it is silence.
    const auto read = [](const std::vector<float>& c, double pos) -> double {
        if (!(pos >= 0.0)) return 0.0;
        const auto i0 = static_cast<std::size_t>(pos);
        if (i0 >= c.size()) return 0.0;
        const double frac = pos - static_cast<double>(i0);
        const double b = i0 + 1 < c.size() ? c[i0 + 1] : 0.0;
        return c[i0] * (1.0 - frac) + b * frac;
    };
    for (std::uint64_t s = 0; s < frames; ++s) {
        const double t = static_cast<double>(s) / rate;
        for (std::size_t k = 0; k < code_.size(); ++k) {
            const Instr& in = code_[k];
            Slot& st = slot[k];
            const auto a = [&](std::size_t i) { return static_cast<double>(r[in.src[i]]); };
            double v = 0;
            switch (static_cast<Op>(in.op)) {
            case kTime: v = t; break;
            case kProgress: v = duration_ > 0 ? t / duration_ : 0.0; break;
            case kNoteHz: v = 440.0 * std::exp2((a(0) - 69.0) / 12.0); break;
            case kSine:
            case kSaw:
            case kSquare:
            case kTriangle: {
                const double dt = step(a(0));
                const double p = st.phase;
                switch (static_cast<Op>(in.op)) {
                case kSine: v = std::sin(kTau * p); break;
                case kSaw: v = 2.0 * p - 1.0 - (dt > 0 ? blep(p, dt) : 0.0); break;
                case kSquare: {
                    const double w = std::clamp(finite(a(2)), 0.01, 0.99);
                    v = p < w ? 1.0 : -1.0;
                    if (dt > 0) v += blep(p, dt) - blep(std::fmod(p + 1.0 - w, 1.0), dt);
                    break;
                }
                default: v = 1.0 - 4.0 * std::fabs(p - 0.5); break;
                }
                v *= a(1);
                st.phase = std::fmod(p + (a(0) < 0 ? 1.0 - dt : dt), 1.0);
                break;
            }
            case kNoise: {
                st.rng ^= st.rng << 13;
                st.rng ^= st.rng >> 7;
                st.rng ^= st.rng << 17;
                v = (static_cast<double>(st.rng >> 11) * (1.0 / 9007199254740992.0) * 2.0 - 1.0) * a(0);
                break;
            }
            case kAdsr: {
                const double attack = std::max(a(0), 0.0), dec = std::max(a(1), 0.0), sus = std::clamp(a(2), 0.0, 1.0);
                const double rel = std::max(a(3), 0.0), len = std::max(a(4), 0.0), tau = t - a(5);
                const auto held = [&](double x) {
                    if (x < attack) return x / attack;
                    if (x < attack + dec) return 1.0 - (1.0 - sus) * (x - attack) / dec;
                    return sus;
                };
                if (tau < 0) v = 0;
                else if (tau <= len) v = held(tau);
                else v = rel > 0 ? held(len) * std::max(0.0, 1.0 - (tau - len) / rel) : 0.0;
                break;
            }
            case kDecay: {
                const double tau = t - a(1);
                v = tau < 0 ? 0.0 : (a(0) > 0 ? std::exp(-tau / a(0)) : (tau == 0 ? 1.0 : 0.0));
                break;
            }
            case kRamp: {
                const double len = a(3);
                const double x = len > 0 ? std::clamp((t - a(2)) / len, 0.0, 1.0) : (t >= a(2) ? 1.0 : 0.0);
                v = a(0) + (a(1) - a(0)) * x;
                break;
            }
            case kLowpass:
            case kHighpass:
            case kBandpass: {
                // Topology-preserving state-variable filter (Simper): stable under fast cutoff changes.
                const double fc = std::clamp(finite(a(1)), 10.0, nyquist);
                const double q = std::clamp(finite(a(2)), 0.1, 20.0);
                const double g = std::tan(kTau * 0.5 * fc / rate), kq = 1.0 / q;
                const double a1 = 1.0 / (1.0 + g * (g + kq)), a2 = g * a1, a3 = g * a2;
                const double x = finite(a(0));
                const double v3 = x - st.ic2;
                const double v1 = a1 * st.ic1 + a2 * v3;
                const double v2 = st.ic2 + a2 * st.ic1 + a3 * v3;
                st.ic1 = 2.0 * v1 - st.ic1;
                st.ic2 = 2.0 * v2 - st.ic2;
                v = in.op == kLowpass ? v2 : in.op == kBandpass ? v1 : x - kq * v1 - v2;
                break;
            }
            case kDelay: {
                float* line = delay.data() + st.delay_base;
                const double d = std::clamp(finite(a(1)) * rate, 1.0, static_cast<double>(delay_len - 2));
                double rp = static_cast<double>(write) - d;
                if (rp < 0) rp += static_cast<double>(delay_len);
                const auto i0 = static_cast<std::size_t>(rp);
                const double frac = rp - static_cast<double>(i0);
                const double y = line[i0 % delay_len] * (1.0 - frac) + line[(i0 + 1) % delay_len] * frac;
                const double x = finite(a(0));
                const double fb = std::clamp(finite(a(2)), -0.95, 0.95);
                line[write] = static_cast<float>(x + fb * y);
                const double mix = std::clamp(finite(a(3)), 0.0, 1.0);
                v = x * (1.0 - mix) + y * mix;
                break;
            }
            case kDrive: {
                const double gain = 1.0 + 19.0 * std::clamp(finite(a(1)), 0.0, 1.0);
                v = std::tanh(gain * finite(a(0))) / std::tanh(gain);
                break;
            }
            case kAdd: v = a(0) + a(1); break;
            case kSub: v = a(0) - a(1); break;
            case kMul: v = a(0) * a(1); break;
            case kMix: v = a(0) + (a(1) - a(0)) * a(2); break;
            case kMin: v = std::min(a(0), a(1)); break;
            case kMax: v = std::max(a(0), a(1)); break;
            case kAbs: v = std::fabs(a(0)); break;
            case kClamp: v = std::min(std::max(a(0), a(1)), a(2)); break;
            case kMapRange: {
                const double span = a(2) - a(1);
                v = span == 0 ? a(3) : a(3) + (a(0) - a(1)) / span * (a(4) - a(3));
                break;
            }
            case kSample: {
                const SoundSample& clip = clips[in.sample];
                const double len = static_cast<double>(clip.samples.size());
                const double ratio = static_cast<double>(clip.sample_rate) / rate;
                const bool loop = a(4) >= 0.5;
                if (!st.started) {
                    if (t < a(2)) break;
                    st.started = true;
                    st.head = std::max(0.0, finite(a(3))) * clip.sample_rate;
                    if (loop) st.head = std::fmod(st.head, len);
                }
                v = read(clip.samples, st.head) * a(5);
                st.head += std::clamp(finite(a(1)), -16.0, 16.0) * ratio;
                if (loop) {
                    st.head = std::fmod(st.head, len);
                    if (st.head < 0) st.head += len;
                }
                break;
            }
            case kGranular: {
                const SoundSample& clip = clips[in.sample];
                const double len = static_cast<double>(clip.samples.size());
                const double density = std::clamp(finite(a(3)), 0.0, 1000.0);
                const double grain = std::clamp(finite(a(2)), 0.002, 2.0);
                const auto uniform = [&] {
                    st.rng ^= st.rng << 13;
                    st.rng ^= st.rng >> 7;
                    st.rng ^= st.rng << 17;
                    return static_cast<double>(st.rng >> 11) * (1.0 / 9007199254740992.0);
                };
                st.phase += density / rate;
                while (st.phase >= 1.0) {
                    st.phase -= 1.0;
                    if (st.grains.size() >= kMaxSoundGrains) continue;
                    const double jitter = std::clamp(finite(a(5)), 0.0, 1.0);
                    const double pos = std::clamp(finite(a(1)) + jitter * (uniform() - 0.5), 0.0, 1.0);
                    const double step_clip = std::clamp(finite(a(4)), -16.0, 16.0) * clip.sample_rate / rate;
                    st.grains.push_back({pos * len, 0.0, grain * rate, step_clip});
                }
                double sum = 0;
                for (std::size_t g = 0; g < st.grains.size();) {
                    auto& gr = st.grains[g];
                    const double w = 0.5 - 0.5 * std::cos(kTau * gr[1] / gr[2]);
                    sum += w * read(clip.samples, gr[0]);
                    gr[0] += gr[3];
                    gr[1] += 1.0;
                    if (gr[1] >= gr[2]) {
                        gr = st.grains.back();
                        st.grains.pop_back();
                    } else {
                        ++g;
                    }
                }
                // Hann grains average 0.5, so density x grain x 0.5 grains overlap on average.
                v = sum / std::max(1.0, density * grain * 0.5);
                break;
            }
            }
            r[in.dst] = static_cast<float>(finite(v));
        }
        if (delays) write = (write + 1) % delay_len;
        const auto put = [&](std::size_t index, float x) {
            if (!std::isfinite(x)) x = 0;
            out.peak = std::max(out.peak, std::fabs(x));
            if (std::fabs(x) > 1.0f) {
                ++out.clipped;
                x = std::clamp(x, -1.0f, 1.0f);
            }
            out.samples[index] = x;
        };
        if (out.channels == 2) {
            put(2 * s, r[left_]);
            put(2 * s + 1, r[right_]);
        } else {
            put(s, r[left_]);
        }
    }
    return out;
}

// ---- public API ----

std::span<const NodeDesc> sound_node_library() { return lib().nodes; }

std::vector<GraphDiagnostic> validate_sound_graph(const ScriptGraph& graph) { return SoundCompiler(graph).run().diagnostics; }

SoundGraphCompiled compile_sound_graph(const ScriptGraph& graph) { return SoundCompiler(graph).run(); }

std::string SoundGraphCompiled::error_text() const {
    std::string out;
    for (const auto& d : diagnostics) {
        if (d.severity != GraphDiagnostic::Severity::Error) continue;
        if (!out.empty()) out += "\n";
        out += d.node ? std::format("node {}: {}", d.node, d.message) : d.message;
    }
    return out;
}

Result<std::shared_ptr<const SoundProgram>> compile_sound_graph_text(std::string_view text) {
    auto parsed = parse_graph(text);
    if (!parsed) return std::move(parsed).error();
    if (parsed->domain != GraphDomain::Sound)
        return make_error(ErrorCode::InvalidArgument, "not a sound graph (\"domain\" must be \"sound\")");
    SoundGraphCompiled c = compile_sound_graph(*parsed);
    if (!c.ok()) return make_error(ErrorCode::InvalidArgument, c.error_text());
    return std::move(c.program);
}

Result<RenderedSound> render_sound_graph_text(std::string_view text, std::uint32_t sample_rate, const SoundSampleLoader& loader) {
    auto program = compile_sound_graph_text(text);
    if (!program) return std::move(program).error();
    return (*program)->render(sample_rate, loader);
}

ScriptGraph starter_sound_graph() {
    ScriptGraph g;
    g.domain = GraphDomain::Sound;
    const std::uint32_t pitch = g.add_node("snd.ramp", 0.0f, 0.0f);
    g.node(pitch)->inputs.set("from", Value(1400.0));
    g.node(pitch)->inputs.set("to", Value(180.0));
    g.node(pitch)->inputs.set("length", Value(0.3));
    const std::uint32_t saw = g.add_node("snd.saw", 260.0f, 0.0f);
    g.node(saw)->inputs.set("amplitude", Value(0.4));
    const std::uint32_t sweep = g.add_node("snd.ramp", 260.0f, 180.0f);
    g.node(sweep)->inputs.set("from", Value(6000.0));
    g.node(sweep)->inputs.set("to", Value(400.0));
    g.node(sweep)->inputs.set("length", Value(0.3));
    const std::uint32_t filter = g.add_node("snd.lowpass", 520.0f, 0.0f);
    g.node(filter)->inputs.set("resonance", Value(2.0));
    const std::uint32_t env = g.add_node("snd.adsr", 520.0f, 200.0f);
    g.node(env)->inputs.set("attack", Value(0.005));
    g.node(env)->inputs.set("decay", Value(0.25));
    g.node(env)->inputs.set("sustain", Value(0.0));
    g.node(env)->inputs.set("length", Value(0.3));
    const std::uint32_t amp = g.add_node("snd.multiply", 780.0f, 60.0f);
    const std::uint32_t out = g.add_node(std::string(kSoundOutputNode), 1040.0f, 60.0f);
    g.node(out)->inputs.set("duration", Value(0.4));
    (void)g.connect(pitch, "value", saw, "frequency");
    (void)g.connect(saw, "signal", filter, "input");
    (void)g.connect(sweep, "value", filter, "cutoff");
    (void)g.connect(filter, "signal", amp, "a");
    (void)g.connect(env, "envelope", amp, "b");
    (void)g.connect(amp, "result", out, "left");
    return g;
}

} // namespace gamut::graph
