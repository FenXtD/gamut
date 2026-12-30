// SPDX-License-Identifier: Apache-2.0
// Environment queries (ADR-0460). See query.hpp.
#include "gamut/ai/query.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <numbers>

namespace gamut::ai {

namespace {

Result<float> number_field(const json::Value& v, const char* key, float fallback, float lo, float hi, std::string_view path) {
    const json::Value* f = v.find(key);
    if (!f || f->is_null()) return fallback;
    if (!f->is_number()) return make_error(ErrorCode::ParseError, std::format("{}: \"{}\" must be a number", path, key));
    const float x = f->as_float();
    if (!std::isfinite(x) || x < lo || x > hi)
        return make_error(ErrorCode::ParseError, std::format("{}: \"{}\" must be between {:g} and {:g}", path, key, lo, hi));
    return x;
}

Result<std::string> key_field(const json::Value& v, const char* key, std::string_view path) {
    const json::Value* f = v.find(key);
    if (!f) return std::string("self");
    if (!f->is_string() || f->as_string().empty())
        return make_error(ErrorCode::ParseError, std::format("{}: \"{}\" must be \"self\" or a blackboard key", path, key));
    return f->as_string();
}

std::string_view kind_name(QueryTestKind k) {
    switch (k) {
    case QueryTestKind::Distance: return "distance";
    case QueryTestKind::Visible: return "visible";
    case QueryTestKind::Reachable: return "reachable";
    case QueryTestKind::Angle: return "angle";
    case QueryTestKind::Facing: return "facing";
    }
    return "?";
}

std::string_view prefer_name(QueryPrefer p) {
    switch (p) {
    case QueryPrefer::Near: return "near";
    case QueryPrefer::Far: return "far";
    default: return "none";
    }
}

} // namespace

Result<EnvQuery> query_from_json(const json::Value& v, std::string_view path) {
    if (!v.is_object()) return make_error(ErrorCode::ParseError, std::format("{}: a query must be an object", path));
    EnvQuery q;
    if (const json::Value* g = v.find("generator")) {
        const std::string name = g->as_string_or("");
        if (name == "ring") q.generator = QueryGenerator::Ring;
        else if (name == "grid") q.generator = QueryGenerator::Grid;
        else if (name == "tagged") q.generator = QueryGenerator::Tagged;
        else return make_error(ErrorCode::ParseError, std::format("{}: unknown generator \"{}\" (ring, grid or tagged)", path, name));
    }
    if (const json::Value* tag = v.find("tag")) q.tag = tag->as_string_or("");
    if (q.generator == QueryGenerator::Tagged && q.tag.empty())
        return make_error(ErrorCode::ParseError, std::format("{}: the tagged generator needs a \"tag\"", path));
    auto around = key_field(v, "around", path);
    if (!around) return std::move(around).error();
    q.around = std::move(*around);
    auto radius = number_field(v, "radius", q.radius, 0.0f, 1000.0f, path);
    if (!radius) return std::move(radius).error();
    q.radius = *radius;
    auto spacing = number_field(v, "spacing", q.spacing, 0.1f, 1000.0f, path);
    if (!spacing) return std::move(spacing).error();
    q.spacing = *spacing;
    auto eye = number_field(v, "eye_height", q.eye_height, 0.0f, 100.0f, path);
    if (!eye) return std::move(eye).error();
    q.eye_height = *eye;
    auto rings = number_field(v, "rings", static_cast<float>(q.rings), 1.0f, 32.0f, path);
    if (!rings) return std::move(rings).error();
    q.rings = static_cast<std::uint32_t>(*rings);
    auto per_ring = number_field(v, "per_ring", static_cast<float>(q.per_ring), 1.0f, 256.0f, path);
    if (!per_ring) return std::move(per_ring).error();
    q.per_ring = static_cast<std::uint32_t>(*per_ring);
    if (const json::Value* p = v.find("project")) q.project = p->as_bool(true);
    auto per_tick = number_field(v, "per_tick", static_cast<float>(q.per_tick), 0.0f, static_cast<float>(EnvQuery::kMaxCandidates), path);
    if (!per_tick) return std::move(per_tick).error();
    q.per_tick = static_cast<std::uint32_t>(*per_tick);
    auto restart = number_field(v, "restart_distance", q.restart_distance, 0.0f, 10000.0f, path);
    if (!restart) return std::move(restart).error();
    q.restart_distance = *restart;

    if (const json::Value* tests = v.find("tests")) {
        if (!tests->is_array()) return make_error(ErrorCode::ParseError, std::format("{}: \"tests\" must be an array", path));
        if (tests->as_array().size() > 32) return make_error(ErrorCode::LimitExceeded, std::format("{}: more than 32 tests", path));
        std::size_t i = 0;
        for (const json::Value& t : tests->as_array()) {
            const std::string tp = std::format("{}/tests/{}", path, i++);
            if (!t.is_object()) return make_error(ErrorCode::ParseError, tp + ": a test must be an object");
            QueryTest test;
            const std::string kind = t["test"].as_string_or("");
            if (kind == "distance") test.kind = QueryTestKind::Distance;
            else if (kind == "visible") test.kind = QueryTestKind::Visible;
            else if (kind == "reachable") test.kind = QueryTestKind::Reachable;
            else if (kind == "angle") test.kind = QueryTestKind::Angle;
            else if (kind == "facing") test.kind = QueryTestKind::Facing;
            else return make_error(ErrorCode::ParseError, std::format("{}: unknown test \"{}\" (distance, visible, reachable, angle or facing)", tp, kind));
            auto from = key_field(t, "from", tp);
            if (!from) return std::move(from).error();
            test.from = std::move(*from);
            const bool angle = test.kind == QueryTestKind::Angle || test.kind == QueryTestKind::Facing;
            if (test.kind == QueryTestKind::Angle) {
                auto toward = key_field(t, "toward", tp);
                if (!toward) return std::move(toward).error();
                test.toward = std::move(*toward);
            }
            auto mn = number_field(t, "min", 0.0f, 0.0f, angle ? 180.0f : 1e6f, tp);
            if (!mn) return std::move(mn).error();
            test.min = *mn;
            auto mx = number_field(t, "max", std::numeric_limits<float>::infinity(), 0.0f, angle ? 180.0f : 1e6f, tp);
            if (!mx) return std::move(mx).error();
            test.max = *mx;
            if (test.max < test.min) return make_error(ErrorCode::ParseError, tp + ": \"max\" is less than \"min\"");
            auto w = number_field(t, "weight", 1.0f, 0.0f, 1000.0f, tp);
            if (!w) return std::move(w).error();
            test.weight = *w;
            test.want = t["want"].as_bool(true);
            if (const json::Value* p = t.find("prefer")) {
                const std::string pn = p->as_string_or("");
                if (pn == "near") test.prefer = QueryPrefer::Near;
                else if (pn == "far") test.prefer = QueryPrefer::Far;
                else if (pn == "none") test.prefer = QueryPrefer::None;
                else return make_error(ErrorCode::ParseError, std::format("{}: \"prefer\" must be near, far or none", tp));
                if (test.kind == QueryTestKind::Visible && test.prefer != QueryPrefer::None)
                    return make_error(ErrorCode::ParseError, tp + ": a visible test filters only (no \"prefer\")");
            }
            q.tests.push_back(std::move(test));
        }
    }
    return q;
}

void query_to_json(const EnvQuery& q, json::Value& o) {
    const EnvQuery def;
    if (q.generator != def.generator)
        o.set("generator", std::string(q.generator == QueryGenerator::Grid ? "grid" : q.generator == QueryGenerator::Tagged ? "tagged" : "ring"));
    if (q.around != def.around) o.set("around", q.around);
    if (q.radius != def.radius) o.set("radius", q.radius);
    if (q.rings != def.rings) o.set("rings", q.rings);
    if (q.per_ring != def.per_ring) o.set("per_ring", q.per_ring);
    if (q.spacing != def.spacing) o.set("spacing", q.spacing);
    if (!q.tag.empty()) o.set("tag", q.tag);
    if (q.eye_height != def.eye_height) o.set("eye_height", q.eye_height);
    if (q.project != def.project) o.set("project", q.project);
    if (q.per_tick != def.per_tick) o.set("per_tick", q.per_tick);
    if (q.restart_distance != def.restart_distance) o.set("restart_distance", q.restart_distance);
    json::Value tests = json::Value::array();
    const QueryTest tdef;
    for (const QueryTest& t : q.tests) {
        json::Value j = json::Value::object();
        j.set("test", std::string(kind_name(t.kind)));
        if (t.from != tdef.from) j.set("from", t.from);
        if (t.kind == QueryTestKind::Angle && t.toward != tdef.toward) j.set("toward", t.toward);
        if (t.min != tdef.min) j.set("min", t.min);
        if (std::isfinite(t.max)) j.set("max", t.max);
        if (t.kind == QueryTestKind::Visible) j.set("want", t.want);
        if (t.prefer != tdef.prefer) j.set("prefer", std::string(prefer_name(t.prefer)));
        if (t.weight != tdef.weight) j.set("weight", t.weight);
        tests.push(std::move(j));
    }
    o.set("tests", std::move(tests));
}

std::string query_summary(const EnvQuery& q) {
    std::string s = q.generator == QueryGenerator::Tagged
                        ? std::format("\"{}\" within {:g} m of {}", q.tag, q.radius, q.around)
                        : std::format("{} {:g} m around {}", q.generator == QueryGenerator::Grid ? "grid" : "ring", q.radius, q.around);
    for (const QueryTest& t : q.tests) {
        switch (t.kind) {
        case QueryTestKind::Visible: s += t.want ? std::format(", seen by {}", t.from) : std::format(", hidden from {}", t.from); break;
        case QueryTestKind::Reachable: s += ", reachable"; break;
        case QueryTestKind::Angle: s += std::format(", angle at {} from {}", t.from, t.toward); break;
        case QueryTestKind::Facing: s += std::format(", {:g}-{:g} deg from where {} faces", t.min, std::isfinite(t.max) ? t.max : 180.0f, t.from); break;
        case QueryTestKind::Distance:
            s += std::format(", {} {}", t.prefer == QueryPrefer::Far ? "far from" : t.prefer == QueryPrefer::Near ? "near" : "distance to", t.from);
            break;
        }
    }
    return s;
}

std::vector<math::Vec3> query_candidates(const EnvQuery& q, math::Vec3 c, const std::vector<math::Vec3>& tagged) {
    std::vector<math::Vec3> out;
    const float r = std::max(q.radius, 0.0f);
    if (q.generator == QueryGenerator::Tagged) {
        for (const math::Vec3& p : tagged)
            if (math::length(p - c) <= r + 1e-4f) out.push_back(p);
        // Nearest first (stable, so equal distances keep entity order) and capped like the others.
        std::stable_sort(out.begin(), out.end(), [&](math::Vec3 a, math::Vec3 b) { return math::length(a - c) < math::length(b - c); });
        if (out.size() > EnvQuery::kMaxCandidates) out.resize(EnvQuery::kMaxCandidates);
    } else if (q.generator == QueryGenerator::Ring) {
        out.push_back(c);
        const std::uint32_t rings = std::max(q.rings, 1u);
        for (std::uint32_t k = 1; k <= rings && out.size() < EnvQuery::kMaxCandidates; ++k) {
            const float rr = r * static_cast<float>(k) / static_cast<float>(rings);
            const auto n = std::max<std::uint32_t>(3u, (std::max(q.per_ring, 1u) * k + rings - 1) / rings);
            // Offset alternate rings by half a step so points do not line up radially.
            const float phase = (k % 2 == 0) ? std::numbers::pi_v<float> / static_cast<float>(n) : 0.0f;
            for (std::uint32_t i = 0; i < n && out.size() < EnvQuery::kMaxCandidates; ++i) {
                const float a = phase + 2.0f * std::numbers::pi_v<float> * static_cast<float>(i) / static_cast<float>(n);
                out.push_back({c.x + std::sin(a) * rr, c.y, c.z + std::cos(a) * rr});
            }
        }
    } else {
        const float s = std::max(q.spacing, 0.1f);
        const int steps = static_cast<int>(std::min(std::floor(r / s), 1.0e5f));
        // Square shells outward from the centre, so hitting the cap keeps the nearest points.
        auto add = [&](int x, int z) {
            const float dx = static_cast<float>(x) * s, dz = static_cast<float>(z) * s;
            if (dx * dx + dz * dz <= r * r + 1e-4f) out.push_back({c.x + dx, c.y, c.z + dz});
            return out.size() < EnvQuery::kMaxCandidates;
        };
        if (!add(0, 0)) return out;
        for (int d = 1; d <= steps; ++d) {
            for (int x = -d; x <= d; ++x)
                if (!add(x, -d) || !add(x, d)) return out;
            for (int z = -d + 1; z <= d - 1; ++z)
                if (!add(-d, z) || !add(d, z)) return out;
        }
    }
    return out;
}

namespace {
std::optional<math::Vec3> resolve_key(const QueryWorld& world, const std::string& key) {
    if (key == "self") return world.self;
    return world.resolve ? world.resolve(key) : std::nullopt;
}
} // namespace

bool query_begin(const EnvQuery& q, const QueryWorld& world, QueryProgress& run) {
    run = {};
    run.started = true;
    const auto center = resolve_key(world, q.around);
    if (!center) {
        run.result.error = std::format("\"{}\" is not set", q.around);
        run.finished = true;
        return false;
    }
    run.from.resize(q.tests.size());
    run.toward.resize(q.tests.size());
    for (std::size_t t = 0; t < q.tests.size(); ++t) {
        const auto f = resolve_key(world, q.tests[t].from);
        if (!f) {
            run.result.error = std::format("\"{}\" is not set", q.tests[t].from);
            run.finished = true;
            return false;
        }
        run.from[t] = *f;
        if (q.tests[t].kind == QueryTestKind::Angle) {
            const auto to = resolve_key(world, q.tests[t].toward);
            if (!to) {
                run.result.error = std::format("\"{}\" is not set", q.tests[t].toward);
                run.finished = true;
                return false;
            }
            run.toward[t] = *to;
        }
        if (q.tests[t].kind == QueryTestKind::Facing && world.facing) {
            const auto dir = world.facing(q.tests[t].from);
            if (!dir) {
                run.result.error = std::format("\"{}\" has no facing (the facing test needs self or an entity)", q.tests[t].from);
                run.finished = true;
                return false;
            }
            run.toward[t] = math::Vec3{dir->x, 0, dir->z};
        }
    }
    std::vector<math::Vec3> pool;
    if (q.generator == QueryGenerator::Tagged && world.tagged) pool = world.tagged(q.tag);
    run.points = query_candidates(q, *center, pool);
    run.result.generated = static_cast<std::uint32_t>(run.points.size());
    run.center = *center;
    return true;
}

namespace {

// True when `around` or a test's `from` has moved more than restart_distance since the run
// started (ADR-1612). Keys that are no longer set do not count.
bool origins_moved(const EnvQuery& q, const QueryWorld& world, const QueryProgress& run) {
    const float lim2 = q.restart_distance * q.restart_distance;
    const auto moved = [&](const std::string& key, math::Vec3 was) {
        const auto now = resolve_key(world, key);
        return now && math::dot(*now - was, *now - was) > lim2;
    };
    if (moved(q.around, run.center)) return true;
    for (std::size_t t = 0; t < q.tests.size() && t < run.from.size(); ++t)
        if (moved(q.tests[t].from, run.from[t])) return true;
    return false;
}

} // namespace

bool query_step(const EnvQuery& q, const QueryWorld& world, QueryProgress& run, std::uint32_t budget) {
    if (!run.started) query_begin(q, world, run);
    if (run.finished) return true;
    if (q.restart_distance > 0 && budget > 0 && run.restarts < EnvQuery::kMaxRestarts && origins_moved(q, world, run)) {
        const std::uint32_t restarts = run.restarts + 1;
        query_begin(q, world, run);
        run.restarts = restarts;
        if (run.finished) return true;
    }
    QueryResult& res = run.result;
    auto& cands = run.survivors;
    const std::size_t end = budget == 0 ? run.points.size() : std::min<std::size_t>(run.points.size(), std::size_t(run.next) + budget);
    for (; run.next < end; ++run.next) {
        math::Vec3 p = run.points[run.next];
        if (q.project && world.project) {
            const auto snapped = world.project(p);
            if (!snapped) {
                ++res.filtered;
                res.rejected.push_back(p);
                continue;
            }
            p = *snapped;
            // Two candidates that snap to the same spot count once.
            const bool dup = std::any_of(cands.begin(), cands.end(), [&](const QueryProgress::Survivor& c) { return math::length(c.p - p) < 0.05f; });
            if (dup) {
                ++res.filtered;
                continue;
            }
        }
        QueryProgress::Survivor c{p, std::vector<float>(q.tests.size(), 0.0f), 0.0f};
        bool ok = true;
        for (std::size_t t = 0; t < q.tests.size() && t < run.from.size() && ok; ++t) {
            const QueryTest& test = q.tests[t];
            const math::Vec3 f = run.from[t];
            switch (test.kind) {
            case QueryTestKind::Distance: {
                const float d = math::length(p - f);
                ok = d >= test.min && d <= test.max;
                c.raw[t] = d;
                break;
            }
            case QueryTestKind::Visible: {
                const math::Vec3 up{0, q.eye_height, 0};
                const bool clear = !world.line_clear || world.line_clear(f + up, p + up);
                ok = clear == test.want;
                break;
            }
            case QueryTestKind::Angle: {
                // Ground-plane angle at `from` between the candidate and `toward`; a candidate or
                // `toward` on top of `from` has no direction and counts as 0 degrees.
                const math::Vec3 a{p.x - f.x, 0, p.z - f.z};
                const math::Vec3 b{run.toward[t].x - f.x, 0, run.toward[t].z - f.z};
                const float la = math::length(a), lb = math::length(b);
                float deg = 0.0f;
                if (la > 1e-4f && lb > 1e-4f)
                    deg = std::acos(std::clamp(math::dot(a, b) / (la * lb), -1.0f, 1.0f)) * 180.0f / std::numbers::pi_v<float>;
                ok = deg >= test.min && deg <= test.max;
                c.raw[t] = deg;
                break;
            }
            case QueryTestKind::Facing: {
                // Ground-plane angle between `from`'s facing and the candidate; no facing (an
                // unset callback, or one pointing straight up) or a candidate on top of `from`
                // counts as 0 degrees.
                const math::Vec3 a{p.x - f.x, 0, p.z - f.z};
                const math::Vec3 b = run.toward[t];
                const float la = math::length(a), lb = math::length(b);
                float deg = 0.0f;
                if (la > 1e-4f && lb > 1e-4f)
                    deg = std::acos(std::clamp(math::dot(a, b) / (la * lb), -1.0f, 1.0f)) * 180.0f / std::numbers::pi_v<float>;
                ok = deg >= test.min && deg <= test.max;
                c.raw[t] = deg;
                break;
            }
            case QueryTestKind::Reachable: {
                if (!world.path_length) {
                    c.raw[t] = math::length(p - f);
                    break;
                }
                const auto len = world.path_length(f, p);
                ok = len.has_value() && *len >= test.min && *len <= test.max;
                if (len) c.raw[t] = *len;
                break;
            }
            }
        }
        if (!ok) {
            ++res.filtered;
            res.rejected.push_back(p);
            continue;
        }
        cands.push_back(std::move(c));
    }
    if (run.next < run.points.size()) return false;
    // Normalise each scoring test over the survivors so weights compare like with like.
    for (std::size_t t = 0; t < q.tests.size(); ++t) {
        const QueryTest& test = q.tests[t];
        if (test.prefer == QueryPrefer::None || test.weight == 0.0f || cands.empty()) continue;
        float lo = cands.front().raw[t], hi = lo;
        for (const auto& c : cands) lo = std::min(lo, c.raw[t]), hi = std::max(hi, c.raw[t]);
        const float span = hi - lo;
        for (auto& c : cands) {
            const float n = span > 1e-6f ? (c.raw[t] - lo) / span : 1.0f;
            c.score += test.weight * (test.prefer == QueryPrefer::Far ? n : 1.0f - n);
        }
    }
    std::stable_sort(cands.begin(), cands.end(), [](const auto& x, const auto& y) { return x.score > y.score; });
    res.items.reserve(cands.size());
    for (const auto& c : cands) res.items.push_back({c.p, c.score});
    cands.clear();
    run.finished = true;
    return true;
}

QueryResult run_query(const EnvQuery& q, const QueryWorld& world) {
    QueryProgress run;
    if (query_begin(q, world, run)) query_step(q, world, run, 0);
    return std::move(run.result);
}

} // namespace gamut::ai
