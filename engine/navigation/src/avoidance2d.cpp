// SPDX-License-Identifier: Apache-2.0
// Reciprocal collision avoidance for 2D agents (ADR-0495). See avoidance2d.hpp.
#include "gamut/navigation/avoidance2d.hpp"

#include <algorithm>
#include <cmath>
#include <unordered_map>

namespace gamut::navigation {

namespace {

using math::Vec2;

constexpr float kEps = 1e-5f;

Vec2 add(Vec2 a, Vec2 b) { return {a.x + b.x, a.y + b.y}; }
Vec2 sub(Vec2 a, Vec2 b) { return {a.x - b.x, a.y - b.y}; }
Vec2 mul(Vec2 a, float s) { return {a.x * s, a.y * s}; }
float dot2(Vec2 a, Vec2 b) { return a.x * b.x + a.y * b.y; }
float det(Vec2 a, Vec2 b) { return a.x * b.y - a.y * b.x; }
float len_sq(Vec2 a) { return dot2(a, a); }
Vec2 normalized(Vec2 a) {
    const float l = std::sqrt(len_sq(a));
    return l > 1e-12f ? mul(a, 1.0f / l) : Vec2{1, 0};
}
// True when `v` is on the forbidden (right) side of the line.
bool violates(const VelocityLine& l, Vec2 v) { return det(l.direction, sub(l.point, v)) > 0.0f; }

// Optimises along line `n` within the speed circle and the lines before it. False when the
// line and the circle (or an earlier line) leave nothing.
bool along_line(std::span<const VelocityLine> lines, std::size_t n, float radius, Vec2 opt, bool direction_opt, Vec2& result) {
    const VelocityLine& line = lines[n];
    const float d = dot2(line.point, line.direction);
    const float disc = d * d + radius * radius - len_sq(line.point);
    if (disc < 0.0f) return false; // the speed circle misses the line
    const float root = std::sqrt(disc);
    float t_left = -d - root, t_right = -d + root;
    for (std::size_t i = 0; i < n; ++i) {
        const float denom = det(line.direction, lines[i].direction);
        const float numer = det(lines[i].direction, sub(line.point, lines[i].point));
        if (std::fabs(denom) <= kEps) {
            if (numer < 0.0f) return false; // parallel and on the forbidden side
            continue;
        }
        const float t = numer / denom;
        if (denom >= 0.0f) t_right = std::min(t_right, t);
        else t_left = std::max(t_left, t);
        if (t_left > t_right) return false;
    }
    float t;
    if (direction_opt) t = dot2(opt, line.direction) > 0.0f ? t_right : t_left;
    else t = std::clamp(dot2(line.direction, sub(opt, line.point)), t_left, t_right);
    result = add(line.point, mul(line.direction, t));
    return true;
}

// Incremental 2D linear program (Seidel-style, in input order). Returns the index of the first
// line that could not be satisfied, or lines.size() on success.
std::size_t program(std::span<const VelocityLine> lines, float radius, Vec2 opt, bool direction_opt, Vec2& result) {
    if (direction_opt) result = mul(opt, radius);
    else if (len_sq(opt) > radius * radius) result = mul(normalized(opt), radius);
    else result = opt;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (!violates(lines[i], result)) continue;
        const Vec2 keep = result;
        if (!along_line(lines, i, radius, opt, direction_opt, result)) {
            result = keep;
            return i;
        }
    }
    return lines.size();
}

// No velocity satisfies every line: minimise the largest violation, starting at line `begin`.
void least_violation(std::span<const VelocityLine> lines, std::size_t begin, float radius, Vec2& result) {
    float distance = 0.0f;
    std::vector<VelocityLine> projected;
    for (std::size_t i = begin; i < lines.size(); ++i) {
        if (det(lines[i].direction, sub(lines[i].point, result)) <= distance) continue;
        projected.clear();
        for (std::size_t j = 0; j < i; ++j) {
            VelocityLine l;
            const float d = det(lines[i].direction, lines[j].direction);
            if (std::fabs(d) <= kEps) {
                if (dot2(lines[i].direction, lines[j].direction) > 0.0f) continue; // same direction
                l.point = mul(add(lines[i].point, lines[j].point), 0.5f);
            } else {
                l.point = add(lines[i].point, mul(lines[i].direction, det(lines[j].direction, sub(lines[i].point, lines[j].point)) / d));
            }
            l.direction = normalized(sub(lines[j].direction, lines[i].direction));
            projected.push_back(l);
        }
        const Vec2 keep = result;
        if (program(projected, radius, Vec2{-lines[i].direction.y, lines[i].direction.x}, true, result) < projected.size())
            result = keep; // only floating-point error gets here; keep the previous answer
        distance = det(lines[i].direction, sub(lines[i].point, result));
    }
}

std::uint64_t cell_key(int x, int y) {
    return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(x)) << 32) | static_cast<std::uint32_t>(y);
}

} // namespace

VelocityLine orca_line(const Avoidance2DAgent& a, const Avoidance2DAgent& b, float horizon, float dt, float responsibility) noexcept {
    const Vec2 rel_pos = sub(b.position, a.position);
    const Vec2 rel_vel = sub(a.velocity, b.velocity);
    const float dist_sq = len_sq(rel_pos);
    const float r = a.radius + b.radius;
    const float r_sq = r * r;
    VelocityLine line;
    Vec2 u;
    if (dist_sq > r_sq) {
        // Apart: the velocity obstacle is a cone truncated by a circle at `horizon`.
        const float inv_h = 1.0f / std::max(horizon, 1e-3f);
        const Vec2 w = sub(rel_vel, mul(rel_pos, inv_h));
        const float w_len_sq = len_sq(w);
        const float d1 = dot2(w, rel_pos);
        if (d1 < 0.0f && d1 * d1 > r_sq * w_len_sq) {
            // Closest to the cut-off circle.
            const float w_len = std::sqrt(w_len_sq);
            const Vec2 unit = w_len > 1e-12f ? mul(w, 1.0f / w_len) : Vec2{1, 0};
            line.direction = {unit.y, -unit.x};
            u = mul(unit, r * inv_h - w_len);
        } else {
            // Closest to one of the cone's legs.
            const float leg = std::sqrt(std::max(dist_sq - r_sq, 0.0f));
            if (det(rel_pos, w) > 0.0f)
                line.direction = mul(Vec2{rel_pos.x * leg - rel_pos.y * r, rel_pos.x * r + rel_pos.y * leg}, 1.0f / dist_sq);
            else
                line.direction = mul(Vec2{rel_pos.x * leg + rel_pos.y * r, -rel_pos.x * r + rel_pos.y * leg}, -1.0f / dist_sq);
            u = sub(mul(line.direction, dot2(rel_vel, line.direction)), rel_vel);
        }
    } else {
        // Overlapping: separate within one step.
        const float inv_dt = 1.0f / std::max(dt, 1e-4f);
        const Vec2 w = sub(rel_vel, mul(rel_pos, inv_dt));
        const float w_len = std::sqrt(len_sq(w));
        const Vec2 unit = w_len > 1e-12f ? mul(w, 1.0f / w_len) : Vec2{1, 0};
        line.direction = {unit.y, -unit.x};
        u = mul(unit, r * inv_dt - w_len);
    }
    line.point = add(a.velocity, mul(u, responsibility));
    return line;
}

Vec2 solve_velocity(std::span<const VelocityLine> lines, float max_speed, Vec2 preferred, bool* infeasible) {
    const float radius = std::max(max_speed, 0.0f);
    Vec2 result;
    const std::size_t fail = program(lines, radius, preferred, false, result);
    if (infeasible) *infeasible = fail < lines.size();
    if (fail < lines.size()) least_violation(lines, fail, radius, result);
    return result;
}

void solve_avoidance_2d(std::span<const Avoidance2DAgent> agents, const Avoidance2DSettings& settings, float dt,
                        std::vector<Vec2>& out, Avoidance2DStats* stats) {
    out.resize(agents.size());
    Avoidance2DStats st;
    st.agents = static_cast<std::uint32_t>(agents.size());
    const float nd = settings.neighbor_distance;
    const bool neighbours = nd > 0.0f && settings.max_neighbors > 0;
    std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> grid;
    // Saturated well inside int so the cx - 1 .. cx + 1 scan cannot overflow (ADR-1332).
    const auto cell = [&](float v) { return math::floor_to_int(v / nd, -(1 << 30), 1 << 30); };
    if (neighbours) {
        grid.reserve(agents.size());
        for (std::uint32_t i = 0; i < agents.size(); ++i)
            grid[cell_key(cell(agents[i].position.x), cell(agents[i].position.y))].push_back(i);
    }
    std::vector<std::pair<float, std::uint32_t>> near;
    std::vector<VelocityLine> lines;
    for (std::uint32_t i = 0; i < agents.size(); ++i) {
        const Avoidance2DAgent& a = agents[i];
        if (!a.avoids || !neighbours) {
            out[i] = a.preferred;
            continue;
        }
        near.clear();
        const int cx = cell(a.position.x), cy = cell(a.position.y);
        for (int y = cy - 1; y <= cy + 1; ++y)
            for (int x = cx - 1; x <= cx + 1; ++x) {
                const auto it = grid.find(cell_key(x, y));
                if (it == grid.end()) continue;
                for (const std::uint32_t j : it->second) {
                    if (j == i) continue;
                    const float d = len_sq(sub(agents[j].position, a.position));
                    if (d < nd * nd) near.emplace_back(d, j);
                }
            }
        const std::size_t keep = std::min<std::size_t>(near.size(), settings.max_neighbors);
        std::partial_sort(near.begin(), near.begin() + static_cast<std::ptrdiff_t>(keep), near.end());
        lines.clear();
        for (std::size_t k = 0; k < keep; ++k) {
            Avoidance2DAgent b = agents[near[k].second];
            if (a.yields && b.avoids && !b.yields) b.velocity = b.preferred;
            // Two agents on the same spot: nudge by index so they part in opposite directions.
            if (near[k].first < 1e-10f) b.position = add(b.position, Vec2{near[k].second > i ? 1e-3f : -1e-3f, 0});
            lines.push_back(orca_line(a, b, settings.horizon, dt, b.avoids ? 0.5f : 1.0f));
        }
        st.pairs += static_cast<std::uint32_t>(lines.size());
        bool infeasible = false;
        out[i] = solve_velocity(lines, a.max_speed, a.preferred, &infeasible);
        // Perfectly mirrored approaches are a fixed point of ORCA (both slow down, neither turns).
        // When the preferred velocity is constrained, re-solve with it turned slightly clockwise so
        // agents consistently pass each other on the right.
        if (settings.side_bias != 0.0f && len_sq(sub(out[i], a.preferred)) > 1e-8f && len_sq(a.preferred) > 1e-8f) {
            const float cs = std::cos(settings.side_bias), sn = std::sin(settings.side_bias);
            const Vec2 turned{a.preferred.x * cs + a.preferred.y * sn, -a.preferred.x * sn + a.preferred.y * cs};
            bool turned_infeasible = false;
            const Vec2 v = solve_velocity(lines, a.max_speed, turned, &turned_infeasible);
            if (!turned_infeasible || infeasible) {
                out[i] = v;
                infeasible = turned_infeasible;
            }
        }
        if (infeasible) ++st.infeasible;
    }
    if (stats) *stats = st;
}

} // namespace gamut::navigation
