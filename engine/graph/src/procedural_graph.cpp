// SPDX-License-Identifier: Apache-2.0
// Procedural content graphs: node library and the CPU evaluator (ADR-2501).
#include "gamut/graph/procedural_graph.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <format>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <set>
#include <unordered_map>
#include <utility>

namespace gamut::graph {

using json::Value;
using math::Vec3;

namespace {

using T = PinType;

PinDesc pin(std::string name, PinType type, Value def = {}) { return {std::move(name), type, std::move(def), {}}; }
Value vec(double x, double y, double z) { return Value(json::Array{Value(x), Value(y), Value(z)}); }

std::vector<NodeDesc> build_library() {
    std::vector<NodeDesc> L;
    auto node = [&](std::string type, std::string category, std::string title, std::vector<PinDesc> ins, std::vector<PinDesc> outs,
                    std::string tip) {
        L.push_back({std::move(type), std::move(category), std::move(title), std::move(tip), NodeKind::Pure, std::move(ins),
                     std::move(outs), {}, {}, {}});
    };
    const auto points = [] { return pin("points", T::Points); };
    const auto inside_outside = [] { return std::vector<PinDesc>{pin("inside", T::Points), pin("outside", T::Points)}; };

    node(std::string(kProceduralOutputNode), "Output", "Output", {points()}, {},
         "The points to spawn. Each becomes one object: the point's asset (a prefab or mesh) at its position, turned by its yaw "
         "about its up direction and scaled.");

    // Sources.
    node("pcg.grid", "Source", "Grid",
         {pin("origin", T::Vector, vec(0, 0, 0)), pin("count_x", T::Number, Value(10.0)), pin("count_z", T::Number, Value(10.0)),
          pin("spacing", T::Number, Value(2.0)), pin("jitter", T::Number, Value(0.0))},
         {points()},
         "count_x by count_z points centred on origin, spacing metres apart on the XZ plane. Jitter (0..1) moves each point "
         "randomly by up to that fraction of the spacing.");
    node("pcg.scatter", "Source", "Scatter",
         {pin("origin", T::Vector, vec(0, 0, 0)), pin("size", T::Vector, vec(20, 0, 20)), pin("count", T::Number, Value(100.0))},
         {points()}, "count points placed uniformly at random in the box of `size` centred on origin. Points may clump.");
    node("pcg.poisson", "Source", "Poisson Disc",
         {pin("origin", T::Vector, vec(0, 0, 0)), pin("size", T::Vector, vec(20, 0, 20)), pin("radius", T::Number, Value(2.0)),
          pin("max_points", T::Number, Value(10000.0))},
         {points()},
         "Fills the XZ rectangle of `size` centred on origin with points no closer than radius to each other (Bridson's "
         "algorithm): an even, natural-looking spread for trees, rocks and grass clumps.");

    // Surface.
    node("pcg.project", "Surface", "Project to Surface", {points(), pin("offset", T::Number, Value(0.0))},
         {pin("points", T::Points), pin("missed", T::Points)},
         "Drops each point onto the surface below or above it (the terrain) and records the surface normal; offset lifts it "
         "along world up. Points with no surface under them (off the terrain, in a hole) leave through missed.");

    // Filters.
    node("pcg.filter_height", "Filter", "Height Filter",
         {points(), pin("min", T::Number, Value(0.0)), pin("max", T::Number, Value(100.0))}, inside_outside(),
         "Splits the points by height: inside when min <= y <= max.");
    node("pcg.filter_slope", "Filter", "Slope Filter",
         {points(), pin("min_degrees", T::Number, Value(0.0)), pin("max_degrees", T::Number, Value(30.0))}, inside_outside(),
         "Splits the points by the steepness of their normal (0 = flat, 90 = a wall), usually after Project to Surface.");
    node("pcg.noise", "Filter", "Noise Filter",
         {points(), pin("scale", T::Number, Value(0.05)), pin("threshold", T::Number, Value(0.5)), pin("seed", T::Number, Value(0.0))},
         inside_outside(),
         "Smooth 2D noise over XZ (scale = features per metre): inside where the noise is at least threshold, so points "
         "gather in patches. The noise value is written to each point's density.");
    node("pcg.random", "Filter", "Random Keep", {points(), pin("keep", T::Number, Value(0.5))}, inside_outside(),
         "Keeps each point with probability keep (0..1). The choice is fixed per point, so it survives edits elsewhere.");
    node("pcg.bounds", "Filter", "Box Filter",
         {points(), pin("center", T::Vector, vec(0, 0, 0)), pin("size", T::Vector, vec(10, 10, 10))}, inside_outside(),
         "Splits the points by whether they lie inside the box of `size` centred on center (a clearing, a road corridor).");
    // across_ground: ADR-2698.
    node(
        "pcg.self_prune", "Filter", "Self Prune",
        {points(), pin("radius", T::Number, Value(1.0)), pin("across_ground", T::Bool, Value(false))}, {points()},
        "Removes points until no two are closer than radius, visiting them in a random order fixed per point. Distance "
        "is straight-line (3D); across_ground measures it over XZ only, ignoring height, as on a map.");
    node("pcg.difference", "Filter", "Difference",
         {points(), pin("exclude", T::Points), pin("radius", T::Number, Value(1.0)),
          pin("across_ground", T::Bool, Value(false))},
         {points()},
         "Removes the points within radius of any point in exclude: keeps bushes off paths, grass away from rocks. "
         "Distance is straight-line (3D); across_ground measures it over XZ only, ignoring height, so points on a "
         "hillside are cleared around a marker left at y = 0.");

    // Combine and modify.
    node("pcg.merge", "Combine", "Merge", {pin("a", T::Points), pin("b", T::Points)}, {points()},
         "The points of a followed by the points of b.");
    // ADR-2692.
    node("pcg.copy_points", "Combine", "Copy Points",
         {pin("points", T::Points), pin("source", T::Points), pin("rotate", T::Bool, Value(true)),
          pin("scale", T::Bool, Value(true)), pin("attributes", T::String, Value(std::string("source")))},
         {points()},
         "Stamps every source point onto every point, as if the source points were a small pattern built around the "
         "origin: "
         "each copy is moved to the point and, when rotate and scale are on, turned and scaled with it. Builds "
         "clusters (three "
         "rocks around each scatter point), rows of posts at each spline point or props around each building. A copy "
         "keeps "
         "the source point's asset, or takes the point's when it has none; densities multiply; seeds are mixed from "
         "both, so "
         "copies differ. attributes: source or points (which side's attribute values the copies keep).");
    node("pcg.transform", "Modify", "Transform",
         {points(), pin("offset", T::Vector, vec(0, 0, 0)), pin("yaw_min", T::Number, Value(0.0)), pin("yaw_max", T::Number, Value(360.0)),
          pin("scale_min", T::Number, Value(1.0)), pin("scale_max", T::Number, Value(1.0)),
          pin("align_to_normal", T::Bool, Value(false))},
         {points()},
         "Moves every point by offset, gives it a random yaw between yaw_min and yaw_max degrees and multiplies its scale by a "
         "random factor between scale_min and scale_max. align_to_normal stands objects along the surface normal instead of "
         "world up.");
    // Splines (ADR-2505).
    node("pcg.spline_sample", "Spline", "Spline Points",
         {pin("spline", T::String, Value(std::string())), pin("spacing", T::Number, Value(2.0)), pin("offset", T::Number, Value(0.0)),
          pin("both_sides", T::Bool, Value(false))},
         {points()},
         "Points every spacing metres along the spline named `spline` (an entity with a Spline component), facing along it. "
         "offset moves them to the right of the direction of travel (negative: left); both_sides also places a mirrored row on "
         "the left, for fences, lamp posts or trees lining a road.");
    node("pcg.spline_distance", "Spline", "Spline Distance",
         {points(), pin("spline", T::String, Value(std::string())), pin("min", T::Number, Value(0.0)), pin("max", T::Number, Value(4.0))},
         inside_outside(),
         "Splits the points by their distance to the spline across the ground (XZ): inside when min <= distance <= max. Send "
         "outside on to keep a road or river corridor clear.");
    node("pcg.spline_inside", "Spline", "Inside Spline", {points(), pin("spline", T::String, Value(std::string()))},
         inside_outside(),
         "Splits the points by whether they lie within the closed spline's outline seen from above: fill a drawn forest, "
         "field or lake edge.");
    // Attributes (ADR-2510).
    node("pcg.set_attribute", "Attribute", "Set Attribute",
         {points(), pin("name", T::String, Value(std::string("value"))),
          pin("source", T::String, Value(std::string("random"))), pin("value", T::Number, Value(0.0)),
          pin("min", T::Number, Value(0.0)), pin("max", T::Number, Value(1.0)), pin("layer", T::Number, Value(0.0))},
         {points()},
         "Gives every point a named number. source: constant (value), random (between min and max, fixed per point), "
         "density, "
         "height (y), slope (degrees from flat) or layer (the weight 0..1 of the terrain paint layer numbered `layer`, "
         "0..15, "
         "under the point; 0 off the terrain). A graph has up to 8 attribute names.");
    node("pcg.attribute_math", "Attribute", "Attribute Math",
         {points(), pin("name", T::String, Value(std::string("result"))), pin("a", T::String, Value(std::string("value"))),
          pin("op", T::String, Value(std::string("multiply"))), pin("b", T::String, Value(std::string())),
          pin("value", T::Number, Value(1.0))},
         {points()},
         "Writes the attribute `name` as a op b, where b is another attribute or, when empty, value. op: add, subtract, "
         "multiply, divide (by 0 gives 0), min, max or pow. Combine two noise layers, scale a slope by height.");
    node("pcg.filter_attribute", "Attribute", "Attribute Filter",
         {points(), pin("name", T::String, Value(std::string("value"))), pin("min", T::Number, Value(0.5)),
          pin("max", T::Number, Value(1.0))},
         inside_outside(), "Splits the points by a named attribute: inside when min <= value <= max.");
    node("pcg.use_attribute", "Attribute", "Use Attribute",
         {points(), pin("name", T::String, Value(std::string("value"))), pin("target", T::String, Value(std::string("scale"))),
          pin("in_min", T::Number, Value(0.0)), pin("in_max", T::Number, Value(1.0)), pin("out_min", T::Number, Value(0.5)),
          pin("out_max", T::Number, Value(1.5))},
         {points()},
         "Maps a named attribute from in_min..in_max onto out_min..out_max (clamped) and writes it to the point's scale "
         "(multiplied), yaw (degrees, set) or density (set): bigger trees where a noise value is high, rocks turned by slope.");
    // Meshes (ADR-2519).
    node("pcg.mesh_surface", "Surface", "Mesh Surface",
         {pin("mesh", T::String, Value(std::string())), pin("count", T::Number, Value(100.0)),
          pin("align_to_normal", T::Bool, Value(true))},
         {points()},
         "count points scattered over the triangles of the entity named `mesh` (one with a Mesh Renderer), evenly by area. "
         "Each point takes its triangle's normal; align_to_normal stands objects along it (moss on rocks, barnacles on a "
         "hull, lights along a ceiling).");
    // Volumes (ADR-2681).
    node("pcg.volume_sample", "Volume", "Volume Sampler",
         {pin("volume", T::String, Value(std::string())), pin("spacing", T::Number, Value(1.0)),
          pin("jitter", T::Number, Value(0.0))},
         {points()},
         "Fills the volume named `volume` (an entity with a Procedural Volume component: a box or a sphere) with "
         "points on a "
         "3D grid spacing metres apart, lined up with the world axes so moving the volume does not reshuffle the "
         "points it "
         "still covers. Jitter (0..1) moves each point randomly by up to that fraction of the spacing; points jittered "
         "out of "
         "the volume are dropped. Follow with Random Keep for a sparser fill: floating debris, fireflies, asteroid "
         "fields.");
    node("pcg.volume_filter", "Volume", "Inside Volume", {points(), pin("volume", T::String, Value(std::string()))},
         inside_outside(),
         "Splits the points by whether they lie inside the volume named `volume`, in 3D (a rotated or stretched box or "
         "an "
         "ellipsoid): keep trees out of a clearing, fill a cave, limit a scatter to a drawn region.");
    node("pcg.asset", "Modify", "Set Asset", {points(), pin("asset", T::String, Value(std::string()))}, {points()},
         "What the points spawn: a prefab or mesh asset path. Tag branches with different assets and Merge them.");
    return L;
}

const std::vector<NodeDesc>& library() {
    static const std::vector<NodeDesc> lib = build_library();
    return lib;
}

const NodeDesc* find_desc(std::string_view type) {
    static const auto index = [] {
        std::unordered_map<std::string_view, const NodeDesc*> idx;
        for (const auto& d : library()) idx.emplace(d.type, &d);
        return idx;
    }();
    const auto it = index.find(type);
    return it == index.end() ? nullptr : it->second;
}

// ---- hashing and randomness ----

constexpr std::uint32_t fmix(std::uint32_t h) noexcept {
    h ^= h >> 16;
    h *= 0x85EBCA6Bu;
    h ^= h >> 13;
    h *= 0xC2B2AE35u;
    h ^= h >> 16;
    return h;
}
constexpr std::uint32_t mix(std::uint32_t a, std::uint32_t b) noexcept { return fmix(a * 0x9E3779B1u ^ fmix(b + 0x7F4A7C15u)); }
constexpr float unit(std::uint32_t h) noexcept { return static_cast<float>(h >> 8) * (1.0f / 16777216.0f); }

// A small counter-based generator for sources that draw many numbers (Poisson disc).
struct Rng {
    std::uint32_t key;
    std::uint32_t counter{0};
    float next() noexcept { return unit(mix(key, counter++)); }
};

float lattice(int x, int z, std::uint32_t seed) noexcept {
    return unit(mix(mix(seed, static_cast<std::uint32_t>(x)), static_cast<std::uint32_t>(z)));
}

using Points = std::vector<ProceduralPoint>;

struct CellKey {
    int x, y, z;
    friend bool operator==(const CellKey&, const CellKey&) = default;
};
struct CellHash {
    std::size_t operator()(const CellKey& k) const noexcept {
        return mix(mix(static_cast<std::uint32_t>(k.x), static_cast<std::uint32_t>(k.y)), static_cast<std::uint32_t>(k.z));
    }
};

// A uniform grid of point indices with cells `radius` wide, for "is anything within radius".
class SpatialHash {
public:
    explicit SpatialHash(float radius) : inv_(1.0f / radius), r2_(radius * radius) {}
    void insert(const Vec3& p, std::size_t index) { cells_[key(p)].push_back(index); }
    template <typename Positions>
    [[nodiscard]] bool any_within(const Vec3& p, const Positions& positions) const {
        const CellKey c = key(p);
        for (int dz = -1; dz <= 1; ++dz)
            for (int dy = -1; dy <= 1; ++dy)
                for (int dx = -1; dx <= 1; ++dx) {
                    const auto it = cells_.find({c.x + dx, c.y + dy, c.z + dz});
                    if (it == cells_.end()) continue;
                    for (std::size_t i : it->second) {
                        const Vec3 d = positions[i] - p;
                        if (math::dot(d, d) < r2_) return true;
                    }
                }
        return false;
    }

private:
    [[nodiscard]] CellKey key(const Vec3& p) const noexcept {
        constexpr int kLimit = 1 << 28;
        return {math::floor_to_int(p.x * inv_, -kLimit, kLimit), math::floor_to_int(p.y * inv_, -kLimit, kLimit),
                math::floor_to_int(p.z * inv_, -kLimit, kLimit)};
    }
    float inv_;
    float r2_;
    std::unordered_map<CellKey, std::vector<std::size_t>, CellHash> cells_;
};

// Where a point is for Self Prune and Difference: as is, or flattened onto y = 0 when they
// measure across the ground (ADR-2698).
[[nodiscard]] Vec3 spacing_position(const Vec3& p, bool across_ground) noexcept {
    return across_ground ? Vec3{p.x, 0.0f, p.z} : p;
}
// A point's orientation (the spawner's, ADR-2502): +Y turned onto `up` by the shortest arc, then
// `yaw` radians about it.
[[nodiscard]] math::Quat point_frame(const Vec3& up, float yaw) noexcept {
    const math::Quat turn = math::Quat::axis_angle({0.0f, 1.0f, 0.0f}, std::isfinite(yaw) ? yaw : 0.0f);
    const float len = math::length(up);
    if (!(len > 1e-6f) || !std::isfinite(len)) return turn;
    const Vec3 u = up / len;
    math::Quat tilt{};
    if (u.y < -0.9999f)
        tilt = math::Quat::axis_angle({1.0f, 0.0f, 0.0f}, math::kPi);
    else {
        const Vec3 c = math::cross({0.0f, 1.0f, 0.0f}, u);
        tilt = math::normalize(math::Quat{c.x, c.y, c.z, 1.0f + u.y});
    }
    return math::normalize(tilt * turn);
}

// The yaw that makes point_frame(up, yaw) equal `orientation`, whose +Y is `up` (ADR-2703): every
// rotation is a shortest-arc tilt after a turn about +Y, so this is exact. Of the equivalent
// angles, the one nearest `near`.
[[nodiscard]] float yaw_about_up(const Vec3& up, const math::Quat& orientation, float near) noexcept {
    const math::Quat turn = math::normalize(point_frame(up, 0.0f).conjugate() * orientation);
    float yaw = 2.0f * std::atan2(turn.y, turn.w);
    if (!std::isfinite(yaw) || !std::isfinite(near)) return std::isfinite(near) ? near : 0.0f;
    constexpr float kTwoPi = 2.0f * math::kPi;
    yaw += kTwoPi * std::round((near - yaw) / kTwoPi);
    return yaw;
}

struct SpacingPositionsOf {
    const Points& pts;
    bool across_ground;
    Vec3 operator[](std::size_t i) const { return spacing_position(pts[i].position, across_ground); }
};

// ---- evaluation ----

class Evaluator {
public:
    Evaluator(const ScriptGraph& g, const ProceduralContext& ctx, ProceduralResult& out) : g_(g), ctx_(ctx), out_(out) {}

    // Structural and literal checks; false when there are errors.
    bool check() {
        if (g_.domain != GraphDomain::Procedural) {
            error(0, {}, "this is not a procedural graph");
            return false;
        }
        for (const GraphNode& n : g_.nodes)
            nodes_.emplace(n.id, &n);
        for (const GraphNode& n : g_.nodes) {
            const NodeDesc* d = find_desc(n.type);
            if (!d) {
                error(n.id, {}, std::format("unknown procedural node type '{}'", n.type));
                continue;
            }
            desc_[n.id] = d;
            if (n.type == kProceduralOutputNode) outputs_nodes_.push_back(n.id);
        }
        for (const GraphLink& l : g_.links) check_link(l);
        if (outputs_nodes_.empty()) error(0, {}, "the graph needs an Output node");
        else if (outputs_nodes_.size() > 1) {
            for (std::size_t i = 1; i < outputs_nodes_.size(); ++i) error(outputs_nodes_[i], {}, "only one Output node is allowed");
        }
        for (const GraphNode& n : g_.nodes)
            if (desc_.contains(n.id)) check_literals(n);
        if (has_errors()) return false;
        check_attributes();
        if (has_errors()) return false;
        check_cycles();
        if (has_errors()) return false;
        warn_unused();
        return true;
    }

    void run() {
        if (!check()) return;
        const std::uint32_t out_id = outputs_nodes_.front();
        plan(out_id);
        // Dependency order, so no node waits on a recursive call: a chain as long as the
        // document allows (20,000 nodes) runs in constant stack depth.
        for (const std::uint32_t id : order_)
            evaluate(id);
        Points result = input(*node(out_id), "points");
        if (has_errors()) return;
        out_.points = std::move(result);
    }

private:
    void error(std::uint32_t node, std::string pin_name, std::string message) {
        out_.diagnostics.push_back({GraphDiagnostic::Severity::Error, node, std::move(pin_name), std::move(message)});
    }
    void warning(std::uint32_t node, std::string message) {
        out_.diagnostics.push_back({GraphDiagnostic::Severity::Warning, node, {}, std::move(message)});
    }
    [[nodiscard]] bool has_errors() const noexcept { return !out_.ok(); }
    // By id, through an index built once (ScriptGraph::node is a linear search).
    [[nodiscard]] const GraphNode* node(std::uint32_t id) const {
        const auto it = nodes_.find(id);
        return it == nodes_.end() ? nullptr : it->second;
    }

    static const PinDesc* find_pin(const std::vector<PinDesc>& pins, std::string_view name) {
        for (const PinDesc& p : pins)
            if (p.name == name) return &p;
        return nullptr;
    }

    void check_link(const GraphLink& l) {
        const GraphNode* from = node(l.from_node);
        const GraphNode* to = node(l.to_node);
        if (!from || !to) {
            error(from ? l.to_node : l.from_node, {}, "a link points at a node that does not exist");
            return;
        }
        const NodeDesc* fd = find_desc(from->type);
        const NodeDesc* td = find_desc(to->type);
        if (!fd || !td) return; // already reported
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
        if (o->type != T::Points || i->type != T::Points) {
            error(l.to_node, l.to_pin, "only point pins can be linked in a procedural graph; set numbers, vectors and text on the node");
            return;
        }
        const auto key = std::make_pair(l.to_node, l.to_pin);
        if (links_.contains(key)) error(l.to_node, l.to_pin, "this input has more than one link; use Merge to combine point sets");
        links_[key] = &l;
    }

    [[nodiscard]] const Value& literal(const GraphNode& n, std::string_view name) const {
        if (const Value* v = n.inputs.find(name)) return *v;
        static const Value kNull;
        const PinDesc* p = find_pin(desc_.at(n.id)->inputs, name);
        return p ? p->default_value : kNull;
    }
    [[nodiscard]] float number(const GraphNode& n, std::string_view name) const {
        const PinDesc* p = find_pin(desc_.at(n.id)->inputs, name);
        return literal(n, name).as_float(p ? p->default_value.as_float(0.0f) : 0.0f);
    }
    [[nodiscard]] Vec3 vector(const GraphNode& n, std::string_view name) const {
        const Value& v = literal(n, name);
        if (!v.is_array() || v.size() < 3) return {};
        return {v[std::size_t{0}].as_float(), v[std::size_t{1}].as_float(), v[std::size_t{2}].as_float()};
    }

    void check_literals(const GraphNode& n) {
        const NodeDesc& d = *desc_.at(n.id);
        for (const PinDesc& p : d.inputs) {
            if (links_.contains(std::make_pair(n.id, p.name))) continue;
            const Value* v = n.inputs.find(p.name);
            if (!v) continue;
            bool finite = true;
            switch (p.type) {
            case T::Number: finite = v->is_number() && std::isfinite(v->as_number()); break;
            case T::Vector:
                finite = v->is_array() && v->size() >= 3;
                for (std::size_t i = 0; finite && i < 3; ++i) finite = (*v)[i].is_number() && std::isfinite((*v)[i].as_number());
                break;
            case T::Bool: finite = v->is_bool(); break;
            case T::String: finite = v->is_string(); break;
            default: break;
            }
            if (!finite) error(n.id, p.name, std::format("'{}' must be a finite {}", p.name, pin_type_name(p.type)));
        }
        const auto positive = [&](std::string_view name) {
            if (!(number(n, name) > 0.0f)) error(n.id, std::string(name), std::format("{} must be greater than 0", name));
        };
        const auto count = [&](std::string_view name) {
            const float c = number(n, name);
            if (!(c >= 0.0f) || c > static_cast<float>(kMaxProceduralPoints) || c != std::floor(c))
                error(n.id, std::string(name), std::format("{} must be a whole number from 0 to {}", name, kMaxProceduralPoints));
        };
        const auto fraction = [&](std::string_view name) {
            const float f = number(n, name);
            if (!(f >= 0.0f && f <= 1.0f)) error(n.id, std::string(name), std::format("{} must be between 0 and 1", name));
        };
        const std::string_view t = n.type;
        if (t == "pcg.grid") {
            count("count_x");
            count("count_z");
            positive("spacing");
            fraction("jitter");
            if (has_errors()) return;
            const double total = static_cast<double>(number(n, "count_x")) * static_cast<double>(number(n, "count_z"));
            if (total > static_cast<double>(kMaxProceduralPoints))
                error(n.id, {}, std::format("the grid would make {} points; the limit is {}", total, kMaxProceduralPoints));
        } else if (t == "pcg.scatter") {
            count("count");
        } else if (t == "pcg.poisson") {
            positive("radius");
            count("max_points");
            const Vec3 s = vector(n, "size");
            if (s.x < 0.0f || s.z < 0.0f) error(n.id, "size", "size must not be negative");
        } else if (t == "pcg.self_prune" || t == "pcg.difference") {
            positive("radius");
        } else if (t == "pcg.noise") {
            positive("scale");
        } else if (t == "pcg.random") {
            fraction("keep");
        } else if (t == "pcg.filter_height") {
            if (number(n, "min") > number(n, "max")) error(n.id, "min", "min is above max: nothing would be inside");
        } else if (t == "pcg.filter_slope") {
            if (number(n, "min_degrees") > number(n, "max_degrees"))
                error(n.id, "min_degrees", "min_degrees is above max_degrees: nothing would be inside");
        } else if (t == "pcg.spline_sample" || t == "pcg.spline_distance" || t == "pcg.spline_inside") {
            if (literal(n, "spline").as_string_or("").empty()) error(n.id, "spline", "name the spline entity to use");
            if (t == "pcg.spline_sample") positive("spacing");
            if (t == "pcg.spline_distance" && number(n, "min") > number(n, "max"))
                error(n.id, "min", "min is above max: nothing would be inside");
        } else if (t == "pcg.mesh_surface") {
            if (literal(n, "mesh").as_string_or("").empty()) error(n.id, "mesh", "name the mesh entity to use");
            count("count");
        } else if (t == "pcg.volume_sample" || t == "pcg.volume_filter") {
            if (literal(n, "volume").as_string_or("").empty()) error(n.id, "volume", "name the volume entity to use");
            if (t == "pcg.volume_sample") {
                positive("spacing");
                fraction("jitter");
            }
        } else if (t == "pcg.set_attribute" || t == "pcg.filter_attribute" || t == "pcg.use_attribute" ||
                   t == "pcg.attribute_math") {
            const auto identifier = [](const std::string& name) {
                return !name.empty() && name.size() <= 64 && (std::isalpha(static_cast<unsigned char>(name[0])) || name[0] == '_') &&
                       std::all_of(name.begin(), name.end(), [](char ch) { return std::isalnum(static_cast<unsigned char>(ch)) || ch == '_'; });
            };
            if (!identifier(literal(n, "name").as_string_or("")))
                error(n.id, "name", "name the attribute with letters, digits and _ (not starting with a digit)");
            if (t == "pcg.attribute_math") {
                if (!identifier(literal(n, "a").as_string_or(""))) error(n.id, "a", "name the attribute a to read");
                const std::string b = literal(n, "b").as_string_or("");
                if (!b.empty() && !identifier(b)) error(n.id, "b", "b must be an attribute name or empty (use value)");
                if (math_op(literal(n, "op").as_string_or("")) < 0)
                    error(n.id, "op", "op must be add, subtract, multiply, divide, min, max or pow");
            } else if (t == "pcg.set_attribute") {
                const std::string src = literal(n, "source").as_string_or("");
                if (src != "constant" && src != "random" && src != "density" && src != "height" && src != "slope" &&
                    src != "layer")
                    error(n.id, "source", "source must be constant, random, density, height, slope or layer");
                if (src == "layer") { // ADR-2705
                    const float layer = number(n, "layer");
                    if (!(layer >= 0.0f && layer < static_cast<float>(kProceduralSurfaceLayers)) ||
                        layer != std::floor(layer))
                        error(n.id, "layer",
                              std::format("layer must be a whole number 0..{}", kProceduralSurfaceLayers - 1));
                }
                if (src == "random" && number(n, "min") > number(n, "max")) error(n.id, "min", "min is above max");
            } else if (t == "pcg.filter_attribute") {
                if (number(n, "min") > number(n, "max")) error(n.id, "min", "min is above max: nothing would be inside");
            } else {
                const std::string target = literal(n, "target").as_string_or("");
                if (target != "scale" && target != "yaw" && target != "density") error(n.id, "target", "target must be scale, yaw or density");
                if (number(n, "in_min") == number(n, "in_max")) error(n.id, "in_max", "in_min and in_max must differ");
            }
        } else if (t == "pcg.copy_points") {
            const std::string side = literal(n, "attributes").as_string_or("");
            if (side != "source" && side != "points") error(n.id, "attributes", "attributes must be source or points");
        } else if (t == "pcg.transform") {
            if (number(n, "scale_min") < 0.0f || number(n, "scale_max") < 0.0f) error(n.id, "scale_min", "scales must not be negative");
        }
    }

    static int math_op(std::string_view op) noexcept {
        constexpr std::string_view ops[]{"add", "subtract", "multiply", "divide", "min", "max", "pow"};
        for (int i = 0; i < 7; ++i)
            if (op == ops[i]) return i;
        return -1;
    }
    static float apply_math(int op, float a, float b) noexcept {
        switch (op) {
        case 0: return a + b;
        case 1: return a - b;
        case 2: return a * b;
        case 3: return b != 0.0f ? a / b : 0.0f;
        case 4: return std::min(a, b);
        case 5: return std::max(a, b);
        default: {
            const float r = std::pow(a, b);
            return std::isfinite(r) ? r : 0.0f;
        }
        }
    }
    [[nodiscard]] int slot_of(std::string_view name) const {
        const auto it = std::find(out_.attributes.begin(), out_.attributes.end(), name);
        return it == out_.attributes.end() ? -1 : static_cast<int>(it - out_.attributes.begin());
    }

    // Attribute names come from the Set Attribute and Attribute Math nodes, in node id order
    // (ADR-2510, ADR-2519).
    void check_attributes() {
        std::vector<const GraphNode*> sets;
        for (const GraphNode& n : g_.nodes)
            if (n.type == "pcg.set_attribute" || n.type == "pcg.attribute_math") sets.push_back(&n);
        std::sort(sets.begin(), sets.end(), [](const GraphNode* a, const GraphNode* b) { return a->id < b->id; });
        for (const GraphNode* n : sets) {
            const std::string name = literal(*n, "name").as_string_or("");
            if (std::find(out_.attributes.begin(), out_.attributes.end(), name) != out_.attributes.end()) continue;
            if (out_.attributes.size() == kMaxPointAttributes) {
                error(n->id, "name", std::format("a graph has at most {} attribute names", kMaxPointAttributes));
                return;
            }
            out_.attributes.push_back(name);
        }
        for (const GraphNode& n : g_.nodes)
            if ((n.type == "pcg.filter_attribute" || n.type == "pcg.use_attribute") && attribute_slot(n) < 0)
                error(n.id, "name", std::format("no Set Attribute node writes '{}'", literal(n, "name").as_string_or("")));
            else if (n.type == "pcg.attribute_math")
                for (const char* pin_name : {"a", "b"}) {
                    const std::string name = literal(n, pin_name).as_string_or("");
                    if (!name.empty() && slot_of(name) < 0)
                        error(n.id, pin_name, std::format("no Set Attribute node writes '{}'", name));
                }
    }
    [[nodiscard]] int attribute_slot(const GraphNode& n) const {
        const std::string name = literal(n, "name").as_string_or("");
        const auto it = std::find(out_.attributes.begin(), out_.attributes.end(), name);
        return it == out_.attributes.end() ? -1 : static_cast<int>(it - out_.attributes.begin());
    }

    void check_cycles() {
        // Iterative DFS over links (from -> to); a back edge is a cycle.
        std::map<std::uint32_t, std::vector<std::uint32_t>> next;
        for (const auto& [key, link] : links_) next[link->from_node].push_back(key.first);
        std::map<std::uint32_t, int> state; // 1 = on the stack, 2 = done
        for (const GraphNode& root : g_.nodes) {
            if (state[root.id] != 0) continue;
            std::vector<std::pair<std::uint32_t, std::size_t>> stack{{root.id, 0}};
            state[root.id] = 1;
            while (!stack.empty()) {
                auto& [id, child] = stack.back();
                const auto& kids = next[id];
                if (child == kids.size()) {
                    state[id] = 2;
                    stack.pop_back();
                    continue;
                }
                const std::uint32_t k = kids[child++];
                if (state[k] == 1) {
                    error(k, {}, "this node feeds itself through a loop of links");
                    return;
                }
                if (state[k] == 0) {
                    state[k] = 1;
                    stack.emplace_back(k, 0);
                }
            }
        }
    }

    void warn_unused() {
        // Walk upstream from the Output node (a std::set worklist: GCC 15 reports a false
        // -Wfree-nonheap-object for a copied std::vector here).
        std::map<std::uint32_t, std::vector<std::uint32_t>> feeders; // node -> the nodes linked into it
        for (const auto& [key, link] : links_)
            feeders[key.first].push_back(link->from_node);
        std::map<std::uint32_t, bool> used;
        std::set<std::uint32_t> todo{outputs_nodes_.front()};
        while (!todo.empty()) {
            const std::uint32_t id = *todo.begin();
            todo.erase(todo.begin());
            if (used[id]) continue;
            used[id] = true;
            for (const std::uint32_t from : feeders[id])
                if (!used[from]) todo.insert(from);
        }
        for (const GraphNode& n : g_.nodes)
            if (!used[n.id]) warning(n.id, "not connected to the Output node; it makes nothing");
    }

    [[nodiscard]] static std::size_t output_index(const NodeDesc& d, std::string_view pin_name) noexcept {
        for (std::size_t i = 0; i < d.outputs.size(); ++i)
            if (d.outputs[i].name == pin_name) return i;
        return d.outputs.size();
    }

    // The nodes the Output depends on, each after everything it reads (an iterative post-order
    // walk over the links), and how many links read each of their outputs.
    void plan(std::uint32_t out_id) {
        std::map<std::uint32_t, std::vector<const GraphLink*>> inputs_of;
        for (const auto& [key, link] : links_)
            inputs_of[key.first].push_back(link);
        std::set<std::uint32_t> seen{out_id};
        std::vector<std::pair<std::uint32_t, std::size_t>> stack{{out_id, 0}};
        while (!stack.empty()) {
            auto& [id, next] = stack.back();
            const auto& ins = inputs_of[id];
            if (next == ins.size()) {
                if (id != out_id) order_.push_back(id);
                stack.pop_back();
                continue;
            }
            const GraphLink* l = ins[next++];
            const std::size_t idx = output_index(*desc_.at(l->from_node), l->from_pin);
            ++reads_[std::make_pair(l->from_node, idx)];
            if (seen.insert(l->from_node).second) stack.emplace_back(l->from_node, 0);
        }
    }

    // The points arriving at input `name` of `n` (empty when unlinked). The last link to read an
    // output takes it without a copy, and the node's points are freed with it, so a long chain
    // holds one or two point sets at a time rather than one per node.
    Points input(const GraphNode& n, std::string_view name) {
        const auto it = links_.find(std::make_pair(n.id, std::string(name)));
        if (it == links_.end()) return {};
        const GraphLink& l = *it->second;
        const auto cached = cache_.find(l.from_node);
        if (cached == cache_.end()) return {};
        std::vector<Points>& outs = cached->second;
        const std::size_t idx = output_index(*desc_.at(l.from_node), l.from_pin);
        if (idx >= outs.size()) return {};
        const auto reads = reads_.find(std::make_pair(l.from_node, idx));
        if (reads != reads_.end() && reads->second > 0) {
            --reads->second;
            if (reads->second == 0) return std::exchange(outs[idx], Points{});
        }
        return outs[idx];
    }

    void evaluate(std::uint32_t id) {
        if (cache_.contains(id)) return;
        const GraphNode& n = *node(id);
        std::vector<Points> outs = compute(n);
        for (const Points& p : outs)
            if (p.size() > kMaxProceduralPoints) {
                error(id, {}, std::format("{} made {} points; the limit is {}", desc_.at(id)->title, p.size(), kMaxProceduralPoints));
                outs.assign(outs.size(), Points{});
                break;
            }
        // Outputs nothing reads (an unused `outside`) are dropped at once.
        for (std::size_t i = 0; i < outs.size(); ++i)
            if (!reads_.contains(std::make_pair(id, i))) outs[i] = Points{};
        cache_[id] = std::move(outs);
    }

    [[nodiscard]] ProceduralPoint make_point(const GraphNode& n, std::size_t index, Vec3 position) const {
        ProceduralPoint p;
        p.position = position;
        p.seed = mix(mix(ctx_.seed, n.id), static_cast<std::uint32_t>(index));
        return p;
    }
    // A number in [0, 1) fixed for this point and node, channel `c` (several per node).
    [[nodiscard]] static float chance(const ProceduralPoint& p, const GraphNode& n, std::uint32_t c = 0) noexcept {
        return unit(mix(mix(p.seed, n.id), c));
    }

    template <typename Pred>
    static std::vector<Points> split(Points in, Pred keep) {
        Points inside, outside;
        for (ProceduralPoint& p : in) (keep(p) ? inside : outside).push_back(std::move(p));
        return {std::move(inside), std::move(outside)};
    }

    std::vector<Points> compute(const GraphNode& n) {
        const std::string_view t = n.type;
        if (t == "pcg.grid") return {grid(n)};
        if (t == "pcg.scatter") return {scatter(n)};
        if (t == "pcg.poisson") return {poisson(n)};
        if (t == "pcg.project") return project(n);
        if (t == "pcg.filter_height") {
            const float lo = number(n, "min"), hi = number(n, "max");
            return split(input(n, "points"), [&](const ProceduralPoint& p) { return p.position.y >= lo && p.position.y <= hi; });
        }
        if (t == "pcg.filter_slope") {
            const float lo = number(n, "min_degrees"), hi = number(n, "max_degrees");
            return split(input(n, "points"), [&](const ProceduralPoint& p) {
                const float ny = math::clamp(math::normalize(p.normal).y, -1.0f, 1.0f);
                const float slope = math::degrees(std::acos(ny));
                return slope >= lo && slope <= hi;
            });
        }
        if (t == "pcg.noise") {
            const float scale = number(n, "scale"), threshold = number(n, "threshold");
            const std::uint32_t seed = mix(ctx_.seed, static_cast<std::uint32_t>(static_cast<std::int64_t>(number(n, "seed"))));
            Points in = input(n, "points");
            for (ProceduralPoint& p : in) p.density = procedural_noise(p.position.x * scale, p.position.z * scale, seed);
            return split(std::move(in), [&](const ProceduralPoint& p) { return p.density >= threshold; });
        }
        if (t == "pcg.random") {
            const float keep = number(n, "keep");
            return split(input(n, "points"), [&](const ProceduralPoint& p) { return chance(p, n) < keep; });
        }
        if (t == "pcg.bounds") {
            const Vec3 c = vector(n, "center");
            const Vec3 h = vector(n, "size") * 0.5f;
            return split(input(n, "points"), [&](const ProceduralPoint& p) {
                const Vec3 d = p.position - c;
                return std::abs(d.x) <= h.x && std::abs(d.y) <= h.y && std::abs(d.z) <= h.z;
            });
        }
        if (t == "pcg.self_prune") return {self_prune(n)};
        if (t == "pcg.difference") return {difference(n)};
        if (t == "pcg.merge") {
            Points a = input(n, "a");
            Points b = input(n, "b");
            if (a.size() + b.size() > kMaxProceduralPoints) {
                error(n.id, {}, std::format("Merge would make {} points; the limit is {}", a.size() + b.size(), kMaxProceduralPoints));
                return {Points{}};
            }
            a.insert(a.end(), std::make_move_iterator(b.begin()), std::make_move_iterator(b.end()));
            return {std::move(a)};
        }
        if (t == "pcg.transform") return {transform(n)};
        if (t == "pcg.copy_points") return {copy_points(n)};
        if (t == "pcg.spline_sample") return {spline_points(n)};
        if (t == "pcg.spline_distance") {
            const ProceduralSpline* sp = spline(n);
            if (!sp) return {Points{}, Points{}};
            const float lo = number(n, "min"), hi = number(n, "max");
            return split(input(n, "points"), [&](const ProceduralPoint& p) {
                const float d = distance_xz(*sp, p.position);
                return d >= lo && d <= hi;
            });
        }
        if (t == "pcg.spline_inside") {
            const ProceduralSpline* sp = spline(n);
            if (!sp) return {Points{}, Points{}};
            if (!sp->closed) {
                error(n.id, "spline", std::format("spline '{}' is open; Inside Spline needs a closed one", literal(n, "spline").as_string_or("")));
                return {Points{}, Points{}};
            }
            return split(input(n, "points"), [&](const ProceduralPoint& p) { return inside_xz(*sp, p.position); });
        }
        if (t == "pcg.set_attribute") {
            const auto slot = static_cast<std::size_t>(attribute_slot(n));
            const std::string src = literal(n, "source").as_string_or("");
            const float value = number(n, "value"), lo = number(n, "min"), hi = number(n, "max");
            const auto layer = static_cast<std::size_t>(
                std::clamp(number(n, "layer"), 0.0f, static_cast<float>(kProceduralSurfaceLayers - 1)));
            Points in = input(n, "points");
            for (ProceduralPoint& p : in) {
                float v = value;
                if (src == "layer") { // the paint under the point (ADR-2705)
                    SurfaceHit hit;
                    v = ctx_.surface && ctx_.surface(p.position.x, p.position.z, hit) && hit.has_layers
                            ? hit.layers[layer]
                            : 0.0f;
                    if (!std::isfinite(v)) v = 0.0f;
                }
                if (src == "random") v = lo + (hi - lo) * chance(p, n);
                else if (src == "density") v = p.density;
                else if (src == "height") v = p.position.y;
                else if (src == "slope") v = math::degrees(std::acos(math::clamp(math::normalize(p.normal).y, -1.0f, 1.0f)));
                p.attributes[slot] = v;
            }
            return {std::move(in)};
        }
        if (t == "pcg.attribute_math") {
            const auto slot = static_cast<std::size_t>(attribute_slot(n));
            const auto a = static_cast<std::size_t>(slot_of(literal(n, "a").as_string_or("")));
            const int b = slot_of(literal(n, "b").as_string_or(""));
            const int op = math_op(literal(n, "op").as_string_or(""));
            const float value = number(n, "value");
            Points in = input(n, "points");
            for (ProceduralPoint& p : in)
                p.attributes[slot] = apply_math(op, p.attributes[a], b >= 0 ? p.attributes[static_cast<std::size_t>(b)] : value);
            return {std::move(in)};
        }
        if (t == "pcg.mesh_surface") return {mesh_points(n)};
        if (t == "pcg.volume_sample") return {volume_points(n)};
        if (t == "pcg.volume_filter") {
            const Volume* v = volume(n);
            if (!v) return {Points{}, Points{}};
            return split(input(n, "points"), [&](const ProceduralPoint& p) { return v->contains(p.position); });
        }
        if (t == "pcg.filter_attribute") {
            const auto slot = static_cast<std::size_t>(attribute_slot(n));
            const float lo = number(n, "min"), hi = number(n, "max");
            return split(input(n, "points"), [&](const ProceduralPoint& p) { return p.attributes[slot] >= lo && p.attributes[slot] <= hi; });
        }
        if (t == "pcg.use_attribute") {
            const auto slot = static_cast<std::size_t>(attribute_slot(n));
            const std::string target = literal(n, "target").as_string_or("");
            const float i0 = number(n, "in_min"), i1 = number(n, "in_max"), o0 = number(n, "out_min"), o1 = number(n, "out_max");
            Points in = input(n, "points");
            for (ProceduralPoint& p : in) {
                const float u = math::clamp((p.attributes[slot] - i0) / (i1 - i0), 0.0f, 1.0f);
                const float v = o0 + (o1 - o0) * u;
                if (target == "scale") p.scale *= std::max(v, 0.0f);
                else if (target == "yaw") p.yaw = math::radians(v);
                else p.density = v;
            }
            return {std::move(in)};
        }
        if (t == "pcg.asset") {
            const std::string name = literal(n, "asset").as_string_or("");
            std::uint32_t index = 0;
            if (!name.empty()) {
                const auto it = std::find(out_.assets.begin(), out_.assets.end(), name);
                index = static_cast<std::uint32_t>(it - out_.assets.begin());
                if (it == out_.assets.end()) out_.assets.push_back(name);
            }
            Points in = input(n, "points");
            for (ProceduralPoint& p : in) p.asset = index;
            return {std::move(in)};
        }
        return {}; // the Output node has no outputs
    }

    Points grid(const GraphNode& n) const {
        const auto cx = static_cast<std::size_t>(number(n, "count_x"));
        const auto cz = static_cast<std::size_t>(number(n, "count_z"));
        const float s = number(n, "spacing");
        const float jitter = number(n, "jitter") * s;
        const Vec3 o = vector(n, "origin");
        Points pts;
        pts.reserve(cx * cz);
        for (std::size_t j = 0; j < cz; ++j)
            for (std::size_t i = 0; i < cx; ++i) {
                const Vec3 at{o.x + (static_cast<float>(i) - static_cast<float>(cx - 1) * 0.5f) * s, o.y,
                              o.z + (static_cast<float>(j) - static_cast<float>(cz - 1) * 0.5f) * s};
                ProceduralPoint p = make_point(n, pts.size(), at);
                if (jitter > 0.0f) {
                    p.position.x += (chance(p, n, 1) - 0.5f) * jitter;
                    p.position.z += (chance(p, n, 2) - 0.5f) * jitter;
                }
                pts.push_back(p);
            }
        return pts;
    }

    Points scatter(const GraphNode& n) const {
        const auto count = static_cast<std::size_t>(number(n, "count"));
        const Vec3 o = vector(n, "origin");
        const Vec3 s = vector(n, "size");
        Points pts;
        pts.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            ProceduralPoint p = make_point(n, i, o);
            p.position += Vec3{(chance(p, n, 1) - 0.5f) * s.x, (chance(p, n, 2) - 0.5f) * s.y, (chance(p, n, 3) - 0.5f) * s.z};
            pts.push_back(p);
        }
        return pts;
    }

    // Bridson, "Fast Poisson Disk Sampling in Arbitrary Dimensions" (SIGGRAPH 2007 sketch), in 2D.
    Points poisson(const GraphNode& n) {
        const Vec3 o = vector(n, "origin");
        const Vec3 s = vector(n, "size");
        const float r = number(n, "radius");
        const auto max_points = static_cast<std::size_t>(number(n, "max_points"));
        if (max_points == 0 || s.x <= 0.0f || s.z <= 0.0f) return {};
        const double estimate = static_cast<double>(s.x) * static_cast<double>(s.z) / (static_cast<double>(r) * static_cast<double>(r));
        if (estimate > 4.0 * static_cast<double>(kMaxProceduralPoints)) {
            error(n.id, "radius", std::format("radius {} is too small for a {} x {} area (the point limit is {})", r, s.x, s.z,
                                              kMaxProceduralPoints));
            return {};
        }
        const float cell = r / std::sqrt(2.0f);
        const auto gw = static_cast<std::size_t>(std::ceil(s.x / cell)) + 1;
        const auto gh = static_cast<std::size_t>(std::ceil(s.z / cell)) + 1;
        std::vector<std::int32_t> grid(gw * gh, -1);
        std::vector<math::Vec2> samples;
        std::vector<std::size_t> active;
        Rng rng{mix(mix(ctx_.seed, n.id), 0x5EEDu)};
        const auto cell_of = [&](math::Vec2 p) {
            const auto gx = std::min(gw - 1, static_cast<std::size_t>(p.x / cell));
            const auto gz = std::min(gh - 1, static_cast<std::size_t>(p.y / cell));
            return std::pair{gx, gz};
        };
        const auto fits = [&](math::Vec2 p) {
            if (p.x < 0.0f || p.y < 0.0f || p.x > s.x || p.y > s.z) return false;
            const auto [gx, gz] = cell_of(p);
            const std::size_t x0 = gx >= 2 ? gx - 2 : 0, z0 = gz >= 2 ? gz - 2 : 0;
            for (std::size_t z = z0; z <= std::min(gh - 1, gz + 2); ++z)
                for (std::size_t x = x0; x <= std::min(gw - 1, gx + 2); ++x) {
                    const std::int32_t k = grid[z * gw + x];
                    if (k < 0) continue;
                    const math::Vec2 d = samples[static_cast<std::size_t>(k)] - p;
                    if (math::dot(d, d) < r * r) return false;
                }
            return true;
        };
        const auto add = [&](math::Vec2 p) {
            const auto [gx, gz] = cell_of(p);
            grid[gz * gw + gx] = static_cast<std::int32_t>(samples.size());
            active.push_back(samples.size());
            samples.push_back(p);
        };
        add({rng.next() * s.x, rng.next() * s.z});
        constexpr int kAttempts = 30;
        while (!active.empty() && samples.size() < max_points) {
            const std::size_t pick = std::min(active.size() - 1, static_cast<std::size_t>(rng.next() * static_cast<float>(active.size())));
            const math::Vec2 c = samples[active[pick]];
            bool placed = false;
            for (int a = 0; a < kAttempts && !placed; ++a) {
                const float angle = rng.next() * math::kTau;
                const float dist = r * (1.0f + rng.next());
                const math::Vec2 q{c.x + std::cos(angle) * dist, c.y + std::sin(angle) * dist};
                if (fits(q)) {
                    add(q);
                    placed = true;
                }
            }
            if (!placed) {
                active[pick] = active.back();
                active.pop_back();
            }
        }
        Points pts;
        pts.reserve(samples.size());
        for (std::size_t i = 0; i < samples.size(); ++i)
            pts.push_back(make_point(n, i, {o.x - s.x * 0.5f + samples[i].x, o.y, o.z - s.z * 0.5f + samples[i].y}));
        return pts;
    }

    std::vector<Points> project(const GraphNode& n) {
        const float offset = number(n, "offset");
        Points in = input(n, "points");
        Points hit, missed;
        hit.reserve(in.size());
        for (ProceduralPoint& p : in) {
            SurfaceHit h;
            if (!ctx_.surface) {
                p.normal = {0.0f, 1.0f, 0.0f};
                p.position.y += offset;
                hit.push_back(p);
                continue;
            }
            if (ctx_.surface(p.position.x, p.position.z, h) && std::isfinite(h.height)) {
                p.position.y = h.height + offset;
                const float len = math::length(h.normal);
                p.normal = len > 1e-6f && std::isfinite(len) ? h.normal / len : Vec3{0.0f, 1.0f, 0.0f};
                hit.push_back(p);
            } else {
                missed.push_back(p);
            }
        }
        return {std::move(hit), std::move(missed)};
    }

    Points self_prune(const GraphNode& n) {
        const float r = number(n, "radius");
        const bool ground = literal(n, "across_ground").as_bool(false);
        Points in = input(n, "points");
        std::vector<std::size_t> order(in.size());
        std::iota(order.begin(), order.end(), std::size_t{0});
        std::vector<std::uint32_t> priority(in.size());
        for (std::size_t i = 0; i < in.size(); ++i) priority[i] = mix(mix(in[i].seed, n.id), 0xB11Du);
        std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return priority[a] < priority[b]; });
        SpatialHash kept(r);
        std::vector<Vec3> positions(in.size());
        std::vector<bool> keep(in.size(), false);
        for (std::size_t i : order) {
            positions[i] = spacing_position(in[i].position, ground);
            if (kept.any_within(positions[i], positions)) continue;
            kept.insert(positions[i], i);
            keep[i] = true;
        }
        Points out;
        for (std::size_t i = 0; i < in.size(); ++i)
            if (keep[i]) out.push_back(in[i]);
        return out;
    }

    Points difference(const GraphNode& n) {
        const float r = number(n, "radius");
        Points in = input(n, "points");
        const Points ex = input(n, "exclude");
        const bool ground = literal(n, "across_ground").as_bool(false);
        SpatialHash hash(r);
        const SpacingPositionsOf positions{ex, ground};
        for (std::size_t i = 0; i < ex.size(); ++i)
            hash.insert(positions[i], i);
        Points out;
        for (ProceduralPoint& p : in)
            if (!hash.any_within(spacing_position(p.position, ground), positions)) out.push_back(p);
        return out;
    }

    // Copy Points (ADR-2692): every source point, in each target point's frame. The frame is the
    // spawner's (ADR-2502): +Y turned to `up`, then `yaw` about it. A copy's up is the source up in
    // that frame and its yaw whatever makes its orientation the product of both (ADR-2703).
    Points copy_points(const GraphNode& n) {
        Points targets = input(n, "points");
        Points source = input(n, "source");
        const double total = static_cast<double>(targets.size()) * static_cast<double>(source.size());
        if (total > static_cast<double>(kMaxProceduralPoints)) {
            error(n.id, {},
                  std::format("Copy Points would make {} points; the limit is {}", total, kMaxProceduralPoints));
            return {};
        }
        const bool rotate = literal(n, "rotate").as_bool(true), scale = literal(n, "scale").as_bool(true);
        const bool source_attributes = literal(n, "attributes").as_string_or("source") != "points";
        Points out;
        out.reserve(static_cast<std::size_t>(total));
        for (const ProceduralPoint& t : targets) {
            const math::Quat frame = rotate ? point_frame(t.up, t.yaw) : math::Quat{};
            const float k = scale ? t.scale : 1.0f;
            for (const ProceduralPoint& p : source) {
                ProceduralPoint q = p;
                q.position = t.position + frame.rotate(p.position * k);
                if (rotate) {
                    q.up = math::normalize(frame.rotate(p.up));
                    q.normal = math::normalize(frame.rotate(p.normal));
                    // The copy's whole orientation, frame * source, expressed exactly as up and
                    // yaw about up (ADR-2703); the yaw nearest p.yaw + t.yaw, which it equals on
                    // an upright target.
                    q.yaw = yaw_about_up(q.up, frame * point_frame(p.up, p.yaw), p.yaw + t.yaw);
                }
                q.scale = p.scale * k;
                q.density = p.density * t.density;
                q.seed = mix(t.seed, p.seed);
                if (q.asset == 0) q.asset = t.asset;
                if (!source_attributes) q.attributes = t.attributes;
                out.push_back(q);
            }
        }
        return out;
    }

    Points transform(const GraphNode& n) {
        const Vec3 offset = vector(n, "offset");
        const float y0 = math::radians(number(n, "yaw_min")), y1 = math::radians(number(n, "yaw_max"));
        const float s0 = number(n, "scale_min"), s1 = number(n, "scale_max");
        const bool align = literal(n, "align_to_normal").as_bool(false);
        Points in = input(n, "points");
        for (ProceduralPoint& p : in) {
            p.position += offset;
            p.yaw = math::lerp(y0, y1, chance(p, n, 1));
            p.scale *= math::lerp(s0, s1, chance(p, n, 2));
            p.up = align ? p.normal : Vec3{0.0f, 1.0f, 0.0f};
        }
        return in;
    }

    // The spline the node names, looked up once per name; null (and an error) when missing.
    const ProceduralSpline* spline(const GraphNode& n) {
        const std::string name = literal(n, "spline").as_string_or("");
        if (const auto it = splines_.find(name); it != splines_.end()) {
            if (!it->second) error(n.id, "spline", std::format("no spline named '{}'", name));
            return it->second ? &*it->second : nullptr;
        }
        std::optional<ProceduralSpline> found;
        ProceduralSpline sp;
        if (ctx_.splines && ctx_.splines(name, sp)) {
            std::erase_if(sp.points, [](const Vec3& v) { return !std::isfinite(v.x) || !std::isfinite(v.y) || !std::isfinite(v.z); });
            if (sp.points.size() >= 2) found = std::move(sp);
        }
        auto& slot = splines_[name] = std::move(found);
        if (!slot) {
            error(n.id, "spline", ctx_.splines ? std::format("no spline named '{}' (or it has fewer than two points)", name)
                                               : std::string("no splines are available here"));
            return nullptr;
        }
        return &*slot;
    }
    static std::size_t segment_count(const ProceduralSpline& s) noexcept {
        return s.closed && s.points.size() >= 3 ? s.points.size() : s.points.size() - 1;
    }
    static float distance_xz(const ProceduralSpline& s, Vec3 p) noexcept {
        float best = std::numeric_limits<float>::infinity();
        const std::size_t segs = segment_count(s);
        for (std::size_t i = 0; i < segs; ++i) {
            const Vec3 a = s.points[i], b = s.points[(i + 1) % s.points.size()];
            const float dx = b.x - a.x, dz = b.z - a.z;
            const float len2 = dx * dx + dz * dz;
            float t = len2 > 0.0f ? ((p.x - a.x) * dx + (p.z - a.z) * dz) / len2 : 0.0f;
            t = math::clamp(t, 0.0f, 1.0f);
            const float ex = a.x + dx * t - p.x, ez = a.z + dz * t - p.z;
            best = std::min(best, ex * ex + ez * ez);
        }
        return std::sqrt(best);
    }
    // Even-odd rule over the XZ outline.
    static bool inside_xz(const ProceduralSpline& s, Vec3 p) noexcept {
        bool in = false;
        const std::size_t count = s.points.size();
        for (std::size_t i = 0, j = count - 1; i < count; j = i++) {
            const Vec3 a = s.points[i], b = s.points[j];
            if ((a.z > p.z) != (b.z > p.z) && p.x < (b.x - a.x) * (p.z - a.z) / (b.z - a.z) + a.x) in = !in;
        }
        return in;
    }

    // count points on the named mesh, triangles chosen by area (binary search over the running
    // sum), positions uniform within each by the square-root barycentric mapping (Osada et al.,
    // "Shape Distributions", 2002).
    Points mesh_points(const GraphNode& n) {
        const std::string name = literal(n, "mesh").as_string_or("");
        ProceduralMesh mesh;
        if (!ctx_.meshes || !ctx_.meshes(name, mesh)) {
            error(n.id, "mesh", ctx_.meshes ? std::format("no mesh named '{}'", name) : std::string("no meshes are available here"));
            return {};
        }
        std::vector<double> sums;
        std::vector<std::uint32_t> tris;
        double total = 0.0;
        for (std::size_t i = 0; i + 2 < mesh.indices.size(); i += 3) {
            const std::uint32_t i0 = mesh.indices[i], i1 = mesh.indices[i + 1], i2 = mesh.indices[i + 2];
            if (i0 >= mesh.positions.size() || i1 >= mesh.positions.size() || i2 >= mesh.positions.size()) continue;
            const Vec3 c = math::cross(mesh.positions[i1] - mesh.positions[i0], mesh.positions[i2] - mesh.positions[i0]);
            const double area = 0.5 * static_cast<double>(math::length(c));
            if (!(area > 1e-12) || !std::isfinite(area)) continue;
            total += area;
            sums.push_back(total);
            tris.push_back(static_cast<std::uint32_t>(i));
        }
        if (tris.empty()) {
            error(n.id, "mesh", std::format("mesh '{}' has no triangles with area", name));
            return {};
        }
        const auto count = static_cast<std::size_t>(number(n, "count"));
        const bool align = literal(n, "align_to_normal").as_bool(true);
        Points pts;
        pts.reserve(count);
        for (std::size_t k = 0; k < count; ++k) {
            ProceduralPoint p = make_point(n, k, {});
            const double pick = static_cast<double>(chance(p, n, 1)) * total;
            const auto it = std::upper_bound(sums.begin(), sums.end(), pick);
            const std::size_t tri = std::min(static_cast<std::size_t>(it - sums.begin()), tris.size() - 1);
            const std::uint32_t base = tris[tri];
            const Vec3 a = mesh.positions[mesh.indices[base]], b = mesh.positions[mesh.indices[base + 1]],
                       c = mesh.positions[mesh.indices[base + 2]];
            const float r1 = std::sqrt(chance(p, n, 2)), r2 = chance(p, n, 3);
            p.position = a * (1.0f - r1) + b * (r1 * (1.0f - r2)) + c * (r1 * r2);
            p.normal = math::normalize(math::cross(b - a, c - a));
            if (align) p.up = p.normal;
            pts.push_back(p);
        }
        return pts;
    }

    // A looked-up volume with its inverse and world bounds (ADR-2681).
    struct Volume {
        math::Mat4 to_local;
        bool sphere{false};
        Vec3 lo, hi; // world-space bounds of the eight corners
        [[nodiscard]] bool contains(Vec3 p) const noexcept {
            const Vec3 l = to_local.transform_point(p);
            if (sphere) return math::dot(l, l) <= 0.25f;
            return std::abs(l.x) <= 0.5f && std::abs(l.y) <= 0.5f && std::abs(l.z) <= 0.5f;
        }
    };
    // The volume the node names, looked up once per name; null (and an error) when it is missing
    // or has no size.
    const Volume* volume(const GraphNode& n) {
        const std::string name = literal(n, "volume").as_string_or("");
        if (const auto it = volumes_.find(name); it != volumes_.end()) {
            if (!it->second) error(n.id, "volume", std::format("no usable volume named '{}'", name));
            return it->second ? &*it->second : nullptr;
        }
        std::optional<Volume> found;
        std::string why =
            ctx_.volumes ? std::format("no volume named '{}'", name) : std::string("no volumes are available here");
        ProceduralVolume v;
        if (ctx_.volumes && ctx_.volumes(name, v)) {
            Volume vol;
            vol.sphere = v.sphere;
            vol.lo = Vec3{std::numeric_limits<float>::infinity()};
            vol.hi = Vec3{-std::numeric_limits<float>::infinity()};
            bool finite = true;
            for (int c = 0; c < 8; ++c) {
                const Vec3 corner = v.to_world.transform_point(
                    {(c & 1) ? 0.5f : -0.5f, (c & 2) ? 0.5f : -0.5f, (c & 4) ? 0.5f : -0.5f});
                finite = finite && std::isfinite(corner.x) && std::isfinite(corner.y) && std::isfinite(corner.z);
                vol.lo = math::min(vol.lo, corner);
                vol.hi = math::max(vol.hi, corner);
            }
            // The volume's edge lengths and the volume they span (the 3x3 determinant): a flat or
            // collapsed volume has no inside to sample.
            const Vec3 ax = v.to_world.transform_vector({1, 0, 0}), ay = v.to_world.transform_vector({0, 1, 0}),
                       az = v.to_world.transform_vector({0, 0, 1});
            const float det = math::dot(ax, math::cross(ay, az));
            if (!finite || !std::isfinite(det))
                why = std::format("volume '{}' has a transform that is not finite", name);
            else if (std::abs(det) < 1e-9f)
                why = std::format("volume '{}' has no size (a zero or flat scale)", name);
            else {
                vol.to_local = math::inverse(v.to_world);
                found = vol;
            }
        }
        auto& slot = volumes_[name] = found;
        if (!slot) {
            error(n.id, "volume", why);
            return nullptr;
        }
        return &*slot;
    }

    // A world-aligned lattice over the volume's bounds, spacing apart, keeping the cells inside.
    // Each point's seed comes from its lattice cell, so a point keeps its seed (and its yaw,
    // scale and fate downstream) when the volume moves or grows around it.
    Points volume_points(const GraphNode& n) {
        const Volume* v = volume(n);
        if (!v) return {};
        const float s = number(n, "spacing");
        const float jitter = number(n, "jitter") * s;
        constexpr int kLimit = 1 << 28;
        const auto first = [&](float lo) { return math::floor_to_int(std::ceil(lo / s), -kLimit, kLimit); };
        const auto last = [&](float hi) { return math::floor_to_int(std::floor(hi / s), -kLimit, kLimit); };
        const int x0 = first(v->lo.x), x1 = last(v->hi.x), y0 = first(v->lo.y), y1 = last(v->hi.y), z0 = first(v->lo.z),
                  z1 = last(v->hi.z);
        if (x1 < x0 || y1 < y0 || z1 < z0) return {};
        const double cells = (static_cast<double>(x1) - x0 + 1.0) * (static_cast<double>(y1) - y0 + 1.0) *
                             (static_cast<double>(z1) - z0 + 1.0);
        // A box fills its bounds at most; a sphere about half of them. Refuse before allocating
        // when even the kept cells could not fit the limit, and bound the walk over the bounds.
        if (cells > 4.0 * static_cast<double>(kMaxProceduralPoints)) {
            error(
                n.id, "spacing",
                std::format("spacing {} would test {:.0f} lattice cells in the volume's bounds; the point limit is {}",
                            s, cells, kMaxProceduralPoints));
            return {};
        }
        const std::uint32_t base = mix(ctx_.seed, n.id);
        Points pts;
        for (int z = z0; z <= z1; ++z)
            for (int y = y0; y <= y1; ++y)
                for (int x = x0; x <= x1; ++x) {
                    ProceduralPoint p;
                    p.position = Vec3{static_cast<float>(x), static_cast<float>(y), static_cast<float>(z)} * s;
                    p.seed = mix(mix(mix(base, static_cast<std::uint32_t>(x)), static_cast<std::uint32_t>(y)),
                                 static_cast<std::uint32_t>(z));
                    if (jitter > 0.0f)
                        p.position +=
                            Vec3{chance(p, n, 1) - 0.5f, chance(p, n, 2) - 0.5f, chance(p, n, 3) - 0.5f} * jitter;
                    if (!v->contains(p.position)) continue;
                    if (pts.size() == kMaxProceduralPoints) {
                        error(
                            n.id, "spacing",
                            std::format("the volume holds more than {} points at spacing {}", kMaxProceduralPoints, s));
                        return {};
                    }
                    pts.push_back(p);
                }
        return pts;
    }

    Points spline_points(const GraphNode& n) {
        const ProceduralSpline* sp = spline(n);
        if (!sp) return {};
        const float spacing = number(n, "spacing"), offset = number(n, "offset");
        const bool both = literal(n, "both_sides").as_bool(false);
        const std::size_t segs = segment_count(*sp);
        double length = 0.0;
        for (std::size_t i = 0; i < segs; ++i) length += math::length(sp->points[(i + 1) % sp->points.size()] - sp->points[i]);
        const double per_row = std::floor(length / spacing) + (sp->closed ? 0.0 : 1.0);
        if (per_row * (both ? 2.0 : 1.0) > static_cast<double>(kMaxProceduralPoints)) {
            error(n.id, "spacing", std::format("spacing {} would make {} points along a {:.0f} m spline; the limit is {}", spacing,
                                               per_row * (both ? 2.0 : 1.0), length, kMaxProceduralPoints));
            return {};
        }
        Points pts;
        pts.reserve(static_cast<std::size_t>(per_row) * (both ? 2u : 1u));
        const auto count = static_cast<std::size_t>(per_row);
        std::size_t seg = 0;
        double seg_start = 0.0;
        for (std::size_t k = 0; k < count; ++k) {
            const double at = static_cast<double>(k) * static_cast<double>(spacing);
            Vec3 a = sp->points[seg], b = sp->points[(seg + 1) % sp->points.size()];
            double seg_len = math::length(b - a);
            while (seg + 1 < segs && at > seg_start + seg_len) {
                seg_start += seg_len;
                ++seg;
                a = sp->points[seg];
                b = sp->points[(seg + 1) % sp->points.size()];
                seg_len = math::length(b - a);
            }
            const float f = seg_len > 0.0 ? static_cast<float>(std::clamp((at - seg_start) / seg_len, 0.0, 1.0)) : 0.0f;
            const Vec3 pos = a + (b - a) * f;
            Vec3 dir{b.x - a.x, 0.0f, b.z - a.z};
            if (math::length(dir) < 1e-6f) dir = {0.0f, 0.0f, -1.0f};
            dir = math::normalize(dir);
            const Vec3 right = math::normalize(math::cross(dir, Vec3{0.0f, 1.0f, 0.0f}));
            const float yaw = std::atan2(-dir.x, -dir.z); // turns -Z (forward) onto the direction of travel
            for (int side = 0; side < (both ? 2 : 1); ++side) {
                const float o = side == 0 ? offset : -offset;
                ProceduralPoint p = make_point(n, pts.size(), pos + right * o);
                p.yaw = side == 0 ? yaw : yaw + math::kPi;
                pts.push_back(p);
            }
        }
        return pts;
    }

    const ScriptGraph& g_;
    const ProceduralContext& ctx_;
    ProceduralResult& out_;
    std::unordered_map<std::uint32_t, const NodeDesc*> desc_;
    std::unordered_map<std::uint32_t, const GraphNode*> nodes_;
    std::vector<std::uint32_t> outputs_nodes_;
    std::map<std::pair<std::uint32_t, std::string>, const GraphLink*> links_;
    std::unordered_map<std::uint32_t, std::vector<Points>> cache_;
    std::vector<std::uint32_t> order_;                                   // dependency order (plan)
    std::map<std::pair<std::uint32_t, std::size_t>, std::size_t> reads_; // links still to read each output
    std::unordered_map<std::string, std::optional<ProceduralSpline>> splines_;
    std::unordered_map<std::string, std::optional<Volume>> volumes_;
};

} // namespace

std::span<const NodeDesc> procedural_node_library() { return library(); }

bool procedural_graph_uses_splines(const ScriptGraph& graph) {
    return std::any_of(graph.nodes.begin(), graph.nodes.end(), [](const GraphNode& n) { return n.type.starts_with("pcg.spline_"); });
}

bool procedural_graph_uses_meshes(const ScriptGraph& graph) {
    return std::any_of(graph.nodes.begin(), graph.nodes.end(), [](const GraphNode& n) { return n.type == "pcg.mesh_surface"; });
}

namespace {
std::vector<std::string> names_read(const ScriptGraph& graph, bool (*reads)(std::string_view type),
                                    std::string_view pin_name) {
    std::set<std::string> names;
    for (const GraphNode& n : graph.nodes) {
        if (!reads(n.type)) continue;
        const Value* v = n.inputs.find(pin_name);
        const std::string name = v ? v->as_string_or("") : std::string();
        if (!name.empty()) names.insert(name);
    }
    return {names.begin(), names.end()};
}
} // namespace

std::vector<std::string> procedural_graph_spline_names(const ScriptGraph& graph) {
    return names_read(graph, [](std::string_view type) { return type.starts_with("pcg.spline_"); }, "spline");
}

std::vector<std::string> procedural_graph_volume_names(const ScriptGraph& graph) {
    return names_read(graph, [](std::string_view type) { return type.starts_with("pcg.volume_"); }, "volume");
}

std::vector<std::string> procedural_graph_mesh_names(const ScriptGraph& graph) {
    return names_read(graph, [](std::string_view type) { return type == "pcg.mesh_surface"; }, "mesh");
}

bool ProceduralResult::ok() const noexcept {
    return std::none_of(diagnostics.begin(), diagnostics.end(),
                        [](const GraphDiagnostic& d) { return d.severity == GraphDiagnostic::Severity::Error; });
}

std::string ProceduralResult::error_text() const {
    std::string out;
    for (const auto& d : diagnostics) {
        if (d.severity != GraphDiagnostic::Severity::Error) continue;
        if (!out.empty()) out += "\n";
        out += d.node ? std::format("node {}: {}", d.node, d.message) : d.message;
    }
    return out;
}

std::string_view ProceduralResult::asset_of(const ProceduralPoint& p) const noexcept {
    return p.asset < assets.size() ? std::string_view(assets[p.asset]) : std::string_view();
}

std::optional<float> ProceduralResult::attribute(const ProceduralPoint& p, std::string_view name) const noexcept {
    for (std::size_t i = 0; i < attributes.size() && i < kMaxPointAttributes; ++i)
        if (attributes[i] == name) return p.attributes[i];
    return std::nullopt;
}

ProceduralResult evaluate_procedural_graph(const ScriptGraph& graph, const ProceduralContext& context) {
    ProceduralResult out;
    Evaluator(graph, context, out).run();
    if (!out.ok()) out.points.clear();
    return out;
}

std::vector<GraphDiagnostic> validate_procedural_graph(const ScriptGraph& graph) {
    ProceduralResult out;
    const ProceduralContext none;
    Evaluator(graph, none, out).check();
    return std::move(out.diagnostics);
}

ScriptGraph starter_procedural_graph() {
    ScriptGraph g;
    g.domain = GraphDomain::Procedural;
    const std::uint32_t fill = g.add_node("pcg.poisson", 0.0f, 0.0f);
    g.node(fill)->inputs.set("size", vec(40, 0, 40));
    g.node(fill)->inputs.set("radius", Value(3.0));
    const std::uint32_t project = g.add_node("pcg.project", 260.0f, 0.0f);
    const std::uint32_t slope = g.add_node("pcg.filter_slope", 520.0f, 0.0f);
    const std::uint32_t turn = g.add_node("pcg.transform", 780.0f, 0.0f);
    g.node(turn)->inputs.set("scale_min", Value(0.8));
    g.node(turn)->inputs.set("scale_max", Value(1.2));
    const std::uint32_t out = g.add_node(std::string(kProceduralOutputNode), 1040.0f, 0.0f);
    g.connect(fill, "points", project, "points");
    g.connect(project, "points", slope, "points");
    g.connect(slope, "inside", turn, "points");
    g.connect(turn, "points", out, "points");
    return g;
}

float procedural_noise(float x, float z, std::uint32_t seed) noexcept {
    if (!std::isfinite(x) || !std::isfinite(z)) return 0.0f;
    constexpr int kLimit = 1 << 28;
    const int ix = math::floor_to_int(x, -kLimit, kLimit);
    const int iz = math::floor_to_int(z, -kLimit, kLimit);
    const float fx = math::clamp(x - static_cast<float>(ix), 0.0f, 1.0f);
    const float fz = math::clamp(z - static_cast<float>(iz), 0.0f, 1.0f);
    const float ux = fx * fx * (3.0f - 2.0f * fx);
    const float uz = fz * fz * (3.0f - 2.0f * fz);
    const float a = lattice(ix, iz, seed), b = lattice(ix + 1, iz, seed);
    const float c = lattice(ix, iz + 1, seed), d = lattice(ix + 1, iz + 1, seed);
    return math::lerp(math::lerp(a, b, ux), math::lerp(c, d, ux), uz);
}

} // namespace gamut::graph
