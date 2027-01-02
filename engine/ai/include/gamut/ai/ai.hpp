// SPDX-License-Identifier: Apache-2.0
// Gameplay AI: behaviour trees with a per-entity blackboard, and perception (sight and hearing).
//
// A behaviour tree is a JSON document (`.vbt`, see docs/AI.md):
//
//     { "blackboard": { "speed": 3 },
//       "root": { "type": "selector", "children": [
//           { "type": "guard", "key": "target", "op": "set",
//             "child": { "type": "move_to", "key": "target", "acceptance": 1.5 } },
//           { "type": "sequence", "children": [
//               { "type": "random_point", "key": "wander", "radius": 8 },
//               { "type": "move_to", "key": "wander" },
//               { "type": "wait", "seconds": 2, "deviation": 1 } ] } ] } }
//
// Trees are ticked from the root each AI tick. Composites remember their running child (so
// long actions resume) unless `"reactive": true`, in which case earlier children are re-checked
// every tick and pre-empt later ones; guards re-check their condition every tick. A running node
// that is no longer reached is aborted (move_to stops its agent, actions get an abort call).
//
// Perception: entities with a Perception component see Perceptible entities whose team bit is in
// `target_mask` inside the sight cone (range, field of view) with an unobstructed physics ray,
// and hear noises reported through AiSystem::report_noise. Results are written to the
// perceiver's blackboard (`<target_key>`, `<target_key>_position`, `<target_key>_visible`,
// `noise_position`, `heard`) so trees react to them with plain checks.
#pragma once
#include "gamut/ai/query.hpp"
#include "gamut/core/json.hpp"
#include "gamut/core/math.hpp"
#include "gamut/core/result.hpp"
#include "gamut/gameplay/gameplay.hpp"
#include "gamut/scene/scene.hpp"

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <variant>
#include <vector>

namespace gamut::ai {

using scene::Entity;

// ---- blackboard -------------------------------------------------------------------------------

// Nil, bool, number, vector, entity or string.
using Value = std::variant<std::monostate, bool, double, math::Vec3, Entity, std::string>;

// Number/bool/string/[x, y, z] (null for anything else).
[[nodiscard]] Value value_from_json(const json::Value& v);
[[nodiscard]] std::string to_string(const Value& v);
[[nodiscard]] bool truthy(const Value& v) noexcept; // set and not false/0/empty string

// Per-entity key/value memory shared by its behaviour tree, perception, scripts and C++.
class Blackboard {
public:
    void set(std::string_view key, Value value);
    bool erase(std::string_view key);
    [[nodiscard]] const Value* find(std::string_view key) const noexcept;
    [[nodiscard]] bool has(std::string_view key) const noexcept { return find(key) != nullptr; }
    [[nodiscard]] double number(std::string_view key, double fallback = 0) const noexcept;
    [[nodiscard]] bool boolean(std::string_view key, bool fallback = false) const noexcept;
    [[nodiscard]] std::optional<math::Vec3> vec3(std::string_view key) const noexcept;
    [[nodiscard]] Entity entity(std::string_view key) const noexcept;
    // Sorted by key (deterministic iteration for debug views and tests).
    [[nodiscard]] const std::vector<std::pair<std::string, Value>>& entries() const noexcept { return entries_; }
    // Incremented by every change.
    [[nodiscard]] std::uint64_t revision() const noexcept { return revision_; }
    void clear();
    // Change times (ADR-1593): `set` stamps a key with the clock when its value changes. The
    // AiSystem advances the clock by every update's dt; nullopt for a missing key.
    void set_clock(double seconds) noexcept { clock_ = seconds; }
    [[nodiscard]] double clock() const noexcept { return clock_; }
    [[nodiscard]] std::optional<double> changed_at(std::string_view key) const noexcept;

private:
    std::vector<std::pair<std::string, Value>> entries_;
    std::vector<double> changed_; // per entry, parallel to entries_
    std::uint64_t revision_{0};
    double clock_{0};
};

// ---- behaviour trees --------------------------------------------------------------------------

enum class NodeStatus : std::uint8_t { Idle, Running, Success, Failure };
[[nodiscard]] std::string_view status_name(NodeStatus s) noexcept;

enum class NodeType : std::uint8_t {
    // composites
    Sequence, Selector, Parallel,
    // decorators (one child)
    Inverter, Succeeder, Failer, Repeat, Cooldown, Timeout, Guard,
    // leaves
    Wait, Check, Set, Clear, MoveTo, RandomPoint, Action, Succeed, Fail, Log,
    Query, // environment query (ADR-0460): best point stored in `key`, its score in `<key>_score`
    Utility, // composite (ADR-0494): scores children by their considerations, runs the best first
    // ADR-2683: smart objects. ReserveObject reserves the nearest free slot of a SmartObject
    // offering `activity` within `radius` and stores its position in `key` (the object in
    // `<key>_object`, the slot index in `<key>_slot`); ReleaseObject frees the entity's slot.
    ReserveObject, ReleaseObject,
};
[[nodiscard]] std::string_view node_type_name(NodeType t) noexcept;

// ---- utility scoring (ADR-0494) ---------------------------------------------------------------
//
// A `utility` composite scores each child from its considerations and runs the highest-scoring
// child first, falling through to the next best when one fails (a selector ordered by score).
// Each consideration reads one input, normalises it to 0..1 between `min` and `max`, and maps it
// through a response curve. A child's score is `weight` times the product of its considerations,
// with the compensation factor of Dave Mark's Infinite Axis Utility System so children with many
// considerations are not penalised for the count alone. A missing input scores 0 (the child is
// not chosen). Children without considerations score their `weight`.

enum class ConsiderationInput : std::uint8_t {
    Value,    // number or bool on the blackboard (`key`)
    Distance, // metres from the entity to the position or entity stored in `key`
    // ADR-1592: inputs read without a script copying them to the blackboard.
    Attribute, // current value of the entity's gameplay attribute `key` (missing: score 0)
    Tag,       // 1 when the entity has gameplay tag `key` (hierarchical, as has_tag), else 0
    Angle,     // ground-plane degrees (0..180) between the entity's +Z facing and the position or entity in `key`
    TimeSince, // ADR-1593: seconds since blackboard key `key` last changed value (missing: score 0)
};
enum class ResponseCurve : std::uint8_t {
    Linear,   // y = x
    Power,    // y = x^exponent
    Logistic, // y = 1 / (1 + e^(-steepness * (x - midpoint)))
    Step,     // y = 1 when x >= midpoint, else 0
    Points,   // lines through `points` (ADR-1166), or monotone cubic when `smooth` (ADR-1232); flat
              // before the first and after the last
};
inline constexpr std::size_t kMaxCurvePoints = 16;
[[nodiscard]] std::string_view response_curve_name(ResponseCurve c) noexcept;
[[nodiscard]] std::optional<ResponseCurve> response_curve_from_name(std::string_view name) noexcept;
[[nodiscard]] std::string_view consideration_input_name(ConsiderationInput i) noexcept;

struct Consideration {
    std::string key;
    ConsiderationInput input{ConsiderationInput::Value};
    ResponseCurve curve{ResponseCurve::Linear};
    float min{0.0f};
    float max{1.0f};
    float exponent{2.0f};  // Power
    float steepness{10.0f}; // Logistic
    float midpoint{0.5f};  // Logistic and Step, in normalised 0..1 units
    bool invert{false};    // y = 1 - y
    // Points: (x, y) in normalised 0..1 units, sorted by x, 2..kMaxCurvePoints of them (fewer
    // than two respond like Linear). Equal x values make a jump.
    std::vector<std::array<float, 2>> points;
    // Points: join them with a smooth monotone cubic (Steffen 1990) instead of straight lines
    // (ADR-1232). It passes through every point and never overshoots between two of them, so
    // peaks and plateaus stay where they are drawn.
    bool smooth{false};
    friend bool operator==(const Consideration&, const Consideration&) = default;
};

// Sorts `points` by x (stable, so equal x keep their order), clamps them to 0..1, drops non-finite
// ones and keeps at most kMaxCurvePoints.
void tidy_curve_points(std::vector<std::array<float, 2>>& points);
// The points curve at normalised x (0..1), before `invert`; straight lines or, with `smooth`,
// a monotone cubic. Fewer than two points give x.
[[nodiscard]] double curve_points_value(const std::vector<std::array<float, 2>>& points, bool smooth, double x) noexcept;
// Response of one consideration to a raw input (before normalisation), in 0..1.
[[nodiscard]] float consideration_response(const Consideration& c, double input) noexcept;
// weight * product of the responses, each compensated for the number of considerations.
[[nodiscard]] float combine_considerations(const float* responses, std::size_t count, float weight) noexcept;

enum class CompareOp : std::uint8_t { IsSet, NotSet, Equal, NotEqual, Less, LessEqual, Greater, GreaterEqual, True, False };

struct Node {
    NodeType type{NodeType::Succeed};
    std::string name;                    // optional label (debug views)
    std::vector<std::uint32_t> children; // node indices
    std::uint32_t depth{0};
    std::string key;     // Check/Guard/Set/Clear/MoveTo/RandomPoint
    CompareOp op{CompareOp::IsSet};
    Value value;         // Check/Guard compare value, Set value
    float seconds{0};    // Wait duration, Cooldown, Timeout
    float deviation{0};  // Wait: +- random seconds
    std::uint32_t count{0};     // Repeat (0 = forever)
    std::uint32_t threshold{0}; // Parallel: successes needed (0 = all children)
    bool reactive{false};       // Sequence/Selector re-evaluate earlier children every tick
    float acceptance{0.5f};     // MoveTo arrival distance (m)
    float speed{3.5f};          // MoveTo speed for entities without a NavAgent (m/s)
    float radius{8.0f};         // RandomPoint, ReserveObject: search radius around the entity (m; ReserveObject: 0 = any)
    std::string action;         // Action name / Log message
    EnvQuery query;             // Query
    std::string activity;       // ReserveObject: the SmartObject activity to look for (ADR-2683)
    // Utility (ADR-0494). On a utility composite: `momentum` is the bonus (0.1 = +10%) the running
    // child gets when children are re-scored, so near-equal options do not flip every tick, and
    // `seconds` is the time between re-scorings while a child runs (0 = every tick). On any child
    // of a utility composite: `utility_weight` and `considerations` give its score.
    float momentum{0.1f};
    float utility_weight{1.0f};
    std::vector<Consideration> considerations;
};

// How many children a node type takes: composites any number (at least one), decorators exactly
// one, leaves none.
enum class NodeArity : std::uint8_t { Leaf, One, Many };
[[nodiscard]] NodeArity node_arity(NodeType t) noexcept;
[[nodiscard]] std::optional<NodeType> node_type_from_name(std::string_view name) noexcept;
[[nodiscard]] std::string_view compare_op_name(CompareOp op) noexcept; // "set", "==", ...
// Null for nil and entity values (entities cannot be written to a file).
[[nodiscard]] json::Value value_to_json(const Value& v);
// Writes a tree as .vbt JSON that BehaviorTree::from_json reads back to the same nodes. `nodes`
// may be in any order: node 0 is the root and `children` are indices (cycles and shared children
// are an error). Fields left at their defaults are omitted; blackboard defaults are written
// sorted by key.
[[nodiscard]] Result<json::Value> tree_to_json(const std::vector<Node>& nodes, const Blackboard& defaults);

class BehaviorTree {
public:
    static constexpr std::size_t kMaxNodes = 4096;
    [[nodiscard]] static Result<std::shared_ptr<const BehaviorTree>> parse(std::string_view text, std::string name = {});
    [[nodiscard]] static Result<std::shared_ptr<const BehaviorTree>> from_json(const json::Value& doc, std::string name = {});
    [[nodiscard]] const std::vector<Node>& nodes() const noexcept { return nodes_; }
    [[nodiscard]] const Blackboard& defaults() const noexcept { return defaults_; }
    [[nodiscard]] const std::string& name() const noexcept { return name_; }

private:
    std::vector<Node> nodes_; // pre-order; node 0 is the root
    Blackboard defaults_;
    std::string name_;
};

// Passed to registered actions. `aborted` is set on the final call when a running action is
// pre-empted (its return value is then ignored).
struct ActionContext {
    scene::Scene& scene;
    Entity entity;
    Blackboard& blackboard;
    const Node& node;
    float dt{0};
    bool first{false};   // first tick since the node started
    bool aborted{false};
};
using ActionFn = std::function<NodeStatus(ActionContext&)>;

// ---- components -------------------------------------------------------------------------------

// Runs a behaviour tree asset on this entity.
struct BehaviorTreeComponent {
    std::string tree;          // path relative to the assets folder, e.g. "ai/guard.vbt"
    float tick_interval{0.0f}; // seconds between ticks (0 = every frame)
    bool enabled{true};
    friend bool operator==(const BehaviorTreeComponent&, const BehaviorTreeComponent&) = default;
};

struct PerceptionComponent {
    float sight_range{15.0f};
    float fov{120.0f};          // degrees, full cone angle around the entity's +Z axis
    float eye_height{1.6f};     // eye above the entity origin (world up)
    float hearing_range{10.0f}; // 0 = deaf
    float memory{3.0f};         // seconds a lost target (or a noise) is remembered
    std::uint32_t target_mask{0xFFFFFFFFu}; // Perceptible team bits that are noticed
    std::uint32_t occlusion_mask{0xFFFFFFFFu}; // collider layers that block sight
    bool line_of_sight{true};
    std::string target_key{"target"};
    friend bool operator==(const PerceptionComponent&, const PerceptionComponent&) = default;
};

// Something perception can notice.
struct PerceptibleComponent {
    std::uint32_t team{1u};  // bit mask
    float height{1.0f};      // aim point above the origin used for sight rays
    bool enabled{true};
    friend bool operator==(const PerceptibleComponent&, const PerceptibleComponent&) = default;
};

// ADR-2683: a place or thing agents use ("sit", "cover", "workbench"). Each slot is one user's
// spot, a point in the object's local space (none: one slot at the origin). An agent reserves a
// slot before walking to it, so two agents never head for the same chair; a slot frees when its
// user releases it, dies, or holds it longer than `reservation_time`, and is then unavailable
// for `cooldown` seconds.
struct SmartObjectComponent {
    std::string activity{"use"};
    std::vector<math::Vec3> slots;   // local positions (empty: one slot at the origin)
    float cooldown{0.0f};            // seconds a released slot stays unavailable
    float reservation_time{0.0f};    // seconds a reservation lasts (0 = until released)
    bool enabled{true};              // disabling frees every slot
    friend bool operator==(const SmartObjectComponent&, const SmartObjectComponent&) = default;
};
inline constexpr std::size_t kMaxSmartObjectSlots = 64;

// A reserved slot: the object, the slot index and the slot's world position.
struct SmartObjectClaim {
    Entity object;
    std::uint32_t slot{0};
    math::Vec3 position;
};

enum class SlotState : std::uint8_t { Free, Reserved, Cooling, Disabled };
[[nodiscard]] std::string_view slot_state_name(SlotState s) noexcept;

struct SmartObjectSlot {
    math::Vec3 position;     // world space
    SlotState state{SlotState::Free};
    Entity user;             // Reserved: who holds it
    float cooldown_left{0};  // Cooling: seconds until it is free
};

// What a perceiver currently notices (AiSystem::perception).
struct PerceptionState {
    Entity target;             // current target (kept for `memory` seconds after losing sight)
    bool visible{false};
    math::Vec3 last_position;  // last seen position of the target
    float since_seen{0};
    std::vector<Entity> seen;  // every visible perceptible this tick, nearest first
    bool heard{false};
    math::Vec3 noise_position;
    float since_heard{0};
};

struct NodeDebug {
    NodeType type;
    std::string label; // name or type plus key/action
    std::uint32_t depth{0};
    NodeStatus status{NodeStatus::Idle}; // last result (Running for the active path)
    bool active{false};          // reached on the last tick
    float score{-1.0f};          // last utility score when the node is a utility child, else -1
};

struct TreeDebug {
    std::string tree;  // asset path
    std::string error; // load/parse error, if any
    std::vector<NodeDebug> nodes;
    std::uint64_t ticks{0};
    std::uint32_t completions{0}; // root finished (the tree restarts on the next tick)
    NodeStatus last_root{NodeStatus::Idle};
};

struct DebugLine {
    math::Vec3 a, b;
    math::Color color;
};

struct AiStats {
    std::uint32_t trees{0};
    std::uint32_t perceivers{0};
    std::uint64_t ticks{0};
    std::uint32_t load_errors{0};
    std::uint32_t lod_skipped{0}; // trees not due this frame under simulation LOD (ADR-0165)
    std::uint32_t reservations{0}; // smart-object slots held after the last update (ADR-2683)
};

// Reads tree text by asset path (e.g. from the project's assets folder or a package mount).
using TreeLoader = std::function<Result<std::string>(std::string_view path)>;
// Reads sanitized relative paths under `assets_root` (mounted packs included).
[[nodiscard]] TreeLoader directory_loader(std::filesystem::path assets_root);

class AiSystem {
public:
    explicit AiSystem(TreeLoader loader = {});
    ~AiSystem();
    AiSystem(const AiSystem&) = delete;
    AiSystem& operator=(const AiSystem&) = delete;

    // Named leaf behaviour for `{ "type": "action", "action": name }`.
    void register_action(std::string name, ActionFn fn);
    [[nodiscard]] bool has_action(std::string_view name) const noexcept;
    // Runs action leaves whose name has no registered function (the script host installs one so
    // Luau methods on the entity's script act as tasks). Returning Idle means "not handled": the
    // leaf fails and an unknown-action warning is logged once. Also called with
    // ActionContext::aborted when such a running leaf is interrupted.
    void set_fallback_action(ActionFn fn);
    [[nodiscard]] bool has_fallback_action() const noexcept;
    // Uses `tree` for the entity instead of loading BehaviorTreeComponent::tree (nullptr: back
    // to the asset). Restarts the tree.
    void set_tree(scene::Scene& scene, Entity e, std::shared_ptr<const BehaviorTree> tree);
    // Drops cached trees so changed files load again (all when `path` is empty).
    void reload(std::string_view path = {});

    // The entity's blackboard (created on demand and owned by the system, so references stay
    // valid while components are added; nullptr for dead entities).
    Blackboard* blackboard(scene::Scene& scene, Entity e);
    [[nodiscard]] const PerceptionState* perception(scene::Scene& scene, Entity e) const;
    // A sound at `position` heard by perceivers within their hearing range of it (plus `loudness`
    // metres). `source` is ignored by its own perception.
    void report_noise(math::Vec3 position, float loudness = 0.0f, Entity source = {});
    // Runs an environment query for `e` now (ADR-0460), as the `query` node does. Keys are looked
    // up in `extra` first, then in the entity's blackboard.
    QueryResult query(scene::Scene& scene, Entity e, const EnvQuery& q,
                      std::function<std::optional<math::Vec3>(std::string_view)> extra = {});

    // Perception, then behaviour trees.
    void update(scene::Scene& scene, float dt);
    // The two halves of update (ADR-2618). update_perception touches no component (it reads
    // Transforms, Perception, Perceptible and physics rays and writes its own state), so the
    // "ai.perceive" system runs it in a parallel batch; update_trees runs the behaviour trees,
    // after perceiving first if update_perception did not run since the last update_trees.
    void update_perception(scene::Scene& scene, float dt);
    void update_trees(scene::Scene& scene, float dt);

    // ---- smart objects (ADR-2683) ----
    // Reserves the free slot nearest to `user` among enabled SmartObjects offering `activity`
    // within `radius` metres of it (0 = any distance). A user holds one slot at a time: a user
    // that already holds a slot of this activity keeps it (and gets it back), and one holding
    // another activity's slot gives it up for the new one. nullopt when none is free.
    std::optional<SmartObjectClaim> reserve_smart_object(scene::Scene& scene, Entity user, std::string_view activity,
                                                         float radius = 0.0f);
    // Reserves slot `slot` of `object`; false when it is held by someone else, cooling down,
    // disabled or out of range.
    bool reserve_smart_object_slot(scene::Scene& scene, Entity user, Entity object, std::uint32_t slot);
    // Frees the user's slot (its cooldown starts). False when it held none.
    bool release_smart_object(scene::Scene& scene, Entity user);
    // The slot `user` holds, with its current world position.
    [[nodiscard]] std::optional<SmartObjectClaim> smart_object_reservation(scene::Scene& scene, Entity user) const;
    // Every slot of `object` (empty when it has no SmartObject component).
    [[nodiscard]] std::vector<SmartObjectSlot> smart_object_slots(scene::Scene& scene, Entity object) const;

    [[nodiscard]] std::optional<TreeDebug> debug(scene::Scene& scene, Entity e) const;
    // Sight cones and lines to targets; smart-object slots (green free, red reserved with a line
    // to the user, grey cooling or disabled).
    void debug_lines(scene::Scene& scene, std::vector<DebugLine>& out) const;
    [[nodiscard]] const AiStats& stats() const noexcept { return stats_; }

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    AiStats stats_;
};

// Registers "BehaviorTree", "Perception", "Perceptible" and "SmartObject" (inspector category
// "AI"). Idempotent.
void register_components();
// The AI system bound to a scene (used by scripts); nullptr when none.
[[nodiscard]] AiSystem* ai_of(scene::Scene& scene);
void bind(scene::Scene& scene, AiSystem* ai);
// Binds the system in Phase::PreUpdate and installs "ai.perceive" (parallel, ADR-2618) and
// "ai.update" (the trees) in Phase::Update. Add it after navigation, and after animation so
// perception joins the animation pose batch.
void add_ai_systems(gameplay::Simulation& sim, AiSystem& ai);

} // namespace gamut::ai
