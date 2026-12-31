// SPDX-License-Identifier: Apache-2.0
// Traffic (ADR-0167): a road network of intersections and two-way roads, the lane graph
// generated from it (driving lanes along each road, curved connector lanes through each
// intersection, split-phase traffic signals) and lane-following agents that drive it with the
// Intelligent Driver Model (Treiber, Hennecke & Helbing 2000): they keep a safe gap to the vehicle
// ahead, stop at red and amber lights, give way when two lanes merge, and pick a turn at every
// intersection from a deterministic per-agent sequence. On roads with several lanes each way they
// overtake with MOBIL lane changes (Kesting, Treiber & Helbing 2007, ADR-0289): a car moves to a
// neighbouring lane when that is safe for the car it cuts in front of and gains enough
// acceleration, counting the cars it affects, and drifts back towards the kerb lane when the
// road ahead is clear. Agents are kinematic (they write their
// Transform; no physics bodies), so thousands can drive a city; a player car uses the physics
// vehicle (ADR-0166) instead. Agents follow simulation LOD (ADR-0165): far agents update less
// often with the summed delta, sub-stepped so the model stays stable.
//
// Conventions: Y is up, roads lie on their nodes' heights; traffic drives on the right unless
// `left_hand` is set; an agent's local +Z points along its lane (the vehicle forward axis).
//
// The road network file (`.vroads`) is JSON:
//
//     {"format": "gamut.roads", "version": 1,
//      "nodes": [{"position": [x, y, z]}, ...],
//      "roads": [{"a": 0, "b": 1, "lanes": 1, "lanes_back": 1, "lane_width": 3.5, "speed_limit": 13.9,
//                 "shape": [[x, y, z], ...], "arrows": ["sr", "s", "lu"], "arrows_back": [...]}, ...]}
//
// `arrows` and `arrows_back` (optional, ADR-1605) are lane arrows: one string per lane of that
// direction, kerb lane first, of the letters l (left), s (straight), r (right) and u (U-turn).
//
// `shape` (optional, ADR-0304) lists points the road passes through between its nodes; the road
// follows a smooth centripetal Catmull-Rom curve through node a, the shape points and node b, and
// cars slow for its bends.
#pragma once
#include "gamut/core/json.hpp"
#include "gamut/core/math.hpp"
#include "gamut/core/result.hpp"
#include "gamut/gameplay/gameplay.hpp"
#include "gamut/scene/scene.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace gamut::traffic {

using scene::Entity;

inline constexpr std::uint32_t kNone = 0xffffffffu;

// ---- road network --------------------------------------------------------------------------

struct RoadNode {
    math::Vec3 position;
};

// validate() bounds (ADR-1942). The inspector offers lane widths up to 10 m and limits up to
// 60 m/s; files may go up to 100 m/s (360 km/h) for fast motorways.
inline constexpr float kMaxLaneWidth = 10.0f;   // m
inline constexpr float kMaxSpeedLimit = 100.0f; // m/s

// A road from node `a` to node `b`. `lanes` drive from a to b, `lanes_back` from b to a (0 makes
// it one-way). Speeds are m/s (13.9 = 50 km/h).
struct Road {
    std::uint32_t a{0}, b{0};
    std::uint32_t lanes{1};
    std::uint32_t lanes_back{1};
    float lane_width{3.5f};
    float speed_limit{13.9f};
    // Curved roads (ADR-0304): points the centre line passes through between a and b, in order.
    // Empty = straight.
    std::vector<math::Vec3> shape;
    // Lane arrows (ADR-1605): per lane of each direction (kerb lane first), the TurnArrow bits
    // the lane may take at the junction it arrives at (`arrows` at node b, `arrows_back` at a).
    // Empty = the turn-lane rule of LaneGraphSettings::turn_lanes. Only junctions of 3+ roads
    // read them; a `u` there adds a U-turn connector.
    std::vector<std::uint8_t> arrows, arrows_back;
};

// Lane arrow bits (ADR-1605). Left and right are as the driver sees them, in either hand.
enum TurnArrow : std::uint8_t { kArrowLeft = 1, kArrowStraight = 2, kArrowRight = 4, kArrowUTurn = 8 };
// "lsr" -> bits; 0 for an empty string or a letter other than l, s, r, u (any case).
[[nodiscard]] std::uint8_t parse_turn_arrows(std::string_view letters) noexcept;
// Bits -> letters in the order l, s, r, u.
[[nodiscard]] std::string format_turn_arrows(std::uint8_t arrows);

struct RoadNetwork {
    std::vector<RoadNode> nodes;
    std::vector<Road> roads;
    std::uint32_t add_node(math::Vec3 p) {
        nodes.push_back({p});
        return static_cast<std::uint32_t>(nodes.size() - 1);
    }
    std::uint32_t add_road(const Road& r) {
        roads.push_back(r);
        return static_cast<std::uint32_t>(roads.size() - 1);
    }
};

// The smooth centre line of `road` from node a to node b, sampled about every `spacing` metres
// (just the two nodes for a straight road). Empty when the road's nodes are missing.
[[nodiscard]] std::vector<math::Vec3> road_centerline(const RoadNetwork& net, const Road& road, float spacing = 2.0f);

// A grid of `columns` x `rows` intersections `block` metres apart, centred on `origin`, joined by
// two-way roads with `lanes` lanes each way. The simplest city layout and a test fixture.
[[nodiscard]] RoadNetwork grid_network(std::uint32_t columns, std::uint32_t rows, float block, std::uint32_t lanes = 1,
                                       math::Vec3 origin = {}, float speed_limit = 13.9f);

[[nodiscard]] Result<RoadNetwork> parse_road_network(const json::Value& doc);
[[nodiscard]] Result<RoadNetwork> parse_road_network(std::string_view text);
[[nodiscard]] json::Value road_network_to_json(const RoadNetwork& net);
// Problems that make a network unusable (bad node indices, zero-length roads, no lanes...).
[[nodiscard]] std::vector<std::string> validate(const RoadNetwork& net);

// ---- lane graph ----------------------------------------------------------------------------

struct LaneGraphSettings {
    bool left_hand{false};          // drive on the left (UK, Japan, India...)
    float intersection_radius{0};   // m cleared around nodes with 3+ roads; 0 = from the widest road
    float connector_spacing{1.0f};  // m between points on curved connector lanes
    float curve_spacing{2.0f};      // m between points on curved roads (ADR-0304)
    bool u_turns_at_dead_ends{true};
    // Turn lanes (ADR-1452): at intersections with 3+ roads, an approach with 2+ lanes turns
    // towards the kerb only from its kerb lane and away from it (and U-turns) only from its
    // innermost lane; every lane may go straight. Routed cars change lanes ahead of the junction
    // to reach the lane their route needs. Off = every lane may turn every way (before ADR-1452).
    // Roads with lane arrows (ADR-1605) follow their arrows either way.
    bool turn_lanes{true};
    // Protected turns (ADR-1703): at signalled intersections, approaches whose roads are roughly
    // opposite (more than about 135 degrees apart) and that both arrive with two or more lanes
    // are paired. Each pair first gets a protected
    // phase of `turn_green` for the turns across oncoming traffic (left in right-hand traffic)
    // and U-turns of both, then a phase of `green` in which both go straight and turn towards the
    // kerb. Approaches without a partner keep a phase of their own for every movement. No two
    // conflicting movements are ever green together, and opposite through traffic shares its
    // green, so a four-way junction gives straight traffic half the cycle instead of a quarter.
    // A pair without turns across traffic skips its turn phase. Off = split phase (each approach
    // in turn, everything it can do), as before ADR-1703; junctions with no opposite pair stay
    // split phase either way.
    bool protected_turns{false};
    float turn_green{6.0f};
    // Permissive turns (ADR-1704): opposite approaches not paired for protected turns (any lane
    // count) share one phase for everything; cars turning across traffic or U-turning yield to
    // the oncoming cars, waiting inside the junction for a gap, and finish their turn when the
    // oncoming traffic stops for red. A two-phase plan at a plain four-way junction. With both
    // settings on, approaches of two or more lanes get protected turns and the others
    // permissive. At these junctions no car drives into a crossing another car is in.
    bool permissive_turns{false};
    // Signal timing for intersections with 3+ roads, seconds per approach.
    float green{12.0f};
    float amber{3.0f};
    float all_red{1.0f};
    // Actuated signals (ADR-1706): instead of a fixed cycle, each signal serves the phases cars
    // are waiting for. A car within 40 m of a stop line calls its phase. A green lasts at least
    // `min_green`, is extended while cars keep arriving (it ends once no car has been in the
    // detection zone for `passage` seconds) and, while another phase is called, ends at the latest
    // `green` (or `turn_green`) seconds after that call. Uncalled phases are skipped, and with no
    // calls elsewhere the green rests where it is. Off = fixed-time cycles, as before ADR-1706.
    bool actuated{false};
    float min_green{5.0f};
    float passage{2.5f};
    bool stagger_signals{true};     // offset each intersection's cycle (deterministic) so they are not in lockstep
};

struct Lane {
    std::vector<math::Vec3> points;  // polyline in driving direction
    std::vector<float> distance;     // cumulative distance at each point
    float length{0};
    float speed_limit{13.9f};
    float width{3.5f};               // m (the road's lane width; connectors take their entry lane's)
    std::vector<std::uint32_t> next; // lanes reachable from the end
    std::vector<std::uint32_t> prev;
    std::uint32_t road{kNone};       // driving lanes: the road; connectors: kNone
    std::uint32_t node{kNone};       // connectors: the intersection; driving lanes: the node they end at
    std::uint32_t index{0};          // driving lanes: 0 = kerb side lane
    std::uint32_t signal{kNone};     // connectors at signalled intersections: index into LaneGraph::signals
    std::uint32_t phase{0};          // which signal phase lets this connector go
    // Driving lanes: the neighbouring lanes on the same road and direction (kNone at the edges),
    // towards the centre line (index + 1) and towards the kerb (index - 1). Neighbours share
    // their length, so a distance on one is the same place on the other.
    std::uint32_t inner{kNone};
    std::uint32_t outer{kNone};
    bool connector{false};
    // Connectors at junctions with permissive turns (ADR-1704): a turn that yields to the
    // oncoming traffic green with it, and where this connector crosses other connectors of the
    // junction (distance along this one, distance along the other).
    bool yield{false};
    struct Conflict {
        std::uint32_t lane{kNone};
        float at{0}, other_at{0};
    };
    std::vector<Conflict> conflicts;
    // Curved driving lanes (ADR-0304): places where a bend caps the speed, as (distance along
    // the lane, m/s at 3 m/s^2 lateral) in increasing distance. Cars brake to reach each one,
    // scaled by their own TrafficAgent::lateral_accel (ADR-1606), so bends up to twice
    // `speed_limit` are listed for cautious drivers; a car never exceeds `speed_limit`.
    // Neighbouring lanes measure distance along the shared road centre line, so on a bend the
    // inner lane is a little shorter in metres and the outer a little longer than `length`;
    // cars move by LaneGraph::stretch_at so their speeds are true (ADR-1613).
    std::vector<std::pair<float, float>> bends;
    // Connectors (ADR-1606): the turn's curvature speed at 3 m/s^2 lateral, before the road
    // limits and the 2 m/s floor that `speed_limit` includes; infinity for straight ones.
    float curve_speed{std::numeric_limits<float>::infinity()};
};

// A fixed-time controller: each phase gets green, then amber, then all-red, in turn. Split phase
// (the default) has one phase per approach road; protected-turn plans (ADR-1703) have a phase
// per opposite pair for its turns across traffic and one for its straight and kerbward turns.
struct Signal {
    std::uint32_t node{0};
    std::uint32_t phases{1};
    float offset{0};                 // seconds into the cycle at time 0
    float green{12}, amber{3}, all_red{1};
    // Protected-turn plans (ADR-1703): per phase, 1 when it is a protected turn phase, whose green
    // lasts `turn_green` instead of `green`. Empty = split phase (every phase lasts `green`).
    std::vector<std::uint8_t> turn_phase;
    float turn_green{6};
    bool permissive{false}; // some turns yield to oncoming traffic in a shared phase (ADR-1704)
    // Actuated (ADR-1706): the light follows a SignalState stepped from car calls; `green` and
    // `turn_green` become the most a phase keeps its green while another phase is called.
    bool actuated{false};
    float min_green{5.0f};
    float passage{2.5f};
    [[nodiscard]] bool protected_turns() const noexcept { return !turn_phase.empty(); }
    // Green seconds of phase `p`.
    [[nodiscard]] float phase_green(std::uint32_t p) const noexcept {
        return p < turn_phase.size() && turn_phase[p] ? turn_green : green;
    }
    // Seconds from the start of the cycle to the start of phase `p`'s green.
    [[nodiscard]] float phase_start(std::uint32_t p) const noexcept {
        float t = 0;
        for (std::uint32_t i = 0; i < p && i < phases; ++i) t += phase_green(i) + amber + all_red;
        return t;
    }
    [[nodiscard]] float cycle() const noexcept { return phase_start(phases); }
};

enum class Light : std::uint8_t { Green, Amber, Red };

// Run-time state of an actuated signal (ADR-1706), kept by the scene's TrafficWorld (one per
// LaneGraph::signals entry). `stage` is the light of `phase`; every other phase is red (Red here
// is the all-red clearance after amber).
struct SignalState {
    std::uint32_t phase{0};
    Light stage{Light::Green};
    float elapsed{0}; // s in the current stage
    float gap{0};     // s since a car was last in the green phase's detection zone
    float called{0};  // s since another phase was first called during this green
    std::uint32_t calls{0}; // bit per phase (first 32): a car is waiting or arriving
};

// Metres before a stop line in which a car calls its phase at an actuated signal (ADR-1706).
inline constexpr float kSignalDetect = 40.0f;

// Red waits one phase of an actuated signal has given its cars (ADR-1708), for routing. A wait
// runs from the first call during red to the phase's green, less `lead`, the time the calling
// car takes to reach the stop line. Totals fade with a 300 s time constant, so they follow the
// traffic of the last few minutes.
struct PhaseWaits {
    float lead{0};      // s to drive the detection zone at the phase's speed limit
    float open{0};      // s since the call that started the wait running now (0 = none)
    float squares{0};   // sum of finished waits squared, s^2
    float sum{0};       // sum of finished waits, s
    float count{0};     // finished waits
    float uncalled{0};  // s red with no call (an arrival there starts a wait)
    float total{0};     // s observed
};
inline constexpr float kSignalWaitMemory = 300.0f;
// Expected red wait of a car reaching `w`'s phase at a random moment, or a negative value when
// no wait has finished yet: (sum of squares / 2 + uncalled time x mean wait) / time observed.
[[nodiscard]] float observed_red_wait(const PhaseWaits& w);


struct LaneGraph {
    std::vector<Lane> lanes;
    std::vector<Signal> signals;
    LaneGraphSettings settings;

    // Position (and unit tangent when `tangent` is set) at distance `s` along `lane`, clamped.
    [[nodiscard]] math::Vec3 point_at(std::uint32_t lane, float s, math::Vec3* tangent = nullptr) const;
    // Metres of lane per unit of `distance` at `s` (ADR-1613): 1 on straight lanes and connectors;
    // on curved roads, where every lane measures the shared centre line, above 1 on the outside
    // of a bend and below 1 on the inside. Cars divide their travel by it, so their speed is
    // their speed over the ground on every lane.
    [[nodiscard]] float stretch_at(std::uint32_t lane, float s) const;
    // State of the light for connector `lane` at simulation time `t`; connectors without a
    // signal and driving lanes are always Green. Actuated signals (ADR-1706) read `state` (the
    // scene's TrafficWorld::signal_state); without it they run their fixed-time cycle.
    [[nodiscard]] Light light(std::uint32_t lane, double t, const std::vector<SignalState>* state = nullptr) const;
    [[nodiscard]] float total_length() const;
    // Lanes ending within `radius` of `p`, nearest first (for spawning and debugging).
    [[nodiscard]] std::uint32_t nearest_lane(math::Vec3 p, float* s_out = nullptr) const;
};

[[nodiscard]] LaneGraph build_lane_graph(const RoadNetwork& net, const LaneGraphSettings& settings = {});

// Advances actuated signals by `dt` seconds given the phases cars call (`calls[i]` for signal i,
// bit per phase). A phase set in `holds[i]` (pedestrians are on its crossing) is not started: a
// green does not end for it, and the all-red waits while only held phases are called.
// Fixed-time signals are untouched. `state` is resized to the signal count.
void step_signals(const LaneGraph& graph, std::vector<SignalState>& state, const std::vector<std::uint32_t>& calls, float dt,
                  const std::vector<std::uint32_t>* holds = nullptr);

// Line segments for overlays: every lane (connectors included) as a polyline, as pairs of points.
[[nodiscard]] std::vector<math::Vec3> lane_graph_lines(const LaneGraph& graph);

// A coloured line of the Studio traffic overlay (ADR-1437).
struct OverlayLine {
    math::Vec3 a, b;
    math::Color color;
};
// Overlay lines for `graph`, transformed by `to_world` and lifted 0.1 m so they read over the
// road: driving lanes in blue with an arrowhead at their end (the driving direction), connectors
// through intersections in grey or, when `time` >= 0, in the colour of their light at that
// traffic time (green, amber, red), and a small post at every signalled intersection.
// Actuated signals read `state` (ADR-1706), as LaneGraph::light does.
[[nodiscard]] std::vector<OverlayLine> lane_overlay_lines(const LaneGraph& graph, const math::Mat4& to_world,
                                                          double time = -1.0, const std::vector<SignalState>* state = nullptr);
// The traffic clock of `scene` (seconds of simulated traffic), or -1 without traffic.
[[nodiscard]] double traffic_time(scene::Scene& scene);

// ---- agents --------------------------------------------------------------------------------

// A lane-following vehicle. Authored fields shape its driving; the runtime fields (lane,
// distance, speed, next) are written by the traffic system and serialized so saves resume.
struct TrafficAgentComponent {
    float max_speed{15.0f};       // m/s desired speed on an open road (also capped by the lane limit)
    float acceleration{1.5f};     // m/s^2 comfortable acceleration (IDM a)
    float deceleration{3.0f};     // m/s^2 comfortable braking (IDM b)
    float time_headway{1.4f};     // s gap kept to the vehicle ahead (IDM T)
    float min_gap{2.0f};          // m bumper-to-bumper gap when stopped (IDM s0)
    float length{4.5f};           // m
    std::uint32_t seed{0};        // turn choices; 0 = from the entity index
    bool enabled{true};
    bool change_lanes{true};      // overtake on roads with more than one lane each way
    float politeness{0.3f};       // MOBIL p: 0 = selfish, 1 = weighs other cars' braking like its own
    // Lateral acceleration it accepts on bends and turns (ADR-1606), m/s^2, 0.5 to 20: curve
    // speeds scale with sqrt(lateral_accel / 3), so a bus (2) slows more than a sports car (6).
    float lateral_accel{3.0f};
    // Gap acceptance at permissive junctions (ADR-1709): seconds a turn across traffic wants
    // between clearing the crossing and the oncoming car reaching it, 0.2 to 6. Cars
    // spawn_traffic places get 1 to 2.5 s from their seed. Held there, a driver accepts less:
    // the margin falls linearly to 40% over 30 s of waiting.
    float gap_acceptance{1.5f};
    // Routing (ADR-0291): with `route` on, the car takes the shortest way along the lanes to the
    // road point nearest `destination` (graph space), stops there and emits `traffic_arrived`
    // {lane, distance} to itself once. Turning `route` off (or changing `destination`) drives on.
    bool route{false};
    math::Vec3 destination{};
    // Congestion-aware routing (ADR-0303): choose the quickest way by estimated travel time
    // (speed limits, expected red-light waits and the traffic currently on each lane) instead of
    // the shortest driving distance. The choice is made each time the car enters a lane.
    bool avoid_traffic{true};
    // Kerb parking (ADR-1439): on arrival the car pulls over this far sideways from the kerb
    // lane's centre (plus a lane width per lane further in) over 2.5 s, then stops taking part
    // in traffic, so cars behind drive past. 0 = stop in the lane, holding up the cars behind.
    // A car that pulls over never parks in a junction or within 12 m of a signalled stop line:
    // its stop moves just past or just before (ADR-1607).
    float park_offset{1.75f};
    // Runtime
    std::uint32_t lane{kNone};
    float distance{0};            // m along the lane (front bumper)
    float speed{0};               // m/s
    std::uint32_t next{kNone};    // lane chosen after this one
    // Seconds held at a permissive junction (ADR-1704) by a crossing, a full exit or oncoming
    // traffic; not saved (a resumed car starts patient again).
    float crossing_wait{0};
    std::uint32_t turns{0};       // lanes driven (advances the turn sequence)
    std::uint32_t change_from{kNone}; // lane being left during a lane change
    float change_progress{1.0f};  // 0..1 sideways progress of the change; 1 = settled in `lane`
    bool arrived{false};          // reached `destination` (routing)
    float parked{0};              // 0..1 progress of pulling over to the kerb after arriving (ADR-1439)
    // Routing runtime (not saved: re-resolved from `destination` after a load).
    std::uint32_t goal_lane{kNone};
    float goal_distance{0};
    math::Vec3 goal_for{};
    friend bool operator==(const TrafficAgentComponent&, const TrafficAgentComponent&) = default;
};

struct TrafficStats {
    std::uint32_t agents{0};
    std::uint32_t updated{0};          // agents simulated this frame (simulation LOD)
    std::uint32_t stopped{0};          // speed < 0.5 m/s
    std::uint32_t waiting_at_light{0}; // stopped by a red or amber light
    std::uint32_t lane_changes{0};     // lane transitions this frame (driving onto the next lane)
    std::uint32_t overtakes{0};        // sideways lane changes started this frame (ADR-0289)
    std::uint32_t obstacles{0};        // TrafficObstacle entities considered this frame (ADR-0290)
    std::uint32_t held_by_obstacle{0}; // agents whose nearest leader is an obstacle
    std::uint32_t routed{0};           // agents driving to a destination
    std::uint32_t arrivals{0};         // agents that reached their destination this frame
    std::uint32_t parked{0};           // arrived agents parked at the kerb, out of traffic (ADR-1439)
    std::uint32_t congested_lanes{0};  // lanes whose estimated delay is over max(5 s, half their free time) (ADR-0303)
    float mean_speed{0};               // m/s over agents
    double update_ms{0};
};

// Something traffic brakes for (ADR-0290): the player's car, a pedestrian, a roadblock. Agents
// whose path ahead (their lane and the lanes after it) passes within `radius` plus 1 m (half a
// car's width) of the entity treat it as a vehicle ahead at its position, moving at its speed along
// the lane, so they slow down, queue behind it and stop rather than drive through it.
struct TrafficObstacleComponent {
    float radius{1.5f}; // m around the entity's world position
    bool enabled{true};
    // Runtime (not saved): last position in graph space, for the speed estimate.
    math::Vec3 last{};
    bool seen{false};
};

// Scene resource holding the active graph and the simulation clock for signals.
struct TrafficWorld {
    std::shared_ptr<const LaneGraph> graph;
    Entity frame;      // entity whose local space the graph is in (null = world space)
    // Routing cache: for a goal lane, each lane's driving distance from its start to the start
    // of the goal lane or a lane beside it (infinity = no way there). Cleared with the graph.
    std::unordered_map<std::uint32_t, std::vector<float>> routes;
    // Congestion-aware routing (ADR-0303). Per lane: free-flow seconds (length over the speed
    // limit, plus the expected red-light wait on signalled connectors, ADR-1708 for actuated ones), the smoothed delay
    // observed from the agents on it, and when an agent last drove off its end. `fastest` holds
    // travel-time tables per goal lane like `routes`; it is rebuilt when the delays are refreshed
    // (every `kCongestionRefresh` seconds of traffic time).
    std::vector<float> free_time;
    std::vector<float> delay;
    std::vector<double> last_exit;
    double congestion_at{-1e9};
    std::unordered_map<std::uint32_t, std::vector<float>> fastest;
    // Route reservations (ADR-1438): traffic-avoiding cars that chose each lane since the last
    // refresh. Each counts the saturation headway (2 s) for the cars choosing after it, so a
    // crowd routing at once spreads over equal ways instead of all taking the same one.
    std::vector<std::uint32_t> committed;
    double time{0};
    std::vector<SignalState> signal_state; // actuated signals (ADR-1706), one per graph signal
    // Per signal, phases that may not start their green (bit per phase): pedestrians are out on
    // a crossing those cars drive over. The procedural city writes it every step (ADR-1706).
    std::vector<std::uint32_t> signal_holds;
    // Per actuated signal, per phase (first 32): the waits its cars got (ADR-1708). Routing
    // prices an actuated connector by them once a wait has finished, instead of the fixed cycle.
    std::vector<std::vector<PhaseWaits>> signal_waits;
    // Per lane: the red-wait share of `free_time` (refreshed for actuated signals).
    std::vector<float> red_wait;
    TrafficStats stats;
    // ADR-1614: moving physics bodies (Dynamic or Kinematic RigidBody, not triggers, not part of a
    // traffic car) are obstacles too, as if they had a TrafficObstacle sized from their collider.
    bool brake_for_bodies{false};
    std::unordered_map<Entity, math::Vec3, ecs::EntityHash> body_last; // runtime: for the speed estimate
};

// Seconds car `c` wants between clearing a permissive crossing and the oncoming car reaching it
// (ADR-1709): its gap_acceptance (clamped to 0.2..6), falling linearly with its crossing_wait to
// 40% at 30 s held.
[[nodiscard]] float traffic_gap_margin(const TrafficAgentComponent& c);

void register_components();

// Makes `graph` the scene's traffic network (replacing any previous one) and resets the clock.
// `frame` is the entity whose local space the graph is in (its agents' parent); null = world.
void set_traffic_graph(scene::Scene& scene, std::shared_ptr<const LaneGraph> graph, Entity frame = {});
// The scene's graph, or null. Valid until the graph is replaced: set_traffic_graph and
// set_signal_timing (which swaps in a retimed copy) invalidate it.
[[nodiscard]] const LaneGraph* traffic_graph(const scene::Scene& scene);
[[nodiscard]] const TrafficStats* traffic_stats(const scene::Scene& scene);

// Places `count` agents on the graph's driving lanes, spaced evenly by length (deterministic for
// a seed), as children of `parent` (or roots). Each gets a Transform and a TrafficAgentComponent;
// add a MeshRenderer or prefab yourself. Returns the entities created.
std::vector<Entity> spawn_traffic(scene::Scene& scene, std::uint32_t count, std::uint32_t seed = 1, Entity parent = {});

// The lane the car on `lane` should take next to reach `goal_lane` (or a lane beside it) by the
// shortest driving distance; kNone when the goal cannot be reached from there (ADR-0291).
[[nodiscard]] std::uint32_t route_next(scene::Scene& scene, std::uint32_t lane, std::uint32_t goal_lane);

// Seconds between refreshes of the per-lane congestion estimate (ADR-0303).
inline constexpr float kCongestionRefresh = 2.0f;

// The routing choice with travel time as the cost (ADR-0303): the lane to take after `lane` for
// the quickest way to `goal_lane` given the current congestion estimate; kNone when unreachable.
[[nodiscard]] std::uint32_t route_next_fastest(scene::Scene& scene, std::uint32_t lane, std::uint32_t goal_lane);
// Estimated seconds from the start of `lane` to the start of `goal_lane` (or a lane beside it) on
// the quickest way; infinity when unreachable or there is no graph.
[[nodiscard]] float route_time(scene::Scene& scene, std::uint32_t lane, std::uint32_t goal_lane);
// Current estimate of the seconds a car needs to drive `lane` end to end (free-flow time plus
// observed delay); infinity for an invalid lane.
[[nodiscard]] float lane_travel_time(scene::Scene& scene, std::uint32_t lane);

// Retimes the signal at intersection `node` (kNone = every signal) to `green`, `amber` and
// `all_red` seconds per approach while traffic runs (ADR-1436), and protected-turn phases to
// `turn_green` (ADR-1703; signals without them keep it for later). The clock, the agents, their
// routes and the observed congestion are kept; the expected red-light waits that routing uses
// are recomputed. Values are clamped (green and turn green 1-600 s, amber and all-red 0-60 s;
// NaN keeps the signal's current value). The light shown may jump to another phase at once, as
// the cycle length changes. Returns how many signals changed (0 without a graph or such a signal).
std::uint32_t set_signal_timing(scene::Scene& scene, std::uint32_t node, float green, float amber, float all_red,
                                float turn_green = std::numeric_limits<float>::quiet_NaN());

// Advances every agent by `dt` and writes their Transforms (what the "traffic.update" system runs).
void update_traffic(scene::Scene& scene, float dt);

// ---- authored networks -----------------------------------------------------------------------

// Put on an entity to give a scene traffic without code. On the first update the network is
// loaded from `network` (a .vroads asset, relative to the assets folder) or, when that is empty,
// generated as a `columns` x `rows` grid; the lane graph is built and `vehicles` agents are
// spawned as children of this entity. When the entity has a child, the first child is the vehicle
// template: each agent gets a copy of it (meshes, scripts...) as a child, and the template is
// hidden (its meshes are made invisible). The template's local transform is kept as each copy's
// offset from its car, so author it at the origin. The graph is in this entity's local space.
struct TrafficNetworkComponent {
    std::string network;          // .vroads asset; empty = TrafficRoad splines below it, else a grid
    std::uint32_t columns{4}, rows{4};
    float block{80.0f};           // m between grid intersections
    std::uint32_t lanes{1};       // grid lanes each way
    float speed_limit{13.9f};     // grid roads, m/s
    std::uint32_t vehicles{40};
    std::uint32_t seed{1};
    bool left_hand{false};
    float green{12.0f};           // seconds of green per approach
    bool turn_lanes{true};        // LaneGraphSettings::turn_lanes (ADR-1452)
    bool protected_turns{false};  // LaneGraphSettings::protected_turns (ADR-1703)
    float turn_green{6.0f};       // seconds of protected turn green (ADR-1703)
    bool permissive_turns{false}; // LaneGraphSettings::permissive_turns (ADR-1704)
    bool actuated{false};         // LaneGraphSettings::actuated (ADR-1706)
    bool brake_for_bodies{false}; // TrafficWorld::brake_for_bodies (ADR-1614)
    bool built{false};            // runtime: set once the network is active
};

// A road drawn as a spline (ADR-1710): put it on an entity with a Spline component below a
// TrafficNetwork whose `network` is empty, and the network is built from these roads instead of
// a grid. The road runs through the spline's points (a closed spline is a loop); road ends that
// meet within `kRoadSnap` metres share a junction, and so does a road end on another road's
// point, or two roads' points that meet. Serialized as "TrafficRoad".
struct TrafficRoadComponent {
    std::uint32_t lanes{1};      // lanes along the spline's direction (first point to last)
    std::uint32_t lanes_back{1}; // lanes the other way; 0 = one-way
    float speed_limit{13.9f};    // m/s
    float lane_width{3.5f};      // m
    bool enabled{true};
};
inline constexpr float kRoadSnap = 3.0f;

// The road network the TrafficRoad splines below `owner` describe, in `owner`'s local space, or
// an error naming the road entity that is wrong. No roads: an empty network.
[[nodiscard]] Result<RoadNetwork> spline_road_network(const scene::Scene& scene, Entity owner);
// Whether any enabled TrafficRoad spline is below `owner`.
[[nodiscard]] bool has_spline_roads(const scene::Scene& scene, Entity owner);

using NetworkLoader = std::function<Result<std::string>(std::string_view path)>;
// Reads .vroads files relative to an assets folder (paths are sanitized).
[[nodiscard]] NetworkLoader directory_loader(std::filesystem::path assets_root);

// The road network a TrafficNetworkComponent describes (its .vroads asset through `loader`, or
// its grid) and the lane graph settings it asks for. build_authored_network uses these, and
// a tool can build the same graph before Play (ADR-1436).
[[nodiscard]] Result<RoadNetwork> authored_road_network(const TrafficNetworkComponent& c, const NetworkLoader& loader);
// The same for the TrafficNetwork on `owner`: with an empty `network` and TrafficRoad splines
// below it (ADR-1710), the network of those roads.
[[nodiscard]] Result<RoadNetwork> authored_road_network(const scene::Scene& scene, Entity owner, const TrafficNetworkComponent& c,
                                                      const NetworkLoader& loader);
[[nodiscard]] LaneGraphSettings authored_lane_settings(const TrafficNetworkComponent& c);

// Builds the scene's network from its first TrafficNetworkComponent if one is waiting (what the
// "traffic.update" system does before advancing agents). Returns false and logs on a load error.
bool build_authored_network(scene::Scene& scene, const NetworkLoader& loader = {});

// Registers "traffic.update" in Phase::Update.
void add_traffic_systems(gameplay::Simulation& sim, NetworkLoader loader = {});

} // namespace gamut::traffic
