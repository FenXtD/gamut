// SPDX-License-Identifier: Apache-2.0
// Visual scripting graphs: node library, deterministic serialization, validation and the
// compiler to Luau (ADR-0058).
#include "gamut/graph/graph.hpp"
#include "gamut/core/charconv.hpp"
#include "gamut/graph/material_graph.hpp"
#include "gamut/graph/procedural_graph.hpp"
#include "gamut/graph/particle_graph.hpp"
#include "gamut/graph/sound_graph.hpp"

#include <algorithm>
#include <charconv>
#include <optional>
#include <cctype>
#include <cmath>
#include <format>
#include <map>
#include <set>
#include <tuple>
#include <unordered_map>

namespace gamut::graph {

using json::Value;

std::string_view pin_type_name(PinType t) noexcept {
    switch (t) {
    case PinType::Exec: return "exec";
    case PinType::Any: return "any";
    case PinType::Number: return "number";
    case PinType::Bool: return "bool";
    case PinType::String: return "string";
    case PinType::Vector: return "vector";
    case PinType::Entity: return "entity";
    case PinType::Vec2: return "vec2";
    case PinType::Vec4: return "vec4";
    case PinType::Points: return "points";
    }
    return "any";
}

bool parse_pin_type(std::string_view name, PinType& out) noexcept {
    for (PinType t : {PinType::Exec, PinType::Any, PinType::Number, PinType::Bool, PinType::String, PinType::Vector,
                      PinType::Entity, PinType::Vec2, PinType::Vec4, PinType::Points})
        if (pin_type_name(t) == name) {
            out = t;
            return true;
        }
    return false;
}

bool pin_types_compatible(PinType from, PinType to, GraphDomain domain) noexcept {
    if (from == PinType::Exec || to == PinType::Exec) return from == to;
    if (domain == GraphDomain::Material) {
        const auto numeric = [](PinType t) {
            return t == PinType::Any || t == PinType::Number || t == PinType::Vec2 || t == PinType::Vector || t == PinType::Vec4;
        };
        return from == to || (numeric(from) && numeric(to));
    }
    if (domain == GraphDomain::Procedural) return from == to; // only point sets are linked (ADR-2501)
    if (domain == GraphDomain::Particle) // a Number splats onto a vector or colour (ADR-2511)
        return from == to || (from == PinType::Number && (to == PinType::Vector || to == PinType::Vec4));
    if (domain == GraphDomain::Sound) return from == to; // signals are Numbers (ADR-2512); clip names are typed Text (ADR-2601)
    return from == to || from == PinType::Any || to == PinType::Any;
}

namespace {

// The event an On Event node catches: the node's own name, or the fixed one of a ready-made node.
std::string custom_event_name(const NodeDesc& d, const GraphNode& n) {
    std::string name = n.config["event"].as_string_or("");
    return name.empty() ? d.method : name;
}

PinDesc make_pin(std::string name, PinType type, Value def = {}) { return {std::move(name), type, std::move(def)}; }
PinDesc exec_pin(std::string name) { return {std::move(name), PinType::Exec, {}}; }
Value vec(double x, double y, double z) { return Value(json::Array{Value(x), Value(y), Value(z)}); }

std::vector<NodeDesc> build_library() {
    using K = NodeKind;
    using T = PinType;
    std::vector<NodeDesc> L;
    auto event = [&](std::string type, std::string title, std::string method, std::vector<PinDesc> params, std::string tip) {
        std::vector<PinDesc> outs{exec_pin("out")};
        for (auto& p : params) outs.push_back(std::move(p));
        L.push_back({std::move(type), "Events", std::move(title), std::move(tip), K::Event, {}, std::move(outs), std::move(method), {}, {}});
    };
    event("event.start", "On Start", "start", {}, "Runs once before the entity's first update");
    event("event.update", "On Update", "update", {make_pin("dt", T::Number)}, "Runs every frame; dt is the frame time in seconds");
    event("event.fixed_update", "On Fixed Update", "fixed_update", {make_pin("dt", T::Number)}, "Runs at the simulation's fixed rate");
    event("event.collision_enter", "On Collision Enter", "on_collision_enter", {make_pin("other", T::Entity)}, "A physics body started touching this one");
    event("event.collision_exit", "On Collision Exit", "on_collision_exit", {make_pin("other", T::Entity)}, "A physics body stopped touching this one");
    event("event.trigger_enter", "On Trigger Enter", "on_trigger_enter", {make_pin("other", T::Entity)}, "A body entered this trigger");
    event("event.trigger_exit", "On Trigger Exit", "on_trigger_exit", {make_pin("other", T::Entity)}, "A body left this trigger");
    event("event.ui_click", "On UI Click", "on_click", {make_pin("button", T::Entity), make_pin("action", T::String)},
          "A UiButton on this entity or one of its children was clicked");
    event("event.ui_value_changed", "On UI Value Changed", "on_value_changed",
          {make_pin("widget", T::Entity), make_pin("action", T::String), make_pin("value", T::Any)},
          "A slider, toggle or text field on this entity or below it changed");
    event("event.ui_submit", "On UI Submit", "on_submit", {make_pin("widget", T::Entity), make_pin("action", T::String), make_pin("text", T::String)},
          "Enter was pressed in a text field on this entity or below it");
    event("event.ui_link", "On UI Link Clicked", "on_link_clicked", {make_pin("text", T::Entity), make_pin("link", T::String)},
          "A <link=id> span of rich text on this entity or below it was clicked (ADR-1458)");
    event("event.net_message", "On Network Message", "on_net_message",
          {make_pin("name", T::String), make_pin("value", T::Any), make_pin("sender", T::Number)}, "A message sent with Send Network Message arrived");
    event("event.sequence", "On Sequence Event", "on_sequence_event",
          {make_pin("name", T::String), make_pin("payload", T::Any), make_pin("player", T::Entity)}, "An event key of a playing sequence was reached");
    L.push_back({"event.custom", "Events", "On Event",
                 "Runs when a named event reaches this entity: Send Event, a timer, or a Behaviour (damaged, collected, died, ...). "
                 "Leave the name empty to run for every event",
                 K::CustomEvent, {},
                 {exec_pin("out"), make_pin("name", T::String), make_pin("payload", T::Any), make_pin("sender", T::Entity)}, {}, {}, {}});
    // Ready-made On Event nodes for the events Behaviours send (ADR-0344): the event name is fixed (kept in the
    // method field) and the payload's fields come out as pins, so beginners never type an event name.
    auto behaviour_event = [&](std::string type, std::string title, std::string name, std::vector<PinDesc> fields, std::string tip) {
        std::vector<PinDesc> outs{exec_pin("out"), make_pin("name", T::String), make_pin("payload", T::Any), make_pin("sender", T::Entity)};
        for (auto& f : fields) outs.push_back(std::move(f));
        L.push_back({std::move(type), "Events", std::move(title), std::move(tip), K::CustomEvent, {}, std::move(outs), std::move(name), {}, {}});
    };
    behaviour_event("event.damaged", "On Damaged", "damaged", {make_pin("amount", T::Number), make_pin("health", T::Number)},
                    "This entity's Health lost some points (sender: what hurt it)");
    behaviour_event("event.healed", "On Healed", "healed", {make_pin("amount", T::Number), make_pin("health", T::Number)},
                    "This entity's Health went up (sender: the pickup)");
    behaviour_event("event.died", "On Died", "died", {}, "This entity's Health reached zero");
    behaviour_event("event.collected", "On Collected", "collected",
                    {make_pin("kind", T::String), make_pin("amount", T::Number), make_pin("item", T::String)},
                    "This entity picked up a Collectible (sender: the pickup)");
    behaviour_event("event.triggered", "On Triggered", "triggered", {make_pin("by_name", T::String)},
                    "Someone walked into this entity's Trigger Zone");
    behaviour_event("event.score_changed", "On Score Changed", "score_changed", {make_pin("score", T::Number)}, "The Game Rules score changed");
    behaviour_event("event.game_won", "On Game Won", "game_won", {make_pin("score", T::Number)}, "The player won (Game Rules, a Goal or a Trigger)");
    behaviour_event("event.game_lost", "On Game Lost", "game_lost", {make_pin("score", T::Number)}, "The player ran out of lives or time");
    behaviour_event("event.conversation_started", "On Conversation Started", "conversation_started", {make_pin("by_name", T::String)},
                    "This entity's Conversation began (by_name: the player)");
    behaviour_event("event.conversation_ended", "On Conversation Ended", "conversation_ended", {make_pin("by_name", T::String)},
                    "This entity's Conversation finished or the player walked away");
    behaviour_event("event.dialogue_line", "On Dialogue Line", "dialogue_line",
                    {make_pin("speaker", T::String), make_pin("text", T::String), make_pin("emotion", T::String)},
                    "This entity's Conversation showed a line");
    behaviour_event("event.dialogue_choice", "On Dialogue Choice", "dialogue_choice", {make_pin("choice", T::Number)},
                    "The player picked a choice in this entity's Conversation (1 = the first shown)");
    behaviour_event("event.footstep", "On Footstep", "footstep", {}, "A First-Person Movement player took a step");
    behaviour_event("event.flashlight_empty", "On Flashlight Empty", "flashlight_empty", {}, "This entity's Flashlight battery ran out");

    auto flow = [&](std::string type, std::string title, K kind, std::vector<PinDesc> ins, std::vector<PinDesc> outs, std::string tip) {
        L.push_back({std::move(type), "Flow", std::move(title), std::move(tip), kind, std::move(ins), std::move(outs), {}, {}, {}});
    };
    flow("flow.branch", "Branch", K::Branch, {exec_pin("in"), make_pin("condition", T::Bool, true)}, {exec_pin("true"), exec_pin("false")},
         "Runs one of two paths");
    flow("flow.sequence", "Sequence", K::Sequence, {exec_pin("in")}, {exec_pin("then_0"), exec_pin("then_1"), exec_pin("then_2")},
         "Runs each output in order. Add or remove outputs in the node's details (2 to 16)");
    flow("flow.for_range", "For Range", K::ForRange,
         {exec_pin("in"), make_pin("first", T::Number, 1), make_pin("last", T::Number, 10), make_pin("step", T::Number, 1)},
         {exec_pin("body"), make_pin("index", T::Number), exec_pin("completed")},
         "Runs body for each index from first to last (inclusive), counting by step (negative steps count down). Break leaves early");
    flow("flow.do_once", "Do Once", K::DoOnce, {exec_pin("in")}, {exec_pin("out")}, "Lets execution through only the first time (per entity)");
    flow("flow.while", "While", K::While, {exec_pin("in"), make_pin("condition", T::Bool, false)}, {exec_pin("body"), exec_pin("completed")},
         "Runs body again and again while the condition is true (the script time budget stops endless loops)");
    flow("flow.flip_flop", "Flip Flop", K::FlipFlop, {exec_pin("in")}, {exec_pin("a"), exec_pin("b"), make_pin("is_a", T::Bool)},
         "Alternates between A and B each time it runs (per entity), starting with A");
    flow("flow.delay", "Delay", K::Delay, {exec_pin("in"), make_pin("seconds", T::Number, 1)}, {exec_pin("out"), exec_pin("completed")},
         "Continues at once through out, and through completed after a number of seconds. Running it again restarts the wait. "
         "The wait is a saved timer, so it survives save games");
    // Blueprint-style flow control (ADR-0360).
    flow("flow.switch_int", "Switch on Number", K::Switch, {exec_pin("in"), make_pin("value", T::Number, 0)}, {exec_pin("default")},
         "Runs the output whose case equals the value, or default when none does. Edit the cases in the node's details");
    flow("flow.switch_string", "Switch on Text", K::Switch, {exec_pin("in"), make_pin("value", T::String, "")}, {exec_pin("default")},
         "Runs the output whose case equals the text (case-sensitive), or default when none does. Edit the cases in the node's details");
    flow("flow.gate", "Gate", K::Gate,
         {exec_pin("enter"), exec_pin("open"), exec_pin("close"), exec_pin("toggle"), make_pin("start_closed", T::Bool, false)},
         {exec_pin("exit"), make_pin("is_open", T::Bool)},
         "Execution reaching enter continues through exit only while the gate is open. Open, close and toggle change it (per entity)");
    flow("flow.cooldown", "Cooldown", K::Cooldown, {exec_pin("in"), make_pin("seconds", T::Number, 1)}, {exec_pin("out"), exec_pin("blocked")},
         "Lets execution through at most once every few seconds (per entity); runs blocked while cooling down");
    flow("flow.break", "Break", K::Break, {exec_pin("in")}, {}, "Leaves the innermost For Range or While loop at once");
    flow("flow.reroute", "Reroute", K::Reroute, {exec_pin("in")}, {exec_pin("out")}, "A knot that only tidies exec wires");
    L.push_back({"value.reroute", "Values", "Reroute Value", "A knot that only tidies data wires; it takes the type of what feeds it", K::Pure,
                 {make_pin("value", T::Any, Value())}, {make_pin("value", T::Any)}, {}, {}, {"{value}"}});
    L.push_back({"function.entry", "Functions", "Function", "Where a function of this graph starts; its outputs are the function's inputs",
                 K::FunctionEntry, {}, {exec_pin("out")}, {}, {}, {}});
    L.push_back({"function.return", "Functions", "Return", "Ends the function and hands back its outputs", K::FunctionReturn,
                 {exec_pin("in")}, {}, {}, {}, {}});
    L.push_back({"function.call", "Functions", "Call Function", "Runs a function of this graph and continues with its results",
                 K::FunctionCall, {exec_pin("in")}, {exec_pin("out")}, {}, {}, {}});
    L.push_back({"variable.get", "Variables", "Get Variable", "Reads a graph variable", K::GetVariable, {}, {make_pin("value", T::Any)}, {}, {}, {}});
    L.push_back({"variable.set", "Variables", "Set Variable", "Writes a graph variable", K::SetVariable,
                 {exec_pin("in"), make_pin("value", T::Any)}, {exec_pin("out"), make_pin("value", T::Any)}, {}, {}, {}});

    auto stmt = [&](std::string type, std::string category, std::string title, std::vector<PinDesc> ins, std::vector<PinDesc> outs,
                    std::string code, std::string tip) {
        ins.insert(ins.begin(), exec_pin("in"));
        outs.insert(outs.begin(), exec_pin("out"));
        L.push_back({std::move(type), std::move(category), std::move(title), std::move(tip), K::Statement, std::move(ins),
                     std::move(outs), {}, std::move(code), {}});
    };
    const PinDesc self_entity = make_pin("entity", T::Entity, "self");
    stmt("debug.log", "Debug", "Log", {make_pin("message", T::Any, "Hello")}, {}, "print(tostring({message}))", "Writes to the log (channel script)");
    stmt("debug.warn", "Debug", "Log Warning", {make_pin("message", T::Any, "Careful")}, {}, "log.warn(tostring({message}))",
         "Writes a warning to the log and the Studio console");
    stmt("event.emit", "Events", "Send Event",
         {make_pin("event", T::String, "opened"), make_pin("payload", T::Any, Value()), make_pin("target", T::Entity, "")}, {},
         "events.emit({event}, {payload}, {target})",
         "Sends a named event that On Event nodes and scripts receive next frame. No target: every script in the scene");
    stmt("timer.start", "Events", "Start Timer",
         {self_entity, make_pin("name", T::String, "tick"), make_pin("seconds", T::Number, 1), make_pin("repeat", T::Bool, false)}, {},
         "{entity}:start_timer({name}, {seconds}, {repeat})", "Sends the event name to the entity after a number of seconds (again and again with repeat)");
    stmt("timer.stop", "Events", "Stop Timer", {self_entity, make_pin("name", T::String, "tick")}, {}, "{entity}:stop_timer({name})",
         "Cancels a timer started with Start Timer");
    stmt("entity.rotate", "Entity", "Rotate", {self_entity, make_pin("axis", T::Vector, vec(0, 1, 0)), make_pin("degrees", T::Number, 90)}, {},
         "{entity}:rotate({axis}, {degrees})", "Turns the entity about an axis by an angle");
    stmt("entity.look_at", "Entity", "Look At", {self_entity, make_pin("target", T::Vector, vec(0, 0, 0))}, {}, "{entity}:look_at({target})",
         "Turns the entity so its forward points at a world position");
    stmt("entity.set_velocity", "Physics", "Set Velocity", {self_entity, make_pin("velocity", T::Vector, vec(0, 0, 0))}, {},
         "{entity}.velocity = {velocity}", "Sets the linear velocity of a dynamic body");
    stmt("character.move", "Physics", "Move Character", {self_entity, make_pin("velocity", T::Vector, vec(0, 0, 0))}, {},
         "{entity}:move_character({velocity})", "Moves a CharacterController this step (use from On Fixed Update)");
    stmt("character.jump", "Physics", "Jump", {self_entity, make_pin("speed", T::Number, 6)}, {make_pin("jumped", T::Bool)},
         "{=jumped} = {entity}:jump({speed})", "Makes a grounded CharacterController jump; jumped is false in the air");
    stmt("physics.raycast", "Physics", "Raycast",
         {make_pin("origin", T::Vector, vec(0, 0, 0)), make_pin("direction", T::Vector, vec(0, -1, 0)), make_pin("distance", T::Number, 100)},
         {make_pin("hit", T::Bool), make_pin("entity", T::Entity), make_pin("point", T::Vector), make_pin("normal", T::Vector),
          make_pin("hit_distance", T::Number)},
         "do local h = physics.available() and physics.raycast({origin}, {direction}, {distance}) or nil; {=hit} = h ~= nil; "
         "{=entity} = h and h.entity or nil; {=point} = h and h.point or vector.zero; {=normal} = h and h.normal or vector.zero; "
         "{=hit_distance} = h and h.distance or 0 end",
         "Casts a ray into the 3D physics world and reports the first body it hits");
    stmt("tag.add", "Gameplay", "Add Tag", {self_entity, make_pin("tag", T::String, "Status.Burning")}, {}, "{entity}:add_tag({tag})",
         "Adds a gameplay tag (creates the Tags component when needed)");
    stmt("tag.remove", "Gameplay", "Remove Tag", {self_entity, make_pin("tag", T::String, "Status.Burning")}, {}, "{entity}:remove_tag({tag})",
         "Removes a gameplay tag");
    stmt("attribute.set", "Gameplay", "Set Attribute", {self_entity, make_pin("name", T::String, "health"), make_pin("value", T::Number, 100)}, {},
         "{entity}:set_attribute({name}, {value})", "Sets the base value of an AttributeSet attribute");
    stmt("attribute.modify", "Gameplay", "Change Attribute",
         {self_entity, make_pin("name", T::String, "health"), make_pin("amount", T::Number, -10)}, {make_pin("value", T::Number)},
         "{=value} = {entity}:modify_attribute({name}, {amount}) or 0", "Adds an amount (negative to subtract) to an attribute, within its limits");
    stmt("ui.set_text", "UI", "Set Text", {self_entity, make_pin("text", T::Any, "Score: 0")}, {}, "{entity}:set_text(tostring({text}))",
         "Changes the text of a UiText");
    stmt("sprite.play", "Animation", "Play Sprite Clip", {self_entity, make_pin("clip", T::String, "run")}, {}, "{entity}:play_sprite({clip})",
         "Plays a clip of the entity's SpriteAnimator");
    stmt("particles.emit", "Effects", "Emit Particles", {self_entity, make_pin("count", T::Number, 20)}, {}, "{entity}:emit_particles({count})",
         "Bursts particles from the entity's ParticleEmitter");
    stmt("entity.set_position", "Entity", "Set Position", {self_entity, make_pin("position", T::Vector, vec(0, 0, 0))}, {},
         "{entity}.position = {position}", "Moves the entity to a world position");
    stmt("entity.translate", "Entity", "Translate", {self_entity, make_pin("delta", T::Vector, vec(0, 0, 0))}, {},
         "{entity}.position = {entity}.position + {delta}", "Moves the entity by an offset");
    stmt("entity.set_rotation", "Entity", "Set Rotation", {self_entity, make_pin("degrees", T::Vector, vec(0, 0, 0))}, {},
         "{entity}.rotation = {degrees}", "Sets the rotation as Euler angles in degrees");
    stmt("entity.set_scale", "Entity", "Set Scale", {self_entity, make_pin("scale", T::Vector, vec(1, 1, 1))}, {}, "{entity}.scale = {scale}",
         "Sets the scale");
    stmt("entity.set_visible", "Entity", "Set Visible", {self_entity, make_pin("visible", T::Bool, true)}, {},
         "{entity}:set_visible({visible})", "Shows or hides the entity's mesh or sprite");
    stmt("entity.set_color", "Entity", "Set Color", {self_entity, make_pin("color", T::Vector, vec(1, 1, 1))}, {},
         "{entity}:set_color({color})", "Tints the entity's mesh or sprite");
    stmt("entity.add_impulse", "Physics", "Add Impulse", {self_entity, make_pin("impulse", T::Vector, vec(0, 5, 0))}, {},
         "{entity}:add_impulse({impulse})", "Kicks a dynamic body");
    stmt("entity.add_force", "Physics", "Add Force", {self_entity, make_pin("force", T::Vector, vec(0, 0, 0))}, {},
         "{entity}:add_force({force})", "Pushes a dynamic body this step");
    stmt("entity.set_destination", "Navigation", "Set Destination", {self_entity, make_pin("target", T::Vector, vec(0, 0, 0))}, {},
         "{entity}:set_destination({target})", "Sends a NavAgent towards a point");
    stmt("entity.destroy", "Entity", "Destroy", {self_entity}, {}, "scene.destroy({entity})", "Removes the entity from the scene");
    stmt("scene.spawn", "Scene", "Spawn Entity", {make_pin("name", T::String, "Entity")}, {make_pin("entity", T::Entity)},
         "{=entity} = scene.spawn({name})", "Creates an empty entity");
    stmt("scene.instantiate", "Scene", "Instantiate Prefab", {make_pin("prefab", T::String, ""), make_pin("position", T::Vector, vec(0, 0, 0))},
         {make_pin("entity", T::Entity)}, "{=entity} = scene.instantiate({prefab}, { position = {position} })",
         "Creates an instance of a .vprefab asset");
    stmt("scene.load", "Scene", "Load Scene", {make_pin("path", T::String, "scenes/main.vscene")}, {}, "scene.load({path})",
         "Switches to another scene at the end of the update");
    stmt("audio.play", "Audio", "Play Sound", {make_pin("clip", T::String, "")}, {}, "audio.play({clip})", "Plays a one-shot sound");
    stmt("entity.play_audio", "Audio", "Play Audio Source", {self_entity}, {}, "{entity}:play_audio()", "Plays the entity's AudioSource");
    stmt("anim.play", "Animation", "Play Animation", {self_entity, make_pin("clip", T::String, "Idle"), make_pin("fade", T::Number, 0.2)}, {},
         "{entity}:play_animation({clip}, {fade})", "Cross-fades the Animator to a clip (without a controller)");
    stmt("anim.set_param", "Animation", "Set Anim Parameter", {self_entity, make_pin("name", T::String, "speed"), make_pin("value", T::Any, 0)},
         {}, "{entity}:set_anim_param({name}, {value})", "Sets a float, int or bool parameter of the Animator's controller");
    stmt("anim.trigger", "Animation", "Fire Anim Trigger", {self_entity, make_pin("name", T::String, "jump")}, {},
         "{entity}:anim_trigger({name})", "Sets a controller trigger; the transition using it consumes it");
    stmt("anim.set_layer_weight", "Animation", "Set Anim Layer Weight",
         {self_entity, make_pin("layer", T::String, "UpperBody"), make_pin("weight", T::Number, 1)}, {},
         "{entity}:set_anim_layer_weight({layer}, {weight})", "Sets a controller layer's weight (0..1)");
    stmt("anim.set_morph_weight", "Animation", "Set Morph Weight",
         {self_entity, make_pin("target", T::String, "Smile"), make_pin("weight", T::Number, 1)}, {},
         "{entity}:set_morph_weight({target}, {weight})", "Sets a morph target (blend shape) weight on the entity's mesh");
    stmt("anim.speak", "Animation", "Speak Line", {self_entity, make_pin("text", T::String, "Hello there!"), make_pin("duration", T::Number, 0)},
         {}, "{entity}:speak({text}, {duration})", "Lip-syncs a typed line on the character (duration 0: natural pace)");
    stmt("anim.stop_speaking", "Animation", "Stop Speaking", {self_entity}, {}, "{entity}:stop_speaking()",
         "Stops the character's line; the mouth eases back");
    stmt("anim.set_ik_target", "Animation", "Set IK Target", {self_entity, make_pin("target", T::Vector, vec(0, 0, 0)), make_pin("weight", T::Number, 1)},
         {}, "{entity}:set_ik_target({target}, {weight})", "Points the entity's IKConstraint at a world position");

    // The Behaviours' game without code (ADR-0344): score, winning and losing, health, mouse look,
    // lights and horror staples. Lights go through entity:set, which keeps the fields it is not given.
    stmt("game.add_score", "Game", "Add Score", {make_pin("amount", T::Number, 1)}, {}, "game.add_score({amount})",
         "Adds points to the Game Rules score (negative to take some away)");
    stmt("game.win", "Game", "Win Game", {}, {}, "game.win()", "Ends the game with the Game Rules win message");
    stmt("game.lose", "Game", "Lose Game", {}, {}, "game.lose()", "Ends the game with the Game Rules game-over message");
    stmt("game.hurt", "Game", "Hurt", {self_entity, make_pin("amount", T::Number, 1)}, {make_pin("hit", T::Bool)},
         "{=hit} = {entity}:hurt({amount}, self.entity)",
         "Takes health from an entity with Health (respecting its safety time); at zero it dies like any Behaviour victim");
    stmt("game.heal", "Game", "Heal", {self_entity, make_pin("amount", T::Number, 1)}, {make_pin("healed", T::Bool)},
         "{=healed} = {entity}:heal({amount}, self.entity)", "Gives health back to an entity with Health, up to its max");
    stmt("dialogue.talk", "Dialogue", "Start Conversation", {self_entity, make_pin("section", T::String, "")}, {make_pin("started", T::Bool)},
         "{=started} = {entity}:talk({section})", "Starts the entity's Conversation (section empty: its start), wherever the player is");
    stmt("dialogue.stop", "Dialogue", "End Conversation", {}, {}, "dialogue.stop()", "Ends the conversation on screen");
    stmt("dialogue.set", "Dialogue", "Set Dialogue Variable", {make_pin("name", T::String, "met_guard"), make_pin("value", T::Any, true)}, {},
         "dialogue.set({name}, {value})", "Sets a variable the screenplays read in conditions and {text}");
    stmt("input.capture_mouse", "Input", "Capture Mouse", {make_pin("capture", T::Bool, true)}, {}, "input.capture_mouse({capture})",
         "Hides and locks the cursor for mouse look (Escape frees it until the player clicks the game)");
    stmt("light.set_intensity", "Lighting", "Set Light Brightness", {self_entity, make_pin("intensity", T::Number, 3)}, {},
         "{entity}:set(\"Light\", { intensity = {intensity} })", "Changes the brightness of the entity's Light (0 turns it off)");
    stmt("light.set_range", "Lighting", "Set Light Range", {self_entity, make_pin("range", T::Number, 10)}, {},
         "{entity}:set(\"Light\", { range = {range} })", "Changes how far the entity's point or spot Light reaches");
    stmt("flashlight.set_on", "Lighting", "Switch Flashlight", {self_entity, make_pin("on", T::Bool, true)}, {},
         "{entity}:set(\"Flashlight\", { on = {on} })", "Turns the entity's Flashlight behaviour on or off");
    // Studio 2 courses (ADR-0457): cutscenes, monsters that hear and child lookups without Luau.
    stmt("sequence.play", "Animation", "Play Sequence", {self_entity, make_pin("sequence", T::String, "sequences/intro.vseq")}, {},
         "{entity}:play_sequence({sequence})", "Plays a Sequencer timeline on the entity (empty: its own Sequence Player's)");
    stmt("sequence.stop", "Animation", "Stop Sequence", {self_entity}, {}, "{entity}:stop_sequence()",
         "Stops the Sequencer timeline playing on the entity");
    stmt("ai.report_noise", "Navigation", "Report Noise",
         {make_pin("position", T::Vector, vec(0, 0, 0)), make_pin("loudness", T::Number, 1)}, {},
         "ai.report_noise({position}, {loudness}, self.entity)", "Makes a noise that AI with hearing Perception can hear and investigate");
    // Environment queries (ADR-0460): `from` takes a position or an entity.
    stmt("ai.find_cover", "Navigation", "Find Cover",
         {self_entity, make_pin("from", T::Any, vec(0, 0, 10)), make_pin("radius", T::Number, 8)},
         {make_pin("found", T::Bool), make_pin("point", T::Vector)},
         "do local p = ai.available() and ai.query({entity}, {radius = {radius}, tests = {{test = \"visible\", from = {from}, "
         "want = false}, {test = \"distance\", prefer = \"near\"}}}) or nil; {=found} = p ~= nil; {=point} = p or vector.zero end",
         "Finds the nearest point within radius that cannot be seen from a position or entity (physics walls block sight)");
    stmt("ai.find_point_away", "Navigation", "Find Point Away",
         {self_entity, make_pin("from", T::Any, vec(0, 0, 0)), make_pin("radius", T::Number, 8)},
         {make_pin("found", T::Bool), make_pin("point", T::Vector)},
         "do local p = ai.available() and ai.query({entity}, {radius = {radius}, tests = {{test = \"distance\", from = {from}, "
         "prefer = \"far\"}, {test = \"reachable\"}}}) or nil; {=found} = p ~= nil; {=point} = p or vector.zero end",
         "Finds the reachable point within radius farthest from a position or entity, for fleeing");

    auto pure = [&](std::string type, std::string category, std::string title, std::vector<PinDesc> ins, std::vector<PinDesc> outs,
                    std::vector<std::string> code, std::string tip = {}) {
        L.push_back({std::move(type), std::move(category), std::move(title), std::move(tip), K::Pure, std::move(ins), std::move(outs), {},
                     {}, std::move(code)});
    };
    pure("const.number", "Values", "Number", {make_pin("value", T::Number, 0)}, {make_pin("value", T::Number)}, {"{value}"});
    pure("const.bool", "Values", "Boolean", {make_pin("value", T::Bool, false)}, {make_pin("value", T::Bool)}, {"{value}"});
    pure("const.string", "Values", "Text", {make_pin("value", T::String, "")}, {make_pin("value", T::String)}, {"{value}"});
    pure("const.vector", "Values", "Vector", {make_pin("value", T::Vector, vec(0, 0, 0))}, {make_pin("value", T::Vector)}, {"{value}"});
    pure("entity.self", "Entity", "Self", {}, {make_pin("entity", T::Entity)}, {"{self}.entity"}, "The entity running this graph");
    pure("entity.find_child", "Entity", "Find Child", {self_entity, make_pin("name", T::String, "")}, {make_pin("child", T::Entity)},
         {"{entity}:find_child({name})"}, "The entity's direct child with this name (nil when none)");
    pure("entity.find", "Entity", "Find Entity", {make_pin("name", T::String, "")}, {make_pin("entity", T::Entity)}, {"scene.find({name})"},
         "First entity with this name (nil when none)");
    pure("entity.position", "Entity", "Get Position", {self_entity}, {make_pin("position", T::Vector)}, {"{entity}.position"});
    pure("entity.rotation", "Entity", "Get Rotation", {self_entity}, {make_pin("degrees", T::Vector)}, {"{entity}.rotation"});
    pure("entity.scale", "Entity", "Get Scale", {self_entity}, {make_pin("scale", T::Vector)}, {"{entity}.scale"});
    pure("entity.forward", "Entity", "Get Forward", {self_entity}, {make_pin("forward", T::Vector)}, {"{entity}.forward"});
    pure("entity.name", "Entity", "Get Name", {self_entity}, {make_pin("name", T::String)}, {"{entity}.name"});
    pure("entity.valid", "Entity", "Is Valid", {self_entity}, {make_pin("valid", T::Bool)}, {"({entity} ~= nil and {entity}.valid)"},
         "False for nil or destroyed entities");
    pure("entity.velocity", "Physics", "Get Velocity", {self_entity}, {make_pin("velocity", T::Vector)}, {"{entity}.velocity"});
    pure("entity.grounded", "Physics", "Is Grounded", {self_entity}, {make_pin("grounded", T::Bool)}, {"({entity}.grounded == true)"},
         "True while a CharacterController stands on something");
    pure("tag.has", "Gameplay", "Has Tag", {self_entity, make_pin("tag", T::String, "Enemy")}, {make_pin("has", T::Bool)}, {"{entity}:has_tag({tag})"},
         "True when the entity has the tag or one below it (Enemy matches Enemy.Orc)");
    pure("tag.find", "Gameplay", "Find Tagged", {make_pin("tag", T::String, "Player")}, {make_pin("entity", T::Entity)}, {"scene.tagged({tag})[1]"},
         "The first entity with the tag (nil when none)");
    pure("attribute.get", "Gameplay", "Get Attribute", {self_entity, make_pin("name", T::String, "health")}, {make_pin("value", T::Number)},
         {"({entity}:attribute({name}) or 0)"}, "The current value of an AttributeSet attribute (0 when missing)");
    pure("time.now", "Time", "Time", {}, {make_pin("seconds", T::Number)}, {"time.now()"}, "Seconds since the game started");
    pure("time.delta", "Time", "Delta Time", {}, {make_pin("seconds", T::Number)}, {"time.delta()"}, "Length of this frame in seconds");
    pure("anim.state", "Animation", "Anim State", {self_entity}, {make_pin("state", T::String)}, {"({entity}:anim_state() or \"\")"},
         "The controller's current state (empty without a controller)");
    pure("anim.param", "Animation", "Get Anim Parameter", {self_entity, make_pin("name", T::String, "speed")}, {make_pin("value", T::Any)},
         {"{entity}:anim_param({name})"}, "A controller parameter (number, or boolean for bool/trigger; nil when missing)");
    pure("input.action", "Input", "Action Held", {make_pin("action", T::String, "jump")}, {make_pin("held", T::Bool)}, {"input.action({action})"});
    pure("input.action_pressed", "Input", "Action Pressed", {make_pin("action", T::String, "jump")}, {make_pin("pressed", T::Bool)},
         {"input.action_pressed({action})"}, "True on the frame the action started");
    pure("input.action_released", "Input", "Action Released", {make_pin("action", T::String, "jump")}, {make_pin("released", T::Bool)},
         {"input.action_released({action})"});
    pure("input.value", "Input", "Action Value", {make_pin("action", T::String, "move_x")}, {make_pin("value", T::Number)},
         {"input.value({action})"}, "-1..1 for axis actions");
    pure("input.axis", "Input", "Key Axis", {make_pin("negative", T::String, "A"), make_pin("positive", T::String, "D")}, {make_pin("value", T::Number)},
         {"input.axis({negative}, {positive})"});
    pure("input.key_down", "Input", "Key Held", {make_pin("key", T::String, "Space")}, {make_pin("held", T::Bool)}, {"input.down({key})"});
    pure("input.mouse_delta", "Input", "Mouse Movement", {}, {make_pin("delta", T::Vector)}, {"input.mouse_delta()"},
         "How far the mouse moved this frame in pixels (x right, y down)");
    pure("game.score", "Game", "Score", {}, {make_pin("score", T::Number)}, {"(game.score() or 0)"}, "The Game Rules score");
    pure("game.health", "Game", "Health", {make_pin("entity", T::Entity, "self")}, {make_pin("health", T::Number), make_pin("max", T::Number)},
         {"(({entity}:has(\"Health\") and {entity}:get(\"Health\").current) or 0)", "(({entity}:has(\"Health\") and {entity}:get(\"Health\").max) or 0)"},
         "An entity's health and full health (0 without Health)");
    pure("input.key_pressed", "Input", "Key Pressed", {make_pin("key", T::String, "Space")}, {make_pin("pressed", T::Bool)},
         {"input.pressed({key})"});
    auto binary = [&](std::string type, std::string title, std::string op, T in, T out, Value def = 0) {
        pure(std::move(type), out == T::Bool && in != T::Bool ? "Compare" : (in == T::Bool ? "Logic" : "Math"), std::move(title),
             {make_pin("a", in, def), make_pin("b", in, def)}, {make_pin("result", out)}, {"({a} " + op + " {b})"});
    };
    pure("math.expression", "Math", "Math Expression", {}, {make_pin("result", T::Number)}, {"0"},
         "One node for a whole formula such as a * 2 + sin(b): each name becomes an input. Edit the formula in the details panel");
    binary("math.add", "Add", "+", T::Any, T::Any);
    binary("math.subtract", "Subtract", "-", T::Any, T::Any);
    binary("math.multiply", "Multiply", "*", T::Any, T::Any, 1);
    binary("math.divide", "Divide", "/", T::Any, T::Any, 1);
    binary("math.modulo", "Modulo", "%", T::Number, T::Number, 1);
    binary("math.power", "Power", "^", T::Number, T::Number, 1);
    binary("math.greater", "Greater", ">", T::Number, T::Bool);
    binary("math.less", "Less", "<", T::Number, T::Bool);
    binary("math.greater_equal", "Greater Or Equal", ">=", T::Number, T::Bool);
    binary("math.less_equal", "Less Or Equal", "<=", T::Number, T::Bool);
    binary("math.equal", "Equal", "==", T::Any, T::Bool);
    binary("math.not_equal", "Not Equal", "~=", T::Any, T::Bool);
    binary("logic.and", "And", "and", T::Bool, T::Bool, false);
    binary("logic.or", "Or", "or", T::Bool, T::Bool, false);
    pure("logic.not", "Logic", "Not", {make_pin("value", T::Bool, false)}, {make_pin("result", T::Bool)}, {"(not {value})"});
    pure("math.negate", "Math", "Negate", {make_pin("value", T::Any, 0)}, {make_pin("result", T::Any)}, {"(-{value})"});
    auto unary = [&](std::string type, std::string title, std::string fn) {
        pure(std::move(type), "Math", std::move(title), {make_pin("value", T::Number, 0)}, {make_pin("result", T::Number)}, {fn + "({value})"});
    };
    unary("math.abs", "Absolute", "math.abs");
    unary("math.floor", "Floor", "math.floor");
    unary("math.ceil", "Ceil", "math.ceil");
    unary("math.sqrt", "Square Root", "math.sqrt");
    unary("math.sin", "Sine", "math.sin");
    unary("math.cos", "Cosine", "math.cos");
    unary("math.radians", "To Radians", "math.rad");
    unary("math.tan", "Tangent", "math.tan");
    unary("math.round", "Round", "math.round");
    unary("math.sign", "Sign", "math.sign");
    pure("math.atan2", "Math", "Atan2", {make_pin("y", T::Number, 0), make_pin("x", T::Number, 1)}, {make_pin("radians", T::Number)},
         {"math.atan2({y}, {x})"}, "The angle of the point (x, y) in radians");
    pure("math.pi", "Math", "Pi", {}, {make_pin("value", T::Number)}, {"math.pi"});
    pure("math.map_range", "Math", "Map Range",
         {make_pin("value", T::Number, 0), make_pin("from_min", T::Number, 0), make_pin("from_max", T::Number, 1), make_pin("to_min", T::Number, 0),
          make_pin("to_max", T::Number, 1)},
         {make_pin("result", T::Number)}, {"({to_min} + ({value} - {from_min}) / ({from_max} - {from_min}) * ({to_max} - {to_min}))"},
         "Re-scales a value from one range to another (not clamped)");
    pure("math.random_int", "Math", "Random Integer", {make_pin("min", T::Number, 1), make_pin("max", T::Number, 6)}, {make_pin("result", T::Number)},
         {"math.random(math.floor({min}), math.floor({max}))"}, "A new whole number from min to max (inclusive) every time it is read");
    pure("math.min", "Math", "Min", {make_pin("a", T::Number, 0), make_pin("b", T::Number, 0)}, {make_pin("result", T::Number)}, {"math.min({a}, {b})"});
    pure("math.max", "Math", "Max", {make_pin("a", T::Number, 0), make_pin("b", T::Number, 0)}, {make_pin("result", T::Number)}, {"math.max({a}, {b})"});
    pure("math.clamp", "Math", "Clamp", {make_pin("value", T::Number, 0), make_pin("min", T::Number, 0), make_pin("max", T::Number, 1)},
         {make_pin("result", T::Number)}, {"math.clamp({value}, {min}, {max})"});
    pure("math.lerp", "Math", "Lerp", {make_pin("a", T::Any, 0), make_pin("b", T::Any, 1), make_pin("t", T::Number, 0.5)}, {make_pin("result", T::Any)},
         {"({a} + ({b} - {a}) * {t})"});
    pure("math.random_range", "Math", "Random Range", {make_pin("min", T::Number, 0), make_pin("max", T::Number, 1)}, {make_pin("result", T::Number)},
         {"({min} + math.random() * ({max} - {min}))"}, "A new random number every time it is read");
    pure("vector.make", "Vector", "Make Vector", {make_pin("x", T::Number, 0), make_pin("y", T::Number, 0), make_pin("z", T::Number, 0)},
         {make_pin("vector", T::Vector)}, {"vector.create({x}, {y}, {z})"});
    pure("vector.split", "Vector", "Split Vector", {make_pin("vector", T::Vector, vec(0, 0, 0))},
         {make_pin("x", T::Number), make_pin("y", T::Number), make_pin("z", T::Number)}, {"{vector}.x", "{vector}.y", "{vector}.z"});
    pure("vector.length", "Vector", "Length", {make_pin("vector", T::Vector, vec(0, 0, 0))}, {make_pin("length", T::Number)},
         {"vector.magnitude({vector})"});
    pure("vector.normalize", "Vector", "Normalize", {make_pin("vector", T::Vector, vec(0, 0, 1))}, {make_pin("vector", T::Vector)},
         {"vector.normalize({vector})"});
    pure("vector.dot", "Vector", "Dot", {make_pin("a", T::Vector, vec(0, 0, 0)), make_pin("b", T::Vector, vec(0, 0, 0))}, {make_pin("result", T::Number)},
         {"vector.dot({a}, {b})"});
    pure("vector.cross", "Vector", "Cross", {make_pin("a", T::Vector, vec(0, 0, 0)), make_pin("b", T::Vector, vec(0, 0, 0))},
         {make_pin("result", T::Vector)}, {"vector.cross({a}, {b})"});
    pure("vector.distance", "Vector", "Distance", {make_pin("a", T::Vector, vec(0, 0, 0)), make_pin("b", T::Vector, vec(0, 0, 0))},
         {make_pin("distance", T::Number)}, {"vector.magnitude({a} - {b})"});
    pure("string.concat", "Text", "Join Text", {make_pin("a", T::Any, ""), make_pin("b", T::Any, "")}, {make_pin("text", T::String)},
         {"(tostring({a}) .. tostring({b}))"});
    pure("string.length", "Text", "Text Length", {make_pin("text", T::String, "")}, {make_pin("length", T::Number)}, {"string.len({text})"});
    pure("string.upper", "Text", "Upper Case", {make_pin("text", T::String, "")}, {make_pin("text", T::String)}, {"string.upper({text})"});
    pure("string.lower", "Text", "Lower Case", {make_pin("text", T::String, "")}, {make_pin("text", T::String)}, {"string.lower({text})"});
    pure("string.contains", "Text", "Contains Text", {make_pin("text", T::String, ""), make_pin("part", T::String, "")}, {make_pin("found", T::Bool)},
         {"(string.find({text}, {part}, 1, true) ~= nil)"});
    pure("string.format_number", "Text", "Format Number", {make_pin("value", T::Number, 0), make_pin("decimals", T::Number, 0)},
         {make_pin("text", T::String)}, {"string.format(\"%.\" .. math.clamp(math.floor({decimals}), 0, 9) .. \"f\", {value})"},
         "A number as text with a fixed number of decimals");
    pure("flow.select", "Flow", "Select", {make_pin("condition", T::Bool, true), make_pin("a", T::Any, 1), make_pin("b", T::Any, 0)},
         {make_pin("result", T::Any)}, {"(if {condition} then {a} else {b})"}, "A when the condition is true, otherwise B");
    pure("string.from", "Text", "To Text", {make_pin("value", T::Any, 0)}, {make_pin("text", T::String)}, {"tostring({value})"});
    return L;
}

const std::vector<NodeDesc>& library() {
    static const std::vector<NodeDesc> lib = build_library();
    return lib;
}

const PinDesc* find_pin(const std::vector<PinDesc>& pins, std::string_view name) {
    for (const auto& p : pins)
        if (p.name == name) return &p;
    return nullptr;
}

bool is_identifier(std::string_view s) {
    if (s.empty() || s.size() > 64 || !(std::isalpha(static_cast<unsigned char>(s[0])))) return false;
    for (char c : s)
        if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_')) return false;
    static const std::set<std::string_view> reserved = {
        "and",    "break", "do",     "else",   "elseif", "end",       "false",      "for",   "function",   "if",
        "in",     "local", "nil",    "not",    "or",     "repeat",    "return",     "then",  "true",       "until",
        "while",  "continue", "type", "export", "entity", "start",    "update",     "fixed_update", "reload", "save_state",
        "load_state"};
    if (reserved.contains(s)) return false;
    return !s.starts_with("on_");
}

std::string number_literal(double d) {
    if (!std::isfinite(d)) d = 0.0;
    if (d == std::floor(d) && std::abs(d) < 1e15) {
        const auto i = static_cast<long long>(d);
        return i < 0 ? std::format("({})", i) : std::format("{}", i);
    }
    std::string s = std::format("{}", d);
    return d < 0 ? "(" + s + ")" : s;
}

std::string string_literal(std::string_view s) {
    std::string out = "\"";
    for (unsigned char c : s) {
        switch (c) {
        case '\\': out += "\\\\"; break;
        case '"': out += "\\\""; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20 || c == 0x7f) out += std::format("\\{:03d}", static_cast<int>(c));
            else out += static_cast<char>(c);
        }
    }
    return out + "\"";
}

std::string vector_literal(const Value& v) {
    double c[3] = {0, 0, 0};
    if (v.is_array())
        for (std::size_t i = 0; i < 3 && i < v.size(); ++i) c[i] = v[i].as_number();
    else if (v.is_number())
        c[0] = c[1] = c[2] = v.as_number();
    return std::format("vector.create({}, {}, {})", number_literal(c[0]), number_literal(c[1]), number_literal(c[2]));
}

std::string literal(PinType type, const Value& v) {
    switch (type) {
    case PinType::Number: return number_literal(v.as_number());
    case PinType::Bool: return v.as_bool() ? "true" : "false";
    case PinType::String: return string_literal(v.is_string() ? v.as_string() : std::string_view{});
    case PinType::Vector: return vector_literal(v);
    case PinType::Entity:
        if (v.is_string() && v.as_string() == "self") return "self.entity";
        if (v.is_string() && !v.as_string().empty()) return "scene.find(" + string_literal(v.as_string()) + ")";
        return "nil";
    case PinType::Any:
        if (v.is_number()) return number_literal(v.as_number());
        if (v.is_bool()) return v.as_bool() ? "true" : "false";
        if (v.is_string()) return string_literal(v.as_string());
        if (v.is_array()) return vector_literal(v);
        return "nil";
    case PinType::Vec2:
    case PinType::Vec4:
    case PinType::Points:
    case PinType::Exec: break;
    }
    return "nil";
}

std::string variable_field(const GraphVariable& v) { return v.exposed ? v.name : "_v_" + v.name; }

} // namespace

std::span<const NodeDesc> node_library() { return library(); }

std::span<const NodeDesc> node_library(GraphDomain domain) {
    switch (domain) {
    case GraphDomain::Material: return material_node_library();
    case GraphDomain::Procedural: return procedural_node_library();
    case GraphDomain::Particle: return particle_node_library();
    case GraphDomain::Sound: return sound_node_library();
    case GraphDomain::Script: break;
    }
    return node_library();
}

const NodeDesc* find_node_desc(std::string_view type, GraphDomain domain) {
    // Node descriptions are looked up for every pin of every node, every frame in the editor and
    // many times per compile: hash them once instead of scanning the library (ADR-0360).
    using Index = std::unordered_map<std::string_view, const NodeDesc*>;
    const auto build = [](std::span<const NodeDesc> lib) {
        Index idx;
        idx.reserve(lib.size());
        for (const auto& d : lib) idx.emplace(d.type, &d);
        return idx;
    };
    static const Index script = build(node_library());
    static const Index material = build(material_node_library());
    static const Index procedural = build(procedural_node_library());
    static const Index particle = build(particle_node_library());
    static const Index sound = build(sound_node_library());
    const Index& idx = domain == GraphDomain::Material     ? material
                       : domain == GraphDomain::Procedural ? procedural
                       : domain == GraphDomain::Particle   ? particle
                       : domain == GraphDomain::Sound      ? sound
                                                           : script;
    const auto it = idx.find(type);
    return it == idx.end() ? nullptr : it->second;
}

const NodeDesc* find_node_desc(std::string_view type) {
    if (const NodeDesc* d = find_node_desc(type, GraphDomain::Script)) return d;
    if (const NodeDesc* d = find_node_desc(type, GraphDomain::Material)) return d;
    if (const NodeDesc* d = find_node_desc(type, GraphDomain::Procedural)) return d;
    if (const NodeDesc* d = find_node_desc(type, GraphDomain::Particle)) return d;
    return find_node_desc(type, GraphDomain::Sound);
}

// ---- graph editing ----

GraphNode* ScriptGraph::node(std::uint32_t id) noexcept {
    for (auto& n : nodes)
        if (n.id == id) return &n;
    return nullptr;
}
const GraphNode* ScriptGraph::node(std::uint32_t id) const noexcept {
    for (const auto& n : nodes)
        if (n.id == id) return &n;
    return nullptr;
}
const GraphVariable* ScriptGraph::variable(std::string_view name) const noexcept {
    for (const auto& v : variables)
        if (v.name == name) return &v;
    return nullptr;
}

const GraphVariable* GraphFunction::local(std::string_view local_name) const noexcept {
    for (const auto& v : locals)
        if (v.name == local_name) return &v;
    return nullptr;
}

const GraphVariable* ScriptGraph::variable_or_local(std::string_view name) const noexcept {
    if (const GraphVariable* v = variable(name)) return v;
    for (const auto& f : functions)
        if (const GraphVariable* v = f.local(name)) return v;
    return nullptr;
}

const GraphFunction* ScriptGraph::function(std::string_view name) const noexcept {
    for (const auto& f : functions)
        if (f.name == name) return &f;
    return nullptr;
}

GraphComment* ScriptGraph::comment(std::uint32_t id) noexcept {
    for (auto& c : comments)
        if (c.id == id) return &c;
    return nullptr;
}

std::uint32_t ScriptGraph::add_comment(std::string text, float x, float y, float width, float height) {
    for (const auto& n : nodes) next_id = std::max(next_id, n.id + 1);
    for (const auto& c : comments) next_id = std::max(next_id, c.id + 1);
    GraphComment c;
    c.id = next_id++;
    c.text = std::move(text);
    c.x = x;
    c.y = y;
    c.width = std::max(width, 40.0f);
    c.height = std::max(height, 40.0f);
    comments.push_back(std::move(c));
    return comments.back().id;
}

void ScriptGraph::remove_comment(std::uint32_t id) {
    std::erase_if(comments, [&](const GraphComment& c) { return c.id == id; });
}

std::uint32_t ScriptGraph::required_version() const noexcept {
    if (!functions.empty() || !comments.empty()) return 2;
    for (const auto& n : nodes)
        if (n.breakpoint) return 2;
    return 1;
}

std::uint32_t ScriptGraph::add_node(std::string type, float x, float y) {
    for (const auto& n : nodes) next_id = std::max(next_id, n.id + 1);
    for (const auto& c : comments) next_id = std::max(next_id, c.id + 1);
    GraphNode n;
    n.id = next_id++;
    n.type = std::move(type);
    n.x = x;
    n.y = y;
    nodes.push_back(std::move(n));
    return nodes.back().id;
}

void ScriptGraph::remove_node(std::uint32_t id) {
    std::erase_if(nodes, [&](const GraphNode& n) { return n.id == id; });
    std::erase_if(links, [&](const GraphLink& l) { return l.from_node == id || l.to_node == id; });
}

namespace {

int sequence_outputs(const GraphNode& n) {
    const Value& v = n.config["outputs"];
    if (!v.is_number()) return 3;
    return static_cast<int>(std::clamp<std::int64_t>(v.as_int(), 2, kMaxSequenceOutputs)); // as_int saturates (ADR-1405)
}

// A data reroute takes the type of the output feeding it (Any when unlinked). Chains of reroutes
// resolve through each other; a depth limit keeps malformed cycles from recursing forever.
PinType reroute_type(const ScriptGraph& g, const GraphNode& n) {
    thread_local int depth = 0;
    if (depth > 64) return PinType::Any;
    for (const auto& l : g.links) {
        if (l.to_node != n.id || l.to_pin != "value") continue;
        const GraphNode* src = g.node(l.from_node);
        if (!src) break;
        ++depth;
        const auto outs = g.output_pins(*src);
        --depth;
        for (const auto& p : outs)
            if (p.name == l.from_pin) return p.type == PinType::Exec ? PinType::Any : p.type;
        break;
    }
    return PinType::Any;
}

} // namespace


// ---- Math Expression (ADR-0361) ----
namespace {

struct ExprFunc {
    std::string_view name;
    int min_args, max_args;
};
constexpr ExprFunc kExprFuncs[] = {
    {"abs", 1, 1},   {"sign", 1, 1},  {"floor", 1, 1}, {"ceil", 1, 1},     {"round", 1, 1}, {"frac", 1, 1}, {"sqrt", 1, 1},
    {"exp", 1, 1},   {"log", 1, 2},   {"pow", 2, 2},   {"sin", 1, 1},      {"cos", 1, 1},   {"tan", 1, 1},  {"asin", 1, 1},
    {"acos", 1, 1},  {"atan", 1, 1},  {"atan2", 2, 2}, {"min", 2, 8},      {"max", 2, 8},   {"clamp", 3, 3}, {"lerp", 3, 3},
    {"saturate", 1, 1}, {"deg", 1, 1}, {"rad", 1, 1},
};
const ExprFunc* find_expr_func(std::string_view name) {
    for (const auto& f : kExprFuncs)
        if (f.name == name) return &f;
    return nullptr;
}
std::optional<std::string_view> expr_constant(std::string_view name) {
    if (name == "pi") return "math.pi";
    if (name == "tau") return "(2 * math.pi)";
    if (name == "e") return "2.718281828459045";
    return std::nullopt;
}
bool expr_reserved(std::string_view s) {
    static const std::set<std::string_view> words = {"and", "break", "do", "else", "elseif", "end", "false", "for", "function",
                                                     "if", "in", "local", "nil", "not", "or", "repeat", "return", "then", "true",
                                                     "until", "while", "continue", "self", "math", "type", "export"};
    return words.contains(s);
}

struct ExprToken {
    enum Kind : std::uint8_t { Number, Name, Op, End } kind{End};
    std::string text;
    std::size_t at{0};
};

std::vector<ExprToken> lex_expression(std::string_view t, std::string& error) {
    std::vector<ExprToken> out;
    std::size_t i = 0;
    while (i < t.size()) {
        const unsigned char c = static_cast<unsigned char>(t[i]);
        if (std::isspace(c)) {
            ++i;
            continue;
        }
        if (std::isdigit(c) || (c == '.' && i + 1 < t.size() && std::isdigit(static_cast<unsigned char>(t[i + 1])))) {
            std::size_t j = i;
            while (j < t.size() && (std::isdigit(static_cast<unsigned char>(t[j])) || t[j] == '.')) ++j;
            if (j < t.size() && (t[j] == 'e' || t[j] == 'E') && j + 1 < t.size() &&
                (std::isdigit(static_cast<unsigned char>(t[j + 1])) ||
                 ((t[j + 1] == '-' || t[j + 1] == '+') && j + 2 < t.size() && std::isdigit(static_cast<unsigned char>(t[j + 2]))))) {
                j += 2;
                while (j < t.size() && std::isdigit(static_cast<unsigned char>(t[j]))) ++j;
            }
            double v = 0;
            const auto [ptr, ec] = gamut::from_chars_double(t.data() + i, t.data() + j, v);
            if (ec != std::errc{} || ptr != t.data() + j) {
                error = std::format("'{}' is not a number", t.substr(i, j - i));
                return {};
            }
            out.push_back({ExprToken::Number, number_literal(v), i});
            i = j;
            continue;
        }
        if (std::isalpha(c) || c == '_') {
            std::size_t j = i;
            while (j < t.size() && (std::isalnum(static_cast<unsigned char>(t[j])) || t[j] == '_')) ++j;
            out.push_back({ExprToken::Name, std::string(t.substr(i, j - i)), i});
            i = j;
            continue;
        }
        if (std::string_view("+-*/%^(),").find(static_cast<char>(c)) != std::string_view::npos) {
            out.push_back({ExprToken::Op, std::string(1, static_cast<char>(c)), i});
            ++i;
            continue;
        }
        error = std::format("unexpected '{}' at position {}", static_cast<char>(c), i + 1);
        return {};
    }
    out.push_back({ExprToken::End, {}, t.size()});
    return out;
}

class ExprParser {
public:
    ExprParser(const std::vector<ExprToken>& toks, MathExpression& out) : t_(toks), out_(out) {}
    std::string parse() {
        std::string e = expr();
        if (ok() && peek().kind != ExprToken::End) fail(std::format("unexpected '{}' at position {}", peek().text, peek().at + 1));
        return e;
    }
    bool ok() const { return out_.error.empty(); }

private:
    const ExprToken& peek() const { return t_[std::min(pos_, t_.size() - 1)]; }
    bool is_op(std::string_view op) const { return peek().kind == ExprToken::Op && peek().text == op; }
    void fail(std::string msg) {
        if (out_.error.empty()) out_.error = std::move(msg);
    }
    std::string expr() {
        std::string left = term();
        while (ok() && (is_op("+") || is_op("-"))) {
            const std::string op = t_[pos_++].text;
            left = "(" + left + " " + op + " " + term() + ")";
        }
        return left;
    }
    std::string term() {
        std::string left = unary();
        while (ok() && (is_op("*") || is_op("/") || is_op("%"))) {
            const std::string op = t_[pos_++].text;
            left = "(" + left + " " + op + " " + unary() + ")";
        }
        return left;
    }
    std::string unary() {
        if (++depth_ > 64) {
            fail("the formula is nested too deeply");
            return "0";
        }
        std::string r;
        if (is_op("-")) {
            ++pos_;
            r = "(-" + unary() + ")";
        } else if (is_op("+")) {
            ++pos_;
            r = unary();
        } else {
            r = atom();
            if (ok() && is_op("^")) {
                ++pos_;
                r = "(" + r + " ^ " + unary() + ")";
            }
        }
        --depth_;
        return r;
    }
    std::string atom() {
        const ExprToken& tok = peek();
        if (tok.kind == ExprToken::Number) {
            ++pos_;
            return tok.text;
        }
        if (is_op("(")) {
            ++pos_;
            std::string e = expr();
            if (ok() && !is_op(")")) fail("missing ')'");
            ++pos_;
            return "(" + e + ")";
        }
        if (tok.kind == ExprToken::Name) {
            ++pos_;
            if (is_op("(")) return call(tok);
            if (auto c = expr_constant(tok.text)) return std::string(*c);
            if (find_expr_func(tok.text)) {
                fail(std::format("'{}' needs its value in brackets, like {}(x)", tok.text, tok.text));
                return "0";
            }
            if (expr_reserved(tok.text)) {
                fail(std::format("'{}' is a reserved word; pick another input name", tok.text));
                return "0";
            }
            if (tok.text.size() > 32) {
                fail(std::format("the input name '{}' is longer than 32 letters", tok.text));
                return "0";
            }
            if (std::ranges::find(out_.inputs, tok.text) == out_.inputs.end()) {
                if (out_.inputs.size() >= kMaxExpressionInputs) {
                    fail(std::format("a formula can have at most {} inputs", kMaxExpressionInputs));
                    return "0";
                }
                out_.inputs.push_back(tok.text);
            }
            return "{" + tok.text + "}";
        }
        if (tok.kind == ExprToken::End) fail("the formula ends too early");
        else fail(std::format("unexpected '{}' at position {}", tok.text, tok.at + 1));
        return "0";
    }
    std::string call(const ExprToken& name) {
        const ExprFunc* f = find_expr_func(name.text);
        if (!f) {
            fail(std::format("unknown function '{}'", name.text));
            return "0";
        }
        ++pos_; // (
        std::vector<std::string> args;
        if (!is_op(")")) {
            args.push_back(expr());
            while (ok() && is_op(",")) {
                ++pos_;
                args.push_back(expr());
            }
        }
        if (!ok()) return "0";
        if (!is_op(")")) {
            fail(std::format("missing ')' after the values of {}", name.text));
            return "0";
        }
        ++pos_;
        const int n = static_cast<int>(args.size());
        if (n < f->min_args || n > f->max_args) {
            fail(f->min_args == f->max_args ? std::format("{} takes {} value{}", name.text, f->min_args, f->min_args == 1 ? "" : "s")
                                            : std::format("{} takes {} to {} values", name.text, f->min_args, f->max_args));
            return "0";
        }
        const std::string_view fn = name.text;
        auto joined = [&] {
            std::string j;
            for (const auto& a : args) j += (j.empty() ? "" : ", ") + a;
            return j;
        };
        if (fn == "pow") return "(" + args[0] + " ^ " + args[1] + ")";
        if (fn == "frac") return "(" + args[0] + " - math.floor(" + args[0] + "))";
        if (fn == "lerp") return "(" + args[0] + " + (" + args[1] + " - " + args[0] + ") * " + args[2] + ")";
        if (fn == "clamp") return "math.min(math.max(" + args[0] + ", " + args[1] + "), " + args[2] + ")";
        if (fn == "saturate") return "math.min(math.max(" + args[0] + ", 0), 1)";
        return "math." + std::string(fn) + "(" + joined() + ")";
    }

    const std::vector<ExprToken>& t_;
    MathExpression& out_;
    std::size_t pos_{0};
    int depth_{0};
};

} // namespace

MathExpression parse_math_expression(std::string_view text) {
    MathExpression out;
    if (text.size() > 1024) {
        out.error = "the formula is longer than 1024 characters";
        return out;
    }
    const auto toks = lex_expression(text, out.error);
    if (!out.ok()) return out;
    if (toks.size() == 1) {
        out.error = "type a formula, for example a * 2 + b";
        return out;
    }
    ExprParser parser(toks, out);
    out.code = parser.parse();
    if (!out.ok()) {
        out.code.clear();
        // Keep the inputs a lexical scan finds, so links survive while the formula is being typed.
        out.inputs.clear();
        for (std::size_t i = 0; i + 1 < toks.size(); ++i)
            if (toks[i].kind == ExprToken::Name && !(toks[i + 1].kind == ExprToken::Op && toks[i + 1].text == "(") &&
                !expr_constant(toks[i].text) && !find_expr_func(toks[i].text) && !expr_reserved(toks[i].text) &&
                toks[i].text.size() <= 32 && out.inputs.size() < kMaxExpressionInputs &&
                std::ranges::find(out.inputs, toks[i].text) == out.inputs.end())
                out.inputs.push_back(toks[i].text);
    }
    return out;
}

std::string_view math_expression_text(const GraphNode& n) {
    return n.config["expression"].is_string() ? n.config["expression"].as_string() : std::string_view("a + b");
}

std::vector<PinDesc> ScriptGraph::input_pins(const GraphNode& n) const {
    const NodeDesc* d = find_node_desc(n.type, domain);
    if (!d) return {};
    std::vector<PinDesc> pins = d->inputs;
    if (d->kind == NodeKind::FunctionReturn || d->kind == NodeKind::FunctionCall)
        if (const GraphFunction* f = function(n.config["function"].as_string_or(""))) {
            const auto& params = d->kind == NodeKind::FunctionReturn ? f->outputs : f->inputs;
            for (const auto& p : params) pins.push_back({p.name, p.type, p.default_value});
        }
    if (d->kind == NodeKind::SetVariable)
        if (const GraphVariable* v = variable_or_local(n.config["variable"].as_string_or(""))) {
            pins[1].type = v->type;
            pins[1].default_value = v->default_value;
        }
    if (n.type == "value.reroute") pins[0].type = reroute_type(*this, n);
    if (n.type == "math.expression")
        for (auto& name : parse_math_expression(math_expression_text(n)).inputs) pins.push_back(make_pin(std::move(name), PinType::Number, 0));
    return pins;
}

std::vector<PinDesc> ScriptGraph::output_pins(const GraphNode& n) const {
    const NodeDesc* d = find_node_desc(n.type, domain);
    if (!d) return {};
    std::vector<PinDesc> pins = d->outputs;
    if (d->kind == NodeKind::FunctionEntry || d->kind == NodeKind::FunctionCall)
        if (const GraphFunction* f = function(n.config["function"].as_string_or(""))) {
            const auto& params = d->kind == NodeKind::FunctionEntry ? f->inputs : f->outputs;
            for (const auto& p : params) pins.push_back({p.name, p.type, {}});
        }
    if (d->kind == NodeKind::GetVariable || d->kind == NodeKind::SetVariable)
        if (const GraphVariable* v = variable_or_local(n.config["variable"].as_string_or("")))
            pins.back().type = v->type;
    if (d->kind == NodeKind::Sequence) {
        pins.clear();
        for (int i = 0; i < sequence_outputs(n); ++i) pins.push_back(exec_pin(std::format("then_{}", i)));
    }
    if (d->kind == NodeKind::Switch) {
        std::vector<PinDesc> cases;
        const Value& list = n.config["cases"];
        for (std::size_t i = 0; list.is_array() && i < list.size() && i < kMaxSwitchCases; ++i) {
            PinDesc p = exec_pin(std::format("case_{}", i));
            p.label = list[i].is_string() ? "\"" + std::string(list[i].as_string()) + "\"" : number_literal(list[i].as_number());
            cases.push_back(std::move(p));
        }
        pins.insert(pins.begin(), cases.begin(), cases.end());
    }
    if (n.type == "value.reroute") pins[0].type = reroute_type(*this, n);
    return pins;
}

bool ScriptGraph::connect(std::uint32_t from_node, std::string_view from_pin, std::uint32_t to_node, std::string_view to_pin) {
    const GraphNode* a = node(from_node);
    const GraphNode* b = node(to_node);
    if (!a || !b || from_node == to_node) return false;
    const auto outs = output_pins(*a);
    const auto ins = input_pins(*b);
    const PinDesc* o = find_pin(outs, from_pin);
    const PinDesc* i = find_pin(ins, to_pin);
    if (!o || !i || !pin_types_compatible(o->type, i->type, domain)) return false;
    if (o->type == PinType::Exec)
        std::erase_if(links, [&](const GraphLink& l) { return l.from_node == from_node && l.from_pin == from_pin; });
    else
        std::erase_if(links, [&](const GraphLink& l) { return l.to_node == to_node && l.to_pin == to_pin; });
    links.push_back({from_node, std::string(from_pin), to_node, std::string(to_pin)});
    return true;
}

void ScriptGraph::disconnect_input(std::uint32_t id, std::string_view pin_name) {
    std::erase_if(links, [&](const GraphLink& l) { return l.to_node == id && l.to_pin == pin_name; });
}

// ---- serialization ----

json::Value graph_to_json(const ScriptGraph& g) {
    Value doc = Value::object();
    doc.set("format", "gamut.graph");
    doc.set("version", g.required_version());
    if (g.domain == GraphDomain::Material) doc.set("domain", "material");
    if (g.domain == GraphDomain::Procedural) doc.set("domain", "procedural");
    if (g.domain == GraphDomain::Particle) doc.set("domain", "particle");
    if (g.domain == GraphDomain::Sound) doc.set("domain", "sound");
    std::uint32_t next = g.next_id;
    for (const auto& n : g.nodes) next = std::max(next, n.id + 1);
    doc.set("next_id", next);
    Value vars = Value::array();
    for (const auto& v : g.variables) {
        Value o = Value::object();
        o.set("name", v.name);
        o.set("type", pin_type_name(v.type));
        o.set("default", v.default_value);
        o.set("exposed", v.exposed);
        vars.push(std::move(o));
    }
    doc.set("variables", std::move(vars));
    const auto params_json = [](const std::vector<GraphParam>& params, bool with_default) {
        Value a = Value::array();
        for (const auto& p : params) {
            Value o = Value::object();
            o.set("name", p.name);
            o.set("type", pin_type_name(p.type));
            if (with_default && !p.default_value.is_null()) o.set("default", p.default_value);
            a.push(std::move(o));
        }
        return a;
    };
    if (!g.functions.empty()) {
        Value fv = Value::array();
        for (const auto& f : g.functions) {
            Value o = Value::object();
            o.set("name", f.name);
            if (!f.description.empty()) o.set("description", f.description);
            o.set("inputs", params_json(f.inputs, true));
            o.set("outputs", params_json(f.outputs, false));
            if (!f.locals.empty()) {
                Value lv = Value::array();
                for (const auto& v : f.locals) {
                    Value lo = Value::object();
                    lo.set("name", v.name);
                    lo.set("type", pin_type_name(v.type));
                    lo.set("default", v.default_value);
                    lv.push(std::move(lo));
                }
                o.set("locals", std::move(lv));
            }
            fv.push(std::move(o));
        }
        doc.set("functions", std::move(fv));
    }
    if (!g.comments.empty()) {
        std::vector<const GraphComment*> sorted;
        for (const auto& c : g.comments) sorted.push_back(&c);
        std::sort(sorted.begin(), sorted.end(), [](const GraphComment* a, const GraphComment* b) { return a->id < b->id; });
        const auto r2 = [](float f) { return Value(std::round(f * 100.0) / 100.0); };
        Value cv = Value::array();
        for (const GraphComment* c : sorted) {
            Value o = Value::object();
            o.set("id", c->id);
            o.set("text", c->text);
            o.set("rect", Value(json::Array{r2(c->x), r2(c->y), r2(c->width), r2(c->height)}));
            o.set("color", Value(json::Array{r2(c->color[0]), r2(c->color[1]), r2(c->color[2])}));
            cv.push(std::move(o));
        }
        doc.set("comments", std::move(cv));
    }
    std::vector<const GraphNode*> nodes;
    for (const auto& n : g.nodes) nodes.push_back(&n);
    std::sort(nodes.begin(), nodes.end(), [](const GraphNode* a, const GraphNode* b) { return a->id < b->id; });
    Value nv = Value::array();
    for (const GraphNode* n : nodes) {
        Value o = Value::object();
        o.set("id", n->id);
        o.set("type", n->type);
        o.set("position", Value(json::Array{Value(std::round(n->x * 100.0) / 100.0), Value(std::round(n->y * 100.0) / 100.0)}));
        if (n->inputs.is_object() && n->inputs.size() > 0) {
            // Keys sorted so editing order does not change the file.
            json::Object sorted = n->inputs.as_object();
            std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
            o.set("inputs", Value(std::move(sorted)));
        }
        if (n->config.is_object() && n->config.size() > 0) {
            json::Object sorted = n->config.as_object();
            std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
            o.set("config", Value(std::move(sorted)));
        }
        if (!n->comment.empty()) o.set("comment", n->comment);
        if (n->breakpoint) o.set("breakpoint", true);
        nv.push(std::move(o));
    }
    doc.set("nodes", std::move(nv));
    std::vector<GraphLink> links = g.links;
    std::sort(links.begin(), links.end(), [](const GraphLink& a, const GraphLink& b) {
        return std::tie(a.from_node, a.from_pin, a.to_node, a.to_pin) < std::tie(b.from_node, b.from_pin, b.to_node, b.to_pin);
    });
    links.erase(std::unique(links.begin(), links.end()), links.end());
    Value lv = Value::array();
    for (const auto& l : links) {
        Value o = Value::object();
        o.set("from", Value(json::Array{Value(l.from_node), Value(l.from_pin)}));
        o.set("to", Value(json::Array{Value(l.to_node), Value(l.to_pin)}));
        lv.push(std::move(o));
    }
    doc.set("links", std::move(lv));
    return doc;
}

Result<ScriptGraph> graph_from_json(const json::Value& doc) {
    if (!doc.is_object() || doc["format"].as_string_or("") != "gamut.graph")
        return make_error(ErrorCode::ParseError, "not a visual script graph (format must be \"gamut.graph\")");
    const auto version = doc["version"].as_int(0);
    if (version < 1 || version > ScriptGraph::kVersion)
        return make_error(ErrorCode::VersionMismatch, std::format("unsupported graph version {}", version));
    ScriptGraph g;
    const std::string domain = doc["domain"].as_string_or("script");
    if (domain == "material") g.domain = GraphDomain::Material;
    else if (domain == "procedural") g.domain = GraphDomain::Procedural;
    else if (domain == "particle") g.domain = GraphDomain::Particle;
    else if (domain == "sound") g.domain = GraphDomain::Sound;
    else if (domain != "script") return make_error(ErrorCode::ParseError, std::format("unknown graph domain '{}'", domain));
    constexpr std::size_t kMaxNodes = 20000;
    for (const Value& v : doc["variables"].is_array() ? doc["variables"].as_array() : json::Array{}) {
        GraphVariable var;
        var.name = v["name"].as_string_or("");
        if (!parse_pin_type(v["type"].as_string_or("number"), var.type)) var.type = PinType::Any;
        var.default_value = v["default"];
        var.exposed = v["exposed"].as_bool(true);
        g.variables.push_back(std::move(var));
    }
    const auto read_params = [](const Value& a, std::vector<GraphParam>& out) {
        if (!a.is_array()) return;
        for (const Value& v : a.as_array()) {
            GraphParam p;
            p.name = v["name"].as_string_or("");
            if (!parse_pin_type(v["type"].as_string_or("number"), p.type)) p.type = PinType::Any;
            p.default_value = v["default"];
            out.push_back(std::move(p));
        }
    };
    if (doc["functions"].is_array())
        for (const Value& v : doc["functions"].as_array()) {
            GraphFunction f;
            f.name = v["name"].as_string_or("");
            f.description = v["description"].as_string_or("");
            read_params(v["inputs"], f.inputs);
            read_params(v["outputs"], f.outputs);
            if (v["locals"].is_array())
                for (const Value& lv : v["locals"].as_array()) {
                    GraphVariable var;
                    var.name = lv["name"].as_string_or("");
                    if (!parse_pin_type(lv["type"].as_string_or("number"), var.type)) var.type = PinType::Any;
                    var.default_value = lv["default"];
                    var.exposed = false;
                    f.locals.push_back(std::move(var));
                }
            g.functions.push_back(std::move(f));
        }
    if (doc["comments"].is_array()) {
        if (doc["comments"].size() > kMaxNodes) return make_error(ErrorCode::LimitExceeded, "graph has too many comments");
        for (const Value& v : doc["comments"].as_array()) {
            GraphComment c;
            const auto id = v["id"].as_int(0);
            if (id <= 0 || id > 0xffffffffll) return make_error(ErrorCode::ParseError, "graph comment without a valid id");
            c.id = static_cast<std::uint32_t>(id);
            c.text = v["text"].as_string_or("");
            c.x = v["rect"][0].as_float();
            c.y = v["rect"][1].as_float();
            c.width = std::max(v["rect"][2].as_float(320.0f), 40.0f);
            c.height = std::max(v["rect"][3].as_float(200.0f), 40.0f);
            if (v["color"].is_array())
                for (std::size_t i = 0; i < 3; ++i) c.color[i] = std::clamp(v["color"][i].as_float(c.color[i]), 0.0f, 1.0f);
            g.comments.push_back(std::move(c));
        }
    }
    const Value& nodes = doc["nodes"];
    if (nodes.is_array()) {
        if (nodes.size() > kMaxNodes) return make_error(ErrorCode::LimitExceeded, "graph has too many nodes");
        for (const Value& v : nodes.as_array()) {
            GraphNode n;
            const auto id = v["id"].as_int(0);
            if (id <= 0 || id > 0xffffffffll) return make_error(ErrorCode::ParseError, "graph node without a valid id");
            n.id = static_cast<std::uint32_t>(id);
            n.type = v["type"].as_string_or("");
            n.x = v["position"][0].as_float();
            n.y = v["position"][1].as_float();
            if (v["inputs"].is_object()) n.inputs = v["inputs"];
            if (v["config"].is_object()) n.config = v["config"];
            n.comment = v["comment"].as_string_or("");
            n.breakpoint = v["breakpoint"].as_bool(false);
            g.nodes.push_back(std::move(n));
        }
    }
    const Value& links = doc["links"];
    // A node id outside 1..2^32-1 becomes 0 (no node), so validation reports the link; truncating it would
    // wire the link to whichever node has the low 32 bits (ADR-1426).
    const auto link_node = [](const Value& id) {
        const std::int64_t n = id.as_int(0);
        return n > 0 && n <= 0xffffffffll ? static_cast<std::uint32_t>(n) : 0u;
    };
    if (links.is_array())
        for (const Value& v : links.as_array()) {
            GraphLink l;
            l.from_node = link_node(v["from"][0]);
            l.from_pin = v["from"][1].as_string_or("");
            l.to_node = link_node(v["to"][0]);
            l.to_pin = v["to"][1].as_string_or("");
            g.links.push_back(std::move(l));
        }
    g.next_id = static_cast<std::uint32_t>(std::clamp<std::int64_t>(doc["next_id"].as_int(1), 1, 0xffffffffll));
    for (const auto& n : g.nodes) g.next_id = std::max(g.next_id, n.id + 1);
    for (const auto& c : g.comments) g.next_id = std::max(g.next_id, c.id + 1);
    return g;
}

Result<ScriptGraph> parse_graph(std::string_view text) {
    auto doc = json::parse(text);
    if (!doc) return std::move(doc).error();
    return graph_from_json(*doc);
}

std::string serialize_graph(const ScriptGraph& graph) { return json::stringify(graph_to_json(graph), true) + "\n"; }

// ---- compiler ----

bool CompiledGraph::ok() const noexcept {
    return std::none_of(diagnostics.begin(), diagnostics.end(),
                        [](const GraphDiagnostic& d) { return d.severity == GraphDiagnostic::Severity::Error; });
}

std::uint32_t CompiledGraph::node_at_line(std::uint32_t line) const noexcept {
    return line >= 1 && line <= line_nodes.size() ? line_nodes[line - 1] : 0;
}

std::uint32_t CompiledGraph::first_line_of(std::uint32_t node) const noexcept {
    if (node == 0) return 0;
    for (std::size_t i = 0; i < line_nodes.size(); ++i)
        if (line_nodes[i] == node) return static_cast<std::uint32_t>(i + 1);
    return 0;
}

std::vector<std::uint32_t> CompiledGraph::breakpoint_lines(const ScriptGraph& graph) const {
    std::vector<std::uint32_t> out;
    for (const auto& n : graph.nodes)
        if (n.breakpoint)
            if (const std::uint32_t line = first_line_of(n.id)) out.push_back(line);
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

bool pin_of_local(std::string_view local, std::uint32_t& node, std::string& pin) {
    // Generated locals are "n<id>_<pin>" (local_name in the compiler).
    if (local.size() < 4 || local[0] != 'n' || !std::isdigit(static_cast<unsigned char>(local[1]))) return false;
    std::size_t i = 1;
    std::uint64_t id = 0;
    while (i < local.size() && std::isdigit(static_cast<unsigned char>(local[i])) && id <= 0xffffffffull) id = id * 10 + static_cast<std::uint64_t>(local[i++] - '0');
    if (i >= local.size() - 1 || local[i] != '_' || id == 0 || id > 0xffffffffull) return false;
    node = static_cast<std::uint32_t>(id);
    pin = std::string(local.substr(i + 1));
    return true;
}

std::string CompiledGraph::error_text() const {
    std::string out;
    for (const auto& d : diagnostics) {
        if (d.severity != GraphDiagnostic::Severity::Error) continue;
        if (!out.empty()) out += "\n";
        out += d.node ? std::format("node {}{}: {}", d.node, d.pin.empty() ? "" : " pin " + d.pin, d.message) : d.message;
    }
    return out;
}

namespace {

class Compiler {
public:
    Compiler(const ScriptGraph& g, const GraphCompileOptions& o) : g_(g), opt_(o) {}

    CompiledGraph run() {
        if (g_.domain != GraphDomain::Script) {
            error(0, {}, g_.domain == GraphDomain::Material ? "this is a material graph: it compiles to a surface shader, not a script"
                                                             : "this is a procedural graph: it places points, it is not a script");
            return finish(false);
        }
        index();
        check_variables();
        check_links();
        if (has_errors()) return finish(false);
        emit_module();
        if (lines_ > kMaxLines) error(0, {}, "the generated script is too large (deeply duplicated branches?)");
        return finish(!has_errors());
    }

private:
    static constexpr std::size_t kMaxLines = 200000;
    struct Out {
        std::uint32_t node;
        std::string pin;
    };
    const ScriptGraph& g_;
    const GraphCompileOptions& opt_;
    std::vector<GraphDiagnostic> diags_;
    std::map<std::uint32_t, const GraphNode*> nodes_;
    std::map<std::uint32_t, const NodeDesc*> descs_;
    std::map<std::pair<std::uint32_t, std::string>, Out> data_in_;          // (node, input) -> source output
    std::map<std::pair<std::uint32_t, std::string>, Out> exec_out_; // (node, exec output) -> target node and exec input
    std::set<std::uint32_t> reached_any_;
    std::map<std::string, std::uint32_t> entry_of_; // function name -> its Function Entry node
    bool in_function_{false};                       // emitting a user function body
    const GraphFunction* current_function_{nullptr}; // the function whose body is being emitted
    // Per event function.
    std::set<std::uint32_t> reach_;
    std::vector<std::pair<std::uint32_t, std::string>> path_; // (node, exec input) being emitted
    std::set<std::pair<std::uint32_t, std::string>> on_path_;  // the same pairs, for O(log n) loop checks
    int loop_depth_{0};                                       // For Range / While loops around the current statement
    std::set<std::uint32_t> expr_stack_;
    std::string text_;
    std::vector<std::uint32_t> line_nodes_;
    std::size_t lines_{0};
    int indent_{0};

    void error(std::uint32_t node, std::string pin, std::string msg) {
        diags_.push_back({GraphDiagnostic::Severity::Error, node, std::move(pin), std::move(msg)});
    }
    void warn(std::uint32_t node, std::string msg) { diags_.push_back({GraphDiagnostic::Severity::Warning, node, {}, std::move(msg)}); }
    bool has_errors() const {
        return std::any_of(diags_.begin(), diags_.end(), [](const auto& d) { return d.severity == GraphDiagnostic::Severity::Error; });
    }

    CompiledGraph finish(bool ok) {
        CompiledGraph c;
        c.diagnostics = std::move(diags_);
        if (ok) {
            c.source = std::move(text_);
            c.line_nodes = std::move(line_nodes_);
        }
        return c;
    }

    void line(std::string_view s, std::uint32_t node = 0) {
        ++lines_;
        if (lines_ > kMaxLines) return;
        text_.append(static_cast<std::size_t>(indent_) * 4, ' ');
        text_ += s;
        text_ += '\n';
        line_nodes_.push_back(node);
    }

    void index() {
        for (const auto& n : g_.nodes) {
            if (n.id == 0) error(0, {}, "node with id 0");
            if (!nodes_.emplace(n.id, &n).second) error(n.id, {}, "duplicate node id");
            const NodeDesc* d = find_node_desc(n.type, GraphDomain::Script);
            if (!d) error(n.id, {}, std::format("unknown node type '{}'", n.type));
            else descs_[n.id] = d;
        }
        std::set<std::string> events;
        std::set<std::string> custom;
        std::set<std::string> entries;
        for (const auto& [id, d] : descs_) {
            const GraphNode& n = *nodes_[id];
            if (d->kind == NodeKind::Event && !events.insert(d->type).second)
                error(id, {}, std::format("'{}' appears more than once; join its paths with a Sequence", d->title));
            if (d->kind == NodeKind::GetVariable || d->kind == NodeKind::SetVariable) {
                const std::string name = n.config["variable"].as_string_or("");
                if (!g_.variable_or_local(name))
                    error(id, {}, name.empty() ? "no variable selected" : std::format("unknown variable '{}'", name));
            }
            if (d->kind == NodeKind::CustomEvent) {
                const std::string name = custom_event_name(*d, n);
                if (name.starts_with("vg.")) error(id, {}, "event names starting with 'vg.' are reserved for Delay nodes");
                else if (!custom.insert(name).second)
                    error(id, {}, name.empty() ? "only one On Event node may catch every event"
                                               : std::format("On Event '{}' appears more than once; join its paths with a Sequence", name));
            }
            if (d->kind == NodeKind::FunctionEntry || d->kind == NodeKind::FunctionCall || d->kind == NodeKind::FunctionReturn) {
                const std::string name = n.config["function"].as_string_or("");
                if (!g_.function(name)) {
                    error(id, {}, name.empty() ? "no function selected" : std::format("unknown function '{}'", name));
                    continue;
                }
                if (d->kind == NodeKind::FunctionEntry) {
                    if (!entries.insert(name).second) error(id, {}, std::format("function '{}' has more than one Function node", name));
                    else entry_of_[name] = id;
                }
            }
        }
        for (const auto& [id, d] : descs_)
            if (d->kind == NodeKind::FunctionCall) {
                const std::string name = nodes_[id]->config["function"].as_string_or("");
                if (g_.function(name) && !entries.contains(name))
                    error(id, {}, std::format("function '{}' has no Function node to start from", name));
            }
    }

    void check_variables() {
        std::set<std::string> seen;
        for (const auto& v : g_.variables) {
            if (!is_identifier(v.name))
                error(0, {}, std::format("variable name '{}' must start with a letter, use letters, digits and _ only, and not be a "
                                         "Luau keyword or a script callback name", v.name));
            if (!seen.insert(v.name).second) error(0, {}, std::format("variable '{}' is declared twice", v.name));
            if (v.type == PinType::Exec) error(0, {}, std::format("variable '{}' cannot have type exec", v.name));
        }
        std::set<std::string> fields;
        for (const auto& v : g_.variables) fields.insert(variable_field(v));
        std::set<std::string> fns;
        for (const auto& f : g_.functions) {
            if (!is_identifier(f.name))
                error(0, {}, std::format("function name '{}' must start with a letter, use letters, digits and _ only, and not be a "
                                         "Luau keyword or a script callback name", f.name));
            if (!fns.insert(f.name).second) error(0, {}, std::format("function '{}' is declared twice", f.name));
            if (fields.contains(f.name)) error(0, {}, std::format("function '{}' has the same name as a variable", f.name));
            for (const auto* params : {&f.inputs, &f.outputs}) {
                std::set<std::string> names;
                for (const auto& p : *params) {
                    // Pins become locals named n<id>_<pin>, so only the identifier shape matters, but they
                    // must not collide with the exec pins of Call Function.
                    const bool shape = !p.name.empty() && p.name.size() <= 64 && std::isalpha(static_cast<unsigned char>(p.name[0])) &&
                                       std::all_of(p.name.begin(), p.name.end(), [](char c) {
                                           return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
                                       });
                    if (!shape || p.name == "in" || p.name == "out")
                        error(0, {}, std::format("function '{}': '{}' is not a valid input or output name (letters, digits and _, not in/out)",
                                                 f.name, p.name));
                    if (!names.insert(p.name).second) error(0, {}, std::format("function '{}': '{}' is used twice", f.name, p.name));
                    if (p.type == PinType::Exec) error(0, {}, std::format("function '{}': '{}' cannot have type exec", f.name, p.name));
                }
            }
            if (f.inputs.size() > 32 || f.outputs.size() > 32) error(0, {}, std::format("function '{}' has more than 32 inputs or outputs", f.name));
            std::set<std::string> local_names;
            for (const auto& v : f.locals) {
                if (!is_identifier(v.name))
                    error(0, {}, std::format("function '{}': local variable name '{}' must start with a letter and use letters, digits and _ only",
                                             f.name, v.name));
                if (!local_names.insert(v.name).second) error(0, {}, std::format("function '{}': local variable '{}' is declared twice", f.name, v.name));
                if (v.type == PinType::Exec) error(0, {}, std::format("function '{}': local variable '{}' cannot have type exec", f.name, v.name));
            }
            if (f.locals.size() > 64) error(0, {}, std::format("function '{}' has more than 64 local variables", f.name));
        }
    }

    void check_links() {
        for (const auto& l : g_.links) {
            const auto a = nodes_.find(l.from_node), b = nodes_.find(l.to_node);
            if (a == nodes_.end() || b == nodes_.end()) {
                error(a == nodes_.end() ? 0 : l.from_node, {}, std::format("link to missing node {}", a == nodes_.end() ? l.from_node : l.to_node));
                continue;
            }
            if (!descs_.contains(l.from_node) || !descs_.contains(l.to_node)) continue; // already reported
            const auto outs = g_.output_pins(*a->second);
            const auto ins = g_.input_pins(*b->second);
            const PinDesc* o = find_pin(outs, l.from_pin);
            const PinDesc* i = find_pin(ins, l.to_pin);
            if (!o) {
                error(l.from_node, l.from_pin, "link from a pin this node does not have");
                continue;
            }
            if (!i) {
                error(l.to_node, l.to_pin, "link into a pin this node does not have");
                continue;
            }
            if (!pin_types_compatible(o->type, i->type)) {
                error(l.to_node, l.to_pin,
                      std::format("cannot connect {} output '{}' to {} input", pin_type_name(o->type), l.from_pin, pin_type_name(i->type)));
                continue;
            }
            if (o->type == PinType::Exec) {
                if (!exec_out_.emplace(std::pair{l.from_node, l.from_pin}, Out{l.to_node, l.to_pin}).second)
                    error(l.from_node, l.from_pin, "an exec output can only connect to one node (use a Sequence)");
            } else if (!data_in_.emplace(std::pair{l.to_node, l.to_pin}, Out{l.from_node, l.from_pin}).second) {
                error(l.to_node, l.to_pin, "a data input can only have one link");
            }
        }
    }

    std::string local_name(std::uint32_t node, std::string_view pin_name) const { return std::format("n{}_{}", node, pin_name); }

    std::string field(const GraphNode& n) {
        const std::string name = n.config["variable"].as_string_or("");
        if (current_function_ && current_function_->local(name)) return "l_" + name; // a Luau local of this call
        const GraphVariable* v = g_.variable(name);
        if (!v) {
            for (const auto& f : g_.functions)
                if (f.local(name)) {
                    error(n.id, {}, std::format("'{}' is a local variable of function '{}' and can only be used inside it", name, f.name));
                    break;
                }
            return "self._missing";
        }
        return "self." + variable_field(*v);
    }

    // Expression for input `pin` of node `id`.
    std::string input_expr(std::uint32_t id, const PinDesc& p) {
        if (auto it = data_in_.find({id, p.name}); it != data_in_.end()) return output_expr(it->second.node, it->second.pin, id);
        const GraphNode& n = *nodes_.at(id);
        const Value* lit = n.inputs.find(p.name);
        return literal(p.type, lit ? *lit : p.default_value);
    }

    std::string output_expr(std::uint32_t id, const std::string& pin_name, std::uint32_t user) {
        const NodeDesc& d = *descs_.at(id);
        const GraphNode& n = *nodes_.at(id);
        switch (d.kind) {
        case NodeKind::Pure: {
            if (expr_stack_.contains(id)) {
                error(id, pin_name, "data loop: this value depends on itself");
                return "nil";
            }
            expr_stack_.insert(id);
            if (n.type == "math.expression") {
                const MathExpression m = parse_math_expression(math_expression_text(n));
                if (!m.ok()) error(id, {}, "Math Expression: " + m.error);
                std::string out = m.ok() ? expand(id, m.code) : "0";
                expr_stack_.erase(id);
                return out;
            }
            std::size_t idx = 0;
            while (idx < d.outputs.size() && d.outputs[idx].name != pin_name) ++idx;
            std::string out = idx < d.output_code.size() ? expand(id, d.output_code[idx]) : "nil";
            expr_stack_.erase(id);
            return out;
        }
        case NodeKind::GetVariable:
        case NodeKind::SetVariable: return field(n);
        case NodeKind::FlipFlop: return std::format("(self._vg_flip_{} == true)", id);
        case NodeKind::Gate: {
            const auto ins = g_.input_pins(n);
            return std::format("(self._vg_gate_{0} == true or (self._vg_gate_{0} == nil and not {1}))", id, input_expr(id, ins[4]));
        }
        case NodeKind::Event:
        case NodeKind::CustomEvent:
        case NodeKind::FunctionEntry:
        case NodeKind::FunctionCall:
        case NodeKind::Statement:
        case NodeKind::ForRange:
            if (!reach_.contains(id)) {
                error(user, {}, std::format("uses '{}' from node {}, which does not run in the same event", pin_name, id));
                return "nil";
            }
            return local_name(id, pin_name);
        default: return "nil";
        }
    }

    // Expands `{pin}`, `{=pin}` and `{self}` in a template.
    std::string expand(std::uint32_t id, std::string_view tmpl) {
        const GraphNode& n = *nodes_.at(id);
        const auto ins = g_.input_pins(n);
        std::string out;
        for (std::size_t i = 0; i < tmpl.size(); ++i) {
            if (tmpl[i] == '{') {
                std::size_t j = i + 1;
                const bool is_out = j < tmpl.size() && tmpl[j] == '=';
                if (is_out) ++j;
                std::size_t k = j;
                while (k < tmpl.size() && (std::isalnum(static_cast<unsigned char>(tmpl[k])) || tmpl[k] == '_')) ++k;
                if (k < tmpl.size() && tmpl[k] == '}' && k > j) {
                    const std::string_view name = tmpl.substr(j, k - j);
                    if (is_out) out += local_name(id, name);
                    else if (name == "self") out += "self";
                    else if (const PinDesc* p = find_pin(ins, name)) out += input_expr(id, *p);
                    else out += "nil";
                    i = k;
                    continue;
                }
            }
            out += tmpl[i];
        }
        return out;
    }

    // Nodes that run in the same Luau function as `id`. A Delay's completed path runs later from
    // on_event, so it is not followed.
    // Iterative (an explicit stack) so long chains cannot overflow the call stack (ADR-0483).
    void collect_reach(std::uint32_t start, std::set<std::uint32_t>& out) {
        std::vector<std::uint32_t> stack{start};
        while (!stack.empty()) {
            const std::uint32_t id = stack.back();
            stack.pop_back();
            if (!out.insert(id).second) continue;
            const bool delay = descs_.at(id)->kind == NodeKind::Delay;
            // exec_out_ is ordered by (node, pin): this node's outputs are one contiguous range.
            for (auto it = exec_out_.lower_bound({id, std::string()}); it != exec_out_.end() && it->first.first == id; ++it)
                if (!(delay && it->first.second == "completed")) stack.push_back(it->second.node);
        }
    }

    // Declares the locals of every statement output in the current function and emits the exec
    // chain leaving `entry` through `exec_pin`.
    void emit_body(std::uint32_t entry, const char* exec_pin) {
        reach_.clear();
        reach_.insert(entry);
        if (auto it = exec_out_.find({entry, exec_pin}); it != exec_out_.end()) collect_reach(it->second.node, reach_);
        std::vector<std::string> locals;
        for (std::uint32_t r : reach_) {
            const NodeDesc* d = descs_.at(r);
            if (d->kind != NodeKind::Statement && d->kind != NodeKind::FunctionCall) continue;
            for (const auto& p : g_.output_pins(*nodes_.at(r)))
                if (p.type != PinType::Exec) locals.push_back(local_name(r, p.name));
        }
        if (locals.size() > 150) error(entry, {}, "too many node outputs in one event (limit 150)");
        for (std::size_t i = 0; i < locals.size(); i += 8) {
            std::string decl = "local ";
            for (std::size_t j = i; j < std::min(locals.size(), i + 8); ++j) decl += (j > i ? ", " : "") + locals[j];
            line(decl, entry);
        }
        reached_any_.insert(entry);
        path_.clear();
        on_path_.clear();
        loop_depth_ = 0;
        follow(entry, exec_pin);
    }

    std::string join_inputs(std::uint32_t id, std::size_t first) {
        const auto ins = g_.input_pins(*nodes_.at(id));
        std::string out;
        for (std::size_t i = first; i < ins.size(); ++i) out += (out.empty() ? "" : ", ") + input_expr(id, ins[i]);
        return out;
    }

    void follow(std::uint32_t id, const char* exec_pin) {
        if (auto it = exec_out_.find({id, exec_pin}); it != exec_out_.end()) emit_exec(it->second.node, it->second.pin);
    }

    // Emits `body` one level deeper inside a loop (Break needs to know it is in one).
    template <class F> void in_loop(F&& body) {
        ++loop_depth_;
        ++indent_;
        body();
        --indent_;
        --loop_depth_;
    }

    void trace(std::uint32_t id) {
        if (opt_.trace) line(std::format("__vg_trace({})", id), id);
    }

    // Emits the exec chain starting at `start`. A follow() that is the last thing a node emits
    // (straight-line statements, a loop's `completed`) continues this loop instead of recursing,
    // so a chain of thousands of statements uses constant stack: the recursive form overflowed
    // MSVC Debug's 1 MB stack at 1000 statements (ADR-0483). Nested bodies still recurse, one
    // level per nesting depth.
    void emit_exec(std::uint32_t start, const std::string& start_pin = "in") {
        const std::size_t base = path_.size();
        std::uint32_t id = start;
        std::string in_pin = start_pin;
        // Moves to the node connected to `id`'s `pin` and returns true, or returns false when the
        // pin is unconnected.
        const auto tail = [&](const char* pin) {
            auto it = exec_out_.find({id, pin});
            if (it == exec_out_.end()) return false;
            id = it->second.node;
            in_pin = it->second.pin;
            return true;
        };
        for (bool next = true; next;) {
            if (lines_ > kMaxLines) break;
            // A node may be reached again through a different exec input (a Gate's exit closing the
            // same gate), but never through the same one.
            if (on_path_.contains({id, in_pin})) {
                error(id, {}, "exec loop: this node runs itself again (use For Range or While for repetition)");
                break;
            }
            next = emit_node(id, in_pin, tail);
        }
        while (path_.size() > base) {
            on_path_.erase(path_.back());
            path_.pop_back();
        }
    }

    // Emits one node; returns the result of `tail(pin)` when the node ends by continuing into its
    // `pin` output, false otherwise. The node stays on path_ until the whole chain is done.
    template <class Tail> bool emit_node(std::uint32_t id, const std::string& in_pin, Tail&& tail) {
        const NodeDesc& d = *descs_.at(id);
        const GraphNode& n = *nodes_.at(id);
        reached_any_.insert(id);
        path_.emplace_back(id, in_pin);
        on_path_.emplace(id, in_pin);
        switch (d.kind) {
        case NodeKind::Statement:
            trace(id);
            line(expand(id, d.code), id);
            return tail("out");
        case NodeKind::SetVariable: {
            trace(id);
            const auto ins = g_.input_pins(n);
            line(field(n) + " = " + input_expr(id, ins[1]), id);
            return tail("out");
        }
        case NodeKind::Branch: {
            trace(id);
            const auto ins = g_.input_pins(n);
            line("if " + input_expr(id, ins[1]) + " then", id);
            ++indent_;
            follow(id, "true");
            --indent_;
            if (exec_out_.contains({id, "false"})) {
                line("else", id);
                ++indent_;
                follow(id, "false");
                --indent_;
            }
            line("end", id);
            break;
        }
        case NodeKind::Sequence:
            trace(id);
            for (const auto& p : g_.output_pins(n)) {
                if (!exec_out_.contains({id, p.name})) continue;
                line("do", id);
                ++indent_;
                follow(id, p.name.c_str());
                --indent_;
                line("end", id);
            }
            break;
        case NodeKind::ForRange: {
            trace(id);
            const auto ins = g_.input_pins(n);
            // A step of 1 that nobody set keeps the two-argument form (older graphs compile unchanged).
            const Value* step_lit = n.inputs.find("step");
            const bool default_step = ins.size() < 4 || (!data_in_.contains({id, "step"}) && (!step_lit || step_lit->as_number() == 1.0));
            const std::string step = default_step ? std::string() : ", " + input_expr(id, ins[3]);
            line(std::format("for {} = {}, {}{} do", local_name(id, "index"), input_expr(id, ins[1]), input_expr(id, ins[2]), step), id);
            in_loop([&] { follow(id, "body"); });
            line("end", id);
            return tail("completed");
        }
        case NodeKind::Switch: {
            trace(id);
            const auto ins = g_.input_pins(n);
            const bool text = n.type == "flow.switch_string";
            const Value& cases = n.config["cases"];
            const std::string sel = local_name(id, "sel");
            line("do", id);
            ++indent_;
            line(std::format("local {} = {}", sel, input_expr(id, ins[1])), id);
            std::set<std::string> seen;
            bool first = true;
            for (std::size_t i = 0; cases.is_array() && i < cases.size() && i < kMaxSwitchCases; ++i) {
                const Value& c = cases[i];
                if (text ? !c.is_string() : !c.is_number()) {
                    error(id, {}, std::format("case {} must be {}", i + 1, text ? "text" : "a number"));
                    continue;
                }
                const std::string lit = text ? string_literal(c.as_string()) : number_literal(c.as_number());
                if (!seen.insert(lit).second) {
                    error(id, {}, std::format("case {} repeats {}", i + 1, lit));
                    continue;
                }
                line(std::format("{} {} == {} then", first ? "if" : "elseif", sel, lit), id);
                first = false;
                ++indent_;
                follow(id, std::format("case_{}", i).c_str());
                --indent_;
            }
            if (first) {
                follow(id, "default");
            } else {
                if (exec_out_.contains({id, "default"})) {
                    line("else", id);
                    ++indent_;
                    follow(id, "default");
                    --indent_;
                }
                line("end", id);
            }
            --indent_;
            line("end", id);
            break;
        }
        case NodeKind::Gate: {
            trace(id);
            const auto ins = g_.input_pins(n);
            const std::string state = std::format("self._vg_gate_{}", id);
            const auto init = [&] { line(std::format("if {0} == nil then {0} = not {1} end", state, input_expr(id, ins[4])), id); };
            if (in_pin == "open") line(state + " = true", id);
            else if (in_pin == "close") line(state + " = false", id);
            else if (in_pin == "toggle") {
                init();
                line(std::format("{0} = not {0}", state), id);
            } else {
                init();
                line(std::format("if {} then", state), id);
                ++indent_;
                follow(id, "exit");
                --indent_;
                line("end", id);
            }
            break;
        }
        case NodeKind::Cooldown: {
            trace(id);
            const auto ins = g_.input_pins(n);
            const std::string now = local_name(id, "now"), state = std::format("self._vg_cool_{}", id);
            line("do", id);
            ++indent_;
            line(std::format("local {} = time.now()", now), id);
            line(std::format("if {1} == nil or {0} - {1} >= {2} then", now, state, input_expr(id, ins[1])), id);
            ++indent_;
            line(std::format("{} = {}", state, now), id);
            follow(id, "out");
            --indent_;
            if (exec_out_.contains({id, "blocked"})) {
                line("else", id);
                ++indent_;
                follow(id, "blocked");
                --indent_;
            }
            line("end", id);
            --indent_;
            line("end", id);
            break;
        }
        case NodeKind::Break:
            if (loop_depth_ == 0) {
                error(id, {}, "Break only works inside the body of a For Range or While loop");
                break;
            }
            trace(id);
            line("do break end", id);
            break;
        case NodeKind::Reroute: return tail("out");
        case NodeKind::FunctionCall: {
            trace(id);
            const std::string name = n.config["function"].as_string_or("");
            std::string lhs;
            for (const auto& p : g_.output_pins(n))
                if (p.type != PinType::Exec) lhs += (lhs.empty() ? "" : ", ") + local_name(id, p.name);
            line((lhs.empty() ? std::string() : lhs + " = ") + std::format("self:{}({})", name, join_inputs(id, 1)), id);
            return tail("out");
        }
        case NodeKind::FunctionReturn: {
            if (!in_function_) {
                error(id, {}, "Return can only be used inside a function");
                break;
            }
            trace(id);
            const std::string values = join_inputs(id, 1);
            line(values.empty() ? std::string("do return end") : "do return " + values + " end", id);
            break;
        }
        case NodeKind::Delay: {
            trace(id);
            const auto ins = g_.input_pins(n);
            line(std::format("self.entity:start_timer(\"vg.delay.{}\", {}, false)", id, input_expr(id, ins[1])), id);
            delays_.insert(id);
            return tail("out");
        }
        case NodeKind::While: {
            trace(id);
            const auto ins = g_.input_pins(n);
            line("while " + input_expr(id, ins[1]) + " do", id);
            in_loop([&] { follow(id, "body"); });
            line("end", id);
            return tail("completed");
        }
        case NodeKind::FlipFlop:
            trace(id);
            line(std::format("self._vg_flip_{0} = not self._vg_flip_{0}", id), id);
            line(std::format("if self._vg_flip_{} then", id), id);
            ++indent_;
            follow(id, "a");
            --indent_;
            if (exec_out_.contains({id, "b"})) {
                line("else", id);
                ++indent_;
                follow(id, "b");
                --indent_;
            }
            line("end", id);
            break;
        case NodeKind::DoOnce:
            trace(id);
            line(std::format("if not self._vg_once_{} then", id), id);
            ++indent_;
            line(std::format("self._vg_once_{} = true", id), id);
            follow(id, "out");
            --indent_;
            line("end", id);
            break;
        default: error(id, {}, std::format("'{}' cannot be used in an exec chain", d.title)); break;
        }
        return false;
    }

    std::set<std::uint32_t> delays_; // Delay nodes emitted so far (their completed paths go to on_event)

    // One on_event method for On Event nodes and the completed paths of Delays (their timers).
    void emit_on_event() {
        std::vector<std::uint32_t> handlers;
        for (const auto& [id, d] : descs_)
            if (d->kind == NodeKind::CustomEvent) handlers.push_back(id);
        // Completed paths can reach further Delays; keep going until every one has its handler.
        std::set<std::uint32_t> done;
        std::vector<std::uint32_t> pending_delays;
        auto take_delays = [&] {
            for (std::uint32_t d : delays_)
                if (done.insert(d).second && exec_out_.contains({d, "completed"})) pending_delays.push_back(d);
        };
        take_delays();
        if (handlers.empty() && pending_delays.empty()) return;
        line("function M:on_event(__vg_name, __vg_payload, __vg_sender)");
        ++indent_;
        for (std::uint32_t id : handlers) {
            const std::string name = custom_event_name(*descs_.at(id), *nodes_.at(id));
            line(name.empty() ? std::string("do") : "if __vg_name == " + string_literal(name) + " then", id);
            ++indent_;
            trace(id);
            line(std::format("local {}, {}, {} = __vg_name, __vg_payload, __vg_sender", local_name(id, "name"), local_name(id, "payload"),
                             local_name(id, "sender")),
                 id);
            const NodeDesc& ed = *descs_.at(id);
            for (std::size_t f = 4; f < ed.outputs.size(); ++f)
                line(std::format("local {} = type(__vg_payload) == \"table\" and __vg_payload[{}] or nil", local_name(id, ed.outputs[f].name),
                                 string_literal(ed.outputs[f].name)),
                     id);
            emit_body(id, "out");
            --indent_;
            line("end", id);
            take_delays();
        }
        for (std::size_t i = 0; i < pending_delays.size(); ++i) {
            const std::uint32_t id = pending_delays[i];
            line(std::format("if __vg_name == \"vg.delay.{}\" then", id), id);
            ++indent_;
            emit_body(id, "completed");
            --indent_;
            line("end", id);
            take_delays();
        }
        --indent_;
        line("end");
    }

    void emit_module() {
        line(std::format("-- Generated from {} by Gamut visual scripting. Edit the graph, not this file.",
                         opt_.source_name.empty() ? std::string("a graph") : opt_.source_name));
        // Hosts that debug graphs provide __vg_trace_for(graph) returning the per-graph recorder.
        if (opt_.trace)
            line(std::format("local __vg_trace = __vg_trace_for and __vg_trace_for({}) or function(_node) end",
                             string_literal(opt_.source_name)));
        line("local M = {}");
        for (const auto& v : g_.variables)
            line(std::format("M.{} = {}", variable_field(v), v.type == PinType::Entity ? std::string("nil") : literal(v.type, v.default_value)));
        // Events in library order: stable output regardless of node ids.
        for (const NodeDesc& ev : library()) {
            if (ev.kind != NodeKind::Event) continue;
            std::uint32_t id = 0;
            for (const auto& [nid, d] : descs_)
                if (d == &ev) id = nid;
            if (id == 0) continue;
            std::string params;
            for (std::size_t i = 1; i < ev.outputs.size(); ++i) params += (params.empty() ? "" : ", ") + local_name(id, ev.outputs[i].name);
            line(std::format("function M:{}({})", ev.method, params), id);
            ++indent_;
            trace(id);
            emit_body(id, "out");
            --indent_;
            line("end", id);
        }
        // User functions in declaration order.
        in_function_ = true;
        for (const auto& f : g_.functions) {
            const auto it = entry_of_.find(f.name);
            if (it == entry_of_.end()) continue;
            const std::uint32_t id = it->second;
            std::string params;
            for (const auto& p : f.inputs) params += (params.empty() ? "" : ", ") + local_name(id, p.name);
            line(std::format("function M:{}({})", f.name, params), id);
            ++indent_;
            for (const auto& v : f.locals) line(std::format("local l_{} = {}", v.name, literal(v.type, v.default_value)), id);
            current_function_ = &f;
            trace(id);
            emit_body(id, "out");
            current_function_ = nullptr;
            --indent_;
            line("end", id);
        }
        in_function_ = false;
        emit_on_event();
        line("return M");
        for (const auto& [id, d] : descs_)
            if (d->kind != NodeKind::Pure && d->kind != NodeKind::GetVariable && d->kind != NodeKind::Event &&
                d->kind != NodeKind::CustomEvent && d->kind != NodeKind::FunctionEntry && !reached_any_.contains(id))
                warn(id, std::format("'{}' is not connected to an event and never runs", d->title));
    }
};

} // namespace

CompiledGraph compile_graph(const ScriptGraph& graph, const GraphCompileOptions& options) {
    return Compiler(graph, options).run();
}

std::vector<GraphDiagnostic> validate_graph(const ScriptGraph& graph) {
    if (graph.domain == GraphDomain::Material) return validate_material_graph(graph);
    if (graph.domain == GraphDomain::Procedural) return validate_procedural_graph(graph);
    if (graph.domain == GraphDomain::Particle) return validate_particle_graph(graph);
    if (graph.domain == GraphDomain::Sound) return validate_sound_graph(graph);
    return compile_graph(graph).diagnostics;
}

std::string annotate_graph_error(std::string_view message, const CompiledGraph& compiled, const ScriptGraph& graph) {
    // Luau locations look like "scripts/a.vgraph:12: message"; find the first ":<digits>:".
    for (std::size_t i = 0; i + 1 < message.size(); ++i) {
        if (message[i] != ':' || !std::isdigit(static_cast<unsigned char>(message[i + 1]))) continue;
        std::size_t j = i + 1;
        std::uint32_t line = 0;
        while (j < message.size() && std::isdigit(static_cast<unsigned char>(message[j])) && line < 10000000)
            line = line * 10 + static_cast<std::uint32_t>(message[j++] - '0');
        if (j >= message.size() || message[j] != ':') continue;
        const std::uint32_t node = compiled.node_at_line(line);
        if (node == 0) return std::string(message);
        const GraphNode* n = graph.node(node);
        const NodeDesc* d = n ? find_node_desc(n->type) : nullptr;
        return std::format("{} [node {}{}]", message, node, d ? " " + d->title : std::string());
    }
    return std::string(message);
}

} // namespace gamut::graph
