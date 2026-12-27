// SPDX-License-Identifier: Apache-2.0
#include "gamut/navigation/grid2d.hpp"
#include "gamut/core/profiler.hpp"
#include "gamut/physics/physics.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <numbers>
#include <queue>
#include <string>

namespace gamut::navigation {
namespace {
// floor(v) as an int saturated to [lo, hi]; NaN gives lo. Converting the float only once it is in
// range keeps far-away obstacles and path ends defined (ADR-1325).
int floor_clamped(float v, int lo, int hi) noexcept {
    const float f = std::floor(v);
    if (!(f > static_cast<float>(lo))) return lo;
    if (!(f < static_cast<float>(hi))) return hi;
    return static_cast<int>(f);
}

using math::Vec2;
using scene::Entity;
using scene::Scene;

float dot2(Vec2 a, Vec2 b) { return a.x * b.x + a.y * b.y; }
float len2(Vec2 a) { return std::sqrt(dot2(a, a)); }

float segment_distance(Vec2 p, Vec2 a, Vec2 b) {
    const Vec2 ab{b.x - a.x, b.y - a.y};
    const Vec2 ap{p.x - a.x, p.y - a.y};
    const float l = dot2(ab, ab);
    const float t = l > 0 ? std::clamp(dot2(ap, ab) / l, 0.0f, 1.0f) : 0.0f;
    return len2(Vec2{ap.x - ab.x * t, ap.y - ab.y * t});
}

// Even-odd point in polygon over every loop of the obstacle.
bool inside(const Obstacle2D& o, Vec2 p) {
    bool in = false;
    for (const auto& loop : o.loops) {
        const std::size_t n = loop.size();
        for (std::size_t i = 0, j = n - 1; i < n; j = i++) {
            const Vec2 a = loop[i], b = loop[j];
            if ((a.y > p.y) != (b.y > p.y) && p.x < (b.x - a.x) * (p.y - a.y) / (b.y - a.y) + a.x) in = !in;
        }
    }
    return in;
}

float edge_distance(const Obstacle2D& o, Vec2 p) {
    float d = 1e30f;
    for (const auto& loop : o.loops) {
        const std::size_t n = loop.size();
        if (n == 1) d = std::min(d, len2(Vec2{p.x - loop[0].x, p.y - loop[0].y}));
        for (std::size_t i = 0; i + 1 < n; ++i) d = std::min(d, segment_distance(p, loop[i], loop[i + 1]));
        if (n > 2 && (o.filled || o.closed)) d = std::min(d, segment_distance(p, loop[n - 1], loop[0]));
    }
    return d;
}

struct Bounds2 {
    Vec2 lo{1e30f, 1e30f}, hi{-1e30f, -1e30f};
    void add(Vec2 p) {
        lo = {std::min(lo.x, p.x), std::min(lo.y, p.y)};
        hi = {std::max(hi.x, p.x), std::max(hi.y, p.y)};
    }
    [[nodiscard]] bool valid() const { return lo.x <= hi.x && lo.y <= hi.y; }
};

Bounds2 bounds_of(const Obstacle2D& o) {
    Bounds2 b;
    for (const auto& loop : o.loops)
        for (const Vec2 p : loop) b.add(p);
    return b;
}

std::vector<Vec2> ngon(Vec2 c, float r, int n) {
    std::vector<Vec2> out;
    out.reserve(static_cast<std::size_t>(n));
    for (int i = 0; i < n; ++i) {
        const float a = 2.0f * std::numbers::pi_v<float> * static_cast<float>(i) / static_cast<float>(n);
        out.push_back({c.x + r * std::cos(a), c.y + r * std::sin(a)});
    }
    return out;
}

void fnv(std::uint64_t& h, const void* data, std::size_t n) {
    const auto* p = static_cast<const unsigned char*>(data);
    for (std::size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 1099511628211ull;
}
template <typename T>
void fnv(std::uint64_t& h, const T& v) { fnv(h, &v, sizeof v); }

bool layer_ok(std::uint32_t layer, std::uint32_t mask) { return layer >= 32 || (mask & (1u << layer)) != 0; }

// Static 2D colliders: no body or a Static one; not triggers, agents or characters.
bool static_obstacle(ecs::World& w, Entity e) {
    if (w.has<NavAgent2DComponent>(e) || w.has<physics::CharacterController2DComponent>(e)) return false;
    const auto* rb = w.get<physics::RigidBody2DComponent>(e);
    return !rb || rb->type == physics::BodyType::Static;
}

const NavGrid2DComponent& settings_of(Scene& scene, NavGrid2DComponent& fallback) {
    const NavGrid2DComponent* found = nullptr;
    scene.world().each<NavGrid2DComponent>([&](Entity, NavGrid2DComponent& g) {
        if (!found) found = &g;
    });
    return found ? *found : fallback;
}

} // namespace

// ---- Grid2D --------------------------------------------------------------------------------

Result<Grid2D> Grid2D::build(const std::vector<Obstacle2D>& obstacles, const Grid2DSettings& s, const std::vector<Area2D>& areas) {
    if (!(s.cell_size > 1e-4f)) return Error{ErrorCode::InvalidArgument, "2D navigation: cell_size must be positive"};
    Bounds2 area;
    if (s.bounds_max.x > s.bounds_min.x && s.bounds_max.y > s.bounds_min.y) {
        area.add(s.bounds_min);
        area.add(s.bounds_max);
    } else {
        for (const auto& o : obstacles) {
            const Bounds2 b = bounds_of(o);
            if (!b.valid()) continue;
            area.add(b.lo);
            area.add(b.hi);
        }
        for (const Area2D& a : areas)
            for (const Vec2 p : a.loop) area.add(p);
        if (!area.valid()) area = Bounds2{{0, 0}, {0, 0}};
        const float m = std::max(s.margin, 0.0f) + std::max(s.agent_radius, 0.0f);
        area.lo = {area.lo.x - m, area.lo.y - m};
        area.hi = {area.hi.x + m, area.hi.y + m};
    }
    Grid2D g;
    g.cell_ = s.cell_size;
    g.diagonal_ = s.diagonal;
    g.origin_ = area.lo;
    const double wd = std::ceil((area.hi.x - area.lo.x) / s.cell_size);
    const double hd = std::ceil((area.hi.y - area.lo.y) / s.cell_size);
    const double cells = std::max(wd, 1.0) * std::max(hd, 1.0);
    if (cells > static_cast<double>(s.max_cells))
        return Error{ErrorCode::LimitExceeded, "2D navigation: the area needs " + std::to_string(static_cast<long long>(cells)) +
                                                   " cells (limit " + std::to_string(s.max_cells) + "); raise cell_size or set bounds"};
    g.w_ = std::max(1, static_cast<int>(wd));
    g.h_ = std::max(1, static_cast<int>(hd));
    g.blocked_.assign(static_cast<std::size_t>(g.w_) * static_cast<std::size_t>(g.h_), 0);
    const float r = std::max(s.agent_radius, 0.0f);
    for (const auto& o : obstacles) {
        const Bounds2 b = bounds_of(o);
        if (!b.valid()) continue;
        const int x0 = std::max(0, floor_clamped((b.lo.x - r - g.origin_.x) / g.cell_, -1, g.w_));
        const int y0 = std::max(0, floor_clamped((b.lo.y - r - g.origin_.y) / g.cell_, -1, g.h_));
        const int x1 = std::min(g.w_ - 1, floor_clamped((b.hi.x + r - g.origin_.x) / g.cell_, -1, g.w_));
        const int y1 = std::min(g.h_ - 1, floor_clamped((b.hi.y + r - g.origin_.y) / g.cell_, -1, g.h_));
        for (int y = y0; y <= y1; ++y)
            for (int x = x0; x <= x1; ++x) {
                std::uint8_t& c = g.blocked_[static_cast<std::size_t>(y) * static_cast<std::size_t>(g.w_) + static_cast<std::size_t>(x)];
                if (c) continue;
                const Vec2 p = g.centre(x, y);
                if ((o.filled && inside(o, p)) || edge_distance(o, p) < r) c = 1;
            }
    }
    // Area costs and cut-outs (ADR-1230): cells whose centre is inside the box.
    for (const Area2D& a : areas) {
        if (a.loop.size() < 3) continue;
        Obstacle2D poly;
        poly.loops.push_back(a.loop);
        const Bounds2 b = bounds_of(poly);
        const int x0 = std::max(0, floor_clamped((b.lo.x - g.origin_.x) / g.cell_, -1, g.w_));
        const int y0 = std::max(0, floor_clamped((b.lo.y - g.origin_.y) / g.cell_, -1, g.h_));
        const int x1 = std::min(g.w_ - 1, floor_clamped((b.hi.x - g.origin_.x) / g.cell_, -1, g.w_));
        const int y1 = std::min(g.h_ - 1, floor_clamped((b.hi.y - g.origin_.y) / g.cell_, -1, g.h_));
        const float cost = std::isfinite(a.cost) ? std::clamp(a.cost, 1.0f, 1e6f) : 1.0f;
        for (int y = y0; y <= y1; ++y)
            for (int x = x0; x <= x1; ++x) {
                if (!inside(poly, g.centre(x, y))) continue;
                const std::size_t i = static_cast<std::size_t>(y) * static_cast<std::size_t>(g.w_) + static_cast<std::size_t>(x);
                if (!a.walkable) {
                    g.blocked_[i] = 1;
                    continue;
                }
                if (g.cost_.empty()) g.cost_.assign(g.blocked_.size(), 1.0f);
                g.cost_[i] = std::max(g.cost_[i], cost);
            }
    }
    g.blocked_count_ = static_cast<std::uint32_t>(std::count(g.blocked_.begin(), g.blocked_.end(), std::uint8_t{1}));
    return g;
}

Vec2 Grid2D::centre(int x, int y) const noexcept {
    return {origin_.x + (static_cast<float>(x) + 0.5f) * cell_, origin_.y + (static_cast<float>(y) + 0.5f) * cell_};
}

bool Grid2D::blocked(int x, int y) const noexcept {
    if (x < 0 || y < 0 || x >= w_ || y >= h_) return false;
    return blocked_[static_cast<std::size_t>(y) * static_cast<std::size_t>(w_) + static_cast<std::size_t>(x)] != 0;
}

// Cell coordinate along one axis, or -1 outside [0, n). The comparison is made on the float, so a
// huge or NaN position never reaches an out-of-range float-to-int conversion (ADR-1320).
int Grid2D::axis_cell(float offset, int n) const noexcept {
    const float c = std::floor(offset / cell_);
    return (c >= 0.0f && c < static_cast<float>(n)) ? static_cast<int>(c) : -1;
}

bool Grid2D::blocked_at(Vec2 p) const noexcept {
    const int x = axis_cell(p.x - origin_.x, w_), y = axis_cell(p.y - origin_.y, h_);
    return x >= 0 && y >= 0 && blocked(x, y);
}

bool Grid2D::clip_to_grid(Vec2 a, Vec2 d, float& t0, float& t1) const noexcept {
    // Liang-Barsky against the grid rectangle widened by one cell. Outside cells never block and
    // cost 1, so only the inside part of a segment needs sampling.
    t0 = 0.0f;
    t1 = 1.0f;
    const float lo[2] = {origin_.x - cell_, origin_.y - cell_};
    const float hi[2] = {origin_.x + static_cast<float>(w_ + 1) * cell_, origin_.y + static_cast<float>(h_ + 1) * cell_};
    const float p0[2] = {a.x, a.y}, dd[2] = {d.x, d.y};
    for (int k = 0; k < 2; ++k) {
        if (!std::isfinite(p0[k]) || !std::isfinite(dd[k])) return false;
        if (dd[k] == 0.0f) {
            if (p0[k] < lo[k] || p0[k] > hi[k]) return false;
            continue;
        }
        float ta = (lo[k] - p0[k]) / dd[k], tb = (hi[k] - p0[k]) / dd[k];
        if (ta > tb) std::swap(ta, tb);
        t0 = std::max(t0, ta);
        t1 = std::min(t1, tb);
        if (!(t0 <= t1)) return false;
    }
    return true;
}

int Grid2D::sample_steps(float length) const noexcept {
    // A third of a cell per step. The clipped length is at most the widened grid's diagonal, but
    // the bound keeps the conversion defined whatever the inputs.
    const double limit = 3.0 * (static_cast<double>(w_) + static_cast<double>(h_) + 4.0) + 1.0;
    const double s = std::ceil(static_cast<double>(length) / (static_cast<double>(cell_) / 3.0));
    return (s >= 1.0) ? static_cast<int>(std::min(s, limit)) : 1;
}

float Grid2D::cost_at(Vec2 p) const noexcept {
    const int x = axis_cell(p.x - origin_.x, w_), y = axis_cell(p.y - origin_.y, h_);
    if (cost_.empty() || x < 0 || y < 0) return 1.0f;
    return cost_[static_cast<std::size_t>(y) * static_cast<std::size_t>(w_) + static_cast<std::size_t>(x)];
}

float Grid2D::max_cost_along(Vec2 a, Vec2 b) const noexcept {
    if (cost_.empty()) return 1.0f;
    const Vec2 d{b.x - a.x, b.y - a.y};
    float t0 = 0.0f, t1 = 1.0f;
    if (!clip_to_grid(a, d, t0, t1)) return 1.0f;
    const int steps = sample_steps(len2(d) * (t1 - t0));
    float m = 1.0f;
    for (int i = 0; i <= steps; ++i) {
        const float t = t0 + (t1 - t0) * static_cast<float>(i) / static_cast<float>(steps);
        m = std::max(m, cost_at({a.x + d.x * t, a.y + d.y * t}));
    }
    return m;
}

bool Grid2D::line_of_sight(Vec2 a, Vec2 b) const noexcept {
    const Vec2 d{b.x - a.x, b.y - a.y};
    // Non-finite endpoints have no line of sight.
    if (!std::isfinite(a.x) || !std::isfinite(a.y) || !std::isfinite(b.x) || !std::isfinite(b.y)) return false;
    float t0 = 0.0f, t1 = 1.0f;
    if (!clip_to_grid(a, d, t0, t1)) return true; // misses the grid: nothing blocks it
    const int steps = sample_steps(len2(d) * (t1 - t0));
    for (int i = 0; i <= steps; ++i) {
        const float t = t0 + (t1 - t0) * static_cast<float>(i) / static_cast<float>(steps);
        if (blocked_at({a.x + d.x * t, a.y + d.y * t})) return false;
    }
    return true;
}

std::optional<Vec2> Grid2D::nearest_free(Vec2 p, float max_distance) const {
    if (!blocked_at(p)) return p;
    // p is blocked, so it lies inside the grid. Ring max(w, h) is entirely outside the grid, where
    // no cell is blocked, so no search needs to go further (ADR-1320).
    const int cx = axis_cell(p.x - origin_.x, w_), cy = axis_cell(p.y - origin_.y, h_);
    const double want = std::ceil(static_cast<double>(max_distance) / static_cast<double>(cell_));
    const int reach = want >= 1.0 ? static_cast<int>(std::min(want, static_cast<double>(std::max(w_, h_)))) : 1;
    std::optional<Vec2> best;
    float best_d = 1e30f;
    for (int ring = 1; ring <= reach; ++ring) {
        for (int y = cy - ring; y <= cy + ring; ++y)
            for (int x = cx - ring; x <= cx + ring; ++x) {
                if (std::max(std::abs(x - cx), std::abs(y - cy)) != ring || blocked(x, y)) continue;
                const Vec2 c = centre(x, y);
                const float d = len2(Vec2{c.x - p.x, c.y - p.y});
                if (d < best_d) {
                    best_d = d;
                    best = c;
                }
            }
        // A ring closer than ring * cell may still hold a nearer cell one ring out; stop one ring after a hit.
        if (best && best_d <= static_cast<float>(ring) * cell_) break;
    }
    if (best && best_d > max_distance + cell_) return std::nullopt;
    return best;
}

bool Grid2D::find_path(Vec2 from, Vec2 to, std::vector<Vec2>& out, bool* partial) const {
    out.clear();
    if (partial) *partial = false;
    const float snap = std::max(cell_ * 4.0f, 2.0f);
    const std::optional<Vec2> start = nearest_free(from, snap);
    if (!start) return false;
    bool goal_moved = false;
    Vec2 goal = to;
    if (blocked_at(to)) {
        const std::optional<Vec2> g = nearest_free(to, snap);
        if (g) {
            goal = *g;
            goal_moved = true;
        }
    }
    // The straight line is only taken when it crosses no costly cell (ADR-1230); otherwise A*
    // weighs it against a way round.
    if (line_of_sight(*start, goal) && !blocked_at(goal) && max_cost_along(*start, goal) <= 1.0f) {
        out.push_back(from);
        if (len2(Vec2{start->x - from.x, start->y - from.y}) > 1e-5f) out.push_back(*start);
        out.push_back(goal);
        if (partial) *partial = goal_moved;
        return true;
    }
    // A* over the cells (points outside the grid are clamped onto its border).
    auto cell_of = [&](Vec2 p) {
        const int x = floor_clamped((p.x - origin_.x) / cell_, 0, w_ - 1);
        const int y = floor_clamped((p.y - origin_.y) / cell_, 0, h_ - 1);
        return y * w_ + x;
    };
    int s = cell_of(*start);
    const int t = cell_of(goal);
    auto free_cell = [&](int i) { return blocked_[static_cast<std::size_t>(i)] == 0; };
    if (!free_cell(s)) {
        // The start snapped outside the grid onto a blocked border cell: nothing to walk.
        return false;
    }
    const std::size_t n = blocked_.size();
    std::vector<float> g_cost(n, 1e30f);
    std::vector<int> parent(n, -1);
    std::vector<std::uint8_t> closed(n, 0);
    const auto h = [&](int i) {
        const float dx = static_cast<float>(std::abs(i % w_ - t % w_));
        const float dy = static_cast<float>(std::abs(i / w_ - t / w_));
        return diagonal_ ? (dx + dy) + (std::numbers::sqrt2_v<float> - 2.0f) * std::min(dx, dy) : dx + dy;
    };
    using Node = std::pair<float, int>;
    std::priority_queue<Node, std::vector<Node>, std::greater<>> open;
    g_cost[static_cast<std::size_t>(s)] = 0;
    open.push({h(s), s});
    int best = s;
    float best_h = h(s);
    bool found = false;
    static constexpr int kDx[8] = {1, -1, 0, 0, 1, 1, -1, -1};
    static constexpr int kDy[8] = {0, 0, 1, -1, 1, -1, 1, -1};
    while (!open.empty()) {
        const int cur = open.top().second;
        open.pop();
        if (closed[static_cast<std::size_t>(cur)]) continue;
        closed[static_cast<std::size_t>(cur)] = 1;
        if (cur == t) {
            found = true;
            break;
        }
        const float hc = h(cur);
        if (hc < best_h) {
            best_h = hc;
            best = cur;
        }
        const int cx = cur % w_, cy = cur / w_;
        for (int k = 0; k < (diagonal_ ? 8 : 4); ++k) {
            const int nx = cx + kDx[k], ny = cy + kDy[k];
            if (nx < 0 || ny < 0 || nx >= w_ || ny >= h_) continue;
            const int ni = ny * w_ + nx;
            if (!free_cell(ni) || closed[static_cast<std::size_t>(ni)]) continue;
            if (k >= 4 && (!free_cell(cy * w_ + nx) || !free_cell(ny * w_ + cx))) continue; // no corner cutting
            // A step costs its length times the mean cost of the two cells (1 without areas), so
            // the octile heuristic stays admissible.
            const float step = (k >= 4 ? std::numbers::sqrt2_v<float> : 1.0f) * (cost_.empty() ? 1.0f : 0.5f * (cell_cost(cur) + cell_cost(ni)));
            const float ng = g_cost[static_cast<std::size_t>(cur)] + step;
            if (ng < g_cost[static_cast<std::size_t>(ni)]) {
                g_cost[static_cast<std::size_t>(ni)] = ng;
                parent[static_cast<std::size_t>(ni)] = cur;
                open.push({ng + h(ni), ni});
            }
        }
    }
    const int end = found ? t : best;
    std::vector<Vec2> cells;
    for (int i = end; i != -1; i = parent[static_cast<std::size_t>(i)]) cells.push_back(centre(i % w_, i / w_));
    std::reverse(cells.begin(), cells.end());
    // Exact end points instead of the first and last cell centres.
    cells.front() = *start;
    if (found) cells.back() = goal;
    // String pulling: from each kept point jump to the farthest point still in sight. With area
    // costs a shortcut may not cross ground dearer than the cells it replaces (ADR-1230), so a
    // path that went round the mud is not pulled back through it.
    std::vector<float> chain_cost;
    if (!cost_.empty()) {
        for (int c = end; c != -1; c = parent[static_cast<std::size_t>(c)]) chain_cost.push_back(cell_cost(c));
        std::reverse(chain_cost.begin(), chain_cost.end());
    }
    auto shortcut = [&](std::size_t a, std::size_t b) {
        if (!line_of_sight(cells[a], cells[b])) return false;
        if (chain_cost.empty()) return true;
        const float allowed = *std::max_element(chain_cost.begin() + static_cast<std::ptrdiff_t>(a), chain_cost.begin() + static_cast<std::ptrdiff_t>(b) + 1);
        return max_cost_along(cells[a], cells[b]) <= allowed + 1e-4f;
    };
    std::vector<Vec2> pulled{cells.front()};
    std::size_t i = 0;
    while (i + 1 < cells.size()) {
        std::size_t j = cells.size() - 1;
        while (j > i + 1 && !shortcut(i, j)) --j;
        pulled.push_back(cells[j]);
        i = j;
    }
    out.push_back(from);
    for (const Vec2 p : pulled)
        if (len2(Vec2{p.x - out.back().x, p.y - out.back().y}) > 1e-5f) out.push_back(p);
    if (out.size() == 1) out.push_back(out.front());
    if (partial) *partial = !found || goal_moved;
    return true;
}

// ---- Navigator2D ---------------------------------------------------------------------------

Navigator2D::Navigator2D() = default;
Navigator2D::~Navigator2D() = default;

std::vector<Obstacle2D> Navigator2D::gather(Scene& scene, std::uint32_t layer_mask) {
    std::vector<Obstacle2D> out;
    ecs::World& w = scene.world();
    w.each<physics::Collider2DComponent>([&](Entity e, physics::Collider2DComponent& c) {
        if (c.is_trigger || c.one_way || !layer_ok(c.layer, layer_mask) || !static_obstacle(w, e)) return;
        const math::Mat4 m = scene.world_matrix(e);
        auto world = [&](Vec2 p) {
            const math::Vec3 q = m.transform_point({p.x + c.offset.x, p.y + c.offset.y, 0});
            return Vec2{q.x, q.y};
        };
        Obstacle2D o;
        std::vector<Vec2> loop;
        switch (c.shape) {
        case physics::Collider2DComponent::Shape::Box: {
            const float hx = c.size.x * 0.5f, hy = c.size.y * 0.5f;
            for (const Vec2 p : {Vec2{-hx, -hy}, Vec2{hx, -hy}, Vec2{hx, hy}, Vec2{-hx, hy}}) loop.push_back(world(p));
            break;
        }
        case physics::Collider2DComponent::Shape::Circle:
            for (const Vec2 p : ngon({0, 0}, c.radius, 24)) loop.push_back(world(p));
            break;
        case physics::Collider2DComponent::Shape::Capsule: {
            // Width x total height: a vertical stadium (two half circles joined by straight sides).
            const float r = c.size.x * 0.5f;
            const float half = std::max(c.size.y * 0.5f - r, 0.0f);
            for (int i = 0; i <= 12; ++i) {
                const float a = std::numbers::pi_v<float> * static_cast<float>(i) / 12.0f;
                loop.push_back(world({r * std::cos(a), half + r * std::sin(a)}));
            }
            for (int i = 0; i <= 12; ++i) {
                const float a = std::numbers::pi_v<float> * (1.0f + static_cast<float>(i) / 12.0f);
                loop.push_back(world({r * std::cos(a), -half + r * std::sin(a)}));
            }
            break;
        }
        case physics::Collider2DComponent::Shape::Polygon:
            for (const Vec2 p : c.points) loop.push_back(world(p));
            break;
        case physics::Collider2DComponent::Shape::Chain:
            for (const Vec2 p : c.points) loop.push_back(world(p));
            // A closed outside-colliding loop is a solid; open chains and arena walls are lines.
            o.filled = c.loop && !c.inside && loop.size() >= 3;
            o.closed = c.loop;
            break;
        }
        if (loop.empty()) return;
        o.loops.push_back(std::move(loop));
        out.push_back(std::move(o));
    });
    w.each<physics::StaticShapes2DComponent>([&](Entity e, physics::StaticShapes2DComponent& s) {
        if (!layer_ok(s.layer, layer_mask)) return;
        const math::Mat4 m = scene.world_matrix(e);
        auto world = [&](Vec2 p) {
            const math::Vec3 q = m.transform_point({p.x, p.y, 0});
            return Vec2{q.x, q.y};
        };
        for (const auto& b : s.boxes) {
            if (b.one_way) continue;
            Obstacle2D o;
            o.loops.push_back({world(b.min), world({b.max.x, b.min.y}), world(b.max), world({b.min.x, b.max.y})});
            out.push_back(std::move(o));
        }
        if (!s.loops.empty()) {
            // Solids are counter-clockwise and holes clockwise: even-odd over all loops fills them.
            Obstacle2D o;
            for (const auto& l : s.loops) {
                std::vector<Vec2> wl;
                wl.reserve(l.size());
                for (const Vec2 p : l) wl.push_back(world(p));
                o.loops.push_back(std::move(wl));
            }
            out.push_back(std::move(o));
        }
    });
    return out;
}

std::vector<Area2D> Navigator2D::gather_areas(Scene& scene) {
    std::vector<Area2D> out;
    scene.world().each<NavArea2DComponent>([&](Entity e, NavArea2DComponent& a) {
        if (!a.enabled || !(a.size.x > 0) || !(a.size.y > 0)) return;
        if (a.walkable && !(a.cost > 1.0f)) return;
        const math::Mat4 m = scene.world_matrix(e);
        Area2D r;
        r.cost = a.cost;
        r.walkable = a.walkable;
        const float hx = a.size.x * 0.5f, hy = a.size.y * 0.5f;
        for (const Vec2 p : {Vec2{-hx, -hy}, Vec2{hx, -hy}, Vec2{hx, hy}, Vec2{-hx, hy}}) {
            const math::Vec3 q = m.transform_point({p.x + a.offset.x, p.y + a.offset.y, 0});
            r.loop.push_back({q.x, q.y});
        }
        out.push_back(std::move(r));
    });
    return out;
}

std::uint64_t Navigator2D::signature(Scene& scene, const NavGrid2DComponent& settings) const {
    std::uint64_t h = 1469598103934665603ull;
    fnv(h, settings.cell_size);
    fnv(h, settings.agent_radius);
    fnv(h, settings.diagonal);
    fnv(h, settings.layer_mask);
    fnv(h, settings.bounds_min);
    fnv(h, settings.bounds_max);
    fnv(h, settings.margin);
    ecs::World& w = scene.world();
    w.each<physics::Collider2DComponent>([&](Entity e, physics::Collider2DComponent& c) {
        if (!static_obstacle(w, e)) return;
        fnv(h, e);
        fnv(h, c.shape);
        fnv(h, c.size);
        fnv(h, c.radius);
        fnv(h, c.offset);
        fnv(h, c.loop);
        fnv(h, c.inside);
        fnv(h, c.is_trigger);
        fnv(h, c.one_way);
        fnv(h, c.layer);
        if (!c.points.empty()) fnv(h, c.points.data(), c.points.size() * sizeof(Vec2));
        const math::Mat4 m = scene.world_matrix(e);
        fnv(h, &m, sizeof m);
    });
    w.each<physics::StaticShapes2DComponent>([&](Entity e, physics::StaticShapes2DComponent& s) {
        fnv(h, e);
        fnv(h, s.revision);
        fnv(h, s.boxes.size());
        fnv(h, s.loops.size());
        fnv(h, s.layer);
        const math::Mat4 m = scene.world_matrix(e);
        fnv(h, &m, sizeof m);
    });
    w.each<NavArea2DComponent>([&](Entity e, NavArea2DComponent& a) {
        fnv(h, e);
        fnv(h, a.size);
        fnv(h, a.offset);
        fnv(h, a.cost);
        fnv(h, a.walkable);
        fnv(h, a.enabled);
        const math::Mat4 m = scene.world_matrix(e);
        fnv(h, &m, sizeof m);
    });
    return h;
}

Status Navigator2D::build(Scene& scene) {
    GAMUT_PROFILE_SCOPE("navigation.build_2d");
    const auto t0 = std::chrono::steady_clock::now();
    NavGrid2DComponent fallback;
    const NavGrid2DComponent settings = settings_of(scene, fallback);
    const std::vector<Obstacle2D> obstacles = gather(scene, settings.layer_mask);
    Grid2DSettings gs;
    gs.cell_size = settings.cell_size;
    gs.agent_radius = settings.agent_radius;
    gs.diagonal = settings.diagonal;
    gs.bounds_min = settings.bounds_min;
    gs.bounds_max = settings.bounds_max;
    gs.margin = settings.margin;
    const std::vector<Area2D> areas = gather_areas(scene);
    auto grid = Grid2D::build(obstacles, gs, areas);
    built_signature_ = signature(scene, settings);
    if (!grid) {
        grid_.reset();
        stats_.valid = false;
        return grid.error();
    }
    grid_ = std::make_unique<Grid2D>(std::move(*grid));
    ++stats_.builds;
    stats_.valid = true;
    stats_.width = grid_->width();
    stats_.height = grid_->height();
    stats_.blocked_cells = grid_->blocked_cells();
    stats_.obstacles = static_cast<std::uint32_t>(obstacles.size());
    stats_.areas = static_cast<std::uint32_t>(areas.size());
    stats_.build_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    return {};
}

Status Navigator2D::ensure_built(Scene& scene) {
    NavGrid2DComponent fallback;
    const NavGrid2DComponent& settings = settings_of(scene, fallback);
    if (grid_ && !settings.auto_rebuild) return {};
    if (grid_ && signature(scene, settings) == built_signature_) return {};
    if (!grid_ && built_signature_ != 0 && signature(scene, settings) == built_signature_) {
        return Error{ErrorCode::LimitExceeded, "2D navigation: the last build failed and nothing changed"};
    }
    return build(scene);
}

bool Navigator2D::find_path(Vec2 from, Vec2 to, std::vector<Vec2>& out, bool* partial) const {
    if (!grid_) {
        out = {from, to};
        if (partial) *partial = false;
        return true; // no obstacles known: walk straight
    }
    return grid_->find_path(from, to, out, partial);
}

bool Navigator2D::is_agent(Scene& scene, Entity e) const { return scene.world().has<NavAgent2DComponent>(e); }

namespace {
Vec2 position_2d(Scene& scene, Entity e) {
    const math::Vec3 p = scene.world_matrix(e).transform_point({});
    return {p.x, p.y};
}
} // namespace

bool Navigator2D::plan(Scene& scene, Entity e, Agent& a) {
    a.since_plan = 0;
    a.planned_build = stats_.builds;
    bool partial = false;
    if (!find_path(position_2d(scene, e), a.state.destination, a.path, &partial)) {
        a.path.clear();
        a.state.partial = true;
        return false;
    }
    a.state.partial = partial;
    a.next = 1;
    return true;
}

bool Navigator2D::set_destination(Scene& scene, Entity agent, Vec2 destination) {
    if (!scene.world().alive(agent) || !scene.world().has<NavAgent2DComponent>(agent)) return false;
    (void)ensure_built(scene);
    Agent& a = agents_[agent];
    a.state.active = true;
    a.state.has_destination = true;
    a.state.reached = false;
    a.state.destination = destination;
    return plan(scene, agent, a);
}

void Navigator2D::stop(Scene& scene, Entity agent) {
    auto it = agents_.find(agent);
    if (it == agents_.end()) return;
    it->second.state.has_destination = false;
    it->second.state.velocity = {};
    it->second.path.clear();
    ecs::World& w = scene.world();
    if (w.has<physics::CharacterController2DComponent>(agent)) {
        if (auto* pw = physics::world_of(scene)) pw->move_character(agent, {});
    } else if (const auto* rb = w.get<physics::RigidBody2DComponent>(agent); rb && rb->type != physics::BodyType::Static) {
        if (auto* pw = physics::world_of(scene); pw && pw->has_body(agent)) pw->set_linear_velocity(agent, {});
    }
}

Agent2DState Navigator2D::agent_state(Entity agent) const {
    const auto it = agents_.find(agent);
    return it == agents_.end() ? Agent2DState{} : it->second.state;
}

void Navigator2D::update(Scene& scene, float dt) {
    ecs::World& w = scene.world();
    stats_.agents = stats_.moving = 0;
    stats_.avoidance_pairs = stats_.avoidance_infeasible = 0;
    std::erase_if(agents_, [&](const auto& kv) { return !w.alive(kv.first) || !w.has<NavAgent2DComponent>(kv.first); });
    bool any = false;
    w.each<NavAgent2DComponent>([&](Entity, NavAgent2DComponent&) { any = true; });
    if (!any) return;
    GAMUT_PROFILE_SCOPE("navigation.update_2d");
    check_timer_ -= dt;
    if (!grid_ || check_timer_ <= 0) {
        check_timer_ = 0.25f;
        (void)ensure_built(scene);
    }
    NavGrid2DComponent settings;
    w.each<NavGrid2DComponent>([&](Entity, NavGrid2DComponent& g) { settings = g; });
    physics::PhysicsWorld* pw = physics::world_of(scene);

    // 1. Preferred velocities along each agent's path.
    order_.clear();
    crowd_.clear();
    drive_.clear();
    bool any_walks = false;
    w.each<NavAgent2DComponent>([&](Entity e, NavAgent2DComponent& c) {
        Agent& a = agents_[e];
        a.state.active = true;
        ++stats_.agents;
        Vec2 vel{0, 0};
        const bool was_moving = a.state.has_destination && !a.state.reached;
        const Vec2 pos = position_2d(scene, e);
        if (a.state.has_destination && !a.state.reached) {
            a.since_plan += dt;
            if (a.planned_build != stats_.builds || (c.repath_interval > 0 && a.since_plan >= c.repath_interval)) (void)plan(scene, e, a);
            const Vec2 end = a.path.empty() ? pos : a.path.back();
            const Vec2 to_end{end.x - pos.x, end.y - pos.y};
            if (a.path.empty() || len2(to_end) <= std::max(c.stopping_distance, 0.01f)) {
                a.state.reached = true;
                a.state.remaining_distance = 0;
            } else {
                while (a.next + 1 < a.path.size() && len2(Vec2{a.path[a.next].x - pos.x, a.path[a.next].y - pos.y}) < 0.05f) ++a.next;
                const Vec2 target = a.path[std::min(a.next, a.path.size() - 1)];
                const Vec2 d{target.x - pos.x, target.y - pos.y};
                const float l = len2(d);
                // Do not overshoot the last waypoint in one step.
                const float last_leg = a.next + 1 >= a.path.size() ? l : 1e30f;
                const float speed = dt > 0 ? std::min(c.speed, last_leg / dt) : c.speed;
                if (l > 1e-6f) vel = {d.x / l * speed, d.y / l * speed};
                float remaining = l;
                for (std::size_t i = a.next; i + 1 < a.path.size(); ++i) remaining += len2(Vec2{a.path[i + 1].x - a.path[i].x, a.path[i + 1].y - a.path[i].y});
                a.state.remaining_distance = remaining;
            }
        }
        a.state.preferred_velocity = vel;
        const bool walking = was_moving && !a.state.reached;
        // Arrived agents may step aside for walkers (yield_when_arrived); they never walk back.
        const bool yields = !walking && a.state.has_destination && a.state.reached && c.yield_when_arrived;
        Avoidance2DAgent agent;
        agent.position = pos;
        agent.velocity = walking || (yields && a.yielding) ? a.state.velocity : Vec2{0, 0};
        agent.preferred = vel;
        agent.radius = std::max(c.radius, 0.0f);
        agent.max_speed = std::max(c.speed, 0.0f);
        agent.avoids = (walking || yields) && c.avoidance && c.radius > 0.0f;
        agent.yields = yields;
        any_walks |= walking && agent.avoids;
        order_.push_back(e);
        crowd_.push_back(agent);
        a.state.velocity = vel;
        // Moved only while walking (and once on arrival, to stop): idle agents stay under game
        // control. Yielding agents are driven only while (or right after) they step aside.
        drive_.push_back(was_moving || a.yielding ? 1 : 0);
        a.yielding = false;
    });

    // 2. Agent avoidance (ADR-0495).
    if (any_walks && crowd_.size() > 1) {
        Avoidance2DSettings as;
        as.horizon = std::max(settings.avoidance_horizon, 0.05f);
        as.neighbor_distance = std::max(settings.avoidance_neighbor_distance, 0.0f);
        Avoidance2DStats st;
        solve_avoidance_2d(crowd_, as, dt, avoided_, &st);
        stats_.avoidance_pairs = st.pairs;
        stats_.avoidance_infeasible = st.infeasible;
        for (std::size_t i = 0; i < crowd_.size(); ++i) {
            if (!crowd_[i].avoids) continue;
            Vec2 v = avoided_[i];
            // Never steer into static geometry: the grid is already grown by the agent radius.
            if (grid_ && dt > 0) {
                const Vec2 p = crowd_[i].position;
                const Vec2 next{p.x + v.x * dt, p.y + v.y * dt};
                if (grid_->blocked_at(next) && !grid_->blocked_at(p)) v = crowd_[i].preferred;
            }
            if (!std::isfinite(v.x) || !std::isfinite(v.y)) continue;
            Agent& a = agents_[order_[i]];
            a.state.velocity = v;
            if (a.state.reached && len2(v) > 0.05f) { // an arrived agent stepping aside
                a.yielding = true;
                drive_[i] = 1;
            } else if (a.state.reached) {
                a.state.velocity = {0, 0};
            }
        }
    }

    // 3. Move.
    for (std::size_t i = 0; i < order_.size(); ++i) {
        if (!drive_[i]) continue;
        const Entity e = order_[i];
        const NavAgent2DComponent* c = w.get<NavAgent2DComponent>(e);
        const Vec2 vel = agents_[e].state.velocity;
        if (len2(vel) > 0.01f) ++stats_.moving;
        if (w.has<physics::CharacterController2DComponent>(e)) {
            if (pw) pw->move_character(e, {vel.x, vel.y, 0});
        } else if (const auto* rb = w.get<physics::RigidBody2DComponent>(e); rb && rb->type != physics::BodyType::Static && pw && pw->has_body(e)) {
            pw->set_linear_velocity(e, {vel.x, vel.y, 0});
        } else if (auto* t = w.get<scene::Transform>(e)) {
            t->position.x += vel.x * dt;
            t->position.y += vel.y * dt;
        }
        if (c && c->rotate && len2(vel) > 0.01f) {
            if (auto* t = w.get<scene::Transform>(e)) t->rotation = math::Quat::axis_angle({0, 0, 1}, std::atan2(vel.y, vel.x));
        }
    }
}

} // namespace gamut::navigation
