// SPDX-License-Identifier: Apache-2.0
// Behaviours (ADR-0120): no-code gameplay components run by the script host. See behaviours.hpp.
//
// The ECS stores components in archetype tables, so adding or removing a component (or creating
// or destroying an entity) can move other components in memory. Every pass below first collects
// the entities it works on and re-reads component pointers after any structural change.
#include "script_internal.hpp"

#include "gamut/animation/animation.hpp"
#include "gamut/core/charconv.hpp"
#include "gamut/animation/body_shape.hpp"
#include "gamut/gameplay/framework.hpp"
#include "gamut/gameplay/gameplay.hpp"
#include "gamut/gameui/accessibility.hpp"
#include "gamut/gameui/localization.hpp"
#include "gamut/particles/particles.hpp"
#include "gamut/scene/prefab.hpp"
#include "gamut/scene/reflect.hpp"

#include <algorithm>
#include <unordered_map>
#include <charconv>
#include <cmath>
#include <format>
#include <optional>
#include <limits>
#include <mutex>

namespace gamut::script {

using math::Vec2;
using math::Vec3;
using scene::Scene;
using scene::Transform;

// ---- registration -------------------------------------------------------------------------------

const std::vector<std::string>& behaviour_names() {
    static const std::vector<std::string> names{"PlatformerMovement", "TopDownMovement", "CameraFollow", "Health",
                                                "Hazard", "Collectible", "Spawner", "Patrol", "MovingPlatform", "Chase", "Projectile",
                                                "Shooter", "Lifetime", "Checkpoint", "Goal", "Trigger", "JumpPad", "GameRules",
                                                "FirstPersonMovement", "Flashlight", "LightFlicker", "Conversation", "Interactable"};
    return names;
}

void register_behaviour_components() {
    static std::once_flag once;
    std::call_once(once, [] {
        const char* cat = "Behaviours";
        using PM = PlatformerMovementComponent;
        scene::Schema<PM>("PlatformerMovement", cat)
            .field(&PM::speed, "speed", {.min = 0, .max = 100, .speed = 0.1f, .tooltip = "Running speed (m/s)"})
            .field(&PM::acceleration, "acceleration", {.min = 0, .max = 1000, .speed = 1, .tooltip = "How quickly it reaches full speed"})
            .field(&PM::deceleration, "deceleration", {.min = 0, .max = 1000, .speed = 1, .tooltip = "How quickly it stops when you let go"})
            .field(&PM::jump_speed, "jump_speed", {.min = 0, .max = 100, .speed = 0.1f, .tooltip = "Higher jumps higher"})
            .field(&PM::max_jumps, "max_jumps", {.min = 0, .max = 10, .tooltip = "1 = normal jump, 2 = double jump, 0 = no jumping"})
            .field(&PM::coyote_time, "coyote_time", {.min = 0, .max = 1, .speed = 0.01f, .tooltip = "Seconds you can still jump after running off a ledge", .advanced = true})
            .field(&PM::jump_buffer, "jump_buffer", {.min = 0, .max = 1, .speed = 0.01f, .tooltip = "Seconds a jump press is remembered before landing", .advanced = true})
            .field(&PM::variable_jump, "variable_jump", {.tooltip = "Letting go of jump early makes a shorter jump"})
            .field(&PM::flip_sprite, "flip_sprite", {.tooltip = "Mirror the sprite to face the walking direction"})
            .field(&PM::depth_movement, "depth_movement", {.tooltip = "3D: up/down also walks forwards and back"})
            .field(&PM::move_action, "move_action", {.tooltip = "Input action for left/right (Project Settings > Input)"})
            .field(&PM::jump_action, "jump_action")
            .field(&PM::down_action, "down_action", {.tooltip = "Hold down and jump to drop through one-way platforms"})
            .field(&PM::jump_sound, "jump_sound", {.tooltip = "Sound played on every jump", .hint = "audio"})
            .commit();
        using TD = TopDownMovementComponent;
        scene::Schema<TD>("TopDownMovement", cat)
            .field(&TD::speed, "speed", {.min = 0, .max = 100, .speed = 0.1f, .tooltip = "Walking speed (m/s)"})
            .field(&TD::acceleration, "acceleration", {.min = 0, .max = 1000, .speed = 1})
            .field(&TD::deceleration, "deceleration", {.min = 0, .max = 1000, .speed = 1})
            .field(&TD::jump_speed, "jump_speed", {.min = 0, .max = 100, .speed = 0.1f, .tooltip = "3D only; 0 = no jumping"})
            .field(&TD::camera_relative, "camera_relative", {.tooltip = "3D: up walks away from the camera"})
            .field(&TD::face_movement, "face_movement", {.tooltip = "Turn to face where it walks"})
            .field(&TD::move_x_action, "move_x_action")
            .field(&TD::move_y_action, "move_y_action")
            .field(&TD::jump_action, "jump_action")
            .commit();
        using FP = FirstPersonMovementComponent;
        scene::Schema<FP>("FirstPersonMovement", cat)
            .field(&FP::speed, "speed", {.min = 0, .max = 100, .speed = 0.05f, .tooltip = "Walking speed (m/s)"})
            .field(&FP::sprint_speed, "sprint_speed", {.min = 0, .max = 100, .speed = 0.05f, .tooltip = "Speed while Sprint (Shift) is held; 0 = no sprinting"})
            .field(&FP::crouch_speed, "crouch_speed", {.min = 0, .max = 100, .speed = 0.05f, .tooltip = "Speed while crouched (C or Ctrl)"})
            .field(&FP::acceleration, "acceleration", {.min = 0, .max = 1000, .speed = 1})
            .field(&FP::deceleration, "deceleration", {.min = 0, .max = 1000, .speed = 1})
            .field(&FP::jump_speed, "jump_speed", {.min = 0, .max = 100, .speed = 0.05f, .tooltip = "0 = no jumping"})
            .field(&FP::look_sensitivity, "look_sensitivity", {.min = 0, .max = 5, .speed = 0.005f, .tooltip = "Degrees per mouse pixel"})
            .field(&FP::gamepad_look_speed, "gamepad_look_speed", {.min = 0, .max = 1000, .speed = 1, .tooltip = "Degrees per second at full right stick", .advanced = true})
            .field(&FP::invert_y, "invert_y", {.tooltip = "Moving the mouse up looks down"})
            .field(&FP::min_pitch, "min_pitch", {.min = -90, .max = 0, .speed = 0.5f, .tooltip = "How far down you can look (degrees)"})
            .field(&FP::max_pitch, "max_pitch", {.min = 0, .max = 90, .speed = 0.5f, .tooltip = "How far up you can look (degrees)"})
            .field(&FP::eye_height, "eye_height", {.min = 0, .max = 10, .speed = 0.01f, .tooltip = "Camera height above the feet (m)"})
            .field(&FP::crouch_eye_height, "crouch_eye_height", {.min = 0, .max = 10, .speed = 0.01f, .advanced = true})
            .field(&FP::head_bob, "head_bob", {.min = 0, .max = 0.5f, .speed = 0.001f, .tooltip = "How much the view bobs with each step (m); 0 = off"})
            .field(&FP::step_length, "step_length", {.min = 0.1f, .max = 5, .speed = 0.01f, .tooltip = "Metres per footstep", .advanced = true})
            .field(&FP::sway, "sway", {.min = 0, .max = 15, .speed = 0.05f, .tooltip = "Degrees the view leans when strafing (body-cam feel); 0 = off", .advanced = true})
            .field(&FP::capture_mouse, "capture_mouse", {.tooltip = "Hide and lock the cursor while playing (Escape releases it)"})
            .field(&FP::footstep_sound, "footstep_sound", {.tooltip = "Sound played on every step", .hint = "audio"})
            .field(&FP::move_x_action, "move_x_action")
            .field(&FP::move_y_action, "move_y_action")
            .field(&FP::jump_action, "jump_action")
            .field(&FP::sprint_action, "sprint_action")
            .field(&FP::crouch_action, "crouch_action")
            .field(&FP::look_x_action, "look_x_action")
            .field(&FP::look_y_action, "look_y_action")
            .commit();
        using FL = FlashlightComponent;
        scene::Schema<FL>("Flashlight", cat)
            .field(&FL::on, "on", {.tooltip = "Switched on when play starts"})
            .field(&FL::intensity, "intensity", {.min = 0, .max = 1e5f, .speed = 0.1f, .tooltip = "Brightness while on; 0 = the light's own intensity"})
            .field(&FL::battery, "battery", {.min = 0, .max = 36000, .speed = 1, .tooltip = "Seconds of light; 0 = never runs out"})
            .field(&FL::low_battery, "low_battery", {.min = 0, .max = 1, .speed = 0.01f, .tooltip = "Flickers below this fraction of the battery", .advanced = true})
            .field(&FL::toggle_action, "toggle_action", {.tooltip = "Input action that switches it (F by default)"})
            .field(&FL::sound, "sound", {.tooltip = "Click played on every switch", .hint = "audio"})
            .commit();
        using LF = LightFlickerComponent;
        scene::Schema<LF>("LightFlicker", cat)
            .enumeration(&LF::mode, "mode", {"candle", "broken", "pulse", "strobe"},
                         {.tooltip = "Candle or fire, a failing tube, a slow glow or a strobe"})
            .field(&LF::intensity, "intensity", {.min = 0, .max = 1e5f, .speed = 0.1f, .tooltip = "Full brightness; 0 = the light's own intensity"})
            .field(&LF::min_fraction, "min_fraction", {.min = 0, .max = 1, .speed = 0.01f, .tooltip = "Dimmest it gets (fraction of full)"})
            .field(&LF::speed, "speed", {.min = 0.01f, .max = 100, .speed = 0.01f, .tooltip = "Higher flickers faster"})
            .field(&LF::off_chance, "off_chance", {.min = 0, .max = 20, .speed = 0.01f, .tooltip = "Broken: cut-outs per second, on average", .advanced = true})
            .field(&LF::buzz_sound, "buzz_sound", {.tooltip = "Broken: played when it comes back on", .hint = "audio"})
            .commit();
        using CF = CameraFollowComponent;
        scene::Schema<CF>("CameraFollow", cat)
            .field(&CF::target, "target", {.tooltip = "Name of the entity to follow; empty = the player"})
            .field(&CF::offset, "offset", {.speed = 0.05f, .tooltip = "Where to stay, relative to the target"})
            .field(&CF::smoothing, "smoothing", {.min = 0, .max = 100, .speed = 0.1f, .tooltip = "Higher is snappier; 0 locks on"})
            .field(&CF::look_at, "look_at", {.tooltip = "3D cameras turn to look at the target"})
            .field(&CF::follow_x, "follow_x")
            .field(&CF::follow_y, "follow_y")
            .field(&CF::follow_z, "follow_z")
            .commit();
        using HP = HealthComponent;
        scene::Schema<HP>("Health", cat)
            .field(&HP::max, "max", {.min = 0.001f, .max = 1e6f, .speed = 0.1f, .tooltip = "Full health"})
            .field(&HP::current, "current", {.min = 0, .max = 1e6f, .speed = 0.1f, .tooltip = "Health at the start"})
            .field(&HP::invulnerable_time, "invulnerable_time", {.min = 0, .max = 60, .speed = 0.05f, .tooltip = "Seconds of safety after being hit"})
            .enumeration(&HP::on_death, "on_death", {"destroy", "respawn", "restart_scene", "nothing"},
                         {.tooltip = "What happens at zero health"})
            .field(&HP::blink, "blink", {.tooltip = "Flash while invulnerable"})
            .commit();
        using HZ = HazardComponent;
        scene::Schema<HZ>("Hazard", cat)
            .field(&HZ::damage, "damage", {.min = 0, .max = 1e6f, .speed = 0.1f})
            .field(&HZ::target_tag, "target_tag", {.tooltip = "Who it hurts; Player also matches movement behaviours"})
            .field(&HZ::knockback, "knockback", {.min = 0, .max = 100, .speed = 0.1f, .tooltip = "Push speed away from the hazard"})
            .field(&HZ::stompable, "stompable", {.tooltip = "Landing on top defeats it (enemies)"})
            .field(&HZ::stomp_bounce, "stomp_bounce", {.min = 0, .max = 100, .speed = 0.1f})
            .field(&HZ::destroy_on_touch, "destroy_on_touch", {.tooltip = "Disappear after hurting (falling rocks)"})
            .field(&HZ::instant_kill, "instant_kill", {.tooltip = "Pits and lava: takes all health, even right after a hit"})
            .commit();
        using CO = CollectibleComponent;
        scene::Schema<CO>("Collectible", cat)
            .enumeration(&CO::kind, "kind", {"score", "health", "item", "battery"}, {.tooltip = "What picking it up gives (Battery recharges Flashlights; amount 1 = a full battery)"})
            .field(&CO::amount, "amount", {.min = 0, .max = 1e6f, .speed = 0.1f})
            .field(&CO::item, "item", {.tooltip = "Item kind: name added to the Inventory"})
            .field(&CO::collector_tag, "collector_tag")
            .field(&CO::sound, "sound", {.tooltip = "Sound played when picked up", .hint = "audio"})
            .field(&CO::message, "message", {.tooltip = "Shown on screen when picked up (items say \"You found a ...\" when empty)"})
            .commit();
        using SP = SpawnerComponent;
        scene::Schema<SP>("Spawner", cat)
            .field(&SP::prefab, "prefab", {.tooltip = "The .vprefab to create", .hint = "prefab"})
            .field(&SP::interval, "interval", {.min = 0.01f, .max = 3600, .speed = 0.05f, .tooltip = "Seconds between spawns"})
            .field(&SP::max_alive, "max_alive", {.min = 1, .max = 10000, .tooltip = "Stops while this many are alive"})
            .field(&SP::radius, "radius", {.min = 0, .max = 1000, .speed = 0.05f, .tooltip = "Random distance from the spawner"})
            .field(&SP::spawn_on_start, "spawn_on_start")
            .commit();
        using PA = PatrolComponent;
        scene::Schema<PA>("Patrol", cat)
            .field(&PA::offset, "offset", {.speed = 0.05f, .tooltip = "How far it walks from where it starts"})
            .field(&PA::speed, "speed", {.min = 0, .max = 100, .speed = 0.05f})
            .field(&PA::wait, "wait", {.min = 0, .max = 60, .speed = 0.05f, .tooltip = "Pause at each end (s)"})
            .field(&PA::flip_sprite, "flip_sprite")
            .field(&PA::turn_at_walls, "turn_at_walls", {.tooltip = "Turn around when a wall or other solid object is in the way"})
            .field(&PA::turn_at_ledges, "turn_at_ledges", {.tooltip = "Turn around instead of walking off the edge of a platform"})
            .commit();
        using MP = MovingPlatformComponent;
        scene::Schema<MP>("MovingPlatform", cat)
            .field(&MP::offset, "offset", {.speed = 0.05f, .tooltip = "Where it travels to, from where it starts"})
            .field(&MP::speed, "speed", {.min = 0, .max = 100, .speed = 0.05f, .tooltip = "Average speed (m/s)"})
            .field(&MP::wait, "wait", {.min = 0, .max = 60, .speed = 0.05f, .tooltip = "Pause at each end (s)"})
            .field(&MP::smooth, "smooth", {.tooltip = "Slow down and speed up gently at the ends"})
            .field(&MP::once, "once", {.tooltip = "Stop at the far end instead of coming back"})
            .field(&MP::wait_for_player, "wait_for_player", {.tooltip = "Start moving when the player first stands on it"})
            .field(&MP::wait_for_trigger, "wait_for_trigger", {.tooltip = "Stay put until a Trigger (a switch) starts it"})
            .field(&MP::spin, "spin", {.min = -3600, .max = 3600, .speed = 1, .tooltip = "Turning speed in degrees per second (saws, fans)"})
            .field(&MP::player_tag, "player_tag")
            .commit();
        using CH = ChaseComponent;
        scene::Schema<CH>("Chase", cat)
            .field(&CH::target_tag, "target_tag")
            .field(&CH::detect_radius, "detect_radius", {.min = 0, .max = 1000, .speed = 0.1f, .tooltip = "Starts chasing inside this distance"})
            .field(&CH::lose_radius, "lose_radius", {.min = 0, .max = 1000, .speed = 0.1f, .tooltip = "Gives up beyond this distance"})
            .field(&CH::speed, "speed", {.min = 0, .max = 100, .speed = 0.05f})
            .field(&CH::stop_distance, "stop_distance", {.min = 0, .max = 100, .speed = 0.05f})
            .commit();
        using PR = ProjectileComponent;
        scene::Schema<PR>("Projectile", cat)
            .field(&PR::velocity, "velocity", {.speed = 0.1f, .tooltip = "m/s"})
            .field(&PR::lifetime, "lifetime", {.min = 0.01f, .max = 3600, .speed = 0.05f})
            .field(&PR::damage, "damage", {.min = 0, .max = 1e6f, .speed = 0.1f})
            .field(&PR::target_tag, "target_tag", {.tooltip = "Enemy also matches anything with a Hazard"})
            .field(&PR::destroy_on_hit, "destroy_on_hit")
            .field(&PR::stop_at_walls, "stop_at_walls", {.tooltip = "Disappear when it hits a wall or other solid object"})
            .commit();
        using SH = ShooterComponent;
        scene::Schema<SH>("Shooter", cat)
            .field(&SH::prefab, "prefab", {.tooltip = "Projectile prefab; empty = a small bullet", .hint = "prefab"})
            .field(&SH::action, "action", {.tooltip = "Input action that fires"})
            .field(&SH::automatic, "automatic", {.tooltip = "Fire on its own at the nearest target (turrets)"})
            .field(&SH::cooldown, "cooldown", {.min = 0, .max = 60, .speed = 0.01f, .tooltip = "Seconds between shots"})
            .field(&SH::speed, "speed", {.min = 0, .max = 1000, .speed = 0.1f})
            .field(&SH::damage, "damage", {.min = 0, .max = 1e6f, .speed = 0.1f})
            .field(&SH::target_tag, "target_tag")
            .field(&SH::direction, "direction", {.speed = 0.05f, .tooltip = "Used when nothing else says where it faces"})
            .field(&SH::spawn_distance, "spawn_distance", {.min = 0, .max = 100, .speed = 0.05f})
            .commit();
        scene::Schema<LifetimeComponent>("Lifetime", cat)
            .field(&LifetimeComponent::seconds, "seconds", {.min = 0, .max = 3600, .speed = 0.05f})
            .commit();
        scene::Schema<CheckpointComponent>("Checkpoint", cat)
            .field(&CheckpointComponent::player_tag, "player_tag")
            .commit();
        using GO = GoalComponent;
        scene::Schema<GO>("Goal", cat)
            .enumeration(&GO::action, "action", {"win", "next_scene", "load_scene"})
            .field(&GO::scene, "scene", {.tooltip = "Scene to load, e.g. scenes/level2.vscene", .hint = "scene"})
            .field(&GO::require_all_collectibles, "require_all_collectibles", {.tooltip = "Only opens once every coin is collected"})
            .field(&GO::player_tag, "player_tag")
            .commit();
        using JP = JumpPadComponent;
        scene::Schema<JP>("JumpPad", cat)
            .field(&JP::strength, "strength", {.min = 0, .max = 200, .speed = 0.1f, .tooltip = "Launch speed (m/s)"})
            .field(&JP::direction, "direction", {.speed = 0.01f, .tooltip = "Which way it launches; (0, 1, 0) is straight up"})
            .field(&JP::target_tag, "target_tag")
            .field(&JP::sound, "sound", {.tooltip = "Sound played on every bounce", .hint = "audio"})
            .commit();
        using TR = TriggerComponent;
        scene::Schema<TR>("Trigger", cat)
            .field(&TR::player_tag, "player_tag")
            .field(&TR::message, "message", {.tooltip = "Text shown at the bottom of the screen when the player touches it. With Press To Use, separate lines with | to make a conversation"})
            .field(&TR::message_time, "message_time", {.min = 0, .max = 600, .speed = 0.1f, .tooltip = "Seconds; 0 = while touching"})
            .field(&TR::required_item, "required_item", {.tooltip = "Item the player must carry, e.g. Key (from an Item collectible)"})
            .field(&TR::consume_item, "consume_item", {.tooltip = "Use the item up"})
            .field(&TR::locked_message, "locked_message", {.tooltip = "Shown without the item; empty = \"You need a ...\""})
            .enumeration(&TR::action, "action", {"none", "start", "remove", "win", "animate", "show", "hide"},
                         {.tooltip = "Show and Hide make the target and everything under it appear or disappear"})
            .field(&TR::target, "target", {.tooltip = "Name of the object to start, remove, animate, show or hide; empty = this object"})
            .field(&TR::sound, "sound", {.tooltip = "Audio clip played when it fires", .hint = "audio"})
            .field(&TR::once, "once", {.tooltip = "Only the first time"})
            .field(&TR::press_to_use, "press_to_use", {.tooltip = "Wait for the Interact control (E) while the player touches it"})
            .field(&TR::prompt, "prompt", {.tooltip = "Shown while waiting for the press; empty = \"Press E\""})
            .field(&TR::animation, "animation", {.tooltip = "Animate: clip played on the target, e.g. Open"})
            .field(&TR::animation_back, "animation_back",
                   {.tooltip = "Animate: clip played on every second use, e.g. Close; empty = play Animation every time"})
            .field(&TR::passable_when_open, "passable_when_open",
                   {.tooltip = "Animate: the target's colliders let the player through while it is open"})
            .commit();
        using CV = ConversationComponent;
        scene::Schema<CV>("Conversation", cat)
            .field(&CV::dialogue, "dialogue", {.tooltip = "Screenplay (.vdlg) to play, e.g. dialogue/guard.vdlg", .hint = "dialogue"})
            .field(&CV::script, "script",
                   {.tooltip = "The screenplay written here instead of a file: one line per row, e.g. Guard (smile): Hello! then * Bye -> END"})
            .field(&CV::start, "start", {.tooltip = "Section to start at (# name); empty = the first"})
            .field(&CV::speakers, "speakers", {.tooltip = "When speaker names differ from object names: Guard=Gate Guard; You=Player"})
            .field(&CV::player_tag, "player_tag")
            .field(&CV::range, "range", {.min = 0, .max = 100, .speed = 0.05f, .tooltip = "Talking distance (m)"})
            .field(&CV::press_to_talk, "press_to_talk", {.tooltip = "Wait for Interact (E); off = start on coming close"})
            .field(&CV::once, "once", {.tooltip = "Only the first conversation"})
            .field(&CV::prompt, "prompt", {.tooltip = "Shown when close; empty = \"Press E to talk\""})
            .field(&CV::text_speed, "text_speed", {.min = 0, .max = 2000, .speed = 1, .tooltip = "Characters per second; 0 = whole line at once"})
            .field(&CV::auto_advance, "auto_advance",
                   {.min = 0, .max = 600, .speed = 0.05f, .tooltip = "Seconds a typed-out line stays before the next follows by itself; 0 = wait for Interact (E). Choices always wait"})
            .field(&CV::lip_sync, "lip_sync", {.tooltip = "Speakers move their mouths with the words"})
            .field(&CV::expressions, "expressions", {.tooltip = "Speakers' faces follow the line's emotion (smile, frown, surprise)"})
            .field(&CV::sound, "sound", {.tooltip = "Played when each line appears", .hint = "audio"})
            .field(&CV::gaze, "gaze", {.tooltip = "Participants with Eyes look at whoever is speaking"})
            .field(&CV::lock_player, "lock_player", {.tooltip = "The player cannot move, look or act while talking"})
            .field(&CV::box, "box",
                   {.tooltip = "Name of your own UI element to show the conversation in (children named Speaker, Text, "
                               "Choice 1-6 and Hint); empty = the built-in box",
                    .advanced = true})
            .commit();
        using IN = InteractableComponent;
        scene::Schema<IN>("Interactable", cat)
            .field(&IN::enabled, "enabled", {.tooltip = "Off: players cannot use it (scripts switch it on and off)"})
            .field(&IN::prompt, "prompt", {.tooltip = "Shown while the player can use it; {key} becomes the key; empty = \"Press E to interact\""})
            .field(&IN::player_tag, "player_tag")
            .field(&IN::range, "range", {.min = 0, .max = 100, .speed = 0.05f, .tooltip = "Reach (m) between this object's bounds and the player's"})
            .field(&IN::max_angle, "max_angle",
                   {.min = 0, .max = 180, .speed = 0.5f, .tooltip = "Degrees from where the player looks or faces; 0 = any direction", .hint = "degrees"})
            .field(&IN::hold_time, "hold_time", {.min = 0, .max = 60, .speed = 0.05f, .tooltip = "Seconds Interact must be held; 0 = a press"})
            .field(&IN::cooldown, "cooldown", {.min = 0, .max = 3600, .speed = 0.05f, .tooltip = "Seconds before it can be used again"})
            .field(&IN::once, "once", {.tooltip = "Only the first use"})
            .field(&IN::priority, "priority", {.min = -1000, .max = 1000, .tooltip = "Higher wins when several are in reach", .advanced = true})
            .field(&IN::action, "action", {.tooltip = "Input action that uses it (Project Settings > Input)", .advanced = true})
            .field(&IN::sound, "sound", {.tooltip = "Audio clip played on every use", .hint = "audio"})
            .field(&IN::show_prompt, "show_prompt", {.tooltip = "Show the prompt at the bottom of the screen"})
            .field(&IN::line_of_sight, "line_of_sight", {.tooltip = "Walls and other colliders between the player and it hide it (triggers do not)"})
            .field(&IN::highlight, "highlight", {.min = 0, .max = 1, .speed = 0.01f, .tooltip = "How far its tint moves towards Highlight Color while the player can use it; 0 = none"})
            .field(&IN::highlight_color, "highlight_color")
            .field(&IN::uses, "uses", {.min = 0, .max = 1e9f, .tooltip = "Times it has been used (saved with the game)", .advanced = true})
            .commit();
        using GR = GameRulesComponent;
        scene::Schema<GR>("GameRules", cat)
            .field(&GR::score_to_win, "score_to_win", {.min = 0, .max = 1e9f, .speed = 1, .tooltip = "0 = no score goal"})
            .field(&GR::lives, "lives", {.min = 0, .max = 1000, .tooltip = "0 = unlimited"})
            .field(&GR::time_limit, "time_limit", {.min = 0, .max = 86400, .speed = 1, .tooltip = "Seconds; 0 = no limit"})
            .field(&GR::show_hud, "show_hud", {.tooltip = "Show score, lives and time on screen"})
            .field(&GR::restart_on_game_over, "restart_on_game_over")
            .field(&GR::restart_delay, "restart_delay", {.min = 0, .max = 60, .speed = 0.05f})
            .field(&GR::win_message, "win_message")
            .field(&GR::lose_message, "lose_message")
            .field(&GR::carry_over, "carry_over",
                   {.tooltip = "Keep score, lives and time when a Goal or a script loads the next level"})
            .field(&GR::allow_pause, "allow_pause", {.tooltip = "Escape or the gamepad's Start button pauses and resumes"})
            .field(&GR::pause_message, "pause_message")
            .field(&GR::title, "title", {.tooltip = "A title screen shown before the game starts; empty = start straight away"})
            .field(&GR::start_prompt, "start_prompt", {.tooltip = "Under the title; empty = \"Press Space to start\""})
            .field(&GR::health_bar, "health_bar", {.tooltip = "Show the player's health as a bar under the lives"})
            .field(&GR::keep_best_score, "keep_best_score", {.tooltip = "Save the best score on the player's computer and show it next to the score"})
            .commit();
    });
}

namespace detail {

namespace {

constexpr const char* kHudName = "HUD (GameRules)";

struct Box {
    Vec3 c;
    Vec3 h;
    bool flat{false}; // 2D: compare X and Y only
};

Vec3 abs3(Vec3 v) { return {std::fabs(v.x), std::fabs(v.y), std::fabs(v.z)}; }

Vec3 world_pos(Scene& s, Entity e) {
    if (s.parent(e).is_null()) {
        if (const auto* t = s.world().get<Transform>(e)) return t->position;
    }
    if (const auto* w = s.world().get<scene::WorldTransform>(e)) return w->matrix[3].xyz();
    if (const auto* t = s.world().get<Transform>(e)) return t->position;
    return {};
}

// Moves `e` so its world position becomes `p` (root entities and children of unrotated parents).
void set_world_pos(Scene& s, Entity e, Vec3 p) {
    auto* t = s.world().get<Transform>(e);
    if (!t) return;
    const Vec3 delta = p - world_pos(s, e);
    t->position += delta;
}

bool is_2d(Scene& s, Entity e) {
    auto& w = s.world();
    return w.has<scene::SpriteComponent>(e) || w.has<physics::Collider2DComponent>(e) ||
           w.has<physics::CharacterController2DComponent>(e) || w.has<physics::RigidBody2DComponent>(e);
}

// The entity's world rotation and scale (the upper 3x3 of its world matrix), from the same
// source world_pos reads: the Transform for roots, the propagated WorldTransform for children.
math::Mat4 world_linear(Scene& s, Entity e) {
    math::Mat4 m;
    if (s.parent(e).is_null()) {
        if (const auto* t = s.world().get<Transform>(e)) m = t->matrix();
    } else if (const auto* wt = s.world().get<scene::WorldTransform>(e)) {
        m = wt->matrix;
    } else {
        m = s.world_matrix(e);
    }
    m[3] = {0, 0, 0, 1};
    return m;
}

// Half extents of the world AABB around a local box with half extents `h` under `m` (issue #31).
Vec3 rotated_half(const math::Mat4& m, Vec3 h) {
    const auto row = [&](int i) {
        return std::fabs(m[0][i]) * h.x + std::fabs(m[1][i]) * h.y + std::fabs(m[2][i]) * h.z;
    };
    return {row(0), row(1), row(2)};
}

Vec3 column_length(const math::Mat4& m) {
    return {math::length(m[0].xyz()), math::length(m[1].xyz()), math::length(m[2].xyz())};
}

Box bounds_of(Scene& s, Entity e) {
    auto& w = s.world();
    Box b;
    const Vec3 p = world_pos(s, e);
    const auto* t = w.get<Transform>(e);
    const Vec3 sc = t ? abs3(t->scale) : Vec3{1, 1, 1};
    b.c = p;
    if (const auto* c = w.get<physics::CharacterController2DComponent>(e)) {
        b.h = {c->size.x * 0.5f * sc.x, c->size.y * 0.5f * sc.y, 0.5f};
        b.flat = true;
    } else if (const auto* c2 = w.get<physics::Collider2DComponent>(e)) {
        Vec2 half{c2->size.x * 0.5f, c2->size.y * 0.5f};
        Vec2 center = c2->offset;
        using S = physics::Collider2DComponent::Shape;
        if (c2->shape == S::Circle) half = {c2->radius, c2->radius};
        if ((c2->shape == S::Polygon || c2->shape == S::Chain) && !c2->points.empty()) {
            Vec2 lo = c2->points[0], hi = c2->points[0];
            for (const Vec2 q : c2->points) {
                lo = {std::min(lo.x, q.x), std::min(lo.y, q.y)};
                hi = {std::max(hi.x, q.x), std::max(hi.y, q.y)};
            }
            half = (hi - lo) * 0.5f;
            center = center + (lo + hi) * 0.5f;
        }
        const math::Mat4 m = world_linear(s, e); // z rotation and world scale
        const Vec3 off = m.transform_vector({center.x, center.y, 0});
        const Vec3 hh = rotated_half(m, {half.x, half.y, 0});
        b.c = p + Vec3{off.x, off.y, 0};
        b.h = {hh.x, hh.y, 0.5f};
        b.flat = true;
    } else if (const auto* cc = w.get<physics::CharacterControllerComponent>(e)) {
        // The controller stays upright: world scale, no rotation.
        const Vec3 ws = column_length(world_linear(s, e));
        b.c = p + Vec3{0, cc->height * 0.5f * ws.y, 0};
        b.h = {cc->radius * ws.x, cc->height * 0.5f * ws.y, cc->radius * ws.z};
    } else if (const auto* col = w.get<physics::ColliderComponent>(e)) {
        using S = physics::ColliderComponent::Shape;
        Vec3 half = col->size * 0.5f;
        if (col->shape == S::Sphere) half = Vec3{col->radius};
        else if (col->shape == S::Capsule || col->shape == S::Cylinder)
            half = {col->radius, std::max(col->height * 0.5f, col->radius), col->radius};
        else if (col->shape == S::Convex || col->shape == S::Mesh) half = Vec3{0.5f};
        // The collider turns and scales with the entity like the physics shape does (issue #31):
        // the offset is local, and the box is the world AABB around the rotated box.
        const math::Mat4 m = world_linear(s, e);
        b.c = p + m.transform_vector(col->offset);
        b.h = rotated_half(m, half);
    } else if (const auto* sp = w.get<scene::SpriteComponent>(e)) {
        const Vec2 size{sp->size.x * sc.x, sp->size.y * sc.y};
        b.c = p + Vec3{(0.5f - sp->pivot.x) * size.x, (0.5f - sp->pivot.y) * size.y, 0};
        b.h = {size.x * 0.5f, size.y * 0.5f, 0.5f};
        b.flat = true;
    } else {
        b.h = sc * 0.5f;
        b.flat = is_2d(s, e);
    }
    return b;
}

bool overlaps(const Box& a, const Box& b) {
    const bool flat = a.flat || b.flat;
    if (std::fabs(a.c.x - b.c.x) > a.h.x + b.h.x) return false;
    if (std::fabs(a.c.y - b.c.y) > a.h.y + b.h.y) return false;
    if (!flat && std::fabs(a.c.z - b.c.z) > a.h.z + b.h.z) return false;
    return true;
}

bool player_controlled(Scene& s, Entity e) {
    return s.world().has<PlatformerMovementComponent>(e) || s.world().has<TopDownMovementComponent>(e) ||
           s.world().has<FirstPersonMovementComponent>(e);
}

// Entities matching `tag`, cached for the pass.
struct TagCache {
    Scene& s;
    std::unordered_map<std::string, std::vector<Entity>> by_tag;
    const std::vector<Entity>& get(const std::string& tag) {
        auto it = by_tag.find(tag);
        if (it != by_tag.end()) return it->second;
        std::vector<Entity> out;
        if (!tag.empty()) out = gameplay::find_tagged(s, tag);
        auto add = [&](Entity e) {
            if (std::find(out.begin(), out.end(), e) == out.end()) out.push_back(e);
        };
        if (tag == "Player" || tag.empty()) {
            s.world().each<PlatformerMovementComponent>([&](Entity e, PlatformerMovementComponent&) { add(e); });
            s.world().each<TopDownMovementComponent>([&](Entity e, TopDownMovementComponent&) { add(e); });
            s.world().each<FirstPersonMovementComponent>([&](Entity e, FirstPersonMovementComponent&) { add(e); });
        }
        if (tag == "Enemy" || tag.empty())
            s.world().each<HazardComponent>([&](Entity e, HazardComponent&) {
                if (!player_controlled(s, e)) add(e);
            });
        if (tag.empty()) s.world().each<HealthComponent>([&](Entity e, HealthComponent&) { add(e); });
        return by_tag.emplace(tag, std::move(out)).first->second;
    }
};

// Solid scenery for wall and ledge tests: colliders that block movement and belong to no actor
// (characters, pickups, hazards, projectiles and other behaviour-driven entities are skipped).
struct Solid {
    Entity e;
    Box box;
    bool one_way{false}; // stands on it, walks and shoots through it
};

bool is_actor(Scene& s, Entity e) {
    auto& w = s.world();
    return w.has<physics::CharacterController2DComponent>(e) || w.has<physics::CharacterControllerComponent>(e) ||
           w.has<HealthComponent>(e) || w.has<HazardComponent>(e) || w.has<CollectibleComponent>(e) ||
           w.has<ProjectileComponent>(e) || w.has<PatrolComponent>(e) || w.has<ChaseComponent>(e) ||
           w.has<CheckpointComponent>(e) || w.has<GoalComponent>(e) || player_controlled(s, e) ||
           (w.has<MovingPlatformComponent>(e) && w.has<HazardComponent>(e));
}

std::vector<Solid> gather_solids(Scene& s) {
    std::vector<Solid> out;
    s.world().each<physics::Collider2DComponent>([&](Entity e, physics::Collider2DComponent& c) {
        if (!c.is_trigger) out.push_back({e, {}, c.one_way});
    });
    s.world().each<physics::ColliderComponent>([&](Entity e, physics::ColliderComponent& c) {
        if (!c.is_trigger) out.push_back({e, {}, false});
    });
    std::erase_if(out, [&](const Solid& so) { return is_actor(s, so.e); });
    for (Solid& so : out) so.box = bounds_of(s, so.e);
    return out;
}

// hits_solid refined by the real collider shapes (ADR-1379): a solid whose bounds overlap `b`
// counts only if the physics world also finds its shape inside `b`, so a sloped, round or rotated
// wall is met where it is rather than where its box is. Solids without a body keep the box test.
bool hits_solid(Scene& s, physics::PhysicsWorld* pw, const std::vector<Solid>& solids, const Box& b, Entity self,
                bool include_one_way) {
    std::optional<std::vector<Entity>> inside;
    for (const Solid& so : solids) {
        if (so.e == self || (!include_one_way && so.one_way) || !overlaps(b, so.box)) continue;
        if (!pw) return true;
        Entity body = so.e; // a collider on a child belongs to its ancestor's compound body
        for (int depth = 0; depth < 16 && !body.is_null() && !pw->has_body(body); ++depth) body = s.parent(body);
        if (body.is_null() || !pw->has_body(body)) return true;
        if (!inside) inside = b.flat ? pw->overlap_box_2d({b.c.x, b.c.y}, {b.h.x, b.h.y}) : pw->overlap_box(b.c, b.h);
        if (std::find(inside->begin(), inside->end(), body) != inside->end()) return true;
    }
    return false;
}

float approach(float v, float target, float step) {
    if (v < target) return std::min(v + step, target);
    return std::max(v - step, target);
}
Vec3 approach(Vec3 v, Vec3 target, float step) {
    const Vec3 d = target - v;
    const float len = math::length(d);
    if (len <= step || len <= 0) return target;
    return v + d * (step / len);
}

const gameplay::InputSource* input_for(ScriptHost::Impl& h, Entity e) {
    h.route(e);
    return h.input;
}
// The player's input even while a conversation holds it (the dialogue box's own keys).
const gameplay::InputSource* dialogue_input(ScriptHost::Impl& h, Entity e) {
    h.unlocked_read = true;
    h.route(e);
    h.unlocked_read = false;
    return h.input;
}
float action_value(ScriptHost::Impl& h, const gameplay::InputSource* in, std::string_view name) {
    const auto* a = h.options.input_map.find(name);
    return a ? gameplay::InputMap::value(in, *a) : 0.0f;
}
bool action_pressed(ScriptHost::Impl& h, const gameplay::InputSource* in, std::string_view name) {
    const auto* a = h.options.input_map.find(name);
    return a && gameplay::InputMap::pressed(in, *a);
}
bool action_released(ScriptHost::Impl& h, const gameplay::InputSource* in, std::string_view name) {
    const auto* a = h.options.input_map.find(name);
    return a && gameplay::InputMap::released(in, *a);
}

float random01(ScriptHost::Impl& h) {
    // SplitMix64: deterministic so captures and replays repeat spawns.
    std::uint64_t z = (h.behaviours.rng += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    z ^= z >> 31;
    return static_cast<float>(z >> 40) / static_cast<float>(1ull << 24);
}

void warn_once(ScriptHost::Impl& h, Entity e, std::string message) {
    if (h.behaviours.warned.emplace(e.bits(), true).second) h.report(std::move(message));
}

std::string name_of(Scene& s, Entity e) {
    if (const auto* n = s.world().get<scene::Name>(e)) return n->value;
    return "entity";
}

bool has_character(physics::PhysicsWorld* pw, Entity e) { return pw && pw->character_state(e).valid; }

// Touch between two behaviour entities (ADR-1376): their bounds (already grown by the caller's
// reach) must overlap, and when both have 3D bodies their real collider shapes must also come
// within `margin` (plus a little for the character controller's skin), so a round pickup, a
// rotated hazard or a sloped trigger is touched by its shape rather than its box.
bool touches(Scene& s, physics::PhysicsWorld* pw, Entity a, const Box& abox, Entity b, const Box& bbox, float margin = 0) {
    if (!overlaps(abox, bbox)) return false;
    if (!pw) return true;
    const std::optional<bool> exact = pw->touching(s, a, b, margin + 0.05f);
    return exact.value_or(true);
}

Entity rules_entity(Scene& s) {
    Entity found;
    s.world().each<GameRulesComponent>([&](Entity e, GameRulesComponent&) {
        if (found.is_null()) found = e;
    });
    return found;
}

std::string format_time(float seconds) {
    const int t = math::ceil_to_int(seconds, 0, 2147483647); // ADR-1334: infinite or huge timers saturate
    return std::format("{}:{:02}", t / 60, t % 60);
}
std::string format_number(float v) {
    if (std::fabs(v - std::round(v)) < 1e-4f) return std::format("{}", static_cast<long long>(std::llround(v)));
    return std::format("{:.1f}", v);
}

// ---- game flow ----------------------------------------------------------------------------------

void ensure_start_snapshot(ScriptHost::Impl& h, Scene& s) {
    if (h.behaviours.has_start) return;
    h.behaviours.has_start = true;
    h.behaviours.start_doc = s.save();
}

} // namespace

void behaviours_carry_for_load(ScriptHost::Impl& h, Scene& s, CarryMode mode) {
    h.behaviours.carry.reset();
    if (mode == CarryMode::Fresh) return;
    const Entity r = rules_entity(s);
    if (r.is_null()) return;
    const auto* g = s.world().get<GameRulesComponent>(r);
    if (!g->carry_over || !g->initialised) return;
    if (mode == CarryMode::Restart) { // as the GameRules restart: the entry score, fresh lives
        h.behaviours.carry = h.behaviours.entry;
        if (h.behaviours.carry) h.behaviours.carry->lives_left = 0;
        return;
    }
    h.behaviours.carry = ScriptHost::Impl::Behaviours::Carry{g->score, g->lives_left, g->elapsed};
}

namespace {

void request_restart(ScriptHost::Impl& h) {
    if (h.pending_scene || !h.behaviours.has_start) return;
    h.pending_restore.reset();
    h.pending_scene = ScriptHost::Impl::SceneRequest{h.current_scene, h.behaviours.start_doc, h.scene_params};
    h.behaviours.carry = h.behaviours.entry;
    if (h.behaviours.carry) h.behaviours.carry->lives_left = 0; // a fresh set of lives
}

void request_scene(ScriptHost::Impl& h, Scene& s, Entity from, const std::string& path) {
    auto doc = read_scene(h, path);
    if (!doc) {
        warn_once(h, from, std::format("Goal: cannot load scene '{}': {}", path, doc.error().message));
        return;
    }
    h.pending_restore.reset();
    h.pending_scene = ScriptHost::Impl::SceneRequest{path, std::move(*doc), Value::object()};
    behaviours_carry_for_load(h, s);
}

void end_game(Scene& s, Entity rules, bool won) {
    auto* r = s.world().get<GameRulesComponent>(rules);
    if (!r || r->state != GameState::Playing) return;
    r->state = won ? GameState::Won : GameState::Lost;
    r->end_timer = 0;
    Value p = Value::object();
    p.set("score", r->score);
    gameplay::emit_event(s, won ? "game_won" : "game_lost", std::move(p), rules);
}

bool playing(Scene& s) {
    const Entity r = rules_entity(s);
    if (r.is_null()) return true;
    const auto* g = s.world().get<GameRulesComponent>(r);
    return !g || g->state == GameState::Playing;
}

void add_score(Scene& s, float amount) {
    const Entity r = rules_entity(s);
    auto* g = r.is_null() ? nullptr : s.world().get<GameRulesComponent>(r);
    if (!g) return;
    g->score += amount;
    Value p = Value::object();
    p.set("score", g->score);
    gameplay::emit_event(s, "score_changed", std::move(p), r);
}

void respawn(Scene& s, physics::PhysicsWorld* pw, Entity e) {
    auto* hp = s.world().get<HealthComponent>(e);
    if (!hp) return;
    hp->current = hp->max;
    hp->dead = false;
    hp->invulnerable = hp->invulnerable_time;
    const Vec3 at = hp->respawn_point;
    set_world_pos(s, e, at);
    if (pw && pw->has_body(e)) pw->set_linear_velocity(e, {});
    if (has_character(pw, e)) pw->move_character(e, {});
    if (auto* pm = s.world().get<PlatformerMovementComponent>(e)) {
        pm->velocity_x = 0;
        pm->jumps_used = 0;
    }
    if (auto* td = s.world().get<TopDownMovementComponent>(e)) td->velocity = {};
    if (auto* fp = s.world().get<FirstPersonMovementComponent>(e)) fp->velocity = {};
}

void die(ScriptHost::Impl& h, Scene& s, physics::PhysicsWorld* pw, Entity e, std::vector<Entity>& doomed) {
    auto* hp = s.world().get<HealthComponent>(e);
    if (!hp || hp->dead) return;
    hp->dead = true;
    const DeathAction action = hp->on_death;
    gameplay::emit_event(s, "died", Value::object(), e, e);
    const bool player = player_controlled(s, e) || gameplay::has_tag(s, e, "Player");
    if (player) {
        const Entity r = rules_entity(s);
        if (auto* g = r.is_null() ? nullptr : s.world().get<GameRulesComponent>(r); g && g->lives > 0) {
            g->lives_left = g->lives_left > 0 ? g->lives_left - 1 : 0;
            Value p = Value::object();
            p.set("lives", g->lives_left);
            gameplay::emit_event(s, "life_lost", std::move(p), r);
            if (g->lives_left == 0) {
                end_game(s, r, false);
                if (action == DeathAction::Destroy) doomed.push_back(e);
                return;
            }
        }
    }
    switch (action) {
        case DeathAction::Destroy: doomed.push_back(e); break;
        case DeathAction::Respawn: respawn(s, pw, e); break;
        case DeathAction::RestartScene: request_restart(h); break;
        case DeathAction::Nothing: break;
    }
}

// Returns true when the hit landed (not invulnerable, not already dead).
bool damage(ScriptHost::Impl& h, Scene& s, physics::PhysicsWorld* pw, Entity target, float amount, Entity source,
            std::vector<Entity>& doomed) {
    auto* hp = s.world().get<HealthComponent>(target);
    if (!hp || hp->dead || hp->invulnerable > 0 || amount <= 0) return false;
    hp->current = std::max(0.0f, hp->current - amount);
    hp->invulnerable = hp->invulnerable_time;
    const float now = hp->current;
    Value p = Value::object();
    p.set("amount", amount);
    p.set("health", now);
    gameplay::emit_event(s, "damaged", std::move(p), source, target);
    if (now <= 0) die(h, s, pw, target, doomed);
    return true;
}

// ---- movement (fixed step) ------------------------------------------------------------------------

void ensure_controllers(Scene& s) {
    std::vector<std::pair<Entity, bool>> need; // entity, top-down
    auto& w = s.world();
    w.each<PlatformerMovementComponent>([&](Entity e, PlatformerMovementComponent&) {
        if (!w.has<physics::CharacterController2DComponent>(e) && !w.has<physics::CharacterControllerComponent>(e))
            need.emplace_back(e, false);
    });
    w.each<TopDownMovementComponent>([&](Entity e, TopDownMovementComponent&) {
        if (!w.has<physics::CharacterController2DComponent>(e) && !w.has<physics::CharacterControllerComponent>(e))
            need.emplace_back(e, true);
    });
    std::vector<Entity> walkers; // first person is always 3D
    w.each<FirstPersonMovementComponent>([&](Entity e, FirstPersonMovementComponent&) {
        if (!w.has<physics::CharacterControllerComponent>(e)) walkers.push_back(e);
    });
    for (const Entity e : walkers) w.add<physics::CharacterControllerComponent>(e);
    for (const auto& [e, top_down] : need) {
        if (is_2d(s, e)) {
            physics::CharacterController2DComponent c;
            if (const auto* sp = w.get<scene::SpriteComponent>(e)) c.size = {sp->size.x * 0.8f, sp->size.y * 0.95f};
            c.top_down = top_down;
            w.add<physics::CharacterController2DComponent>(e, c);
        } else {
            w.add<physics::CharacterControllerComponent>(e);
        }
    }
    std::vector<Entity> flat;
    w.each<TopDownMovementComponent, physics::CharacterController2DComponent>(
        [&](Entity e, TopDownMovementComponent&, physics::CharacterController2DComponent& c) {
            if (!c.top_down) flat.push_back(e);
        });
    for (const Entity e : flat) w.get<physics::CharacterController2DComponent>(e)->top_down = true;
}

// Animated characters: movement behaviours feed the first Animator on the entity or below it
// with the parameters the starter characters' controller uses: "speed" (m/s along the ground),
// "grounded" (true until 0.15 s in the air, so step edges are not falls) and a "jump" trigger.
// Controllers without those parameters ignore them.
Entity animator_of(Scene& s, Entity e) {
    std::vector<Entity> layer{e};
    for (int depth = 0; depth < 5 && !layer.empty(); ++depth) {
        std::vector<Entity> next;
        for (const Entity x : layer) {
            if (s.world().has<animation::AnimatorComponent>(x)) return x;
            for (const Entity c : s.children(x)) next.push_back(c);
        }
        layer = std::move(next);
    }
    return {};
}

void animate(Scene& s, Entity e, float speed, float air_time, bool jumped) {
    auto* sys = animation::system_of(s);
    if (!sys) return;
    const Entity a = animator_of(s, e);
    if (a.is_null()) return;
    (void)sys->set_parameter(s, a, "speed", speed);
    (void)sys->set_parameter(s, a, "grounded", air_time < 0.15f ? 1.0f : 0.0f);
    if (jumped) (void)sys->set_trigger(s, a, "jump");
}

void face_sprite(Scene& s, Entity e, float dir) {
    if (auto* sp = s.world().get<scene::SpriteComponent>(e); sp && dir != 0) sp->flip_x = dir < 0;
}

void platformer_step(ScriptHost::Impl& h, Scene& s, physics::PhysicsWorld* pw, Entity e, float dt, bool active) {
    const gameplay::InputSource* in = active ? input_for(h, e) : nullptr;
    auto* m = s.world().get<PlatformerMovementComponent>(e);
    if (!m) return;
    const float axis = math::clamp(action_value(h, in, m->move_action), -1, 1);
    const float target = axis * m->speed;
    const bool turning = axis != 0 && m->velocity_x != 0 && (axis > 0) != (m->velocity_x > 0);
    const float rate = std::fabs(axis) > 0.01f ? m->acceleration + (turning ? m->deceleration : 0) : m->deceleration;
    m->velocity_x = approach(m->velocity_x, target, rate * dt);
    if (axis > 0.01f) m->facing = 1;
    else if (axis < -0.01f) m->facing = -1;
    const bool flat = s.world().has<physics::CharacterController2DComponent>(e);
    const float depth = (!flat && m->depth_movement) ? -action_value(h, in, m->down_action) * m->speed : 0.0f;
    m->buffer = std::max(0.0f, m->buffer - dt);

    bool jumped = false;
    if (has_character(pw, e)) {
        const physics::CharacterState st = pw->character_state(e);
        m->air_time = st.grounded ? 0.0f : m->air_time + dt;
        if (st.grounded && st.velocity.y <= 0.01f) {
            m->coyote = m->coyote_time;
            m->jumps_used = 0;
            m->jump_cut_ready = false;
        } else {
            m->coyote = std::max(0.0f, m->coyote - dt);
            if (m->jumps_used == 0 && m->coyote <= 0) m->jumps_used = 1; // walked off: the ground jump is gone
        }
        Vec3 vel = st.velocity;
        if (m->buffer > 0 && flat && st.grounded && action_value(h, in, m->down_action) < -0.5f &&
            pw->drop_through(e, 0.3f)) {
            m->buffer = 0;
        }
        if (m->buffer > 0 && m->max_jumps > 0) {
            const bool ground_jump = m->jumps_used == 0 && (st.grounded || m->coyote > 0);
            if (ground_jump || m->jumps_used < m->max_jumps) {
                if (!(st.grounded && pw->jump_character(e, m->jump_speed))) {
                    vel.y = m->jump_speed;
                    pw->set_linear_velocity(e, vel);
                }
                m->jumps_used = ground_jump ? 1 : m->jumps_used + 1;
                jumped = true;
                if (!m->jump_sound.empty())
                    if (auto* a = audio::engine_of(s)) {
                        if (auto played = a->play_one_shot(m->jump_sound); !played)
                            warn_once(h, e, std::format("PlatformerMovement jump sound '{}': {}", m->jump_sound, played.error().message));
                        m = s.world().get<PlatformerMovementComponent>(e);
                    }
                m->coyote = 0;
                m->buffer = 0;
                m->jump_held = true;
                m->jump_cut_ready = m->variable_jump;
            }
        }
        if (m->jump_cut_ready && !m->jump_held) {
            m->jump_cut_ready = false;
            if (vel.y > 0) {
                vel.y *= 0.5f;
                pw->set_linear_velocity(e, vel);
            }
        }
        pw->move_character(e, {m->velocity_x, 0, depth});
    } else if (!pw) {
        // No physics in this run: slide the transform so the scene still responds to input.
        if (auto* t = s.world().get<Transform>(e)) t->position += Vec3{m->velocity_x * dt, 0, depth * dt};
    }
    const float ground_speed = std::sqrt(m->velocity_x * m->velocity_x + depth * depth);
    const float air = m->air_time;
    if (m->flip_sprite) face_sprite(s, e, m->facing);
    if (!flat) animate(s, e, ground_speed, air, jumped);
}

Vec3 camera_forward(Scene& s) {
    Vec3 f{0, 0, -1};
    bool found = false;
    s.world().each<scene::CameraComponent, Transform>([&](Entity, scene::CameraComponent& c, Transform& t) {
        if (found || !c.primary) return;
        found = true;
        f = t.rotation.rotate({0, 0, -1});
    });
    f.y = 0;
    const float len = math::length(f);
    return len > 1e-3f ? f / len : Vec3{0, 0, -1};
}

void top_down_step(ScriptHost::Impl& h, Scene& s, physics::PhysicsWorld* pw, Entity e, float dt, bool active) {
    const gameplay::InputSource* in = active ? input_for(h, e) : nullptr;
    const bool flat = is_2d(s, e);
    const Vec3 cam = flat ? Vec3{} : camera_forward(s);
    auto* m = s.world().get<TopDownMovementComponent>(e);
    if (!m) return;
    Vec2 stick{action_value(h, in, m->move_x_action), action_value(h, in, m->move_y_action)};
    if (math::length(stick) > 1) stick = math::normalize(stick);
    Vec3 dir;
    if (flat) {
        dir = {stick.x, stick.y, 0};
    } else if (m->camera_relative) {
        const Vec3 right{-cam.z, 0, cam.x};
        dir = right * stick.x + cam * stick.y;
    } else {
        dir = {stick.x, 0, -stick.y};
    }
    const bool moving = math::length(dir) > 0.01f;
    m->velocity = approach(m->velocity, dir * m->speed, (moving ? m->acceleration : m->deceleration) * dt);
    if (moving) m->facing = math::normalize(dir);
    const Vec3 vel = m->velocity;
    const Vec3 facing = m->facing;
    const bool face = m->face_movement;
    const float jump_speed = m->jump_speed;
    const bool jump = !flat && jump_speed > 0 && action_pressed(h, in, m->jump_action);
    bool jumped = false;
    float air = 0;
    if (has_character(pw, e)) {
        const bool grounded = pw->character_state(e).grounded;
        m->air_time = grounded ? 0.0f : m->air_time + dt;
        air = m->air_time;
        pw->move_character(e, vel);
        if (jump) jumped = pw->jump_character(e, jump_speed);
    } else if (!pw) {
        if (auto* t = s.world().get<Transform>(e)) t->position += vel * dt;
    }
    if (!flat) animate(s, e, math::length(Vec3{vel.x, 0, vel.z}), air, jumped);
    if (face && moving) {
        if (flat) {
            face_sprite(s, e, facing.x > 0.01f ? 1.0f : (facing.x < -0.01f ? -1.0f : 0.0f));
        } else if (auto* t = s.world().get<Transform>(e)) {
            t->rotation = math::Quat::axis_angle({0, 1, 0}, std::atan2(-facing.x, -facing.z));
        }
    }
}

// ---- first person (ADR-0343) ----------------------------------------------------------------

constexpr float kDegToRad = 0.017453292519943295f;

bool action_down(ScriptHost::Impl& h, const gameplay::InputSource* in, std::string_view name) {
    const auto* a = h.options.input_map.find(name);
    return a && gameplay::InputMap::down(in, *a);
}

// The camera a first-person body looks through: its first child (or grandchild) with a Camera,
// else the primary camera when that is a root entity (it is then moved to the eyes).
Entity first_person_camera(Scene& s, Entity body, bool& is_child) {
    is_child = true;
    for (const Entity c : s.children(body)) {
        if (s.world().has<scene::CameraComponent>(c)) return c;
        for (const Entity g : s.children(c))
            if (s.world().has<scene::CameraComponent>(g)) return g;
    }
    is_child = false;
    Entity found;
    s.world().each<scene::CameraComponent>([&](Entity e, scene::CameraComponent& c) {
        if (found.is_null() && c.primary && s.parent(e).is_null()) found = e;
    });
    return found;
}

struct BodyFit;
float body_eye_scale(Scene& s, Entity e);

void first_person_init(Scene& s, Entity e, FirstPersonMovementComponent& m) {
    if (m.initialised) return;
    m.initialised = true;
    if (const auto* t = s.world().get<Transform>(e)) m.yaw = math::to_euler(t->rotation).y / kDegToRad;
    m.eye = m.eye_height * body_eye_scale(s, e); // ADR-1591: a reshaped body's eyes start at its height
}

// Turns the body and places the camera. Runs every frame so the view follows the mouse smoothly.
void first_person_pose(Scene& s, Entity e, const FirstPersonMovementComponent& m) {
    if (auto* t = s.world().get<Transform>(e)) t->rotation = math::Quat::axis_angle({0, 1, 0}, m.yaw * kDegToRad);
    bool child = true;
    const Entity cam = first_person_camera(s, e, child);
    if (cam.is_null()) return;
    const float ground = math::length(Vec3{m.velocity.x, 0, m.velocity.z});
    const float walk = m.speed > 0.01f ? math::clamp(ground / m.speed, 0, 1) : 0.0f;
    const float bob = m.head_bob * walk * (std::cos(2.0f * m.bob_phase) - 1.0f) * 0.5f;
    auto* ct = s.world().get<Transform>(cam);
    if (!ct) return;
    if (child) {
        ct->position = {ct->position.x, m.eye + bob, ct->position.z};
        ct->rotation = math::Quat::euler(m.pitch * kDegToRad, 0, m.roll * kDegToRad);
    } else {
        ct->position = world_pos(s, e) + Vec3{0, m.eye + bob, 0};
        ct->rotation = math::Quat::euler(m.pitch * kDegToRad, m.yaw * kDegToRad, m.roll * kDegToRad);
    }
}

// Mouse and right-stick look, once per frame. Asks the host to capture the mouse while any
// first-person body is playing.
void first_person_look(ScriptHost::Impl& h, Scene& s, float dt) {
    std::vector<Entity> list;
    s.world().each<FirstPersonMovementComponent>([&](Entity e, FirstPersonMovementComponent&) { list.push_back(e); });
    const bool active = playing(s) && !gameplay::game_paused(s);
    bool want = false;
    for (const Entity e : list) {
        const auto* hp = s.world().get<HealthComponent>(e);
        const bool alive = !(hp && hp->dead);
        const gameplay::InputSource* in = active && alive ? input_for(h, e) : nullptr;
        auto* m = s.world().get<FirstPersonMovementComponent>(e);
        first_person_init(s, e, *m);
        if (active && alive && m->capture_mouse) want = true;
        if (const auto r = in ? in->control_rotation() : std::nullopt) {
            // A remote player's own view for this frame (ADR-2614): applied, not integrated again.
            m->yaw = std::fmod(r->yaw, 360.0f);
            m->pitch = math::clamp(r->pitch, std::min(m->min_pitch, m->max_pitch), std::max(m->min_pitch, m->max_pitch));
        } else if (in) {
            const Vec2 d = gameplay::mouse_look_suspended(s) ? Vec2{} : in->mouse_delta();
            const float flip = m->invert_y ? -1.0f : 1.0f;
            m->yaw -= d.x * m->look_sensitivity;
            m->pitch -= d.y * m->look_sensitivity * flip;
            m->yaw -= action_value(h, in, m->look_x_action) * m->gamepad_look_speed * dt;
            m->pitch += action_value(h, in, m->look_y_action) * m->gamepad_look_speed * dt * flip;
            m->pitch = math::clamp(m->pitch, std::min(m->min_pitch, m->max_pitch), std::max(m->min_pitch, m->max_pitch));
            m->yaw = std::fmod(m->yaw, 360.0f);
        }
        first_person_pose(s, e, *m);
        gameplay::set_control_rotation(s, e, {m->yaw, m->pitch});
    }
    gameplay::set_mouse_capture_by_behaviours(s, want);
}

// Body shape fit (ADR-1382): how much a BodyShape on the character (on its entity or a model
// under it) stretches the standing height and widens the capsule. Height follows overall scale
// and the head, neck, torso and leg lengths by their share of a standing human; the radius
// follows overall scale, shoulder, chest, waist and hip width, weight and muscle.
struct BodyFit {
    float height{1}, radius{1};
};

BodyFit body_fit(Scene& s, Entity e) {
    const animation::BodyShapeComponent* b = nullptr;
    std::vector<Entity> todo{e};
    for (std::size_t i = 0; i < todo.size() && i < 256 && !b; ++i) {
        b = s.world().get<animation::BodyShapeComponent>(todo[i]);
        for (const Entity c : s.children(todo[i])) todo.push_back(c);
    }
    if (!b || !b->enabled) return {};
    const auto c = [](float v, float lo, float hi) { return math::clamp(std::isfinite(v) ? v : 1.0f, lo, hi); };
    const float scale = c(b->height, 0.5f, 1.5f);
    const float stature = 0.10f * c(b->head, 0.5f, 2) + 0.04f * c(b->neck, 0.5f, 2) + 0.30f * c(b->torso, 0.5f, 2) +
                          0.50f * c(b->legs, 0.5f, 2) + 0.06f;
    const float width = 0.4f * c(b->shoulders, 0.5f, 2) + 0.2f * c(b->chest, 0.5f, 2) + 0.2f * c(b->waist, 0.5f, 2) +
                        0.2f * c(b->hips, 0.5f, 2);
    const float bulk = (0.85f + 0.3f * c(b->weight, 0, 1)) * (0.95f + 0.1f * c(b->muscle, 0, 1));
    return {scale * stature, scale * width * bulk};
}

// The first-person eye height follows the body's standing height (ADR-1591), like the capsule.
float body_eye_scale(Scene& s, Entity e) { return body_fit(s, e).height; }

// Characters without first-person movement (that one fits while crouching) take their body's
// size; growing waits until there is room.
void fit_characters(ScriptHost::Impl& h, Scene& s, physics::PhysicsWorld* pw) {
    if (!pw) return;
    if (s.world().count<animation::BodyShapeComponent>() == 0 && !h.behaviours.bodies_fitted) return;
    h.behaviours.bodies_fitted = true;
    std::vector<Entity> list;
    s.world().each<physics::CharacterControllerComponent>([&](Entity e, physics::CharacterControllerComponent&) {
        if (!s.world().has<FirstPersonMovementComponent>(e)) list.push_back(e);
    });
    for (const Entity e : list) {
        const physics::CharacterState st = pw->character_state(e);
        const auto* cc = s.world().get<physics::CharacterControllerComponent>(e);
        if (!st.valid || st.height <= 0 || !cc) continue;
        const BodyFit f = body_fit(s, e);
        const float height = cc->height * f.height, radius = cc->radius * f.radius;
        if (std::abs(st.height - height) > 1e-3f || std::abs(st.radius - radius) > 1e-3f)
            (void)pw->set_character_size(e, height, radius);
    }
}

// Ragdoll bones take their body's girth (ADR-1601): BodySkin publishes the scale across each
// bone, and a ragdoll that is off or kinematic copies it into RagdollBone::radius_scale (a
// change rebuilds it). Powered and passive ragdolls keep theirs, so a simulation is not reset
// mid-fall. Bones whose body shape went away return to 1.
void fit_ragdolls(ScriptHost::Impl& h, Scene& s) {
    auto& w = s.world();
    if (w.count<animation::BodySkinComponent>() == 0 && !h.behaviours.ragdolls_fitted) return;
    if (w.count<physics::RagdollBoneComponent>() == 0) return;
    h.behaviours.ragdolls_fitted = true;
    std::unordered_map<std::uint64_t, float> want;
    w.each<animation::BodySkinComponent>([&](Entity, const animation::BodySkinComponent& b) {
        for (std::size_t i = 0; i < b.joints.size() && i < b.girth.size(); ++i)
            if (!b.joints[i].is_null() && std::isfinite(b.girth[i])) want[b.joints[i].bits()] = b.girth[i];
    });
    const auto settled = [&](Entity e) { // the ragdoll above `e` is off or kinematic
        for (Entity p = e; !p.is_null(); p = s.parent(p))
            if (const auto* r = w.get<physics::RagdollComponent>(p))
                return r->mode == physics::RagdollComponent::Mode::Off || r->mode == physics::RagdollComponent::Mode::Kinematic;
        return true;
    };
    w.each<physics::RagdollBoneComponent>([&](Entity e, physics::RagdollBoneComponent& bone) {
        const auto it = want.find(e.bits());
        const float g = it == want.end() ? 1.0f : std::clamp(it->second, 0.1f, 10.0f);
        if (std::abs(bone.radius_scale - g) > 0.005f && settled(e)) bone.radius_scale = g;
    });
}

void first_person_step(ScriptHost::Impl& h, Scene& s, physics::PhysicsWorld* pw, Entity e, float dt, bool active) {
    const gameplay::InputSource* in = active ? input_for(h, e) : nullptr;
    auto* m = s.world().get<FirstPersonMovementComponent>(e);
    if (!m) return;
    first_person_init(s, e, *m);
    // A network client's reconciliation (ADR-2615): the server's velocity for an input differed
    // from the prediction. Walking velocity takes the horizontal part, the character all of it.
    if (const Vec3 dv = gameplay::take_velocity_correction(s, e); dv.x != 0 || dv.y != 0 || dv.z != 0) {
        m->velocity = m->velocity + Vec3{dv.x, 0, dv.z};
        if (has_character(pw, e)) pw->add_character_velocity(e, dv);
    }
    {
        // Recorded before this step's input on every machine, so the values compare (ADR-2615).
        Vec3 v = m->velocity;
        if (has_character(pw, e)) v.y = pw->character_state(e).velocity.y;
        gameplay::set_movement_velocity(s, e, v);
    }
    Vec2 stick{action_value(h, in, m->move_x_action), action_value(h, in, m->move_y_action)};
    if (math::length(stick) > 1) stick = math::normalize(stick);
    const float yaw = m->yaw * kDegToRad;
    const Vec3 forward{-std::sin(yaw), 0, -std::cos(yaw)};
    const Vec3 right{std::cos(yaw), 0, -std::sin(yaw)};
    const bool want_crouch = action_down(h, in, m->crouch_action);
    const BodyFit fit = body_fit(s, e); // ADR-1382: a reshaped body stands taller or wider
    m->crouched = want_crouch;
    // ADR-1370: with a character controller the capsule shrinks too (by the eye-height ratio), and
    // standing back up waits until there is headroom, so ducking under a low gap works.
    if (has_character(pw, e))
        if (const auto* cc = s.world().get<physics::CharacterControllerComponent>(e)) {
            const float stand = cc->height * fit.height;
            const float radius = cc->radius * fit.radius;
            const float ratio = m->eye_height > 0.01f ? math::clamp(m->crouch_eye_height / m->eye_height, 0.0f, 1.0f) : 1.0f;
            const float target = want_crouch ? stand * ratio : stand;
            const physics::CharacterState st = pw->character_state(e);
            if (st.height > 0 && (std::abs(st.height - target) > 1e-3f || std::abs(st.radius - radius) > 1e-3f) &&
                !pw->set_character_size(e, target, radius) && !want_crouch)
                m->crouched = true; // blocked by a ceiling: stay down
        }
    const bool sprint = !m->crouched && m->sprint_speed > 0 && stick.y > 0.1f && action_down(h, in, m->sprint_action);
    const float top = m->crouched ? m->crouch_speed : (sprint ? m->sprint_speed : m->speed);
    const Vec3 dir = right * stick.x + forward * stick.y;
    const bool moving = math::length(dir) > 0.01f;
    m->velocity = approach(m->velocity, dir * top, (moving ? m->acceleration : m->deceleration) * dt);
    const Vec3 vel = m->velocity;
    const bool jump = m->jump_speed > 0 && !m->crouched && action_pressed(h, in, m->jump_action);
    const float jump_speed = m->jump_speed;
    bool grounded = true, jumped = false;
    if (has_character(pw, e)) {
        grounded = pw->character_state(e).grounded;
        pw->move_character(e, vel);
        if (jump) jumped = pw->jump_character(e, jump_speed);
    } else if (!pw) {
        if (auto* t = s.world().get<Transform>(e)) t->position += vel * dt;
    }
    m = s.world().get<FirstPersonMovementComponent>(e);
    m->air_time = grounded ? 0.0f : m->air_time + dt;
    // ADR-1591: the eyes stand and crouch at the body's height, as the capsule does.
    const float target_eye = (m->crouched ? m->crouch_eye_height : m->eye_height) * fit.height;
    m->eye = approach(m->eye, target_eye, 4.0f * dt);
    const float ground = math::length(Vec3{vel.x, 0, vel.z});
    bool step = false;
    if (grounded && ground > 0.05f && m->step_length > 0.01f) {
        m->stride += ground * dt;
        m->bob_phase += ground * dt / m->step_length * 3.14159265f;
        if (m->stride >= m->step_length) {
            m->stride -= m->step_length;
            step = true;
        }
    }
    const float roll_target = -stick.x * m->sway;
    m->roll += (roll_target - m->roll) * std::min(1.0f, dt * 6.0f);
    const std::string footstep = m->footstep_sound;
    const float air = m->air_time;
    if (step && !footstep.empty())
        if (auto* a = audio::engine_of(s)) {
            audio::OneShot o;
            o.position = world_pos(s, e);
            o.volume = 0.6f;
            if (auto st = a->play_one_shot(footstep, o); !st)
                warn_once(h, e, std::format("FirstPersonMovement footstep sound '{}': {}", footstep, st.error().message));
        }
    if (step) gameplay::emit_event(s, "footstep", Value::object(), e);
    animate(s, e, ground, air, jumped);
}

// ---- lights (ADR-0343) ---------------------------------------------------------------------

// The loudness envelope of a #voice= clip (decoded and analysed once per path), or null when it
// cannot be read; the line then lip-syncs from its text alone.
const animation::VoiceEnvelope* voice_envelope(ScriptHost::Impl& h, Entity e, const std::string& clip,
                                               std::string_view what = "Conversation voice") {
    auto& cache = h.behaviours.voices;
    if (const auto it = cache.find(clip); it != cache.end()) return it->second.get();
    std::shared_ptr<const animation::VoiceEnvelope> env;
    std::string error;
    if (auto file = fs::resolve_under(h.options.assets_root, clip); !file) {
        error = file.error().message;
    } else if (auto bytes = fs::read_binary(*file, 64ull << 20); !bytes) {
        error = bytes.error().message;
    } else if (auto pcm = audio::decode_clip_mono(*bytes); !pcm) {
        error = pcm.error().message;
    } else {
        auto v = std::make_shared<animation::VoiceEnvelope>(animation::analyse_voice(pcm->samples, pcm->sample_rate));
        if (!v->openness.empty()) env = std::move(v);
        else error = "no samples";
    }
    if (!error.empty()) warn_once(h, e, std::format("{} '{}' cannot drive lip sync: {}", what, clip, error));
    return cache.emplace(clip, std::move(env)).first->second.get();
}

void play_at(ScriptHost::Impl& h, Scene& s, Entity e, const std::string& clip, const char* what) {
    if (clip.empty()) return;
    auto* a = audio::engine_of(s);
    if (!a) return;
    audio::OneShot o;
    o.position = world_pos(s, e);
    if (auto st = a->play_one_shot(clip, o); !st) warn_once(h, e, std::format("{} sound '{}': {}", what, clip, st.error().message));
}

void flashlights(ScriptHost::Impl& h, Scene& s, float dt, bool active) {
    std::vector<Entity> list;
    s.world().each<FlashlightComponent>([&](Entity e, FlashlightComponent&) { list.push_back(e); });
    for (const Entity e : list) {
        auto* f = s.world().get<FlashlightComponent>(e);
        auto* light = s.world().get<scene::LightComponent>(e);
        if (!light) {
            warn_once(h, e, std::format("Flashlight '{}' needs a Light component (a Spot light)", name_of(s, e)));
            continue;
        }
        if (!f->initialised) {
            f->initialised = true;
            if (f->intensity <= 0) f->intensity = light->intensity;
            f->charge = 1;
        }
        bool switched = false;
        if (active && action_pressed(h, h.default_input, f->toggle_action) && (f->on || f->battery <= 0 || f->charge > 0)) {
            f->on = !f->on;
            switched = true;
        }
        float level = f->on ? f->intensity : 0.0f;
        bool emptied = false;
        if (f->on && f->battery > 0 && active) {
            f->charge = std::max(0.0f, f->charge - dt / f->battery);
            if (f->charge <= 0) {
                f->on = false;
                level = 0;
                emptied = true;
            } else if (f->charge < f->low_battery) {
                f->flicker += dt;
                const float n = 0.5f + 0.5f * std::sin(f->flicker * 31.0f) * std::sin(f->flicker * 7.3f + 1.1f);
                level *= n < 0.12f ? 0.05f : 0.55f + 0.45f * n;
            }
        }
        light->intensity = level;
        const std::string sound = f->sound;
        if (switched) play_at(h, s, e, sound, "Flashlight");
        if (emptied) gameplay::emit_event(s, "flashlight_empty", Value::object(), e);
    }
}

// Battery collectibles: recharge the collector's flashlights (or every flashlight when it has none).
void recharge_flashlights(Scene& s, Entity collector, float amount) {
    std::vector<Entity> mine;
    std::vector<Entity> frontier{collector};
    for (int depth = 0; depth < 6 && !frontier.empty(); ++depth) {
        std::vector<Entity> next;
        for (const Entity e : frontier) {
            if (s.world().has<FlashlightComponent>(e)) mine.push_back(e);
            for (const Entity c : s.children(e)) next.push_back(c);
        }
        frontier = std::move(next);
    }
    if (mine.empty()) s.world().each<FlashlightComponent>([&](Entity e, FlashlightComponent&) { mine.push_back(e); });
    for (const Entity e : mine) {
        auto* f = s.world().get<FlashlightComponent>(e);
        f->charge = std::min(1.0f, f->charge + std::max(0.0f, amount));
    }
}

void light_flickers(ScriptHost::Impl& h, Scene& s, float dt, bool active) {
    if (!active) return;
    std::vector<Entity> list;
    s.world().each<LightFlickerComponent>([&](Entity e, LightFlickerComponent&) { list.push_back(e); });
    for (const Entity e : list) {
        auto* f = s.world().get<LightFlickerComponent>(e);
        auto* light = s.world().get<scene::LightComponent>(e);
        if (!light) {
            warn_once(h, e, std::format("LightFlicker '{}' needs a Light component", name_of(s, e)));
            continue;
        }
        if (s.world().has<FlashlightComponent>(e)) continue; // the flashlight owns its intensity
        if (!f->initialised) {
            f->initialised = true;
            if (f->intensity <= 0) f->intensity = light->intensity;
            // Lights flicker out of step with each other, but the same way every run.
            f->time = static_cast<float>(s.uuid(e).lo % 1000) * 0.137f;
        }
        f->time += dt * f->speed;
        const float t = f->time;
        const float lo = math::clamp(f->min_fraction, 0, 1);
        float k = 1;
        bool came_back = false;
        switch (f->mode) {
            case FlickerMode::Candle: {
                const float n = 0.55f * std::sin(t * 7.3f) + 0.3f * std::sin(t * 13.1f + 1.7f) + 0.15f * std::sin(t * 23.9f + 0.4f);
                k = lo + (1 - lo) * (0.5f + 0.5f * n);
                break;
            }
            case FlickerMode::Pulse: k = lo + (1 - lo) * (0.5f + 0.5f * std::sin(t * 2.0f)); break;
            case FlickerMode::Strobe: k = std::fmod(t * 4.0f, 1.0f) < 0.5f ? 1.0f : lo; break;
            case FlickerMode::Broken: {
                if (f->off_left > 0) {
                    f->off_left -= dt;
                    // Stutters while it is out, like a starter that cannot strike the tube.
                    k = random01(h) < 0.25f ? 0.6f : lo;
                    if (f->off_left <= 0) came_back = true;
                } else {
                    k = 0.92f + 0.08f * std::sin(t * 120.0f); // mains hum
                    if (random01(h) < f->off_chance * dt) f->off_left = (0.05f + 0.6f * random01(h)) / std::max(f->speed, 0.01f);
                }
                break;
            }
        }
        light->intensity = f->intensity * k;
        const std::string buzz = f->buzz_sound;
        if (came_back) play_at(h, s, e, buzz, "LightFlicker");
    }
}

// Trigger Show / Hide (ADR-0394): meshes, sprites, lights and 2D lights of the target and
// everything under it. Sprites keep their tint (a half-transparent ghost comes back half
// transparent) and lights their intensity, so a Flashlight or LightFlicker on them carries on.
// Particle emitters and 3D text follow too (ADR-1055): Hide stops emission and clears the live
// particles at once, Show starts emission again (a fresh cycle, so its burst plays).
// ADR-1368: decals, fog volumes, line and trail renderers follow as well. Audio sources pause
// on Hide and resume where they were on Show (ADR-1608: a hidden radio falls silent and picks up
// mid-song when revealed); one that was not playing starts from the beginning on Show when it
// plays on start.
void set_visible_tree(Scene& s, Entity root, bool visible) {
    std::vector<Entity> todo{root};
    audio::AudioEngine* const sound = audio::engine_of(s);
    for (std::size_t i = 0; i < todo.size() && i < kTreeVisitLimit; ++i) {
        const Entity e = todo[i];
        if (auto* m = s.world().get<scene::MeshRendererComponent>(e)) m->visible = visible;
        if (auto* sp = s.world().get<scene::SpriteComponent>(e)) sp->visible = visible;
        if (auto* l = s.world().get<scene::LightComponent>(e)) l->enabled = visible;
        if (auto* l2 = s.world().get<gameplay::Light2DComponent>(e)) l2->enabled = visible;
        if (auto* tr = s.world().get<gameplay::TextRenderComponent>(e)) tr->visible = visible;
        if (auto* pe = s.world().get<particles::ParticleEmitterComponent>(e)) {
            if (pe->emitting != visible) (void)particles::reset(s, e);
            pe->emitting = visible;
        }
        if (auto* d = s.world().get<gameplay::DecalComponent>(e)) d->visible = visible;
        if (auto* fv = s.world().get<gameplay::FogVolumeComponent>(e)) fv->visible = visible;
        if (auto* lr = s.world().get<gameplay::LineRendererComponent>(e)) lr->enabled = visible;
        if (auto* tr = s.world().get<gameplay::TrailRendererComponent>(e)) tr->enabled = visible;
        if (const auto* as = s.world().get<audio::AudioSourceComponent>(e); as && sound) {
            if (!visible) {
                if (sound->is_playing(e)) sound->set_paused(e, true);
            } else if (sound->is_paused(e)) {
                sound->set_paused(e, false);
            } else if (as->play_on_start && !sound->is_playing(e)) {
                (void)sound->play(s, e);
            }
        }
        for (const Entity c : s.children(e)) todo.push_back(c);
    }
}

// Moves a non-player entity with velocity `v` (a character walks; anything else slides).
void drive(Scene& s, physics::PhysicsWorld* pw, Entity e, Vec3 v, float dt) {
    if (has_character(pw, e)) {
        pw->move_character(e, v);
        if (!is_2d(s, e)) {
            const Vec3 flat_v{v.x, 0, v.z};
            const float speed = math::length(flat_v);
            animate(s, e, speed, 0, false);
            // 3D walkers face where they go (-Z forward, as Top-Down Movement turns the player).
            if (auto* t = s.world().get<Transform>(e); t && speed > 0.05f)
                t->rotation = math::Quat::axis_angle({0, 1, 0}, std::atan2(-v.x, -v.z));
        }
        return;
    }
    if (auto* t = s.world().get<Transform>(e)) t->position += v * dt;
}

// Direction a non-player mover may travel in: side-view 2D characters only walk along X,
// 3D characters along the ground.
Vec3 constrain(Scene& s, Entity e, Vec3 d) {
    if (const auto* c2 = s.world().get<physics::CharacterController2DComponent>(e)) {
        if (!c2->top_down) d = {d.x, 0, 0};
        else d.z = 0;
    } else if (s.world().has<physics::CharacterControllerComponent>(e)) {
        d.y = 0;
    } else if (is_2d(s, e)) {
        d.z = 0;
    }
    return d;
}

// True when a patrol moving with velocity `v` should turn: a solid just ahead, or no ground ahead.
bool blocked(Scene& s, physics::PhysicsWorld* pw, Entity e, const PatrolComponent& pa, Vec3 v, const std::vector<Solid>& solids) {
    const Box b = bounds_of(s, e);
    const Vec3 dir = math::normalize(v);
    if (pa.turn_at_walls) {
        Box ahead = b;
        ahead.h = b.h * 0.9f; // clear of the floor it stands on and the ceiling above
        ahead.c = b.c + dir * (0.1f * std::max({b.h.x, b.h.y, b.h.z}) + 0.05f);
        if (hits_solid(s, pw, solids, ahead, e, false)) return true;
    }
    const auto* c2 = s.world().get<physics::CharacterController2DComponent>(e);
    const bool side_view_2d = (c2 && !c2->top_down) || (!c2 && is_2d(s, e));
    const bool walker_3d = s.world().has<physics::CharacterControllerComponent>(e);
    if (pa.turn_at_ledges && (side_view_2d || walker_3d)) {
        Box foot;
        foot.flat = b.flat;
        foot.h = {0.05f, 0.15f, 0.05f};
        foot.c = b.c + Vec3{dir.x * (b.h.x + 0.05f), -b.h.y - 0.1f, walker_3d ? dir.z * (b.h.z + 0.05f) : 0};
        if (!hits_solid(s, pw, solids, foot, e, true)) return true;
    }
    return false;
}

void ai_movement(Scene& s, physics::PhysicsWorld* pw, float dt, TagCache& tags, bool active) {
    std::vector<Entity> chasers, patrols;
    s.world().each<ChaseComponent>([&](Entity e, ChaseComponent&) { chasers.push_back(e); });
    s.world().each<PatrolComponent>([&](Entity e, PatrolComponent&) { patrols.push_back(e); });
    const std::vector<Solid> solids = patrols.empty() ? std::vector<Solid>{} : gather_solids(s);

    std::vector<Entity> chasing;
    for (const Entity e : chasers) {
        auto* c = s.world().get<ChaseComponent>(e);
        if (!c) continue;
        const Vec3 p = world_pos(s, e);
        Entity best;
        float best_d = 1e30f;
        for (const Entity t : tags.get(c->target_tag)) {
            if (t == e || !s.world().alive(t)) continue;
            if (const auto* hp = s.world().get<HealthComponent>(t); hp && hp->dead) continue;
            const float d = math::length(constrain(s, e, world_pos(s, t) - p));
            if (d < best_d) best_d = d, best = t;
        }
        c = s.world().get<ChaseComponent>(e);
        c->chasing = active && !best.is_null() && best_d <= (c->chasing ? c->lose_radius : c->detect_radius);
        if (!c->chasing) {
            if (!s.world().has<PatrolComponent>(e)) drive(s, pw, e, {}, dt);
            continue;
        }
        chasing.push_back(e);
        const Vec3 to = constrain(s, e, world_pos(s, best) - p);
        const float speed = c->speed;
        const Vec3 v = best_d > c->stop_distance ? math::normalize(to) * speed : Vec3{};
        if (v.x != 0) face_sprite(s, e, v.x);
        drive(s, pw, e, v, dt);
    }

    for (const Entity e : patrols) {
        if (std::find(chasing.begin(), chasing.end(), e) != chasing.end()) continue;
        auto* pa = s.world().get<PatrolComponent>(e);
        if (!pa) continue;
        const Vec3 p = world_pos(s, e);
        if (!pa->has_origin) {
            pa->origin = p;
            pa->has_origin = true;
        }
        if (!active) {
            drive(s, pw, e, {}, dt);
            continue;
        }
        const float len2 = math::dot(pa->offset, pa->offset);
        if (len2 < 1e-8f || pa->speed <= 0) continue;
        if (pa->waiting > 0) {
            pa->waiting -= dt;
            drive(s, pw, e, {}, dt);
            continue;
        }
        const float t = math::dot(p - pa->origin, pa->offset) / len2;
        if (!pa->returning && t >= 1) pa->returning = true, pa->waiting = pa->wait;
        else if (pa->returning && t <= 0) pa->returning = false, pa->waiting = pa->wait;
        if (pa->waiting > 0) {
            drive(s, pw, e, {}, dt);
            continue;
        }
        const Vec3 goal = pa->returning ? pa->origin : pa->origin + pa->offset;
        Vec3 to = goal - p;
        const float dist = math::length(to);
        const float step = pa->speed * dt;
        const bool flip = pa->flip_sprite;
        Vec3 v = dist > 1e-5f ? to / dist * pa->speed : Vec3{};
        if (!has_character(pw, e) && dist < step) v = to / std::max(dt, 1e-6f); // land exactly on the end
        v = constrain(s, e, v);
        if ((pa->turn_at_walls || pa->turn_at_ledges) && math::dot(v, v) > 1e-8f && blocked(s, pw, e, *pa, v, solids)) {
            pa->returning = !pa->returning;
            pa->waiting = pa->wait;
            drive(s, pw, e, {}, dt);
            continue;
        }
        if (flip && v.x != 0) face_sprite(s, e, v.x);
        drive(s, pw, e, v, dt);
    }
}

// Moving platforms are kinematic bodies so the physics step gives them a velocity and characters
// standing on them are carried. A platform without a collider gets one sized from its sprite or mesh.
void ensure_platform_bodies(Scene& s) {
    std::vector<Entity> list;
    s.world().each<MovingPlatformComponent>([&](Entity e, MovingPlatformComponent&) { list.push_back(e); });
    auto& w = s.world();
    for (const Entity e : list) {
        if (is_2d(s, e)) {
            if (!w.has<physics::Collider2DComponent>(e) && !w.has<physics::ColliderComponent>(e)) {
                physics::Collider2DComponent c;
                if (const auto* sp = w.get<scene::SpriteComponent>(e)) c.size = {sp->size.x, sp->size.y};
                w.add<physics::Collider2DComponent>(e, c);
            }
            if (!w.has<physics::Collider2DComponent>(e)) continue;
            auto* rb = w.get<physics::RigidBody2DComponent>(e);
            if (!rb) {
                physics::RigidBody2DComponent r;
                r.type = physics::BodyType::Kinematic;
                w.add<physics::RigidBody2DComponent>(e, r);
            } else if (rb->type != physics::BodyType::Kinematic) {
                rb->type = physics::BodyType::Kinematic;
            }
        } else {
            if (!w.has<physics::ColliderComponent>(e)) {
                if (!w.has<scene::MeshRendererComponent>(e)) continue;
                w.add<physics::ColliderComponent>(e);
            }
            auto* rb = w.get<physics::RigidBodyComponent>(e);
            if (!rb) {
                physics::RigidBodyComponent r;
                r.type = physics::BodyType::Kinematic;
                w.add<physics::RigidBodyComponent>(e, r);
            } else if (rb->type != physics::BodyType::Kinematic) {
                rb->type = physics::BodyType::Kinematic;
            }
        }
    }
}

void platforms_move(Scene& s, float dt, TagCache& tags, bool active) {
    std::vector<Entity> list;
    s.world().each<MovingPlatformComponent>([&](Entity e, MovingPlatformComponent&) { list.push_back(e); });
    for (const Entity e : list) {
        auto* mp = s.world().get<MovingPlatformComponent>(e);
        auto* t = s.world().get<Transform>(e);
        if (!mp || !t) continue;
        if (!mp->has_origin) {
            mp->origin = t->position;
            mp->base_rotation = t->rotation;
            mp->has_origin = true;
        }
        if (!active) continue;
        if (mp->wait_for_trigger && !mp->triggered) continue;
        if (mp->wait_for_player && !mp->started) {
            Box top = bounds_of(s, e);
            top.c.y += 0.1f; // standing on it, not only touching a side
            top.h.y += 0.1f;
            for (const Entity p : tags.get(mp->player_tag))
                if (p != e && s.world().alive(p) && overlaps(top, bounds_of(s, p))) mp->started = true;
            if (!mp->started) continue;
        }
        mp->started = true;
        if (mp->spin != 0) {
            mp->angle = std::fmod(mp->angle + mp->spin * dt, 360.0f);
            const Vec3 axis = is_2d(s, e) ? Vec3{0, 0, 1} : Vec3{0, 1, 0};
            t->rotation = mp->base_rotation * math::Quat::axis_angle(axis, math::radians(mp->angle));
        }
        const float len = math::length(mp->offset);
        if (len < 1e-5f || mp->speed <= 0) continue;
        if (mp->waiting > 0) {
            mp->waiting -= dt;
            continue;
        }
        const bool at_end = !mp->returning && mp->progress >= 1.0f;
        if (at_end && mp->once) continue;
        mp->progress += (mp->returning ? -1.0f : 1.0f) * mp->speed * dt / len;
        if (mp->progress >= 1.0f) {
            mp->progress = 1.0f;
            if (!mp->once) mp->returning = true;
            mp->waiting = mp->wait;
        } else if (mp->progress <= 0.0f) {
            mp->progress = 0.0f;
            mp->returning = false;
            mp->waiting = mp->wait;
        }
        const float u = mp->smooth ? mp->progress * mp->progress * (3.0f - 2.0f * mp->progress) : mp->progress;
        t->position = mp->origin + mp->offset * u;
    }
}

void projectiles_move(Scene& s, float dt) {
    s.world().each<ProjectileComponent, Transform>([&](ProjectileComponent& p, Transform& t) {
        t.position += p.velocity * dt;
    });
}

// ---- per-frame passes ----------------------------------------------------------------------------

void movement_input(ScriptHost::Impl& h, Scene& s) {
    std::vector<Entity> list;
    s.world().each<PlatformerMovementComponent>([&](Entity e, PlatformerMovementComponent&) { list.push_back(e); });
    for (const Entity e : list) {
        const gameplay::InputSource* in = input_for(h, e);
        auto* m = s.world().get<PlatformerMovementComponent>(e);
        if (action_pressed(h, in, m->jump_action)) m->buffer = std::max(m->jump_buffer, 1e-3f) + h.fixed_dt;
        if (action_released(h, in, m->jump_action)) m->jump_held = false;
        if (const auto* a = h.options.input_map.find(m->jump_action); a && !gameplay::InputMap::down(in, *a))
            m->jump_held = false;
    }
}

void health_tick(Scene& s, float dt) {
    s.world().each<HealthComponent>([&](Entity e, HealthComponent& hp) {
        if (!hp.has_respawn) {
            hp.respawn_point = world_pos(s, e);
            hp.has_respawn = true;
            hp.current = std::min(hp.current, hp.max);
        }
        const bool was = hp.invulnerable > 0;
        hp.invulnerable = std::max(0.0f, hp.invulnerable - dt);
        if (!hp.blink || (!was && hp.invulnerable <= 0)) return;
        const bool show = hp.invulnerable <= 0 || std::fmod(hp.invulnerable, 0.2f) > 0.1f;
        if (auto* sp = s.world().get<scene::SpriteComponent>(e)) sp->tint.a = show ? 1.0f : 0.25f;
        if (auto* mr = s.world().get<scene::MeshRendererComponent>(e)) mr->visible = show;
    });
}

float falling_speed(Scene& s, physics::PhysicsWorld* pw, Entity e) {
    if (has_character(pw, e)) return pw->character_state(e).velocity.y;
    if (pw && pw->has_body(e)) return pw->linear_velocity(e).y;
    (void)s;
    return -1;
}

void bounce(Scene& s, physics::PhysicsWorld* pw, Entity e, Vec3 v, bool keep_x) {
    if (pw && (has_character(pw, e) || pw->has_body(e))) {
        Vec3 cur = has_character(pw, e) ? pw->character_state(e).velocity : pw->linear_velocity(e);
        if (keep_x) v.x = cur.x, v.z = cur.z;
        pw->set_linear_velocity(e, v);
    }
    if (auto* m = s.world().get<PlatformerMovementComponent>(e)) {
        if (!keep_x) m->velocity_x = v.x;
        m->jumps_used = 1; // a stomp gives the air jumps back
        m->jump_cut_ready = false;
    }
    if (auto* td = s.world().get<TopDownMovementComponent>(e); td && !keep_x) td->velocity = {v.x, td->velocity.y, v.z};
}

void jump_pads(ScriptHost::Impl& h, Scene& s, physics::PhysicsWorld* pw, TagCache& tags, float dt) {
    std::vector<Entity> list;
    s.world().each<JumpPadComponent>([&](Entity e, JumpPadComponent&) { list.push_back(e); });
    for (const Entity pad : list) {
        auto* jp = s.world().get<JumpPadComponent>(pad);
        if (jp->cooldown > 0) jp->cooldown -= dt;
        if (jp->cooldown > 0) continue;
        const JumpPadComponent cfg = *jp;
        Box pb = bounds_of(s, pad);
        pb.h += Vec3{0.1f}; // standing on a solid pad touches it
        const Vec3 dir = math::length(cfg.direction) > 1e-4f ? math::normalize(cfg.direction) : Vec3{0, 1, 0};
        bool launched = false;
        for (const Entity t : tags.get(cfg.target_tag)) {
            if (t == pad || !s.world().alive(t)) continue;
            if (!touches(s, pw, pad, pb, t, bounds_of(s, t), 0.1f) || falling_speed(s, pw, t) > cfg.strength * 0.5f) continue;
            const bool straight_up = std::fabs(dir.x) < 1e-3f && std::fabs(dir.z) < 1e-3f;
            bounce(s, pw, t, dir * cfg.strength, straight_up);
            Value p = Value::object();
            p.set("strength", cfg.strength);
            gameplay::emit_event(s, "bounced", std::move(p), pad, t);
            launched = true;
        }
        if (!launched) continue;
        s.world().get<JumpPadComponent>(pad)->cooldown = 0.2f;
        if (!cfg.sound.empty())
            if (auto* a = audio::engine_of(s)) {
                audio::OneShot o;
                o.position = pb.c;
                if (auto st = a->play_one_shot(cfg.sound, o); !st) warn_once(h, pad, std::format("Jump pad sound '{}': {}", cfg.sound, st.error().message));
            }
    }
}

void hazards(ScriptHost::Impl& h, Scene& s, physics::PhysicsWorld* pw, TagCache& tags, std::vector<Entity>& doomed) {
    std::vector<Entity> list;
    s.world().each<HazardComponent>([&](Entity e, HazardComponent&) { list.push_back(e); });
    for (const Entity hz : list) {
        if (!s.world().alive(hz) || std::find(doomed.begin(), doomed.end(), hz) != doomed.end()) continue;
        if (const auto* own = s.world().get<HealthComponent>(hz); own && own->dead) continue;
        const HazardComponent cfg = *s.world().get<HazardComponent>(hz);
        const Box hb = bounds_of(s, hz);
        for (const Entity t : tags.get(cfg.target_tag)) {
            if (t == hz || !s.world().alive(t) || !s.world().has<HealthComponent>(t)) continue;
            if (s.world().get<HealthComponent>(t)->dead) continue;
            const Box tb = bounds_of(s, t);
            if (!touches(s, pw, hz, hb, t, tb)) continue;
            const bool from_above = tb.c.y - tb.h.y * 0.5f > hb.c.y && falling_speed(s, pw, t) <= 0.5f;
            if (cfg.stompable && from_above) {
                bounce(s, pw, t, {0, cfg.stomp_bounce, 0}, true);
                if (s.world().has<HealthComponent>(hz)) {
                    auto* own = s.world().get<HealthComponent>(hz);
                    own->invulnerable = 0;
                    (void)damage(h, s, pw, hz, own->max, t, doomed);
                } else {
                    doomed.push_back(hz);
                }
                Value p = Value::object();
                p.set("stomped", name_of(s, hz));
                gameplay::emit_event(s, "stomped", std::move(p), t, t);
                break;
            }
            const float before = s.world().get<HealthComponent>(t)->current;
            if (cfg.instant_kill) {
                auto* victim = s.world().get<HealthComponent>(t);
                victim->invulnerable = 0;
                (void)damage(h, s, pw, t, victim->current, hz, doomed);
                continue;
            }
            if (!damage(h, s, pw, t, cfg.damage, hz, doomed)) continue;
            const auto* after = s.world().get<HealthComponent>(t);
            const bool hurt = after && !after->dead && after->current < before; // not respawned
            if (cfg.knockback > 0 && hurt) {
                Vec3 away = tb.c - hb.c;
                if (tb.flat || hb.flat) away.z = 0;
                if (s.world().has<physics::CharacterController2DComponent>(t) &&
                    !s.world().get<physics::CharacterController2DComponent>(t)->top_down) {
                    away = {away.x >= 0 ? 1.0f : -1.0f, 0.6f, 0};
                } else {
                    away.y = std::max(away.y, 0.0f);
                    away = math::normalize(away);
                    if (math::length(away) < 0.5f) away = {1, 0, 0};
                }
                bounce(s, pw, t, away * cfg.knockback, false);
            }
            if (cfg.destroy_on_touch) {
                doomed.push_back(hz);
                break;
            }
        }
    }
}

void collectibles(ScriptHost::Impl& h, Scene& s, physics::PhysicsWorld* pw, TagCache& tags, std::vector<Entity>& doomed) {
    std::vector<Entity> list;
    s.world().each<CollectibleComponent>([&](Entity e, CollectibleComponent&) { list.push_back(e); });
    for (const Entity c : list) {
        if (std::find(doomed.begin(), doomed.end(), c) != doomed.end()) continue;
        const CollectibleComponent cfg = *s.world().get<CollectibleComponent>(c);
        const Box cb = bounds_of(s, c);
        for (const Entity t : tags.get(cfg.collector_tag)) {
            if (t == c || !s.world().alive(t)) continue;
            if (const auto* hp = s.world().get<HealthComponent>(t); hp && hp->dead) continue;
            if (!touches(s, pw, c, cb, t, bounds_of(s, t))) continue;
            switch (cfg.kind) {
                case CollectibleKind::Score: add_score(s, cfg.amount); break;
                case CollectibleKind::Health:
                    if (auto* hp = s.world().get<HealthComponent>(t)) {
                        hp->current = std::min(hp->max, hp->current + cfg.amount);
                        Value p = Value::object();
                        p.set("amount", cfg.amount);
                        p.set("health", hp->current);
                        gameplay::emit_event(s, "healed", std::move(p), c, t);
                    }
                    break;
                case CollectibleKind::Battery: recharge_flashlights(s, t, cfg.amount); break;
                case CollectibleKind::Item:
                    if (!cfg.item.empty()) {
                        if (!s.world().has<gameplay::InventoryComponent>(t)) s.world().add<gameplay::InventoryComponent>(t);
                        (void)gameplay::add_item(s, t, cfg.item,
                                                 static_cast<std::uint32_t>(std::max(1.0f, std::round(cfg.amount))));
                    }
                    break;
            }
            Value p = Value::object();
            p.set("kind", cfg.kind == CollectibleKind::Score    ? "score"
                          : cfg.kind == CollectibleKind::Health ? "health"
                          : cfg.kind == CollectibleKind::Battery ? "battery"
                                                                 : "item");
            p.set("amount", cfg.amount);
            p.set("item", cfg.item);
            gameplay::emit_event(s, "collected", std::move(p), c, t);
            std::string text = cfg.message;
            if (text.empty() && cfg.kind == CollectibleKind::Item && !cfg.item.empty()) text = "You found a " + cfg.item;
            if (!text.empty()) {
                h.behaviours.message = std::move(text);
                h.behaviours.message_left = 2.5f;
                h.behaviours.message_owner = Uuid{};
            }
            if (!cfg.sound.empty())
                if (auto* a = audio::engine_of(s)) {
                    audio::OneShot o;
                    o.position = cb.c;
                    if (auto st = a->play_one_shot(cfg.sound, o); !st) warn_once(h, c, std::format("Collectible sound '{}': {}", cfg.sound, st.error().message));
                }
            doomed.push_back(c);
            break;
        }
    }
}

void checkpoints(Scene& s, physics::PhysicsWorld* pw, TagCache& tags) {
    std::vector<Entity> list;
    s.world().each<CheckpointComponent>([&](Entity e, CheckpointComponent&) { list.push_back(e); });
    for (const Entity c : list) {
        const auto cfg = *s.world().get<CheckpointComponent>(c);
        if (cfg.reached) continue;
        const Box cb = bounds_of(s, c);
        const Vec3 at = world_pos(s, c);
        for (const Entity t : tags.get(cfg.player_tag)) {
            if (t == c || !s.world().alive(t) || !touches(s, pw, c, cb, t, bounds_of(s, t))) continue;
            s.world().get<CheckpointComponent>(c)->reached = true;
            if (auto* hp = s.world().get<HealthComponent>(t)) {
                hp->respawn_point = {at.x, at.y, is_2d(s, t) ? world_pos(s, t).z : at.z};
                hp->has_respawn = true;
            }
            gameplay::emit_event(s, "checkpoint", Value::object(), c);
            break;
        }
    }
}

void goals(ScriptHost::Impl& h, Scene& s, physics::PhysicsWorld* pw, TagCache& tags) {
    std::vector<Entity> list;
    s.world().each<GoalComponent>([&](Entity e, GoalComponent&) { list.push_back(e); });
    if (list.empty()) return;
    std::size_t coins = 0;
    s.world().each<CollectibleComponent>([&](CollectibleComponent& c) {
        if (c.kind == CollectibleKind::Score) ++coins;
    });
    for (const Entity g : list) {
        const GoalComponent cfg = *s.world().get<GoalComponent>(g);
        if (cfg.reached || (cfg.require_all_collectibles && coins > 0)) continue;
        const Box gb = bounds_of(s, g);
        bool hit = false;
        for (const Entity t : tags.get(cfg.player_tag))
            if (t != g && s.world().alive(t) && touches(s, pw, g, gb, t, bounds_of(s, t))) hit = true;
        if (!hit) continue;
        s.world().get<GoalComponent>(g)->reached = true;
        gameplay::emit_event(s, "goal_reached", Value::object(), g);
        if (cfg.action != GoalAction::Win && !cfg.scene.empty()) {
            request_scene(h, s, g, cfg.scene);
        } else {
            const Entity r = rules_entity(s);
            if (!r.is_null()) end_game(s, r, true);
            else gameplay::emit_event(s, "game_won", Value::object(), g);
        }
    }
}

Entity hud_text(Scene& s, Entity parent, const char* name, Vec2 anchor, Vec2 pivot, Vec2 pos, Vec2 size, float font,
                gameui::TextAlign align);

constexpr const char* kMessageName = "Message (Trigger)";

// A panel near the bottom of the screen (above a typical controls bar): canvas > Box > Text.
void show_message(Scene& s, const std::string& text) {
    const Entity root = s.find_by_name(kMessageName);
    Entity box = root.is_null() || s.children(root).empty() ? Entity{} : s.children(root).front();
    if (text.empty()) {
        if (!box.is_null())
            if (auto* r = s.world().get<gameui::UiRectComponent>(box)) r->visible = false;
        return;
    }
    if (box.is_null()) {
        if (!root.is_null()) s.destroy(root);
        const Entity canvas_e = s.create(kMessageName);
        gameui::UiCanvasComponent canvas;
        canvas.sort_order = 55;
        s.world().add<gameui::UiCanvasComponent>(canvas_e, canvas);
        box = s.create("Box", canvas_e);
        gameui::UiRectComponent r;
        r.anchor_min = r.anchor_max = {0.5f, 1};
        r.pivot = {0.5f, 1};
        r.position = {0, -96};
        r.size = {1000, 72};
        s.world().add<gameui::UiRectComponent>(box, r);
        gameui::UiPanelComponent panel;
        panel.color = {0.06f, 0.07f, 0.1f, 0.82f};
        s.world().add<gameui::UiPanelComponent>(box, panel);
        (void)hud_text(s, box, "Text", {0.5f, 0.5f}, {0.5f, 0.5f}, {0, 0}, {960, 60}, 30, gameui::TextAlign::Center);
    }
    if (auto* r = s.world().get<gameui::UiRectComponent>(box)) r->visible = true;
    for (const Entity c : s.children(box))
        if (auto* t = s.world().get<gameui::UiTextComponent>(c); t && t->text != text) t->text = text;
}

// The first key bound to an action, for prompts ("Press E").
std::string key_for(ScriptHost::Impl& h, std::string_view action, const char* fallback) {
    if (const auto* a = h.options.input_map.find(action))
        for (const auto& bnd : a->positive)
            if (bnd.kind == gameplay::InputBinding::Kind::Key) return gameplay::binding_to_string(bnd);
    return fallback;
}
std::string interact_key(ScriptHost::Impl& h) { return key_for(h, "interact", "Interact"); }

std::vector<std::string> dialogue_lines(std::string_view text) {
    std::vector<std::string> out;
    std::size_t start = 0;
    while (start <= text.size()) {
        const std::size_t bar = std::min(text.find('|', start), text.size());
        std::string_view part = text.substr(start, bar - start);
        while (!part.empty() && part.front() == ' ') part.remove_prefix(1);
        while (!part.empty() && part.back() == ' ') part.remove_suffix(1);
        if (!part.empty()) out.emplace_back(part);
        start = bar + 1;
    }
    return out;
}

// Trigger Animate (ADR-0288): plays the next clip of the open/close pair on the target's Animator
// and, when the target opens, turns its solid colliders (target and descendants) into triggers.
void animate_target(ScriptHost::Impl& h, Scene& s, Entity tr, Entity target) {
    auto* c = s.world().get<TriggerComponent>(tr);
    if (!c) return;
    const bool toggles = !c->animation_back.empty();
    const bool opening = !toggles || !c->open;
    const std::string clip = opening ? c->animation : c->animation_back;
    const Entity a = animator_of(s, target);
    if (a.is_null()) {
        warn_once(h, tr, std::format("Trigger '{}': '{}' has no Animator to play '{}'", name_of(s, tr), name_of(s, target), clip));
    } else if (!clip.empty()) {
        bool played = false;
        if (auto* sys = animation::system_of(s)) {
            played = sys->play(s, a, clip, -1.0f, true);
        } else if (auto* an = s.world().get<animation::AnimatorComponent>(a)) {
            an->clip = clip; // the animation system has not run yet: it starts this clip
            an->playing = true;
            played = true;
        }
        if (!played) warn_once(h, tr, std::format("Trigger '{}': '{}' has no clip '{}'", name_of(s, tr), name_of(s, a), clip));
    }
    c = s.world().get<TriggerComponent>(tr);
    // Makes the target's solid colliders (target and descendants) triggers, remembering which.
    const auto make_passable = [&](bool three_d, bool two_d) {
        std::vector<Entity> stack{target};
        while (!stack.empty()) {
            const Entity e = stack.back();
            stack.pop_back();
            bool changed = false;
            if (auto* col = s.world().get<physics::ColliderComponent>(e); three_d && col && !col->is_trigger)
                col->is_trigger = changed = true;
            if (auto* col = s.world().get<physics::Collider2DComponent>(e); two_d && col && !col->is_trigger)
                col->is_trigger = changed = true;
            if (changed) c->opened_colliders.push_back(s.uuid(e));
            for (const Entity ch : s.children(e)) stack.push_back(ch);
        }
    };
    if (c->passable_when_open && opening && !c->open) {
        c->opened_colliders.clear();
        if (!c->swing) {
            // ADR-1371: when a clip plays and the target has solid 3D colliders, watch which node the
            // clip moves (swing_step) and hand those colliders to it, so they follow the swing.
            std::vector<TriggerComponent::SwingPose> rest;
            bool solid = false;
            std::vector<Entity> stack{target};
            while (!stack.empty()) {
                const Entity e = stack.back();
                stack.pop_back();
                if (const auto* col = s.world().get<physics::ColliderComponent>(e); col && !col->is_trigger) solid = true;
                if (const auto* t = s.world().get<Transform>(e)) rest.push_back({s.uuid(e), t->position, t->rotation});
                for (const Entity ch : s.children(e)) stack.push_back(ch);
            }
            const bool plays = !a.is_null() && !clip.empty();
            if (solid && plays) {
                c->swing_rest = std::move(rest);
                c->swing_wait = 120; // steps to wait for the clip to move something
                make_passable(false, true);
            } else {
                make_passable(true, true);
            }
        }
    } else if (!opening) {
        c->swing_wait = 0;
        c->swing_rest.clear();
        for (const Uuid& id : c->opened_colliders) {
            const Entity e = s.find(id);
            if (e.is_null()) continue;
            if (auto* col = s.world().get<physics::ColliderComponent>(e)) col->is_trigger = false;
            if (auto* col = s.world().get<physics::Collider2DComponent>(e)) col->is_trigger = false;
        }
        c->opened_colliders.clear();
    }
    c->open = opening;
}

// Swinging doors (ADR-1371): after an Animate trigger first opens, finds the node its clip moves
// (the moved node nearest the target) and gives it kinematic copies of the target's solid 3D
// colliders that do not already ride it, placed where they were, so the door blocks, pushes and
// clears the way as it swings (created at run time). The originals become triggers for good; the copies follow closing
// too. With nothing moving after `swing_wait` steps the colliders turn passable at once instead.
void swing_step(Scene& s, Entity tr) {
    auto* c = s.world().get<TriggerComponent>(tr);
    if (!c || c->swing_wait <= 0) return;
    const Entity target = c->target.empty() ? tr : s.find_by_name(c->target);
    if (target.is_null()) {
        c->swing_wait = 0;
        c->swing_rest.clear();
        return;
    }
    const auto depth = [&](Entity e) {
        int d = 0;
        for (Entity p = s.parent(e); !p.is_null() && e != target && d < 4096; p = s.parent(p), ++d)
            if (p == target) break;
        return d;
    };
    Entity moved;
    int best = std::numeric_limits<int>::max();
    TriggerComponent::SwingPose rest_of_moved;
    for (const auto& r : c->swing_rest) {
        const Entity e = s.find(r.id);
        const auto* t = e.is_null() ? nullptr : s.world().get<Transform>(e);
        if (!t) continue;
        const bool changed = math::length(t->position - r.position) > 1e-4f ||
                             std::abs(t->rotation.x * r.rotation.x + t->rotation.y * r.rotation.y + t->rotation.z * r.rotation.z +
                                      t->rotation.w * r.rotation.w) < 1.0f - 1e-6f;
        if (!changed) continue;
        const int d = e == target ? -1 : depth(e);
        if (d < best) {
            best = d;
            moved = e;
            rest_of_moved = r;
        }
    }
    if (moved.is_null()) {
        if (--c->swing_wait > 0) return;
        // Nothing moved: fall back to passable-at-once (ADR-0288).
        c->swing_rest.clear();
        c->opened_colliders.clear();
        std::vector<Entity> stack{target};
        while (!stack.empty()) {
            const Entity e = stack.back();
            stack.pop_back();
            if (auto* col = s.world().get<physics::ColliderComponent>(e); col && !col->is_trigger) {
                col->is_trigger = true;
                c->opened_colliders.push_back(s.uuid(e));
            }
            for (const Entity ch : s.children(e)) stack.push_back(ch);
        }
        return;
    }
    // The moved node's world matrix at rest: its parent has not moved (it is the topmost mover).
    const Entity parent = s.parent(moved);
    const Vec3 scale = s.world().get<Transform>(moved)->scale;
    const math::Mat4 rest_world = (parent.is_null() ? math::Mat4{} : s.world_matrix(parent)) *
                                  math::Mat4::trs(rest_of_moved.position, rest_of_moved.rotation, scale);
    const math::Mat4 to_moved = math::inverse(rest_world);
    const auto inside_moved = [&](Entity e) {
        for (int d = 0; !e.is_null() && d < 4096; e = s.parent(e), ++d)
            if (e == moved) return true;
        return false;
    };
    std::vector<Entity> solid;
    std::vector<Entity> stack{target};
    while (!stack.empty()) {
        const Entity e = stack.back();
        stack.pop_back();
        if (const auto* col = s.world().get<physics::ColliderComponent>(e); col && !col->is_trigger && !inside_moved(e))
            solid.push_back(e);
        for (const Entity ch : s.children(e)) stack.push_back(ch);
    }
    for (const Entity x : solid) {
        const physics::ColliderComponent col = *s.world().get<physics::ColliderComponent>(x);
        const math::Mat4 local = to_moved * s.world_matrix(x);
        const Entity proxy = s.create(name_of(s, x) + " Swing", moved);
        auto* t = s.world().get<Transform>(proxy);
        math::decompose(local, t->position, t->rotation, t->scale);
        s.world().add<physics::ColliderComponent>(proxy, col);
        physics::RigidBodyComponent rb;
        rb.type = physics::BodyType::Kinematic;
        rb.gravity_scale = 0;
        s.world().add<physics::RigidBodyComponent>(proxy, rb);
        s.world().get<physics::ColliderComponent>(x)->is_trigger = true;
    }
    c = s.world().get<TriggerComponent>(tr);
    c->swing = true;
    c->swing_wait = 0;
    c->swing_rest.clear();
}

// Payload of `triggered` and `talked` (ADR-0298): who set the trigger off, as the entity id
// (`scene.find_id(payload.by)`) and its name.
Value trigger_payload(Scene& s, Entity who) {
    Value p = Value::object();
    if (who.is_null() || !s.world().alive(who)) return p;
    p.set("by", s.uuid(who).to_string());
    p.set("by_name", name_of(s, who));
    return p;
}

void triggers(ScriptHost::Impl& h, Scene& s, physics::PhysicsWorld* pw, TagCache& tags, std::vector<Entity>& doomed) {
    std::vector<Entity> list;
    s.world().each<TriggerComponent>([&](Entity e, TriggerComponent&) { list.push_back(e); });
    if (list.empty()) return;
    auto& b = h.behaviours;
    const auto say = [&](Entity tr, float time, std::string text) {
        if (text.empty()) return;
        b.message = std::move(text);
        b.message_left = time > 0 ? time : 1e9f;
        b.message_owner = time > 0 ? Uuid{} : s.uuid(tr);
    };
    for (const Entity tr : list) swing_step(s, tr);
    for (const Entity tr : list) {
        const TriggerComponent cfg = *s.world().get<TriggerComponent>(tr);
        Box box = bounds_of(s, tr);
        box.h += Vec3{0.15f}; // a solid door is touched from the side, never overlapped
        Entity who;
        for (const Entity t : tags.get(cfg.player_tag)) {
            if (t == tr || !s.world().alive(t)) continue;
            if (const auto* hp = s.world().get<HealthComponent>(t); hp && hp->dead) continue;
            if (touches(s, pw, tr, box, t, bounds_of(s, t), 0.15f)) who = t;
        }
        auto* c = s.world().get<TriggerComponent>(tr);
        const bool entered = !who.is_null() && !c->inside;
        c->inside = !who.is_null();
        if (who.is_null()) {
            c->used = false;
            c->line = 0;
            continue;
        }
        if (cfg.once && c->fired) continue;
        const std::vector<std::string> lines = dialogue_lines(cfg.message);
        if (cfg.press_to_use) {
            if (c->used) continue;
            if (!action_pressed(h, input_for(h, who), "interact")) {
                if (entered || b.message_left <= 0) say(tr, 0, cfg.prompt.empty() ? "Press " + interact_key(h) : cfg.prompt);
                continue;
            }
            c = s.world().get<TriggerComponent>(tr);
            c->used = true;
            if (b.message_owner == s.uuid(tr)) b.message_left = 0; // the prompt goes away
        } else if (!entered) {
            continue;
        }
        if (!cfg.required_item.empty() && cfg.line == 0) {
            if (gameplay::item_count(s, who, cfg.required_item) == 0) {
                say(tr, cfg.message_time, cfg.locked_message.empty() ? "You need a " + cfg.required_item : cfg.locked_message);
                continue;
            }
            if (cfg.consume_item) (void)gameplay::remove_item(s, who, cfg.required_item, 1);
            c = s.world().get<TriggerComponent>(tr);
        }
        if (cfg.press_to_use && lines.size() > 1) {
            const std::size_t at = static_cast<std::size_t>(std::max(cfg.line, 0));
            const bool last = at + 1 >= lines.size();
            say(tr, last ? cfg.message_time : 0.0f, lines[std::min(at, lines.size() - 1)]);
            if (at == 0) gameplay::emit_event(s, "talked", trigger_payload(s, who), tr);
            if (!last) {
                c->line = static_cast<int>(at + 1);
                c->used = false; // the next press shows the next line
                continue;
            }
            c->line = 0;
        } else {
            std::string text = cfg.message;
            std::replace(text.begin(), text.end(), '|', ' ');
            say(tr, cfg.message_time, text);
        }
        c->fired = true;
        const Entity target = cfg.target.empty() ? tr : s.find_by_name(cfg.target);
        if (cfg.action != TriggerAction::None && cfg.action != TriggerAction::Win && target.is_null()) {
            warn_once(h, tr, std::format("Trigger '{}': no object named '{}'", name_of(s, tr), cfg.target));
        } else {
            switch (cfg.action) {
                case TriggerAction::None: break;
                case TriggerAction::Start:
                    if (auto* mp = s.world().get<MovingPlatformComponent>(target)) {
                        mp->triggered = true;
                        mp->started = true;
                    } else {
                        warn_once(h, tr, std::format("Trigger '{}': '{}' has no Moving Platform to start", name_of(s, tr),
                                                     name_of(s, target)));
                    }
                    break;
                case TriggerAction::Remove:
                    if (std::find(doomed.begin(), doomed.end(), target) == doomed.end()) doomed.push_back(target);
                    break;
                case TriggerAction::Animate: animate_target(h, s, tr, target); break;
                case TriggerAction::Show: set_visible_tree(s, target, true); break;
                case TriggerAction::Hide: set_visible_tree(s, target, false); break;
                case TriggerAction::Win: {
                    const Entity r = rules_entity(s);
                    if (!r.is_null()) end_game(s, r, true);
                    else gameplay::emit_event(s, "game_won", Value::object(), tr);
                    break;
                }
            }
        }
        if (!cfg.sound.empty())
            if (auto* a = audio::engine_of(s)) {
                audio::OneShot o;
                o.position = box.c;
                if (auto st = a->play_one_shot(cfg.sound, o); !st) warn_once(h, tr, std::format("Trigger sound '{}': {}", cfg.sound, st.error().message));
            }
        gameplay::emit_event(s, "triggered", trigger_payload(s, who), tr, tr);
    }
}

// ---- Interactable (ADR-1339) ----------------------------------------------------------------------

// Gap between two boxes (0 when they touch or overlap); flat boxes ignore Z.
float box_gap(const Box& a, const Box& b) {
    const bool flat = a.flat || b.flat;
    float sq = 0;
    for (int i = 0; i < (flat ? 2 : 3); ++i) {
        const float d = std::fabs(a.c[i] - b.c[i]) - a.h[i] - b.h[i];
        if (d > 0) sq += d * d;
    }
    return std::sqrt(sq);
}

// Where the player looks from and towards (unit vector): the view of First Person Movement, the
// facing of Top Down and Platformer Movement, else the entity's -Z axis (its forward).
std::pair<Vec3, Vec3> player_view(Scene& s, Entity p) {
    Vec3 from = world_pos(s, p);
    Vec3 dir{0, 0, -1};
    if (const auto* fp = s.world().get<FirstPersonMovementComponent>(p)) {
        from += Vec3{0, fp->initialised ? fp->eye : fp->eye_height, 0};
        dir = math::Quat::euler(fp->pitch * kDegToRad, fp->yaw * kDegToRad, 0).rotate({0, 0, -1});
    } else if (const auto* td = s.world().get<TopDownMovementComponent>(p)) {
        dir = td->facing;
    } else if (const auto* pm = s.world().get<PlatformerMovementComponent>(p)) {
        dir = {pm->facing < 0 ? -1.0f : 1.0f, 0, 0};
    } else if (const auto* w = s.world().get<scene::WorldTransform>(p)) {
        dir = -w->matrix[2].xyz();
    } else if (const auto* t = s.world().get<Transform>(p)) {
        dir = t->rotation.rotate({0, 0, -1});
    }
    const float len = math::length(dir);
    return {from, len > 1e-5f ? dir / len : Vec3{0, 0, -1}};
}

// Degrees between the player's view and the object, less the angle the object's bounds cover.
float view_angle(Scene& s, Entity p, const Box& target) {
    const auto [from, dir] = player_view(s, p);
    Vec3 to = target.c - from;
    if (target.flat) to.z = 0;
    const float dist = math::length(to);
    const float radius = math::length(target.flat ? Vec3{target.h.x, target.h.y, 0} : target.h);
    if (dist <= radius || dist < 1e-5f) return 0;
    const float cosv = math::clamp(math::dot(dir, to / dist), -1.0f, 1.0f);
    const float a = std::acos(cosv) - std::asin(math::clamp(radius / dist, 0.0f, 1.0f));
    return std::max(a, 0.0f) / kDegToRad;
}

bool can_use(const InteractableComponent& c) { return c.enabled && !(c.once && c.uses > 0) && c.cooldown_left <= 0; }

// Nothing solid between the player's view point and `point` (ADR-1340). Triggers, the player
// and its children, and the object and its children do not block.
bool clear_to(Scene& s, physics::PhysicsWorld* pw, Entity p, Entity e, const Box& target, Vec3 point) {
    Vec3 from = player_view(s, p).first;
    if (target.flat) from.z = target.c.z, point.z = target.c.z;
    const Vec3 to = point - from;
    float left = math::length(to);
    if (left < 1e-4f) return true;
    const Vec3 dir = to / left;
    Entity skip = p;
    for (int i = 0; i < 16 && left > 1e-3f; ++i) {
        const auto hit = target.flat ? pw->raycast_2d({from.x, from.y}, {dir.x, dir.y}, left, physics::kAllLayers, skip)
                                     : pw->raycast(from, dir, left, physics::kAllLayers, skip);
        if (!hit) return true;
        const Entity he = hit->entity;
        if (he == e || s.is_descendant(he, e)) return true;
        const auto* c3 = s.world().get<physics::ColliderComponent>(he);
        const auto* c2 = s.world().get<physics::Collider2DComponent>(he);
        const bool trigger = (c3 && c3->is_trigger) || (c2 && c2->is_trigger);
        if (!trigger && he != p && !s.is_descendant(he, p)) return false;
        const float step = std::max(hit->distance, 0.0f) + 1e-3f;
        from += dir * step;
        left -= step;
        skip = he;
    }
    return true;
}

// The object is in sight when the player sees its centre or, failing that, any corner of its
// bounds pulled in to 80 % (ADR-1451), so an object half behind a wall is still offered. 2D
// objects try the four corners of their rectangle, 3D ones the eight of their box.
bool in_sight(Scene& s, physics::PhysicsWorld* pw, Entity p, Entity e, const Box& target) {
    if (!pw) return true;
    if (clear_to(s, pw, p, e, target, target.c)) return true;
    constexpr float kInset = 0.8f;
    const Vec3 h = target.h * kInset;
    if (math::dot(h, h) < 1e-8f) return false;
    const int corners = target.flat ? 4 : 8;
    for (int i = 0; i < corners; ++i) {
        const Vec3 corner = target.c + Vec3{(i & 1) ? h.x : -h.x, (i & 2) ? h.y : -h.y, target.flat ? 0.0f : ((i & 4) ? h.z : -h.z)};
        if (clear_to(s, pw, p, e, target, corner)) return true;
    }
    return false;
}

// The built-in highlight (ADR-1340): on while focused and usable, the old colour back after.
// The colour the highlight tints on `e`: its Sprite tint, else its MeshRenderer base colour.
math::Color* tint_of(Scene& s, Entity e) {
    if (!s.world().alive(e)) return nullptr;
    if (auto* sp = s.world().get<scene::SpriteComponent>(e)) return &sp->tint;
    if (auto* mr = s.world().get<scene::MeshRendererComponent>(e)) return &mr->base_color;
    return nullptr;
}

bool same_color(const math::Color& a, const math::Color& b) {
    return a.r == b.r && a.g == b.g && a.b == b.b && a.a == b.a;
}

// ADR-1454: the object and its children (not those that are Interactables of their own) are
// tinted; going out restores each colour the highlight still owns, so a colour a script set
// while lit stays.
void interact_highlight(Scene& s, Entity e, InteractableComponent& c) {
    const bool want = c.focused && c.highlight > 0 && can_use(c);
    if (want == c.lit) return;
    if (want) {
        const float k = math::clamp(c.highlight, 0.0f, 1.0f);
        c.tinted.clear();
        std::vector<Entity> todo{e};
        for (std::size_t i = 0; i < todo.size(); ++i) {
            const Entity x = todo[i];
            if (x != e && s.world().get<InteractableComponent>(x)) continue;
            if (math::Color* col = tint_of(s, x)) {
                InteractableComponent::Tinted t{x, *col, *col};
                t.to.r += (c.highlight_color.r - col->r) * k;
                t.to.g += (c.highlight_color.g - col->g) * k;
                t.to.b += (c.highlight_color.b - col->b) * k;
                *col = t.to;
                c.tinted.push_back(t);
            }
            for (const Entity ch : s.children(x)) todo.push_back(ch);
        }
        c.lit = !c.tinted.empty();
    } else {
        for (const auto& t : c.tinted)
            if (math::Color* col = tint_of(s, t.entity); col && same_color(*col, t.to)) *col = t.from;
        c.tinted.clear();
        c.lit = false;
    }
}

std::string interact_prompt(ScriptHost::Impl& h, const InteractableComponent& c) {
    const std::string key = key_for(h, c.action, "Interact");
    if (c.prompt.empty()) return (c.hold_time > 0 ? "Hold " : "Press ") + key + " to interact";
    std::string out = c.prompt;
    for (std::size_t at = out.find("{key}"); at != std::string::npos; at = out.find("{key}", at + key.size()))
        out.replace(at, 5, key);
    return out;
}

Value interact_payload(Scene& s, Entity who, std::uint32_t uses) {
    Value p = trigger_payload(s, who);
    p.set("uses", static_cast<double>(uses));
    return p;
}

// One use: counts it, starts the cooldown, plays the sound and tells both sides' scripts.
void interact_now(ScriptHost::Impl& h, Scene& s, Entity e, Entity who) {
    auto* c = s.world().get<InteractableComponent>(e);
    if (!c) return;
    ++c->uses;
    c->cooldown_left = c->cooldown;
    c->hold = 0;
    const std::uint32_t uses = c->uses;
    const std::string sound = c->sound;
    play_at(h, s, e, sound, "Interactable");
    gameplay::emit_event(s, "interacted", interact_payload(s, who, uses), who.is_null() ? e : who, e);
    if (!who.is_null() && s.world().alive(who)) {
        Value p = Value::object();
        p.set("target", s.uuid(e).to_string());
        p.set("target_name", name_of(s, e));
        gameplay::emit_event(s, "interacted_with", std::move(p), e, who);
    }
}

void interactables(ScriptHost::Impl& h, Scene& s, physics::PhysicsWorld* pw, TagCache& tags, float dt, bool active) {
    auto& b = h.behaviours;
    std::vector<Entity> list;
    s.world().each<InteractableComponent>([&](Entity e, InteractableComponent& c) {
        list.push_back(e);
        if (active && c.cooldown_left > 0) c.cooldown_left = std::max(0.0f, c.cooldown_left - dt);
    });
    // Players: every entity any Interactable's tag matches, in a stable order.
    std::vector<Entity> players;
    if (active)
        for (const Entity e : list)
            for (const Entity p : tags.get(s.world().get<InteractableComponent>(e)->player_tag))
                if (std::find(players.begin(), players.end(), p) == players.end()) players.push_back(p);
    std::sort(players.begin(), players.end(), [](Entity a, Entity c) { return a.index < c.index; });
    std::unordered_map<Entity, Entity, ecs::EntityHash> focus;
    for (const Entity p : players) {
        if (!s.world().alive(p)) continue;
        if (const auto* hp = s.world().get<HealthComponent>(p); hp && hp->dead) continue;
        if (b.locked_player == p) continue; // talking
        const Box pb = bounds_of(s, p);
        Entity best;
        std::int32_t best_priority = 0;
        float best_gap = 0;
        for (const Entity e : list) {
            if (e == p) continue;
            const auto& c = *s.world().get<InteractableComponent>(e);
            if (!c.enabled || (c.once && c.uses > 0)) continue;
            const auto& tagged = tags.get(c.player_tag);
            if (std::find(tagged.begin(), tagged.end(), p) == tagged.end()) continue;
            const Box eb = bounds_of(s, e);
            const float gap = box_gap(eb, pb);
            if (gap > c.range) continue;
            if (c.max_angle > 0 && c.max_angle < 180 && view_angle(s, p, eb) > c.max_angle) continue;
            const bool better = best.is_null() || c.priority > best_priority || (c.priority == best_priority && gap < best_gap);
            if (!better || (c.line_of_sight && !in_sight(s, pw, p, e, eb))) continue;
            if (best.is_null() || c.priority > best_priority || (c.priority == best_priority && gap < best_gap)) {
                best = e;
                best_priority = c.priority;
                best_gap = gap;
            }
        }
        if (!best.is_null()) focus[p] = best;
    }
    // Focus changes, in player order: blur the old one first.
    std::vector<Entity> known;
    for (const auto& [p, e] : b.interact_focus) known.push_back(p);
    for (const auto& [p, e] : focus)
        if (std::find(known.begin(), known.end(), p) == known.end()) known.push_back(p);
    std::sort(known.begin(), known.end(), [](Entity a, Entity c) { return a.index < c.index; });
    for (const Entity p : known) {
        const auto old_it = b.interact_focus.find(p);
        const auto new_it = focus.find(p);
        const Entity old_e = old_it == b.interact_focus.end() ? Entity{} : old_it->second;
        const Entity new_e = new_it == focus.end() ? Entity{} : new_it->second;
        if (old_e == new_e) continue;
        if (!old_e.is_null() && s.world().alive(old_e) && s.world().has<InteractableComponent>(old_e)) {
            s.world().get<InteractableComponent>(old_e)->hold = 0;
            gameplay::emit_event(s, "interact_blur", trigger_payload(s, p), s.world().alive(p) ? p : old_e, old_e);
        }
        if (!new_e.is_null() && s.world().alive(new_e)) gameplay::emit_event(s, "interact_focus", trigger_payload(s, p), p, new_e);
    }
    for (const Entity e : list)
        if (s.world().alive(e) && s.world().has<InteractableComponent>(e)) s.world().get<InteractableComponent>(e)->focused = false;
    // Event listeners may have removed an Interactable.
    std::erase_if(focus, [&](const auto& kv) { return !s.world().alive(kv.second) || !s.world().has<InteractableComponent>(kv.second); });
    b.interact_focus = focus;
    for (const auto& [p, e] : focus) s.world().get<InteractableComponent>(e)->focused = true;
    // Input, then the prompts.
    struct Prompt {
        Entity player, target;
        std::string text;
    };
    std::vector<Prompt> prompts;
    for (const Entity p : known) {
        const auto it = focus.find(p);
        if (it == focus.end()) continue;
        const Entity e = it->second;
        if (!s.world().alive(e) || !s.world().has<InteractableComponent>(e)) continue;
        const InteractableComponent cfg = *s.world().get<InteractableComponent>(e);
        const gameplay::InputSource* in = input_for(h, p);
        bool use = false;
        if (cfg.hold_time <= 0) {
            use = can_use(cfg) && action_pressed(h, in, cfg.action);
        } else {
            auto* c = s.world().get<InteractableComponent>(e);
            if (!action_down(h, in, cfg.action)) {
                c->hold = 0;
                c->wait_release = false;
            } else if (!c->wait_release && can_use(*c)) {
                c->hold += dt;
                if (c->hold >= cfg.hold_time) {
                    use = true;
                    c->wait_release = true;
                }
            }
        }
        if (use) interact_now(h, s, e, p);
        if (!cfg.show_prompt) continue;
        const auto* c = s.world().alive(e) && s.world().has<InteractableComponent>(e) ? s.world().get<InteractableComponent>(e) : nullptr;
        if (!c || !can_use(*c)) continue;
        std::string text = interact_prompt(h, *c);
        if (cfg.hold_time > 0 && c->hold > 0)
            text += std::format(" ({}%)", static_cast<int>(std::min(c->hold / cfg.hold_time, 1.0f) * 100.0f));
        prompts.push_back({p, e, std::move(text)});
    }
    // Highlights follow focus and usability.
    for (const Entity e : list)
        if (s.world().alive(e))
            if (auto* c = s.world().get<InteractableComponent>(e)) interact_highlight(s, e, *c);
    // One prompt as is; several players' prompts side by side, each named (ADR-1340).
    if (prompts.empty()) {
        const Entity owner = s.find(b.message_owner);
        if (!owner.is_null() && s.world().has<InteractableComponent>(owner)) b.message_left = 0;
        return;
    }
    std::string text = prompts.size() == 1 ? prompts[0].text : std::string{};
    if (prompts.size() > 1)
        for (const auto& pr : prompts) {
            if (!text.empty()) text += "    ";
            text += name_of(s, pr.player) + ": " + pr.text;
        }
    const Uuid owner = s.uuid(prompts[0].target);
    if (b.message_owner != owner || b.message != text || b.message_left <= 0) {
        b.message = std::move(text);
        b.message_left = 1e9f;
        b.message_owner = owner;
    }
}

// The newest message (from a trigger or a pickup) stays up for its time, or while its trigger is touched.
void messages(ScriptHost::Impl& h, Scene& s, float dt) {
    auto& b = h.behaviours;
    if (!b.message_owner.is_nil()) {
        const Entity owner = s.find(b.message_owner);
        const auto* oc = owner.is_null() ? nullptr : s.world().get<TriggerComponent>(owner);
        const auto* cc = owner.is_null() ? nullptr : s.world().get<ConversationComponent>(owner);
        const auto* ic = owner.is_null() ? nullptr : s.world().get<InteractableComponent>(owner);
        if (!(oc && oc->inside) && !(cc && cc->inside && !cc->talking) && !(ic && ic->focused)) b.message_left = 0;
    }
    if (b.message_left > 0) b.message_left -= dt;
    const bool show = b.message_left > 0;
    if (!show && !b.message_shown) return;
    b.message_shown = show;
    show_message(s, show ? b.message : std::string{});
}

// ---- conversations (ADR-0351) -----------------------------------------------------------------

constexpr const char* kDialogueName = "Dialogue (Conversation)";
constexpr int kMaxChoices = 6;        // slots of the built-in box; more choices scroll (ADR-1609)
constexpr int kMaxCustomChoices = 32; // an authored box may have up to this many Choice N parts

// The Face layer of the starter characters: 0 neutral, 1 talk, 2 smile, 3 frown, 4 surprise.
int expression_for(std::string_view emotion) {
    std::string e;
    for (const char ch : emotion) e.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    for (const char* w : {"smile", "happy", "joy", "laugh", "glad", "warm", "pleased", "grin", "amused", "kind"})
        if (e.find(w) != std::string::npos) return 2;
    for (const char* w : {"frown", "sad", "angry", "anger", "mad", "upset", "worried", "disgust", "annoyed", "stern", "cold", "hurt"})
        if (e.find(w) != std::string::npos) return 3;
    for (const char* w : {"surprise", "shock", "scared", "afraid", "fear", "gasp", "amazed", "startled"})
        if (e.find(w) != std::string::npos) return 4;
    return 0;
}

// Bytes of `text` covering its first `chars` UTF-8 characters.
std::size_t utf8_prefix(std::string_view text, std::size_t chars) {
    std::size_t i = 0;
    while (i < text.size() && chars > 0) {
        ++i;
        while (i < text.size() && (static_cast<unsigned char>(text[i]) & 0xC0) == 0x80) ++i;
        --chars;
    }
    return i;
}
std::size_t utf8_length(std::string_view text) {
    std::size_t n = 0;
    for (const char ch : text)
        if ((static_cast<unsigned char>(ch) & 0xC0) != 0x80) ++n;
    return n;
}

// The object a speaker name refers to: the `speakers` mapping ("Guard=Gate Guard; You=Player"),
// else the object with that name, else the conversation's own object when the names match.
Entity speaker_entity(Scene& s, const ConversationComponent& cfg, Entity owner, Entity player, std::string_view speaker) {
    if (speaker.empty()) return {};
    std::string name(speaker);
    std::string_view map = cfg.speakers;
    while (!map.empty()) {
        const std::size_t semi = std::min(map.find(';'), map.size());
        std::string_view pair = map.substr(0, semi);
        map = semi < map.size() ? map.substr(semi + 1) : std::string_view{};
        const std::size_t eq = pair.find('=');
        if (eq == std::string_view::npos) continue;
        auto trim_sv = [](std::string_view v) {
            while (!v.empty() && v.front() == ' ') v.remove_prefix(1);
            while (!v.empty() && v.back() == ' ') v.remove_suffix(1);
            return v;
        };
        if (trim_sv(pair.substr(0, eq)) == speaker) {
            name = std::string(trim_sv(pair.substr(eq + 1)));
            break;
        }
    }
    if (name == "Player" && !player.is_null()) return player;
    const Entity e = s.find_by_name(name);
    if (!e.is_null()) return e;
    if (name_of(s, owner) == name) return owner;
    return {};
}

Entity child_named(Scene& s, Entity parent, std::string_view name) {
    for (const Entity c : s.children(parent))
        if (const auto* n = s.world().get<scene::Name>(c); n && n->value == name) return c;
    return {};
}

void set_ui_text(Scene& s, Entity e, std::string_view text, std::optional<math::Color> color = math::Color{1, 1, 1, 1}) {
    if (e.is_null()) return;
    if (auto* t = s.world().get<gameui::UiTextComponent>(e)) {
        if (t->text != text) t->text = std::string(text);
        if (color) t->color = *color;
    }
    if (auto* r = s.world().get<gameui::UiRectComponent>(e)) r->visible = !text.empty();
}

// The dialogue box: canvas > Box > Speaker, Text, Choice 1..6, Hint. Built on first use.
Entity dialogue_box(Scene& s) {
    const Entity root = s.find_by_name(kDialogueName);
    if (!root.is_null() && !s.children(root).empty()) return s.children(root).front();
    if (!root.is_null()) s.destroy(root);
    const Entity canvas_e = s.create(kDialogueName);
    gameui::UiCanvasComponent canvas;
    canvas.sort_order = 56;
    s.world().add<gameui::UiCanvasComponent>(canvas_e, canvas);
    const Entity box = s.create("Box", canvas_e);
    gameui::UiRectComponent r;
    r.anchor_min = r.anchor_max = {0.5f, 1};
    r.pivot = {0.5f, 1};
    r.position = {0, -36};
    r.size = {1120, 300};
    s.world().add<gameui::UiRectComponent>(box, r);
    gameui::UiPanelComponent panel;
    panel.color = {0.05f, 0.06f, 0.09f, 0.88f};
    s.world().add<gameui::UiPanelComponent>(box, panel);
    gameui::UiAccessibleComponent acc;
    acc.keep_clear = true; // subtitles (sound captions) go above the box (ADR-1342)
    s.world().add<gameui::UiAccessibleComponent>(box, acc);
    const auto text = [&](const char* name, Vec2 anchor, Vec2 pivot, Vec2 pos, Vec2 size, float font, gameui::TextAlign align, bool bold) {
        const Entity e = hud_text(s, box, name, anchor, pivot, pos, size, font, align);
        if (auto* t = s.world().get<gameui::UiTextComponent>(e)) {
            t->bold = bold;
            t->vertical_align = gameui::VerticalAlign::Top;
            t->wrap = true;
        }
        return e;
    };
    (void)text("Speaker", {0, 0}, {0, 0}, {32, 18}, {1056, 40}, 30, gameui::TextAlign::Left, true);
    (void)text("Text", {0, 0}, {0, 0}, {32, 64}, {1056, 120}, 28, gameui::TextAlign::Left, false);
    for (int i = 0; i < kMaxChoices; ++i) {
        const std::string n = "Choice " + std::to_string(i + 1);
        (void)text(n.c_str(), {0, 0}, {0, 0}, {48, 64.0f + 36.0f * static_cast<float>(i)}, {1040, 34}, 26, gameui::TextAlign::Left, false);
    }
    (void)text("Hint", {1, 1}, {1, 1}, {-28, -14}, {520, 26}, 20, gameui::TextAlign::Right, false);
    return box;
}

void hide_dialogue_box(Scene& s) {
    const Entity root = s.find_by_name(kDialogueName);
    if (root.is_null() || s.children(root).empty()) return;
    if (auto* r = s.world().get<gameui::UiRectComponent>(s.children(root).front())) r->visible = false;
}

// A descendant of `root` by name, nearest first (custom dialogue boxes nest their parts freely).
Entity descendant_named(Scene& s, Entity root, std::string_view name) {
    std::vector<Entity> queue{root};
    for (std::size_t i = 0; i < queue.size() && i < 4096; ++i) {
        for (const Entity c : s.children(queue[i])) {
            if (const auto* n = s.world().get<scene::Name>(c); n && n->value == name) return c;
            queue.push_back(c);
        }
    }
    return {};
}

// `custom` is an authored box (ADR-1377): its parts are found at any depth and keep their colours.
// Scrolling choices (ADR-1609): a conversation may offer more choices than the box has slots
// (six built in, or an authored box's Choice 1..N parts). The slots show a window that follows
// the highlighted choice, moving only as far as needed, and the hint counts "3/9".
void draw_dialogue(ScriptHost::Impl& h, Scene& s, ScriptHost::Impl::Behaviours::Talk& t, Entity custom = {}) {
    const Entity box = custom.is_null() ? dialogue_box(s) : custom;
    if (auto* r = s.world().get<gameui::UiRectComponent>(box)) r->visible = true;
    const auto part = [&](std::string_view name) {
        return custom.is_null() ? child_named(s, box, name) : descendant_named(s, box, name);
    };
    // Empty parts of an authored box are hidden so its own frames around them disappear too.
    const auto put = [&](Entity e, std::string_view text, std::optional<math::Color> color = math::Color{1, 1, 1, 1}) {
        set_ui_text(s, e, text, color);
        if (!custom.is_null() && !e.is_null())
            if (auto* r = s.world().get<gameui::UiRectComponent>(e)) r->visible = !text.empty();
    };
    const gameplay::DialogueRunner& run = *t.runner;
    const bool choosing = run.state() == gameplay::DialogueState::Choice;
    const std::optional<math::Color> keep;
    const std::optional<math::Color> accent = custom.is_null() ? std::optional(math::Color{1.0f, 0.78f, 0.38f, 1}) : keep;
    const std::optional<math::Color> dim = custom.is_null() ? std::optional(math::Color{0.75f, 0.78f, 0.85f, 1}) : keep;
    if (choosing) {
        put(part("Speaker"), run.line().speaker_label, accent);
        put(part("Text"), {});
        const auto& ch = run.choices();
        const int n = static_cast<int>(ch.size());
        int slots = kMaxChoices;
        if (!custom.is_null()) {
            slots = 0;
            while (slots < kMaxCustomChoices && !part("Choice " + std::to_string(slots + 1)).is_null()) ++slots;
        }
        const int sel_i = std::clamp(t.selected, 0, std::max(n - 1, 0));
        if (sel_i < t.first_choice) t.first_choice = sel_i;
        if (slots > 0 && sel_i >= t.first_choice + slots) t.first_choice = sel_i - slots + 1;
        t.first_choice = std::clamp(t.first_choice, 0, std::max(n - slots, 0));
        for (int i = 0; i < std::max(slots, kMaxChoices); ++i) {
            const Entity e = part("Choice " + std::to_string(i + 1));
            const int c = t.first_choice + i;
            if (i >= slots || c >= n) {
                put(e, {});
                continue;
            }
            const bool sel = c == t.selected;
            put(e, (sel ? "> " : "   ") + ch[static_cast<std::size_t>(c)].text, sel ? accent : dim);
        }
        const std::string count = n > slots ? std::format("({}/{}) ", sel_i + 1, n) : std::string{};
        put(part("Hint"), "W/S choose " + count + "  " + interact_key(h) + " select", dim);
        return;
    }
    t.first_choice = 0;
    for (int i = 0; i < kMaxCustomChoices; ++i) {
        const Entity e = part("Choice " + std::to_string(i + 1));
        if (e.is_null() && i >= kMaxChoices) break;
        put(e, {});
    }
    const std::string& full = run.line().text;
    const std::string shown = full.substr(0, utf8_prefix(full, static_cast<std::size_t>(t.shown)));
    put(part("Speaker"), run.line().speaker_label, accent);
    // the narrator's lines (no speaker) are set in a softer colour
    put(part("Text"), shown.empty() ? std::string(" ") : shown,
                !custom.is_null() ? keep
                : run.line().speaker.empty() ? std::optional(math::Color{0.82f, 0.85f, 0.92f, 1})
                                             : std::optional(math::Color{1, 1, 1, 1}));
    const bool waiting = run.state() == gameplay::DialogueState::Waiting;
    put(part("Hint"), waiting ? std::string{} : interact_key(h) + " continue", dim);
}

void set_expression(Scene& s, Entity speaker, int expression) {
    if (speaker.is_null() || !s.world().alive(speaker)) return;
    const Entity a = animator_of(s, speaker);
    if (a.is_null()) return;
    if (auto* sys = animation::system_of(s)) (void)sys->set_parameter(s, a, "expression", static_cast<float>(expression));
}

// The entity carrying a character's Eyes: the object itself or its Animator below it.
Entity eyes_of(Scene& s, Entity e) {
    if (e.is_null() || !s.world().alive(e)) return {};
    if (s.world().has<animation::EyesComponent>(e)) return e;
    const Entity a = animator_of(s, e);
    return !a.is_null() && s.world().has<animation::EyesComponent>(a) ? a : Entity{};
}

// Speaker looks at the listener, everyone else in the conversation at the speaker. The first
// turn saves each participant's own target so the end of the conversation can restore it.
template <typename Talk>
void look_at_speaker(Scene& s, Talk& t, Entity owner, Entity speaker) {
    const Entity people[2]{owner, t.player};
    for (int i = 0; i < 2; ++i) {
        const Entity eyes = eyes_of(s, people[i]);
        if (eyes.is_null()) continue;
        auto* ec = s.world().get<animation::EyesComponent>(eyes);
        if (std::none_of(t.gaze_saved.begin(), t.gaze_saved.end(), [&](const auto& g) { return g.first == eyes; }))
            t.gaze_saved.emplace_back(eyes, ec->target);
        Entity look = speaker;
        if (speaker.is_null() || eyes_of(s, speaker) == eyes || speaker == people[i]) look = people[1 - i];
        if (!look.is_null() && s.world().alive(look) && look != people[i]) ec->target = s.uuid(look);
    }
}

// The entity carrying a character's Expression: the object itself or its Animator below it.
Entity expression_of(Scene& s, Entity e) {
    if (e.is_null() || !s.world().alive(e)) return {};
    if (s.world().has<animation::ExpressionComponent>(e)) return e;
    const Entity a = animator_of(s, e);
    return !a.is_null() && s.world().has<animation::ExpressionComponent>(a) ? a : Entity{};
}

// A participant's face for this line (ADR-0364). With an Expression component the line's emotion
// drives it (any emotion name or mix; other words map through the Face layer's families) and the
// Face layer stays neutral; listeners with a neutral face look attentive. Without one, the Face
// layer's expression parameter as before. `emotion` "" = back to the participant's own emotion.
template <typename Talk>
void perform(Scene& s, Talk& t, Entity who, std::string_view emotion, bool listening) {
    const Entity x = expression_of(s, who);
    if (x.is_null()) {
        set_expression(s, who, emotion.empty() ? 0 : expression_for(emotion));
        return;
    }
    auto* ec = s.world().get<animation::ExpressionComponent>(x);
    auto saved = std::find_if(t.emotion_saved.begin(), t.emotion_saved.end(), [&](const auto& g) { return g.first == x; });
    if (saved == t.emotion_saved.end()) {
        t.emotion_saved.emplace_back(x, ec->emotion);
        saved = std::prev(t.emotion_saved.end());
    }
    std::string next = saved->second;
    if (!emotion.empty()) {
        if (!animation::parse_emotion(emotion).empty()) next = std::string(emotion);
        else if (const int f = expression_for(emotion); f != 0) next = f == 2 ? "happy" : f == 3 ? "sad" : "surprised";
    }
    if (emotion.empty() && listening) {
        const auto own = animation::parse_emotion(saved->second);
        if (own.empty() || (own.size() == 1 && own[0].name == "neutral")) next = "listening";
    }
    ec->emotion = std::move(next);
    set_expression(s, who, 0);
}

template <typename Talk>
void restore_emotions(Scene& s, Talk& t) {
    for (const auto& [x, emotion] : t.emotion_saved)
        if (s.world().alive(x))
            if (auto* ec = s.world().get<animation::ExpressionComponent>(x)) ec->emotion = emotion;
    t.emotion_saved.clear();
}

template <typename Talk>
void restore_gaze(Scene& s, Talk& t) {
    for (const auto& [eyes, target] : t.gaze_saved)
        if (s.world().alive(eyes))
            if (auto* ec = s.world().get<animation::EyesComponent>(eyes)) ec->target = target;
    t.gaze_saved.clear();
}

void conversations(ScriptHost::Impl& h, Scene& s, TagCache& tags, float dt, bool active) {
    auto& b = h.behaviours;
    std::vector<Entity> list;
    s.world().each<ConversationComponent>([&](Entity e, ConversationComponent&) { list.push_back(e); });
    if (!b.talking.is_null() && (!s.world().alive(b.talking) || !s.world().has<ConversationComponent>(b.talking))) b.talking = {};
    if (list.empty()) {
        if (b.dialogue_shown) hide_dialogue_box(s);
        b.dialogue_shown = false;
        b.locked_player = {};
        return;
    }
    for (const Entity tr : list) {
        const ConversationComponent cfg = *s.world().get<ConversationComponent>(tr);
        auto& t = b.talks[tr];
        // (re)compile when the screenplay changes
        const std::string key = cfg.dialogue.empty() ? "inline:" + cfg.script : "file:" + cfg.dialogue;
        if (key != t.source) {
            t = {};
            t.source = key;
            std::string text = cfg.script;
            if (!cfg.dialogue.empty()) {
                auto file = fs::read_text(h.options.assets_root / fs::Path(cfg.dialogue), 4u << 20);
                if (!file) t.error = std::format("cannot read '{}': {}", cfg.dialogue, file.error().message);
                else text = std::move(*file);
            }
            if (t.error.empty()) {
                if (auto d = gameplay::parse_dialogue(text)) t.runner = std::make_shared<gameplay::DialogueRunner>(std::make_shared<const gameplay::Dialogue>(std::move(*d)));
                else t.error = d.error().message;
            }
            if (!t.error.empty()) warn_once(h, tr, std::format("Conversation '{}': {}", name_of(s, tr), t.error));
        }
        if (!t.runner) continue;
        Entity who;
        Box box = bounds_of(s, tr);
        box.h += Vec3{std::max(cfg.range, 0.0f)};
        for (const Entity p : tags.get(cfg.player_tag)) {
            if (p == tr || !s.world().alive(p)) continue;
            if (const auto* hp = s.world().get<HealthComponent>(p); hp && hp->dead) continue;
            if (overlaps(box, bounds_of(s, p))) who = p;
        }
        auto* c = s.world().get<ConversationComponent>(tr);
        const bool entered = !who.is_null() && !c->inside;
        c->inside = !who.is_null();
        const Entity player = c->talking ? t.player : who;
        // `#id=key` lines and choices read the active locale's own table (ADR-0415, ADR-0416): in the
        // default locale the screenplay is the text, so an edited line never loses to the table's copy.
        // Speaker names (`speaker.<Name>`) are not in the screenplay and use the default table too.
        t.runner->set_translator([&s](std::string_view id) -> std::optional<std::string> {
            const gameui::Localization* loc = gameui::localization_of(s);
            if (!loc) return std::nullopt;
            const std::string* v = nullptr;
            if (id.starts_with("speaker.")) v = loc->find(id);
            else if (loc->locale() != loc->fallback_locale())
                if (const gameui::StringTable* table = loc->table(loc->locale())) v = table->find(id);
            if (!v) return std::nullopt;
            return *v;
        });
        // outside state the screenplay can read
        t.runner->set_resolver([&s, player](std::string_view name) -> std::optional<json::Value> {
            if (name == "score") {
                if (auto sc = behaviours_score(s)) return json::Value(static_cast<double>(*sc));
                return std::nullopt;
            }
            if (name.starts_with("item.") && !player.is_null() && s.world().alive(player))
                return json::Value(static_cast<double>(gameplay::item_count(s, player, name.substr(5))));
            if (name.starts_with("talked.")) {
                const Entity o = s.find_by_name(name.substr(7));
                const auto* oc = o.is_null() ? nullptr : s.world().get<ConversationComponent>(o);
                return json::Value(static_cast<double>(oc ? oc->conversations : 0));
            }
            if (name == "health" && !player.is_null())
                if (const auto* hp = s.world().get<HealthComponent>(player)) return json::Value(static_cast<double>(hp->current));
            return std::nullopt;
        });

        const auto begin_line = [&] {
            t.shown = cfg.text_speed > 0 ? 0.0f : 1e9f;
            t.held = 0;
            t.selected = 0;
            const auto& line = t.runner->line();
            const Entity sp = speaker_entity(s, cfg, tr, t.player, line.speaker);
            if (!t.speaker.is_null() && t.speaker != sp && s.world().alive(t.speaker)) {
                if (cfg.lip_sync) animation::stop_speaking(s, t.speaker);
                if (cfg.expressions) perform(s, t, t.speaker, {}, true);
            }
            t.speaker = sp;
            ++t.line_serial;
            // Auto Advance waits for the line's recording to finish (ADR-1615).
            t.voice_left = 0;
            if (const std::string_view voice = line.tag("voice"); !voice.empty() && cfg.auto_advance > 0)
                if (const auto* venv = voice_envelope(h, sp.is_null() ? tr : sp, std::string(voice))) t.voice_left = venv->duration();
            if (cfg.gaze) look_at_speaker(s, t, tr, sp);
            if (!sp.is_null()) {
                float duration = 0;
                if (const std::string_view d = line.tag("duration"); !d.empty()) {
                    double v = 0;
                    if (gamut::from_chars_double(d.data(), d.data() + d.size(), v).ec == std::errc{}) duration = static_cast<float>(v);
                }
                const std::string_view voice = line.tag("voice");
                const animation::VoiceEnvelope* env =
                    cfg.lip_sync && !voice.empty() ? voice_envelope(h, sp, std::string(voice)) : nullptr;
                if (cfg.lip_sync) (void)animation::speak(s, sp, line.text, env, env ? 0.0f : duration);
                if (cfg.expressions) perform(s, t, sp, line.emotion, false);
            }
            if (cfg.expressions)
                for (const Entity other : {tr, t.player})
                    if (!other.is_null() && other != sp && expression_of(s, other) != expression_of(s, sp)) perform(s, t, other, {}, true);
            if (const std::string_view voice = line.tag("voice"); !voice.empty()) play_at(h, s, sp.is_null() ? tr : sp, std::string(voice), "Conversation voice");
            else play_at(h, s, tr, cfg.sound, "Conversation");
            Value p = Value::object();
            p.set("speaker", line.speaker);
            p.set("text", line.text);
            p.set("emotion", line.emotion);
            gameplay::emit_event(s, "dialogue_line", std::move(p), tr, tr);
        };
        // after the runner moved: new line, events, shared variables, the end
        const auto settle = [&](bool moved) {
            for (const std::string& ev : t.runner->take_events()) gameplay::emit_event(s, ev, trigger_payload(s, t.player), tr);
            b.dialogue_vars = t.runner->variables();
            for (const auto& err : t.runner->errors())
                warn_once(h, tr, std::format("Conversation '{}' line {}: {}", name_of(s, tr), err.line, err.message));
            const auto st = t.runner->state();
            if (st == gameplay::DialogueState::Line && moved) begin_line();
            if (st == gameplay::DialogueState::Choice && moved) {
                t.selected = 0;
                if (!t.speaker.is_null() && cfg.lip_sync) animation::stop_speaking(s, t.speaker);
            }
            if (st == gameplay::DialogueState::Ended || st == gameplay::DialogueState::Idle) {
                if (!t.speaker.is_null() && s.world().alive(t.speaker)) {
                    if (cfg.lip_sync) animation::stop_speaking(s, t.speaker);
                    if (cfg.expressions) set_expression(s, t.speaker, 0);
                }
                t.speaker = {};
                restore_gaze(s, t);
                restore_emotions(s, t);
                c = s.world().get<ConversationComponent>(tr);
                c->talking = false;
                ++c->conversations;
                if (b.talking == tr) b.talking = {};
                gameplay::emit_event(s, "conversation_ended", trigger_payload(s, t.player), tr, tr);
            }
        };

        if (!c->talking) {
            const bool requested = c->requested;
            if (requested) {
                if (who.is_null())
                    for (const Entity q : tags.get(cfg.player_tag))
                        if (q != tr && s.world().alive(q)) {
                            who = q;
                            break;
                        }
            }
            if (who.is_null() || !active) continue;
            if (!requested && cfg.once && c->conversations > 0) continue;
            if (!b.talking.is_null() && b.talking != tr) continue; // a request waits for the box
            c->requested = false;
            const auto* in = input_for(h, who);
            if (!requested && cfg.press_to_talk && !action_pressed(h, in, "interact")) {
                if (entered || b.message_left <= 0) {
                    b.message = cfg.prompt.empty() ? "Press " + interact_key(h) + " to talk" : cfg.prompt;
                    b.message_left = 1e9f;
                    b.message_owner = s.uuid(tr);
                }
                continue;
            }
            if (!requested && !cfg.press_to_talk && !entered) continue;
            if (b.message_owner == s.uuid(tr)) b.message_left = 0;
            t.player = who;
            t.forced = requested;
            t.runner->set_variables(b.dialogue_vars);
            const std::string section = requested && !c->requested_section.empty() ? c->requested_section : cfg.start;
            if (!t.runner->start(section)) {
                warn_once(h, tr, std::format("Conversation '{}': no section '{}'", name_of(s, tr), section));
                continue;
            }
            c = s.world().get<ConversationComponent>(tr);
            c->talking = true;
            b.talking = tr;
            gameplay::emit_event(s, "conversation_started", trigger_payload(s, who), tr, tr);
            settle(true);
            continue; // the press that started it does not also skip the first line
        }
        if (b.talking != tr) b.talking = tr;
        if (who.is_null() && !t.forced) { // walked away
            t.runner->stop();
            settle(false);
            continue;
        }
        if (!active) continue;
        const auto* in = dialogue_input(h, t.player);
        const bool confirm = action_pressed(h, in, "interact");
        switch (t.runner->state()) {
            case gameplay::DialogueState::Line: {
                const float total = static_cast<float>(utf8_length(t.runner->line().text));
                if (t.shown < total) t.shown += dt * cfg.text_speed;
                t.voice_left = std::max(0.0f, t.voice_left - dt);
                if (confirm) {
                    if (t.shown < total) {
                        t.shown = total; // first press finishes the typing
                    } else {
                        t.runner->advance();
                        settle(true);
                    }
                } else if (cfg.auto_advance > 0 && t.shown >= total) { // ADR-1337
                    t.held += dt;
                    if (t.held >= cfg.auto_advance && t.voice_left <= 0) { // and the #voice clip has ended (ADR-1615)
                        t.runner->advance();
                        settle(true);
                    }
                }
                break;
            }
            case gameplay::DialogueState::Choice: {
                const int n = static_cast<int>(t.runner->choices().size());
                const float v = action_value(h, in, "move_y");
                if (v > 0.5f && t.prev_move <= 0.5f) t.selected = (t.selected + n - 1) % std::max(n, 1);
                if (v < -0.5f && t.prev_move >= -0.5f) t.selected = (t.selected + 1) % std::max(n, 1);
                t.prev_move = v;
                if (confirm && t.runner->choose(static_cast<std::size_t>(std::clamp(t.selected, 0, std::max(n - 1, 0))))) {
                    Value p = trigger_payload(s, t.player);
                    p.set("choice", static_cast<double>(t.selected + 1));
                    gameplay::emit_event(s, "dialogue_choice", std::move(p), tr, tr);
                    settle(true);
                }
                break;
            }
            case gameplay::DialogueState::Waiting:
                if (t.runner->update(dt)) settle(true);
                break;
            case gameplay::DialogueState::Idle:
            case gameplay::DialogueState::Ended: settle(false); break;
        }
    }
    // the box shows the conversation on screen
    const Entity on = b.talking;
    auto it = on.is_null() ? b.talks.end() : b.talks.find(on);
    const bool open = it != b.talks.end() && it->second.runner && it->second.runner->active();
    // Authored boxes (ADR-1377) are shown only while their conversation is open.
    Entity custom;
    if (open)
        if (const auto* oc = s.world().get<ConversationComponent>(on); oc && !oc->box.empty()) {
            custom = s.find_by_name(oc->box);
            if (!custom.is_null() && !s.world().has<gameui::UiRectComponent>(custom)) {
                warn_once(h, on, std::format("Conversation '{}': box '{}' is not a UI element; using the built-in box", name_of(s, on), oc->box));
                custom = {};
            } else if (custom.is_null()) {
                warn_once(h, on, std::format("Conversation '{}': no UI element named '{}'; using the built-in box", name_of(s, on), oc->box));
            }
        }
    for (const Entity c : list)
        if (const auto* cc = s.world().get<ConversationComponent>(c); cc && !cc->box.empty()) {
            const Entity e = s.find_by_name(cc->box);
            if (e != custom)
                if (auto* r = s.world().get<gameui::UiRectComponent>(e)) r->visible = false;
        }
    if (open) {
        draw_dialogue(h, s, it->second, custom);
        if (!custom.is_null()) hide_dialogue_box(s);
        b.dialogue_shown = true;
        b.dialogue_custom = custom;
    } else if (b.dialogue_shown) {
        hide_dialogue_box(s);
        b.dialogue_shown = false;
        b.dialogue_custom = {};
    }
    // lock_player: the talking player's controls rest until the conversation ends
    const auto* oc = open ? s.world().get<ConversationComponent>(on) : nullptr;
    b.locked_player = oc && oc->lock_player && s.world().alive(it->second.player) ? it->second.player : Entity{};
}

// Nearest ancestor-or-self with a network id (the entity whose poses the server records).
Entity net_root(Scene& s, Entity e) {
    for (Entity x = e; !x.is_null() && s.world().alive(x); x = s.parent(x))
        if (const auto* st = s.world().get<net::NetState>(x); st && st->net_id) return x;
    return e;
}

void projectile_hits(ScriptHost::Impl& h, Scene& s, physics::PhysicsWorld* pw, TagCache& tags, float dt,
                     std::vector<Entity>& doomed) {
    std::vector<Entity> list;
    s.world().each<ProjectileComponent>([&](Entity e, ProjectileComponent&) { list.push_back(e); });
    std::vector<Solid> solids;
    bool solids_ready = false;
    for (const Entity p : list) {
        auto* pc = s.world().get<ProjectileComponent>(p);
        pc->age += dt;
        if (pc->age >= pc->lifetime) {
            doomed.push_back(p);
            continue;
        }
        const ProjectileComponent cfg = *pc;
        const Box pb = bounds_of(s, p);
        if (cfg.stop_at_walls) {
            if (!solids_ready) solids = gather_solids(s), solids_ready = true;
            if (hits_solid(s, pw, solids, pb, p, false)) {
                doomed.push_back(p);
                continue;
            }
        }
        net::NetContext* ctx = cfg.view_time >= 0 ? net::context_of(s) : nullptr;
        for (const Entity t : tags.get(cfg.target_tag)) {
            if (t == p || !s.world().alive(t) || !s.world().has<HealthComponent>(t)) continue;
            if (s.world().get<HealthComponent>(t)->dead) continue;
            Box tb = bounds_of(s, t);
            if (ctx) // lag compensation: the target where the shooter's client saw it
                if (const auto d = ctx->rewind_delta(net_root(s, t), cfg.view_time + cfg.age)) tb.c = d->transform_point(tb.c);
            if (!overlaps(pb, tb)) continue;
            (void)damage(h, s, pw, t, cfg.damage, p, doomed);
            if (cfg.destroy_on_hit) {
                doomed.push_back(p);
                break;
            }
        }
    }
}

void lifetimes(Scene& s, float dt, std::vector<Entity>& doomed) {
    s.world().each<LifetimeComponent>([&](Entity e, LifetimeComponent& l) {
        l.age += dt;
        if (l.age >= l.seconds) doomed.push_back(e);
    });
}

Result<Entity> spawn_prefab(ScriptHost::Impl& h, Scene& s, const std::string& path, Vec3 at) {
    auto it = h.prefabs.find(path);
    if (it == h.prefabs.end()) {
        auto loaded = h.options.prefab_loader ? h.options.prefab_loader(path) : read_prefab(h.options.assets_root, path);
        if (!loaded) return std::move(loaded).error();
        it = h.prefabs.emplace(path, std::move(*loaded)).first;
    }
    scene::InstantiateOptions o;
    o.position = at;
    return scene::instantiate(s, it->second.prefab, it->second.asset, o);
}

void spawners(ScriptHost::Impl& h, Scene& s, float dt) {
    std::vector<Entity> list;
    s.world().each<SpawnerComponent>([&](Entity e, SpawnerComponent&) { list.push_back(e); });
    for (const Entity sp : list) {
        auto* c = s.world().get<SpawnerComponent>(sp);
        if (!c->started) {
            c->started = true;
            c->timer = c->spawn_on_start ? c->interval : 0;
        }
        std::erase_if(c->alive, [&](const Uuid& u) { return s.find(u).is_null(); });
        c->timer += dt;
        if (c->timer < c->interval || c->alive.size() >= c->max_alive) continue;
        c->timer = 0;
        if (c->prefab.empty()) {
            warn_once(h, sp, std::format("Spawner on '{}' has no prefab to create", name_of(s, sp)));
            continue;
        }
        const std::string path = c->prefab;
        const float radius = c->radius;
        Vec3 at = world_pos(s, sp);
        if (radius > 0) {
            const float a = random01(h) * math::kTau, r = radius * std::sqrt(random01(h));
            if (is_2d(s, sp)) at += Vec3{std::cos(a) * r, std::sin(a) * r, 0};
            else at += Vec3{std::cos(a) * r, 0, std::sin(a) * r};
        }
        auto e = spawn_prefab(h, s, path, at);
        if (!e) {
            warn_once(h, sp, std::format("Spawner on '{}': cannot create '{}': {}", name_of(s, sp), path, e.error().message));
            continue;
        }
        c = s.world().get<SpawnerComponent>(sp);
        c->alive.push_back(s.uuid(*e));
        ++c->spawned;
        Value p = Value::object();
        p.set("entity", s.uuid(*e).to_string());
        gameplay::emit_event(s, "spawned", std::move(p), sp, sp);
    }
}

void shooters(ScriptHost::Impl& h, Scene& s, TagCache& tags, float dt, bool active) {
    std::vector<Entity> list;
    s.world().each<ShooterComponent>([&](Entity e, ShooterComponent&) { list.push_back(e); });
    for (const Entity sh : list) {
        auto* c = s.world().get<ShooterComponent>(sh);
        c->timer = std::max(0.0f, c->timer - dt);
        if (!active || c->timer > 0) continue;
        const ShooterComponent cfg = *c;
        const Vec3 origin = world_pos(s, sh);
        Vec3 dir = math::normalize(cfg.direction);
        bool fire = false;
        if (cfg.automatic) {
            float best = 1e30f;
            for (const Entity t : tags.get(cfg.target_tag)) {
                if (t == sh || !s.world().alive(t)) continue;
                const Vec3 to = bounds_of(s, t).c - origin;
                const float d = math::length(to);
                if (d < best && d < cfg.speed * 1.5f + 8.0f) best = d, dir = math::normalize(to), fire = true;
            }
        } else {
            fire = action_pressed(h, input_for(h, sh), cfg.action);
            if (const auto* pm = s.world().get<PlatformerMovementComponent>(sh)) dir = {pm->facing, 0, 0};
            else if (const auto* td = s.world().get<TopDownMovementComponent>(sh)) dir = td->facing;
        }
        if (!fire) continue;
        const bool flat = is_2d(s, sh);
        if (flat) dir.z = 0;
        if (math::length(dir) < 1e-3f) dir = {1, 0, 0};
        dir = math::normalize(dir);
        Vec3 at = origin + dir * cfg.spawn_distance;
        if (const auto* cc = s.world().get<physics::CharacterControllerComponent>(sh)) at.y += cc->height * 0.55f;
        s.world().get<ShooterComponent>(sh)->timer = cfg.cooldown;
        Entity bullet;
        if (!cfg.prefab.empty()) {
            auto e = spawn_prefab(h, s, cfg.prefab, at);
            if (!e) {
                warn_once(h, sh, std::format("Shooter on '{}': cannot create '{}': {}", name_of(s, sh), cfg.prefab, e.error().message));
                continue;
            }
            bullet = *e;
        } else {
            bullet = s.create("Bullet");
            s.world().get<Transform>(bullet)->position = at;
            if (flat) {
                scene::SpriteComponent sprite;
                sprite.size = {0.3f, 0.3f};
                sprite.tint = {1.0f, 0.85f, 0.3f, 1};
                sprite.layer = 5;
                sprite.unlit = true;
                s.world().add<scene::SpriteComponent>(bullet, sprite);
            } else {
                scene::MeshRendererComponent mr;
                mr.primitive = "sphere";
                mr.base_color = {1.0f, 0.8f, 0.3f, 1};
                mr.cast_shadows = false;
                s.world().add<scene::MeshRendererComponent>(bullet, mr);
                s.world().get<Transform>(bullet)->scale = Vec3{0.25f};
            }
        }
        auto& pc = s.world().has<ProjectileComponent>(bullet) ? *s.world().get<ProjectileComponent>(bullet)
                                                              : s.world().add<ProjectileComponent>(bullet);
        pc.velocity = dir * cfg.speed;
        pc.damage = cfg.damage;
        pc.target_tag = cfg.target_tag;
        if (auto* ctx = net::context_of(s); ctx && ctx->role() == net::Role::Server) pc.view_time = ctx->lag_view(sh).time;
        Value p = Value::object();
        p.set("entity", s.uuid(bullet).to_string());
        gameplay::emit_event(s, "fired", std::move(p), sh, sh);
    }
}

// ---- rules and HUD -------------------------------------------------------------------------------

Entity hud_text(Scene& s, Entity parent, const char* name, Vec2 anchor, Vec2 pivot, Vec2 pos, Vec2 size, float font,
                gameui::TextAlign align) {
    const Entity e = s.create(name, parent);
    gameui::UiRectComponent r;
    r.anchor_min = r.anchor_max = anchor;
    r.pivot = pivot;
    r.position = pos;
    r.size = size;
    s.world().add<gameui::UiRectComponent>(e, r);
    gameui::UiTextComponent t;
    t.text = "";
    t.font_size = font;
    t.bold = true;
    t.align = align;
    s.world().add<gameui::UiTextComponent>(e, t);
    return e;
}

void build_hud(Scene& s, Entity rules) {
    const Entity old = s.find_by_name(kHudName);
    if (!old.is_null()) s.destroy(old);
    const Entity hud = s.create(kHudName);
    gameui::UiCanvasComponent canvas;
    canvas.sort_order = 50;
    s.world().add<gameui::UiCanvasComponent>(hud, canvas);
    const Entity score = hud_text(s, hud, "Score", {0, 0}, {0, 0}, {28, 20}, {420, 48}, 34, gameui::TextAlign::Left);
    const Entity lives = hud_text(s, hud, "Lives", {1, 0}, {1, 0}, {-28, 20}, {320, 48}, 34, gameui::TextAlign::Right);
    const Entity time = hud_text(s, hud, "Time", {0.5f, 0}, {0.5f, 0}, {0, 20}, {240, 48}, 34, gameui::TextAlign::Center);
    // The banner (title, win and lose messages) sits in the upper third: centred, it covered the
    // player, which every follow camera keeps in the middle of the screen.
    const Entity banner = hud_text(s, hud, "Banner", {0.5f, 0.27f}, {0.5f, 0.5f}, {0, 0}, {1100, 140}, 84,
                                   gameui::TextAlign::Center);
    if (auto* r = s.world().get<gameui::UiRectComponent>(banner)) r->visible = false;
    const Entity items = hud_text(s, hud, "Items", {0, 0}, {0, 0}, {28, 70}, {640, 40}, 26, gameui::TextAlign::Left);
    // Health bar: a dark track with a fill whose width follows the player's health.
    const Entity back = s.create("Health Bar", hud);
    {
        gameui::UiRectComponent r;
        r.anchor_min = r.anchor_max = {1, 0};
        r.pivot = {1, 0};
        r.position = {-28, 74};
        r.size = {240, 22};
        r.visible = false;
        s.world().add<gameui::UiRectComponent>(back, r);
        gameui::UiPanelComponent p;
        p.color = {0.05f, 0.05f, 0.07f, 0.7f};
        p.corner_radius = 11;
        p.border_color = {1, 1, 1, 0.6f};
        p.border_width = 2;
        s.world().add<gameui::UiPanelComponent>(back, p);
    }
    const Entity fill = s.create("Health", back);
    {
        gameui::UiRectComponent r;
        r.anchor_min = r.anchor_max = {0, 0.5f};
        r.pivot = {0, 0.5f};
        r.position = {3, 0};
        r.size = {234, 16};
        s.world().add<gameui::UiRectComponent>(fill, r);
        gameui::UiPanelComponent p;
        p.color = {0.36f, 0.85f, 0.42f, 1};
        p.corner_radius = 8;
        s.world().add<gameui::UiPanelComponent>(fill, p);
    }
    auto* g = s.world().get<GameRulesComponent>(rules);
    g->health_back = back;
    g->health_fill = fill;
    g->hud = hud;
    g->score_text = score;
    g->lives_text = lives;
    g->time_text = time;
    g->banner_text = banner;
    g->items_text = items;
}

void set_text(Scene& s, Entity e, std::string text, bool visible = true) {
    if (e.is_null() || !s.world().alive(e)) return;
    if (auto* t = s.world().get<gameui::UiTextComponent>(e); t && t->text != text) t->text = std::move(text);
    if (auto* r = s.world().get<gameui::UiRectComponent>(e)) r->visible = visible;
}

constexpr std::string_view kBestScoreSlot = "best_score";

float best_score(ScriptHost::Impl& h) {
    if (!h.behaviours.best_score) {
        float best = 0;
        if (auto* store = h.store(); store && store->exists(kBestScoreSlot))
            if (auto f = store->read(kBestScoreSlot); f.ok())
                if (const json::Value* v = f->data.find("score")) best = static_cast<float>(v->as_number(0));
        h.behaviours.best_score = best;
    }
    return *h.behaviours.best_score;
}

// At the end of a round: a score above the best becomes the new best, is saved and announced.
void record_best_score(ScriptHost::Impl& h, Scene& s, Entity r) {
    auto* g = s.world().get<GameRulesComponent>(r);
    const float best = best_score(h);
    if (g->score <= best || g->score <= 0) return;
    const float score = g->score;
    g->best_score = score;
    h.behaviours.best_score = score;
    if (auto* store = h.store()) {
        json::Value data = json::Value::object();
        data.set("score", static_cast<double>(score));
        if (auto st = store->write(kBestScoreSlot, data, "Best score"); !st.ok())
            warn_once(h, r, "Game Rules: could not save the best score: " + st.error().message);
    }
    auto& b = h.behaviours;
    b.message = "New best score: " + format_number(score);
    b.message_left = 3.0f;
    b.message_owner = Uuid{};
    Value p = Value::object();
    p.set("score", score);
    p.set("previous", best);
    gameplay::emit_event(s, "new_best_score", std::move(p), r);
}

void rules_tick(ScriptHost::Impl& h, Scene& s, float dt) {
    const Entity r = rules_entity(s);
    if (r.is_null()) return;
    auto* g = s.world().get<GameRulesComponent>(r);
    if (!g->initialised) {
        g->initialised = true;
        g->lives_left = g->lives;
        g->score = 0;
        g->elapsed = 0;
        g->state = GameState::Playing;
        if (auto c = std::exchange(h.behaviours.carry, std::nullopt); c && g->carry_over) {
            g->score = c->score;
            if (g->time_limit <= 0) g->elapsed = c->elapsed; // a timed level gets its full time
            if (c->lives_left > 0 && g->lives > 0) g->lives_left = std::min(c->lives_left, g->lives);
        }
        h.behaviours.entry = ScriptHost::Impl::Behaviours::Carry{g->score, g->lives_left, g->elapsed};
        if (g->keep_best_score) g->best_score = best_score(h);
        if (g->show_hud) build_hud(s, r);
        g = s.world().get<GameRulesComponent>(r);
        if (!g->title.empty() && !h.behaviours.title_shown) {
            h.behaviours.title_shown = true;
            g->showing_title = true;
            gameplay::set_game_paused(s, true);
            h.behaviours.owns_pause = true;
            g = s.world().get<GameRulesComponent>(r);
            set_text(s, g->banner_text, g->title, true);
            auto& b = h.behaviours;
            b.message = g->start_prompt.empty() ? "Press " + key_for(h, "jump", "Jump") + " to start" : g->start_prompt;
            b.message_left = 1e9f;
            b.message_owner = Uuid{};
            b.message_shown = true;
            show_message(s, b.message);
            return;
        }
    }
    if (g->state == GameState::Playing) {
        g->elapsed += dt;
        if (g->score_to_win > 0 && g->score >= g->score_to_win) end_game(s, r, true);
        else if (g->time_limit > 0 && g->elapsed >= g->time_limit) end_game(s, r, false);
        g = s.world().get<GameRulesComponent>(r);
    } else {
        if (!g->best_recorded) {
            g->best_recorded = true;
            if (g->keep_best_score) record_best_score(h, s, r);
            g = s.world().get<GameRulesComponent>(r);
        }
        g->end_timer += dt;
        if (g->state == GameState::Lost && g->restart_on_game_over && g->end_timer >= g->restart_delay) {
            g->end_timer = -1e9f; // once
            request_restart(h);
            g = s.world().get<GameRulesComponent>(r);
        }
    }
    if (!g->show_hud || g->hud.is_null()) return;
    const GameRulesComponent v = *g;
    std::string score = "Score " + format_number(v.score);
    if (v.score_to_win > 0) score += " / " + format_number(v.score_to_win);
    if (v.keep_best_score && v.best_score > 0) score += "   Best " + format_number(v.best_score);
    set_text(s, v.score_text, score);
    set_text(s, v.lives_text, v.lives > 0 ? std::format("Lives {}", v.lives_left) : std::string{}, v.lives > 0);
    set_text(s, v.time_text, v.time_limit > 0 ? format_time(v.time_limit - v.elapsed) : format_time(v.elapsed));
    {
        // What the player carries (keys and other items), so a locked door makes sense.
        std::string carried;
        TagCache tags{s, {}};
        const auto& players = tags.get("Player");
        if (!players.empty())
            if (const auto* inv = s.world().get<gameplay::InventoryComponent>(players.front())) {
                std::vector<std::pair<std::string, std::uint32_t>> totals;
                for (const auto& st : inv->slots) {
                    if (st.item.empty() || st.count == 0) continue;
                    auto it = std::find_if(totals.begin(), totals.end(), [&](const auto& p) { return p.first == st.item; });
                    if (it == totals.end()) totals.emplace_back(st.item, st.count);
                    else it->second += st.count;
                }
                for (const auto& [item, n] : totals) {
                    if (!carried.empty()) carried += "   ";
                    carried += n > 1 ? std::format("{} x{}", item, n) : item;
                }
            }
        set_text(s, v.items_text, carried, !carried.empty());
        // The player's health, when it can take more than one hit.
        const HealthComponent* hp = players.empty() ? nullptr : s.world().get<HealthComponent>(players.front());
        const bool bar = v.health_bar && hp && hp->max > 1 && s.world().alive(v.health_back);
        if (auto* br = s.world().get<gameui::UiRectComponent>(v.health_back)) br->visible = bar;
        if (bar) {
            const float t = std::clamp(hp->current / hp->max, 0.0f, 1.0f);
            if (auto* fr = s.world().get<gameui::UiRectComponent>(v.health_fill)) {
                fr->size.x = 234 * t;
                fr->visible = t > 0;
            }
            if (auto* fp = s.world().get<gameui::UiPanelComponent>(v.health_fill))
                fp->color = t > 0.5f ? math::Color{0.36f, 0.85f, 0.42f, 1}
                          : t > 0.25f ? math::Color{0.98f, 0.76f, 0.2f, 1}
                                      : math::Color{0.94f, 0.3f, 0.26f, 1};
        }
    }
    set_text(s, v.banner_text, v.state == GameState::Won ? v.win_message : v.lose_message, v.state != GameState::Playing);
}

void camera_follow(Scene& s, float dt) {
    std::vector<Entity> list;
    s.world().each<CameraFollowComponent>([&](Entity e, CameraFollowComponent&) { list.push_back(e); });
    for (const Entity cam : list) {
        const CameraFollowComponent cfg = *s.world().get<CameraFollowComponent>(cam);
        Entity target = cfg.target.empty() ? Entity{} : s.find_by_name(cfg.target);
        if (target.is_null()) {
            TagCache tags{s, {}};
            const auto& players = tags.get("Player");
            if (!players.empty()) target = players.front();
        }
        if (target.is_null() || target == cam) continue;
        const Box tb = bounds_of(s, target);
        const Vec3 focus = tb.c;
        auto* t = s.world().get<Transform>(cam);
        if (!t) continue;
        const Vec3 now = world_pos(s, cam);
        Vec3 want = focus + cfg.offset;
        if (!cfg.follow_x) want.x = now.x;
        if (!cfg.follow_y) want.y = now.y;
        if (!cfg.follow_z) want.z = now.z;
        auto* c = s.world().get<CameraFollowComponent>(cam);
        const float k = (cfg.smoothing <= 0 || !c->snapped) ? 1.0f : 1.0f - std::exp(-cfg.smoothing * dt);
        c->snapped = true;
        set_world_pos(s, cam, math::lerp(now, want, k));
        const auto* camc = s.world().get<scene::CameraComponent>(cam);
        const bool perspective = camc && camc->projection == scene::CameraComponent::Projection::Perspective;
        if (cfg.look_at && perspective && s.parent(cam).is_null()) {
            const Vec3 f = math::normalize(focus - s.world().get<Transform>(cam)->position);
            if (math::length(f) > 0.5f)
                s.world().get<Transform>(cam)->rotation =
                    math::Quat::euler(std::asin(math::clamp(f.y, -1, 1)), std::atan2(-f.x, -f.z), 0);
        }
    }
}

bool any_behaviour(Scene& s) {
    auto& w = s.world();
    return w.count<PlatformerMovementComponent>() || w.count<TopDownMovementComponent>() || w.count<CameraFollowComponent>() ||
           w.count<HealthComponent>() || w.count<HazardComponent>() || w.count<CollectibleComponent>() ||
           w.count<SpawnerComponent>() || w.count<PatrolComponent>() || w.count<ChaseComponent>() ||
           w.count<MovingPlatformComponent>() || w.count<ProjectileComponent>() || w.count<ShooterComponent>() || w.count<LifetimeComponent>() ||
           w.count<CheckpointComponent>() || w.count<GoalComponent>() || w.count<GameRulesComponent>() ||
           w.count<TriggerComponent>() || w.count<JumpPadComponent>() || w.count<FirstPersonMovementComponent>() ||
           w.count<FlashlightComponent>() || w.count<LightFlickerComponent>() || w.count<ConversationComponent>() ||
           w.count<InteractableComponent>();
}

} // namespace

const animation::VoiceEnvelope* lip_sync_voice(ScriptHost::Impl& h, Entity e, const std::string& clip) {
    return clip.empty() ? nullptr : voice_envelope(h, e, clip, "Voice clip");
}

void behaviours_fixed_update(ScriptHost::Impl& h, Scene& s, float dt) {
    fit_characters(h, s, physics::world_of(s));
    fit_ragdolls(h, s);
    if (!any_behaviour(s)) return;
    GAMUT_PROFILE_SCOPE("behaviours.fixed_update");
    ensure_start_snapshot(h, s);
    physics::PhysicsWorld* pw = physics::world_of(s);
    ensure_controllers(s);
    ensure_platform_bodies(s);
    const bool active = playing(s) && !gameplay::game_paused(s); // the title screen pauses inside rules_tick
    std::vector<Entity> movers;
    s.world().each<PlatformerMovementComponent>([&](Entity e, PlatformerMovementComponent&) { movers.push_back(e); });
    for (const Entity e : movers) {
        const auto* hp = s.world().get<HealthComponent>(e);
        platformer_step(h, s, pw, e, dt, active && !(hp && hp->dead));
    }
    movers.clear();
    s.world().each<TopDownMovementComponent>([&](Entity e, TopDownMovementComponent&) { movers.push_back(e); });
    for (const Entity e : movers) {
        const auto* hp = s.world().get<HealthComponent>(e);
        top_down_step(h, s, pw, e, dt, active && !(hp && hp->dead));
    }
    movers.clear();
    s.world().each<FirstPersonMovementComponent>([&](Entity e, FirstPersonMovementComponent&) { movers.push_back(e); });
    for (const Entity e : movers) {
        const auto* hp = s.world().get<HealthComponent>(e);
        first_person_step(h, s, pw, e, dt, active && !(hp && hp->dead));
    }
    TagCache tags{s, {}};
    platforms_move(s, dt, tags, active);
    ai_movement(s, pw, dt, tags, active);
    projectiles_move(s, dt);
}

void behaviours_pause(ScriptHost::Impl& h, Scene& s) {
    const bool paused = gameplay::game_paused(s);
    if (!paused) h.behaviours.owns_pause = false; // resumed, by the rules or by a script
    if (paused) gameplay::set_mouse_capture_by_behaviours(s, false); // the cursor is free in the pause screen
    if (!paused && !any_behaviour(s)) return;
    const Entity r = rules_entity(s);
    auto* g = r.is_null() ? nullptr : s.world().get<GameRulesComponent>(r);
    if (g && h.behaviours.start_pending) {
        // The game starts the frame after the start press, so that press does not also jump or shoot.
        h.behaviours.start_pending = false;
        gameplay::set_game_paused(s, false);
        h.behaviours.owns_pause = false;
        gameplay::emit_event(s, "game_started", Value::object(), r);
        return;
    }
    if (g && g->showing_title) {
        if (!action_pressed(h, h.default_input, "jump") && !action_pressed(h, h.default_input, "fire") &&
            !action_pressed(h, h.default_input, "interact"))
            return;
        g->showing_title = false;
        set_text(s, g->banner_text, std::string{}, false);
        h.behaviours.message_left = 0;
        h.behaviours.start_pending = true;
        return;
    }
    if (!g || !g->initialised || !g->allow_pause || g->state != GameState::Playing) {
        // Undo only a pause the behaviours made; a script's game.set_paused(true) stays (ADR-2412).
        if (paused && h.behaviours.owns_pause) {
            gameplay::set_game_paused(s, false);
            h.behaviours.owns_pause = false;
        }
        return;
    }
    if (!action_pressed(h, h.default_input, "pause")) return;
    gameplay::set_game_paused(s, !paused);
    h.behaviours.owns_pause = !paused;
    g = s.world().get<GameRulesComponent>(r);
    // rules_tick does not run while paused, so the banner is set here; it hides itself again on
    // the first frame after resuming.
    if (!paused) set_text(s, g->banner_text, g->pause_message, true);
    else set_text(s, g->banner_text, std::string{}, false);
    gameplay::emit_event(s, paused ? "resumed" : "paused", Value::object(), r);
}

void behaviours_update(ScriptHost::Impl& h, Scene& s, float dt) {
    if (s.world().count<FirstPersonMovementComponent>() == 0) gameplay::set_mouse_capture_by_behaviours(s, false);
    if (!any_behaviour(s)) return;
    GAMUT_PROFILE_SCOPE("behaviours.update");
    ensure_start_snapshot(h, s);
    physics::PhysicsWorld* pw = physics::world_of(s);
    const Entity saved = h.current;
    movement_input(h, s);
    health_tick(s, dt);
    rules_tick(h, s, dt);
    const bool active = playing(s) && !gameplay::game_paused(s); // the title screen pauses inside rules_tick
    std::vector<Entity> doomed;
    {
        TagCache tags{s, {}};
        if (active) {
            hazards(h, s, pw, tags, doomed);
            collectibles(h, s, pw, tags, doomed);
            checkpoints(s, pw, tags);
            goals(h, s, pw, tags);
            triggers(h, s, pw, tags, doomed);
            jump_pads(h, s, pw, tags, dt);
        }
        interactables(h, s, pw, tags, dt, active);
        conversations(h, s, tags, dt, active);
        messages(h, s, dt);
        projectile_hits(h, s, pw, tags, dt, doomed);
    }
    lifetimes(s, dt, doomed);
    if (active) spawners(h, s, dt);
    first_person_look(h, s, dt);
    flashlights(h, s, dt, active);
    light_flickers(h, s, dt, active);
    {
        TagCache tags{s, {}};
        shooters(h, s, tags, dt, active);
    }
    for (const Entity e : doomed)
        if (s.world().alive(e)) s.destroy(e);
    camera_follow(s, dt);
    h.route(saved);
    h.input = h.default_input;
}

// ---- script access to conversations (ADR-0351) ----------------------------------------------------

bool behaviours_talk(Scene& s, Entity e, std::string_view section) {
    auto* c = s.world().get<ConversationComponent>(e);
    if (!c || c->talking) return false;
    c->requested = true;
    c->requested_section = std::string(section);
    return true;
}

void behaviours_stop_talk(ScriptHost::Impl& h, Scene& s) {
    const Entity e = h.behaviours.talking;
    auto it = e.is_null() ? h.behaviours.talks.end() : h.behaviours.talks.find(e);
    if (it != h.behaviours.talks.end() && it->second.runner) it->second.runner->stop();
    (void)s; // the next update ends it (events, faces back to neutral)
}

// ---- script access to Interactables (ADR-1339) -----------------------------------------------------

bool behaviours_interact(ScriptHost::Impl& h, Scene& s, Entity e, Entity by) {
    const auto* c = s.world().get<InteractableComponent>(e);
    if (!c || !can_use(*c)) return false;
    interact_now(h, s, e, by);
    return true;
}

Entity behaviours_interact_focus(ScriptHost::Impl& h, Scene& s, Entity player) {
    const auto it = h.behaviours.interact_focus.find(player);
    if (it == h.behaviours.interact_focus.end() || !s.world().alive(it->second) || !s.world().has<InteractableComponent>(it->second))
        return {};
    return it->second;
}

// ---- script and visual-script access to the Behaviours' game (ADR-0344) ------------------------------

void behaviours_add_score(Scene& s, float amount) { add_score(s, amount); }

std::optional<float> behaviours_score(Scene& s) {
    const Entity r = rules_entity(s);
    const auto* g = r.is_null() ? nullptr : s.world().get<GameRulesComponent>(r);
    if (!g) return std::nullopt;
    return g->score;
}

bool behaviours_end_game(Scene& s, bool won) {
    const Entity r = rules_entity(s);
    const auto* g = r.is_null() ? nullptr : s.world().get<GameRulesComponent>(r);
    if (!g || g->state != GameState::Playing) return false;
    end_game(s, r, won);
    return true;
}

bool behaviours_hurt(ScriptHost::Impl& h, Scene& s, Entity target, float amount, Entity source) {
    std::vector<Entity> doomed;
    const bool hit = damage(h, s, physics::world_of(s), target, amount, source, doomed);
    for (const Entity e : doomed)
        if (s.world().alive(e)) s.destroy(e);
    return hit;
}

bool behaviours_heal(Scene& s, Entity target, float amount, Entity source) {
    auto* hp = s.world().get<HealthComponent>(target);
    if (!hp || hp->dead || amount <= 0) return false;
    hp->current = std::min(hp->max, hp->current + amount);
    Value p = Value::object();
    p.set("amount", amount);
    p.set("health", hp->current);
    gameplay::emit_event(s, "healed", std::move(p), source, target);
    return true;
}

void behaviours_set_visible_tree(Scene& s, Entity root, bool visible) { set_visible_tree(s, root, visible); }

std::size_t behaviours_visit_tree(Scene& s, Entity root, const std::function<void(Entity)>& fn) {
    std::vector<Entity> todo{root};
    std::size_t i = 0;
    for (; i < todo.size() && i < kTreeVisitLimit; ++i) {
        fn(todo[i]);
        for (const Entity c : s.children(todo[i])) todo.push_back(c);
    }
    return i;
}

// entity:set_look (issue #28): writes the FirstPersonMovement's runtime yaw and pitch and poses
// the body and camera at once, so a scripted facing holds instead of being overwritten from the
// old yaw on the next frame. Velocity, crouch and the step state are left alone.
bool behaviours_set_look(Scene& s, Entity e, float yaw_deg, std::optional<float> pitch_deg) {
    auto* m = s.world().get<FirstPersonMovementComponent>(e);
    if (!m) return false;
    first_person_init(s, e, *m);
    m->yaw = std::fmod(yaw_deg, 360.0f);
    if (pitch_deg)
        m->pitch = math::clamp(*pitch_deg, std::min(m->min_pitch, m->max_pitch), std::max(m->min_pitch, m->max_pitch));
    first_person_pose(s, e, *m);
    return true;
}

std::optional<std::pair<float, float>> behaviours_look(Scene& s, Entity e) {
    auto* m = s.world().get<FirstPersonMovementComponent>(e);
    if (!m) return std::nullopt;
    first_person_init(s, e, *m);
    return std::pair{m->yaw, m->pitch};
}

} // namespace detail

} // namespace gamut::script
