# Animation controllers (`.vanim`)

Animation controllers are the part of an engine where everything is a state machine and every state
machine eventually grows a state called Fall_Recover_Final_v2. This page tries to keep yours tidy.

An animation controller is a state machine that decides which clips an `Animator` plays and how they blend. States play one clip or a blend space of clips; transitions move between states when parameter conditions hold, with a cross-fade. Scripts set the parameters (`speed`, `grounded`, `jump`, ...) and the controller does the rest. Decision record: ADR-0068 in [TECHNOLOGY_DECISIONS.md](TECHNOLOGY_DECISIONS.md).

Point an `Animator` at a controller with its `controller` field (a path relative to `assets/`, for example `anim/player.vanim`). The controller names clips; they resolve against the Animator's model when it plays, so one controller can drive every model with clips of those names. While a controller is set, the Animator's `clip` field shows the current state, and writing a state name to it (or calling `play`) enters that state.

The 3D and Multiplayer templates ship a complete example, `assets/anim/characters/gamut_locomotion.vanim`, shared by both starter mannequins ([CHARACTERS.md](CHARACTERS.md)): a `Locomotion` blend of Idle/Walk/Run by `speed`, a one-shot `Jump` that hands over to a looping `Fall` while `grounded` is false, a `Land` one-shot on touch-down and an `Interact` one-shot from the `interact` trigger. The characters carry 41 clips in all (strafes, sprint, starts and stops, turns, crouch, actions, grip poses and five facial clips; the full list is in [CHARACTERS.md](CHARACTERS.md)), so a project's own controller can use more than the template's seven.

## File format

```json
{
  "version": 1,
  "parameters": [
    { "name": "speed", "type": "float" },
    { "name": "grounded", "type": "bool", "default": true },
    { "name": "jump", "type": "trigger" }
  ],
  "default_state": "Locomotion",
  "states": [
    { "name": "Locomotion", "blend1d": { "parameter": "speed",
        "points": [ { "clip": "Idle", "at": 0 }, { "clip": "Walk", "at": 1.6 }, { "clip": "Run", "at": 5 } ] } },
    { "name": "Jump", "clip": "Jump", "loop": false }
  ],
  "transitions": [
    { "from": "*", "to": "Jump", "duration": 0.1, "conditions": [ { "parameter": "jump" } ] },
    { "from": "Jump", "to": "Locomotion", "duration": 0.2, "exit_time": 0.7,
      "conditions": [ { "parameter": "grounded", "op": "true" } ] }
  ]
}
```

### Parameters

| Field | Meaning |
|---|---|
| `name` | Unique name used by blend spaces, conditions and scripts. |
| `type` | `float` (default), `int` (rounded when set), `bool`, or `trigger` (set until a transition that tests it fires, then cleared). |
| `default` | Starting value: a number, or `true`/`false` for bool and trigger. |

Parameter values are runtime state: they are not saved with the scene, and a loaded scene starts every controller with its defaults. Hot reloading a controller keeps values whose names and types still exist.

### States

| Field | Meaning |
|---|---|
| `name` | Unique state name (`*` is reserved). |
| `clip` | Plays one clip. |
| `blend1d` | `{ "parameter": "<float or int>", "points": [ { "clip", "at", "speed"? } ] }`. Weights are linear between the two thresholds around the parameter and clamp at the ends. Thresholds must be distinct. |
| `blend2d` | `{ "x": "<param>", "y": "<param>", "points": [ { "clip", "at": [x, y], "speed"? } ] }`. Gradient-band weights (see below). |
| `speed` | Playback rate of the state (default 1, must be ≥ 0). The Animator's `speed` multiplies it. |
| `speed_parameter` | Optional float/int parameter multiplied into the rate (for example a walk cycle that speeds up with movement). |
| `loop` | `true` loops; `false` holds the last frame and marks the state finished. When left out, a `clip` state takes the clip's own loop flag from its model's import settings (Loop or Once) and otherwise loops; blend states loop. |
| `graph` | `[x, y]`: where Studio's controller graph draws the state. Editor layout only, ignored by the game. States without it are laid out on a grid. A machine can also carry `"any_state_graph": [x, y]` for its Any State node. |
| `root_motion` | `true` makes the state move the character instead of animating its root node in place (see Root motion). Default `false`. |

A state needs exactly one of `clip`, `blend1d` or `blend2d`. Blend spaces are phase-synced: every clip in the space plays at the same normalized time, and one cycle lasts the weighted sum of the clips' durations (each divided by its point `speed`), so a walk and a run blended together keep their footfalls aligned.

That holds only when every clip plants its feet at the same fraction of its cycle. When they do not (a walk starting on the left contact, a run exported from the passing pose), add `"sync_markers": true` to the blend state (the **Sync Markers** checkbox in the controller editor) and give the clips markers with the same names, from the clip or the controller's `markers` list:

```json
"markers": [ { "clip": "Walk", "name": "foot_l", "at": 0.0 }, { "clip": "Walk", "name": "foot_r", "at": 0.5 },
             { "clip": "Run",  "name": "foot_l", "at": 0.3 }, { "clip": "Run",  "name": "foot_r", "at": 0.7 } ],
"states": [ { "name": "Move", "sync_markers": true, "blend1d": { "parameter": "speed",
              "points": [ { "clip": "Walk", "at": 0 }, { "clip": "Run", "at": 1 } ] } } ]
```

The clips then line up by those markers: while the walk goes from `foot_l` to `foot_r`, the run goes from its own `foot_l` to its own `foot_r`, and that stretch lasts the weighted time both clips take for it. Markers count as shared when every clip of the blend has them the same number of times and in the same cyclic order; others still fire events but do not steer the sync. If nothing matches (or a clip is missing), the state logs a warning and blends by phase. Root motion and events follow the synced clips. With sync on, a transition's `exit_time` and `offset` measure the blend's marker cycle, which starts where the first point's clip starts.

A blend with `"loop": false` syncs by markers the same way, once. Every clip's first and last frame already line up, so a marker sitting on either one is ignored. The others split the single pass into stretches, and the state finishes on every clip's last frame together. A one-shot jump blended from a short and a long take, for example, leaves the ground in both at its `takeoff` marker.

A single-clip state can turn on `sync_markers` too. It has no blend to sync, but a cross-fade between two states that both have sync markers lines them up: the destination starts at the same place between its markers as the source was (from `foot_l` 70% of the way to `foot_r` in the walk to the same spot in the run, preferring the stretch with the same marker names), and while the fade runs the old state follows the new one by markers instead of its own clock, so both feet stay planted together. A transition with a non-zero `offset` starts at that offset as before, and a state without the flag is not moved. The destination keeps its own speed; only the old state is steered.

### Transitions

| Field | Meaning |
|---|---|
| `from` | Source state, or `*` for any state. Any-state transitions are checked first, then the current state's, each in file order; the first that can fire wins (one per frame). |
| `to` | Destination state. |
| `duration` | Cross-fade in seconds (default 0.2; 0 cuts). |
| `blend` | `crossfade` (default) samples both states and blends them over `duration`. `inertial` switches to the destination at once and decays the difference from the old motion over `duration` (see [Inertialized transitions](#inertialized-transitions)). Base layer only. |
| `exit_time` | Optional normalized time of the source state (1 = one cycle). On looping states an exit time below 1 is checked every cycle on the frame that point is crossed; otherwise it holds once reached, and the conditions may become true later. Non-looping states cannot use an exit time above 1. |
| `offset` | Normalized start time in the destination state, 0-1 (default 0). |
| `allow_self` | Any-state transitions only: may restart the state they lead to. Otherwise an any-state transition never re-enters the current state. |
| `conditions` | All must hold. `{ "parameter", "op", "value" }` with `op` `true`/`false` for bools, `trigger` for triggers (the default for both), and `>`, `>=`, `<`, `<=`, `==`, `!=` with a `value` for float/int parameters. |

A transition without conditions must have an `exit_time`, and an any-state transition must have at least one condition. A transition that fires during a cross-fade freezes the current blended pose and fades from that snapshot into the new state, so interruptions never pop.

### Blend space weights

1D: for thresholds \(t_i < t_{i+1}\) around the parameter value \(x\), the weights are \(1 - f\) and \(f\) with \(f = (x - t_i)/(t_{i+1} - t_i)\).

2D: gradient-band interpolation in Cartesian space (Johansen 2009, sec. 6.3). For point \(p_i\) and sample \(p\):
\[ h_i = \max\Big(0,\ \min_{j \ne i} \Big(1 - \frac{(p - p_i)\cdot(p_j - p_i)}{\lVert p_j - p_i \rVert^2}\Big)\Big), \qquad w_i = h_i / \textstyle\sum_k h_k. \]
Each point gets the full weight at its own position, weights change smoothly, and they sum to 1 everywhere (outside the points too). Coincident points share their weight.

Poses blend as weighted sums of translation and scale and a sign-aligned, renormalized sum of rotations.

### Root motion

Clips that travel (a lunge, a dodge roll, a walk authored moving forward) can move the character by exactly the distance the animation covers instead of sliding by script. Mark the state `"root_motion": true` and, if the moving node is not the model's first root node, name it with a top-level `"root_node": "Hips"`.

While a root-motion state plays, that node's horizontal (X/Z) travel and its turn about the vertical axis are removed from the pose (it stays at its position and heading at the start of the clip) and applied to the Animator's own entity instead, in its parent's space and scaled by its transform. Vertical motion (bobbing, a jump arc) stays in the pose. Loops keep moving forward across the wrap, blend spaces blend the travel with their weights, and a cross-fade blends the travel of both states. States without `root_motion` keep animating the root in place.

When the Animator sits on a child of a physics character (the 3D template's `Robot` under `Player`), moving the child would separate it from its collider. Untick `apply_root_motion` on the Animator and let the player script apply the motion through the character controller:

```lua
-- Animation runs once per frame, character moves in fixed updates: turn the frame's travel into
-- a velocity and keep using it until the next frame.
function Player:update(dt)
    local m = self.robot:root_motion()          -- world-space travel of the latest animation update
    self.root_velocity = (m.active and dt > 0) and m.position / dt or nil
end

function Player:fixed_update(dt)
    if self.root_velocity then self.entity:move_character(self.root_velocity) end
end
```

`entity:root_motion()` returns `{active, applied, position, yaw}`; `active` is false when no root-motion state contributed. A full 360° turn inside one clip cannot be represented (each cycle's turn is taken as the shortest angle).

### Markers and events

A marker is a named point in a clip: a footstep, the frame a sword hits, the moment a hand lets go. Each time playback passes a marker, the Animator reports an animation event for that update, and scripts read it with `entity:anim_events()`.

Markers come from two places. A `Clip` can carry its own `markers` (C++, procedural clips, retargeted clips keep them). A controller can also add markers by clip name:

```json
"markers": [
  { "clip": "Walk", "name": "foot_l", "at": 0.0 },
  { "clip": "Walk", "name": "foot_r", "at": 0.5 },
  { "clip": "Attack", "name": "hit", "time": 0.32 }
]
```

| Key | Meaning |
| --- | --- |
| `clip` | Clip name. The marker applies wherever the controller (or one of its layers) plays that clip. |
| `name` | Event name, 1 to 256 bytes. Several markers may share a name. |
| `at` / `time` | Position: `at` is normalized (0 to 1 of the clip), `time` is seconds (clamped to the clip). Give exactly one. |

Layers use the controller's markers and cannot declare their own. Rules:

- A marker fires on the update whose playback passes it. A marker at the start fires when the clip or state starts (also when a transition enters it at that offset). On a loop, the end of the clip is the same point as the start of the next cycle.
- A long update (a slow frame, or simulation LOD catching up) fires each marker at most once, and a marker name fires at most once per layer per update; if two states pass it in the same update, the one with the higher weight is kept. So a cross-fade between two walk cycles does not play two footsteps.
- By default a blend space fires only the markers of its highest-weight clip, so a walk/run blend plays one footstep per foot. Put the same marker names on every clip of a locomotion blend. A state's `"events"` changes this: `"all"` fires the markers of every clip with weight, each at the state weight times that clip's blend weight (a breath on the run, a scabbard knock on the walk), and `"none"` silences the state. Names the clips share still fire once per update, the heavier one, so on a synced blend `"all"` does not double the footsteps. On a blend synced only by phase it does when the clips plant at different phases. Studio shows this as **Marker Events** in the state inspector.
- Events from the state fading out keep firing at their weight in the pose. `weight` is the state's cross-fade weight times the layer weight.
- Paused Animators fire nothing. Backward playback fires markers in reverse order.
- An Animator that simulation LOD skips this frame reports no events; the frame that catches up fires what was passed.

```lua
function Player:update(dt)
    for _, ev in ipairs(self.robot:anim_events()) do
        if (ev.name == "foot_l" or ev.name == "foot_r") and ev.weight >= 0.5 then
            audio.play("sfx/step.wav", { position = self.entity.world_position })
        end
    end
end
```

Each event is `{name, clip, state, layer, weight, time}`. `state` and `layer` are empty in plain clip mode and on the base layer, and `time` is the marker's time in its clip in seconds. In C++, `AnimationSystem::events(scene, entity)` returns the same list as `AnimationEvent`s, and `AnimationStats::events` counts the events fired in the latest update. Each Animator keeps at most 64 events per update.

## Errors

`gamut check` and `gamut export` parse every `.vanim` and fail on the first problem in each, naming its element (`transitions[2].conditions[0]: unknown parameter "speeed"`). `gamut check` also warns when a controller names a clip the Animator's model lacks, or takes root motion from a node it lacks. At run time a controller that fails to load is logged once and the Animator falls back to playing its `clip` directly; a missing clip is logged once and contributes the rest pose.

## Runtime API

C++ (`gamut/animation/animation.hpp`): `AnimationSystem::set_parameter`, `set_trigger`, `reset_trigger`, `parameter`, `controller_status` (state, previous state, fade progress, parameter values, current clip weights), `play` (enters a state by name), `status` (`controlled`, `state`, `normalized_time`), `add_controller`, `reload_controllers` `update_entity(scene, entity, dt)` (advances one Animator only; the editor preview uses it) and `root_motion(scene, entity)` (`RootMotion{active, position, yaw, applied}` of the latest update). `ControllerStatus` lists `root_motion_states` and the resolved `root_node`. Hosts give `AnimationSettings::controllers` a loader; `animation::directory_loader(assets_root)` reads from the project's assets folder.

Luau (on an entity with an `Animator`; all return `false`/`nil` until the animation system has run on the scene and the controller loaded):

| Call | Result |
| --- | --- |
| `entity:set_anim_param(name, value)` | `true` when set. `value` is a number or boolean; `int` parameters round, `bool` and `trigger` treat non-zero as true. |
| `entity:anim_param(name)` | The value: a number for `float`/`int`, a boolean for `bool`/`trigger`, `nil` when there is no such parameter. |
| `entity:anim_trigger(name)` / `entity:reset_anim_trigger(name)` | Sets or clears a trigger (`false` for non-trigger parameters). The transition that fires on it consumes it. |
| `entity:anim_state()` | The current state's name, or `nil`. |
| `entity:anim_controller()` | `{valid, controller, error, state, previous_state, normalized_time, blend, states, parameters = {name = value}, types = {name = "float"\|"int"\|"bool"\|"trigger"}, weights = {{clip, weight, missing}}}` |
| `entity:anim_events()` | `{{name, clip, state, layer, weight, time}}`: the markers the latest update passed (see Markers and events). |
| `entity:root_motion()` | `{active, applied, position, yaw}`: world-space travel and turn of the latest update of a root-motion state (see Root motion). |
| `entity:play_animation(state, fade?)` | With a controller, jumps to a state by name. |
| `entity:animation()` | Also reports `controlled`, `state` and `normalized_time`. |

```lua
function Player:update(dt)
    local speed = vector.magnitude(self.entity:character_state().velocity * vector.create(1, 0, 1))
    self.entity:set_anim_param("speed", speed)
    self.entity:set_anim_param("grounded", self.entity:character_state().grounded)
    if input.action_pressed("jump") then self.entity:anim_trigger("jump") end
end
```

Visual scripts have matching nodes in the Animation category: Play Animation, Set Anim Parameter, Fire Anim Trigger, Anim State and Get Anim Parameter.

## Inertialized transitions

An inertial transition (`"blend": "inertial"`) samples only the destination state. When it fires, the animator compares the destination's first pose with the last two output poses and keeps the difference per joint, translation and rotation, with its velocity. That offset is decayed by a critically damped spring with a half-life of 0.2 x `duration`, so the character carries the old motion's momentum into the new one instead of easing out of it. Bollo's GDC 2018 talk on Gears of War and Unreal's Inertialization node use the same idea.

```json
{ "from": "run", "to": "stop", "duration": 0.25, "blend": "inertial",
  "conditions": [{ "parameter": "speed", "op": "<", "value": 0.1 }] }
```

- It costs one state sample instead of two, so it is cheaper than a cross-fade.
- Interrupting it starts a new inertial blend from the current output; nothing pops.
- Keep durations short (0.1-0.3 s). Long durations between very different poses can overshoot slightly.
- Layers cannot use it; a layer transition with `"blend": "inertial"` is a load error.
- `Animator` status shows the blend progress and the previous state as `name (inertial)`.

## Layers

`"layers"` adds state machines on top of the controller's own (the base layer). Each layer shares the controller's parameters and is applied in order after the base, before inverse kinematics.

```json
"layers": [
  { "name": "UpperBody", "mask": ["Spine"], "weight_parameter": "aiming",
    "default_state": "None",
    "states": [ { "name": "None" }, { "name": "Shoot", "clip": "Shoot", "loop": false } ],
    "transitions": [
      { "from": "None", "to": "Shoot", "duration": 0.1, "conditions": [ { "parameter": "fire" } ] },
      { "from": "Shoot", "to": "None", "duration": 0.2, "exit_time": 1 } ] },
  { "name": "Breathing", "blend": "additive", "weight": 0.6,
    "states": [ { "name": "Breathe", "clip": "Breathe" } ] }
]
```

| Field | Meaning |
| --- | --- |
| `name` | Unique layer name (scripts set weights by it) |
| `weight` | 0..1, default 1; `entity:set_anim_layer_weight(name, w)` changes it at run time |
| `weight_parameter` | Optional float/int parameter, clamped to 0..1, multiplied into the weight |
| `blend` | `override` (default): replaces the masked nodes the layer's clips animate. `additive`: adds the layer clip's change from its reference pose |
| `reference` | Additive only: `first_frame` (default; each state's pose at normalized time 0) or `rest` (the model's rest pose) |
| `mask` | Node names; each includes its descendants. Empty or absent (and no `mask_weights`): every node |
| `mask_weights` | Weighted mask: `{ "Spine": 0.3, "Chest": 0.6, "Neck": 1 }` gives each listed subtree that share of the layer weight, so an aim layer can turn the lower spine a little and the chest fully. With no `mask`, the weighted names are the mask. A node may appear in only one of `mask`, `exclude` and `mask_weights` |
| `exclude` | Node names whose subtrees the layer never touches. The nearest listed ancestor decides, so `"mask": ["Spine"], "exclude": ["LeftArm"]` covers the spine and right arm |
| `sync` | `true`: the layer's looping states take the base layer's normalized time instead of their own, so a limp or carry upper-body cycle stays in step with locomotion at any speed. One-shot states keep their own clock |
| `default_state`, `states`, `transitions` | As at the top level. A layer state with no `clip` or blend space is empty: the layer has no influence while it is there, and fades out of and into it blend with the base pose |

Layers cannot declare parameters, nested layers, `root_node` or root-motion states; errors name the element (`layers[0].transitions[1]: unknown state "Shot"`). A trigger consumed by any layer's transition is consumed for all. Nodes outside the mask, and nodes the layer's clips do not animate, keep the pose from the layers below. `gamut check` checks layer clips like the base layer's. Unknown mask node names are logged once and ignored. The Studio Animation window's Layers section shows each layer's state, a weight slider and its mask with the weight of every listed bone.

Luau: `entity:set_anim_layer_weight(name, weight)` → `true` when the layer exists, `entity:anim_layer_weight(name)` → number or `nil`, and `entity:anim_controller().layers` → `{{name, blend, weight, effective_weight, state, previous_state, normalized_time, blend_progress}}`. Visual scripts: Set Anim Layer Weight. C++: `AnimationSystem::set_layer_weight`, `layer_weight`, `ControllerStatus::layers`.

## Twist drivers

A controller can list twist drivers after its layers. Each makes a twist joint take a
share of another joint's roll about the twist joint's bone axis, so skin weighted across a
forearm twist bone keeps its volume when a clip rolls the wrist instead of collapsing at the
wrist ("candy wrapper"):

```json
"twist": [
  { "joint": "LowerArmTwist.L", "source": "Hand.L", "weight": 0.5 },
  { "joint": "LowerArmTwist.R", "source": "Hand.R", "weight": 0.5 }
]
```

- `source` is a sibling of `joint` (the twist the sibling's rotation adds in the shared parent's
  frame, about the sibling's rest offset: the forearm case) or its parent (the parent's twist
  relative to its own rest, about the joint's rest offset; negative weights counter-rotate).
- `weight` is from -1 to 1 (default 0.5). Only the twist part counts (swing-twist decomposition);
  bends of the source do not move the twist joint.
- Drivers run after the layers and before IK, multiply the twist joint's own pose, and are
  skipped for models without the named joints, so one controller serves skeletons with and
  without twist bones. The starter characters' shared controller drives both forearm twist
  joints at 0.5.

## Skinning methods

`SkinnedMeshComponent::method` picks how joints blend on each vertex:

- `linear` (default): linear blend skinning. Cheapest; twisted forearms collapse past about
  120 degrees of roll and bent elbows and knees lose some volume.
- `dual_quaternion`: dual quaternion skinning. Keeps the width of twisted limbs and the volume
  of bent joints; slight bulging on the outside of sharp bends; scale is blended per joint.

Both run in every skinned vertex shader (lit, depth, shadow, motion vectors) from the same
64-byte palette entry, so switching needs no reimport. `render/skinning.hpp` also has
`skin_vertices` (the CPU skinner used for fallbacks and diagnostics), `analyze_skin_weights`,
`normalize_skin_weights`, `limit_skin_influences`, `weight_heatmap_colors` and
`measure_deformation` (volume, triangle area extremes, collapsed and flipped triangles).

Measured: a tube twisted 170 degrees keeps 100% of its mid width with
DQS against 9% with LBS (3 px against 14 px wide on screen); Mannequin M's body in an extreme pose has 4
collapsed triangles with DQS against 22 with LBS.

## Extending skeletons

`assets/skeleton.hpp` edits cooked skeletons without breaking what already uses them:
`describe_skeleton` lists bones with inferred roles, `apply_skeleton_edits` adds, renames,
reparents and removes bones (transactionally), and `check_skeleton_compatibility` compares the
result with the original. Rules:

- Added bones are appended: every existing node and joint index stays valid. A deforming bone can
  take a share of a parent's weights (`weights_from`, `weight_share`, `weight_start/end` along the
  parent bone), except on vertices already using four influences.
- Reparenting keeps the bone's world rest transform and re-bakes its clip channels.
- Removing a bone hands its weights to the nearest ancestor joint (or a named one) and keeps its
  skin slot (`compact_joints` renumbers instead, which the compatibility check reports).
- Moving (`"op": "move"`) sets the rest translation, rotation and scale of a socket, IK
  target, pole or helper. A node that deforms, carries a deforming joint or carries meshes is
  refused; a clip that animates the node is reported because it overrides the new rest transform.
- The 21 core starter joints are protected by passing them as `protected_bones`; `force` overrides.

A `SkeletonMigration` is a versioned JSON list of edits (`"format": "gamut.skeleton_migration"`)
that names the layout hash it applies to and refuses any other skeleton:

```json
{ "format": "gamut.skeleton_migration", "profile": "GamutHumanoid", "from_version": 1, "to_version": 2,
  "requires_layout": "9f3c...", "edits": [
    { "op": "add", "bone": "ForeArmRoll.R", "parent": "LowerArm.R", "translation": [0, 0.12, 0],
      "weights_from": "LowerArm.R", "weight_share": 0.5, "weight_start": 0.2, "weight_end": 1 },
    { "op": "add", "bone": "IK.Hand.R", "parent": "Hips", "deform": false } ] }
```

Using migrations:

- Import: list migration files in the model's `.meta` settings, relative to the model:
  `"skeleton_migrations": ["mannequin_m.glb.rig2.vrig"]`. They are applied in order after every import
  (the source file is never modified); editing one re-imports the model, and a file written for
  another layout fails the import with its name in the error.
- Studio: select a character and open the Inspector's "Skeleton and skinning" card: the bone list
  with roles, joints and weighted vertex counts, the skinning method (one undo step), a
  deformation check (collapsed triangles with each method for a chosen roll and bend) and "Add
  child bone", which writes the next `.vrig` migration next to the model and re-imports it.
- Studio viewport: View > Bones draws the selected character's bones from each bone to
  its parent in the current pose (sockets yellow with a cross, IK targets and poles cyan,
  mechanical orange, face pink, secondary green, the card's selected bone white); View > Skin
  Weights draws the selected bone's weights as blue-to-red ticks on the CPU-skinned vertices
  (at most 4,000). The card's Pose section rotates the selected bone on top of its rest pose
  (one undo step each) and Reset pose restores every bone. For a socket, IK target or helper,
  "Save transform to model" writes its scene transform as a `move` edit in the next `.vrig`;
  moving a deforming joint is refused because it would change the bind pose.
- CLI: `gamut skeleton <model|mannequin_m> [--migration a.vrig,b.vrig] [--deformation] [--json]`
  prints the bone tree, applies migrations and reports compatibility (exit 1 when broken).

## Reference rigs

`assets/reference_rigs.hpp` builds test rigs in code: `make_reference_rig(ReferenceRig::Quadruped)` (a 38-joint creature with a seven-joint tail, jaw, ears, four legs and a jiggle belly; clips Walk, Sit, Shake) and `ReferenceRig::Mech` (a 13-joint loader whose parts are each rigid on one joint; clips Work, Spin). `complex_humanoid_extension()` returns the 19 bone edits that turn a starter mannequin into a more complex humanoid without changing existing deformation. `gamut skeleton quadruped --deformation` inspects them like any model.

They are what the deformation tests run on. `gpu_rig_deformation_tests` draws each pose GPU-skinned with linear and dual quaternion palettes and compares the image with the same pose skinned on the CPU and drawn as a static mesh; on Vulkan and GLES the images match pixel for pixel. Measured on them:

| Case | Linear blend | Dual quaternion |
|---|---|---|
| Quadruped Walk / Shake, worst volume change | 0.05% / 0.44% | 0.008% / 0.14% |
| Quadruped Sit (knees bent ~125 degrees), collapsed triangles | 0 | 2 |
| Tail rolled 120 degrees per joint, neck turned, leg twisted: collapsed triangles | 2 | 0 |
| Mech, any pose: triangle area change | 0 | 0 |

So neither method wins everywhere: use dual quaternions where limbs twist (forearms, tails, necks) and linear blend, or corrective shapes, where joints bend hard.

## Inverse kinematics

An `IKConstraint` component on the end of a chain (a hand, foot or head) bends its ancestors toward a target after the clips and controller have been sampled, every frame, before transforms propagate.

| Field | Meaning |
| --- | --- |
| `solver` | `two_bone` (parent and grandparent, analytic: arms, legs), `chain` (`chain_length` ancestors, FABRIK: tails, spines, tentacles) or `look_at` (rotates this entity so `aim_axis` points at the target, at most `max_angle`) |
| `enabled`, `weight` | Off, or a 0..1 blend with the animated pose |
| `target` / `target_position` | An entity to follow, otherwise a world position |
| `pole` | Optional entity the middle joint bends toward (two_bone) |
| `match_rotation` | Also copy the target entity's rotation to the end |
| `iterations`, `tolerance` | FABRIK limits |
| `max_bend` | Chain: largest bend at each joint in degrees (a cone around the bone before it; the first bone around its animated direction). 180 = free. Stops tails and spines folding back on themselves; limited chains may miss a target outside the cones and converge more slowly |
| `max_extension` | Two-bone reach fraction (0.999 avoids a locked straight knee) |
| `max_twist`, `twist_share` | Two-bone or chain with `match_rotation`: the end joint's twist about its bone is limited to `max_twist` degrees (180 = free), and `twist_share` of it is given to the bones above so wrists do not candy-wrap. Two-bone gives it to the middle bone. A chain gives the bone just above the end the full share and each higher bone a linearly smaller part, with none for the top bone, so a tail or tentacle that matches a target's roll twists along its length. The IK rig uses 120 degrees and 0.5 on hands |
| `twist_limits` | `(joint, degrees)` keys from the top of the chain, read like `joint_limits`: the most of that shared twist each joint above the end may take. A stiff shoulder or neck can sit next to a forearm that turns freely; the twist a capped joint does not take stays with the end joint. Empty means no caps. |

Unreachable targets stretch the chain straight toward them. Chains are solved parents first, so a spine chain can feed an arm's two-bone constraint.

Visual scripts: Set IK Target. Luau: `entity:set_ik_target(vector | entity | nil, weight?)` (nil disables) and `entity:ik_state()` → `{enabled, weight, solver, target, reached}`. The fields are also settable through `entity:set("IKConstraint", field, value)`.

### Full-body IK

A `FullBodyIK` component on the hips lets the body help the limbs. Before the limbs solve, the hips move toward any hand target that is out of reach, by the distance the arm falls short (`hips_weight`, at most `max_hips_offset` metres). Leg constraints, limbs whose top joint is a direct child of the hips, keep their targets in reach when `pin_feet` is on, so the character crouches or leans instead of lifting a planted foot. Whatever the hips cannot close, the spine leans for (`spine_weight`, at most `max_spine_angle` degrees shared over the joints from the hips' child to the joint the arms hang from, skipping a clavicle). Hips, balance and spine are solved together over `iterations` passes (ADR-2500): each pass measures the shoulders where the last lean put them, so the two share a far reach instead of the spine only getting what one hips move left. With `balance` above 0 the hips also move back so the body's centre of mass (estimated from its bone lengths, with reaching arms pointing at their targets) stays within `balance_margin` of the planted feet: reaching far forward then pushes the hips back and leans the spine further, as a person balances, and a target too far to reach without falling stays out of reach. Add IK Rig puts one on the joint the hands and feet share. The motion is undone each frame before foot placement runs, so it never accumulates on rigs nothing re-animates.

| Field | Meaning |
| --- | --- |
| `enabled`, `weight` | Off, or a 0..1 scale of all body motion |
| `hips_weight`, `max_hips_offset` | Share of an arm's shortfall the hips close, and the most they move (m) |
| `spine_weight`, `max_spine_angle` | Share of the remaining shortfall the spine lean closes, and its largest angle |
| `pin_feet` | Planted feet limit the hips |
| `iterations` | Passes that solve hips, balance and spine together (1 = one hips move, then the spine) |
| `balance`, `balance_margin` | Share of the centre of mass's overhang past the planted feet the hips move back (0 = off), and how far past the feet's outline it may go (m) |
| `stepping`, `step_trigger`, `step_duration`, `step_height`, `max_step` | Feet stay planted in the world and step one at a time along an arc when their targets move more than `step_trigger` metres (the character walked) or the body still leans past them after the hips and spine moved (a far reach; the catch step is at most `max_step` metres). Runs from the animation system's update, which knows the frame time; `apply_ik` without a frame time leaves the feet on their targets (ADR-2508) |

```lua
-- Hand-made ground contact (for full foot placement use the FootPlacement component).
function Feet:update(dt)
    for _, foot in self.feet do
        local p = foot.world_position
        local hit = physics.raycast(p + vector.create(0, 0.5, 0), vector.create(0, -1, 0), 1.2)
        foot:set_ik_target(hit and hit.point or nil)
    end
end
```

## Foot placement and foot locking

`FootPlacement` on a character root and `FootContact` on each foot bone (each with a `two_bone` `IKConstraint` that has no target entity) plant the feet on the ground under them and stop planted feet from sliding. Studio: select a character and press Add Foot Placement on the Inspector's "Feet on the ground" card, or run "Entity: Add Foot Placement"; code: `animation::make_humanoid_foot_placement(scene, root)` (finds the Hips/Pelvis bone and both feet; returns the number of feet).

| `FootPlacement` field | Meaning |
| --- | --- |
| `pelvis` | Bone lowered so the lower foot reaches (nil = never move the body) |
| `probe_up`, `probe_down` | The ray starts this far above the animated foot and reaches this far below it |
| `max_pelvis_drop` | Largest pelvis drop in metres |
| `smoothing` | 1/s, how fast corrections follow the ground (0 = instant) |
| `align_to_ground`, `max_slope` | Tilt feet to the ground normal, at most this many degrees |
| `lock_feet`, `lock_speed`, `lock_height`, `release_distance` | Foot locking: a foot slower than `lock_speed` m/s within `lock_height` of its rest height stays where it planted until it lifts or is `release_distance` away from the animated foot |
| `mask` | Physics layers that count as ground |

`FootContact.lock` off lets a foot follow the ground without planting (a dragging foot, a tail tip). The ground comes from `AnimationSettings::ground`; the player, CLI and Studio play mode pass `runtime::physics_ground_probe(physics)`, which ignores the character's own bodies. With no probe (edit mode) the pose is unchanged. `AnimationStats::feet` reports characters, feet, grounded, locked and invalid (FootContact without a usable two-bone IK). View > IK and Foot Placement draws IK chains, targets, probe rays and ground points.

## Retargeting

Set an Animator's `clip_source` to another model to play that model's clips on this one. The clips are converted once, the first time they are needed, and merged with the model's own clips; a clip the model already has keeps the model's version. Controllers, `play_animation` and the Animation window use the merged list.

Bones are matched by name: exact names first, then names compared without a namespace prefix (`mixamorig:`, `Armature|`), case, underscores, dots, dashes or spaces, so `mixamorig:Left_Arm` drives `LeftArm`. For every matched bone the clip's change of world-space rotation from the rest pose is applied to the target bone's own rest, so rigs whose bones point along different axes, or that sit under an extra rotated `Armature` node, still move the same way. Only the root bone (the first matched bone whose source moves) is translated, with its travel scaled by the ratio of the two rigs' root heights; every other bone keeps the target's own lengths. Bones with no match keep their rest pose.

When names do not line up, give the Animator an explicit `bone_map`: `"Target=Source"` pairs separated by `;`, such as `"Pelvis=mixamorig:Hips; Chest=mixamorig:Spine2"`. Listed bones take their source bone before name matching, and a source name the clip source does not have (for example `-`) leaves that bone unmapped. In Studio, open the Animation window's Retargeting section to pick the clip source, see how many bones match, and choose a source bone for any model bone; each change is undoable.

The [Gamut Library](../library/README.md) ships 302 CC0 clips on the Gamut humanoid skeleton in five GLB packs (interaction and doors, reactions, combat, locomotion, emotes); install one from the Asset Store and use it as a `clip_source`.

Rest poses should be similar (both T-pose or both A-pose); there is no automatic pose correction and no IK for foot contact (add an `IKConstraint`). `gamut check` warns when no bone of the clip source matches the model. C++: `gamut/animation/retarget.hpp` (`map_bones`, `retarget_clip`, `retarget_set`, `RetargetOptions::bone_map` for explicit mappings).

## Clip keys

Imported skeletal clips can carry bone key layers: keyed offsets added to one bone's animated local pose, saved in the model's `.meta` clip list and baked into the clip on every import. A key has a time, a translation (metres, parent space, added) and a rotation (pitch, yaw, roll in degrees, applied after the clip's own rotation). Offsets are linear between keys and hold before the first and after the last.

```json
"clips": [{"source": "Walk", "name": "Walk", "layers": [
  {"bone": "Head", "keys": [{"time": 0.0}, {"time": 0.4, "rotation": [0, 20, 0]}]}]}]
```

In Studio, the Animation window's Clip Keys section shows a dopesheet for one bone of one clip of the Animator's clip source (else its model): the clip's own keys on top, layer keys below. Set the time by clicking the strip or the slider, enter a move and turn, and press Set Key; Delete Key removes the key under the time line. Changes stay pending until Apply re-imports the model (Discard drops them). The bone's channels get keys at the union of the clip's and the layer's key times; step channels stay step and cubic-spline channels become linear.

## Morph targets

glTF morph targets (blend shapes) import with their names (`mesh.extras.targetNames`, else `target0`, `target1`, …), default weights (`mesh.weights`, overridden per node by `node.weights`) and `weights` animation channels. Position and normal deltas are applied; tangent deltas are ignored.

Animated weights blend like bones: each target becomes a weight node named `<node>/<target>` under its mesh node, so cross-fades, blend spaces, override and additive layers, and masks that include the mesh node all mix morph weights too. The Animator writes them into a `MorphWeights` component on the mesh node's entity. The renderer applies morph targets on the CPU and uploads a morphed copy only of primitives whose weighted targets move vertices: a glTF mesh's targets are shared by all its primitives, so on the starter mannequins only the visor primitive (6,559 vertices) is morphed for a face expression, not the body and armour. Weights are not clamped (glTF allows negative and above-1 values).

Set weights from code by name or index. They persist until an animation that animates that target overwrites them:

```lua
local face = scene.find("Head")
print(table.concat(face:morph_targets(), ", "))  -- "Smile, Blink, JawOpen"
face:set_morph_weight("Smile", 0.8)
face:set_morph_weight(2, 1.0)                    -- 1-based index: Blink
local open = face:morph_weight("JawOpen")         -- number, or nil for an unknown target
```

Visual scripts: Set Morph Weight. C++: `AnimationSystem::morph_targets`, `set_morph_weight`, `morph_weight` (0-based index or name), `render::apply_morphs`. Morphing runs on the CPU for each entity whose weights are not all zero and uploads a new vertex copy only when the weights change; keep morphing to faces and hero props rather than crowds (see KNOWN_LIMITATIONS).

## Lip sync

Type a line and a character says it. Add a **LipSync** component to the character root, or call `speak` from a script:

```lua
local hero = scene.find("Mannequin M")
hero:speak("Hello there. Is anyone home?")        -- natural pace
hero:speak("We have to go, now!", 1.6)             -- fit the line to a 1.6 s voice clip
hero:speak("Who is there?", { voice = "audio/who.ogg" }) -- play the clip, mouth follows its loudness
radio:speak("", { voice = true })                  -- its own AudioSource clip, from the recording alone
if hero:is_speaking() then print(hero:speech().viseme) end
hero:stop_speaking()
```

How it works: the text becomes ARPAbet phonemes (a dictionary of irregular words, then the NRL letter-to-sound rules; numbers are read out; `[V IH K S]` spells a name exactly), the phonemes are timed with punctuation pauses, mapped to the 15 Oculus/MPEG-4 visemes and blended with coarticulation, so a "b" closes the lips even between two open vowels while a "d" lets the vowels show through. The visemes drive ARKit mouth targets (`jawOpen`, `mouthClose`, `mouthFunnel`, `mouthPucker`, `mouthStretch_L/R`, `mouthSmile_L/R`, `mouthRollLower/Upper`, `mouthUpperUp_L/R`, `mouthLowerDown_L/R`, `mouthPress_L/R`, `tongueOut`; the unsided names too) on every mesh under the character. A mesh with Oculus or Ready Player Me targets (`viseme_sil` ... `viseme_U`) gets the visemes directly. The `jaw_bone` (default `Jaw`) turns by `jaw_angle` degrees about `jaw_axis` at full `jawOpen`.

| Field | Meaning |
|---|---|
| `text` | The line. |
| `playing`, `loop`, `time` | Playback. `speak` sets the text and starts from 0. |
| `rate` | Speaking-rate multiplier. |
| `duration` | > 0 stretches the line to exactly this many seconds. |
| `intensity` | Articulation strength (0.6 mumbles, 1.3 over-articulates). |
| `weight` | Blend over the animated face; targets the lip sync does not drive (blinks, brows) are never touched. |
| `smoothing` | Attack and release of each blend shape, seconds. |

Recorded voice: in C++, `analyse_voice(pcm, sample_rate)` gives a loudness envelope and `speak(scene, e, text, &envelope)` aligns the typed line to the recording, phrase by phrase, and shuts the mouth in silences. `build_track(envelope)` lip-syncs a recording with no text. `audio::decode_clip_mono(bytes)` decodes any clip the engine plays into mono PCM for it. Conversation lines with a `#voice=` tag do all of this automatically (docs/DIALOGUE.md). The pure functions (`text_to_phonemes`, `build_track`, `sample_visemes`, `mouth_weights`) are usable on their own, for example to bake a clip.

## Corrective shapes

A corrective is a morph target whose weight follows one joint's angle. Use it where linear blend skinning loses volume, such as a forearm that twists or an elbow or knee that bends, without switching the whole mesh to dual quaternion skinning. List correctives in a model's import settings and every re-import applies them; the source file is unchanged:

```json
"correctives": [
  {"joint": "LowerArm.R", "axis": [0, 1, 0], "degrees": 150, "steps": 3},
  {"joint": "LowerLeg.L", "axis": [1, 0, 0], "degrees": 115, "start_degrees": 20},
  {"joint": "UpperArm.L", "axis": [0, 0, 1], "degrees": 90, "morph": "ShoulderUp.L"}
]
```

- `axis` is in the joint's rest frame; Y runs along the bone, so Y is a twist. Only rotation about this axis counts (swing-twist decomposition).
- Without `morph`, the shapes are baked: `steps` (1 to 8) shapes named `Corrective.<joint>.<degrees>` are keyed evenly from `start_degrees` to `degrees`, each making LBS match `target` (`dual_quaternion`) exactly at its key, and they cross-fade in between.
- With `morph`, an existing shape key (for example one sculpted in Blender) is driven from 0 at `start_degrees` to 1 at `degrees`.

The renderer evaluates the drivers from the posed skeleton every frame and adds them to the mesh's morph weights, so animation, IK and Studio poses all trigger them. Studio: select the character, pick a joint in the Skeleton card and use Corrective shape > Bake corrective. CLI: `gamut skeleton mannequin_m --corrective LowerArm.R:y:150` bakes on a copy and prints the collapsed triangles with LBS, LBS plus corrective and DQS. Morphing runs on the CPU over the whole mesh while a weight changes (see ADR-0220 for the measured cost).

## Skeleton LOD

Distant characters do not need finger curls, toe roll, eye and jaw motion or face shapes. When an animated entity also has a `SimulationLodComponent` (tiers at 30/80/200 m by default), `AnimatorComponent::detail_lod_tier` (default 2, so beyond 80 m) chooses the tier at which detail nodes are eased back to their rest pose over `detail_fade` seconds (default 0.3) and then are no longer sampled. -1 never reduces; 0 always does. Coming back into range eases them in again, so nothing snaps.

- Detail nodes are tagged when the animation set is built from a model (`AnimationSet::Node::lod = 1`): joints whose bone roles are only finger, toe, face, eye, jaw, tongue or secondary, and morph-weight channels. Sockets, IK targets and poles, mechanical, spine, head, neck, hand, arm, leg, foot and root bones always stay, so attachments and IK keep their positions.
- the starter mannequins: 35 of 96 animation nodes are detail joints (30 finger joints, both toes, jaw and eyes) plus 26 face morph weights; the reference quadruped has 6 of 41, the mechanical loader none.
- Body joints are unchanged by the reduction; `AnimationStats::channels_sampled` counts only the channels actually sampled and `detail_reduced` the animators currently reduced.
- This is separate from mesh LOD (fewer vertices) and from the update-rate throttling of distant animators; all three combine.

## Spring bones

Spring bones give hair, tails, ears, cloth strips and antennae secondary motion without physics bodies. Put a `SpringBone` component on the first joint of a chain; that joint and its descendants (up to `max_depth`) then follow the animated pose loosely. Each bone's tail is a Verlet particle that is pulled back toward its animated direction, slowed by drag, pushed by gravity and wind, kept at the bone's length and pushed out of `SpringCollider` spheres and capsules. The bone is then rotated toward the tail, so lengths never change. Parameter names follow VRM 1.0 (`VRMC_springBone`).

| SpringBone field | Meaning |
|---|---|
| `enabled`, `weight` | On/off, and the blend between the animated pose (0) and the simulation (1). |
| `stiffness` | Pull back toward the animated direction (VRM stiffnessForce). |
| `drag` | 0 keeps all velocity, 1 keeps none (VRM dragForce). |
| `gravity`, `gravity_dir` | Gravity strength and world direction (VRM gravityPower). |
| `wind` | Constant world-space force, same units as gravity. |
| `radius` | Collision radius of each tail, metres. |
| `collider_mask` | Collider groups this chain collides with (bit mask). |
| `max_depth` | Descendant levels simulated below the joint. |
| `tip_length` | Virtual tail after leaf joints, metres (0: leaves do not swing). |
| `reset_distance` | A root jump larger than this in one frame (a teleport) resets the chain. |

`SpringCollider` is a sphere by default: `radius`, `offset` (local space) and `groups` (bit mask). Set `capsule` to true and give a local-space `tail` to make it a capsule running from `offset` to `tail`, which suits arms, legs, necks and torsos better than a row of spheres. Put them on the head, shoulders or hips.

The simulation runs after the controller, IK and foot placement, at a fixed 60 Hz with up to four substeps per frame. A changed hierarchy resets the chain; call `animation::reset_spring_bones(scene)` after a cut. `AnimationStats::springs` reports chains, joints, colliders, steps and resets, and `spring_bone_lines` draws chains and colliders.

## Hand poses

A `HandPose` component on an Animator entity bends each hand's fingers toward a preset, on top of
whatever the clips or controller play. Use it to hold a weapon or a tool, point at something, make
a fist in a cutscene, or pose hands in the editor without authoring finger clips.

| HandPose field | Meaning |
|---|---|
| `left`, `right` | `relaxed`, `open`, `spread`, `fist`, `point`, `grip`, `pinch`, `thumbs_up`, `peace`, `rock`, `claw`, `ok`, `custom` (the curl values below) or `none` (the hand keeps its animated pose) |
| `left_weight`, `right_weight` | 0 = the animated pose, 1 = the preset |
| `transition` | seconds to ease into a new preset (0 = at once) |
| `thumb`, `index`, `middle`, `ring`, `pinky` | custom curl per finger: 0 straight, 1 fully closed (up to 1.25) |
| `spread` | custom knuckle spread: -1 together, 0 rest, 1 fanned out |

It works on any rig whose finger joints are named `Thumb1.L` ... `Pinky3.R` (the Gamut humanoid,
so Mannequin M and MIMIC bodies). The bend axes come from the rest pose: fingers curl toward the
palm about the axis across each bone and spread about the palm normal, so presets look the same on
every character. The pose is applied inside the Animator after the controller, layers and twist
drivers and before skeleton LOD and IK. In C++, `animation::build_hand_rig` and
`animation::apply_hand_shape` (`gamut/animation/hand_pose.hpp`) pose a hand in any `NodePose`
buffer, for tools and procedural animation.

Scripts drive it directly; each call adds a HandPose to the entity's Animator (or the first one below
it) if there is none:

```lua
self.entity:set_hand_pose("right", "point")        -- "left", "right" or "both"
self.entity:set_hand_pose("both", "grip", 0.8)      -- weight 0..1
self.entity:set_hand_curl({ index = 0.1, middle = 1, ring = 1, pinky = 1, thumb = 0.6 }, "left")
local hp = self.entity:hand_pose()                  -- { left, right, left_weight, right_weight }
```

## Body shape

A `BodyShape` component on an Animator entity reshapes the character it animates: a runtime
character creator in the spirit of MakeHuman and MetaHuman Creator. Add it in the inspector and
drag the sliders, or pick a preset from a script.

| BodyShape field | Meaning |
|---|---|
| `height` | overall scale; the feet stay on the ground |
| `head`, `hands`, `feet` | size of the head (eyes, jaw and attachments under it), hands and fingers, feet and toes |
| `neck`, `torso`, `arms`, `legs` | length of the neck, the spine and chest, the upper and lower arms, the thighs and shins (the pelvis rises with the legs) |
| `shoulders`, `hips` | shoulder width (collarbone length), hip width and girth |
| `chest`, `waist` | chest and waist girth |
| `muscle`, `weight` | 0..1, 0.5 average: thicker limbs, chest and neck with muscle; waist, hips and thighs with weight |
| `face_width`, `face_length` | 0.75..1.25: width and height of the head and face; eyes, jaw and head sockets move with it |
| `jaw`, `chin` | 0.75..1.25: jaw width and chin length (forward and down), on the skin the Jaw joint carries |
| `eyes` | 0.85..1.15: eyeball size; the eyes stay in their sockets |

All the size fields are 1 for the model as authored. Presets: `average`, `athletic`, `heroic`,
`slender`, `heavy`, `stocky`, `child`, `elder`, `giant`. Presets set the body and keep the face.

Lengths move the joints (after the controller, layers, twist drivers and hand poses, before
skeleton LOD and IK, so every clip, IK target and hand pose still fits). Girth is a skin-only scale
per joint that the renderer applies in the skinning palette: it is not inherited, so a thicker
thigh does not inflate the foot and a sword in `Socket.Hand.R` keeps its size. It works on any rig
with the Gamut humanoid joint names. A neutral or disabled shape costs nothing.

A character controller under a reshaped body takes the body's standing height and width
(ADR-1382; growing waits for headroom), and a First Person Movement player's eye height and crouch
eye height scale with the same standing height (ADR-1591), so a child's camera sits low and a
giant's high. Its ragdoll bones also widen with the limb girth under them (ADR-1603): each bone's
capsule or box radius is scaled by that bone's girth, height and uniform scale. The scale is taken
while the ragdoll is Off or Kinematic, so a falling body never changes shape mid-flight. Total mass
and bone lengths stay as authored.

```lua
self.entity:set_body("heroic")
self.entity:set_body({ preset = "slender", height = 1.08, legs = 1.05 })  -- a preset, then changes
self.entity:set_body({ muscle = 0.9 })                                     -- only the listed fields
self.entity:set_body({ face_width = 1.08, jaw = 1.12, chin = 0.95 })       -- a face
local b = self.entity:body()                                               -- { height, head, ..., enabled }
```

In C++, `animation::build_body_rig` and `animation::apply_body_shape`
(`gamut/animation/body_shape.hpp`) reshape any `NodePose` buffer and return the skin scales.

## Eyes

An `Eyes` component on a character root gives it living eyes. Starter characters have
one already.

| Eyes field | Meaning |
|---|---|
| `blink_rate`, `blink_duration` | mean blinks per minute (17) and seconds per blink; intervals and durations vary like a person's |
| `partial_blinks`, `double_blinks`, `gaze_blinks` | share of half blinks, of blinks followed by a second, and the chance of a blink with a gaze shift over 20 degrees |
| `own_blinks` | replace animated eyeBlink weights (off: keep whichever is larger) |
| `target` | entity to look at; its `Head` joint when it has one |
| `attend_tag`, `attention_range` | otherwise look at the nearest entity with this tag in front of the character |
| `wander`, `micro_saccades` | otherwise idle glances within this many degrees; small fixation jumps |
| `eye_yaw_limit`, `eye_pitch_limit` | how far the eyes turn in the head, degrees |
| `head_follow`, `head_speed` | share of the turn taken by neck and head, and how fast they settle |
| `lids_follow` | eyelids droop when looking down and open when looking up |
| `look_shapes` | aim the eyes with `eyeLook*` blend shapes (ARKit or `_L`/`_R` names) instead of the eye joints, for faces whose look shapes turn the eyeballs and carry the lids, such as MIMIC; `lids_follow` is then off |
| `look_up_degrees`, `look_down_degrees`, `look_side_degrees` | the eyeball turn of each `eyeLook*` shape at weight 1 (22, 25, 28: MIMIC's) |
| `gaze_aversion`, `speaking_aversion` | share of time spent looking away from the person it attends to while listening (0.25) and while its lip sync speaks (0.55); 0 stares |
| `eye_left`, `eye_right`, `head_bone`, `neck_bone` | joint names (`Eye.L`, `Eye.R`, `Head`, `Neck`) |

The eyes jump between fixations in saccades (21 ms plus 2.2 ms per degree, minimum-jerk), follow
slow targets smoothly and keep their world-space fixation while the head moves. Each eye aims on
its own, so they converge on something close. It runs after IK and before spring bones and lip
sync, blended by `weight` over the animated pose, and gives everything back when disabled.

```lua
self.entity:set_gaze(scene.find("Player"))  -- eyes and head turn to the player
self.entity:blink()                         -- blink now
local g = self.entity:gaze()                -- { point, yaw, pitch, blink, saccade, blinks, averted }
self.entity:set_gaze(nil)                   -- back to attend_tag and idle glances
```

A Conversation turns the speaker toward the listener and the listener toward the speaker
(`gaze`, on by default).

Nobody stares without a break. While a character looks at a `target` or an attended
entity it now and then looks away for about a second, mostly down and to one side, then comes
back; it looks away more while it speaks. Expression emotions change how often: `shy`,
`thinking`, `sad`, `afraid` and `worried` look away more (`thinking` looks up and aside), `angry`,
`determined`, `contempt` and `listening` hold the gaze. `g.averted` reports a look-away.

Eyeballs are shaded as eyes. Any skinned mesh whose vertices bound to an eye joint
(`Eye.L`, `LeftEye`, `eye_r`, ...) form a ball 5-40 mm across draws with the built-in eye shader. The
iris is seen through the cornea, so it sits behind the surface and shifts as you move around the
face. It is lit as a shallow bowl, so light pools on the side away from the lamp, while the
highlight stays on the glossy cornea. The dark limbal ring around it deepens at grazing angles. The
mesh keeps its own textures and clear coat; give its renderer a material asset to turn this off.
The iris is assumed to cover 30° from the eyeball's centre and to face the model's +Z (front).

## Expression

An `Expression` component on a character root shows emotions on the face, head and eyes
. Starter characters have one already.

| Expression field | Meaning |
|---|---|
| `emotion` | `neutral`, `happy`, `amused`, `sad`, `angry`, `surprised`, `afraid`, `disgusted`, `contempt`, `thinking`, `confused`, `worried`, `determined`, `tired`, `shy`, `listening`, `skeptical` (or synonyms such as `joy`, `smirk`, `nervous`), or a mix: `happy 0.6, surprised 0.3` |
| `intensity`, `blend_time` | scale (0..2) and seconds to settle into a new emotion |
| `asymmetry` | left/right difference so faces are not mirror-perfect |
| `idle_motion` | breathing-linked brow and nostril motion and a short micro expression every few seconds |
| `speech_mouth` | share of the emotion's mouth kept while lip sync speaks |
| `head`, `gaze` | pose the head and steer the Eyes (rest direction, lid droop, blink rate, wander); both need an `Eyes` component |
| `weight`, `seed` | blend over the animated face; random seed |

Profiles follow FACS action units on ARKit blend shape names (a smile is `mouthSmile` with
`cheekSquint`; sadness raises the inner brows and pulls the lip corners down). Missing shapes are
skipped. Reactions play over the emotion:

```lua
self.entity:set_emotion("worried")               -- or "happy 0.6, surprised 0.3", intensity
self.entity:react("nod")                         -- shake, brow_flash, think, hesitate, wince, laugh, gasp, listen
local e = self.entity:emotion()                  -- { emotion, dominant, settle, reaction }
```

Expression, Eyes and lip sync write blend shapes through shared face channels in that order
: Expression adds to the animated pose, Eyes owns the blink, lip sync owns the mouth
while speaking and keeps `speech_mouth` of the emotion. A Conversation sets each speaker's
emotion from the line (`Guard (angry): Halt!`), gives neutral listeners `listening` and restores
everyone's emotion at the end.

## Face performance

A `FacePerformance` component on a character root plays captured face weights on its face meshes
: a live phone through the Live Link Face receiver, a recorded take, or any
other tracker. Hand it a frame whenever one arrives:

```cpp
animation::set_face_performance(scene, character, names, weights); // ARKit names, 0..1
```

Each ARKit name ("eyeBlinkLeft", "jawOpen") drives the mesh target of that name, its capitalised
form or, for Left/Right shapes, the `_L`/`_R` form ("eyeBlink_L"), so one feed drives MIMIC, the
mannequins and ARKit-named imports. The layer runs after Expression and Eyes and before lip sync
on the shared face channels: it blends each weight it drives towards the performance by `weight`,
so at full weight the performer's face replaces the emotion and the procedural blinks on those
shapes, while shapes the feed does not name keep them. Lip sync still blends the mouth of a
speaking character on top.

| Field | Meaning |
|---|---|
| `enabled` | Off: the face eases back to its animated pose |
| `weight` | Blend over the animated face, 0..1 |
| `hold` | Seconds a frame is kept; when frames stop for longer (tracking lost) the face eases back over 0.1 s, and returns when they resume. 0 keeps the last frame forever |
| `mouth` | Off: mouth, jaw, cheek-puff and tongue shapes are left to animation and lip sync |

`face_performance_status` reports whether a fresh frame is playing, its age, the frames received,
the meshes and targets driven and the fade; `AnimationStats::face_performance` counts characters
and weights per update. Distant characters (skeleton LOD) fade the layer out like Expression.
Head and eye rotations are not applied (the units differ between trackers; eyes turn through the
eye-look shapes).

## Motion matching

Add a `MotionMatching` component to an Animator entity and the character chooses its animation
frame by frame from a pose database instead of a state machine. The database is built from `clips` (comma-separated; empty means every clip whose name
starts with Idle, Walk, Run, Sprint or Jog). A clip's loop flag from the model's clip list (Loop,
Once, Ping-Pong played forward as a loop) decides whether it loops; a clip left at Default plays
once when its name contains Start or Stop or the word Turn or Pivot (`Turn_Left_90`, `TurnRight`)
and loops otherwise. In-place clips are fine: their speed comes from the planted foot.

Every `search_interval` seconds the system compares the pose on screen and the trajectory the
character is about to follow (positions and facing 1/3, 2/3 and 1 s ahead) with every database
frame and jumps to the best one when it beats continuing by `switch_cost`. Jumps are inertialized
over `transition` seconds. `speed_warp` nudges the playback rate (0.8 to 1.25) toward the actual
speed so feet slide less.

| Field | Meaning |
|---|---|
| `follow_movement` | Desired velocity from how the entity moves (character controller, nav agent, script). Off: `desired_velocity` |
| `desired_velocity` | World m/s when `follow_movement` is off |
| `face_movement` | Predict the character turning to face its movement (off for strafing) |
| `pose_weight`, `trajectory_weight` | How much the current pose versus the future path matters |
| `trajectory_halflife` | How fast the predicted path reaches the desired velocity |
| `tags` | Named groups of database clips by pattern, such as `crouch: Crouch*; armed: *Rifle*` (`*` matches anything, case is ignored) |
| `mirror` | Also search every clip mirrored left to right, so a left turn or left-foot start also serves as the right one |
| `active_tags` | The tags in force, such as `crouch`: the search uses clips whose tags are all active and that carry at least one of them; with none active, only untagged clips |
| `root_motion` | The clips' hips travel moves and turns the entity instead of the pose (for clips that travel rather than play in place) |
| `root_node` | The node root motion reads instead of the hips, for rigs with a root bone (ADR-1600) |
| `root_vertical` | Root motion also moves the entity up and down with the clip |

Tags pick a subset of one database without building another: put the standing and crouching
clips in `clips`, tag the crouching ones, and a script calls
`entity:set("MotionMatching", { active_tags = "crouch" })` when the player crouches. The next
search happens at once and leaves a clip outside the subset (inertialized as usual). A tag set
that matches no clip searches every clip. A pattern can also name part of a clip by adding
`@start..end` in seconds (ADR-1599): `wave: Idle@2..3.5` tags only that stretch of Idle, and
`late: Walk@0.4..` runs to the end. With `wave` active the search stays inside the stretch, and
playback that runs past its end searches again; with it inactive the rest of Idle is still used.

`mirror` doubles the database with mirrored copies of the clips. Joints are paired by name
(`Foot.L`/`Foot.R`, `Hand_L`/`Hand_R`, `LeftArm`/`RightArm`, `l_thigh`/`r_thigh`); each joint
takes its partner's motion relative to the rest pose, reflected across the model's x = 0 plane,
so rigs whose left and right bones have different local axes mirror correctly as long as the rest
pose itself is symmetric. `motion_matching_status().mirrored` says whether the playing clip is a
mirrored copy; `mirror_motion_pose` is available to tools.

`root_motion` (ADR-1589) is for clips that travel, such as raw capture or turns in place. The
database stores the hips' horizontal position and yaw for every frame (and at a loop's closing
key, `MotionDatabase::root_at`); each update the travel between the previous and the new time in
the playing clip, across loop wraps, moves and turns the entity in the direction it faces, and the
pose keeps the hips at the clip's start. The motion is reported through
`AnimationSystem::root_motion` and `entity:root_motion()` like a controller's root-motion state, and
the Animator's `apply_root_motion` off leaves applying it to a script (for example through a
CharacterController). Use it with a scripted `desired_velocity`: with `follow_movement` the desire
would follow the motion it causes.

Rigs that carry travel on a separate root bone above the hips name it in `root_node` (ADR-1600):
the database then measures that node, the pose pins it instead of the hips (so the hips keep
their sway and bob), and a model without the node reports an error. `root_vertical` also moves
the entity by the node's height change (stairs, ledges, a climb), keeping the node at its start
height in the pose; without it vertical motion stays in the pose as before.

Characters with the same model share one database. `AnimationSystem::motion_matching_status`
reports the clip and time playing, the match cost, the speed, the playback rate and the number of
switches; `AnimationStats::motion_matching` counts characters, searches and switches per update.
Disabling the component hands the character back to its clip or controller. Scripts read the same status with `entity:motion_matching()` and switch the component with `entity:set("MotionMatching", { enabled = ... })`; the Ridge Run sample animates its hiker this way on the ground and hands over to the controller for jumps.

## Editor

Window > Animation opens the Animation window for the selected entity's Animator. It shows the controller path, the states (the current one highlighted with its normalized time; click one to enter it), the previous state and fade progress during a cross-fade, the current clip weights as bars (missing clips flagged) and a control per parameter: float sliders spanning the blend thresholds, int drags, bool checkboxes and trigger buttons. Preview runs the controller on the edit scene through `AnimationSystem::update_entity`; Pause and Restart control it, End Preview restores the Animator and the skeleton transforms. A preview is ended (and restored) before saving, autosave skips while one runs, and play mode, scene switches and closing the project end it. Root-motion states are tagged `[root motion]`, and the window shows the root node and how far it moves per frame. Controller edits hot reload into the preview. `gamut_editor <project> --select <entity> --show animation-preview` opens it from the command line.

The window's Edit tab edits the controller itself: states, blend spaces and their points, transitions with fade, exit time and conditions, and parameters. It uses the operations in `gamut/animation/controller_edit.hpp`, which keep names and indices consistent on rename and delete and refuse edits that would make the controller invalid. Edits have their own undo history. Save refuses a controller that would not load, writes the file, and reloads it in the preview and the play session. `--show animation-edit` opens the tab.
