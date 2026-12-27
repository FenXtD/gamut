# Ridge Run (Gamut sample)

Five hills, five signal beacons, one hiker. Walk up each hill and light the beacon on its top.
A headless CTest hikes the whole course on every build.

A third-person 3D exploration game built on Gamut's terrain system. The highlands are a
160 x 160 m heightfield generated with `gamut terrain` from noise and a short recipe of brush
operations (a valley floor, a hill under every beacon, two corner mountains, smoothing), painted
grass and rock by slope and covered with foliage trees. The beacons are dropped onto the ground
with `terrain.height` when the run starts, so regenerating or sculpting the terrain keeps them on
their hilltops.

```sh
gamut run samples/ridge_run                 # play
gamut_editor samples/ridge_run              # open it in the editor (the terrain tools sculpt and paint it)
gamut simulate samples/ridge_run --scene scenes/autoplay.vscene --frames 7200 --seed 1 --save final.vscene
```

`scenes/autoplay.vscene` is the same game with the hiker's `autopilot` property on: it walks
straight at the nearest unlit beacon, jumps when it stops making progress up a slope and then
side-steps for a moment. The `gamut_sample_ridge_run` CTest runs it headless and checks that the
final scene shows "Beacons 5 / 5" and "All beacons lit" (seed 1 lights all five in about 38 s of
game time).

## Multiplayer (co-op)

The same project is a co-op game over the network: every player gets a hiker, and any hiker
lights a beacon for everyone.

```sh
gamut serve samples/ridge_run --port 27015                            # dedicated server
gamut run samples/ridge_run --connect 127.0.0.1:27015 --name ann      # each player in their own window
gamut run samples/ridge_run --host --port 27015 --name host           # or host and play (listen server)
```

The hiker is the scene's player template (`NetworkIdentity` with `player_template`), so the
server spawns a copy per client, moves it with that client's input and the client predicts it.
The server alone runs the rules: lighting a beacon sets its `lit` network variable, and the
`Ridge` entity carries the count and the clock. Every machine turns that replicated state into
fire, light, sound and HUD text. The `gamut_sample_ridge_run_multiplayer` CTest runs a dedicated
server and two autopilot clients over loopback UDP (one with 40 ms latency, jitter and 5 % loss)
and checks that both clients' final scenes show all five beacons lit. Checkpoints are offline
only (the save API refuses them in multiplayer).

## Controls

| Action | Keyboard / mouse | Gamepad |
| --- | --- | --- |
| Walk (camera relative) | WASD or arrows | left stick / d-pad |
| Sprint | Left Shift | left stick press |
| Jump | Space | A |
| Turn the camera | drag with the right mouse button | right stick |
| Quick save / quick load | F5 / F9 | LB / RB |
| Show / hide the controls panel | H | View |

## What it uses

| Engine feature | Where |
| --- | --- |
| `Terrain` heightfield with collision, two splat layers (grass, triplanar rock on slopes) | `Highlands`, `assets/terrain/highlands.vterrain` |
| `gamut terrain`: noise, `--ops` brush recipe (flatten, stamp hill/mountain, smooth, auto_paint, foliage clear) | `tools/terrain_ops.json`, `tools/generate_ridge_run.py` |
| `Foliage` scattering of a procedural `Tree` on the grass layer, below a maximum slope | `Tree Foliage` |
| `terrain.height` from scripts: beacons placed on the ground, a camera that stays above hills | `assets/scripts/ridge.luau`, `assets/scripts/hill_camera.luau` |
| `CharacterController` movement and jumping over terrain; `FoliageBender` | `Player`, `assets/scripts/hiker.luau` |
| Motion matching on the ground (`MotionMatching` over Idle, Walk, Run and Sprint clips, read with `entity:motion_matching()`), the locomotion animation controller for jumps (`set_anim_param`, `anim_trigger`) | `Robot` (Mannequin M), `assets/scripts/hiker.luau` |
| Particles switched on from script (`set_emitting`), `emit_particles` dust, emissive flashes (`set_emissive`), point lights changed with `entity:set` | beacons, `Dust` |
| Positional audio (`audio.play`) | `assets/audio/impact.wav` |
| Exponential fog and the starter sky | `Environment` |
| Shared script state through `require` | `assets/scripts/ridge_state.luau` |
| Game UI: status bar, banner, controls panel, save toast | `HUD`, `assets/scripts/hud.luau` |
| Multiplayer: player template, network variables (`set_net`/`get_net`), authority checks, client prediction, `net.local_player()` | `Player`, beacons, `Ridge`; see Multiplayer above |
| Checkpoints: `save_state`/`load_state` keep the lit beacons and the clock | F5 / F9 |

## How it is built

The game rules are four hand-written Luau scripts in `assets/scripts` (plus the template's HUD
script). Everything else (terrain, scenes, project file, the copied template art) comes from
`tools/generate_ridge_run.py`, which takes a fresh 3D template project and rebuilds the sample
deterministically:

```sh
gamut new /tmp/ridge_template --template 3d
gamut check /tmp/ridge_template              # writes the template's .meta files
python3 samples/ridge_run/tools/generate_ridge_run.py /tmp/ridge_template samples/ridge_run
```

To change the landscape, edit `tools/terrain_ops.json` (the operations are those of
`gamut terrain --ops`, see the User Guide's Terrain section) and run the generator again.

## Tests

`tests/ridge.test.luau`, `tests/motion.test.luau` and `tests/autoplay.test.luau` are project tests (Window > Test Runner in
Studio, or `gamut test samples/ridge_run`). They check that the beacons sit on the terrain on
hilltops, that walking up to one lights its fire and glow and updates the HUD, that a checkpoint
restores lit and unlit beacons, that motion matching plays run frames while sprinting and idle frames at rest and hands jumps to the controller, and that the autopilot lights all five. CTest runs them as
`gamut_sample_ridge_run_tests`.

## Art

The character, animations, grass and rock textures, sky, impact sound and HUD script come from the
engine's 3D project template and are part of this repository under the same licence (Apache-2.0;
the textures and sky are CC0, see docs/THIRD_PARTY_AND_LICENSES.md). The beacons are built-in
primitives and the trees are generated by the engine.
