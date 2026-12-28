// SPDX-License-Identifier: Apache-2.0
// Behaviours (ADR-0120): ready-made gameplay components that make a playable game without code.
//
// Add them in the inspector like any other component. Each one does one job and they combine:
// a Player with PlatformerMovement + Health, coins with Collectible, spikes with Hazard, a flag
// with Goal and one GameRules entity that keeps score, lives and the timer and shows them on a
// HUD. They run inside the script host (no Luau needed): movement in the fixed step before
// physics, everything else in the frame update before scripts receive their events, so Luau
// scripts can still react to what behaviours do through `on_event`:
//
//   damaged {amount, health}     to the damaged entity     died {}            to the entity
//   healed {amount, health}      to the healed entity      collected {kind, amount, item}
//   checkpoint {}                broadcast                 score_changed {score}
//   game_won {score}             broadcast                 game_lost {score}  broadcast
//   life_lost {lives}            broadcast                 spawned {entity}   to the spawner
//   bounced {}                   from a Jump Pad           triggered / talked from a Trigger
//   paused / resumed             broadcast                 game_started       after the title
//   new_best_score {score, previous} broadcast
//
// Touching is decided by overlapping bounds (collider, character, sprite or scale), so pickups
// and hazards work with or without colliders and in both 2D (XY) and 3D. "Player" in a target
// tag also matches any entity with PlatformerMovement or TopDownMovement, so beginners do not
// have to tag anything.
//
// Fields marked "runtime" are not saved; they reset when a scene loads.
#pragma once
#include "gamut/core/math.hpp"
#include "gamut/scene/scene.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace gamut::script {

// Side-view running and jumping for a CharacterController2D (or a CharacterController, along X).
// Coyote time lets a jump start just after running off a ledge, the jump buffer remembers a press
// just before landing, max_jumps 2 gives a double jump, and releasing jump early cuts the jump short.
struct PlatformerMovementComponent {
    float speed{6.0f};          // m/s
    float acceleration{60.0f};  // m/s^2 towards the input speed
    float deceleration{70.0f};  // m/s^2 when there is no input
    float jump_speed{9.0f};     // m/s upwards
    std::uint32_t max_jumps{1}; // 2 = double jump
    float coyote_time{0.1f};    // seconds
    float jump_buffer{0.12f};   // seconds
    bool variable_jump{true};   // releasing jump while rising halves the upward speed
    bool flip_sprite{true};     // mirrors the Sprite to face the walking direction
    bool depth_movement{false}; // 3D only: move_y also walks along Z
    std::string move_action{"move_x"};
    std::string jump_action{"jump"};
    std::string down_action{"move_y"}; // held down + jump drops through one-way platforms (2D)
    std::string jump_sound;             // audio clip played on every jump (optional)
    // runtime
    float velocity_x{0};
    float coyote{0};
    float buffer{0};
    std::uint32_t jumps_used{0};
    float facing{1};
    bool jump_held{false};      // jump still held since the last jump started
    bool jump_cut_ready{false}; // the current jump can still be cut short
    float air_time{0};          // seconds off the ground (animation)
};

// Walking in any direction: 2D characters walk in X/Y (the controller is switched to top-down),
// 3D characters walk on the ground (X/Z) and can jump when jump_speed > 0.
struct TopDownMovementComponent {
    float speed{5.0f};
    float acceleration{40.0f};
    float deceleration{50.0f};
    float jump_speed{0.0f};       // 3D only; 0 = no jumping
    bool camera_relative{true};   // 3D: up on the stick walks away from the primary camera
    bool face_movement{true};     // turns the entity (3D) or flips the sprite (2D) to face where it walks
    std::string move_x_action{"move_x"};
    std::string move_y_action{"move_y"};
    std::string jump_action{"jump"};
    // runtime
    math::Vec3 velocity;
    math::Vec3 facing{1, 0, 0};
    float air_time{0};
};

// First-person walking with mouse look (ADR-0343), for exploration, horror and shooter games.
// The entity is the body (a CharacterController is added when it has none) and turns left and
// right; its camera (a child with a Camera, or else the primary camera, which is then moved to
// the eyes) looks up and down. The mouse is captured while playing: Escape gives the cursor back
// and a click takes it again. The right stick (look_x/look_y actions) looks with a gamepad.
// Head bob, sway and footsteps follow the distance walked, so they slow down with the walk.
struct FirstPersonMovementComponent {
    float speed{3.5f};             // walking speed (m/s)
    float sprint_speed{6.0f};      // while the sprint action is held; 0 = no sprinting
    float crouch_speed{1.6f};      // while crouched
    float acceleration{30.0f};     // m/s^2 towards the input speed
    float deceleration{40.0f};     // m/s^2 when there is no input
    float jump_speed{4.5f};        // m/s upwards; 0 = no jumping
    float look_sensitivity{0.12f}; // degrees per mouse pixel
    float gamepad_look_speed{150.0f}; // degrees per second at full stick
    bool invert_y{false};
    float min_pitch{-85.0f};       // degrees, looking down
    float max_pitch{85.0f};        // degrees, looking up
    float eye_height{1.6f};        // camera height above the feet (m)
    float crouch_eye_height{0.95f};
    float head_bob{0.035f};        // metres of vertical bob per step; 0 = off
    float step_length{0.75f};      // metres per footstep (bob and footstep sounds)
    float sway{1.2f};              // degrees the camera rolls when strafing (body-cam feel); 0 = off
    bool capture_mouse{true};      // hide and lock the cursor while playing
    std::string footstep_sound;    // audio clip played every step on the ground (optional)
    std::string move_x_action{"move_x"};
    std::string move_y_action{"move_y"};
    std::string jump_action{"jump"};
    std::string sprint_action{"sprint"};
    std::string crouch_action{"crouch"};
    std::string look_x_action{"look_x"};
    std::string look_y_action{"look_y"};
    // runtime
    float yaw{0};                  // degrees about +Y; read from the entity's rotation on the first frame
    float pitch{0};
    float roll{0};
    math::Vec3 velocity;
    float eye{0};                  // current camera height (eases between standing and crouching)
    float stride{0};               // metres walked since the last footstep
    float bob_phase{0};            // radians
    float air_time{0};
    bool crouched{false};
    bool initialised{false};
};

// A torch the player switches on and off (the "flashlight" action, F by default), for dark games.
// Put it on a Spot light (usually a child of the first-person camera). With a battery the light
// drains while on, flickers when nearly empty and goes out when empty; Collectibles with kind
// Battery recharge it.
struct FlashlightComponent {
    bool on{true};
    float intensity{0};            // light intensity while on; 0 = the light's own intensity when play starts
    float battery{0};              // seconds of light; 0 = never runs out
    float low_battery{0.2f};       // fraction of the battery below which it flickers
    std::string toggle_action{"flashlight"};
    std::string sound;             // audio clip played on every switch (optional)
    // runtime
    float charge{1};               // 0..1
    float flicker{0};
    bool initialised{false};
};

enum class FlickerMode : std::uint8_t { Candle, Broken, Pulse, Strobe };

// Makes a light flicker: a candle or fire (Candle), a failing fluorescent tube that stutters and
// cuts out (Broken), a slow breathing glow (Pulse) or a regular strobe (Strobe). Deterministic, so
// captures and replays repeat it.
struct LightFlickerComponent {
    FlickerMode mode{FlickerMode::Candle};
    float intensity{0};            // full intensity; 0 = the light's own intensity when play starts
    float min_fraction{0.0f};      // the dimmest it gets, as a fraction of full (0..1)
    float speed{1.0f};             // higher flickers faster
    float off_chance{0.35f};       // Broken: chance per second of a cut-out
    std::string buzz_sound;        // Broken: clip played when it comes back on (optional)
    // runtime
    float time{0};
    float off_left{0};
    std::uint32_t seed{0};
    bool initialised{false};
};

// Keeps a camera (or anything) following a target with smoothing.
struct CameraFollowComponent {
    std::string target{"Player"}; // entity name; empty = the first player-controlled entity
    math::Vec3 offset{0, 3, 8};   // from the target, in world space
    float smoothing{6.0f};        // higher = snappier; 0 = locked to the target
    bool look_at{true};           // perspective cameras turn to look at the target
    bool follow_x{true}, follow_y{true}, follow_z{true};
    // runtime
    bool snapped{false};
};

enum class DeathAction : std::uint8_t { Destroy, Respawn, RestartScene, Nothing };

// Hit points. Hazards, projectiles and health pickups change it; reaching zero runs on_death.
// A player that respawns loses one of GameRules' lives (no lives left = game over).
struct HealthComponent {
    float max{3};
    float current{3};
    float invulnerable_time{1.0f}; // seconds of safety after a hit
    DeathAction on_death{DeathAction::Destroy};
    bool blink{true};              // flashes the Sprite / MeshRenderer while invulnerable
    // runtime
    float invulnerable{0};
    math::Vec3 respawn_point;
    bool has_respawn{false};
    bool dead{false};
};

// Hurts what touches it. Stompable hazards are defeated by landing on them from above.
struct HazardComponent {
    float damage{1};
    std::string target_tag{"Player"};
    float knockback{6.0f};      // m/s pushed away from the hazard
    bool stompable{false};
    float stomp_bounce{8.0f};   // upward speed given to the stomper
    bool destroy_on_touch{false};
    bool instant_kill{false};   // pits and lava: takes all health, even while invulnerable
};

enum class CollectibleKind : std::uint8_t { Score, Health, Item, Battery };

// A pickup: adds score (GameRules), restores health, puts an item in the Inventory or recharges
// Flashlights (Battery, amount 1 = a full battery), then disappears.
struct CollectibleComponent {
    CollectibleKind kind{CollectibleKind::Score};
    float amount{1};
    std::string item;             // Item: item name
    std::string collector_tag{"Player"};
    std::string sound;            // audio clip path played when collected (optional)
    std::string message;          // shown at the bottom of the screen when picked up; items default to "You found a Key"
};

// Creates copies of a prefab every few seconds, up to a limit alive at once.
struct SpawnerComponent {
    std::string prefab;           // .vprefab path under assets/
    float interval{2.0f};
    std::uint32_t max_alive{5};
    float radius{0.0f};           // random offset around the spawner
    bool spawn_on_start{true};
    // runtime
    float timer{0};
    bool started{false};
    std::uint64_t spawned{0};
    std::vector<Uuid> alive;
};

// Moves back and forth between its start and start + offset.
struct PatrolComponent {
    math::Vec3 offset{4, 0, 0};
    float speed{2.0f};
    float wait{0.5f};             // seconds at each end
    bool flip_sprite{true};
    bool turn_at_walls{true};     // turns around when something solid is in the way
    bool turn_at_ledges{false};   // side-view 2D and 3D: turns around instead of walking off an edge
    // runtime
    math::Vec3 origin;
    bool has_origin{false};
    bool returning{false};
    float waiting{0};
};

// A platform (or saw, door, elevator) that travels between its start and start + offset and
// carries whatever stands on it. It becomes a kinematic body, so characters ride it.
struct MovingPlatformComponent {
    math::Vec3 offset{4, 0, 0};
    float speed{2.0f};            // m/s on average
    float wait{0.5f};             // seconds at each end
    bool smooth{true};            // eases in and out at the ends
    bool once{false};             // stops at the far end instead of coming back
    bool wait_for_player{false};  // starts moving the first time the player stands on it
    bool wait_for_trigger{false}; // stays put until a Trigger with action Start names it
    float spin{0.0f};             // degrees per second (around Z in 2D, Y in 3D)
    std::string player_tag{"Player"};
    // runtime
    math::Vec3 origin;
    math::Quat base_rotation;
    bool has_origin{false};
    float progress{0};            // 0 at the start, 1 at start + offset
    bool returning{false};
    float waiting{0};
    bool started{false};
    bool triggered{false};
    float angle{0};
};

// A spring: launches the player (or anything with the tag) that lands on or touches it.
struct JumpPadComponent {
    float strength{16.0f};          // m/s
    math::Vec3 direction{0, 1, 0};  // straight up by default; tilt it for side launches
    std::string target_tag{"Player"};
    std::string sound;              // audio clip played on every bounce (optional)
    // runtime
    float cooldown{0};
};

enum class TriggerAction : std::uint8_t { None, Start, Remove, Win, Animate, Show, Hide };

// Something happens when the player walks into it: signs show a message, switches start a Moving
// Platform, doors open (Remove) once the player carries the required item, and finish lines win.
// Animate (ADR-0288) plays `animation` on the target's Animator (the target or its first animated
// descendant), then `animation_back` the next time, so a door, chest or lever from the Gamut
// Library opens and closes with Press To Use; with passable_when_open its solid colliders let the
// player through while it is open. Show and Hide (ADR-0343) make the target and everything under
// it visible or invisible (meshes and sprites), for scares and reveals.
struct TriggerComponent {
    std::string player_tag{"Player"};
    std::string message;          // shown at the bottom of the screen; with Press To Use, "Hi!|Bye" is a
                                  // conversation: each press of E shows the next line
    float message_time{3.0f};     // seconds; 0 = while the player is touching it
    std::string required_item;    // Inventory item needed, e.g. "Key" (picked up with a Collectible)
    bool consume_item{true};      // uses the item up
    std::string locked_message;   // shown without the item; empty = "You need a <item>"
    TriggerAction action{TriggerAction::None};
    std::string target;           // entity name the action applies to; empty = this entity
    std::string sound;            // audio clip played when it fires (optional)
    bool once{false};             // fires only the first time
    bool press_to_use{false};     // waits for the "interact" action (E) while the player touches it
    std::string prompt;           // shown while waiting; empty = "Press E"
    std::string animation{"Open"};      // Animate: clip played on the target
    std::string animation_back{"Close"}; // Animate: clip played on every second use; empty = no toggle
    bool passable_when_open{true};      // Animate: the target's solid colliders become triggers while open
    // runtime
    bool open{false};             // Animate: `animation` played last
    std::vector<Uuid> opened_colliders; // colliders made passable on opening, made solid again on closing
    // Swinging doors (ADR-1371): local poses of the target's descendants when it first opened, watched
    // for `swing_wait` more steps to find the node the clip moves; `swing` once the solid 3D
    // colliders ride that node (as kinematic copies on a child of it) for good.
    struct SwingPose {
        Uuid id;
        math::Vec3 position;
        math::Quat rotation;
    };
    std::vector<SwingPose> swing_rest;
    int swing_wait{0};
    bool swing{false};
    bool inside{false};
    bool fired{false};
    bool used{false};             // pressed during this visit
    int line{0};                  // next conversation line
};

// Something scripts make interactive (ADR-1339): the player looks at or walks up to it, sees a
// prompt and presses (or holds) Interact. Unlike Trigger it does nothing by itself: the object's
// scripts get `on_interact(by)` and `on_event("interacted", {by, by_name, uses}, by)`, the
// player's scripts get `interacted_with {target, target_name}`, and `interact_focus` /
// `interact_blur` tell the object when it becomes or stops being the one a player would use, for
// highlights. Each player uses one Interactable at a time: among the enabled ones within `range`
// (between bounds) and, with `max_angle`, in front of the player (its view for First Person
// Movement, its facing for Top Down and Platformer Movement, its -Z axis otherwise), the
// highest `priority` wins, then the nearest. With `line_of_sight` and a running physics world a
// collider between the player's eyes (or centre) and the object hides it (ADR-1340); while
// focused and usable its Sprite tint or MeshRenderer base colour, and those of its children,
// move `highlight` of the way towards `highlight_color` and go back when focus moves on, unless a
// script changed that colour while it was lit (ADR-1454).
struct InteractableComponent {
    bool enabled{true};
    std::string prompt;            // shown while focused; "{key}" becomes the key; empty = "Press E to interact" ("Hold E" when hold_time > 0)
    std::string player_tag{"Player"};
    float range{2.0f};             // metres between this object's bounds and the player's
    float max_angle{0.0f};         // degrees from where the player faces; 0 = any direction
    float hold_time{0.0f};         // seconds Interact must be held; 0 = a press
    float cooldown{0.0f};          // seconds after a use before the next one
    bool once{false};              // only the first use
    std::int32_t priority{0};      // higher wins when several are in reach
    std::string action{"interact"}; // input action (Project Settings > Input)
    std::string sound;             // audio clip played on every use (optional)
    bool show_prompt{true};
    bool line_of_sight{true};      // a collider in between (not a trigger) hides it
    float highlight{0.35f};        // 0 = no built-in highlight
    math::Color highlight_color{1.0f, 0.85f, 0.3f, 1.0f};
    std::uint32_t uses{0};         // saved, so `once` survives a save game
    // runtime
    bool focused{false};           // some player would use it now
    float hold{0};                 // seconds Interact has been held (hold_time)
    float cooldown_left{0};
    bool wait_release{false};      // a hold finished: Interact must be let go first
    bool lit{false};               // the highlight is applied; `tinted` lists what to restore
    struct Tinted {
        scene::Entity entity;
        math::Color from;           // the colour before the highlight
        math::Color to;             // the colour the highlight set
    };
    std::vector<Tinted> tinted;
};

// A branching conversation (ADR-0351): when the player comes within `range` and presses Interact
// (E), the `.vdlg` screenplay (gameplay/dialogue.hpp, docs/DIALOGUE.md) plays in a dialogue box
// with the speaker's name, typed-out text and choices (W/S or the arrows pick, E or Space
// confirms; E also skips the typing and moves on). Each speaker is the object with that name (or
// as mapped in `speakers`, "Guard=Gate Guard; You=Player"): it lip-syncs the line (ADR-0349) and
// its Animator's "expression" parameter follows the line's emotion (smile, frown, surprise...).
// `<<event name>>` fires a gameplay event named `name`; variables are shared by every
// conversation in the scene, and `score`, `item.<Name>` (count the player carries) and
// `talked.<Object>` (finished conversations with that object) can be read in conditions.
struct ConversationComponent {
    std::string dialogue;            // .vdlg asset path, e.g. dialogue/guard.vdlg
    std::string script;              // inline screenplay, used when `dialogue` is empty
    std::string start;               // section to start at; empty = the first
    std::string speakers;            // "Name=Object; ..." when speaker names differ from object names
    std::string player_tag{"Player"};
    float range{2.5f};               // metres between this object's bounds and the player's
    bool press_to_talk{true};        // false: starts as soon as the player comes in range
    bool once{false};                // only the first conversation
    std::string prompt;              // shown in range; empty = "Press E to talk"
    float text_speed{45.0f};         // characters per second; 0 = whole line at once
    // Seconds a fully typed line stays before the next one follows by itself; 0 = wait for
    // Interact. Choices still wait for the player (ADR-1337).
    float auto_advance{0.0f};
    bool lip_sync{true};             // speakers move their mouths (LipSync)
    bool expressions{true};          // set the speaker Animator's "expression" from the emotion
    bool gaze{true};                 // participants with Eyes look at whoever speaks (ADR-0362)
    std::string sound;               // played when a line appears (optional blip)
    // The player's own controls (movement, looking, jumping, shooting, its scripts' input) are
    // held while the conversation is open; the dialogue keys still work (ADR-0354).
    bool lock_player{true};
    // Name of a UI element the game authored to show this conversation in (ADR-1377); empty = the
    // built-in box. Its descendants named Speaker, Text, Choice 1..Choice 6 and Hint receive the
    // text and keep their own fonts, colours and layout; it is visible only while in use.
    std::string box;
    // runtime
    bool inside{false};
    bool talking{false};
    int conversations{0};            // finished conversations
    bool requested{false};           // entity:talk(): start on the next update, in range or not
    std::string requested_section;
};

// Moves towards a target in range (and stops chasing once it gets far enough away).
struct ChaseComponent {
    std::string target_tag{"Player"};
    float detect_radius{6.0f};
    float lose_radius{10.0f};
    float speed{3.0f};
    float stop_distance{0.6f};
    // runtime
    bool chasing{false};
};

// Flies in a straight line and damages the first matching entity with Health it touches.
struct ProjectileComponent {
    math::Vec3 velocity{10, 0, 0};
    float lifetime{3.0f};
    float damage{1};
    std::string target_tag{"Enemy"};
    bool destroy_on_hit{true};
    bool stop_at_walls{true};     // destroyed when it hits something solid
    // runtime
    float age{0};
    // Server lag compensation (ADR-0271): the session time the shooter's owner was looking at
    // when it fired (< 0 = none). Targets are tested where that client saw them, `age` later.
    double view_time{-1};
};

// Fires projectiles when an input action is pressed (or automatically every cooldown).
struct ShooterComponent {
    std::string prefab;           // projectile prefab; empty = a small built-in bullet
    std::string action{"fire"};
    bool automatic{false};        // fires on its own, without input (turrets)
    float cooldown{0.3f};
    float speed{12.0f};
    float damage{1};
    std::string target_tag{"Enemy"};
    math::Vec3 direction{1, 0, 0}; // used when the entity has no movement behaviour to face with
    float spawn_distance{0.7f};
    // runtime
    float timer{0};
};

// Destroys the entity after a number of seconds.
struct LifetimeComponent {
    float seconds{2.0f};
    // runtime
    float age{0};
};

// Touching it makes it the place the player respawns at.
struct CheckpointComponent {
    std::string player_tag{"Player"};
    // runtime
    bool reached{false};
};

enum class GoalAction : std::uint8_t { Win, NextScene, LoadScene };

// The end of a level. With require_all_collectibles the goal only works once every Score
// collectible is picked up.
struct GoalComponent {
    GoalAction action{GoalAction::Win};
    std::string scene;            // LoadScene / NextScene: scene path, e.g. "scenes/level2.vscene"
    bool require_all_collectibles{false};
    std::string player_tag{"Player"};
    // runtime
    bool reached{false};
};

enum class GameState : std::uint8_t { Playing, Won, Lost };

// Score, lives, a time limit and the HUD that shows them. One per scene.
struct GameRulesComponent {
    float score_to_win{0};        // 0 = no score goal
    std::uint32_t lives{3};       // 0 = unlimited
    float time_limit{0};          // seconds; 0 = no limit
    bool show_hud{true};
    bool restart_on_game_over{true};
    float restart_delay{2.5f};
    std::string win_message{"You win!"};
    std::string lose_message{"Game over"};
    // When a Goal loads another scene, that scene's Game Rules start with this score, lives and
    // time instead of fresh ones. Game over restarts the level with the score it was entered with.
    bool carry_over{true};
    bool allow_pause{true};       // the Pause control (Escape / Start) pauses and resumes
    std::string pause_message{"Paused"};
    // A title screen: shown big over the paused game until the player presses Jump, Fire or
    // Interact. Only once per play session (not after a restart or on the next level).
    std::string title;
    std::string start_prompt;     // empty = "Press Space to start"
    // The best score is saved on the player's computer and shown next to the score.
    bool keep_best_score{true};
    bool health_bar{true};        // a bar under the lives for a player with more than 1 health
    // runtime
    bool showing_title{false};
    float best_score{0};
    bool best_recorded{false};    // this round's score was compared with the best
    float score{0};
    std::uint32_t lives_left{0};
    float elapsed{0};
    GameState state{GameState::Playing};
    float end_timer{0};
    bool initialised{false};
    scene::Entity hud;
    scene::Entity score_text, lives_text, time_text, banner_text, items_text;
    scene::Entity health_back, health_fill;
};

// Registers the components above (called by script::register_components).
void register_behaviour_components();

// Names of every behaviour component, in inspector order.
[[nodiscard]] const std::vector<std::string>& behaviour_names();

} // namespace gamut::script
