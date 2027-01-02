// SPDX-License-Identifier: Apache-2.0
// MIMIC Human (ADR-0610): MetaHuman-style pinned-measurement body solve.
//
// Variables: the 20 body and 5 hand identity components of MHR's statistical space (unit
// variance) and, optionally, nine symmetric skeletal proportion groups (prior sigma = a quarter
// of MHR's validated range). Each Gauss-Newton step takes the minimum-norm change in those
// whitened variables that meets the linearised pinned measurements:
//     y' = y0 + J^T (J J^T + mu I)^-1 (r + J (y - y0)),   r = target - measured
// so unpinned measurements land on their most probable values given the pinned ones. The
// Jacobian is measured by finite differences on generate() + measure(), so the solve sees the
// same tape measurements the user does. Uses only the public anatomy API.
#include "gamut/anatomy/mimic.hpp"
#include "measure_internal.hpp"

#include <algorithm>
#include <cmath>
#include <string>
#include <tuple>
#include <vector>

namespace gamut::anatomy::mimic {

namespace {

constexpr std::string_view kMeasureNames[kMeasureCount] = {
    "height", "chest", "waist", "hips", "neck", "shoulder_width", "upper_arm", "wrist", "thigh", "calf", "ankle",
    "arm_length", "inside_leg", "torso_length",
};

constexpr float kIdentityLimit = 3.0f;

struct Var {
    int identity{-1};           // identity component, or -1
    std::vector<int> props;     // proportion indices moved together (symmetric groups)
    float sigma{1.0f}, lo{-kIdentityLimit}, hi{kIdentityLimit};
    int girth{-1};              // local girth (Girth), or -1
};

std::vector<Var> variables(bool with_proportions) {
    std::vector<Var> v;
    for (int i = 0; i < 20; ++i) v.push_back(Var{i, {}, 1.0f, -kIdentityLimit, kIdentityLimit});
    for (int i = 40; i < 45; ++i) v.push_back(Var{i, {}, 1.0f, -kIdentityLimit, kIdentityLimit});
    if (!with_proportions) return v;
    static constexpr std::string_view groups[][2] = {
        {"spine_length", {}}, {"neck_length", {}}, {"shoulder_width", {}}, {"uparms", {}}, {"lowarms", {}},
        {"hip_width", {}},    {"uplegs", {}},      {"lowlegs", {}},        {"l_hands", "r_hands"},
    };
    const auto list = proportions();
    for (const auto& g : groups) {
        Var var;
        for (const std::string_view n : g) {
            if (n.empty()) continue;
            const int i = proportion_index(n);
            if (i >= 0) var.props.push_back(i);
        }
        if (var.props.empty()) continue;
        const ProportionInfo& pi = list[std::size_t(var.props.front())];
        if (!(pi.max > pi.min)) continue;
        var.lo = pi.min;
        var.hi = pi.max;
        var.sigma = (pi.max - pi.min) * 0.25f;
        v.push_back(std::move(var));
    }
    // The local limb girths: MHR's identity cannot change a calf or an upper arm alone, so a
    // pinned limb girth would otherwise drag the whole body along.
    for (const Girth g : {Girth::Neck, Girth::UpperArm, Girth::Wrist, Girth::Thigh, Girth::Calf, Girth::Ankle}) {
        Var var;
        var.girth = int(g);
        var.sigma = 0.1f;
        var.lo = -0.3f;
        var.hi = 0.5f;
        v.push_back(std::move(var));
    }
    return v;
}

float get(const Params& p, const Var& v) {
    if (v.girth >= 0) return p.girth[std::size_t(v.girth)];
    return v.identity >= 0 ? p.identity[std::size_t(v.identity)] : p.proportions[std::size_t(v.props.front())];
}
void set(Params& p, const Var& v, float x) {
    x = std::clamp(x, v.lo, v.hi);
    if (v.girth >= 0) p.girth[std::size_t(v.girth)] = x;
    if (v.identity >= 0) p.identity[std::size_t(v.identity)] = x;
    for (const int i : v.props) p.proportions[std::size_t(i)] = x;
}

// Solves A x = b for a small dense symmetric positive definite A (k x k, row-major) by
// Gaussian elimination with partial pivoting.
std::vector<double> solve_dense(std::vector<double> A, std::vector<double> b) {
    const std::size_t k = b.size();
    for (std::size_t c = 0; c < k; ++c) {
        std::size_t piv = c;
        for (std::size_t r = c + 1; r < k; ++r)
            if (std::fabs(A[r * k + c]) > std::fabs(A[piv * k + c])) piv = r;
        if (std::fabs(A[piv * k + c]) < 1e-18) continue;
        if (piv != c) {
            for (std::size_t j = 0; j < k; ++j) std::swap(A[c * k + j], A[piv * k + j]);
            std::swap(b[c], b[piv]);
        }
        for (std::size_t r = c + 1; r < k; ++r) {
            const double f = A[r * k + c] / A[c * k + c];
            for (std::size_t j = c; j < k; ++j) A[r * k + j] -= f * A[c * k + j];
            b[r] -= f * b[c];
        }
    }
    std::vector<double> x(k, 0.0);
    for (std::size_t c = k; c-- > 0;) {
        double s = b[c];
        for (std::size_t j = c + 1; j < k; ++j) s -= A[c * k + j] * x[j];
        x[c] = std::fabs(A[c * k + c]) < 1e-18 ? 0.0 : s / A[c * k + c];
    }
    return x;
}

// Central-difference Jacobian of every measurement at the mean body, in variables(true) order
// (row = Measure, cm per sigma); derived once with the slider directions.
const std::vector<double>& mean_jacobian();

} // namespace

std::string_view measure_name(Measure m) noexcept {
    const auto i = std::size_t(m);
    return i < kMeasureCount ? kMeasureNames[i] : std::string_view{};
}

float measurement(const Measurements& m, Measure which) noexcept {
    switch (which) {
    case Measure::Height: return m.height_cm;
    case Measure::Chest: return m.chest_cm;
    case Measure::Waist: return m.waist_cm;
    case Measure::Hips: return m.hips_cm;
    case Measure::Neck: return m.neck_cm;
    case Measure::ShoulderWidth: return m.shoulder_width_cm;
    case Measure::UpperArm: return m.upper_arm_cm;
    case Measure::Wrist: return m.wrist_cm;
    case Measure::Thigh: return m.thigh_cm;
    case Measure::Calf: return m.calf_cm;
    case Measure::Ankle: return m.ankle_cm;
    case Measure::ArmLength: return m.arm_length_cm;
    case Measure::InsideLeg: return m.inside_leg_cm;
    case Measure::TorsoLength: return m.torso_length_cm;
    }
    return 0.0f;
}

SolveResult solve(std::span<const Constraint> pinned, const Params& start, const SolveOptions& options) {
    SolveResult out;
    Params p = start;
    // Pinned height is exact through uniform scale; the solve meets the rest at that height.
    std::vector<Constraint> pins;
    bool height_pinned = false;
    for (const Constraint& c : pinned) {
        if (!std::isfinite(c.target_cm) || std::size_t(c.measure) >= kMeasureCount) continue;
        if (c.measure == Measure::Height) {
            p.height_cm = c.target_cm;
            height_pinned = true;
            continue;
        }
        bool dup = false;
        for (Constraint& q : pins)
            if (q.measure == c.measure) {
                q.target_cm = c.target_cm; // the last pin of a measurement wins
                dup = true;
            }
        if (!dup) pins.push_back(c);
    }
    if (!height_pinned && !options.anchor_to_start) p.height_cm = 0.0f;

    const std::vector<Var> vars = variables(options.proportions);
    const std::size_t n = vars.size(), k = pins.size();
    std::vector<double> y(n), y0(n);
    for (std::size_t i = 0; i < n; ++i) {
        y0[i] = options.anchor_to_start ? double(get(start, vars[i])) / vars[i].sigma : 0.0;
        y[i] = double(get(start, vars[i])) / vars[i].sigma;
        if (!options.anchor_to_start) y[i] = y0[i]; // MetaHuman: the pins define the body
        set(p, vars[i], float(y[i] * vars[i].sigma));
    }

    // Only the pinned rows are measured while iterating, on MIMIC's exact weld (a fraction of a
    // full measure); the result reports a full measure() of the final body.
    std::uint32_t mask = 0;
    for (const Constraint& c : pins) mask |= 1u << unsigned(c.measure);
    const auto measure_pins = [&](const Params& q) { return detail::measure_rows(detail::mimic_generate_skin(q), mask, detail::mimic_weld()); };
    // A local girth only moves its own tape, so it is free only when that tape is pinned.
    std::vector<char> frozen(n, 0);
    for (std::size_t i = 0; i < n; ++i) {
        if (vars[i].girth < 0) continue;
        static constexpr std::pair<Girth, Measure> kTape[] = {
            {Girth::Neck, Measure::Neck},   {Girth::UpperArm, Measure::UpperArm}, {Girth::Wrist, Measure::Wrist},
            {Girth::Thigh, Measure::Thigh}, {Girth::Calf, Measure::Calf},         {Girth::Ankle, Measure::Ankle},
        };
        frozen[i] = 1;
        for (const auto& [g, tape] : kTape)
            if (vars[i].girth == int(g) && (mask >> unsigned(tape)) & 1u) frozen[i] = 0;
    }
    const auto residual = [&](const Params& q, std::vector<double>& r, Measurements& m) {
        m = measure_pins(q);
        double worst = 0;
        for (std::size_t c = 0; c < k; ++c) {
            r[c] = double(pins[c].target_cm) - double(measurement(m, pins[c].measure));
            worst = std::max(worst, std::fabs(r[c]));
        }
        return worst;
    };
    const auto sumsq = [](const std::vector<double>& r) {
        double s = 0;
        for (const double x : r) s += x * x;
        return s;
    };

    std::vector<double> r(k), rt(k);
    Measurements m, mt;
    double worst = residual(p, r, m);
    // Forward-difference Jacobian in whitened variables (cm per sigma).
    std::vector<double> J(k * n);
    const auto jacobian = [&] {
        constexpr double h = 0.05;
        for (std::size_t i = 0; i < n; ++i) {
            if (frozen[i]) continue;
            Params q = p;
            const double hi = double(vars[i].hi / vars[i].sigma);
            const double use = y[i] + h <= hi ? h : -h; // at the upper limit, step down
            set(q, vars[i], float((y[i] + use) * vars[i].sigma));
            const Measurements mq = measure_pins(q);
            for (std::size_t c = 0; c < k; ++c)
                J[c * n + i] = (double(measurement(mq, pins[c].measure)) - double(measurement(m, pins[c].measure))) / use;
        }
    };
    const auto freeze = [&] {
        for (std::size_t c = 0; c < k; ++c)
            for (std::size_t i = 0; i < n; ++i)
                if (frozen[i]) J[c * n + i] = 0.0;
    };
    int it = 0;
    bool fresh = false;
    if (k > 0 && worst > options.tolerance_cm) {
        // Start from the mean body's Jacobian when the variables match (Broyden refines it and a
        // stalled step falls back to a fresh one), else measure one here.
        const std::vector<double>& mj = mean_jacobian();
        if (options.proportions && mj.size() == kMeasureCount * n) {
            for (std::size_t c = 0; c < k; ++c)
                for (std::size_t i = 0; i < n; ++i) J[c * n + i] = mj[std::size_t(pins[c].measure) * n + i];
        } else {
            jacobian();
            fresh = true;
        }
        freeze();
    }
    for (; it < options.max_iterations && k > 0 && worst > options.tolerance_cm; ++it) {
        // y' = y0 + J^T (J J^T + mu I)^-1 (r + J (y - y0)), over the free variables. A variable
        // at a limit that the step would push further out is held for this step (active set),
        // otherwise clamping it would silently cancel the step's effect on the other pins.
        std::vector<char> held(n, 0);
        std::vector<double> target(n);
        for (int pass = 0; pass < 4; ++pass) {
            std::vector<double> rhs(k), A(k * k);
            for (std::size_t c = 0; c < k; ++c) {
                double sum = r[c];
                for (std::size_t i = 0; i < n; ++i)
                    if (!held[i]) sum += J[c * n + i] * (y[i] - y0[i]);
                rhs[c] = sum;
                for (std::size_t d = 0; d < k; ++d) {
                    double v = 0;
                    for (std::size_t i = 0; i < n; ++i)
                        if (!held[i]) v += J[c * n + i] * J[d * n + i];
                    A[c * k + d] = v + (c == d ? 1e-4 : 0.0);
                }
            }
            const std::vector<double> lam = solve_dense(A, rhs);
            bool changed = false;
            for (std::size_t i = 0; i < n; ++i) {
                if (held[i]) {
                    target[i] = y[i];
                    continue;
                }
                double sum = y0[i];
                for (std::size_t c = 0; c < k; ++c) sum += J[c * n + i] * lam[c];
                target[i] = sum;
                const double lo = double(vars[i].lo / vars[i].sigma), hi = double(vars[i].hi / vars[i].sigma);
                if ((target[i] > hi && y[i] >= hi - 1e-6) || (target[i] < lo && y[i] <= lo + 1e-6)) {
                    held[i] = 1;
                    changed = true;
                }
            }
            if (!changed) break;
        }
        // Backtrack if the full step overshoots (the measurements are only piecewise smooth).
        bool improved = false;
        std::vector<double> yt(n);
        for (double t = 1.0; t > 0.1; t *= 0.5) {
            Params q = p;
            for (std::size_t i = 0; i < n; ++i) {
                yt[i] = std::clamp(y[i] + t * (target[i] - y[i]), double(vars[i].lo / vars[i].sigma), double(vars[i].hi / vars[i].sigma));
                set(q, vars[i], float(yt[i] * vars[i].sigma));
            }
            const double w = residual(q, rt, mt);
            // Accept on the sum of squares: a minimum-norm step for several pins can lower the
            // total error while one residual grows a little.
            if (sumsq(rt) < sumsq(r)) {
                // Broyden rank-1 update of J from the observed change, so later iterations cost
                // one evaluation instead of a fresh Jacobian.
                double dd = 0;
                for (std::size_t i = 0; i < n; ++i) dd += (yt[i] - y[i]) * (yt[i] - y[i]);
                if (dd > 1e-12) {
                    for (std::size_t c = 0; c < k; ++c) {
                        double pred = 0;
                        for (std::size_t i = 0; i < n; ++i) pred += J[c * n + i] * (yt[i] - y[i]);
                        const double dm = (r[c] - rt[c]) - pred; // measured change minus predicted
                        for (std::size_t i = 0; i < n; ++i) J[c * n + i] += dm * (yt[i] - y[i]) / dd;
                    }
                }
                p = q;
                y = yt;
                r = rt;
                m = mt;
                worst = w;
                improved = true;
                break;
            }
        }
        if (improved) {
            fresh = false;
            continue;
        }
        if (fresh) break; // a fresh Jacobian made no progress: as close as the space allows
        jacobian();
        freeze();
        fresh = true;
    }
    out.params = p;
    out.achieved = measure(generate(p));
    out.iterations = it;
    out.worst_error_cm = float(worst);
    out.converged = worst <= options.tolerance_cm;
    return out;
}

} // namespace gamut::anatomy::mimic

// ---- Character Creator sliders ----------------------------------------------------------

namespace gamut::anatomy::mimic {

namespace {

constexpr SliderInfo kSliders[kSliderCount] = {
    {"frame", "Frame (feminine to masculine)", "Body", "", -1, 1},
    {"fullness", "Fullness", "Body", "", -1, 1},
    {"muscle", "Muscle", "Body", "", -1, 1},
    {"bust", "Bust", "Body", "", -1, 1},
    {"seat", "Seat", "Body", "", -1, 1},
    {"torso_depth", "Torso depth", "Body", "", -1, 1},
    {"knees", "Knees", "Body", "", -1, 1},
    {"chest", "Chest", "Measurements", "cm", -15, 15},
    {"waist", "Waist", "Measurements", "cm", -15, 15},
    {"hips", "Hips", "Measurements", "cm", -15, 15},
    {"neck", "Neck", "Measurements", "cm", -5, 5},
    {"shoulder_width", "Shoulder width", "Measurements", "cm", -4, 4},
    {"upper_arm", "Upper arm", "Measurements", "cm", -8, 8},
    {"wrist", "Wrist", "Measurements", "cm", -3, 3},
    {"thigh", "Thigh", "Measurements", "cm", -10, 10},
    {"calf", "Calf", "Measurements", "cm", -6, 6},
    {"ankle", "Ankle", "Measurements", "cm", -4, 4},
    {"arm_length", "Arm length", "Measurements", "cm", -8, 8},
    {"inside_leg", "Inside leg", "Measurements", "cm", -8, 8},
    {"torso_length", "Torso length", "Measurements", "cm", -6, 6},
    {"hand_size", "Hand size", "Lengths", "%", -12, 14},
    {"foot_length", "Foot length", "Lengths", "cm", -0.95f, 0.95f},
    {"thumb_length", "Thumb length", "Lengths", "cm", -0.75f, 0.75f},
    {"index_length", "Index finger length", "Lengths", "cm", -0.75f, 0.75f},
    {"middle_length", "Middle finger length", "Lengths", "cm", -0.75f, 0.75f},
    {"ring_length", "Ring finger length", "Lengths", "cm", -0.75f, 0.75f},
    {"pinky_length", "Little finger length", "Lengths", "cm", -0.75f, 0.75f},
    {"forearm", "Forearm", "Measurements", "%", -20, 20},
    {"upper_arm_side", "Upper arm, left minus right", "Asymmetry", "cm", -4, 4},
    {"forearm_side", "Forearm, left minus right", "Asymmetry", "%", -10, 10},
    {"thigh_side", "Thigh, left minus right", "Asymmetry", "cm", -5, 5},
    {"calf_side", "Calf, left minus right", "Asymmetry", "cm", -4, 4},
    {"hand_side", "Hand size, left minus right", "Asymmetry", "%", -8, 8},
    {"face_character", "Face (feminine to masculine)", "Body", "", -1, 1},
    {"areola", "Areola size", "Detail", "", -1, 1},
    {"nipple", "Nipple projection", "Detail", "", -1, 1},
    {"navel", "Navel depth", "Detail", "", -1, 1},
    {"landmarks", "Bony landmarks", "Detail", "", -1, 1},
    {"belly", "Lower belly", "Body", "", -1, 1},
    {"ptosis", "Breast ptosis", "Detail", "", -1, 1},
};
constexpr std::size_t kFirstMeasureSlider = std::size_t(Slider::Chest);

struct Term {
    int index;
    float weight;
};
// Humanoit's identity mapping for the Body sliders (third_party/humanoit, MIT:
// src/body/parameters.js, configure()). Fullness is asymmetric there (2.48 when thinner).
constexpr Term kFrame[] = {{1, -1.74f}, {4, 0.68f}, {20, 0.8f}, {21, -0.25f}, {22, -0.21f}, {23, 0.3f}};
constexpr Term kFullness[] = {{7, -0.19f}, {20, 0.25f}, {21, -0.14f}, {24, 0.31f}};
constexpr Term kMuscle[] = {{0, -0.2f}, {1, -0.39f}, {2, -0.64f}, {3, -0.32f}, {5, 0.49f},
                            {6, -0.71f}, {9, 0.19f}, {11, 0.36f}, {20, 0.16f}};
constexpr Term kBust[] = {{2, 0.27f}, {4, -0.46f}};
constexpr Term kSeat[] = {{3, -0.46f}, {12, 0.21f}};
constexpr Term kDepth[] = {{2, 0.39f}, {5, -0.28f}};
constexpr Term kKnees[] = {{8, 0.39f}};

struct Direction {
    std::array<float, kIdentityCount> identity{};
    std::array<float, kProportionCount> proportions{};
};

struct Directions {
    std::array<Direction, kMeasureCount> measure; // index by Measure; Height unused
    std::vector<double> jacobian;                 // see mean_jacobian()
};

bool uses_local_girth(Measure m) {
    return m == Measure::Neck || m == Measure::UpperArm || m == Measure::Wrist || m == Measure::Thigh ||
           m == Measure::Calf || m == Measure::Ankle;
}

bool is_length(std::size_t m) {
    const auto x = Measure(m);
    return x == Measure::ShoulderWidth || x == Measure::ArmLength || x == Measure::InsideLeg || x == Measure::TorsoLength;
}

// d(measurement)/d(variable) at the mean body (natural height), central differences. Then, per
// measurement, the minimum-norm whitened change that moves it 1 cm and holds the others:
//  - girths (chest .. ankle) move only identity components and hold all 13 other measurements,
//    height included, so a girth slider never changes a bone length;
//  - lengths (shoulder width, arm, inside leg, torso) move only the skeletal proportions and
//    hold the other lengths; height follows (Params::height_cm still pins it). Shoulder width
//    also uses identity to hold the girths.
Directions derive_directions() {
    const std::vector<Var> vars = variables(true);
    const std::size_t n = vars.size(), k = kMeasureCount;
    std::vector<double> J(k * n);
    constexpr double h = 0.25; // in sigma; the tape measurements are piecewise smooth
    for (std::size_t i = 0; i < n; ++i) {
        Params a, b;
        const double step = std::min(h, double(vars[i].hi / vars[i].sigma));
        set(a, vars[i], float(step * vars[i].sigma));
        set(b, vars[i], float(-step * vars[i].sigma));
        const Measurements ma = measure(detail::mimic_generate_skin(a)), mb = measure(detail::mimic_generate_skin(b));
        for (std::size_t c = 0; c < k; ++c)
            J[c * n + i] = (double(measurement(ma, Measure(c))) - double(measurement(mb, Measure(c)))) / (2 * step);
    }
    Directions out;
    out.jacobian = J;
    for (std::size_t m = 1; m < k; ++m) {
        if (uses_local_girth(Measure(m))) continue; // see from_sliders()
        const bool length = is_length(m);
        std::vector<std::size_t> cols, rows{m};
        for (std::size_t i = 0; i < n; ++i) {
            if (vars[i].girth >= 0) continue; // slider directions use identity and proportions only
            if ((vars[i].identity < 0) == length || Measure(m) == Measure::ShoulderWidth) cols.push_back(i);
        }
        for (std::size_t c = 0; c < k; ++c) {
            if (c == m) continue;
            // Shoulder width also holds the girths, using identity as well (wider clavicles push
            // the chest loop out and no bone length can pull it back).
            const bool held = !length || is_length(c) || (Measure(m) == Measure::ShoulderWidth && Measure(c) != Measure::Height);
            if (held) rows.push_back(c);
        }
        const std::size_t r = rows.size();
        std::vector<double> A(r * r);
        for (std::size_t c = 0; c < r; ++c)
            for (std::size_t d = 0; d < r; ++d) {
                double sum = 0;
                for (const std::size_t i : cols) sum += J[rows[c] * n + i] * J[rows[d] * n + i];
                A[c * r + d] = sum + (c == d ? 1e-3 : 0.0);
            }
        std::vector<double> e(r, 0.0);
        e[0] = 1.0;
        const std::vector<double> lam = solve_dense(A, e);
        Direction& dir = out.measure[m];
        for (const std::size_t i : cols) {
            double y = 0;
            for (std::size_t c = 0; c < r; ++c) y += J[rows[c] * n + i] * lam[c];
            const float x = float(y * vars[i].sigma);
            if (vars[i].identity >= 0) dir.identity[std::size_t(vars[i].identity)] += x;
            for (const int pi : vars[i].props) dir.proportions[std::size_t(pi)] += x;
        }
    }
    return out;
}

// The mean body's measurements and, per local girth, the measured change per unit of
// Params::girth relative to the mean girth (about 1; less where the tape crosses vertices shared
// with a neighbouring joint, e.g. the neck). Six generate + measure calls on first use.
struct LocalCalibration {
    Measurements mean;
    std::array<float, kGirthCount> gain{};
};
const LocalCalibration& local_calibration() {
    static const LocalCalibration cal = [] {
        LocalCalibration c;
        c.mean = measure(detail::mimic_generate_skin(Params{}));
        static constexpr std::pair<Measure, Girth> kMeasured[] = {
            {Measure::Neck, Girth::Neck},   {Measure::UpperArm, Girth::UpperArm}, {Measure::Wrist, Girth::Wrist},
            {Measure::Thigh, Girth::Thigh}, {Measure::Calf, Girth::Calf},         {Measure::Ankle, Girth::Ankle},
        };
        c.gain.fill(1.0f);
        for (const auto& [m, g] : kMeasured) {
            constexpr float k = 0.1f;
            Params q;
            q.girth[std::size_t(g)] = k;
            const float before = measurement(c.mean, m), after = measurement(measure(detail::mimic_generate_skin(q)), m);
            const float gain = before > 1.0f ? (after - before) / (k * before) : 0.0f;
            c.gain[std::size_t(g)] = gain > 0.2f ? gain : 1.0f;
        }
        return c;
    }();
    return cal;
}

const Directions& directions() {
    static const Directions d = derive_directions(); // thread-safe static init
    return d;
}

const std::vector<double>& mean_jacobian() { return directions().jacobian; }

void add(Params& p, std::span<const Term> terms, float v) {
    for (const Term& t : terms) p.identity[std::size_t(t.index)] += t.weight * v;
}
void add_prop(Params& p, std::string_view name, float v) {
    const int i = proportion_index(name);
    if (i >= 0) p.proportions[std::size_t(i)] += v;
}

} // namespace

std::span<const SliderInfo> sliders() noexcept { return kSliders; }

int slider_index(std::string_view name) noexcept {
    for (std::size_t i = 0; i < kSliderCount; ++i)
        if (kSliders[i].name == name) return int(i);
    return -1;
}

void prepare_sliders() {
    (void)directions();
    (void)local_calibration();
}

Params from_sliders(const Sliders& sliders, const Params& base) {
    Params p = base;
    std::array<float, kSliderCount> v{};
    bool any_measure = false;
    for (std::size_t i = 0; i < kSliderCount; ++i) {
        const float x = sliders.value[i];
        v[i] = std::isfinite(x) ? std::clamp(x, kSliders[i].min, kSliders[i].max) : 0.0f;
        if (i >= kFirstMeasureSlider && i < kFirstMeasureSlider + (kMeasureCount - 1) && v[i] != 0.0f) any_measure = true;
    }
    const auto at = [&](Slider s) { return v[std::size_t(s)]; };

    const float frame = at(Slider::Frame), full = at(Slider::Fullness), muscle = at(Slider::Muscle);
    add(p, kFrame, frame);
    p.identity[0] += full * (full < 0 ? 2.48f : 1.87f);
    add(p, kFullness, full);
    add(p, kMuscle, muscle);
    add(p, kBust, at(Slider::Bust));
    // MHR cannot shape a bust (see apply_bust): the bust slider and the feminine side of frame
    // drive the local mounds (peak added projection: bust +1 about 5.4 cm, frame -1 6 cm, the girth
    // clamp; frame -0.6, as in the female presets, ends about 4.3 cm in front of the sternum, ADR-0644).
    const float bust = at(Slider::Bust);
    p.girth[std::size_t(Girth::Bust)] += (bust > 0 ? 0.45f : 0.3f) * bust + 0.5f * std::max(0.0f, -frame);
    add(p, kSeat, at(Slider::Seat));
    add(p, kDepth, at(Slider::TorsoDepth));
    add(p, kKnees, at(Slider::Knees));
    // Humanoit's skeletal terms for frame and muscle (MHR units).
    add_prop(p, "spine_length", 0.06f * frame);
    add_prop(p, "neck_length", -0.033f * muscle);
    add_prop(p, "shoulder_width", 0.151f * frame + 0.032f * muscle);
    add_prop(p, "uparms", 0.025f * frame);
    add_prop(p, "lowarms", 0.016f * frame);
    add_prop(p, "l_hands", 0.022f * frame);
    add_prop(p, "r_hands", 0.022f * frame);
    add_prop(p, "hip_width", -0.041f * frame);

    // Girths MHR's identity cannot isolate use the local girth controls: cm at the mean body
    // become a fraction of the radius (circumference scales with it).
    static constexpr std::pair<Measure, Girth> kLocal[] = {
        {Measure::Neck, Girth::Neck},   {Measure::UpperArm, Girth::UpperArm}, {Measure::Wrist, Girth::Wrist},
        {Measure::Thigh, Girth::Thigh}, {Measure::Calf, Girth::Calf},         {Measure::Ankle, Girth::Ankle},
    };
    for (const auto& [m, g] : kLocal) {
        const float cm = v[kFirstMeasureSlider + std::size_t(m) - 1];
        if (cm == 0.0f) continue;
        const LocalCalibration& cal = local_calibration();
        const float mean = measurement(cal.mean, m) * cal.gain[std::size_t(g)];
        if (mean > 1.0f) p.girth[std::size_t(g)] += cm / mean;
    }
    p.girth[std::size_t(Girth::Forearm)] += at(Slider::Forearm) * 0.01f;
    // Asymmetry: half the left-minus-right difference goes to each side, in opposite directions.
    static constexpr std::tuple<Slider, Measure, Girth> kSide[] = {
        {Slider::UpperArmSide, Measure::UpperArm, Girth::UpperArm},
        {Slider::ThighSide, Measure::Thigh, Girth::Thigh},
        {Slider::CalfSide, Measure::Calf, Girth::Calf},
    };
    for (const auto& [sl, m, g] : kSide) {
        const float cm = at(sl);
        if (cm == 0.0f) continue;
        const LocalCalibration& cal = local_calibration();
        const float mean = measurement(cal.mean, m) * cal.gain[std::size_t(g)];
        if (mean > 1.0f) p.girth_side[std::size_t(g)] += 0.5f * cm / mean;
    }
    p.girth_side[std::size_t(Girth::Forearm)] += at(Slider::ForearmSide) * 0.005f;

    if (any_measure) {
        const Directions& d = directions();
        for (std::size_t m = 1; m < kMeasureCount; ++m) {
            if (uses_local_girth(Measure(m))) continue;
            const float cm = v[kFirstMeasureSlider + m - 1];
            if (cm == 0.0f) continue;
            for (std::size_t i = 0; i < kIdentityCount; ++i) p.identity[i] += cm * d.measure[m].identity[i];
            for (std::size_t i = 0; i < kProportionCount; ++i) p.proportions[i] += cm * d.measure[m].proportions[i];
        }
    }

    // Lengths, positive is longer. Hand scale is 2^s about the wrist.
    const float hand = std::log2(1.0f + at(Slider::HandSize) * 0.01f);
    add_prop(p, "l_hands", hand);
    add_prop(p, "r_hands", hand);
    if (const float hs = at(Slider::HandSide); hs != 0.0f) {
        add_prop(p, "l_hands", std::log2(1.0f + hs * 0.005f));
        add_prop(p, "r_hands", std::log2(1.0f - hs * 0.005f));
    }
    // MHR foot_length: +1 is about 10.2 cm shorter and lifts the ankle; ankle_height cancels the lift.
    const float foot = -at(Slider::FootLength) / 10.2f;
    add_prop(p, "foot_length", foot);
    add_prop(p, "ankle_height", 0.931f * foot);
    // Finger channels: +1 shortens a phalanx by 1 cm; spread over the three distal channels.
    static constexpr std::string_view fingers[] = {"thumb", "index", "middle", "ring", "pinky"};
    for (std::size_t f = 0; f < 5; ++f) {
        const float cm = v[std::size_t(Slider::ThumbLength) + f];
        if (cm == 0.0f) continue;
        for (const std::string_view side : {std::string_view{"l_"}, std::string_view{"r_"}}) {
            const std::string root = std::string(side) + std::string(fingers[f]);
            add_prop(p, root + "2_length", -cm / 3.0f);
            add_prop(p, root + "3_length", -cm / 3.0f);
            add_prop(p, root + "_null_tx", -cm / 3.0f);
        }
    }

    // Face character (ADR-0639). MHR head component 20 is its strongest sex axis (review sheet:
    // small, fine-featured head at -2.5, broad heavy head at +2.5), but alone it reads gaunt
    // past -2, so the regional face shapes carry the rest: eye size and tilt, nose, jaw and chin
    // width, lips, cheekbones, brow ridge and forehead, plus a finer, more arched brow groom.
    if (const float fc = at(Slider::FaceCharacter); fc != 0.0f) {
        // Its positive side also adds facial fat, so the masculine half uses a quarter of it.
        p.identity[20] += (fc < 0 ? 2.0f : 0.5f) * fc;
        static constexpr std::pair<FaceShape, float> kFace[] = {
            {FaceShape::EyeSize, -0.8f},      {FaceShape::EyeTilt, -0.5f},      {FaceShape::NoseWidth, 0.8f},
            {FaceShape::NoseLength, 0.5f},    {FaceShape::NoseBridge, 0.4f},    {FaceShape::JawWidth, 0.8f},
            {FaceShape::ChinWidth, 0.8f},     {FaceShape::ChinHeight, 0.4f},    {FaceShape::UpperLip, -0.6f},
            {FaceShape::LowerLip, -0.8f},     {FaceShape::Cheekbones, -0.5f},   {FaceShape::CheekFullness, -0.3f},
            {FaceShape::BrowRidge, 1.0f},     {FaceShape::Forehead, 0.5f},
        };
        for (const auto& [f, w] : kFace) {
            float& x = p.face[std::size_t(f)];
            x = std::clamp(x + w * fc, -1.0f, 1.0f);
        }
        p.brows.thickness += 0.2f * fc;
        p.brows.arch -= 0.4f * fc;
        p.brows = p.brows.clamped();
        // ADR-2651: component 20's feminine side is mostly a smaller head (vertex-menton 206 mm at
        // the mean, 193 at -0.5, 182 at -1 for 164 cm), which put the female presets 3 sd below the
        // adult female norm. Head size restores the height and keeps the finer shape; the body
        // still stands at its pinned height (Params::head_size_in_height).
        if (fc < 0.0f) {
            p.head_size = std::clamp(p.head_size - 0.9f * fc, -1.0f, 1.0f);
            p.head_size_in_height = true;
        }
    }

    // Micro-detail (ADR-0646): frame sets the nipple-areola and navel form.
    p.detail.form += frame;
    p.detail.areola += at(Slider::Areola);
    p.detail.nipple += at(Slider::Nipple);
    p.detail.navel += at(Slider::Navel);
    p.detail.landmarks += at(Slider::Landmarks);
    p.detail.muscle += muscle; // ADR-0698: limb muscle definition
    p.detail.ptosis += at(Slider::Ptosis);
    p.detail = p.detail.clamped();
    // ADR-0650: the lower belly is a local sculpt, not an identity direction.
    p.belly = std::clamp((std::isfinite(p.belly) ? p.belly : 0.0f) + at(Slider::Belly), -1.0f, 1.0f);

    for (float& c : p.identity) c = std::clamp(c, -5.0f, 5.0f);
    for (float& g : p.girth) g = std::clamp(g, -0.3f, 0.5f);
    for (float& g : p.girth_side) g = std::clamp(g, -0.2f, 0.2f);
    for (float& f : p.face_side) f = std::isfinite(f) ? std::clamp(f, -0.5f, 0.5f) : 0.0f;
    const auto list = proportions();
    for (std::size_t i = 0; i < kProportionCount; ++i) p.proportions[i] = std::clamp(p.proportions[i], list[i].min, list[i].max);
    return p;
}

} // namespace gamut::anatomy::mimic
