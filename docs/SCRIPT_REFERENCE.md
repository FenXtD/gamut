# Luau script reference

Every function a Luau script can call, with arguments and results. A lint check fails the build if
this page and the engine disagree, so it is about as up to date as documentation gets.

Every global, library function, `Entity` and `Bridge` member and engine callback that Gamut adds to Luau, with its arguments and results. This page covers script API **1.19** (`gamut script-api` prints the API of your build, version included). Versioning rules, autocomplete in VS Code and the frozen snapshots are in [Script API versioning](SCRIPT_API.md); worked examples are in the [User guide](USER_GUIDE.md#scripting).

`tools/lint/check_docs.py` (CTest `gamut_docs_lint`) fails when a symbol of the newest snapshot in `engine/script/api/` is missing here or when this page names one that does not exist, so the list stays complete. Argument and result details come from the bindings in `engine/script/src/`; they are not machine-checked, so report anything that disagrees with the engine.

Notation: `name?` is optional, `= value` is the default, `T?` means "T or nil", and `a | b` lists alternatives. A result written `ok, error` is `true` on success or `nil` (sometimes `false`) plus a message. Vectors are Luau `vector` values (`vector.create(x, y, z)`); rotations are Euler angles in degrees. 2D calls read the x and y of a vector.

Contents: [Script modules and callbacks](#script-modules-and-callbacks) · [Entity](#entity) · [scene](#scene) · [input](#input) · [time](#time) · [log](#log) · [events](#events) · [game](#game) · [physics](#physics) · [audio](#audio) · [graphics](#graphics) · [ui](#ui) · [loc](#loc) · [dialogue](#dialogue) · [nav](#nav) · [ai](#ai) · [terrain](#terrain) · [water](#water) · [world](#world) · [traffic](#traffic) · [sequencer](#sequencer) · [net](#net) · [save](#save) · [data](#data) · [cvar](#cvar) · [json](#json) · [plugins](#plugins) · [bridge](#bridge)

## Script modules and callbacks

A script is a `.luau` file in `assets/` that returns a table. Each entity with a Script component naming the file gets its own instance whose metatable is the module, so module fields are defaults that the component's properties override per entity. `self.entity` is the entity. The engine calls these functions when the module defines them (all are optional):

- `M:start()`: once, before the instance's first update.
- `M:update(dt)`: every frame; `dt` is seconds since the last frame.
- `M:fixed_update(dt)`: at the simulation's fixed rate (`time.fixed_delta`).
- `M:reload()`: after hot reload replaced the module; the instance table and its fields are kept.
- `M:on_collision_enter(other, info)`: a physics contact began; `info.point` and `info.normal` (pointing from self to other). Dispatched after update, once per event of the frame's fixed steps.
- `M:on_collision_exit(other)`: the contact ended.
- `M:on_trigger_enter(other)`: `other` entered this trigger collider (or this entity entered a trigger).
- `M:on_trigger_exit(other)`: it left.
- `M:on_interact(by)`: the player `by` (nil when a script used it without one) used this entity's Interactable; `on_event("interacted", {by, by_name, uses}, by)` arrives just before.
- `M:on_event(name, payload, sender)`: an event from `events.emit` or a Behaviour (`collected`, `died`, `game_won`, ... listed in the [User guide](USER_GUIDE.md#make-a-game-without-code)); `sender` is nil when the sender is gone. Events emitted inside a handler arrive next frame.
- `M:on_click(button, action)`: a `UiButton` on this entity or a descendant was clicked; `action` is the button's action string.
- `M:on_value_changed(widget, action, value)`: a slider (number), toggle (boolean) or text field (string) on this entity or a descendant changed.
- `M:on_submit(widget, action, text)`: Enter was pressed in a `UiTextInput`.
- `M:on_link_clicked(text, link)`: a `<link=id>` span of a rich `UiText` on this entity or a descendant was clicked; `link` is the id (API 1.10).
- `M:on_paused_update(real_dt)`: called every frame while the game is paused (`game.set_paused(true)` or a Game Rules pause), with the real, unscaled delta; `update` is not called then. UI events (`on_click`, `on_value_changed`, ...) are still delivered, so a pause-menu script can apply options and call `game.set_paused(false)` (API 1.17).
- `M:on_net_message(name, value, sender)`: a `net.send` message arrived; `sender` is the client id (0 for the server).
- `M:on_sequence_event(name, payload, player)`: an event key of a playing sequence; `payload` is a string and `player` the SequencePlayer entity.
- `M:on_task_abort(action)`: a behaviour tree interrupted the Luau action leaf `action`. Action leaves themselves call `self:<action>(dt, first)`, which returns `"running"`, `"success"` or `"failure"`.
- `M:on_cell_loaded(name, id)`: a streamed world cell finished loading ([world](#world)).
- `M:on_cell_unloaded(name, id)`: a cell was unloaded.
- `M:save_state()`: return a table to store with `save.checkpoint`; entities inside it are stored by id.
- `M:load_state(state)`: called right after `start` when `save.restore` reloaded the scene, with what `save_state` returned.

Globals:

- `require(path) -> value`: loads another module from `assets/` (for example `require("scripts/util")`) and returns what it returns; modules are cached per VM and hot reloaded with their dependants.

The standard Luau libraries (`math`, `string`, `table`, `vector`, `buffer`, `coroutine`, `bit32`, `utf8`, `os`, `debug`) are opened as Luau provides them and then sandboxed (`luaL_sandbox`), so built-in tables are read-only; Luau has no `io` or `package`. Each `start`/`update` call has a time budget (0.25 s by default) and the VM a heap limit (256 MiB by default); a script that errors is disabled until it is reloaded.

## Entity

Entities are userdata values. `entity.valid` is false once the entity is destroyed; calling a method on a destroyed entity raises an error.

### Members

- `entity.valid`: read-only; whether the entity still exists.
- `entity.id`: read-only; the stable UUID string saved in the scene (`scene.find_id(id)` finds it again).
- `entity.name`: read/write; the Name component.
- `entity.parent`: read-only; the parent entity, or nil. Change it with `set_parent`.
- `entity.position`: read/write; local position.
- `entity.rotation`: read/write; local rotation as Euler degrees.
- `entity.scale`: read/write; local scale.
- `entity.forward`: read-only; local -Z axis in the parent's space.
- `entity.right`: read-only; local +X axis.
- `entity.up`: read-only; local +Y axis.
- `entity.world_position`: read-only; position in world space.
- `entity.world_forward`: read-only; forward axis in world space.
- `entity.world_right`: read-only; right axis in world space.
- `entity.world_up`: read-only; up axis in world space.
- `entity.velocity`: read/write; linear velocity of the entity's physics body (zero without one).
- `entity.angular_velocity`: read/write; angular velocity of the physics body.
- `entity.grounded`: read-only; a character controller is standing on ground.

### Components and hierarchy

- `entity:get(component) -> table?`: the component's fields as a table (the same JSON the scene file holds), or nil when the entity does not have it. `component` is the type name, for example `"Light"`.
- `entity:set(component, fields)`: adds the component when missing and sets the listed fields; other fields keep their values. Errors on invalid values.
- `entity:has(component) -> boolean`
- `entity:remove(component)`: removes a component (Transform cannot be removed).
- `entity:destroy()`: destroys the entity and its children.
- `entity:children() -> {Entity}`: direct children in order.
- `entity:find_child(name) -> Entity?`: a direct child by name.
- `entity:find_descendant(name) -> Entity?`: the first node with that name anywhere below.
- `entity:set_parent(parent?, keep_world = false) -> boolean`: reparents (nil makes it a root); `keep_world` keeps the world transform.
- `entity:attach(item, socket, keep_world = false) -> Entity?`: parents `item` under a socket node such as `"Socket.Hand.R"`; returns the socket, or nil when there is none.
- `entity:make_ik_rig(options?) -> table`: builds the one-step humanoid IK rig on a character: two-bone constraints for hands and feet with targets and poles, a look-at for the head, full-body IK on the hips. Options `hands`, `feet`, `head`, `poles`, `full_body` (booleans, default true) and `weight` (0..1). Targets live under the character's `IK Rig` child as `IK Target <bone>`, `IK Pole <bone>` and `IK Look <bone>`; move them to pose the character. Returns `constraints`, `targets`, `skipped` (joints that already had a constraint) and `full_body`.
- `entity:remove_ik_rig() -> integer`: removes the rig `make_ik_rig` (or Studio) built; returns the constraints removed.
- `entity:translate(offset)`: adds `offset` to the local position.
- `entity:rotate(axis, degrees)`: rotates about a local axis.
- `entity:look_at(point)`: turns the entity's forward axis towards a point (yaw and pitch).

### Tags, timers and attributes

- `entity:has_tag(tag) -> boolean`
- `entity:add_tag(tag) -> boolean`: tags are letters, digits, `_`, `-` and dots; false when already present.
- `entity:remove_tag(tag) -> boolean`
- `entity:tags() -> {string}`
- `entity:start_timer(name, seconds, repeat = false)`: starts or restarts a named timer on the entity's Timers.
- `entity:stop_timer(name) -> boolean`
- `entity:pause_timer(name, paused = true) -> boolean`
- `entity:timer_left(name) -> number?`: seconds remaining, or nil when there is no such timer.
- `entity:attribute(name) -> number?`: current value of an attribute (base plus active effects).
- `entity:attribute_base(name) -> number?`: base value without effects.
- `entity:set_attribute(name, value)`: sets the base value (adding the attribute when missing).
- `entity:modify_attribute(name, delta) -> number?`: adds `delta` to the base value and returns the new value.
- `entity:apply_effect{name, attribute, op = "add" | "multiply" | "override", magnitude, duration, period, tag, stacking = "refresh" | "stack" | "independent", max_stacks} (source?) -> id`: applies a gameplay effect; 0 for instant effects.
- `entity:remove_effect(id | name) -> number`: effects removed.
- `entity:effect(name) -> {remaining, stacks, attribute, tag}?`
- `entity:activate_ability{name, cooldown, cost = {attribute = amount}, requires = "tags", blocked_by = "tags"} -> ok, reason`: `reason` is `"activated"`, `"cooldown"`, `"blocked"`, `"missing_tags"` or `"cannot_afford"`.
- `entity:ability_cooldown(name) -> number`: seconds until the ability can be used again (0 when ready).

### Health, inventory and conversations

- `entity:hurt(amount, source?) -> boolean`: damages the entity's Health; true when the hit landed (not invulnerable or dead).
- `entity:heal(amount, source?) -> boolean`: heals up to the maximum; true when the entity has Health and is alive.
- `entity:add_item(item, count, stack_size?) -> number`: items added to the Inventory.
- `entity:remove_item(item, count) -> number`: items removed.
- `entity:item_count(item) -> number`
- `entity:items() -> {{item, count}}`: in slot order.
- `entity:give_item(other, item, count) -> number`: moves items to another entity's Inventory and returns how many moved.
- `entity:talk(section?) -> boolean`: starts the entity's Conversation on the next update; false without one or when already talking.
- `entity:is_talking() -> boolean`
- `entity:set_look(yaw_deg, pitch_deg?)`: turns a FirstPersonMovement player's view: the body faces `yaw_deg` about +Y and the camera pitches to `pitch_deg` (clamped to `min_pitch`..`max_pitch`; kept when omitted) in the same frame. Mouse and gamepad look continue from there, and velocity and crouching are unchanged. Setting `entity.rotation` on such a player is undone on the next frame; use this instead. Errors without the component.
- `entity:look() -> yaw_deg, pitch_deg`: the FirstPersonMovement view angles.
- `entity:interact(by?) -> boolean`: uses the entity's Interactable now, in reach or not: counts the use, starts its cooldown, plays its sound and sends `interacted` (and `interacted_with` to `by`); false without one, or when disabled, used up (`once`) or cooling down.
- `entity:interact_focus() -> Entity?`: on a player, the Interactable it would use now.
- `entity:interactable_state() -> {enabled, focused, uses, hold, cooldown}?`: `hold` is 0..1 of `hold_time`, `cooldown` the seconds left; nil without an Interactable. Switch one on and off with `entity:set("Interactable", { enabled = false })`.

### Characters and physics

- `entity:move_character(velocity)`: desired walking velocity of a character controller (kept until changed).
- `entity:jump(speed) -> boolean`: false when not grounded.
- `entity:drop_through(seconds = 0.25) -> boolean`: a 2D character falls through the one-way platform it stands on.
- `entity:character_state() -> {valid, grounded, on_steep_slope, ground_normal, velocity, ground}`
- `entity:add_force(force)`: continuous force on the body this step (newtons, world space).
- `entity:add_impulse(impulse)`: instant change of momentum.
- `entity:add_torque(torque)`
- `entity:add_angular_impulse(impulse)`
- `entity:joint_state() -> {valid, active, broken, angle, position, force}`
- `entity:set_motor(enabled, speed)`: hinge or wheel motors in degrees per second, slider motors in metres per second, 3D or 2D.
- `entity:set_vehicle_input(forward, steer, brake?, handbrake?)`: driver controls for a Vehicle.
- `entity:vehicle_state() -> {valid, speed, rpm, gear, wheels_in_contact, wheels = {{contact, suspension, steer, rpm}}, error}`
- `entity:set_ragdoll(mode, blend?)`: `"off"`, `"kinematic"`, `"powered"` or `"passive"` on a Ragdoll root.
- `entity:ragdoll_state() -> {valid, mode, bodies, awake, center_of_mass, velocity, pose_error}`
- `entity:mass_properties() -> {dynamic, mass, center_of_mass, local_center_of_mass, inertia} | nil`: the 3D body as the solver sees it (ADR-1507): `mass` in kg (0 unless dynamic), `center_of_mass` in world space, `local_center_of_mass` from the entity's origin in its own axes, `inertia` the principal moments in kg m^2; nil without a 3D body. Use it to aim forces through the centre of mass or to balance a vehicle.
- `entity:ragdoll_root() -> Entity?`: the Ragdoll whose bone this entity is.
- `entity:ragdoll_get_up(blend_seconds = 0.4) -> {face_up, position, rotation} | nil, reason`: recovers a fallen ragdoll onto the ground.
- `entity:embody_state() -> {strategy, steps, total_steps, falls, margin, tilt, center_of_mass, velocity, contacts, get_ups}?`: an Embodied body's balance; `strategy` is `"ankle"`, `"hip"`, `"step"`, `"fall"`, `"down"`, `"getting_up"` (a self-driven get-up from `get_up_after`) or `"inactive"`, `get_ups` counts finished self-driven get-ups, `margin` is metres from the extrapolated centre of mass to the edge of the feet (negative = outside). API 1.5; experimental.
- `entity:embody_hit(bone, impulse)`: pushes one of the body's bones; it reacts after its reflex latency.
- `entity:embody_injure(bone, amount)`: weakens a bone's joint (0 healthy, 1 no strength).
- `entity:embody_injury(bone) -> number`: a bone's current injury.
- `entity:embody_heal()`: removes every injury.
- `entity:embody_step(bone, point) -> boolean`: steps the leg holding `bone` to a ground point.
- `entity:embody_reset()`: back to balancing, for example after `ragdoll_get_up`.
- `entity:damage(point, impulse)`: damages a Destructible at a world point; it breaks on the next step when `impulse` reaches its strength.
- `entity:destructible_state() -> {broken, fragments, loose}?`
- `entity:cloth_state() -> {simulated, sleeping, particles, pinned, reason}?`
- `entity:cloth_impulse(point, velocity, radius)`: pushes cloth particles near a point.
- `entity:set_wind(velocity)`: world-space wind on a Cloth.
- `entity:water_state() -> {water, submerged, surface}?`: while a body floats in a water volume.

### Animation and faces

- `entity:play_animation(clip, fade?, restart = false) -> boolean`: cross-fades the Animator to a clip.
- `entity:animation() -> {valid, clip, time, duration, playing, looping, finished, blend, controlled, state, normalized_time}`
- `entity:animation_clips() -> {string}`: empty until the model has loaded.
- `entity:motion_matching() -> {active, error, clip, time, cost, speed, rate, database_frames, switches}?`: what motion matching is playing on this Animator entity: the clip and time, the cost of the last match, the desired speed in m/s, the playback rate, the pose database size and the switches since the component started. nil without a MotionMatching component; `active` is false while it is disabled or the model is loading, and `error` says why a database could not be built.
- `entity:set_anim_param(name, value) -> boolean`: a number or boolean controller parameter.
- `entity:anim_param(name) -> number | boolean | nil`
- `entity:anim_trigger(name) -> boolean`: sets a trigger parameter.
- `entity:reset_anim_trigger(name) -> boolean`
- `entity:anim_state() -> string?`: current controller state.
- `entity:anim_controller() -> table`: controller details (`valid`, `controller`, `error`, `state`, `previous_state`, `normalized_time`, `blend`, `states`, `parameters`, `types`, `weights`, ...).
- `entity:set_anim_layer_weight(layer, weight) -> boolean`
- `entity:anim_layer_weight(layer) -> number?`
- `entity:anim_events() -> {{name, clip, state, layer, weight, time}}`: clip markers passed by the latest animation update.
- `entity:root_motion() -> {active, applied, position, yaw}`
- `entity:set_ik_target(target, weight?) -> boolean`: a world position, an entity to follow, or nil to switch the IKConstraint off.
- `entity:ik_state() -> {enabled, weight, solver, target, reached}?`
- `entity:morph_targets() -> {string}`
- `entity:set_morph_weight(target, weight) -> boolean`: `target` is a name or 1-based index.
- `entity:morph_weight(target) -> number?`
- `entity:set_hand_pose(side, preset, weight?) -> boolean`: `side` is `"left"`, `"right"` or `"both"`; presets include `"relaxed"`, `"open"`, `"fist"`, `"point"`, `"grip"`, `"pinch"`.
- `entity:set_hand_curl({thumb, index, middle, ring, pinky, spread}, side = "both") -> boolean`
- `entity:hand_pose() -> {left, right, left_weight, right_weight}?`
- `entity:set_body(preset | fields) -> boolean`: a body-shape preset (`"athletic"`, `"heavy"`, `"child"`, ...) or a table of shape fields.
- `entity:body() -> table?`
- `entity:speak(text, duration | options?) -> boolean`: lip-syncs a line; a number fits it into that many seconds, a table can name a `voice` clip.
- `entity:stop_speaking()`
- `entity:is_speaking() -> boolean`
- `entity:speech() -> {playing, time, duration, viseme, phonemes, voiced}?`
- `entity:set_gaze(target?) -> boolean`: eyes and head turn to an entity; nil returns to idle glances.
- `entity:blink() -> boolean`
- `entity:gaze() -> {point, yaw, pitch, blink, saccade, blinks, averted}?`
- `entity:set_emotion(name | mix, intensity?) -> boolean`: `"happy"`, `"sad 0.5"` or `"happy 0.6, surprised 0.3"`; unknown names are an error.
- `entity:emotion() -> {emotion, dominant, settle, reaction}?`
- `entity:react(name, intensity?, duration?) -> boolean`: `nod`, `shake`, `brow_flash`, `think`, `hesitate`, `wince`, `laugh`, `gasp` or `listen`.
- `entity:set_face_weights(weights) -> boolean`: one frame of captured face weights, `{eyeBlinkLeft = 1, jawOpen = 0.4}` with ARKit blend shape names, for the FacePerformance layer on the character's Animator (added when missing).
- `entity:face_performance() -> {active, age, frames, meshes, targets, fade}?`

### Sprites and tilemaps

- `entity:play_sprite(clip, restart = false) -> boolean`: plays a clip of the SpriteAnimator's sheet.
- `entity:sprite_animation() -> {valid, clip, frame, clip_frame, time, duration, playing, looping, finished}`
- `entity:sprite_clips() -> {string}`
- `entity:set_sprite(texture_path?)`: the Sprite's texture.
- `entity:sprite() -> string?`
- `entity:set_tile(x, y, tile?, flip_x = false, flip_y = false, rotation = 0)`: paints one cell, or erases it with nil. `rotation` is whole quarter turns counter-clockwise, applied after the flips and taken modulo 4 (-1 is a clockwise turn; ADR-2685).
- `entity:tile(x, y) -> tile?, flip_x, flip_y, rotation` (the painted tile, not an animation's current frame)
- `entity:fill_tiles(x0, y0, x1, y1, tile?, flip_x = false, flip_y = false, rotation = 0) -> number`: cells changed in the inclusive rectangle, all painted with the same orientation.
- `entity:clear_tiles()`
- `entity:paint_terrain(x, y, name?)`: autotiled painting with the tile set's terrain rules.
- `entity:world_to_tile(point) -> x, y` (errors when the cell is outside the tile coordinate range, as `set_tile` does)
- `entity:tile_to_world(x, y) -> vector`: the cell's centre.
- `entity:tile_bounds() -> min_x, min_y, max_x, max_y | nil`

### Rendering and particles

- `entity:set_visible(visible)`: the UiCanvas, UiRect, MeshRenderer, Sprite, Light, Light2D, TextRender, ParticleEmitter (hiding stops emission), Decal, FogVolume, LineRenderer or TrailRenderer of the entity, the first it has in that order. `entity:set_visible(visible, { recursive = true })` shows or hides the entity and everything under it the way a Trigger's Show / Hide does (meshes, sprites, lights, 2D lights, 3D text, particles, decals, fog volumes, line and trail renderers; audio sources pause and resume; at most 4096 entities) and never errors on parts without such a component, so it works on an imported model or character whose root has no renderer.
- `entity:visible(options?) -> boolean`: this entity only; with `{ recursive = true }`, true when any part of the tree shows something.
- `entity:set_material(path?)`: the MeshRenderer's `.vmat` (nil uses the mesh's own).
- `entity:material() -> string?`
- `entity:set_mesh(primitive | model_path, mesh_index?)`: `"cube"`, `"sphere"`, `"plane"`, `"cylinder"` or a model.
- `entity:mesh() -> name, index | nil`
- `entity:set_mesh_data(spec) -> vertices, triangles`: builds a procedural mesh (`positions`, `indices`, optional `normals`, `uvs`, `colors`, `scale`, ...).
- `entity:clear_mesh_data()`
- `entity:mesh_data() -> {vertices, triangles, min, max}?`
- `entity:set_color(color, alpha?)`: MeshRenderer tint or Sprite tint.
- `entity:color() -> vector, alpha | nil`
- `entity:set_emissive(color?, strength?)`: overrides the material's emission (nil restores it).
- `entity:set_uv_offset(offset)`: per-entity texture offset.
- `entity:set_uv_scroll(speed)`: UV units per second.
- `entity:set_cast_shadows(on)`
- `entity:set_render_layer(layer)`: `"all"`, `"reflection_only"`, `"main_only"` or `"shadow_only"`.
- `entity:render_layer() -> string`
- `entity:set_peripheral(inner_deg, outer_deg, options?)`: hidden when looked at directly; `(0, 0)` turns it off. With `{ recursive = true }` it sets every MeshRenderer under the entity (at most 4096 entities) and skips parts without one.
- `entity:peripheral() -> inner_deg, outer_deg`
- `entity:emit_particles(count) -> boolean`: a burst on the ParticleEmitter.
- `entity:set_emitting(on) -> boolean`
- `entity:reset_particles() -> boolean`
- `entity:particles() -> {valid, emitting, alive, emitted, time, finished}`

### Audio

- `entity:play_audio() -> boolean`: plays the entity's AudioSource.
- `entity:stop_audio()`
- `entity:pause_audio(paused = true)`
- `entity:audio_playing() -> boolean`
- `entity:set_sound_parameter(name, value) -> boolean`: sets a Parameter node of the live sound graph the entity plays (ADR-2605); false without one of that name.
- `entity:sound_parameter(name) -> number?`
- `entity:trigger_sound(name) -> boolean`: fires a Trigger node of the live sound graph.
- `entity:audio_occlusion() -> {blocked, gain, cutoff}?`: when occlusion traced the voice.

### UI and text

- `entity:set_text(value)`: the UiText (numbers and booleans are converted).
- `entity:text() -> string?`: the UiText or world text.
- `entity:set_text_key(key?)`: shows a localisation key and follows locale changes; nil goes back to literal text.
- `entity:add_class(name)`: adds one of the UiStyle classes a canvas's style sheet selects (ADR-2513), adding a UiStyle when the entity has none; returns whether the list changed, e.g. `button:add_class("selected")`.
- `entity:remove_class(name)`: removes a UiStyle class; returns whether the list changed.
- `entity:has_class(name)`: whether the entity's UiStyle lists the class.
- `entity:set_text_count(n, kind = "cardinal")`: a keyed UiText shows the plural form for `n`; `"ordinal"` for ranks, `"none"` stops.
- `entity:set_text_range(start, finish)`: a keyed UiText or TextRender shows the key's plural-range form for `start`..`finish` (as `loc.plural_range`) with `{start}` and `{end}` filled (ADR-1574).
- `entity:set_text_choice(choice?)`: a keyed text shows `key.<choice>`, then `key.other` (as `loc.select`); nil or `""` goes back to the plain key (ADR-1574).
- `entity:set_text_params(params?)`: fills the keyed text's other `{name}` placeholders from the table's string, number and boolean values, in every mode; nil clears them (ADR-1574).
- `entity:shown_text() -> string`: what the UiText displays now.
- `entity:ui_state() -> {visible, hovered, pressed, focused, x, y, width, height, clicks}?`
- `entity:ui_value() -> number | boolean | string | nil`: slider, toggle, text field or progress bar value.
- `entity:set_ui_value(value)`
- `entity:scroll_to(x, y)`: scrolls a UiScroll view.
- `entity:scroll() -> x, y, max_x, max_y`

### Navigation and AI

- `entity:set_destination(point) -> boolean`: a NavAgent (3D) or NavAgent2D walks there.
- `entity:stop()`: the agent stops.
- `entity:nav_state() -> {active, has_destination, reached, partial, destination, velocity, remaining_distance, on_link, link_tag, link_progress, link_waiting}` (`link_tag` and `link_progress`, 0 to 1, only while `on_link`; `link_waiting` while queued at a NavLink that is at its `capacity`)
- `entity:bb_get(key) -> value`: a behaviour tree blackboard value.
- `entity:bb_set(key, value?)`: nil erases the key.
- `entity:blackboard() -> table`
- `entity:perception() -> {target, visible, last_position, since_seen, seen, heard, noise_position, since_heard}?`

### Sequences

- `entity:play_sequence(path?) -> boolean`: (re)starts the SequencePlayer, adding one when missing.
- `entity:stop_sequence()`: stops and rewinds (camera cuts are undone).
- `entity:pause_sequence(paused = true)`
- `entity:seek_sequence(time) -> boolean`: moves the playhead without firing events.
- `entity:sequence_state() -> {valid, sequence, error, time, duration, playing, paused, finished, loops, camera}?`

### Networking

- `entity:set_net(key, value) -> ok, error`: a replicated variable (authority only).
- `entity:get_net(key) -> value`
- `entity:has_authority() -> boolean`: true offline and on the server.
- `entity:is_local() -> boolean`: the entity is driven by this machine's input.
- `entity:owner() -> number`: the owning client id (0 for the server).

## scene

- `scene.find(name) -> Entity?`: the first entity with that name.
- `scene.find_id(id) -> Entity?`: by UUID string (`entity.id`).
- `scene.spawn(name = "Entity", parent?) -> Entity`: an empty entity with a Transform.
- `scene.instantiate(prefab_path, {position, parent, name}?) -> Entity?`: an instance of a `.vprefab`; its scripts start on the next update.
- `scene.effect(id, {position, parent, lifetime}?) -> Entity?`: a ready-made particle effect (`"fire"`, `"explosion"`, `"sparks"`, ...).
- `scene.destroy(entity)`
- `scene.query(component) -> {Entity}`: every entity with that component.
- `scene.tagged(tag) -> {Entity}`
- `scene.count() -> number`
- `scene.load(path, params?) -> ok, error`: validates a scene and switches to it at the end of this update; every script restarts. `params` is passed on (`{carry_over = false}` resets Game Rules score and lives).
- `scene.reload(params?) -> ok, error`: restarts the current scene.
- `scene.current() -> string?`: the running scene's path.
- `scene.params() -> table?`: the params of the load that started it.

## input

Keys are SDL key names (`"A"`, `"Space"`, `"Left"`). In a network session, input inside a script reads the client that owns the entity: on the server that is the keys, mouse buttons, motion, wheel and pointer position (in the client's window pixels), one merged gamepad, up to ten touches, the text it typed and what its IME is composing, as the client sent them. Typing is sent 64 bytes a frame; a longer burst, such as a paste, arrives over the next few frames in order.

- `input.down(key) -> boolean`: held.
- `input.pressed(key) -> boolean`: went down this frame.
- `input.released(key) -> boolean`: went up this frame.
- `input.axis(negative, positive, ...) -> number`: -1, 0 or 1; extra pairs are alternatives (`input.axis("A", "D", "Left", "Right")`).
- `input.mouse_down(button = 1) -> boolean`: 1 left, 2 middle, 3 right.
- `input.mouse_pressed(button = 1) -> boolean`
- `input.mouse_position() -> vector`: window pixels, as `x` and `y` (`z` is 0).
- `input.mouse_delta() -> vector`: movement this frame in pixels, as `x` and `y` (`z` is 0).
- `input.mouse_wheel() -> number`: wheel notches this frame (positive away from the user).
- `input.text() -> string`: UTF-8 text typed this frame (`""` when none), for custom name entry or chat boxes.
- `input.composition() -> (string, number)`: what an input method is composing (a pinyin or kana reading before it is converted; `""` when nothing is) and how many bytes of it come before its cursor. It is not typed yet: the converted text arrives through `input.text()` on the frame the composition clears. Show it at your own caret in a custom text box. UI text fields already do. In a network session the server sees the client's composition too.
- `input.capture_mouse(on = true)`: hides and locks the cursor for mouse look; Escape releases it.
- `input.mouse_captured() -> boolean`
- `input.touch_count() -> number`
- `input.touch(i) -> vector, id | nil`: finger `i` (1-based) as x, y and pressure normalised to the window.
- `input.action(name) -> boolean`: an action of the project's input map (keyboard, mouse and gamepads) is held.
- `input.action_pressed(name) -> boolean`
- `input.action_released(name) -> boolean`
- `input.value(name) -> number`: -1..1, partial for analog sticks.
- `input.vector(x_action, y_action) -> vector`: length at most 1.
- `input.actions() -> {string}`
- `input.bindings(name) -> {string}`: `"Space"`, `"Pad.South"`; negative bindings start with `-`.
- `input.rebind(name, bindings) -> ok, error`: replaces an action's bindings for this session.
- `input.gamepad_connected(pad?) -> boolean`: any pad when nil.
- `input.gamepad_button(name, pad?) -> boolean`: `"South"`, `"Start"`, ...
- `input.gamepad_axis(name, pad?) -> number`: `"LeftX"`, `"RightTrigger"`, ... -1..1 (triggers 0..1).

## xr

Headset and controllers when the game runs with `gamut run --xr` (script API 1.18, ADR-2450). Poses are in world space (the rig origin is the scene's primary camera), in meters, and rotations are Euler degrees. Without a headset every query returns `false` or nil, so the same script runs on a monitor. Controllers also drive the virtual gamepad (`input.gamepad_*` and actions).

- `xr.active() -> boolean`: true while an OpenXR session is rendering.
- `xr.head() -> table?`: `{position, rotation, forward}` of the headset (between the eyes); nil without a headset and while tracking is lost (often the first frame).
- `xr.hand(hand) -> table?`: `hand` is `"left"` or `"right"` (anything else raises). nil when that controller is not connected. The table has `tracked`, `position`, `rotation`, `forward` (grip pose), `aim_position`, `aim_rotation`, `aim_forward` (the pointing ray), `trigger` and `squeeze` (0..1), `thumbstick` (a vector, x and y in -1..1), and the booleans `thumbstick_click`, `primary`, `secondary` and `menu`.
- `xr.vibrate(hand, amplitude, seconds = 0.1)`: haptic pulse; amplitude is clamped to 0..1 and seconds to 0..10. Does nothing without a headset.

## time

- `time.delta() -> number`: seconds since the last frame.
- `time.fixed_delta() -> number`: the fixed simulation step.
- `time.now() -> number`: seconds since the scene started.
- `time.frame() -> number`: frame counter.
- `time.scale() -> number`: the game's time scale (1 normal, 0.5 slow motion, 0 frozen; clamped to 100). It scales `time.delta`, `time.now`, physics, animation, particles and timers; UI and `on_paused_update` keep real time. The player's `game.time_scale` console variable sets the same value.
- `time.set_scale(scale)`: sets that scale.
- `time.real_delta() -> number`: unscaled seconds for this frame; it keeps advancing while the game is paused.
- `time.real_now() -> number`: unscaled seconds since play started; it keeps advancing while the game is paused.

## log

- `log.info(...)`: writes the arguments, joined by spaces, to the `script` log channel (Studio Console, player log).
- `log.warn(...)`
- `log.error(...)`: logs at error level; it does not stop the script (use Luau's `error` for that).

## events

- `events.emit(name, payload?, target?) -> id`: sends an event; `on_event` runs on the target's scripts (every script when nil) next frame. The sender is the calling script's entity.

## game

Talks to the scene's Game Rules Behaviour; without one these do nothing.

- `game.add_score(amount)`
- `game.score() -> number?`
- `game.win() -> boolean`: ends a game in progress as won and shows its message.
- `game.lose() -> boolean`
- `game.quit()`: asks the host to close the game after this frame (ignored headless).
- `game.set_paused(on)`: pauses or resumes the game the way Game Rules' pause does, in every host (player, Studio Play, `gamut test`): physics, animation, particles, behaviours, timers and `update` stand still while input and UI keep working. A change sends the `paused` / `resumed` gameplay event. Scripts that must run while paused implement `on_paused_update(real_dt)`.
- `game.paused() -> boolean`: true while the game is paused, by `game.set_paused`, Game Rules or the `game.paused` console variable.

## physics

Needs a physics world in the scene (`physics.available()`); otherwise queries raise an error.

- `physics.available() -> boolean`
- `physics.raycast(origin, direction, max_distance = 1000, mask?, ignore?) -> {entity, point, normal, distance}?`
- `physics.raycast2d(origin, direction, max_distance = 1000, mask?, ignore?) -> {entity, point, normal, distance}?`
- Without a `mask`, a raycast that ignores an entity with a collider or character controller sees only what that body would collide with: layers its collider mask and the project's collision matrix allow, on colliders whose own mask allows it back (ADR-2691). So `physics.raycast(eye, forward, 50, nil, self.entity)` passes through everything the entity walks through. Any given mask, `physics.mask()` included, tests only the hit's layer against it, as before; without `ignore` every layer is tested.
- `physics.overlap_sphere(center, radius, mask?) -> {Entity}`
- `physics.overlap_box(center, half_extents, rotation?, mask?) -> {Entity}`
- `physics.overlap_circle(center, radius, mask?) -> {Entity}`: 2D.
- `physics.overlap_box2d(center, half_extents, angle_deg = 0, mask?) -> {Entity}`
- `physics.gravity() -> vector`
- `physics.set_gravity(g)`
- `physics.gravity2d() -> vector`
- `physics.set_gravity2d(g)`
- `physics.layer(name) -> number`: a collision layer named in Project Settings > Physics.
- `physics.mask(name_or_number, ...) -> number`: a bitmask for the `mask` arguments; no arguments gives every layer. Masks are read as 32-bit patterns the way `bit32` reads them, so `bit32.bnot(physics.mask("Enemies"))` means every layer except Enemies and `-1` means every layer.
- `physics.layer_name(i) -> string?`
- `physics.query_mask(layer, mask = all) -> number`: the layers `layer` (name or number) collides with in the project's collision matrix, intersected with `mask`, so a raycast or overlap sees what a body on that layer would touch.

## audio

Buses are `"Master"`, `"Music"`, `"Sfx"`, `"Ui"`, `"Ambient"` and `"Voice"`. Without an audio engine (headless runs, servers) the calls do nothing and return false or 0.

- `audio.available() -> boolean`
- `audio.play(clip, {volume, pitch, bus = "Sfx", position, priority, max_instances, highpass, lowpass, distortion, binaural}?) -> boolean`: a one-shot sound.
- `audio.set_volume(bus, volume)`
- `audio.volume(bus) -> number`
- `audio.set_muted(bus, muted)`
- `audio.muted(bus) -> boolean`
- `audio.set_lowpass(bus, hz)`: 0 turns the filter off.
- `audio.lowpass(bus) -> number`
- `audio.set_reverb_send(bus, amount)`: 0..1; Master has no send.
- `audio.reverb_send(bus) -> number`
- `audio.set_reverb_decay(seconds)`
- `audio.reverb_decay() -> number`
- `audio.set_reverb_damping(amount)`: 0..1 high-frequency absorption of the tail.
- `audio.reverb_damping() -> number`
- `audio.set_reverb_impulse(clip) -> boolean, string?`: convolution reverb with an impulse response clip (mono or stereo, at most 10 s at 96 kHz), scaled to the algorithmic reverb's loudness; `""` goes back to the algorithmic reverb. A failed load returns false and the reason and keeps the current reverb.
- `audio.reverb_impulse() -> string`: the impulse clip, `""` for the algorithmic reverb.
- `audio.set_ducking(target, trigger?, {depth, attack, release, lookahead}?)`: turns `target` down while `trigger` plays; a nil trigger removes it. `lookahead` (seconds, up to 0.25) holds back sounds started on `trigger` so the ducking begins first.
- `audio.ducking(target) -> {trigger, depth, attack, release, gain}?`
- `audio.define_snapshot(name, {[bus] = {volume?, lowpass?, reverb_send?}})`: defines or replaces a mix snapshot; `volume` multiplies the bus (0..4), `lowpass` filters it at least that much (Hz), `reverb_send` sends at least that much. An optional `reverb = {decay?, damping?}` key moves the shared reverb's tail towards those values by the snapshot's weight (decay 0..0.95, damping 0..1; the strongest snapshot wins). The project mix can define them too.
- `audio.start_snapshot(name, fade?) -> boolean`: fades a snapshot in over `fade` seconds (default 0.5, 0 = at once); false when it is not defined. Active snapshots combine and leave the bus settings above unchanged.
- `audio.stop_snapshot(name, fade?)`: fades it back out.
- `audio.snapshot_weight(name) -> number`: how far it is faded in, 0 to 1.
- `audio.acoustics() -> {zone, zone_weight, underwater, decay, rays, occluded}?`
- `audio.microphone_start({margin_db, min_db, onset, hangover, floor_window, highpass}?) -> ok, error`: opt-in voice activity from the microphone.
- `audio.microphone_stop()`
- `audio.microphone() -> {active, speaking, level_db, floor_db, speech_seconds, last_utterance_seconds, utterances}?`

## graphics

- `graphics.quality() -> string?`: `"low"`, `"medium"`, `"high"` or `"ultra"` (nil headless).
- `graphics.set_quality(name) -> boolean`: from the next frame; `"auto"` is allowed.
- `graphics.render_scale() -> number?`
- `graphics.set_render_scale(scale)`: 0.25..2.
- `graphics.fps() -> number?`: smoothed over about a second.
- `graphics.set_draw_world(on)`: false skips the 3D world under a full-screen menu.
- `graphics.draw_world() -> boolean`

## ui

- `ui.screen_size() -> width, height`: pixels the UI is laid out for.
- `ui.safe_area() -> {x, y, width, height}`: the part of the screen clear of notches, camera cutouts, rounded corners and the home indicator, in the same pixels (API 1.3). The whole screen on desktops; the simulated device's safe area in the Studio.
- `ui.pointer_over_ui() -> boolean`: the pointer is over a UI element (ignore game clicks then).
- `ui.focus(entity?)`: gives keyboard and gamepad focus to a widget (nil clears it).
- `ui.focused() -> Entity?`
- `ui.focused_link() -> Entity?, string?`: the rich-text link with keyboard focus, as its text entity and link id (nil when none; API 1.11).
- `ui.hovered_link() -> Entity?, string?`: the link under the pointer (API 1.11).
- `ui.focus_link(text?, id) -> boolean`: focuses a drawn link of `text`, clearing widget focus; false when that link was not drawn last frame; nil clears link focus (API 1.11).
- `ui.click(entity) -> boolean`: clicks a button as if pressed.

## loc

String tables are `assets/localization/*.vstrings`.

- `loc.text(key, params?) -> string`: the key's text in the current locale with `{name}` placeholders filled; unknown keys return the key.
- `loc.has(key) -> boolean`
- `loc.plural(key, count, params?) -> string`: the plural form for `count`, with `{count}` filled.
- `loc.plural_category(count, locale?) -> string`: CLDR category (`"one"`, `"few"`, `"other"`, ...).
- `loc.ordinal(key, count, params?) -> string`: ordinal forms for ranks (1st, 2nd).
- `loc.ordinal_category(count, locale?) -> string`
- `loc.plural_range(key, start, end, params?) -> string`: the form of `key` for the range start..end (CLDR plural ranges: in Russian 1-2 is `few`, 1-5 `many`), then `key.other`, then `key`; `{start}` and `{end}` are filled unless `params` sets them.
- `loc.plural_range_category(start, end, locale?) -> string`
- `loc.select(key, choice, params?) -> string`: `key.<choice>`, then `key.other`, then `key`, in the current locale and then the fallback; for grammatical gender (`"invite": {"female": ..., "male": ..., "other": ...}`) or any game-defined choice.
- `loc.locale() -> string`
- `loc.set_locale(code) -> boolean`: for the rest of the session; false when there is no table.
- `loc.locales() -> {string}`
- `loc.name(code?) -> string`: the table's display name.

## dialogue

- `dialogue.get(name) -> value`: a conversation variable.
- `dialogue.set(name, value)`: number, boolean, string or nil; every conversation in the scene sees it.
- `dialogue.active() -> Entity?`: whose conversation is on screen.
- `dialogue.stop()`
- `dialogue.check(text) -> ok, error`: validates a `.vdlg` screenplay.

## nav

The navmesh is built on first use from static colliders and terrain.

- `nav.available() -> boolean`
- `nav.agent_types() -> {string}`: agent types with their own navmesh (NavMeshSurfaces with an `agent_type`, sorted; the default one is not listed).
- `nav.find_path(from, to, agent_type?) -> {vector}, partial | nil`: `agent_type` picks that type's navmesh, on this and the queries below; nil or a type no surface names is the default one.
- `nav.find_path_2d(from, to) -> {vector}, partial | nil`: on the top-down 2D grid.
- `nav.nearest(point, extent?, agent_type?) -> vector?`
- `nav.raycast(from, to, agent_type?) -> hit, point, normal`: a straight walk along the surface.
- `nav.random_point(seed?, agent_type?) -> vector?`
- `nav.rebuild() -> boolean`

## ai

- `ai.available() -> boolean`: behaviour trees and perception run in this scene.
- `ai.report_noise(position, loudness = 0, source?)`: a noise agents with hearing can perceive.
- `ai.query(entity, spec) -> point, score | nil, reason`: runs an environment query now (`spec` holds a `query` node's fields).
- `ai.reserve_object(entity, activity, radius = 0) -> position, object, slot | nil, reason`: reserves the nearest free `SmartObject` slot offering `activity` (0 radius: any distance); an entity holds one slot at a time (ADR-2683).
- `ai.reserve_slot(entity, object, slot) -> boolean`: reserves slot `slot` (0-based) of `object`.
- `ai.release_object(entity) -> boolean`: frees the entity's slot (its cooldown starts); false when it held none.
- `ai.reservation(entity) -> {object, slot, position}?`: the slot the entity holds.
- `ai.object_slots(object) -> {{position, state, user?, cooldown}}`: every slot of a smart object; `state` is `free`, `reserved`, `cooling` or `disabled`.

## terrain

- `terrain.height(x, z, terrain?) -> number?`
- `terrain.sample(x, z, terrain?) -> {entity, height, normal, weights}?`
- `terrain.raycast(origin, direction, max_distance = 1000) -> {entity, point, normal, distance}?`: exact against the heightfields.
- `terrain.brush(x, z, {mode, radius = 4, strength = 1, falloff = 0.5, amount, depth, height, layer, scale = 8, step = 2, seed = 1, channel = 0, entity}) -> number`: sculpts or paints a run-time copy; `mode` is `"raise"`, `"lower"`, `"smooth"`, `"flatten"`, `"paint"`, `"plant"`, `"clear"`, `"hole"`, `"fill"`, `"noise"` (bumps `scale` metres across), `"erode"` (water and slope erosion) or `"terrace"` (flat steps `step` metres apart). For `"plant"` and `"clear"`, `channel` picks the density mask: 0 is shared by every Foliage layer, 1-8 belong to the layers whose `density_channel` matches.
- `terrain.reset(terrain?) -> boolean`: drops run-time edits.
- `terrain.paint_detail(terrain?) -> integer?`: paint samples per height cell (1, 2 or 4), or nil while the terrain is not loaded.
- `terrain.set_paint_detail(scale, terrain?) -> boolean`: resamples the paint of the run-time copy to 1, 2 or 4 samples per height cell; `terrain.reset` restores the saved detail. Without `terrain` it needs exactly one loaded terrain.

## procgen

- `procgen.evaluate(path, {seed = 0, project = true, limit = 100000}?) -> {{position, normal, up, yaw, scale, density, seed, asset, attributes}}`: runs a procedural graph (`.vpcg`, ADR-2501) and returns its points in world space. Project to Surface lands on the scene's terrain; without a terrain, or with `project = false`, points keep their heights. `asset` is the point's Set Asset path or `""`; `attributes` maps each Set Attribute name to the point's value (ADR-2510). Spline nodes read the active scene's Spline entities by name (ADR-2505). Mesh Surface nodes (ADR-2519) scatter over the active scene's static MeshRenderers by name in the player, `gamut simulate`/`test`/`serve` and Studio play mode (ADR-2701); a host without an asset database reports that no meshes are available. Errors when the graph does not load or evaluate, or makes more than `limit` points (at most 100000). To keep the points in the scene instead, give an entity the component with `entity:set("ProceduralGraph", {graph = path, seed = 1})`.
- `procgen.point(entity) -> {index, seed, density, attributes}?`: what a ProceduralGraph component spawned `entity` for (ADR-2690): the point's place in the graph's output, its stable seed, its density and a table of its named attributes (ADR-2510). nil for any entity a graph did not spawn (for a prefab instance, only its root has the data).

## water

- `water.query(position) -> {surface, depth, normal, current, water}?`
- `water.height(x, z) -> number?`

## spline

Curves made with the Spline component. `entity` is the entity with the Spline; distances are metres along the curve, in world space. All return nil when the entity has no Spline or it has fewer than two points.

- `spline.length(entity) -> number?`
- `spline.sample(entity, distance) -> {position, tangent, right, up, distance}?`: the point `distance` metres from the start (wrapped on closed splines, clamped on open ones), the unit direction of travel and the right and up directions around it.
- `spline.closest(entity, position) -> {position, tangent, right, up, distance}?`: the nearest point of the curve to `position`; `distance` is where it lies along the curve.

## accessibility

Player accessibility options for the in-game UI. Games usually wire these to a settings menu and save them with `save`.

- `accessibility.settings() -> table`: the options in force: `text_scale` (0.5..3), `subtitles`, `subtitle_size` (pixels at 720 lines), `subtitle_background` (0..1), `subtitle_speaker`, `color_vision` (`"none"`, `"protanopia"`, `"deuteranopia"`, `"tritanopia"`, `"achromatopsia"`), `color_filter` (`"correct"` adjusts colours for the player, `"simulate"` shows how a HUD looks to them), `color_strength` (0..1), `high_contrast`, `announce_focus`.
- `accessibility.set(options) -> table`: changes only the keys given (`accessibility.set{text_scale = 1.5, color_vision = "deuteranopia"}`), clamping numbers into range; unknown keys or wrong types raise an error. Returns the settings now in force.
- `accessibility.subtitle(text, seconds?, speaker?) -> integer`: shows a subtitle line at the bottom of the screen (without `seconds`, 1.5 s plus 60 ms per character, at most 10 s). At most three lines show; the oldest goes first. Returns its id.
- `accessibility.clear_subtitles(id?) -> boolean`: removes one line, or every line without an id.
- `accessibility.announce(text)`: queues text for the screen reader or speech output.
- `accessibility.name(entity) -> string`: what a screen reader says for a UI element: its `UiAccessible` name (or its text), its state (", on", ", 40 percent", ", button") and description.

## profiler

Custom counters and timed scopes for the Profiler panel. Names are 1 to 64 characters. Counters show under Counters in Studio's Profiler and in `--profile` JSON reports (`custom_counters`); they are removed when the script host goes (Play stops). At most 256 counters exist at once across the process.

- `profiler.set(name, value) -> boolean`: a value counter that keeps the last number set (enemies alive, queue length). False when the counter limit is reached.
- `profiler.add(name, delta = 1) -> boolean`: a per-frame counter: everything added in a frame is summed, sampled at the end of the frame, then reset to 0 (spawns per frame, raycasts per frame).
- `profiler.get(name) -> number?`: the current value (for per-frame counters, the sum so far this frame).
- `profiler.scope(name, fn, ...) -> ...`: calls `fn(...)` and returns its results, timing it as the CPU scope `script:<name>`. Errors pass through. A host times at most 128 distinct scope names; calls with further names run untimed.

The last write decides a counter's kind: `set` after `add` makes it a value counter.

## world

For scenes that stream a `.vworld` ([Known limitations](KNOWN_LIMITATIONS.md) lists what scripts cannot do yet).

- `world.available() -> boolean`
- `world.name() -> string?`
- `world.cells() -> {{name, id, state, entities, min, max, layers, pinned}}`
- `world.state(cell) -> state, error?`: `"unloaded"`, `"loading"`, `"waiting"`, `"active"` or `"failed"`.
- `world.is_loaded(cell) -> boolean`
- `world.cell_at(position) -> name, id | nil`
- `world.cell_of(entity) -> name, id | nil`
- `world.stats() -> {active, loading, waiting, failed, entities, loads, unloads, pressure}?`
- `world.pin(cell) -> boolean`: a pinned cell loads first and stays loaded with no streaming source near it and under memory pressure. Applies at the next streaming update; `false` without a world.
- `world.unpin(cell) -> boolean`: removes the pin; the cell then streams by distance again.
- `world.is_pinned(cell) -> boolean`
- `world.set_layer(name, enabled) -> boolean`: turns a data layer declared in the `.vworld` on or off; a cell streams only while all of its layers are on, and turning one off unloads its cells (their state is kept). Errors on an undeclared layer.
- `world.layer(name) -> boolean?`: nil for an undeclared layer.
- `world.layers() -> {{name, enabled}}`

## traffic

- `traffic.available() -> boolean`
- `traffic.stats() -> {agents, updated, stopped, waiting_at_light, routed, arrivals, parked, congested_lanes, mean_speed}?`: `parked` counts arrived cars pulled over at the kerb; `agents` counts only the cars in traffic.
- `traffic.nearest_road(position) -> {lane, distance, point, direction, speed_limit, light, travel_time}?`
- `traffic.route_time(from, to) -> number?`: estimated seconds to drive between the nearest roads.
- `traffic.signals() -> {{node, position, phases, green, amber, all_red, cycle, plan, turn_green, actuated}}?`: every signalled intersection, with its world-space position and timing in seconds; `plan` is `"split"` (each approach in turn), `"protected"` (opposite approaches share their green after a protected phase of `turn_green` seconds for turns across traffic, ADR-1703), `"permissive"` (opposite approaches share one green and turns across traffic yield to oncoming cars, ADR-1704) or `"protected_permissive"` (both kinds of pair); `actuated` is true when the signal serves the phases cars call instead of a fixed cycle (ADR-1706; `cycle` is then the fixed-time cycle routing still estimates red waits from, and `green` and `turn_green` the most a phase keeps green while another is called); nil without traffic.
- `traffic.set_signal_timing(green, amber?, all_red?, node?, turn_green?) -> number`: retimes the signals while traffic runs and returns how many changed. Green and turn green are clamped to 1..600 s, amber and all-red to 0..60 s; nil amber, all-red or turn green keeps each signal's value, and no `node` retimes every intersection. Non-finite values are errors. Routing picks up the new red waits at once.
- `traffic.spawn(count, {seed = 1, template?}?) -> {Entity}`: adds up to 10000 cars, spread over the driving lanes like the network's own, as children of the network's entity. With `template`, each car gets a copy of that entity (meshes, scripts) as its child. Empty without traffic.

## sequencer

- `sequencer.available() -> boolean`: timelines play in this scene. The per-entity calls are under [Sequences](#sequences).

## net

Offline every entity is local and has authority, so the same scripts run in single-player.

- `net.role() -> string`: `"offline"`, `"server"` or `"client"`.
- `net.is_server() -> boolean`
- `net.is_client() -> boolean`
- `net.authority() -> boolean`: true offline or on the server.
- `net.id() -> number`: this machine's client id (0 for the server).
- `net.connected() -> boolean`
- `net.local_player() -> Entity?`: the entity this machine's input drives.
- `net.send(name, value?, to?) -> ok, error`: a message to the server, or from the server to one client (`to`, a whole number 0..65535; anything else is an error) or all.
- `net.clients() -> {{id, name, player, rtt_ms, send_kbps, relevant, deferred}}`
- `net.stats() -> table`: transport and replication diagnostics.
- `net.rewind_raycast(origin, direction, max_distance = 1000, mask = all, shooter?) -> {entity, root, point, normal, distance, rewind_ms, clamped}?`: lag-compensated hit test against networked colliders.

## save

Available when the host has a save folder (`save.available()`); otherwise calls return nil plus an error.

- `save.available() -> boolean`
- `save.version() -> number`: the project's save data version.
- `save.write(slot, data, label?) -> ok, error`
- `save.read(slot) -> data, info | nil, error`: `info` has `version`, `saved_at`, `label`, `recovered` and `migrated`.
- `save.exists(slot) -> boolean`
- `save.delete(slot) -> boolean`
- `save.list() -> {{slot, label, saved_at, version, damaged}}`: newest first.
- `save.migrate(from, fn)`: `fn(data)` upgrades data from version `from` to `from + 1`.
- `save.checkpoint(slot, label?) -> ok, error`: the whole scene plus every `save_state()`; refused in multiplayer.
- `save.restore(slot) -> ok, error`: reloads the scene from a checkpoint at the end of this update.

## data

Rows of the project's data tables (`.vtable` files: CSV with typed columns, see the user guide). `path` is relative to assets/, with or without `.vtable`. A missing or invalid table raises an error naming the file and line; tables are read on first use and again when the file changes. Each row is built once and every call returns its own copy (nested lists and `rgba` tables included), so changing a returned row changes nothing else. For hot loops, `data.peek` and `data.value` (API 1.15, ADR-1604) read the shared row without copying.

- `data.get(path, key) -> row | nil`: the row as a table of `column = value` (numbers, booleans, strings; `vec2`, `vec3` and `color` cells as vectors, a `list` cell as an array of strings, a `numbers` cell as an array of numbers, an `rgba` cell as `{color = vector, alpha = number}`, a `vec2_list`, `vec3_list` or `color_list` cell as an array of vectors, and an `rgba_list` cell as an array of `{color = vector, alpha = number}`; an empty asset or `base` cell is nil, and an empty cell of a row with a base reads the base row's value).
- `data.peek(path, key) -> row | nil`: the same row as `data.get` gives, but the shared, read-only table rather than a copy (frozen with its list and `rgba` tables; writing to it raises an error). It is the same table every call until the file changes, so it is cheap in a loop. Use `data.get` when you need to change the row.
- `data.value(path, key, column) -> value | nil`: one cell, as `data.get(path, key)[column]` would give it, without building a row (list and `rgba` cells are the shared read-only tables); nil for an unknown key or an empty `asset` or `base` cell. An unknown column raises an error.
- `data.rows(path) -> {row}`: every row, in file order.
- `data.keys(path) -> {string}`: the row keys, in file order.
- `data.columns(path) -> {{name, type}}`: the columns, key column first; `type` is `string`, `int`, `number`, `bool` or `asset`.

## curve

Samples the project's curve assets (`.vcurve` files, shaped in the Curve Editor, see the user guide). `path` is relative to assets/, with or without `.vcurve`. Times outside the keys follow each channel's pre and post wrap (clamp, loop, pingpong, offset). A missing or invalid curve raises an error naming the file; curves are read on first use and again when the file changes.

- `curve.eval(path, time, channel?) -> number`: one channel at `time`; `channel` is a name or a 1-based index (default: the first channel).
- `curve.sample(path, time) -> {channel = number}`: every channel at `time` (a colour ramp with channels `r`, `g`, `b`, `a` gives a table ready for `Color`).
- `curve.range(path) -> first, last | nil`: the earliest and latest key time over all channels.
- `curve.channels(path) -> {string}`: the channel names, in file order.

## cvar

Console variables shared with the Studio Console and `+set` arguments.

- `cvar.get(name) -> boolean | number | string | nil`
- `cvar.set(name, value) -> ok, error`: parsed and clamped like a console line.
- `cvar.add(name, default, help?, {min, max, choices, saved}?) -> value | nil, error`: declares a game variable.
- `cvar.exec(line) -> text | nil, error`: runs a console line (`"r.quality low; game.time_scale 0.5"`).
- `cvar.list(prefix?) -> {{name, help, value}}`

## json

- `json.encode(value, pretty = false) -> string`
- `json.decode(text) -> value`: raises an error on invalid JSON.

Lua values passed to `json.encode`, `net.send`, `save.write` and the other calls that take script data become JSON with at most 32 levels of nesting, 4,194,304 values and 64 MiB of strings in total. A table or string counts each time it is reached, so a table shared in many places counts many times. Past a limit the call raises an error that names it (ADR-1940).

## plugins

- `plugins.call(name, args?) -> value`: calls a native plugin function ([Plugins](PLUGINS.md)); arguments and results cross as JSON.
- `plugins.has(name) -> boolean`

## bridge

Helper processes declared by the project, spoken to with one JSON message per line.

- `bridge.open(name) -> Bridge | nil, error`: starts the helper, or returns the one already running.
- `bridge:request(message, timeout_seconds = 60) -> reply`: sends and waits for the reply with the same `id`.
- `bridge:send(message) -> id`: does not wait.
- `bridge:receive(timeout_seconds = 0) -> message?`
- `bridge:running() -> boolean`
- `bridge:stats() -> {name, requests, wait_seconds, queued, pid}`
- `bridge:close(timeout_seconds = 2)`

## Testing your game

Project tests (how to run them is in the [User Guide](USER_GUIDE.md#testing-your-game)). A file `tests/<name>.test.luau` returns a table; each `test_<name>` function in it is a case, called as `T:test_name(t)` in a fresh copy of the game, in source order. Every other script API works inside a case. Cases run inside a coroutine: the waiting functions let the game advance frames and then continue.

- `T.scene = "scenes/level1.vscene"`: the scene every case of the file starts in (default: the startup scene).
- `T.timeout = 600`: frames a case may run before it fails with "timed out after N frames" (default 600, `gamut test --timeout`).
- `T.fps = 30`: simulated frames per game second for the file's cases, 1-1000 (default 60, `gamut test --fps`), to test frame-rate dependent code.
- `T.allow_script_errors = true`: errors raised by game scripts during the file's cases do not fail them (see below).
- `T:setup(t)` / `T:teardown(t)`: run before and after each case (teardown also after a failure). `self` is a fresh table per case that reads through to `T`.

The context `t`:

- `t:expect(condition, message?)`: fails the case unless `condition` is truthy.
- `t:equal(actual, expected, message?)`: deep equality for tables (keys and values), exact for numbers, vectors and strings. The failure reads `message: expected <expected>, got <actual>`.
- `t:near(actual, expected, tolerance = 1e-4, message?)`: numbers or vectors (per component) within the tolerance.
- `t:fail(message?)`, `t:skip(reason?)`: end the case as failed or skipped.
- `t:expect_error(text, fn?)`: the case expects a script error containing `text` (plain text, not a Lua pattern). Without `fn`, a game script must raise a matching error before the case ends, and the matching errors do not fail it; if none is raised, the case fails. With `fn`, `t:expect_error` calls it: an error `fn` raises that contains `text` passes at once, a different error fails the case, and if `fn` raises nothing the text is expected from a game script as above.
- `t:wait(frames = 1)`, `t:wait_seconds(seconds)`: let the game run (fixed frames of 1/`T.fps` s, 1/60 s by default).
- `t:wait_until(fn, frames = T.timeout, message?)`: calls `fn` every frame until it returns a truthy value; fails after `frames` frames.
- `t:press(control, frames = 1)`: holds a control for that many frames, then releases it. `t:hold(control)` and `t:release(control)` keep it down until released. Controls are binding names: `Space`, `A`, `Left`, `Mouse.Left`, `Pad.South`, `Pad.LeftX+` / `Pad.LeftX-`. Input changes take effect on the next frame.
- `t:axis(control, value)`: sets a gamepad stick or trigger (`Pad.LeftX`, `Pad.RightY`, `Pad.LeftTrigger`) to an analog value from -1 to 1; it stays until `t:release(control)` or `t:axis(control, 0)`.
- `t:pad(index)`: later `Pad.*` controls go to gamepad `index` (0..3, default 0), so `input.gamepad_button(name, pad)` and local multiplayer can be tested; a control held on one pad stays there, and `t:release` releases it on the current pad.
- `t:touch(id, x, y, pressure = 1)`: puts finger `id` (a whole number) down at a window-normalised position (0..1), or moves it, keeping its place in `input.touch(i)`; `t:lift(id)` takes it away. `t:tap(x, y, frames = 1)` puts a new finger down for that many frames. Fingers change from the next frame.
- `t:mouse_to(x, y)`, `t:mouse_by(dx, dy)`: move the mouse to a window position or by an offset in pixels, so `input.mouse_position()` and `input.mouse_delta()` see it; `t:scroll(notches)` turns the wheel and `t:type(text)` types UTF-8 text (`input.text()`, UI text fields) for one frame. `t:compose(text, cursor?)` sets what an IME is composing (`input.composition()`, drawn in the edited field) until the next `t:compose`, with the cursor a byte offset that defaults to the end. `t:compose("")` ends it.
- `t:log(...)`: adds a line to the case's output (shown with failures, in the Test Runner and in JUnit `system-out`).
- `t.frame`, `t.time`: frames and game seconds since the case started.

Failures and Luau errors report the file and line where they happened (`tests/player.test.luau:12`), including errors raised inside your game scripts during the case. A runtime error raised by any game script while a case runs (in `start`, `update`, `fixed_update` or an event handler) fails the case with "N script error(s) during the case" and the script's file and line, even when the case itself would pass; use `t:expect_error` or `T.allow_script_errors` for errors you provoke on purpose.

