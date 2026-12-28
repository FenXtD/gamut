// SPDX-License-Identifier: Apache-2.0
#pragma once
// Gamut Embodiment (EXPERIMENTAL, A.R.C. stage 3b, ADR-1311): physically intelligent characters
// and creatures on top of the physics module's powered ragdolls.
//
// A Controller turns a Powered ragdoll into a body that stands, balances, steps, braces, falls,
// tires and limps. It never moves bones directly: every action is a joint torque or a motor
// target, so the result stays physical and momentum-correct. The layers, lowest first:
//
//   Morphology   what the body is: trunk, support limbs, reaching limbs, head, tail, found from
//                the skeleton's shape (not bone names), so humans, quadrupeds and invented
//                creatures share one controller.
//   Muscles      per-joint strength and tone from fatigue (three-compartment model, Xia &
//                Frey-Law 2008) and injury, applied through the ragdoll motors.
//   Perception   centre of mass, extrapolated centre of mass (Hof 2005) and support polygon from
//                ground probes, seen through a sensory delay (postural reflexes start 80-110 ms
//                after a perturbation, Horak & Nashner 1986).
//   Balance      ankle -> hip -> step -> brace strategy ladder chosen from the stability
//                margin; virtual forces mapped to joint torques by Jacobian transpose (Coros et
//                al. 2010), trunk orientation held in the world frame (SIMBICON, Yin et al. 2007),
//                capture-point stepping (Pratt et al. 2006).
//   Instincts    creature-specific reactions from a Profile: protect the head with the arms,
//                tuck the head, brace with all legs, relax into a fall, flinch from hits.
//
// An `Embodied` component on a Ragdoll root makes the body embodied in Play and in the player;
// the C++ Controller API below is the same machinery for code that wants direct control.

#include "gamut/physics/physics.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace gamut::gameplay {
class Simulation;
}

namespace gamut::embody {

using scene::Entity;

// ---- morphology ----

enum class LimbKind : std::uint8_t {
    Support, // ends near the ground in the rest pose: legs
    Reach,   // free lateral limbs: arms, wings
    Head,    // the free limb highest and furthest forward on the centre line
    Tail,    // a free centre-line limb pointing backwards
    Other,
};

struct Limb {
    LimbKind kind{LimbKind::Other};
    std::vector<int> chain; // bone indices from the limb's first bone to its effector
    int base{-1};           // trunk bone the limb hangs from
    float side{0};          // > 0 left of the body, < 0 right, 0 on the centre line
    float length{0};        // rest length from the first joint to the effector tip (m)
    [[nodiscard]] int effector() const { return chain.empty() ? -1 : chain.back(); }
};

struct Morphology {
    int root{-1};                // bone the trunk starts from (pelvis)
    std::vector<Limb> limbs;
    std::vector<int> limb_of;    // per bone: index into limbs, -1 for trunk bones
    float total_mass{0};
    float com_height{0};         // rest centre-of-mass height above the lowest effector tip (m)
    float leg_length{0};         // mean rest length of the support limbs (m)
    [[nodiscard]] std::size_t count(LimbKind kind) const;
};

// Classifies a ragdoll's bones from their rest layout. `up` and `front` are world directions.
[[nodiscard]] Morphology analyse_morphology(const std::vector<physics::RagdollBoneState>& bones, math::Vec3 up,
                                            math::Vec3 front);

// ---- muscles ----

// Three-compartment fatigue (Xia & Frey-Law 2008): active, fatigued and resting fractions of a
// joint's motor units. `drive` is the demanded fraction of maximum strength (target load).
struct MuscleFatigue {
    float active{0}, fatigued{0}, resting{1};
    void step(float drive, float dt, float fatigue_rate, float recovery_rate);
    [[nodiscard]] float capacity() const { return active + resting; } // residual capacity, 0..1
};

// ---- profile (creature capabilities and instincts) ----

struct Profile {
    std::string species{"human"};
    // Sensing.
    float reflex_latency{0.09f};  // s between the body's state and the balance response
    // Balance.
    float com_gain{3.0f};         // virtual COM force stiffness, in units of the pendulum frequency^2
    float com_damping{2.0f};      // in units of the pendulum frequency
    float trunk_kp{900.0f};       // world-frame trunk orientation stiffness (N m / rad) per 70 kg
    float trunk_kd{90.0f};        // N m s / rad per 70 kg
    float hip_margin{0.03f};      // m: stability margin below which the hip strategy joins
    float step_margin{-0.25f};    // m: margin below which a step is taken (last resort)
    float max_hip_lean{0.45f};    // rad: trunk lean of the hip strategy
    bool can_step{true};
    float step_duration{0.35f};   // s per swing (0.25 lifted the foot too little once knees bend one way, ADR-1322)
    float step_height{0.08f};     // swing foot clearance (m)
    float max_step{0.65f};        // step reach as a fraction of leg length
    int max_steps{4};             // steps before a recovery is considered failed
    // Falling.
    float fall_tilt{0.75f};       // rad: trunk tilt that cannot be recovered
    float fall_tone{0.45f};       // muscle tone while falling: low = crumple, high = topple stiff
    float down_tone{0.2f};        // tone once down on the ground
    bool protect_head_with_arms{true}; // reach the falling direction with the arms
    bool tuck_head{true};         // bend the head away from the fall
    bool brace_with_legs{false};  // widen all support limbs on a strong push (quadrupeds)
    // Muscles.
    float fatigue_rate{0.02f};    // F, 1/s (gameplay-scaled; published rates are 10-100x slower)
    float recovery_rate{0.004f};  // R, 1/s
    float heal_rate{0.0f};        // injury recovered per second
};

[[nodiscard]] Profile human_profile();
[[nodiscard]] Profile quadruped_profile();

// ---- controller ----

// GettingUp: a self-driven get-up (EmbodiedComponent::get_up_after, ADR-1448) is blending the
// kinematic ragdoll back to its animation; balancing resumes when it ends.
enum class Strategy : std::uint8_t { Inactive, Ankle, Hip, Step, Fall, Down, GettingUp };
[[nodiscard]] const char* strategy_name(Strategy s);

// What the controller perceives (after the sensory delay).
struct Perception {
    double time{0};
    math::Vec3 com, com_velocity;
    math::Vec3 xcom;              // extrapolated COM on the ground plane (Hof 2005)
    math::Vec3 support_center;    // centroid of the support polygon
    float margin{0};              // signed distance from the XCoM to the support polygon edge (m)
    float ground{0};              // ground height under the body
    float tilt{0};                // trunk angle from upright (rad)
    std::uint32_t contacts{0};    // support effectors touching the ground
    bool valid{false};
};

struct Telemetry {
    Strategy strategy{Strategy::Inactive};
    int steps{0};                 // steps taken since the last stable stance
    int total_steps{0};
    float min_margin{0};          // lowest margin since reset_telemetry
    float max_tilt{0};
    std::uint32_t falls{0};
    std::uint32_t get_ups{0};     // self-driven get-ups finished (ADR-1448)
    double cost_us{0};            // last update's CPU time (microseconds)
};

class Controller {
public:
    Controller(Entity root, Profile profile);

    // One control step; call before PhysicsWorld::step at the fixed rate (add_embody_systems
    // does). Builds itself on the first call after the ragdoll exists.
    void update(scene::Scene& scene, physics::PhysicsWorld& world, float dt);

    // A hit: the impulse is applied to the bone now; the body reacts after the reflex latency.
    void hit(physics::PhysicsWorld& world, std::size_t bone, math::Vec3 impulse);
    // Injury of a bone's joint (0 = healthy, 1 = no strength). Accumulates, clamped.
    void injure(std::size_t bone, float amount);
    void heal();
    // Steps the support limb `limb` (index into morphology().limbs) to a ground point. False when
    // the limb is not a support limb on the ground or another step is under way.
    bool request_step(std::size_t limb, math::Vec3 ground_point);
    // Back to balancing after a get-up (physics::PhysicsWorld::begin_ragdoll_get_up).
    void reset_balance();
    void reset_telemetry();
    // Self-driven get-up (ADR-1448, run by Embodiment for EmbodiedComponent::get_up_after): while
    // getting up the strategy reads GettingUp; end_get_up counts it and resumes balancing.
    void begin_get_up() { getting_up_ = true; telemetry_.strategy = Strategy::GettingUp; }
    void end_get_up();
    [[nodiscard]] bool getting_up() const { return getting_up_; }

    [[nodiscard]] Entity root() const { return root_; }
    [[nodiscard]] bool ready() const { return built_; }
    [[nodiscard]] Strategy strategy() const { return telemetry_.strategy; }
    [[nodiscard]] const Perception& perception() const { return seen_; }
    [[nodiscard]] const Perception& truth() const { return now_; } // undelayed, for tests
    [[nodiscard]] const Telemetry& telemetry() const { return telemetry_; }
    [[nodiscard]] const Morphology& morphology() const { return morph_; }
    [[nodiscard]] const Profile& profile() const { return profile_; }
    Profile& profile() { return profile_; }
    [[nodiscard]] float injury(std::size_t bone) const;
    [[nodiscard]] float capacity(std::size_t bone) const; // fatigue residual capacity, 0..1
    [[nodiscard]] float strength(std::size_t bone) const; // final motor strength scale
    [[nodiscard]] std::size_t bone_count() const { return bones_.size(); }
    // The entity of simulated bone `i` (null past bone_count), and the body's up and facing
    // directions found when it was built (ADR-1440).
    [[nodiscard]] Entity bone(std::size_t i) const { return i < bones_.size() ? bones_[i].bone : Entity{}; }
    [[nodiscard]] math::Vec3 up() const { return up_; }
    [[nodiscard]] math::Vec3 front() const { return front_; }
    [[nodiscard]] int bone_index(Entity bone) const;

private:
    struct Rest {
        math::Quat rel;           // parent^-1 * bone world rotation in the rest pose
        math::Vec3 axis_local;    // bone axis in its own frame
    };
    struct Swing {
        int limb{-1};
        float t{0};
        math::Vec3 start;         // effector tip at lift-off
        bool fixed{false};        // requested step to `target` (else capture-point step)
        math::Vec3 target;
        float remaining{1e9f};    // horizontal distance of the ankle from its landing point (m)
        bool planting{false};     // reached the landing point: put the foot down
    };
    struct Reflex {
        double at{0};             // when the reaction starts
        int bone{-1};
        math::Vec3 direction;
    };

    void build(scene::Scene& scene, physics::PhysicsWorld& world);
    Perception sense(const physics::PhysicsWorld& world);
    void choose_strategy(float dt);
    void balance(physics::PhysicsWorld& world, float dt);
    void swing_leg(float dt);
    void fall_reactions();
    void apply_muscles(physics::PhysicsWorld& world, float dt);
    void joint_torque(physics::PhysicsWorld& world, int bone, math::Vec3 torque);
    void aim_bone(int bone, math::Quat desired_world);
    math::Vec3 tip(int bone) const;
    math::Quat rest_world(int bone) const;
    bool touching(int bone) const;

    Entity root_;
    Profile profile_;
    bool built_{false};
    double time_{0};
    math::Vec3 up_{0, 1, 0}, front_{0, 0, -1};
    float max_torque_{400};
    float gravity_{9.81f};
    Morphology morph_;
    std::vector<physics::RagdollBoneState> bones_;
    std::vector<Rest> rest_;
    std::vector<math::Quat> offset_;      // drive offsets this step
    std::vector<float> tone_;             // drive stiffness this step
    std::vector<float> gravity_scale_;    // gravity compensation this step (0 on stance limbs)
    std::vector<float> load_;             // demanded fraction of strength this step
    std::vector<MuscleFatigue> fatigue_;
    std::vector<float> injury_;
    std::vector<float> strength_;
    std::vector<std::uint8_t> contact_;   // per bone: touching the ground (effectors only)
    std::vector<float> contact_height_;
    std::vector<Perception> history_;     // ring buffer for the sensory delay
    std::size_t history_head_{0};
    Perception now_, seen_;
    math::Quat trunk_rest_;               // rest world rotation of the root bone
    math::Vec3 support_points_[64];
    std::uint32_t support_count_{0};
    Swing swing_;
    int last_swing_{-1};
    std::vector<Reflex> reflexes_;
    float flinch_{0};                     // remaining flinch time
    math::Vec3 fall_dir_;
    float down_timer_{0};
    bool getting_up_{false};
    float stable_timer_{0};
    Telemetry telemetry_;
};

// ---- component ----

// Saved on a Ragdoll root: the body is driven by a Controller while `enabled`. Profile fields at 0
// keep the species default.
struct EmbodiedComponent {
    enum class Species : std::uint8_t { Human, Quadruped };
    bool enabled{true};
    Species species{Species::Human};
    bool power_ragdoll{true};    // switch an Off or Kinematic Ragdoll to Powered when it starts
    float reflex_latency{0};     // s; 0 = species default (human 0.09, quadruped 0.06)
    bool can_step{true};
    bool protect_head{true};     // reach the falling direction with the arms (bodies with arms)
    float fatigue_scale{1};      // multiplies the fatigue rate; 0 = never tires
    float heal_rate{0};          // injury recovered per second
    // Self-driven get-up (ADR-1448): after lying Down this long (s) the body stands back up by
    // itself through PhysicsWorld::begin_ragdoll_get_up over get_up_blend seconds, then balances
    // again. 0 = it stays down until a script calls ragdoll_get_up and embody_reset.
    float get_up_after{0};
    float get_up_blend{0.8f};
    friend bool operator==(const EmbodiedComponent&, const EmbodiedComponent&) = default;
};

// Registers the Embodied schema (idempotent).
void register_components();
// The Profile an Embodied component asks for.
[[nodiscard]] Profile profile_for(const EmbodiedComponent& c);

// Owns the controllers of a scene and runs them in Phase::FixedUpdate before "physics.step".
// Controllers added with add() are kept until removed; controllers for Embodied components are
// created, re-profiled and removed with the component (sync, run by update).
class Embodiment {
public:
    Controller& add(Entity root, Profile profile = human_profile());
    void remove(Entity root);
    [[nodiscard]] Controller* find(Entity root);
    [[nodiscard]] std::size_t size() const { return controllers_.size(); }
    void sync(scene::Scene& scene);
    void update(scene::Scene& scene, physics::PhysicsWorld& world, float dt);

private:
    struct Managed {
        Entity root;
        EmbodiedComponent config;
        float down_for{0};           // s lying Down, for get_up_after
        bool resume_powered{false};  // the get-up switched a Powered ragdoll to Kinematic
    };
    void drive_get_ups(scene::Scene& scene, physics::PhysicsWorld& world, float dt);
    std::vector<std::unique_ptr<Controller>> controllers_;
    std::vector<Managed> managed_;
};

// Registers "embody.control" (FixedUpdate, before "physics.step"). Both objects must outlive `sim`.
void add_embody_systems(gameplay::Simulation& sim, physics::PhysicsWorld& world, Embodiment& embodiment);
// Same, using the physics world bound to the scene (physics::world_of); does nothing without one.
// Also binds `embodiment` to the scene for embodiment_of (scripts, gameplay code).
void add_embody_systems(gameplay::Simulation& sim, Embodiment& embodiment);
void bind(scene::Scene& scene, Embodiment* embodiment);
[[nodiscard]] Embodiment* embodiment_of(scene::Scene& scene);

} // namespace gamut::embody
