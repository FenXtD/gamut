# Gameplay AI

Gameplay AI here means the old-fashioned kind: navmeshes, behaviour trees and enemies that can hear
you knock over a bin. No neural networks involved.

`engine/ai` (`GAMUT::Ai`, `gamut/ai/ai.hpp`) provides behaviour trees, a per-entity blackboard
and perception. The player, the CLI `simulate`/`run` commands, editor play sessions and in-editor
clients all run an `AiSystem` after navigation.

## Components

| Component | Fields | Purpose |
|---|---|---|
| `BehaviorTree` | `tree` (asset path, e.g. `ai/guard.vbt`), `tick_interval` (s, 0 = every frame), `enabled` | Runs a tree on the entity |
| `Perception` | `sight_range`, `fov` (full cone around +Z), `eye_height`, `hearing_range`, `memory`, `target_mask`, `occlusion_mask`, `line_of_sight`, `target_key` | Sees and hears |
| `Perceptible` | `team` (bits), `height` (aim point), `enabled` | Can be noticed |
| `SmartObject` | `activity`, `slots` (local positions), `cooldown`, `reservation_time`, `enabled` | A chair, cover spot or workbench agents reserve a slot of (see Smart objects) |
| `SimulationLod` | `bias` (m), `always_full` | Far agents tick on fewer frames with the summed delta (see below) |

### Simulation LOD

Add `SimulationLod` to agents in large worlds and `SimulationLodSource` to the player (without a
source the primary camera is used). Each frame `simlod.assign` places the agent in a tier by its
distance to the nearest source: within 30 m it updates every frame, then every 2nd (80 m), 4th
(200 m) and 8th frame beyond. A tree that is not due is skipped; when it is due it receives the
time since its last update, so waits, timers and movement keep exact totals. Due frames are
staggered across agents, so a thousand far agents cost about 125 tree updates per frame.
`always_full` pins important agents to full rate; `bias` adds metres to the distance. The scene's
`SimulationLodSettings` resource changes the distances, intervals and hysteresis.
`AiStats::lod_skipped` counts skipped trees; the player reports `sim.lod_tier0..3`.

## Tree files (`.vbt`)

JSON with an optional `blackboard` object (defaults written when the tree starts, existing keys
are kept) and a `root` node. Every node has a `type` and an optional `name` shown in the
debugger. Children go in `children` (composites) or `child` (decorators).

| Type | Parameters | Result |
|---|---|---|
| `sequence` | `reactive` | Runs children in order; fails on the first failure |
| `selector` | `reactive` | Runs children in order; succeeds on the first success |
| `utility` | `momentum` (default 0.1), `seconds` (re-score interval, 0 = every tick) | Scores every child from its `utility` block and runs the best first; if it fails the next best runs (see Utility selectors) |
| `parallel` | `threshold` (successes needed, 0 = all) | Ticks all children every tick; remaining children are aborted when it finishes |
| `inverter`, `succeeder`, `failer` | | Flip / force the child's result |
| `repeat` | `count` (0 = forever) | Re-runs a succeeding child, one run per tick; fails when it fails |
| `cooldown` | `seconds` | Fails without running the child until `seconds` after it last finished |
| `timeout` | `seconds` | Aborts the child and fails after `seconds` |
| `guard` | `key`, `op`, `value` | Runs the child while the condition holds; re-checked every tick |
| `wait` | `seconds`, `deviation` | Running until the time passed (random +- deviation) |
| `check` | `key`, `op`, `value` | Success when the condition holds |
| `set` / `clear` | `key`, `value` | Writes / removes a blackboard key |
| `move_to` | `key` (vector or entity), `acceptance`, `speed` | Paths with the NavAgent (re-paths when an entity target moves); entities without one move straight at `speed` |
| `random_point` | `key`, `radius` | Writes a random navmesh point near the entity |
| `query` | `key`, `generator`, `around`, `radius`, `rings`, `per_ring`, `spacing`, `eye_height`, `project`, `per_tick`, `restart_distance`, `tests` | Environment query: writes the best-scoring point to `key` and its score to `<key>_score` (see below) |
| `reserve_object` | `activity`, `key`, `radius` (default 8, 0 = any distance) | Reserves the nearest free `SmartObject` slot offering `activity`: writes its position to `key`, the object to `<key>_object` and the slot index to `<key>_slot`; fails when none is free |
| `release_object` | `key` (optional) | Frees the entity's slot and clears `key`, `<key>_object` and `<key>_slot`; always succeeds |
| `action` | `action` | Calls a C++ action registered with `AiSystem::register_action`, else the entity script's method of that name (see Scripting) |
| `succeed`, `fail`, `log` | `message` (log) | |

Conditions: `op` is one of `set`, `unset`, `true`, `false`, `==`, `!=`, `<`, `<=`, `>`, `>=`
(default: `==` when a `value` is given, else `set`). Values are numbers, booleans, strings or
`[x, y, z]` vectors.

Execution: the tree is ticked from the root. Sequences and selectors remember their running child
and resume it; with `"reactive": true` earlier children are re-evaluated every tick and pre-empt
later ones. A running node that is not reached on a tick is aborted (`move_to` stops its agent if
the destination is still the one it set; actions receive a final call with `aborted = true`). When
the root finishes the tree starts again on the next tick.

## Environment queries

A `query` node (Studio: "Find Best Point") looks for a good spot instead of a random one:

```json
{"type": "query", "key": "cover", "radius": 8, "tests": [
  {"test": "visible", "from": "target", "want": false},
  {"test": "distance", "from": "target", "max": 20},
  {"test": "distance", "prefer": "near"}]}
```

- Candidates: `generator` is `ring` (the default: the centre plus `rings` circles out to `radius`, with `per_ring` points on the outer one) or `grid` (every `spacing` metres inside `radius`). `around` is `self` or a blackboard key holding a position or an entity. At most 1,024 candidates; with a navmesh, points are snapped to it (`"project": false` turns that off) and dropped when they are off the mesh.
- Tests: `distance` (straight line from `from`, between `min` and `max`), `visible` (a physics ray between points `eye_height` above `from` and the candidate that sees only what the agent's own collider collides with, ADR-2691; `want: false` keeps hidden points) and `reachable` (a complete navmesh path from `from`, with its length between `min` and `max`), `angle` (degrees at `from` between the candidate and `toward`) and `facing` (degrees between where `from`, `self` or a blackboard entity, faces along +Z and the candidate: 0 in front, 180 behind; `{"test": "facing", "from": "target", "min": 120}` keeps points behind the target). `from` defaults to `self`.
- Scoring: every test filters. A `distance`, `reachable`, `angle` or `facing` test with `"prefer": "near"` or `"far"` also adds `weight` (default 1) times its value scaled to 0..1 across the surviving points. The highest total wins, and ties go to the earlier candidate.
- Time slicing: `"per_tick": N` tests at most N candidates per tick, and the node stays Running until it has tested them all (0, the default, tests every candidate in one tick). Projection onto the navmesh, line-of-sight rays and path searches are the expensive part, so a grid of 1,024 points with `"per_tick": 64` spreads its rays over 16 ticks. The positions of `around` and every test's `from` are read when the query starts, so the result describes the world as it was then. Set `"restart_distance": D` (metres) and the run starts over from the new positions whenever `around` or a test's `from` has moved farther than D since it started (at most 8 times, so a target that never stops still gets an answer); in Studio it is "Restart when moved". A sliced result matches the one-tick result for the same positions. If a reactive parent pre-empts the node, the partial run is dropped and the query starts over the next time the node runs. In Studio it is "Points tested per tick".
- The node succeeds after writing `key` and `<key>_score`. It fails when a key it reads is unset or no point passes. Pair it with `move_to` on the same key.
- Scripts run the same query with `ai.query(entity, spec)`, which runs at once (ignoring `per_tick`) and returns the point and its score, or `nil` and a reason. `spec` takes the node's fields, and `around` and each test's `from` may also be a vector or an entity: `local p = ai.query(self.entity, {radius = 6, tests = {{test = "visible", from = player, want = false}}})`. C++ calls `AiSystem::query(scene, entity, query)`, or slices a query itself with `query_begin` and `query_step(query, world, progress, budget)`. Visual scripts have Find Cover (the nearest point hidden from a position or entity) and Find Point Away (the reachable point farthest from it) in the Navigation category; both output `found` and `point`.
- Debugging: with Window > AI Debugger open, the viewport shows each tree's last query: grey crosses for rejected candidates, green for the ones that passed, and a large green marker joined to the entity for the best point. Queries run from Luau, visual scripts or `AiSystem::query` are drawn the same way in violet for a second after they run, also for entities with no tree.

## Perception

Each update, perceivers look for `Perceptible` entities whose `team` shares a bit with
`target_mask`, within `sight_range` and the `fov` cone from the eye, with a physics ray (layers in
`occlusion_mask`) reaching the target. The current target is kept while visible, otherwise the
nearest visible one is chosen; a lost target is remembered for `memory` seconds. Noises from
`AiSystem::report_noise(position, loudness, source)` are heard within `hearing_range + loudness`.
Blackboard keys written: `<target_key>` (entity, removed when forgotten),
`<target_key>_position` (last seen position), `<target_key>_visible`, `heard`, `noise_position`.

Perception is its own system, `ai.perceive`, which runs on a worker thread in the same batch as
animation pose evaluation (ADR-2618). With animation installed it runs after `animation.begin`
and before `animation.update`, so it sees positions before this frame's poses, root motion and
navigation steps are applied (one frame earlier than the trees, which still run in `ai.update`).
The trees run alone: their leaves set navigation goals, move entities and call Luau tasks.

## Smart objects

A `SmartObject` marks something agents use: a bench to `sit` on, a `cover` spot, a `workbench`.
Each entry of `slots` is one user's spot in the object's space (no entries: one slot at the
origin, at most 64). Before walking over, an agent reserves a slot, so two guards never head for
the same chair:

```json
{"type": "sequence", "children": [
  {"type": "reserve_object", "activity": "sit", "key": "seat", "radius": 20},
  {"type": "move_to", "key": "seat"},
  {"type": "wait", "seconds": 10},
  {"type": "release_object", "key": "seat"}]}
```

- An agent holds one slot at a time. Reserving the same activity again returns the slot it
  already has; reserving another activity gives the old slot up.
- The nearest free slot wins (straight-line distance from the agent). Slots follow the object
  when it moves: `AiSystem::smart_object_reservation` reports the current position.
- A slot frees when its user releases it, is destroyed, or has held it for `reservation_time`
  seconds (0 = no limit, so an agent whose tree is interrupted before `release_object` keeps
  it until it dies; set a limit for long-lived agents). Disabling or removing the component or
  destroying the object ends every reservation on it.
- A freed slot stays unavailable for `cooldown` seconds, so the same bench is not reused at once.

C++: `AiSystem::reserve_smart_object(scene, user, activity, radius)`,
`reserve_smart_object_slot`, `release_smart_object`, `smart_object_reservation` and
`smart_object_slots` (state `free`, `reserved`, `cooling` or `disabled`, the user and the cooldown
left). `AiStats::reservations` counts held slots. The AI debug overlay draws a ring per slot:
green free, red reserved with a line to its user, grey cooling down or disabled. Reservations
live in the `AiSystem`; they are not saved with the game and end when the system changes scene.

## Editing trees in Studio

Double-click a `.vbt` in Assets (or Assets > New Behaviour Tree) to open the Behaviour Tree Editor.
The tree is drawn top-down; children run left to right. Right-click a node to Add Child, Wrap In a
decorator, Change To another type, Move Left/Right, Duplicate or Delete; the Nodes list on the left
adds the clicked type under the selected node. Drag a node (with its subtree) onto another to move
it: dropping on the middle of a node makes it that node's last child, the left or right edge places
it before or after that node among its siblings. The drop target is outlined (red with the reason
when the move is not allowed: the root, into its own subtree, onto a leaf or a full decorator);
Escape cancels and each move is one undo step. Dragging the background pans. The right-hand pane edits the selected node's
settings and the tree's blackboard defaults. Nodes with a problem (a sequence without children, a
check without a key) are outlined in red and the toolbar says "Will not run" with the reason.
Ctrl+Z / Ctrl+Y undo and redo, Ctrl+S saves, Delete removes the selected node, F frames the tree.
During Play, select an entity that runs the open tree to see the active path and each node's last
status on the canvas; saving during Play reloads the tree for running entities.

## Debugging

Window > AI Debugger draws sight cones (yellow), lines to visible (red) or remembered (orange)
targets and heard noises (blue) during play, and opens the AI Debugger window with the selected
entity's tree (last status per node), blackboard and perception state.

## Scripting

Luau scripts reach the AI of their scene:

| API | Purpose |
|---|---|
| `entity:bb_get(key)` | Blackboard value (boolean, number, string, vector, Entity) or nil |
| `entity:bb_set(key, value)` | Writes a key (`nil` erases it); errors when AI is not running |
| `entity:blackboard()` | Snapshot table of every key |
| `entity:perception()` | `{target, visible, last_position, since_seen, seen = {...}, heard, noise_position, since_heard}` or nil |
| `ai.available()` | Whether an `AiSystem` runs in this scene |
| `ai.report_noise(position, loudness?, source?)` | Same as `AiSystem::report_noise` |
| `ai.reserve_object(entity, activity, radius?)` | Reserves the nearest free smart-object slot: `position, object, slot` or `nil, reason` |
| `ai.reserve_slot(entity, object, slot)` | Reserves one slot (0-based); false when it is not free |
| `ai.release_object(entity)` | Frees the entity's slot; false when it held none |
| `ai.reservation(entity)` | `{object, slot, position}` or nil |
| `ai.object_slots(object)` | `{{position, state, user?, cooldown}, ...}` |

Script tasks: an `action` leaf whose name has no registered C++ action calls
`self:<action>(dt, first)` on the entity's script. Return `"running"`, `"success"` or
`"failure"` (`true`/`nil` mean success, `false` failure; any other string fails the leaf and is
reported as a script error). When a running script task is aborted, `self:on_task_abort(action)`
runs if the script defines it. The script host installs this through
`AiSystem::set_fallback_action`; a leaf whose script has no such method fails with a one-time
"unknown action" warning.

```lua
local Guard = {}
function Guard:shoot(dt, first)
    local target = self.entity:bb_get("target")
    if not target then return "failure" end
    self.entity:look_at(target.position)
    return "success"
end
return Guard
```

The 3D template's `Sentry` (`assets/ai/sentry.vbt` + `scripts/sentry.luau`) sweeps while nothing
is in sight and tracks the player once its `Perception` sees it, using two script tasks under a
utility selector: tracking scores higher the closer the target is, sweeping is a 0.2 fallback.

## Utility selectors

A `utility` composite chooses between options by score instead of by order, in the style of
the Infinite Axis Utility System (Dave Mark, GDC 2013 and 2015). Each child may carry a `utility` block:

```json
{"type": "utility", "momentum": 0.15, "seconds": 0.25, "children": [
  {"type": "action", "action": "heal", "utility": {"considerations": [
    {"key": "health", "min": 0, "max": 100, "curve": "power", "exponent": 2, "invert": true}]}},
  {"type": "action", "action": "attack", "utility": {"considerations": [
    {"key": "target", "input": "distance", "min": 2, "max": 15, "curve": "logistic",
     "steepness": 10, "midpoint": 0.5, "invert": true},
    {"key": "ammo", "min": 0, "max": 30}]}},
  {"type": "action", "action": "wander", "utility": {"weight": 0.1}}]}
```

| Consideration field | Meaning |
|---|---|
| `key` | Blackboard key the input comes from (for `attribute` the attribute name, for `tag` the gameplay tag; `target:health` or `target:Status.Stunned` reads the entity stored in blackboard key `target` instead of the tree's own, and scores 0 while it holds no live entity, ADR-1594) |
| `input` | `value` (a number or bool; default), `distance` (metres from the entity to the position or entity in `key`), `angle` (ground-plane degrees, 0 to 180, between the entity's +Z facing and that position or entity), `attribute` (the current value of the entity's own gameplay attribute; missing scores 0) `tag` (1 when the entity has the gameplay tag, matched hierarchically like `has_tag`, else 0) (ADR-1592) or `time_since` (seconds since the blackboard key last changed value, counted in AI updates; missing scores 0, ADR-1593) |
| `min`, `max` | Input mapped to 0 and 1 (clamped); `max < min` counts down |
| `curve` | `linear`, `power` (`exponent`), `logistic` (`steepness`, `midpoint`), `step` (`midpoint`) or `points` (`points`) |
| `points` | For `points` curves: 2 to 16 `[x, y]` pairs in 0..1 (x is the normalised input, y the score), joined by straight lines and flat before the first and after the last; sorted by x on load, and two points at the same x make a jump |
| `invert` | Use 1 - y, so high inputs give low scores |

A child's score is `weight` (default 1) times the product of its considerations. Each factor is
compensated by (1 - 1/n) of its shortfall, so options with more considerations are not punished
for the count alone. A missing input (no key, a destroyed entity) makes the score 0, and children
that score 0 are never run; children without considerations score their weight, which makes a
cheap always-available fallback.

A `points` curve draws any shape the built-in ones cannot, such as ammo that matters most when
almost empty and not at all above half:

```json
{"key": "ammo", "max": 30, "curve": "points", "points": [[0, 1], [0.2, 0.9], [0.5, 0], [1, 0]]}
```

In the Behaviour Tree Editor pick "Points (custom)": each point has an x/y field and a remove
button, Add point splits the widest gap on the curve, and the plot under the consideration shows
the result.

Add `"smooth": true` (the Smooth checkbox in the editor) to join the points with a smooth curve
instead of straight lines. It still passes through every point and never rises above or dips
below the points on either side, so a peak drawn at 1 stays the highest score and a plateau stays
flat.

Each tick (or every `seconds` while a child runs) the children are re-scored. The running child's
score is multiplied by `1 + momentum` when ranking, so near-equal options do not flip every tick.
When a different child wins, the old one is aborted before the new one starts. If the chosen
child fails the next best runs in the same tick; the composite fails when every child with a
positive score has failed. The AI debugger and the Behaviour Tree Editor show each child's live
score (`NodeDebug::score`).

In Studio, add a **Utility Selector** from the Composite group. Selecting one of its children
shows a Utility score section: weight, considerations with input, key, range, curve and a plot of
the response curve. The 3D template's sentry uses one.

## Hot reload

Saving a `.vbt` while a game runs (`gamut run`, editor play) reports it in
`HotReloadReport::behavior_trees`; the player and editor call `AiSystem::reload(path)`, which
drops the cached tree and restarts every entity using it (blackboards are kept).

## Limits

Cost: `gamut_bench_ai` (ADR-2684) measures one update for 500 agents in Release on a 2-core cloud VM at about 0.6 ms for patrols with perception, 1.0 ms for smart-object seats and 2.5 ms when all 500 run time-sliced cover queries at once.

No team/faction relationships beyond bit masks. Utility considerations read blackboard numbers, distances, angles, the
gameplay attributes and tags of the entity or of an entity in a key (ADR-1592, ADR-1594) and how
long ago a key changed (ADR-1593); other components still need a script to write them to the
blackboard. `time_since` counts from the
update in which a key changed (a script's change between updates is stamped with the previous
update's time), and the change times are not saved with the game.
