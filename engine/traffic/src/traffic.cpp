// SPDX-License-Identifier: Apache-2.0
// Traffic (ADR-0167). See traffic.hpp for the model and file format.
#include "gamut/traffic/traffic.hpp"

#include "gamut/core/fs.hpp"
#include "gamut/core/hash.hpp"
#include "gamut/core/log.hpp"
#include "gamut/core/profiler.hpp"
#include "gamut/gameplay/framework.hpp"
#include "gamut/gameplay/sim_lod.hpp"
#include "gamut/gameplay/spline.hpp"
#include "gamut/physics/physics.hpp"
#include "gamut/scene/reflect.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <format>
#include <limits>
#include <mutex>
#include <string>
#include <queue>
#include <unordered_map>

namespace gamut::traffic {

using math::Vec3;

namespace {

constexpr Vec3 kUp{0, 1, 0};
constexpr float kLateralAccel = 3.0f; // m/s^2 used to cap connector speeds by curvature
constexpr float kMaxSubstep = 0.1f;   // s
// MOBIL lane changes (ADR-0289).
constexpr float kChangeTime = 3.0f;      // s to move across one lane
constexpr float kParkTime = 2.5f;        // s to pull over to the kerb after arriving (ADR-1439)
constexpr float kSafeBraking = 4.0f;     // m/s^2 the car cut in front of may have to brake, at most
constexpr float kChangeThreshold = 0.2f; // m/s^2 gain a change must bring
constexpr float kKerbBias = 0.3f;        // m/s^2 preference for the kerb-side lane
constexpr float kChangeGap = 1.0f;       // m bumper gap needed in the target lane, front and back
// Route-driven lane changes (ADR-1452): the route cost of a lane change, and the MOBIL bonus
// for a change towards the lane the route needs (a penalty for one away from it).
constexpr float kLaneChangeMetres = 15.0f;
constexpr float kLaneChangeSeconds = 1.5f;
constexpr float kRouteBias = 3.0f;       // m/s^2
constexpr float kAgentHalfWidth = 1.0f;  // m: an obstacle closer than this plus its radius to a lane is in the way (ADR-0290)
// Permissive junctions (ADR-1704): metres either side of a crossing point a car's body must be
// clear of, and the extra seconds a yielding turn wants before the oncoming car arrives.
constexpr float kConflictClear = 2.5f;
constexpr float kConflictCommit = 1.0f;    // m before the point: too late to stop, so go on
constexpr float kCrossingPatience = 10.0f; // s held inside a junction before driving through
// Gap acceptance (ADR-1709): a held driver's margin falls to this share over this many seconds.
constexpr float kGapFloor = 0.4f;
constexpr float kGapImpatience = 30.0f;


Vec3 flat(Vec3 v) noexcept { return {v.x, 0, v.z}; }

Vec3 safe_normalize(Vec3 v, Vec3 fallback) noexcept {
    const float l = math::length(v);
    return l > 1e-6f ? v * (1.0f / l) : fallback;
}

std::uint64_t mix(std::uint64_t h) noexcept {
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdull;
    h ^= h >> 33;
    h *= 0xc4ceb9fe1a85ec53ull;
    h ^= h >> 33;
    return h;
}

void finish_lane(Lane& lane) {
    lane.distance.assign(lane.points.size(), 0.0f);
    float acc = 0;
    for (std::size_t i = 1; i < lane.points.size(); ++i) {
        acc += math::length(lane.points[i] - lane.points[i - 1]);
        lane.distance[i] = acc;
    }
    lane.length = acc;
}

Vec3 cubic(Vec3 p0, Vec3 p1, Vec3 p2, Vec3 p3, float t) noexcept {
    const float u = 1.0f - t;
    return p0 * (u * u * u) + p1 * (3 * u * u * t) + p2 * (3 * u * t * t) + p3 * (t * t * t);
}

// Circumradius of three points in the horizontal plane (infinity when they are in a line).
float flat_radius(Vec3 a, Vec3 b, Vec3 c) noexcept {
    const Vec3 ab = flat(b - a), bc = flat(c - b), ca = flat(a - c);
    const float area2 = std::abs(ab.x * (c.z - a.z) - ab.z * (c.x - a.x)); // twice the area
    if (area2 < 1e-6f) return std::numeric_limits<float>::infinity();
    return math::length(ab) * math::length(bc) * math::length(ca) / (2.0f * area2);
}

// Smallest bend radius along a polyline.
float min_radius(const std::vector<Vec3>& p) noexcept {
    float best = std::numeric_limits<float>::infinity();
    for (std::size_t i = 1; i + 1 < p.size(); ++i) best = std::min(best, flat_radius(p[i - 1], p[i], p[i + 1]));
    return best;
}

std::vector<float> cumulative(const std::vector<Vec3>& p) {
    std::vector<float> d(p.size(), 0.0f);
    for (std::size_t i = 1; i < p.size(); ++i) d[i] = d[i - 1] + math::length(p[i] - p[i - 1]);
    return d;
}

// The part of polyline `p` (cumulative distances `d`) between distances s0 and s1, with the
// distance of each kept point measured from s0.
void slice(const std::vector<Vec3>& p, const std::vector<float>& d, float s0, float s1, std::vector<Vec3>& out,
           std::vector<float>& out_d) {
    auto at = [&](float s) {
        auto it = std::upper_bound(d.begin(), d.end(), s);
        std::size_t i = std::clamp<std::size_t>(static_cast<std::size_t>(it - d.begin()), 1, p.size() - 1);
        const float t = d[i] > d[i - 1] ? std::clamp((s - d[i - 1]) / (d[i] - d[i - 1]), 0.0f, 1.0f) : 0.0f;
        return p[i - 1] + (p[i] - p[i - 1]) * t;
    };
    out.clear();
    out_d.clear();
    out.push_back(at(s0));
    out_d.push_back(0.0f);
    for (std::size_t i = 0; i < p.size(); ++i)
        if (d[i] > s0 + 0.05f && d[i] < s1 - 0.05f) {
            out.push_back(p[i]);
            out_d.push_back(d[i] - s0);
        }
    out.push_back(at(s1));
    out_d.push_back(s1 - s0);
}

// A car's curve speeds scale with sqrt(its lateral acceleration / 3 m/s^2) (ADR-1606).
float curve_scale(const TrafficAgentComponent& c) {
    return std::sqrt(std::clamp(c.lateral_accel, 0.5f, 20.0f) / kLateralAccel);
}

// The speed limit of `lane` for car `c` (ADR-1606): a connector's turn speed scaled by the car's
// lateral acceleration, within the roads it joins and above 2 m/s; other lanes' limits as they are.
float agent_lane_limit(const LaneGraph& g, const TrafficAgentComponent& c, std::uint32_t lane) {
    const Lane& l = g.lanes[lane];
    if (!l.connector || !std::isfinite(l.curve_speed) || l.prev.empty() || l.next.empty()) return l.speed_limit;
    const float road = std::min(g.lanes[l.prev[0]].speed_limit, g.lanes[l.next[0]].speed_limit);
    return std::max(std::min(road, l.curve_speed * curve_scale(c)), 2.0f);
}

// Parking clear of junctions (ADR-1607): a car that will pull over never parks within
// kParkClear metres of a signalled junction. Goals are on driving lanes (nearest_lane skips
// connectors), so a destination inside a junction lands on an approach end or a leaving lane's
// start: the first moves back to kParkClear before the stop line, the second forward to
// kParkClear past the junction (never past the middle of a short lane).
constexpr float kParkClear = 12.0f;

void keep_parking_clear(const LaneGraph& g, std::uint32_t lane, float& distance) {
    if (lane >= g.lanes.size()) return;
    const Lane& l = g.lanes[lane];
    const auto signalled = [&](const std::vector<std::uint32_t>& list) {
        for (const std::uint32_t n : list)
            if (n < g.lanes.size() && g.lanes[n].signal != kNone) return true;
        return false;
    };
    const float half = 0.5f * l.length;
    if (signalled(l.next) && distance > l.length - kParkClear) distance = std::max(l.length - kParkClear, half);
    if (signalled(l.prev) && distance < kParkClear) distance = std::min(kParkClear, half);
}

struct Incident {
    std::uint32_t road;
    Vec3 out; // horizontal unit direction from the node along the road
};

} // namespace

// ---- road network --------------------------------------------------------------------------

RoadNetwork grid_network(std::uint32_t columns, std::uint32_t rows, float block, std::uint32_t lanes, Vec3 origin,
                         float speed_limit) {
    RoadNetwork net;
    columns = std::max<std::uint32_t>(columns, 1);
    rows = std::max<std::uint32_t>(rows, 1);
    const float cx = 0.5f * static_cast<float>(columns - 1), cz = 0.5f * static_cast<float>(rows - 1);
    for (std::uint32_t j = 0; j < rows; ++j)
        for (std::uint32_t i = 0; i < columns; ++i)
            net.add_node(origin + Vec3{(static_cast<float>(i) - cx) * block, 0, (static_cast<float>(j) - cz) * block});
    auto id = [&](std::uint32_t i, std::uint32_t j) { return j * columns + i; };
    for (std::uint32_t j = 0; j < rows; ++j)
        for (std::uint32_t i = 0; i < columns; ++i) {
            if (i + 1 < columns) net.add_road({id(i, j), id(i + 1, j), lanes, lanes, 3.5f, speed_limit});
            if (j + 1 < rows) net.add_road({id(i, j), id(i, j + 1), lanes, lanes, 3.5f, speed_limit});
        }
    return net;
}

Result<RoadNetwork> parse_road_network(const json::Value& doc) {
    if (!doc.is_object()) return make_error(ErrorCode::ParseError, "road network: expected a JSON object");
    if (doc["format"].as_string_or("") != "gamut.roads")
        return make_error(ErrorCode::ParseError, "road network: format must be \"gamut.roads\"");
    if (doc["version"].as_int(0) != 1)
        return make_error(ErrorCode::VersionMismatch, "road network: unsupported version " +
                                                          std::to_string(doc["version"].as_int(0)));
    RoadNetwork net;
    const json::Value& nodes = doc["nodes"];
    for (std::size_t i = 0; i < nodes.size(); ++i) {
        const json::Value& p = nodes[i]["position"];
        if (p.size() != 3) return make_error(ErrorCode::ParseError, "road network: node " + std::to_string(i) + " needs a 3-number position");
        net.add_node({p[0].as_float(), p[1].as_float(), p[2].as_float()});
    }
    const json::Value& roads = doc["roads"];
    for (std::size_t i = 0; i < roads.size(); ++i) {
        const json::Value& r = roads[i];
        Road road;
        const std::int64_t a = r["a"].as_int(-1), b = r["b"].as_int(-1);
        // Indices and lane counts past uint32 used to wrap (node 2^32 became node 0, 2^32 + 2
        // lanes became 2); they are refused or saturate so validate() reports them (ADR-1422).
        constexpr std::int64_t kU32 = std::numeric_limits<std::uint32_t>::max();
        if (a < 0 || b < 0 || a > kU32 || b > kU32)
            return make_error(ErrorCode::ParseError, "road network: road " + std::to_string(i) + " needs nodes a and b");
        road.a = static_cast<std::uint32_t>(a);
        road.b = static_cast<std::uint32_t>(b);
        road.lanes = static_cast<std::uint32_t>(std::clamp<std::int64_t>(r["lanes"].as_int(1), 0, kU32));
        road.lanes_back = static_cast<std::uint32_t>(std::clamp<std::int64_t>(r["lanes_back"].as_int(1), 0, kU32));
        road.lane_width = r["lane_width"].as_float(3.5f);
        road.speed_limit = r["speed_limit"].as_float(13.9f);
        // Lane arrows (ADR-1605): validate() checks the counts; a bad letter is a parse error.
        for (const auto& [key, out] : {std::pair{"arrows", &road.arrows}, std::pair{"arrows_back", &road.arrows_back}}) {
            const json::Value& list = r[key];
            for (std::size_t k = 0; k < list.size(); ++k) {
                const std::uint8_t bits = parse_turn_arrows(list[k].as_string());
                if (!bits)
                    return make_error(ErrorCode::ParseError, "road network: road " + std::to_string(i) + " " + key + " " + std::to_string(k) +
                                                                 " needs letters l, s, r or u");
                out->push_back(bits);
            }
        }
        const json::Value& shape = r["shape"];
        for (std::size_t k = 0; k < shape.size(); ++k) {
            const json::Value& p = shape[k];
            if (p.size() != 3)
                return make_error(ErrorCode::ParseError, "road network: road " + std::to_string(i) + " shape point " +
                                                             std::to_string(k) + " needs 3 numbers");
            road.shape.push_back({p[0].as_float(), p[1].as_float(), p[2].as_float()});
        }
        net.add_road(road);
    }
    if (auto problems = validate(net); !problems.empty())
        return make_error(ErrorCode::InvalidArgument, "road network: " + problems.front());
    return net;
}

Result<RoadNetwork> parse_road_network(std::string_view text) {
    auto doc = json::parse(text);
    if (!doc) return doc.error();
    return parse_road_network(doc.value());
}

json::Value road_network_to_json(const RoadNetwork& net) {
    json::Value doc = json::Value::object();
    doc.set("format", "gamut.roads");
    doc.set("version", 1);
    json::Value nodes = json::Value::array();
    for (const RoadNode& n : net.nodes) {
        json::Value p = json::Value::array();
        p.push(n.position.x);
        p.push(n.position.y);
        p.push(n.position.z);
        json::Value o = json::Value::object();
        o.set("position", std::move(p));
        nodes.push(std::move(o));
    }
    doc.set("nodes", std::move(nodes));
    json::Value roads = json::Value::array();
    for (const Road& r : net.roads) {
        json::Value o = json::Value::object();
        o.set("a", static_cast<std::int64_t>(r.a));
        o.set("b", static_cast<std::int64_t>(r.b));
        o.set("lanes", static_cast<std::int64_t>(r.lanes));
        o.set("lanes_back", static_cast<std::int64_t>(r.lanes_back));
        o.set("lane_width", r.lane_width);
        o.set("speed_limit", r.speed_limit);
        if (!r.shape.empty()) {
            json::Value shape = json::Value::array();
            for (const Vec3& p : r.shape) {
                json::Value q = json::Value::array();
                q.push(p.x);
                q.push(p.y);
                q.push(p.z);
                shape.push(std::move(q));
            }
            o.set("shape", std::move(shape));
        }
        for (const auto& [key, list] : {std::pair{"arrows", &r.arrows}, std::pair{"arrows_back", &r.arrows_back}}) {
            if (list->empty()) continue;
            json::Value a = json::Value::array();
            for (const std::uint8_t bits : *list) a.push(format_turn_arrows(bits));
            o.set(key, std::move(a));
        }
        roads.push(std::move(o));
    }
    doc.set("roads", std::move(roads));
    return doc;
}

std::vector<Vec3> road_centerline(const RoadNetwork& net, const Road& road, float spacing) {
    if (road.a >= net.nodes.size() || road.b >= net.nodes.size()) return {};
    std::vector<Vec3> k;
    k.reserve(road.shape.size() + 2);
    k.push_back(net.nodes[road.a].position);
    for (const Vec3& p : road.shape)
        if (math::length(p - k.back()) > 0.01f) k.push_back(p);
    if (math::length(net.nodes[road.b].position - k.back()) > 0.01f || k.size() == 1) k.push_back(net.nodes[road.b].position);
    if (k.size() <= 2) return k;
    // Centripetal Catmull-Rom (alpha 0.5; Barry-Goldman evaluation) through every control point,
    // with mirrored end points so the curve leaves each node towards its neighbour.
    spacing = std::max(spacing, 0.1f);
    const std::size_t n = k.size();
    auto ctrl = [&](std::ptrdiff_t i) {
        if (i < 0) return k[0] * 2.0f - k[1];
        if (i >= static_cast<std::ptrdiff_t>(n)) return k[n - 1] * 2.0f - k[n - 2];
        return k[static_cast<std::size_t>(i)];
    };
    std::vector<Vec3> out;
    out.push_back(k[0]);
    for (std::size_t i = 0; i + 1 < n; ++i) {
        const auto si = static_cast<std::ptrdiff_t>(i);
        const Vec3 p0 = ctrl(si - 1), p1 = ctrl(si), p2 = ctrl(si + 1), p3 = ctrl(si + 2);
        const float t0 = 0, t1 = t0 + std::sqrt(std::max(math::length(p1 - p0), 1e-4f));
        const float t2 = t1 + std::sqrt(std::max(math::length(p2 - p1), 1e-4f));
        const float t3 = t2 + std::sqrt(std::max(math::length(p3 - p2), 1e-4f));
        const int steps = math::ceil_to_int(math::length(p2 - p1) / spacing, 1, 512);
        for (int sidx = 1; sidx <= steps; ++sidx) {
            const float t = t1 + (t2 - t1) * static_cast<float>(sidx) / static_cast<float>(steps);
            const Vec3 a1 = p0 * ((t1 - t) / (t1 - t0)) + p1 * ((t - t0) / (t1 - t0));
            const Vec3 a2 = p1 * ((t2 - t) / (t2 - t1)) + p2 * ((t - t1) / (t2 - t1));
            const Vec3 a3 = p2 * ((t3 - t) / (t3 - t2)) + p3 * ((t - t2) / (t3 - t2));
            const Vec3 b1 = a1 * ((t2 - t) / (t2 - t0)) + a2 * ((t - t0) / (t2 - t0));
            const Vec3 b2 = a2 * ((t3 - t) / (t3 - t1)) + a3 * ((t - t1) / (t3 - t1));
            out.push_back(sidx == steps ? p2 : b1 * ((t2 - t) / (t2 - t1)) + b2 * ((t - t1) / (t2 - t1)));
        }
    }
    return out;
}

std::vector<std::string> validate(const RoadNetwork& net) {
    std::vector<std::string> out;
    const auto n = static_cast<std::uint32_t>(net.nodes.size());
    for (std::size_t i = 0; i < net.roads.size(); ++i) {
        const Road& r = net.roads[i];
        const std::string name = "road " + std::to_string(i);
        if (r.a >= n || r.b >= n) {
            out.push_back(name + " refers to a missing node");
            continue;
        }
        if (r.a == r.b) out.push_back(name + " starts and ends at the same node");
        else if (math::length(flat(net.nodes[r.b].position - net.nodes[r.a].position)) < 1.0f)
            out.push_back(name + " is shorter than 1 m");
        if (r.lanes + r.lanes_back == 0) out.push_back(name + " has no lanes");
        if (r.lanes > 8 || r.lanes_back > 8) out.push_back(name + " has more than 8 lanes in one direction");
        // Upper bounds too (ADR-1942): an infinite or 1e38 width or limit passed the old checks
        // and turned lane offsets, curve radii and travel times into Inf/NaN car positions.
        if (!(r.lane_width > 0.5f && r.lane_width <= kMaxLaneWidth))
            out.push_back(std::format("{} lane width must be above 0.5 m and at most {} m", name, kMaxLaneWidth));
        if (!(r.speed_limit > 0 && r.speed_limit <= kMaxSpeedLimit))
            out.push_back(std::format("{} speed limit must be positive and at most {} m/s", name, kMaxSpeedLimit));
        if (r.shape.size() > 1024) out.push_back(name + " has more than 1024 shape points");
        if (!r.arrows.empty() && r.arrows.size() != r.lanes) out.push_back(name + " needs one arrow per lane (arrows)");
        if (!r.arrows_back.empty() && r.arrows_back.size() != r.lanes_back) out.push_back(name + " needs one arrow per lane (arrows_back)");
        for (const auto* list : {&r.arrows, &r.arrows_back})
            for (const std::uint8_t bits : *list)
                if (bits == 0 || bits > 15) {
                    out.push_back(name + " has a lane with no arrow");
                    break;
                }
        bool finite = true;
        for (const Vec3& p : r.shape) finite = finite && std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z);
        if (!finite) out.push_back(name + " has a non-finite shape point");
        else if (!r.shape.empty() && r.shape.size() <= 1024 && r.a < n && r.b < n) {
            const float half = 0.5f * static_cast<float>(r.lanes + r.lanes_back) * r.lane_width;
            if (min_radius(road_centerline(net, r)) < half)
                out.push_back(name + " bends tighter than the road is wide");
        }
    }
    for (std::size_t i = 0; i < net.nodes.size(); ++i) {
        const Vec3 p = net.nodes[i].position;
        if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z))
            out.push_back("node " + std::to_string(i) + " has a non-finite position");
    }
    return out;
}

std::uint8_t parse_turn_arrows(std::string_view letters) noexcept {
    std::uint8_t bits = 0;
    for (const char ch : letters) {
        switch (ch) {
        case 'l': case 'L': bits |= kArrowLeft; break;
        case 's': case 'S': bits |= kArrowStraight; break;
        case 'r': case 'R': bits |= kArrowRight; break;
        case 'u': case 'U': bits |= kArrowUTurn; break;
        default: return 0;
        }
    }
    return bits;
}

std::string format_turn_arrows(std::uint8_t arrows) {
    std::string s;
    if (arrows & kArrowLeft) s += 'l';
    if (arrows & kArrowStraight) s += 's';
    if (arrows & kArrowRight) s += 'r';
    if (arrows & kArrowUTurn) s += 'u';
    return s;
}

// ---- lane graph ----------------------------------------------------------------------------

Vec3 LaneGraph::point_at(std::uint32_t lane, float s, Vec3* tangent) const {
    if (lane >= lanes.size() || lanes[lane].points.empty()) {
        if (tangent) *tangent = {0, 0, 1};
        return {};
    }
    const Lane& l = lanes[lane];
    if (l.points.size() == 1) {
        if (tangent) *tangent = {0, 0, 1};
        return l.points[0];
    }
    s = std::clamp(s, 0.0f, l.length);
    auto it = std::upper_bound(l.distance.begin(), l.distance.end(), s);
    std::size_t i = static_cast<std::size_t>(it - l.distance.begin());
    i = std::clamp<std::size_t>(i, 1, l.points.size() - 1);
    const float d0 = l.distance[i - 1], d1 = l.distance[i];
    const float t = d1 > d0 ? (s - d0) / (d1 - d0) : 0.0f;
    if (tangent) *tangent = safe_normalize(l.points[i] - l.points[i - 1], {0, 0, 1});
    return l.points[i - 1] + (l.points[i] - l.points[i - 1]) * t;
}

float LaneGraph::stretch_at(std::uint32_t lane, float s) const {
    if (lane >= lanes.size()) return 1.0f;
    const Lane& l = lanes[lane];
    if (l.connector || l.road == kNone || l.points.size() < 2) return 1.0f;
    auto it = std::upper_bound(l.distance.begin(), l.distance.end(), std::clamp(s, 0.0f, l.length));
    std::size_t i = static_cast<std::size_t>(it - l.distance.begin());
    i = std::clamp<std::size_t>(i, 1, l.points.size() - 1);
    const float dd = l.distance[i] - l.distance[i - 1];
    if (dd < 1e-3f) return 1.0f;
    return std::clamp(math::length(l.points[i] - l.points[i - 1]) / dd, 0.25f, 4.0f);
}

Light LaneGraph::light(std::uint32_t lane, double t, const std::vector<SignalState>* state) const {
    if (lane >= lanes.size()) return Light::Green;
    const Lane& l = lanes[lane];
    if (!l.connector || l.signal >= signals.size()) return Light::Green;
    const Signal& sig = signals[l.signal];
    if (sig.actuated && state && l.signal < state->size()) {
        const SignalState& st = (*state)[l.signal];
        return st.phase == l.phase ? st.stage : Light::Red;
    }
    const double cycle = sig.cycle();
    if (!(cycle > 0)) return Light::Green;
    double local = std::fmod(t + static_cast<double>(sig.offset), cycle);
    if (local < 0) local += cycle;
    // Phases may differ in length (protected turns, ADR-1703): walk them to the current one.
    std::uint32_t current = 0;
    double start = 0;
    for (; current + 1 < sig.phases; ++current) {
        const double slot = static_cast<double>(sig.phase_green(current) + sig.amber + sig.all_red);
        if (local < start + slot) break;
        start += slot;
    }
    if (current != l.phase) return Light::Red;
    const double within = local - start;
    const double green = sig.phase_green(current);
    if (within < green) return Light::Green;
    if (within < green + static_cast<double>(sig.amber)) return Light::Amber;
    return Light::Red;
}

void step_signals(const LaneGraph& graph, std::vector<SignalState>& state, const std::vector<std::uint32_t>& calls, float dt,
                  const std::vector<std::uint32_t>* holds) {
    state.resize(graph.signals.size());
    if (!std::isfinite(dt) || dt < 0) dt = 0;
    for (std::size_t i = 0; i < graph.signals.size(); ++i) {
        const Signal& sig = graph.signals[i];
        if (!sig.actuated || sig.phases == 0) continue;
        SignalState& st = state[i];
        if (st.phase >= sig.phases) st = {};
        const std::uint32_t mask = sig.phases >= 32 ? ~0u : (1u << sig.phases) - 1u;
        st.calls = (i < calls.size() ? calls[i] : 0u) & mask;
        const std::uint32_t held = holds && i < holds->size() ? (*holds)[i] & mask : 0u;
        const std::uint32_t mine = st.phase < 32 ? 1u << st.phase : 0u;
        const std::uint32_t wanted = st.calls & ~held; // called phases that may start
        st.elapsed += dt;
        switch (st.stage) {
        case Light::Green: {
            const bool others = (wanted & ~mine) != 0;
            st.gap = (st.calls & mine) ? 0.0f : st.gap + dt;
            st.called = others ? st.called + dt : 0.0f;
            const float most = sig.phase_green(st.phase);
            const float least = std::min(sig.min_green, most);
            if (others && st.elapsed >= least && (st.gap >= sig.passage || st.called >= most)) {
                st.stage = Light::Amber;
                st.elapsed = 0;
            }
            break;
        }
        case Light::Amber:
            if (st.elapsed >= sig.amber) {
                st.stage = Light::Red;
                st.elapsed -= sig.amber;
            }
            break;
        case Light::Red: {
            if (st.elapsed < sig.all_red) break;
            // The next called phase in order that may start. Calls only on held phases: wait in
            // all-red for the pedestrians. No calls at all (they went away): the next free phase.
            const std::uint32_t pool = wanted != 0 ? wanted : (st.calls != 0 ? 0u : mask & ~held);
            if (pool == 0) break;
            std::uint32_t next = st.phase;
            for (std::uint32_t k = 1; k <= sig.phases; ++k) {
                const std::uint32_t p = (st.phase + k) % sig.phases;
                if (p < 32 && (pool & (1u << p))) {
                    next = p;
                    break;
                }
            }
            st.phase = next;
            st.stage = Light::Green;
            st.elapsed = 0;
            st.gap = 0;
            st.called = 0;
            break;
        }
        }
    }
}

float traffic_gap_margin(const TrafficAgentComponent& c) {
    const float base = std::clamp(std::isfinite(c.gap_acceptance) ? c.gap_acceptance : 1.5f, 0.2f, 6.0f);
    const float waited = std::isfinite(c.crossing_wait) ? std::max(c.crossing_wait, 0.0f) : 0.0f;
    return base * std::max(kGapFloor, 1.0f - (1.0f - kGapFloor) * waited / kGapImpatience);
}

float observed_red_wait(const PhaseWaits& w) {
    if (!(w.count > 0.25f) || !(w.total > 0)) return -1.0f;
    const float mean = w.sum / w.count;
    const float v = (0.5f * w.squares + w.uncalled * mean) / w.total;
    return std::isfinite(v) ? std::max(v, 0.0f) : -1.0f;
}

float LaneGraph::total_length() const {
    float t = 0;
    for (const Lane& l : lanes) t += l.length;
    return t;
}

std::uint32_t LaneGraph::nearest_lane(Vec3 p, float* s_out) const {
    std::uint32_t best = kNone;
    float best_d2 = std::numeric_limits<float>::infinity(), best_s = 0;
    for (std::uint32_t li = 0; li < lanes.size(); ++li) {
        const Lane& l = lanes[li];
        if (l.connector) continue;
        for (std::size_t i = 1; i < l.points.size(); ++i) {
            const Vec3 a = l.points[i - 1], ab = l.points[i] - a;
            const float len2 = math::dot(ab, ab);
            const float t = len2 > 0 ? std::clamp(math::dot(p - a, ab) / len2, 0.0f, 1.0f) : 0.0f;
            const Vec3 q = a + ab * t;
            const float d2 = math::dot(p - q, p - q);
            if (d2 < best_d2) {
                best_d2 = d2;
                best = li;
                best_s = l.distance[i - 1] + t * (l.distance[i] - l.distance[i - 1]);
            }
        }
    }
    if (s_out) *s_out = best_s;
    return best;
}

namespace {

// Driving lanes of one direction of a curved road (ADR-0304): the centre line trimmed by the
// clearance at each end, offset sideways per lane along its local normal. Every lane measures
// distance along the trimmed centre line so neighbours stay aligned for lane changes; bends
// whose radius caps the speed (lateral acceleration kLateralAccel) are listed in `bends`.
void build_curved_lanes(LaneGraph& g, const Road& r, std::uint32_t ri, int dir, const std::vector<Vec3>& center,
                        float ra, float rb, float side, float spacing, std::vector<std::uint32_t>& ids) {
    std::vector<Vec3> poly = center;
    if (dir == 1) std::reverse(poly.begin(), poly.end());
    const std::vector<float> d = cumulative(poly);
    const float len = d.back();
    if (ra + rb > len - 1.0f) {
        const float k = std::max(len - 1.0f, 0.0f) / std::max(ra + rb, 1e-3f);
        ra *= k;
        rb *= k;
    }
    std::vector<Vec3> q;
    std::vector<float> qd;
    slice(poly, d, ra, len - rb, q, qd);
    const std::uint32_t count = dir == 0 ? r.lanes : r.lanes_back;
    const std::uint32_t other = dir == 0 ? r.lanes_back : r.lanes;
    const float divider = 0.5f * (static_cast<float>(other) - static_cast<float>(count)) * r.lane_width;
    std::vector<Vec3> right(q.size());
    for (std::size_t i = 0; i < q.size(); ++i) {
        const Vec3 t = q[std::min(i + 1, q.size() - 1)] - q[i == 0 ? 0 : i - 1];
        right[i] = safe_normalize(math::cross(flat(t), kUp), {1, 0, 0}) * side;
    }
    for (std::uint32_t k = 0; k < count; ++k) {
        const float off = divider + (static_cast<float>(count - k) - 0.5f) * r.lane_width;
        Lane lane;
        lane.road = ri;
        lane.node = dir == 0 ? r.b : r.a;
        lane.index = k;
        lane.speed_limit = r.speed_limit;
        lane.width = r.lane_width;
        lane.points.resize(q.size());
        for (std::size_t i = 0; i < q.size(); ++i) lane.points[i] = q[i] + right[i] * off;
        lane.distance = qd;
        lane.length = qd.back();
        // Radius from the points about one sample spacing either side, so closely spaced points
        // (where the trimmed ends meet the samples) do not read as sharp bends.
        for (std::size_t i = 1; i + 1 < q.size(); ++i) {
            std::size_t lo = i - 1, hi = i + 1;
            while (lo > 0 && qd[i] - qd[lo] < spacing) --lo;
            while (hi + 1 < q.size() && qd[hi] - qd[i] < spacing) ++hi;
            const float v = std::sqrt(kLateralAccel * flat_radius(lane.points[lo], lane.points[i], lane.points[hi]));
            if (v < 2.0f * r.speed_limit) lane.bends.emplace_back(qd[i], std::max(v, 2.0f)); // ADR-1606: x2 for cautious cars
        }
        ids.push_back(static_cast<std::uint32_t>(g.lanes.size()));
        g.lanes.push_back(std::move(lane));
    }
}

} // namespace

namespace {

// Where polylines `a` and `b` first cross in plan view, as distances along each (ADR-1704).
bool first_crossing(const Lane& a, const Lane& b, float& sa, float& sb) {
    for (std::size_t i = 1; i < a.points.size(); ++i) {
        const Vec3 p = a.points[i - 1], r = a.points[i] - p;
        for (std::size_t j = 1; j < b.points.size(); ++j) {
            const Vec3 q = b.points[j - 1], u = b.points[j] - q;
            const float den = r.x * u.z - r.z * u.x;
            if (std::abs(den) < 1e-6f) continue;
            const Vec3 w = q - p;
            const float t = (w.x * u.z - w.z * u.x) / den, v = (w.x * r.z - w.z * r.x) / den;
            if (t < 0.0f || t > 1.0f || v < 0.0f || v > 1.0f) continue;
            sa = a.distance[i - 1] + t * (a.distance[i] - a.distance[i - 1]);
            sb = b.distance[j - 1] + v * (b.distance[j] - b.distance[j - 1]);
            return true;
        }
    }
    return false;
}

} // namespace

LaneGraph build_lane_graph(const RoadNetwork& net, const LaneGraphSettings& settings) {
    GAMUT_PROFILE_SCOPE("traffic.build_lane_graph");
    LaneGraph g;
    g.settings = settings;
    const auto node_count = static_cast<std::uint32_t>(net.nodes.size());
    const float side = settings.left_hand ? -1.0f : 1.0f;

    // Usable roads and each node's incident roads.
    std::vector<std::vector<Incident>> incident(node_count);
    std::vector<bool> usable(net.roads.size(), false);
    std::vector<std::vector<Vec3>> centerline(net.roads.size()); // curved roads only (ADR-0304)
    for (std::uint32_t ri = 0; ri < net.roads.size(); ++ri) {
        const Road& r = net.roads[ri];
        if (r.a >= node_count || r.b >= node_count || r.a == r.b || r.lanes + r.lanes_back == 0) continue;
        const Vec3 d = flat(net.nodes[r.b].position - net.nodes[r.a].position);
        if (math::length(d) < 1.0f) continue;
        usable[ri] = true;
        const Vec3 u = math::normalize(d);
        if (r.shape.empty()) {
            incident[r.a].push_back({ri, u});
            incident[r.b].push_back({ri, u * -1.0f});
        } else {
            centerline[ri] = road_centerline(net, r, settings.curve_spacing);
            const auto& c = centerline[ri];
            incident[r.a].push_back({ri, safe_normalize(flat(c[1] - c[0]), u)});
            incident[r.b].push_back({ri, safe_normalize(flat(c[c.size() - 2] - c.back()), u * -1.0f)});
        }
    }
    // Stable angular order around each node (signal phases follow it).
    for (auto& list : incident)
        std::sort(list.begin(), list.end(), [](const Incident& x, const Incident& y) {
            const float ax = std::atan2(x.out.x, x.out.z), ay = std::atan2(y.out.x, y.out.z);
            return ax != ay ? ax < ay : x.road < y.road;
        });

    // Clearance radius per node: half the widest incident road plus a kerb margin.
    std::vector<float> radius(node_count, 0.0f);
    for (std::uint32_t n = 0; n < node_count; ++n) {
        float widest = 0;
        for (const Incident& inc : incident[n]) {
            const Road& r = net.roads[inc.road];
            widest = std::max(widest, 0.5f * static_cast<float>(r.lanes + r.lanes_back) * r.lane_width);
        }
        if (incident[n].size() >= 3) radius[n] = settings.intersection_radius > 0 ? settings.intersection_radius : widest + 1.5f;
        else if (incident[n].size() == 2) radius[n] = widest + 0.5f;
        else radius[n] = widest; // dead end: room for a U-turn
    }

    // Driving lanes. lane_ids[road][dir] lists lanes (kerb first); dir 0 = a->b, 1 = b->a.
    std::vector<std::array<std::vector<std::uint32_t>, 2>> lane_ids(net.roads.size());
    for (std::uint32_t ri = 0; ri < net.roads.size(); ++ri) {
        if (!usable[ri]) continue;
        const Road& r = net.roads[ri];
        for (int dir = 0; dir < 2; ++dir) {
            const std::uint32_t from = dir == 0 ? r.a : r.b, to = dir == 0 ? r.b : r.a;
            const std::uint32_t count = dir == 0 ? r.lanes : r.lanes_back;
            const std::uint32_t other = dir == 0 ? r.lanes_back : r.lanes;
            if (!centerline[ri].empty()) {
                build_curved_lanes(g, r, ri, dir, centerline[ri], radius[from], radius[to], side, std::max(settings.curve_spacing, 0.1f),
                                   lane_ids[ri][static_cast<std::size_t>(dir)]);
                continue;
            }
            const Vec3 pa = net.nodes[from].position, pb = net.nodes[to].position;
            const float len = math::length(flat(pb - pa));
            float ra = radius[from], rb = radius[to];
            if (ra + rb > len - 1.0f) {
                const float k = std::max(len - 1.0f, 0.0f) / std::max(ra + rb, 1e-3f);
                ra *= k;
                rb *= k;
            }
            const Vec3 d3 = pb - pa;
            const Vec3 right = safe_normalize(math::cross(flat(d3), kUp), {1, 0, 0}) * side;
            const float divider = 0.5f * (static_cast<float>(other) - static_cast<float>(count)) * r.lane_width;
            for (std::uint32_t k = 0; k < count; ++k) {
                const float off = divider + (static_cast<float>(count - k) - 0.5f) * r.lane_width;
                Lane lane;
                lane.road = ri;
                lane.node = to;
                lane.index = k;
                lane.speed_limit = r.speed_limit;
                lane.width = r.lane_width;
                const Vec3 a0 = pa + d3 * (ra / len) + right * off;
                const Vec3 b0 = pb - d3 * (rb / len) + right * off;
                lane.points = {a0, b0};
                finish_lane(lane);
                lane_ids[ri][static_cast<std::size_t>(dir)].push_back(static_cast<std::uint32_t>(g.lanes.size()));
                g.lanes.push_back(std::move(lane));
            }
        }
    }

    // Neighbouring lanes on the same road and direction (ADR-0289).
    for (const auto& dirs : lane_ids)
        for (const auto& ids : dirs)
            for (std::size_t k = 0; k < ids.size(); ++k) {
                if (k + 1 < ids.size()) g.lanes[ids[k]].inner = ids[k + 1];
                if (k > 0) g.lanes[ids[k]].outer = ids[k - 1];
            }

    // Signals at nodes with 3+ roads.
    std::vector<std::uint32_t> signal_of(node_count, kNone);
    for (std::uint32_t n = 0; n < node_count; ++n) {
        if (incident[n].size() < 3) continue;
        Signal s;
        s.node = n;
        s.phases = static_cast<std::uint32_t>(incident[n].size());
        s.green = std::max(settings.green, 0.1f);
        s.amber = std::max(settings.amber, 0.0f);
        s.all_red = std::max(settings.all_red, 0.0f);
        s.turn_green = std::max(settings.turn_green, 0.1f);
        s.actuated = settings.actuated;
        s.min_green = std::max(settings.min_green, 0.1f);
        s.passage = std::max(settings.passage, 0.0f);
        signal_of[n] = static_cast<std::uint32_t>(g.signals.size());
        g.signals.push_back(s);
    }

    // Protected-turn plans (ADR-1703): pair each approach with the one most nearly opposite it
    // (both must choose each other), when both arrive with two or more lanes: on a single lane a
    // car waiting for its turn phase would hold up the through traffic behind it. In angular order, a pair gets a turn phase (turns across
    // traffic and U-turns) and then a through phase (straight and towards the kerb); an
    // approach without a partner gets one phase for everything. Permissive turns (ADR-1704):
    // pairs that do not get protected turns (any lane count) share one phase, and their turns
    // across traffic yield. Empty plan = split phase.
    struct PhasePlan {
        std::uint32_t through{0}, turn{0};
        bool paired{false}, permissive{false};
    };
    std::vector<std::vector<PhasePlan>> phase_plan(node_count);
    if (settings.protected_turns || settings.permissive_turns)
        for (std::uint32_t n = 0; n < node_count; ++n) {
            if (signal_of[n] == kNone) continue;
            const auto& list = incident[n];
            const auto k = static_cast<std::uint32_t>(list.size());
            const auto lanes_in = [&](std::uint32_t i) {
                const Road& r = net.roads[list[i].road];
                return lane_ids[list[i].road][r.b == n ? 0 : 1].size();
            };
            const auto wide = [&](std::uint32_t i) { return lanes_in(i) >= 2; };
            const auto pairable = [&](std::uint32_t i) {
                return lanes_in(i) >= 1 && (settings.permissive_turns || (settings.protected_turns && wide(i)));
            };
            std::vector<std::uint32_t> best(k, kNone);
            for (std::uint32_t i = 0; i < k; ++i) {
                if (!pairable(i)) continue;
                float lowest = -0.7f; // about 135 degrees apart or more
                for (std::uint32_t j = 0; j < k; ++j) {
                    if (j == i || !pairable(j)) continue;
                    const float d = math::dot(list[i].out, list[j].out);
                    if (d < lowest) {
                        lowest = d;
                        best[i] = j;
                    }
                }
            }
            std::vector<std::uint32_t> partner(k, kNone);
            bool paired = false;
            for (std::uint32_t i = 0; i < k; ++i)
                if (best[i] != kNone && best[best[i]] == i) {
                    partner[i] = best[i];
                    paired = true;
                }
            if (!paired) continue;
            Signal& sg = g.signals[signal_of[n]];
            auto& plan = phase_plan[n];
            plan.assign(k, PhasePlan{});
            std::vector<bool> placed(k, false);
            std::uint32_t phase = 0;
            sg.turn_phase.clear();
            for (std::uint32_t i = 0; i < k; ++i) {
                if (placed[i]) continue;
                placed[i] = true;
                if (partner[i] == kNone) {
                    plan[i] = {phase, phase, false, false};
                    sg.turn_phase.push_back(0);
                    ++phase;
                    continue;
                }
                placed[partner[i]] = true;
                if (settings.protected_turns && wide(i) && wide(partner[i])) {
                    plan[i] = plan[partner[i]] = {phase + 1, phase, true, false};
                    sg.turn_phase.push_back(1);
                    sg.turn_phase.push_back(0);
                    phase += 2;
                } else {
                    plan[i] = plan[partner[i]] = {phase, phase, true, true};
                    sg.turn_phase.push_back(0);
                    sg.permissive = true;
                    ++phase;
                }
            }
            sg.phases = phase;
        }

    // Connectors: from every lane arriving at a node to the lanes leaving on the other roads.
    auto arriving = [&](std::uint32_t road, std::uint32_t node) -> const std::vector<std::uint32_t>& {
        return lane_ids[road][net.roads[road].b == node ? 0 : 1];
    };
    auto leaving = [&](std::uint32_t road, std::uint32_t node) -> const std::vector<std::uint32_t>& {
        return lane_ids[road][net.roads[road].a == node ? 0 : 1];
    };
    const float spacing = std::max(settings.connector_spacing, 0.1f);
    for (std::uint32_t n = 0; n < node_count; ++n) {
        const auto& list = incident[n];
        const bool dead_end = list.size() == 1;
        for (std::uint32_t pi = 0; pi < list.size(); ++pi) {
            const std::uint32_t in_road = list[pi].road;
            const auto& ins = arriving(in_road, n);
            const auto in_count = static_cast<std::uint32_t>(ins.size());
            // Lane arrows (ADR-1605) of this approach, read at junctions of 3+ roads.
            const Road& in_r = net.roads[in_road];
            const auto& arrows = in_r.b == n ? in_r.arrows : in_r.arrows_back;
            const bool arrowed = list.size() >= 3 && arrows.size() == in_count;
            for (const std::uint32_t in_lane : ins) {
                for (const Incident& outgoing : list) {
                    if (arrowed) {
                        const Lane& from = g.lanes[in_lane];
                        const std::uint8_t allowed = arrows[std::min<std::uint32_t>(from.index, in_count - 1)];
                        std::uint8_t move = kArrowUTurn;
                        if (outgoing.road != in_road) {
                            const Vec3 fwd = safe_normalize(flat(from.points.back() - from.points[from.points.size() - 2]), {0, 0, 1});
                            const float right = math::dot(outgoing.out, math::cross(fwd, kUp)); // driver's right, either hand
                            const bool straight = math::dot(outgoing.out, fwd) > 0.0f && std::abs(right) < 0.5f;
                            move = straight ? kArrowStraight : right > 0.0f ? kArrowRight : kArrowLeft;
                        }
                        if (!(allowed & move)) continue;
                    } else if (outgoing.road == in_road && !(dead_end && settings.u_turns_at_dead_ends)) {
                        continue;
                    }
                    const auto& outs = leaving(outgoing.road, n);
                    if (outs.empty()) continue;
                    if (!arrowed && settings.turn_lanes && list.size() >= 3 && in_count >= 2) {
                        // Turn lanes (ADR-1452): which way this movement turns, seen from the
                        // approach (towards the kerb is right in right-hand traffic).
                        const Lane& from = g.lanes[in_lane];
                        const Vec3 fwd = safe_normalize(flat(from.points.back() - from.points[from.points.size() - 2]), {0, 0, 1});
                        const float kerbward = math::dot(outgoing.out, math::cross(fwd, kUp)) * side;
                        const float ahead = math::dot(outgoing.out, fwd);
                        const bool straight = ahead > 0.0f && std::abs(kerbward) < 0.5f;
                        const bool to_kerb = !straight && kerbward > 0.0f && outgoing.road != in_road;
                        if (to_kerb && from.index != 0) continue;
                        if (!straight && !to_kerb && from.index + 1 != in_count) continue;
                    }
                    const std::uint32_t idx = std::min<std::uint32_t>(g.lanes[in_lane].index, static_cast<std::uint32_t>(outs.size() - 1));
                    const std::uint32_t out_lane = outs[idx];
                    const Lane& li = g.lanes[in_lane];
                    const Lane& lo = g.lanes[out_lane];
                    const Vec3 p0 = li.points.back(), p3 = lo.points.front();
                    // End tangents of the lanes joined (their last and first segments: roads may curve).
                    const Vec3 t0 = safe_normalize(li.points.back() - li.points[li.points.size() - 2], {0, 0, 1});
                    const Vec3 t3 = safe_normalize(lo.points[1] - lo.points.front(), {0, 0, 1});
                    const float chord = math::length(p3 - p0);
                    const float cosang = std::clamp(math::dot(flat(t0), flat(t3)), -1.0f, 1.0f);
                    const bool u_turn = cosang < -0.9f;
                    float h = u_turn ? std::max(chord, 3.0f) : 0.5f * chord;
                    // Which phase lets it go. Under a protected-turn plan (ADR-1703) turns across
                    // traffic and U-turns take the pair's turn phase, seen from the approach as in
                    // the turn-lane rule.
                    std::uint32_t phase = pi;
                    bool paired_turn = false, yields = false;
                    if (signal_of[n] != kNone && !phase_plan[n].empty()) {
                        const Vec3 fwd = safe_normalize(flat(li.points.back() - li.points[li.points.size() - 2]), {0, 0, 1});
                        const float kerbward = math::dot(outgoing.out, math::cross(fwd, kUp)) * side;
                        const bool straight = math::dot(outgoing.out, fwd) > 0.0f && std::abs(kerbward) < 0.5f;
                        const bool to_kerb = !straight && kerbward > 0.0f && outgoing.road != in_road;
                        const PhasePlan& pp = phase_plan[n][pi];
                        phase = straight || to_kerb ? pp.through : pp.turn;
                        paired_turn = !straight && !to_kerb && !u_turn && pp.paired;
                        yields = !straight && !to_kerb && pp.permissive; // ADR-1704
                    }
                    if (paired_turn) {
                        // The opposite approach turns across at the same time: keep this turn on
                        // its own side of the junction centre, a quarter lane clear, as opposing
                        // left (or right) turns pass each other. The cubic's midpoint sits
                        // 3h/8 (t0 - t3) from the chord's midpoint.
                        const Vec3 off = flat((p0 + p3) * 0.5f - net.nodes[n].position);
                        const float dist = math::length(off);
                        if (dist > 1e-3f) {
                            const float towards = -math::dot(flat(t0 - t3), off / dist);
                            const float room = dist - 0.25f * li.width;
                            if (towards > 1e-3f) h = std::clamp(room * 8.0f / (3.0f * towards), 0.1f * chord, h);
                        }
                    }
                    const Vec3 c1 = p0 + t0 * h, c2 = p3 - t3 * h;
                    const float est = chord + (u_turn ? h * 1.5f : 0.0f);
                    const int steps = math::ceil_to_int(est / spacing, 2, 256);
                    Lane c;
                    c.connector = true;
                    c.node = n;
                    c.index = li.index;
                    c.width = li.width;
                    c.points.reserve(static_cast<std::size_t>(steps) + 1);
                    for (int s = 0; s <= steps; ++s)
                        c.points.push_back(cubic(p0, c1, c2, p3, static_cast<float>(s) / static_cast<float>(steps)));
                    finish_lane(c);
                    // Curvature speed cap: radius from the turn angle and the arc length.
                    const float angle = std::acos(cosang);
                    float limit = std::min(li.speed_limit, lo.speed_limit);
                    if (angle > 0.05f) {
                        c.curve_speed = std::sqrt(kLateralAccel * c.length / angle);
                        limit = std::min(limit, c.curve_speed);
                    }
                    c.speed_limit = std::max(limit, 2.0f);
                    if (signal_of[n] != kNone) {
                        c.signal = signal_of[n];
                        c.phase = phase;
                        c.yield = yields;
                    }
                    const auto ci = static_cast<std::uint32_t>(g.lanes.size());
                    c.prev = {in_lane};
                    c.next = {out_lane};
                    g.lanes.push_back(std::move(c));
                    g.lanes[in_lane].next.push_back(ci);
                    g.lanes[out_lane].prev.push_back(ci);
                }
            }
        }
    }

    // Protected-turn plans drop turn phases that no connector uses (a pair without turns across
    // traffic, such as the straight legs of a T where only one leg turns, still has one).
    for (std::uint32_t si = 0; si < g.signals.size(); ++si) {
        Signal& sg = g.signals[si];
        if (!sg.protected_turns()) continue;
        std::vector<bool> used(sg.phases, false);
        for (const Lane& l : g.lanes)
            if (l.connector && l.signal == si && l.phase < sg.phases) used[l.phase] = true;
        std::vector<std::uint32_t> remap(sg.phases, kNone);
        std::vector<std::uint8_t> kept;
        for (std::uint32_t ph = 0; ph < sg.phases; ++ph)
            if (used[ph] || !sg.turn_phase[ph]) {
                remap[ph] = static_cast<std::uint32_t>(kept.size());
                kept.push_back(sg.turn_phase[ph]);
            }
        for (Lane& l : g.lanes)
            if (l.connector && l.signal == si && l.phase < remap.size()) l.phase = remap[l.phase];
        sg.phases = static_cast<std::uint32_t>(kept.size());
        sg.turn_phase = std::move(kept);
        if (std::none_of(sg.turn_phase.begin(), sg.turn_phase.end(), [](std::uint8_t t) { return t != 0; }))
            sg.turn_phase.clear(); // nothing protected left: a plain split-phase cycle
    }
    // Permissive junctions (ADR-1704): where each connector first crosses the junction's other
    // connectors from other approaches (merges into one exit are handled as merges).
    {
        std::vector<std::vector<std::uint32_t>> at_signal(g.signals.size());
        for (std::uint32_t l = 0; l < g.lanes.size(); ++l) {
            const Lane& ln = g.lanes[l];
            if (ln.connector && ln.signal != kNone && g.signals[ln.signal].permissive) at_signal[ln.signal].push_back(l);
        }
        for (const auto& list : at_signal)
            for (std::size_t x = 0; x < list.size(); ++x)
                for (std::size_t y = x + 1; y < list.size(); ++y) {
                    Lane& a = g.lanes[list[x]];
                    Lane& b = g.lanes[list[y]];
                    if (a.prev == b.prev || a.next == b.next) continue;
                    float sa = 0, sb = 0;
                    if (!first_crossing(a, b, sa, sb)) continue;
                    a.conflicts.push_back({list[y], sa, sb});
                    b.conflicts.push_back({list[x], sb, sa});
                }
    }
    // Staggered cycles, once each plan's length is known.
    if (settings.stagger_signals)
        for (Signal& sg : g.signals)
            sg.offset = static_cast<float>(static_cast<double>(mix(sg.node + 1) % 100000) / 100000.0) * sg.cycle();
    return g;
}

std::vector<Vec3> lane_graph_lines(const LaneGraph& graph) {
    std::vector<Vec3> out;
    for (const Lane& l : graph.lanes)
        for (std::size_t i = 1; i < l.points.size(); ++i) {
            out.push_back(l.points[i - 1]);
            out.push_back(l.points[i]);
        }
    return out;
}

std::vector<OverlayLine> lane_overlay_lines(const LaneGraph& graph, const math::Mat4& to_world, double time,
                                            const std::vector<SignalState>* state) {
    std::vector<OverlayLine> out;
    const Vec3 lift{0, 0.1f, 0};
    const auto at = [&](Vec3 p) { return to_world.transform_point(p) + lift; };
    const math::Color lane_colour{0.3f, 0.6f, 1.0f, 1}, connector_colour{0.65f, 0.65f, 0.7f, 1};
    const math::Color green{0.2f, 0.9f, 0.3f, 1}, amber{1.0f, 0.75f, 0.1f, 1}, red{1.0f, 0.2f, 0.2f, 1};
    for (std::uint32_t li = 0; li < graph.lanes.size(); ++li) {
        const Lane& l = graph.lanes[li];
        if (l.points.size() < 2) continue;
        math::Color c = l.connector ? connector_colour : lane_colour;
        if (l.connector && l.signal != kNone && time >= 0) {
            switch (graph.light(li, time, state)) {
            case Light::Green: c = green; break;
            case Light::Amber: c = amber; break;
            case Light::Red: c = red; break;
            }
        }
        for (std::size_t i = 1; i < l.points.size(); ++i) out.push_back({at(l.points[i - 1]), at(l.points[i]), c});
        if (l.connector) continue;
        // Arrowhead: two strokes back from the lane end, half a lane wide.
        const Vec3 end = l.points.back();
        Vec3 dir = end - l.points[l.points.size() - 2];
        const float len = math::length(dir);
        if (len < 1e-4f) continue;
        dir = dir * (1.0f / len);
        const Vec3 side = math::normalize(math::cross(Vec3{0, 1, 0}, dir));
        const float size = std::clamp(l.width * 0.4f, 0.5f, 2.0f);
        for (const float k : {-1.0f, 1.0f}) out.push_back({at(end), at(end - dir * size + side * (k * size * 0.6f)), c});
    }
    // A post at each signalled intersection, at the end of the first lane that stops at it.
    for (const Signal& sg : graph.signals)
        for (const Lane& l : graph.lanes)
            if (!l.connector && l.node == sg.node && !l.points.empty()) {
                const Vec3 p = at(l.points.back());
                out.push_back({p, p + Vec3{0, 3.0f, 0}, amber});
                break;
            }
    return out;
}

double traffic_time(scene::Scene& scene) {
    const auto* tw = scene.world().resource<TrafficWorld>();
    return tw && tw->graph ? tw->time : -1.0;
}

// ---- agents --------------------------------------------------------------------------------

void register_components() {
    static std::once_flag once;
    std::call_once(once, [] {
        using C = TrafficAgentComponent;
        scene::Schema<C>("TrafficAgent", "Gameplay")
            .field(&C::max_speed, "max_speed", {.min = 0, .max = 100, .speed = 0.1f, .label = "Max Speed", .tooltip = "Desired speed on an open road, m/s"})
            .field(&C::acceleration, "acceleration", {.min = 0.1f, .max = 20, .speed = 0.05f, .tooltip = "Comfortable acceleration, m/s^2"})
            .field(&C::deceleration, "deceleration", {.min = 0.1f, .max = 20, .speed = 0.05f, .tooltip = "Comfortable braking, m/s^2"})
            .field(&C::time_headway, "time_headway", {.min = 0.1f, .max = 10, .speed = 0.05f, .label = "Time Headway", .tooltip = "Seconds of gap kept to the vehicle ahead"})
            .field(&C::min_gap, "min_gap", {.min = 0, .max = 50, .speed = 0.1f, .label = "Minimum Gap", .tooltip = "Bumper-to-bumper gap when stopped, m"})
            .field(&C::length, "length", {.min = 0.5f, .max = 30, .speed = 0.1f})
            .field(&C::seed, "seed", {.tooltip = "Turn choices; 0 uses the entity index"})
            .field(&C::enabled, "enabled")
            .field(&C::change_lanes, "change_lanes", {.label = "Change Lanes", .tooltip = "Overtake slower cars on roads with more than one lane each way"})
            .field(&C::politeness, "politeness", {.min = 0, .max = 1, .speed = 0.01f, .tooltip = "How much the braking it causes other cars holds a lane change back (0 = selfish, 1 = fully considerate)"})
            .field(&C::lateral_accel, "lateral_accel", {.min = 0.5f, .max = 20, .speed = 0.05f, .label = "Lateral Acceleration", .tooltip = "Sideways acceleration accepted on bends and turns, m/s^2 (3 = typical car; lower slows more)"})
            .field(&C::gap_acceptance, "gap_acceptance", {.min = 0.2f, .max = 6, .speed = 0.05f, .label = "Gap Acceptance", .tooltip = "Seconds a turn across traffic wants before an oncoming car reaches its path; shrinks while it waits"})
            .field(&C::route, "route", {.label = "Drive To Destination", .tooltip = "Drive to Destination, stop there and send traffic_arrived"})
            .field(&C::destination, "destination", {.tooltip = "Where to drive, in the traffic network's space; the nearest road point is used"})
            .field(&C::avoid_traffic, "avoid_traffic", {.label = "Avoid Traffic", .tooltip = "Take the quickest way given speed limits, red lights and current traffic; off takes the shortest way"})
            .field(&C::lane, "lane")
            .field(&C::distance, "distance")
            .field(&C::speed, "speed")
            .field(&C::next, "next")
            .field(&C::turns, "turns")
            .field(&C::change_from, "change_from")
            .field(&C::change_progress, "change_progress")
            .field(&C::park_offset, "park_offset", {.label = "Park Offset", .tooltip = "Metres an arrived car pulls over towards the kerb; 0 stops it in its lane"})
            .field(&C::parked, "parked")
            .field(&C::arrived, "arrived")
            .commit();
        using O = TrafficObstacleComponent;
        scene::Schema<O>("TrafficObstacle", "Gameplay")
            .field(&O::radius, "radius", {.min = 0, .max = 50, .speed = 0.05f, .tooltip = "Metres around this object that traffic cars keep clear of"})
            .field(&O::enabled, "enabled")
            .commit();
        using R = TrafficRoadComponent;
        scene::Schema<R>("TrafficRoad", "Gameplay")
            .field(&R::lanes, "lanes", {.min = 0, .max = 8, .tooltip = "Lanes in the spline's direction (first point to last)"})
            .field(&R::lanes_back, "lanes_back", {.min = 0, .max = 8, .label = "Lanes Back", .tooltip = "Lanes the other way; 0 makes the road one-way"})
            .field(&R::speed_limit, "speed_limit", {.min = 1, .max = 60, .speed = 0.1f, .label = "Speed Limit", .tooltip = "m/s (13.9 = 50 km/h)"})
            .field(&R::lane_width, "lane_width", {.min = 0.6f, .max = 10, .speed = 0.05f, .label = "Lane Width", .tooltip = "Metres"})
            .field(&R::enabled, "enabled")
            .commit();
        using N = TrafficNetworkComponent;
        scene::Schema<N>("TrafficNetwork", "Gameplay")
            .field(&N::network, "network", {.tooltip = "Road network (.vroads) relative to the assets folder; empty uses the TrafficRoad splines below this entity, or generates a grid without them"})
            .field(&N::columns, "columns", {.min = 1, .max = 64, .tooltip = "Grid intersections across"})
            .field(&N::rows, "rows", {.min = 1, .max = 64, .tooltip = "Grid intersections deep"})
            .field(&N::block, "block", {.min = 10, .max = 1000, .speed = 1, .tooltip = "Metres between grid intersections"})
            .field(&N::lanes, "lanes", {.min = 1, .max = 4, .tooltip = "Grid lanes in each direction"})
            .field(&N::speed_limit, "speed_limit", {.min = 1, .max = 60, .speed = 0.1f, .label = "Speed Limit", .tooltip = "Grid roads, m/s (13.9 = 50 km/h)"})
            .field(&N::vehicles, "vehicles", {.min = 0, .max = 20000, .tooltip = "Agents spawned when play starts"})
            .field(&N::seed, "seed")
            .field(&N::left_hand, "left_hand", {.label = "Drive On Left"})
            .field(&N::green, "green", {.min = 1, .max = 120, .speed = 0.1f, .label = "Green Seconds", .tooltip = "Green time per approach at signalled intersections"})
            .field(&N::turn_lanes, "turn_lanes", {.label = "Turn Lanes", .tooltip = "Turn towards the kerb from the kerb lane and across traffic from the inner lane only; any lane goes straight"})
            .field(&N::protected_turns, "protected_turns", {.label = "Protected Turns", .tooltip = "Opposite approaches share their green for straight and kerbward turns, after a protected phase for turns across traffic"})
            .field(&N::turn_green, "turn_green", {.min = 1, .max = 120, .speed = 0.1f, .label = "Turn Green Seconds", .tooltip = "Green time of protected turn phases"})
            .field(&N::permissive_turns, "permissive_turns", {.label = "Permissive Turns", .tooltip = "Opposite approaches share one green; cars turning across traffic yield to oncoming cars"})
            .field(&N::actuated, "actuated", {.label = "Actuated Signals", .tooltip = "Signals give green to the approaches cars are waiting at, extend it while cars keep coming and skip empty phases"})
            .field(&N::brake_for_bodies, "brake_for_bodies", {.label = "Brake For Bodies", .tooltip = "Cars also brake for moving physics bodies in their lane (crates, players, ragdolls), sized from their colliders"})
            .commit();
    });
}

namespace {

TrafficWorld& traffic_world(scene::Scene& scene) {
    auto& w = scene.world();
    if (auto* t = w.resource<TrafficWorld>()) return *t;
    return w.set_resource<TrafficWorld>();
}

std::uint32_t choose_next(const LaneGraph& g, std::uint32_t lane, std::uint32_t seed, std::uint32_t turns) {
    if (lane >= g.lanes.size()) return kNone;
    const auto& next = g.lanes[lane].next;
    if (next.empty()) return kNone;
    if (next.size() == 1) return next[0];
    const std::uint64_t h = mix((static_cast<std::uint64_t>(seed) << 32) ^ (static_cast<std::uint64_t>(turns) * 0x9e3779b97f4a7c15ull) ^ lane);
    return next[static_cast<std::size_t>(h % next.size())];
}

struct Agent {
    Entity entity;
    TrafficAgentComponent* c;
    std::uint32_t seed;
};

// Intelligent Driver Model acceleration for a car at speed `v` wanting `v0` with a gap `gap`
// (infinite = open road) to a leader driving at `lead_speed`.
float idm_accel(const TrafficAgentComponent& c, float v, float v0, float gap, float lead_speed) noexcept {
    const float a_max = std::max(c.acceleration, 0.1f), b = std::max(c.deceleration, 0.1f);
    float acc = a_max * (1.0f - std::pow(v / std::max(v0, 0.1f), 4.0f));
    if (std::isfinite(gap)) {
        const float s_star = std::max(c.min_gap, 0.0f) +
                             std::max(0.0f, v * c.time_headway + v * (v - lead_speed) / (2.0f * std::sqrt(a_max * b)));
        const float g = std::max(gap, 0.1f);
        acc -= a_max * (s_star / g) * (s_star / g);
    }
    return std::max(acc, -9.0f);
}

float smoothstep01(float t) noexcept {
    t = std::clamp(t, 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

// Closest point of `p` to `lane` (flat distance; heights within 4 m count): distance along the
// lane and sideways distance. False when the lane is out of reach.
bool project_on_lane(const Lane& lane, Vec3 p, float& s, float& lateral) noexcept {
    float best = std::numeric_limits<float>::infinity();
    for (std::size_t i = 1; i < lane.points.size(); ++i) {
        const Vec3 a = lane.points[i - 1], ab = flat(lane.points[i] - a);
        const float len2 = math::dot(ab, ab);
        const float t = len2 > 0 ? std::clamp(math::dot(flat(p - a), ab) / len2, 0.0f, 1.0f) : 0.0f;
        const Vec3 q = a + (lane.points[i] - a) * t;
        if (std::abs(p.y - q.y) > 4.0f) continue;
        const Vec3 d = flat(p - q);
        const float d2 = math::dot(d, d);
        if (d2 < best) {
            best = d2;
            s = lane.distance[i - 1] + t * (lane.distance[i] - lane.distance[i - 1]);
        }
    }
    if (!std::isfinite(best)) return false;
    lateral = std::sqrt(best);
    return true;
}

struct Obstacle {
    Entity entity;
    Vec3 position; // graph space
    Vec3 velocity;
    float radius;
};

struct Leader {
    float gap{std::numeric_limits<float>::infinity()};
    float speed{0};
    bool light{false};
    bool obstacle{false};
    bool crossing{false}; // held by another car at a permissive junction's crossing (ADR-1704)
};

} // namespace

void set_traffic_graph(scene::Scene& scene, std::shared_ptr<const LaneGraph> graph, Entity frame) {
    TrafficWorld& tw = traffic_world(scene);
    tw.graph = std::move(graph);
    tw.frame = frame;
    tw.routes.clear();
    tw.fastest.clear();
    tw.free_time.clear();
    tw.delay.clear();
    tw.last_exit.clear();
    tw.congestion_at = -1e9;
    tw.time = 0;
    tw.signal_state.clear();
    tw.signal_holds.clear();
    tw.signal_waits.clear();
    tw.red_wait.clear();
    tw.stats = {};
    // Agents placed on the previous graph re-attach to the nearest lane on the next update.
    scene.world().each<TrafficAgentComponent>([](TrafficAgentComponent& c) {
        c.lane = kNone;
        c.next = kNone;
    });
}

const LaneGraph* traffic_graph(const scene::Scene& scene) {
    const auto* tw = const_cast<scene::Scene&>(scene).world().resource<TrafficWorld>();
    return tw ? tw->graph.get() : nullptr;
}

const TrafficStats* traffic_stats(const scene::Scene& scene) {
    const auto* tw = const_cast<scene::Scene&>(scene).world().resource<TrafficWorld>();
    return tw ? &tw->stats : nullptr;
}

namespace {

// Seconds a connector's movement is not green (amber included: cars stop for it) per signal
// cycle; protected-turn phases (ADR-1703) have their own green.
float red_time(const LaneGraph& g, const Lane& lane) {
    if (lane.signal >= g.signals.size()) return 0;
    const Signal& sg = g.signals[lane.signal];
    return std::max(sg.cycle() - sg.phase_green(lane.phase), 0.0f);
}

// Seconds each car in a queue adds for the cars behind it (about 1800 cars an hour leave a
// queue); also the cost of one route reservation (ADR-1438).
constexpr float kSaturationHeadway = 2.0f;

// Expected red wait on connector `l`: a car arriving at a random moment waits red^2 / (2 cycle)
// at a fixed-time signal; at an actuated signal (ADR-1708), once its phase has given a wait,
// what its cars have actually waited.
float expected_red_wait(const TrafficWorld& tw, const Lane& l) {
    const LaneGraph& g = *tw.graph;
    if (l.signal >= g.signals.size()) return 0;
    const Signal& sg = g.signals[l.signal];
    if (sg.actuated && l.signal < tw.signal_waits.size() && l.phase < tw.signal_waits[l.signal].size()) {
        const float seen = observed_red_wait(tw.signal_waits[l.signal][l.phase]);
        if (seen >= 0) return seen;
    }
    const float red = red_time(g, l), cycle = sg.cycle();
    return cycle > 0 ? red * red / (2.0f * cycle) : 0.0f;
}

// Moves each signalled connector's red-wait share of its free-flow time to the current estimate.
void refresh_red_waits(TrafficWorld& tw) {
    const LaneGraph& g = *tw.graph;
    for (std::size_t i = 0; i < g.lanes.size(); ++i) {
        if (g.lanes[i].signal >= g.signals.size()) continue;
        const float w = expected_red_wait(tw, g.lanes[i]);
        tw.free_time[i] += w - tw.red_wait[i];
        tw.red_wait[i] = w;
    }
}

// Records the waits each actuated phase gives (ADR-1708), after the signals stepped by `dt`.
void record_signal_waits(TrafficWorld& tw, float dt) {
    const LaneGraph& g = *tw.graph;
    if (tw.signal_waits.size() != g.signals.size()) {
        tw.signal_waits.assign(g.signals.size(), {});
        for (std::size_t i = 0; i < g.signals.size(); ++i)
            tw.signal_waits[i].resize(g.signals[i].actuated ? std::min<std::uint32_t>(g.signals[i].phases, 32u) : 0u);
        // The calling car's drive to the stop line: the detection zone at the approach's limit.
        for (const Lane& from : g.lanes) {
            if (from.connector) continue;
            for (const std::uint32_t n : from.next) {
                if (n >= g.lanes.size()) continue;
                const Lane& l = g.lanes[n];
                if (!l.connector || l.signal >= g.signals.size() || l.phase >= tw.signal_waits[l.signal].size()) continue;
                float& lead = tw.signal_waits[l.signal][l.phase].lead;
                const float t = kSignalDetect / std::max(from.speed_limit, 0.5f);
                lead = lead > 0 ? std::min(lead, t) : t;
            }
        }
    }
    const float fade = std::exp(-dt / kSignalWaitMemory);
    for (std::size_t i = 0; i < g.signals.size() && i < tw.signal_state.size(); ++i) {
        const Signal& sg = g.signals[i];
        if (!sg.actuated) continue;
        const SignalState& st = tw.signal_state[i];
        auto& phases = tw.signal_waits[i];
        for (std::uint32_t p = 0; p < phases.size(); ++p) {
            PhaseWaits& w = phases[p];
            w.squares *= fade;
            w.sum *= fade;
            w.count *= fade;
            w.uncalled *= fade;
            w.total = w.total * fade + dt;
            const bool green = st.phase == p && st.stage == Light::Green;
            if (green) {
                if (w.open > 0) {
                    const float waited = std::max(w.open - w.lead, 0.0f);
                    w.squares += waited * waited;
                    w.sum += waited;
                    w.count += 1.0f;
                    w.open = 0;
                }
            } else if (w.open > 0 || (st.calls & (1u << p)) != 0) {
                w.open += dt;
            } else {
                w.uncalled += dt;
            }
        }
    }
}

// Free-flow time of every lane (ADR-0303): length over the speed limit, plus on a signalled
// connector the mean wait of a car arriving at a random moment, red^2 / (2 cycle).
void ensure_congestion(TrafficWorld& tw) {
    const LaneGraph& g = *tw.graph;
    if (tw.free_time.size() == g.lanes.size()) return;
    tw.free_time.assign(g.lanes.size(), 0.0f);
    // A retimed signal (ADR-1436) recomputes only the free-flow times; observed delays stay.
    if (tw.delay.size() != g.lanes.size()) tw.delay.assign(g.lanes.size(), 0.0f);
    if (tw.last_exit.size() != g.lanes.size()) tw.last_exit.assign(g.lanes.size(), tw.time);
    if (tw.committed.size() != g.lanes.size()) tw.committed.assign(g.lanes.size(), 0);
    for (std::size_t i = 0; i < g.lanes.size(); ++i) {
        const Lane& l = g.lanes[i];
        float t = l.length / std::max(l.speed_limit, 0.5f);
        // Bends (ADR-0304): each listed point stands for the stretch up to the next point.
        for (std::size_t b = 0; b < l.bends.size(); ++b) {
            const float next = b + 1 < l.bends.size() ? l.bends[b + 1].first : l.length;
            const float stretch = std::clamp(next - l.bends[b].first, 0.0f, 2.0f * tw.graph->settings.curve_spacing);
            const float vb = std::min(l.bends[b].second, std::max(l.speed_limit, 0.5f)); // ADR-1606 lists gentler bends too
            t += stretch * (1.0f / vb - 1.0f / std::max(l.speed_limit, 0.5f));
        }
        tw.free_time[i] = t;
    }
    tw.red_wait.assign(g.lanes.size(), 0.0f);
    refresh_red_waits(tw);
}

// Seconds to drive `lane` end to end with the current delay estimate.
float lane_cost(const TrafficWorld& tw, std::uint32_t lane) {
    return tw.free_time[lane] + tw.delay[lane];
}

// Refreshes the per-lane delay from the agents on each lane (ADR-0303) and drops the
// travel-time tables built on the old estimate. Observed delay of a lane:
// - every stopped agent costs the saturation headway (2 s: about 1800 cars an hour leave a
//   queue), since a car arriving behind the queue waits for each to move off;
// - moving agents slower than the limit stretch the share of the lane they occupy;
// - when agents are stopped and none has driven off the end for longer than the lane's red
//   time (0 without a signal), that excess counts in full: the lane is blocked.
// The estimate moves halfway to the observation at each refresh, so a passing queue does not
// flip every route at once. Parked (arrived) and disabled agents are not counted.
void refresh_congestion(scene::Scene& scene, TrafficWorld& tw, TrafficStats& stats) {
    ensure_congestion(tw);
    const LaneGraph& g = *tw.graph;
    const bool due = tw.time - tw.congestion_at >= static_cast<double>(kCongestionRefresh);
    if (due) {
        tw.congestion_at = tw.time;
        struct Acc {
            std::uint32_t stopped{0}, moving{0};
            float moving_speed{0}, moving_length{0};
        };
        std::vector<Acc> acc(g.lanes.size());
        scene.world().each<TrafficAgentComponent>([&](const TrafficAgentComponent& c) {
            if (!c.enabled || c.lane >= g.lanes.size() || (c.route && c.arrived)) return;
            Acc& a = acc[c.lane];
            if (c.speed < 0.5f) {
                ++a.stopped;
            } else {
                ++a.moving;
                a.moving_speed += c.speed;
                a.moving_length += std::max(c.length, 0.5f) + std::max(c.min_gap, 0.0f);
            }
        });
        for (std::size_t i = 0; i < g.lanes.size(); ++i) {
            const Lane& l = g.lanes[i];
            const Acc& a = acc[i];
            float observed = kSaturationHeadway * static_cast<float>(a.stopped);
            if (a.moving > 0 && l.length > 0) {
                const float v = std::max(a.moving_speed / static_cast<float>(a.moving), 1.0f);
                const float vf = std::max(l.speed_limit, 0.5f);
                const float share = std::min(a.moving_length / l.length, 1.0f);
                observed += share * l.length * std::max(0.0f, 1.0f / v - 1.0f / vf);
            }
            if (a.stopped > 0) {
                float red = 0;
                for (const std::uint32_t n : l.next) red = std::max(red, red_time(g, g.lanes[n]));
                observed += std::max(0.0f, static_cast<float>(tw.time - tw.last_exit[i]) - red);
            }
            if (!std::isfinite(observed)) observed = 0;
            tw.delay[i] += 0.5f * (observed - tw.delay[i]);
            if (tw.delay[i] < 0.05f) tw.delay[i] = 0;
        }
        // Actuated signals (ADR-1708): price their connectors by the waits they have given.
        if (!tw.signal_waits.empty()) refresh_red_waits(tw);
        tw.fastest.clear();
        // The observation now counts the cars that reserved; start reserving afresh.
        std::fill(tw.committed.begin(), tw.committed.end(), 0u);
    }
    std::uint32_t congested = 0;
    for (std::size_t i = 0; i < g.lanes.size(); ++i)
        if (tw.delay[i] > std::max(5.0f, 0.5f * tw.free_time[i])) ++congested;
    stats.congested_lanes = congested;
}

// Reverse Dijkstra (ADR-0291): cost from the start of every lane to the start of the goal lane
// or one beside it (same road and direction), cached per goal lane. The cost of driving a lane
// is its length, or with `fastest` its estimated travel time (ADR-0303).
const std::vector<float>& route_table(TrafficWorld& tw, std::uint32_t goal, bool fastest = false) {
    auto& cache = fastest ? tw.fastest : tw.routes;
    if (auto it = cache.find(goal); it != cache.end()) return it->second;
    const LaneGraph& g = *tw.graph;
    if (fastest) ensure_congestion(tw);
    if (cache.size() > 256) cache.clear(); // bounded: many one-off destinations
    std::vector<float> dist(g.lanes.size(), std::numeric_limits<float>::infinity());
    using Item = std::pair<float, std::uint32_t>;
    std::priority_queue<Item, std::vector<Item>, std::greater<>> open;
    if (goal < g.lanes.size()) {
        std::uint32_t l = goal;
        while (g.lanes[l].outer != kNone) l = g.lanes[l].outer;
        for (; l != kNone; l = g.lanes[l].inner) {
            dist[l] = 0;
            open.push({0.0f, l});
        }
    }
    while (!open.empty()) {
        const auto [d, l] = open.top();
        open.pop();
        if (d > dist[l]) continue;
        // A lane change (ADR-1452): neighbours share their start, so reaching this lane's start
        // from a neighbour's costs the change. Lets routes use turn lanes.
        for (const std::uint32_t nb : {g.lanes[l].inner, g.lanes[l].outer}) {
            if (nb == kNone || nb >= g.lanes.size()) continue;
            const float nd = d + (fastest ? kLaneChangeSeconds : kLaneChangeMetres);
            if (nd < dist[nb]) {
                dist[nb] = nd;
                open.push({nd, nb});
            }
        }
        for (const std::uint32_t p : g.lanes[l].prev) {
            const float nd = d + (fastest ? lane_cost(tw, p) : g.lanes[p].length);
            if (nd < dist[p]) {
                dist[p] = nd;
                open.push({nd, p});
            }
        }
    }
    return cache.emplace(goal, std::move(dist)).first->second;
}

// With `committed` (ADR-1438), each car that already chose a lane adds the saturation headway
// to it, and the choice made here is counted for the cars after it.
std::uint32_t best_next(const LaneGraph& g, const std::vector<float>& table, std::uint32_t lane,
                        std::vector<std::uint32_t>* committed = nullptr) {
    if (lane >= g.lanes.size()) return kNone;
    std::uint32_t best = kNone;
    float best_d = std::numeric_limits<float>::infinity();
    const bool reserve = committed && committed->size() == g.lanes.size();
    for (const std::uint32_t n : g.lanes[lane].next) {
        if (n >= table.size() || !std::isfinite(table[n])) continue;
        const float d = table[n] + (reserve ? kSaturationHeadway * static_cast<float>((*committed)[n]) : 0.0f);
        if (d < best_d) {
            best_d = d;
            best = n;
        }
    }
    if (reserve && best != kNone && g.lanes[lane].next.size() > 1) ++(*committed)[best];
    return best;
}

// Same road and direction as the goal lane (the goal or a lane beside it).
bool beside_goal(const LaneGraph& g, std::uint32_t lane, std::uint32_t goal) {
    if (lane >= g.lanes.size() || goal >= g.lanes.size()) return false;
    const Lane& a = g.lanes[lane];
    const Lane& b = g.lanes[goal];
    return !a.connector && !b.connector && a.road == b.road && a.node == b.node;
}

} // namespace

std::uint32_t route_next(scene::Scene& scene, std::uint32_t lane, std::uint32_t goal_lane) {
    auto* tw = scene.world().resource<TrafficWorld>();
    if (!tw || !tw->graph || goal_lane >= tw->graph->lanes.size()) return kNone;
    return best_next(*tw->graph, route_table(*tw, goal_lane), lane);
}

std::uint32_t route_next_fastest(scene::Scene& scene, std::uint32_t lane, std::uint32_t goal_lane) {
    auto* tw = scene.world().resource<TrafficWorld>();
    if (!tw || !tw->graph || goal_lane >= tw->graph->lanes.size()) return kNone;
    return best_next(*tw->graph, route_table(*tw, goal_lane, true), lane);
}

float route_time(scene::Scene& scene, std::uint32_t lane, std::uint32_t goal_lane) {
    auto* tw = scene.world().resource<TrafficWorld>();
    constexpr float inf = std::numeric_limits<float>::infinity();
    if (!tw || !tw->graph || goal_lane >= tw->graph->lanes.size() || lane >= tw->graph->lanes.size()) return inf;
    return route_table(*tw, goal_lane, true)[lane];
}

float lane_travel_time(scene::Scene& scene, std::uint32_t lane) {
    auto* tw = scene.world().resource<TrafficWorld>();
    if (!tw || !tw->graph || lane >= tw->graph->lanes.size()) return std::numeric_limits<float>::infinity();
    ensure_congestion(*tw);
    return lane_cost(*tw, lane);
}

std::uint32_t set_signal_timing(scene::Scene& scene, std::uint32_t node, float green, float amber, float all_red, float turn_green) {
    auto* tw = scene.world().resource<TrafficWorld>();
    if (!tw || !tw->graph || tw->graph->signals.empty()) return 0;
    const auto pick = [](float v, float current, float lo, float hi) { return std::isnan(v) ? current : std::clamp(v, lo, hi); };
    auto next = std::make_shared<LaneGraph>(*tw->graph);
    std::uint32_t changed = 0;
    for (Signal& sg : next->signals) {
        if (node != kNone && sg.node != node) continue;
        sg.green = pick(green, sg.green, 1.0f, 600.0f);
        sg.amber = pick(amber, sg.amber, 0.0f, 60.0f);
        sg.all_red = pick(all_red, sg.all_red, 0.0f, 60.0f);
        sg.turn_green = pick(turn_green, sg.turn_green, 1.0f, 600.0f);
        ++changed;
    }
    if (changed == 0) return 0;
    tw->graph = std::move(next);
    // Expected red waits feed the free-flow times and the travel-time tables built on them.
    tw->free_time.clear();
    tw->fastest.clear();
    return changed;
}

std::vector<Entity> spawn_traffic(scene::Scene& scene, std::uint32_t count, std::uint32_t seed, Entity parent) {
    register_components();
    std::vector<Entity> out;
    const LaneGraph* g = traffic_graph(scene);
    if (!g || count == 0) return out;
    std::vector<std::uint32_t> driving;
    float total = 0;
    for (std::uint32_t i = 0; i < g->lanes.size(); ++i)
        if (!g->lanes[i].connector && g->lanes[i].length > 1.0f) {
            driving.push_back(i);
            total += g->lanes[i].length;
        }
    if (driving.empty()) return out;
    Random rng(seed);
    const float step = total / static_cast<float>(count);
    float cursor = step * 0.5f * (0.5f + rng.next_float());
    std::size_t li = 0;
    float lane_start = 0;
    for (std::uint32_t k = 0; k < count; ++k) {
        while (li + 1 < driving.size() && cursor > lane_start + g->lanes[driving[li]].length) {
            lane_start += g->lanes[driving[li]].length;
            ++li;
        }
        const std::uint32_t lane = driving[li];
        const Entity e = scene.create("Traffic " + std::to_string(k), parent);
        TrafficAgentComponent c;
        c.seed = seed * 7919u + k + 1u;
        c.lane = lane;
        c.distance = std::clamp(cursor - lane_start, 0.0f, g->lanes[lane].length);
        c.max_speed = g->lanes[lane].speed_limit * (0.85f + 0.3f * rng.next_float());
        // Drivers differ in the gaps they take (ADR-1709); from the car's seed so the spawn
        // stream, and every car's place, stays as before.
        c.gap_acceptance = 1.0f + 1.5f * Random(c.seed ^ 0x9e3779b9u).next_float();
        c.next = choose_next(*g, lane, c.seed, 0);
        Vec3 t;
        const Vec3 p = g->point_at(lane, c.distance - 0.5f * c.length, &t);
        if (auto* tr = scene.world().get<scene::Transform>(e)) {
            tr->position = p;
            tr->rotation = math::Quat::euler(0, std::atan2(t.x, t.z), 0);
        }
        scene.world().add<TrafficAgentComponent>(e, c);
        out.push_back(e);
        cursor += step;
    }
    return out;
}

void update_traffic(scene::Scene& scene, float dt) {
    GAMUT_PROFILE_SCOPE("traffic.update");
    auto& w = scene.world();
    auto* twp = w.resource<TrafficWorld>();
    if (!twp || !twp->graph) return;
    TrafficWorld& tw = *twp;
    const LaneGraph& g = *tw.graph;
    const auto t0 = std::chrono::steady_clock::now();
    if (!std::isfinite(dt) || dt < 0) dt = 0;
    tw.time += static_cast<double>(dt);
    TrafficStats stats;
    refresh_congestion(scene, tw, stats);

    // The next lane: along the route when driving to a destination (ADR-0291), otherwise the
    // agent's deterministic turn sequence.
    auto next_for = [&](const TrafficAgentComponent& c, std::uint32_t seed) {
        if (c.route && c.goal_lane < g.lanes.size()) {
            const std::vector<float>& table = route_table(tw, c.goal_lane, c.avoid_traffic);
            if (const std::uint32_t n = best_next(g, table, c.lane, c.avoid_traffic ? &tw.committed : nullptr); n != kNone) return n;
        }
        return choose_next(g, c.lane, seed, c.turns);
    };
    std::vector<Agent> agents;
    w.each<TrafficAgentComponent>([&](Entity e, TrafficAgentComponent& c) {
        if (!c.enabled) return;
        const std::uint32_t seed = c.seed ? c.seed : e.index + 1u;
        if (c.lane >= g.lanes.size()) {
            const auto* tr = w.get<scene::Transform>(e);
            float s = 0;
            c.lane = g.nearest_lane(tr ? tr->position : Vec3{}, &s);
            if (c.lane == kNone) return;
            c.distance = s + 0.5f * c.length;
            c.speed = 0;
            c.next = kNone;
            c.change_from = kNone;
            c.change_progress = 1.0f;
        }
        if (c.change_from >= g.lanes.size() || !std::isfinite(c.change_progress) || c.change_progress >= 1.0f) {
            c.change_from = kNone;
            c.change_progress = 1.0f;
        }
        c.distance = std::clamp(c.distance, 0.0f, g.lanes[c.lane].length);
        if (!c.route) {
            c.arrived = false;
            c.goal_lane = kNone;
        } else if (c.goal_lane >= g.lanes.size() || !(c.goal_for == c.destination)) {
            float gs = 0;
            c.goal_lane = g.nearest_lane(c.destination, &gs);
            c.goal_distance = gs;
            if (c.park_offset > 0) keep_parking_clear(g, c.goal_lane, c.goal_distance);
            c.goal_for = c.destination;
            c.arrived = false;
            c.next = kNone; // re-plan
        }
        if (!std::isfinite(c.parked)) c.parked = 0;
        // Parked at the kerb (ADR-1439): out of traffic until the destination changes.
        if (c.route && c.arrived && c.parked >= 1.0f && c.park_offset > 0) {
            ++stats.parked;
            ++stats.routed;
            return;
        }
        if (c.next == kNone || std::find(g.lanes[c.lane].next.begin(), g.lanes[c.lane].next.end(), c.next) == g.lanes[c.lane].next.end())
            c.next = next_for(c, seed);
        if (c.route && c.goal_lane != kNone) ++stats.routed;
        agents.push_back({e, &c, seed});
    });
    stats.agents = static_cast<std::uint32_t>(agents.size());

    // Actuated signals (ADR-1706): cars near a stop line call the phase of the connector they
    // chose; the signals advance before anyone reads a light this step.
    if (std::any_of(g.signals.begin(), g.signals.end(), [](const Signal& sg) { return sg.actuated; })) {
        std::vector<std::uint32_t> calls(g.signals.size(), 0u);
        for (const Agent& a : agents) {
            const TrafficAgentComponent& c = *a.c;
            if (c.next >= g.lanes.size() || (c.route && c.arrived)) continue;
            const Lane& at = g.lanes[c.lane];
            const Lane& into = g.lanes[c.next];
            if (at.connector || !into.connector || into.signal >= g.signals.size() || into.phase >= 32) continue;
            if (at.length - c.distance <= kSignalDetect) calls[into.signal] |= 1u << into.phase;
        }
        step_signals(g, tw.signal_state, calls, dt, &tw.signal_holds);
        record_signal_waits(tw, dt);
    }

    // Obstacles (ADR-0290), in graph space.
    std::vector<Obstacle> obstacles;
    if (w.count<TrafficObstacleComponent>() > 0) {
        const bool framed = !tw.frame.is_null() && w.alive(tw.frame);
        const math::Mat4 to_graph = framed ? math::inverse(scene.world_matrix(tw.frame)) : math::Mat4::identity();
        w.each<TrafficObstacleComponent>([&](Entity e, TrafficObstacleComponent& o) {
            if (!o.enabled) {
                o.seen = false;
                return;
            }
            const Vec3 p = to_graph.transform_point(scene.world_matrix(e).transform_point({}));
            if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z)) return;
            const Vec3 vel = o.seen && dt > 1e-5f ? (p - o.last) * (1.0f / dt) : Vec3{};
            o.last = p;
            o.seen = true;
            obstacles.push_back({e, p, vel, std::max(o.radius, 0.0f)});
        });
    }
    // Physics bodies (ADR-1614), when the world asks for them.
    if (tw.brake_for_bodies && w.count<physics::RigidBodyComponent>() > 0) {
        const bool framed = !tw.frame.is_null() && w.alive(tw.frame);
        const math::Mat4 to_graph = framed ? math::inverse(scene.world_matrix(tw.frame)) : math::Mat4::identity();
        std::unordered_map<Entity, Vec3, ecs::EntityHash> seen;
        w.each<physics::RigidBodyComponent>([&](Entity e, physics::RigidBodyComponent& rb) {
            if (rb.type == physics::BodyType::Static || w.has<TrafficObstacleComponent>(e)) return;
            for (Entity up = e; !up.is_null(); up = scene.parent(up))
                if (w.has<TrafficAgentComponent>(up)) return; // a car's own body
            const auto* col = w.get<physics::ColliderComponent>(e);
            if (col && col->is_trigger) return;
            const math::Mat4 m = scene.world_matrix(e);
            const float scale = std::max({math::length(m.transform_vector({1, 0, 0})), math::length(m.transform_vector({0, 0, 1})), 1e-3f});
            float r = 0.5f;
            Vec3 local{};
            if (col) {
                using S = physics::ColliderComponent::Shape;
                local = col->offset;
                switch (col->shape) {
                case S::Box: r = 0.5f * std::sqrt(col->size.x * col->size.x + col->size.z * col->size.z); break;
                case S::Sphere:
                case S::Capsule:
                case S::Cylinder: r = col->radius; break;
                default: r = 1.0f; break;
                }
            }
            const Vec3 p = to_graph.transform_point(m.transform_point(local));
            if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z)) return;
            const auto last = tw.body_last.find(e);
            const Vec3 vel = last != tw.body_last.end() && dt > 1e-5f ? (p - last->second) * (1.0f / dt) : Vec3{};
            seen[e] = p;
            obstacles.push_back({e, p, vel, std::max(r * scale, 0.0f)});
        });
        tw.body_last = std::move(seen);
    } else if (!tw.body_last.empty()) {
        tw.body_last.clear();
    }
    stats.obstacles = static_cast<std::uint32_t>(obstacles.size());

    // Per-lane occupancy sorted by distance (snapshot at frame start).
    std::unordered_map<std::uint32_t, std::vector<std::uint32_t>> on_lane;
    on_lane.reserve(agents.size());
    for (std::uint32_t i = 0; i < agents.size(); ++i) on_lane[agents[i].c->lane].push_back(i);
    for (auto& [lane, list] : on_lane)
        std::sort(list.begin(), list.end(), [&](std::uint32_t x, std::uint32_t y) {
            const float dx = agents[x].c->distance, dy = agents[y].c->distance;
            return dx != dy ? dx < dy : agents[x].entity.index < agents[y].entity.index;
        });
    struct Snap {
        float distance, speed, length;
        std::uint32_t lane, next;
    };
    std::vector<Snap> snap(agents.size());
    for (std::size_t i = 0; i < agents.size(); ++i) {
        const auto& c = *agents[i].c;
        snap[i] = {c.distance, c.speed, c.length, c.lane, c.next};
    }
    auto first_on = [&](std::uint32_t lane) -> std::int64_t {
        auto it = on_lane.find(lane);
        return it == on_lane.end() || it->second.empty() ? -1 : static_cast<std::int64_t>(it->second.front());
    };

    auto find_leader = [&](std::uint32_t self) {
        const Snap& me = snap[self];
        const Lane& lane = g.lanes[me.lane];
        Leader best;
        auto consider = [&](float gap, float v, bool light, bool obstacle = false, bool crossing = false) {
            if (gap < best.gap) best = {gap, v, light, obstacle, crossing};
        };
        // Obstacles on the path: this lane from the front bumper on, then the lanes after it.
        if (!obstacles.empty()) {
            const float reach = std::max(60.0f, me.speed * me.speed / 2.0f + 30.0f);
            const Vec3 front = g.point_at(me.lane, me.distance);
            for (const Obstacle& o : obstacles) {
                if (o.entity == agents[self].entity) continue;
                const Vec3 d = flat(o.position - front);
                if (math::dot(d, d) > (reach + o.radius) * (reach + o.radius)) continue; // beyond any path in reach
                float offset = -me.distance;
                std::uint32_t l = me.lane;
                for (int hop = 0; hop < 4 && l != kNone && offset < reach; ++hop) {
                    const Lane& ln = g.lanes[l];
                    float s = 0, lateral = 0;
                    if (project_on_lane(ln, o.position, s, lateral) && lateral <= kAgentHalfWidth + o.radius &&
                        (hop > 0 || s > me.distance - me.length)) {
                        Vec3 tangent;
                        (void)g.point_at(l, s, &tangent);
                        const float along = std::max(0.0f, math::dot(o.velocity, tangent));
                        consider(offset + s - o.radius, along, false, true);
                        break;
                    }
                    offset += ln.length;
                    l = hop == 0 ? me.next : (ln.next.size() == 1 ? ln.next[0] : kNone);
                }
            }
        }
        // Destination on this road (ADR-0291): stop at it, unless already past it.
        if (const auto& ac = *agents[self].c; ac.route && ac.goal_lane != kNone && beside_goal(g, me.lane, ac.goal_lane) &&
                                               me.distance <= ac.goal_distance + 0.5f)
            consider(ac.goal_distance - me.distance + std::max(ac.min_gap, 0.0f), 0, false); // IDM stops min_gap short
        // Same lane, ahead.
        const auto& list = on_lane[me.lane];
        const auto pos = std::find(list.begin(), list.end(), self);
        if (pos != list.end() && pos + 1 != list.end()) {
            const Snap& o = snap[*(pos + 1)];
            consider(o.distance - o.length - me.distance, o.speed, false);
        }
        const float rem = lane.length - me.distance;
        const float horizon = std::max(60.0f, me.speed * me.speed / 2.0f + 30.0f);
        if (me.next == kNone) {
            consider(rem, 0, false); // dead end without a way on
            return best;
        }
        // Light at the end of a driving lane, for the connector we chose.
        const Lane& nl = g.lanes[me.next];
        if (!lane.connector && nl.connector) {
            const Light light = g.light(me.next, tw.time, &tw.signal_state);
            if (light == Light::Red) consider(rem, 0, true);
            else if (light == Light::Amber) {
                const float b = agents[self].c->deceleration;
                if (me.speed * me.speed / (2.0f * b) < rem + 0.5f) consider(rem, 0, true);
            }
        }
        // Vehicles ahead on the following lanes.
        float ahead = rem;
        std::uint32_t l = me.next;
        while (l != kNone && ahead < horizon) {
            if (const std::int64_t f = first_on(l); f >= 0) {
                const Snap& o = snap[static_cast<std::size_t>(f)];
                consider(ahead + o.distance - o.length, o.speed, false);
                break;
            }
            ahead += g.lanes[l].length;
            l = g.lanes[l].next.size() == 1 ? g.lanes[l].next[0] : kNone;
        }
        // Merges: other lanes feeding the same next lane; whoever is nearer the merge goes first.
        const std::uint32_t merge = lane.connector ? (lane.next.empty() ? kNone : lane.next[0]) : (nl.connector && !nl.next.empty() ? nl.next[0] : kNone);
        if (merge != kNone && g.lanes[merge].prev.size() > 1) {
            const float my_to_merge = lane.connector ? rem : rem + nl.length;
            for (const std::uint32_t feeder : g.lanes[merge].prev) {
                if (feeder == me.lane || feeder == me.next) continue;
                const auto it = on_lane.find(feeder);
                if (it == on_lane.end() || it->second.empty()) continue;
                // The agent on the feeder connector nearest its end.
                const std::uint32_t o_idx = it->second.back();
                const Snap& o = snap[o_idx];
                const float o_to_merge = g.lanes[feeder].length - o.distance;
                const bool o_first = o_to_merge < my_to_merge ||
                                     (o_to_merge == my_to_merge && agents[o_idx].entity.index < agents[self].entity.index);
                if (o_first) consider(my_to_merge - o_to_merge - o.length, o.speed, false);
            }
        }
        // Permissive junctions (ADR-1704) keep the box clear: wait at the stop line unless the
        // exit lane has room for this car beyond the cars already turning into it, so nobody is
        // left standing across another movement's crossing.
        if (!lane.connector && nl.connector && !nl.conflicts.empty() && !nl.next.empty() && rem > 0.0f) {
            const std::uint32_t out = nl.next[0];
            float room = g.lanes[out].length;
            bool slow = false;
            if (const std::int64_t f = first_on(out); f >= 0) {
                const Snap& o = snap[static_cast<std::size_t>(f)];
                room = o.distance - o.length;
                slow = o.speed < 3.0f;
            }
            const auto& ac = *agents[self].c;
            for (const std::uint32_t feeder : g.lanes[out].prev)
                if (const auto it = on_lane.find(feeder); it != on_lane.end())
                    for (const std::uint32_t o_idx : it->second) room -= snap[o_idx].length + std::max(ac.min_gap, 0.0f);
            if (slow && room < me.length + std::max(ac.min_gap, 0.0f)) consider(rem, 0, true, false, true);
        }
        // Crossings at permissive junctions (ADR-1704), on the connector this car is on or about
        // to take. Nobody drives into a crossing another car is in; a yielding turn also waits
        // for a gap in the traffic green with it, stopping short of the crossing.
        const std::uint32_t cross_lane = lane.connector ? me.lane : nl.connector ? me.next : kNone;
        if (cross_lane != kNone && !g.lanes[cross_lane].conflicts.empty()) {
            const Lane& cl = g.lanes[cross_lane];
            const float base = lane.connector ? -me.distance : rem; // my front to the connector's start
            const auto& ac = *agents[self].c;
            // A car inside the junction held this long by cars in its way drives on through them
            // (a circular wait between cars in the box; SUMO's junction-blocker timeout).
            const bool impatient = lane.connector && ac.crossing_wait > kCrossingPatience;
            const auto time_to = [](float d, float v, float a) {
                return d <= 0.0f ? 0.0f : (std::sqrt(v * v + 2.0f * a * d) - v) / std::max(a, 0.1f);
            };
            for (const Lane::Conflict& cf : cl.conflicts) {
                const float to_point = base + cf.at;
                if (to_point < kConflictCommit || to_point > horizon) continue; // committed, or far off
                const float stop = to_point - kConflictClear + std::max(ac.min_gap, 0.0f); // IDM stops min_gap short
                const Lane& other = g.lanes[cf.lane];
                const float zone_lo = cf.other_at - kConflictClear, zone_hi = cf.other_at + kConflictClear;
                bool blocked = false;
                float nearest = std::numeric_limits<float>::infinity(); // other's front to the zone
                float nearest_speed = 0;
                std::uint32_t nearest_idx = 0;
                if (const auto it = on_lane.find(cf.lane); it != on_lane.end())
                    for (const std::uint32_t o_idx : it->second) {
                        const Snap& o = snap[o_idx];
                        // In the crossing once committed to it (as this car is, below).
                        if (o.distance > cf.other_at - kConflictCommit && o.distance - o.length < zone_hi) blocked = true;
                        else if (o.distance <= zone_lo && zone_lo - o.distance < nearest) {
                            nearest = zone_lo - o.distance;
                            nearest_speed = o.speed;
                            nearest_idx = o_idx;
                        }
                    }
                if (blocked) {
                    if (!impatient) consider(stop, 0, false, false, true);
                    continue;
                }
                const float mine = to_point - kConflictClear; // my front to the zone
                // Cars of another phase still in the junction (clearing at the end of their
                // green, or this one is): the first to reach the crossing goes first, judged the
                // same way by both cars.
                if (other.signal != cl.signal || other.phase != cl.phase) {
                    if (!std::isfinite(nearest)) continue;
                    const float t_other = time_to(nearest, nearest_speed, 2.0f), t_mine = time_to(std::max(mine, 0.0f), me.speed, 2.0f);
                    if (!impatient && (t_other < t_mine || (t_other == t_mine && agents[nearest_idx].entity.index < agents[self].entity.index)))
                        consider(stop, 0, false, false, true);
                    continue;
                }
                // Yield to the traffic green in this phase: cars on that connector or about to
                // take it (only turns yield; ties between yielding turns go to the nearer car).
                if (!cl.yield) continue;
                if (!std::isfinite(nearest) && !other.prev.empty() && g.light(cf.lane, tw.time, &tw.signal_state) != Light::Red) {
                    const std::uint32_t feeder = other.prev[0];
                    if (const auto it = on_lane.find(feeder); it != on_lane.end()) {
                        const auto& queue = it->second;
                        int looked = 0;
                        for (auto o_it = queue.rbegin(); o_it != queue.rend() && looked < 3; ++o_it, ++looked) {
                            const Snap& o = snap[*o_it];
                            if (o.next != cf.lane) continue;
                            nearest = g.lanes[feeder].length - o.distance + zone_lo;
                            nearest_speed = o.speed;
                            nearest_idx = *o_it;
                            break;
                        }
                    }
                }
                if (!std::isfinite(nearest) || nearest > horizon) continue;
                bool give_way = false;
                if (other.yield) { // both yield: the nearer goes first
                    give_way = nearest < mine || (nearest == mine && agents[nearest_idx].entity.index < agents[self].entity.index);
                } else {
                    const float t_other = time_to(nearest, nearest_speed, 2.0f);
                    const float t_me = time_to(to_point + kConflictClear + me.length, me.speed, std::max(ac.acceleration, 0.1f));
                    give_way = t_other < t_me + traffic_gap_margin(ac);
                }
                if (give_way) consider(stop, 0, false, false, true);
            }
        }
        return best;
    };

    // Nearest cars ahead (front bumper further along) and behind on `lane` around distance `d`,
    // from the occupancy lists (which follow lane changes made earlier this frame).
    struct Around {
        std::int64_t lead{-1}, follow{-1};
    };
    auto around = [&](std::uint32_t lane, float d, std::uint32_t self) {
        Around r;
        const auto it = on_lane.find(lane);
        if (it == on_lane.end()) return r;
        const auto& list = it->second; // sorted by distance
        auto pos = std::upper_bound(list.begin(), list.end(), d, [&](float x, std::uint32_t o) { return x < snap[o].distance; });
        for (auto l = pos; l != list.end(); ++l)
            if (*l != self) {
                r.lead = *l;
                break;
            }
        while (pos != list.begin()) {
            --pos;
            if (*pos != self) {
                r.follow = *pos;
                break;
            }
        }
        return r;
    };
    auto desired = [&](const TrafficAgentComponent& c, std::uint32_t lane) {
        return std::min(std::max(c.max_speed, 0.1f), agent_lane_limit(g, c, lane));
    };
    auto gap_ahead = [&](float front, std::int64_t lead) {
        return lead < 0 ? std::numeric_limits<float>::infinity()
                        : snap[static_cast<std::size_t>(lead)].distance - snap[static_cast<std::size_t>(lead)].length - front;
    };
    auto speed_of = [&](std::int64_t o) { return o < 0 ? 0.0f : snap[static_cast<std::size_t>(o)].speed; };
    // Acceleration of car `o` behind a car whose rear is at `rear` driving at `v` (or open road).
    auto follower_accel = [&](std::int64_t o, float rear, float v, bool open) {
        const auto& oc = *agents[static_cast<std::size_t>(o)].c;
        const Snap& os = snap[static_cast<std::size_t>(o)];
        return idm_accel(oc, os.speed, desired(oc, os.lane), open ? std::numeric_limits<float>::infinity() : rear - os.distance, v);
    };
    // Nearest obstacle on `lane` ahead of the rear bumper at `rear` (this lane only): the gap from
    // `front` and its speed along the lane. Lets lane changes steer around obstacles (ADR-0290).
    auto obstacle_on = [&](std::uint32_t lane, float front, float rear, std::uint32_t self, float& gap, float& speed) {
        const Lane& ln = g.lanes[lane];
        for (const Obstacle& o : obstacles) {
            if (o.entity == agents[self].entity) continue;
            float s = 0, lateral = 0;
            if (!project_on_lane(ln, o.position, s, lateral) || lateral > kAgentHalfWidth + o.radius || s <= rear) continue;
            const float og = s - o.radius - front;
            if (og < gap) {
                Vec3 tangent;
                (void)g.point_at(lane, s, &tangent);
                gap = og;
                speed = std::max(0.0f, math::dot(o.velocity, tangent));
            }
        }
    };
    // MOBIL (ADR-0289): picks the neighbouring lane worth changing to, or kNone.
    auto choose_change = [&](std::uint32_t self) -> std::uint32_t {
        const auto& c = *agents[self].c;
        const Snap& me = snap[self];
        const Lane& lane = g.lanes[me.lane];
        if (lane.connector || (lane.inner == kNone && lane.outer == kNone)) return kNone;
        // Route need (ADR-1452): the route table includes lane changes, so a neighbour that is
        // cheaper by about a change is the lane the route needs, and one dearer by about a change
        // leaves it.
        const std::vector<float>* table = nullptr;
        if (c.route && !c.arrived && c.goal_lane < g.lanes.size()) table = &route_table(tw, c.goal_lane, c.avoid_traffic);
        const float change_cost = c.avoid_traffic ? kLaneChangeSeconds : kLaneChangeMetres;
        const auto route_gain = [&](std::uint32_t target) -> float {
            if (!table || target >= table->size()) return 0.0f;
            const float here = (*table)[me.lane], there = (*table)[target];
            if (there + 0.5f * change_cost < here) return kRouteBias;
            if (there > here + 0.5f * change_cost) return -kRouteBias;
            return 0.0f;
        };
        const bool needed = route_gain(lane.outer) > 0 || route_gain(lane.inner) > 0;
        // Late changes only when the route needs them (5 m before the junction at the latest).
        if (lane.length - me.distance < (needed ? 5.0f : me.speed * kChangeTime + 10.0f)) return kNone;
        // Nor right after a junction: cars still on the connectors into the target lane are not
        // visible to the gap checks below (ADR-1452). A car stopped by an obstacle there may
        // still pull out once no car is on those connectors (ADR-2621); it would wait forever.
        const bool early = me.distance - me.length < 10.0f;
        const float v0 = desired(c, me.lane);
        const Around own = around(me.lane, me.distance, self);
        const float rear = me.distance - me.length;
        float own_gap = gap_ahead(me.distance, own.lead), own_speed = speed_of(own.lead);
        bool blocked = false; // held up by an obstacle rather than a car
        if (!obstacles.empty()) {
            const float car_gap = own_gap;
            obstacle_on(me.lane, me.distance, rear, self, own_gap, own_speed);
            blocked = own_gap < car_gap;
        }
        // Cars waiting in a queue stay in it; only an obstacle makes a stopped car pull out.
        if (me.speed < 1.0f && !blocked && !needed) return kNone;
        if (early && !(blocked && me.speed < 1.0f)) return kNone;
        // Cars on a connector that ends in `target`, unseen by the gap checks.
        const auto incoming = [&](std::uint32_t target) {
            for (const Snap& o : snap)
                if (o.next == target && o.lane < g.lanes.size() && g.lanes[o.lane].connector) return true;
            return false;
        };
        const float a_old = idm_accel(c, me.speed, v0, own_gap, own_speed);
        float old_follower_gain = 0;
        if (own.follow >= 0) {
            // The car behind loses us as its leader and gets ours instead.
            const float before = follower_accel(own.follow, rear, me.speed, false);
            const float after = own.lead < 0 ? follower_accel(own.follow, 0, 0, true)
                                             : follower_accel(own.follow, snap[static_cast<std::size_t>(own.lead)].distance -
                                                                              snap[static_cast<std::size_t>(own.lead)].length,
                                                              speed_of(own.lead), false);
            old_follower_gain = after - before;
        }
        const float p = std::clamp(c.politeness, 0.0f, 1.0f);
        std::uint32_t best = kNone;
        float best_gain = kChangeThreshold;
        for (const std::uint32_t target : {lane.outer, lane.inner}) {
            if (target == kNone || target >= g.lanes.size()) continue;
            if (early && incoming(target)) continue;
            const Around there = around(target, me.distance, self);
            float lead_gap = gap_ahead(me.distance, there.lead), lead_speed = speed_of(there.lead);
            if (!obstacles.empty()) {
                float og = std::numeric_limits<float>::infinity(), os = 0;
                obstacle_on(target, me.distance, rear, self, og, os);
                if (og < kChangeGap) continue; // an obstacle alongside
                if (og < lead_gap) {
                    lead_gap = og;
                    lead_speed = os;
                }
            }
            if (lead_gap < kChangeGap) continue;
            float new_follower_gain = 0;
            if (there.follow >= 0) {
                const Snap& f = snap[static_cast<std::size_t>(there.follow)];
                if (rear - f.distance < kChangeGap) continue;
                const float after = follower_accel(there.follow, rear, me.speed, false);
                if (after < -kSafeBraking) continue; // would make it brake hard: unsafe
                const float before = there.lead < 0 ? follower_accel(there.follow, 0, 0, true)
                                                    : follower_accel(there.follow, snap[static_cast<std::size_t>(there.lead)].distance -
                                                                                       snap[static_cast<std::size_t>(there.lead)].length,
                                                                     speed_of(there.lead), false);
                new_follower_gain = after - before;
            }
            const float a_new = idm_accel(c, me.speed, desired(c, target), lead_gap, lead_speed);
            const float gain = a_new - a_old + p * (new_follower_gain + old_follower_gain) +
                               (target == lane.outer ? kKerbBias : -kKerbBias) + route_gain(target);
            if (gain > best_gain) {
                best_gain = gain;
                best = target;
            }
        }
        return best;
    };

    struct Arrival {
        Entity entity;
        std::uint32_t lane;
        float distance;
    };
    std::vector<Arrival> arrivals;
    for (std::uint32_t i = 0; i < agents.size(); ++i) {
        Agent& a = agents[i];
        TrafficAgentComponent& c = *a.c;
        const gameplay::LodTick tick = gameplay::simulation_lod_tick(w.get<gameplay::SimulationLodComponent>(a.entity), dt);
        if (!tick.due) {
            stats.mean_speed += c.speed;
            if (c.speed < 0.5f) ++stats.stopped;
            continue;
        }
        ++stats.updated;
        if (c.change_from != kNone) {
            c.change_progress = std::min(1.0f, c.change_progress + std::max(tick.dt, 0.0f) / kChangeTime);
            if (c.change_progress >= 1.0f) c.change_from = kNone;
        } else if (c.change_lanes && c.parked <= 0.0f && !(c.route && c.arrived)) {
            if (const std::uint32_t target = choose_change(i); target != kNone) {
                auto& from_list = on_lane[c.lane];
                from_list.erase(std::remove(from_list.begin(), from_list.end(), i), from_list.end());
                auto& to_list = on_lane[target];
                const auto at = std::find_if(to_list.begin(), to_list.end(), [&](std::uint32_t o) { return snap[o].distance > c.distance; });
                to_list.insert(at, i);
                c.change_from = c.lane;
                c.change_progress = 0;
                c.lane = target;
                c.next = next_for(c, a.seed);
                snap[i].lane = c.lane;
                snap[i].next = c.next;
                ++stats.overtakes;
            }
        }
        Leader lead = find_leader(i);
        const float a_max = std::max(c.acceleration, 0.1f), b = std::max(c.deceleration, 0.1f);
        float remaining_dt = std::max(tick.dt, 0.0f);
        while (remaining_dt > 1e-6f) {
            const float h = std::min(remaining_dt, kMaxSubstep);
            remaining_dt -= h;
            const Lane& lane = g.lanes[c.lane];
            float v0 = std::min(std::max(c.max_speed, 0.1f), agent_lane_limit(g, c, c.lane));
            const float rem = lane.length - c.distance;
            if (c.next != kNone) {
                const float vn = std::min(std::max(c.max_speed, 0.1f), agent_lane_limit(g, c, c.next));
                if (vn < v0) v0 = std::max(std::min(v0, std::sqrt(vn * vn + 2.0f * b * std::max(rem, 0.0f))), 0.1f);
            }
            // Bends ahead on this lane and the next (ADR-0304): arrive at each at its speed. The
            // IDM free-road term brakes gently above v0, so a car too fast for a bend also gets
            // the constant deceleration that reaches the bend speed at the bend (`bend_brake`).
            float bend_brake = std::numeric_limits<float>::infinity();
            const auto brake_for = [&](const Lane& l, float offset) {
                for (const auto& [at, vb_raw] : l.bends) {
                    const float vb = std::max(vb_raw * curve_scale(c), 2.0f); // ADR-1606
                    const float ahead = at + offset - c.distance;
                    if (ahead < -g.settings.curve_spacing) continue;
                    if (ahead > 250.0f) break;
                    v0 = std::min(v0, std::sqrt(vb * vb + 2.0f * b * std::max(ahead, 0.0f)));
                    if (c.speed > vb) bend_brake = std::min(bend_brake, (vb * vb - c.speed * c.speed) / (2.0f * std::max(ahead, 1.0f)));
                }
            };
            if (!lane.bends.empty()) brake_for(lane, 0.0f);
            if (c.next != kNone && rem < 250.0f && !g.lanes[c.next].bends.empty()) brake_for(g.lanes[c.next], lane.length);
            v0 = std::max(v0, 0.1f);
            const float v = c.speed;
            float acc = a_max * (1.0f - std::pow(v / v0, 4.0f));
            if (std::isfinite(lead.gap)) {
                const float s_star = std::max(c.min_gap, 0.0f) +
                                     std::max(0.0f, v * c.time_headway + v * (v - lead.speed) / (2.0f * std::sqrt(a_max * b)));
                const float gap = std::max(lead.gap - (lead.light ? 0.5f : 0.0f), 0.1f);
                acc -= a_max * (s_star / gap) * (s_star / gap);
            }
            acc = std::min(acc, bend_brake);
            acc = std::max(acc, -9.0f);
            float nv = v + acc * h;
            float ds;
            if (nv < 0) {
                ds = acc < 0 ? -0.5f * v * v / acc : 0.0f;
                nv = 0;
            } else {
                ds = 0.5f * (v + nv) * h;
            }
            c.speed = nv;
            ds /= g.stretch_at(c.lane, c.distance); // ground metres -> lane distance (ADR-1613)
            c.distance += ds;
            if (std::isfinite(lead.gap)) lead.gap += lead.speed * h - ds;
            while (c.distance >= g.lanes[c.lane].length) {
                if (c.next == kNone) {
                    c.distance = g.lanes[c.lane].length;
                    c.speed = 0;
                    break;
                }
                c.distance -= g.lanes[c.lane].length;
                tw.last_exit[c.lane] = tw.time;
                c.lane = c.next;
                c.change_from = kNone; // a change still under way finishes as the car leaves the road
                c.change_progress = 1.0f;
                ++c.turns;
                ++stats.lane_changes;
                c.next = next_for(c, a.seed);
            }
        }
        if (lead.light && c.speed < 0.5f) ++stats.waiting_at_light;
        if (c.speed >= 2.0f || (!lead.crossing && c.crossing_wait <= 0.0f)) c.crossing_wait = 0.0f;
        else if (c.speed < 0.5f) c.crossing_wait += std::max(tick.dt, 0.0f);
        if (lead.obstacle && std::isfinite(lead.gap)) ++stats.held_by_obstacle;
        if (c.route && !c.arrived && c.goal_lane != kNone && beside_goal(g, c.lane, c.goal_lane) && c.speed < 0.5f &&
            std::abs(c.distance - c.goal_distance) < 1.5f) {
            c.arrived = true;
            ++stats.arrivals;
            arrivals.push_back({a.entity, c.lane, c.distance});
        }
        // Pull over after arriving; ease back into the lane when driving on again.
        {
            const bool park = c.route && c.arrived && c.park_offset > 0 && !g.lanes[c.lane].connector;
            const float step = std::max(tick.dt, 0.0f) / kParkTime;
            c.parked = park ? std::min(1.0f, c.parked + step) : std::max(0.0f, c.parked - step);
        }
        if (c.speed < 0.5f) ++stats.stopped;
        stats.mean_speed += c.speed;
        if (auto* tr = w.get<scene::Transform>(a.entity)) {
            Vec3 t;
            tr->position = g.point_at(c.lane, c.distance - 0.5f * c.length, &t);
            if (c.change_from != kNone) {
                // Slide across from the old lane along a smoothstep, turned into the move.
                const Vec3 from = g.point_at(c.change_from, c.distance - 0.5f * c.length);
                const float k = std::clamp(c.change_progress, 0.0f, 1.0f);
                const Vec3 side = tr->position - from;
                tr->position = from + side * smoothstep01(k);
                const float lateral = 6.0f * k * (1.0f - k) / kChangeTime; // d(smoothstep)/dt per unit offset
                t = safe_normalize(t * std::max(c.speed, 0.5f) + side * lateral, t);
            }
            if (c.parked > 0 && !g.lanes[c.lane].connector) {
                // Towards the kerb: the side lanes are offset to (ADR-1439).
                const Lane& pl = g.lanes[c.lane];
                const Vec3 kerb = safe_normalize(math::cross(flat(t), kUp), {1, 0, 0}) * (g.settings.left_hand ? -1.0f : 1.0f);
                const float off = static_cast<float>(pl.index) * pl.width + std::max(c.park_offset, 0.0f);
                tr->position = tr->position + kerb * (off * smoothstep01(c.parked));
            }
            const float pitch = -std::atan2(t.y, std::max(math::length(flat(t)), 1e-6f));
            tr->rotation = math::Quat::euler(pitch, std::atan2(t.x, t.z), 0);
        }
    }
    if (stats.agents) stats.mean_speed /= static_cast<float>(stats.agents);
    // Events after the loop: C++ listeners run at once and may change the world.
    for (const Arrival& ar : arrivals) {
        json::Value payload = json::Value::object();
        payload.set("lane", json::Value(static_cast<double>(ar.lane)));
        payload.set("distance", json::Value(static_cast<double>(ar.distance)));
        gameplay::emit_event(scene, "traffic_arrived", std::move(payload), ar.entity, ar.entity);
    }
    stats.update_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    tw.stats = stats;
}

NetworkLoader directory_loader(std::filesystem::path assets_root) {
    return [root = std::move(assets_root)](std::string_view path) -> Result<std::string> {
        auto clean = fs::sanitize_relative(path);
        if (!clean) return std::move(clean).error();
        return fs::read_text(root / *clean, 64u * 1024u * 1024u);
    };
}

Result<RoadNetwork> authored_road_network(const TrafficNetworkComponent& c, const NetworkLoader& loader) {
    if (c.network.empty()) {
        // The component's block and speed limit come from scenes and scripts; the grid goes
        // through validate() like loaded networks so an infinite one is an error (ADR-1942).
        RoadNetwork grid = grid_network(std::clamp<std::uint32_t>(c.columns, 1, 64), std::clamp<std::uint32_t>(c.rows, 1, 64),
                                        std::max(c.block, 10.0f), std::clamp<std::uint32_t>(c.lanes, 1, 4), Vec3{},
                                        std::max(c.speed_limit, 1.0f));
        if (auto problems = validate(grid); !problems.empty())
            return make_error(ErrorCode::InvalidArgument, "grid network: " + problems.front());
        return grid;
    }
    if (!loader) return make_error(ErrorCode::InvalidArgument, std::format("no loader for network '{}'", c.network));
    auto text = loader(c.network);
    if (!text) return make_error(text.error().code, std::format("cannot read '{}': {}", c.network, text.error().message));
    auto parsed = parse_road_network(std::string_view(*text));
    if (!parsed) return make_error(parsed.error().code, std::format("'{}': {}", c.network, parsed.error().message));
    return parsed;
}

namespace {

// Enabled TrafficRoad splines below `owner`, depth first in hierarchy order.
std::vector<Entity> spline_roads(const scene::Scene& scene, Entity owner) {
    std::vector<Entity> out;
    auto& w = const_cast<scene::Scene&>(scene).world();
    if (!w.alive(owner)) return out;
    std::vector<Entity> stack;
    const std::vector<Entity> top = scene.children(owner);
    stack.assign(top.rbegin(), top.rend());
    while (!stack.empty()) {
        const Entity e = stack.back();
        stack.pop_back();
        const auto* road = w.get<TrafficRoadComponent>(e);
        if (road && road->enabled && w.get<gameplay::SplineComponent>(e)) out.push_back(e);
        const std::vector<Entity> kids = scene.children(e);
        stack.insert(stack.end(), kids.rbegin(), kids.rend());
    }
    return out;
}

} // namespace

bool has_spline_roads(const scene::Scene& scene, Entity owner) { return !spline_roads(scene, owner).empty(); }

Result<RoadNetwork> spline_road_network(const scene::Scene& scene, Entity owner) {
    auto& w = const_cast<scene::Scene&>(scene).world();
    const std::vector<Entity> roads = spline_roads(scene, owner);
    RoadNetwork net;
    if (roads.empty()) return net;
    const math::Mat4 to_owner = math::inverse(scene.world_matrix(owner));
    const auto label = [&](Entity e) {
        const auto* n = w.get<scene::Name>(e);
        return std::format("TrafficRoad '{}'", n && !n->value.empty() ? n->value : std::to_string(e.index));
    };
    // Each road's points in the network's space (a closed spline ends where it starts).
    struct Drawn {
        Entity e;
        std::vector<Vec3> pts;
    };
    std::vector<Drawn> drawn;
    std::size_t total = 0;
    for (const Entity e : roads) {
        const auto& sp = *w.get<gameplay::SplineComponent>(e);
        const math::Mat4 m = to_owner * scene.world_matrix(e);
        Drawn d{e, {}};
        for (const Vec3& p : sp.points) {
            if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z)) continue;
            const Vec3 q = m.transform_point(p);
            if (d.pts.empty() || math::length(q - d.pts.back()) > 0.01f) d.pts.push_back(q);
        }
        if (sp.closed && d.pts.size() >= 3) d.pts.push_back(d.pts.front());
        if (d.pts.size() < 2) return make_error(ErrorCode::InvalidArgument, label(e) + " needs two or more spline points");
        total += d.pts.size();
        drawn.push_back(std::move(d));
    }
    if (total > 65536) return make_error(ErrorCode::InvalidArgument, "TrafficRoad splines have more than 65536 points");
    // Junctions: road ends, then points two roads share (a road end on another road's point, or
    // two roads' points within the snap distance).
    const auto find_node = [&](Vec3 p) -> std::uint32_t {
        for (std::uint32_t i = 0; i < net.nodes.size(); ++i)
            if (math::length(net.nodes[i].position - p) <= kRoadSnap) return i;
        return kNone;
    };
    for (const Drawn& d : drawn)
        for (const Vec3 p : {d.pts.front(), d.pts.back()})
            if (find_node(p) == kNone) net.add_node(p);
    for (std::size_t a = 0; a < drawn.size(); ++a)
        for (std::size_t i = 1; i + 1 < drawn[a].pts.size(); ++i) {
            const Vec3 p = drawn[a].pts[i];
            if (find_node(p) != kNone) continue;
            for (std::size_t b = a + 1; b < drawn.size(); ++b) {
                const auto& q = drawn[b].pts;
                if (std::any_of(q.begin() + 1, q.end() - 1, [&](Vec3 x) { return math::length(x - p) <= kRoadSnap; })) {
                    net.add_node(p);
                    break;
                }
            }
        }
    std::vector<Entity> source; // per road: the spline it was cut from
    // Roads: each spline cut at every point on a junction; a piece that would start and end at
    // the same junction (a loop) gets one more junction at its middle point.
    for (const Drawn& d : drawn) {
        const auto& rc = *w.get<TrafficRoadComponent>(d.e);
        Road base;
        base.lanes = rc.lanes;
        base.lanes_back = rc.lanes_back;
        base.speed_limit = rc.speed_limit;
        base.lane_width = rc.lane_width;
        const auto emit = [&](std::uint32_t from, std::uint32_t to, std::vector<Vec3> shape) {
            if (from == to) {
                if (shape.empty()) return false;
                const std::size_t mid = shape.size() / 2;
                const std::uint32_t m = net.add_node(shape[mid]);
                Road r1 = base, r2 = base;
                r1.a = from;
                r1.b = m;
                r1.shape.assign(shape.begin(), shape.begin() + static_cast<std::ptrdiff_t>(mid));
                r2.a = m;
                r2.b = to;
                r2.shape.assign(shape.begin() + static_cast<std::ptrdiff_t>(mid) + 1, shape.end());
                net.add_road(r1);
                net.add_road(r2);
                source.insert(source.end(), 2, d.e);
                return true;
            }
            Road r = base;
            r.a = from;
            r.b = to;
            r.shape = std::move(shape);
            net.add_road(r);
            source.push_back(d.e);
            return true;
        };
        std::uint32_t from = find_node(d.pts.front());
        std::vector<Vec3> shape;
        for (std::size_t i = 1; i < d.pts.size(); ++i) {
            const std::uint32_t at = find_node(d.pts[i]);
            if (at == kNone) {
                shape.push_back(d.pts[i]);
                continue;
            }
            if (at == from && shape.empty()) continue; // a point next to its own junction
            if (!emit(from, at, std::move(shape))) return make_error(ErrorCode::InvalidArgument, label(d.e) + " starts and ends at one junction");
            shape.clear();
            from = at;
        }
    }
    // Problems are reported against the road entity they came from ("road N ..." -> its spline).
    const std::vector<std::string> problems = validate(net);
    if (!problems.empty()) {
        const std::string& first = problems.front();
        constexpr std::string_view prefix = "road ";
        std::size_t index = 0;
        if (first.starts_with(prefix)) {
            const char* begin = first.data() + prefix.size();
            const auto [end, ec] = std::from_chars(begin, first.data() + first.size(), index);
            if (ec == std::errc{} && index < source.size())
                return make_error(ErrorCode::InvalidArgument, label(source[index]) + std::string(end, first.data() + first.size()));
        }
        return make_error(ErrorCode::InvalidArgument, "TrafficRoad splines: " + first);
    }
    return net;
}

Result<RoadNetwork> authored_road_network(const scene::Scene& scene, Entity owner, const TrafficNetworkComponent& c,
                                          const NetworkLoader& loader) {
    if (c.network.empty() && has_spline_roads(scene, owner)) return spline_road_network(scene, owner);
    return authored_road_network(c, loader);
}

LaneGraphSettings authored_lane_settings(const TrafficNetworkComponent& c) {
    LaneGraphSettings settings;
    settings.left_hand = c.left_hand;
    settings.turn_lanes = c.turn_lanes;
    settings.green = std::max(c.green, 1.0f);
    settings.protected_turns = c.protected_turns;
    settings.turn_green = std::max(c.turn_green, 1.0f);
    settings.permissive_turns = c.permissive_turns;
    settings.actuated = c.actuated;
    return settings;
}

bool build_authored_network(scene::Scene& scene, const NetworkLoader& loader) {
    auto& w = scene.world();
    Entity owner{};
    TrafficNetworkComponent* net_c = nullptr;
    w.each<TrafficNetworkComponent>([&](Entity e, TrafficNetworkComponent& c) {
        if (!net_c && !c.built) {
            owner = e;
            net_c = &c;
        }
    });
    if (!net_c) return true;
    net_c->built = true;
    auto net = authored_road_network(scene, owner, *net_c, loader);
    if (!net) {
        GAMUT_LOG_WARN("traffic", "{}", net.error().message);
        return false;
    }
    const LaneGraphSettings settings = authored_lane_settings(*net_c);
    const std::uint32_t vehicles = net_c->vehicles, seed = net_c->seed;
    set_traffic_graph(scene, std::make_shared<LaneGraph>(build_lane_graph(*net, settings)), owner);
    traffic_world(scene).brake_for_bodies = net_c->brake_for_bodies;
    // Copy the template before spawning so the agents become its siblings' children (not its).
    // The vehicle template is the first child that is not a road (ADR-1710).
    Entity templ{};
    for (const Entity k : scene.children(owner))
        if (!w.get<TrafficRoadComponent>(k)) {
            templ = k;
            break;
        }
    const std::vector<Entity> cars = spawn_traffic(scene, vehicles, seed, owner);
    if (templ != Entity{}) {
        for (const Entity car : cars) {
            const Entity copy = scene.duplicate(templ);
            scene.set_parent(copy, car); // keeps the template's local transform as the offset from the car
        }
        // Hide the template's meshes (copies were made above with their own visibility).
        std::vector<Entity> stack{templ};
        while (!stack.empty()) {
            const Entity e = stack.back();
            stack.pop_back();
            if (auto* mr = w.get<scene::MeshRendererComponent>(e)) mr->visible = false;
            for (const Entity k : scene.children(e)) stack.push_back(k);
        }
    }
    return true;
}

void add_traffic_systems(gameplay::Simulation& sim, NetworkLoader loader) {
    register_components();
    sim.add_system("traffic.update", gameplay::Phase::Update, [loader = std::move(loader)](scene::Scene& s, const gameplay::FrameTime& t) {
        if (gameplay::game_paused(s)) return;
        if (s.world().count<TrafficNetworkComponent>() > 0) (void)build_authored_network(s, loader);
        update_traffic(s, t.dt);
    });
}

} // namespace gamut::traffic
