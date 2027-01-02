# Script API versioning

Your scripts should not break because the engine updated. This page explains how the Luau API is
versioned and frozen so they don't.

Gamut game scripts (Luau; every function, member and callback with its arguments is listed in the
[Luau script reference](SCRIPT_REFERENCE.md)) are written against a **script API version** `MAJOR.MINOR`, separate from the engine
version. Decision record: ADR-0155 in [TECHNOLOGY_DECISIONS.md](TECHNOLOGY_DECISIONS.md).

## What counts as the API

- Globals Gamut adds to the sandbox and the functions in them (`scene.find`, `input.action`,
  `save.checkpoint`, `require`, ...). Standard Luau libraries (`math`, `string`, `vector`, ...)
  follow the Luau version and are not included.
- Methods of `Entity` and `Bridge` (`entity:get`, `bridge:request`, ...).
- Members of `Entity` and whether they are writable (`entity.position` read/write,
  `entity.id` read-only).
- Callbacks the engine calls on script instances (`start`, `update`, `on_trigger_enter`, ...).

- Since 1.16, the Luau signature of each function, method and `Entity` member
  (`scene.find: (name: string) -> Entity?`, `entity.position: vector`; ADR-2400).

Not included: the fields of returned tables (typed `{[string]: any}`) and the arguments of callbacks.

## Compatibility rules

| Change | Version change |
|---|---|
| Add a function, library, method, member or callback; make a read-only member writable | MINOR + 1 |
| Remove or rename any of the above; make a writable member read-only | MAJOR + 1, MINOR = 0 |
| Change a recorded signature (add an optional argument, change a type) | MINOR + 1 |
| Behaviour or bug fix with the same names and signatures | none |

A project written for `1.2` runs on engines providing `1.2`, `1.3`, ... but not `1.1` (missing
symbols) or `2.x` (the scripts must be ported).

## In a project

`gamut.project` holds `"script_api": "1.0"`. New projects get the engine's current version.
Projects saved before versioning existed have no key and are read as `1.0`. When the engine
cannot run the project's scripts:

- `gamut check` reports a project error naming both versions;
- the player, `gamut run`/`simulate` and Studio's play mode refuse to start scripts
  (`ScriptHost::create` returns `VersionMismatch`).

`gamut info <project>` and `gamut version` print the versions.

## Autocomplete in external editors

New projects contain `gamut.d.luau`, a Luau definition file declaring every global, library
function and Entity/Bridge member of this API, plus `.vscode/settings.json` that
loads it into [luau-lsp](https://github.com/JohnnyMorganz/luau-lsp) and
`.vscode/extensions.json` recommending that extension. Open the project folder in VS Code,
install luau-lsp when asked, and scripts get completion for `scene.`, `self.entity:` and the
rest, with misspelt engine names underlined. Other editors with luau-lsp (Neovim, Zed, Helix)
use the same file through `luau-lsp.types.definitionFiles`, and `luau-lsp analyze
--no-flags-enabled --platform=standard --definitions=@gamut=gamut.d.luau script.luau` checks
scripts from the command line (the stock `luau-analyze` cannot load definition files).
`--no-flags-enabled` keeps the type checker that the VS Code extension uses by default; with
every flag on, luau-lsp 1.71 uses the new solver, which does not report misspelt names in
non-strict scripts.

After upgrading the engine, refresh the file with `gamut script-api --luau-defs <project>`
(existing `.vscode` files are kept). Since API 1.16 the file is typed from the recorded signatures,
so luau-lsp shows each function's arguments and flags wrong argument types; returned tables are
`{[string]: any}`, so their fields are not checked. The file for the current API is also in the
repository as `engine/script/api/gamut.d.luau`.

## Versions

| Version | Added | Snapshot |
|---|---|---|
| 1.0 | First frozen API | `gamut_script_api_1.0.json` |
| 1.1 | `entity:ragdoll_get_up`; `entity:set_vehicle_input`, `entity:vehicle_state`; `entity:ui_value`, `entity:set_ui_value` and the `on_value_changed` and `on_submit` callbacks; `entity:find_descendant`, `entity:attach`; `entity:cloth_state`, `entity:cloth_impulse`, `entity:set_wind` | `gamut_script_api_1.1.json` |
| 1.2 | `net.rewind_raycast` and the `rewinds` and `rewinds_clamped` fields of `net.stats()`; `audio.set_reverb_damping`, `audio.reverb_damping` and the `damping` field of `audio.acoustics()`; `audio.set_ducking` and `audio.ducking`; `entity:set_render_layer`, `entity:render_layer`; `entity:set_peripheral`, `entity:peripheral`; `entity.world_forward`, `world_right`, `world_up`; `loc.plural`, `loc.plural_category`; `loc.ordinal`, `loc.ordinal_category`; `entity:set_hand_pose`, `entity:set_hand_curl`, `entity:hand_pose` (hand poses); `entity:set_body`, `entity:body`; `entity:set_gaze`, `entity:blink`, `entity:gaze`; `entity:set_emotion`, `entity:emotion`, `entity:react`; `entity:talk`, `entity:is_talking`, `dialogue.get`, `dialogue.set`, `dialogue.active`, `dialogue.stop`, `dialogue.check`; `entity:set_text_count`, `entity:shown_text`; `entity:anim_events`; `input.capture_mouse`, `input.mouse_captured`; `game.add_score`, `game.score`, `game.win`, `game.lose`, `entity:hurt`, `entity:heal`; `graphics.quality`, `graphics.set_quality`, `graphics.render_scale`, `graphics.set_render_scale`, `graphics.fps`, `graphics.set_draw_world`, `graphics.draw_world`, `game.quit`; `audio.microphone_start`, `audio.microphone_stop`, `audio.microphone`; `terrain.brush`, `terrain.reset`; `ai.query`; `world.available`, `world.name`, `world.cells`, `world.state`, `world.is_loaded`, `world.cell_at`, `world.cell_of`, `world.stats` and the `on_cell_loaded`, `on_cell_unloaded` callbacks; `world.pin`, `world.unpin`, `world.is_pinned`, `world.set_layer`, `world.layer`, `world.layers` and the `layers` and `pinned` fields of `world.cells()` entries; `traffic.available`, `traffic.stats`, `traffic.nearest_road`, `traffic.route_time`; `physics.layer`, `physics.mask`, `physics.layer_name`; the `send_kbps`, `relevant` and `deferred` fields of server-side `net.clients()` entries and the `entities_deferred` field of `net.stats()`; `cvar.get`, `cvar.set`, `cvar.add`, `cvar.exec`, `cvar.list`; `spline.length`, `spline.sample`, `spline.closest`; `input.text` | `gamut_script_api_1.2.json` |
| 1.3 | `data.get`, `data.rows`, `data.keys`, `data.columns`; `ui.safe_area`; `curve.eval`, `curve.sample`, `curve.range`, `curve.channels` | `gamut_script_api_1.3.json` |
| 1.4 | `entity:set_face_weights`, `entity:face_performance`; `loc.plural_range`, `loc.plural_range_category`; `loc.select`; `audio.define_snapshot`, `audio.start_snapshot`, `audio.stop_snapshot`, `audio.snapshot_weight`; `physics.query_mask`; `terrain.paint_detail`, `terrain.set_paint_detail`; `audio.set_reverb_impulse`, `audio.reverb_impulse` | `gamut_script_api_1.4.json` |
| 1.5 | `entity:embody_state`, `entity:embody_hit`, `entity:embody_injure`, `entity:embody_injury`, `entity:embody_heal`, `entity:embody_step`, `entity:embody_reset` | `gamut_script_api_1.5.json` |
| 1.6 | `entity:interact`, `entity:interact_focus`, `entity:interactable_state` and the `on_interact` callback | `gamut_script_api_1.6.json` |
| 1.7 | `entity:make_ik_rig`, `entity:remove_ik_rig` | `gamut_script_api_1.7.json` |
| 1.8 | `entity:motion_matching` | `gamut_script_api_1.8.json` |
| 1.9 | `traffic.signals`, `traffic.set_signal_timing`, `traffic.spawn` | `gamut_script_api_1.9.json` |
| 1.10 | The `on_link_clicked` callback for rich-text `<link>` spans | `gamut_script_api_1.10.json` |
| 1.11 | `ui.focused_link`, `ui.hovered_link` and `ui.focus_link` for keyboard navigation over rich-text links | `gamut_script_api_1.11.json` |
| 1.12 | `input.composition` for input-method (IME) readings | `gamut_script_api_1.12.json` |
| 1.13 | `entity:mass_properties()` for a body's mass, centre of mass and inertia | `gamut_script_api_1.13.json` |
| 1.14 | `entity:set_text_range`, `entity:set_text_choice`, `entity:set_text_params` for keyed text (ADR-1574) | `gamut_script_api_1.14.json` |
| 1.15 | `data.peek` and `data.value` for reading data-table rows and cells without copying (ADR-1604) | `gamut_script_api_1.15.json` |
| 1.18 | The `xr` library: `xr.active`, `xr.head`, `xr.hand` and `xr.vibrate` for headset and controller poses and haptics under `gamut run --xr` (ADR-2450) | `gamut_script_api_1.18.json` |
| 1.19 | The `procgen` library: `procgen.evaluate` returns a procedural graph's points (ADR-2503) and `procgen.point` a spawned object's point (ADR-2690); `Entity:add_class`, `remove_class` and `has_class` for UI style sheet classes (ADR-2513); `input.mouse_position` and `input.mouse_delta` are typed as returning a vector, as they always did (ADR-2522); smart objects: `ai.reserve_object`, `reserve_slot`, `release_object`, `reservation` and `object_slots` (ADR-2683); `nav.agent_types` and an optional `agent_type` argument on `nav.find_path`, `nearest`, `raycast` and `random_point` (ADR-2699); optional `flip_x`, `flip_y` and `rotation` arguments on `Entity:fill_tiles` and `rotation` on `Entity:set_tile`, and a fourth `rotation` return from `Entity:tile` (ADR-2685) | `gamut_script_api_1.19.json` |
| 1.17 | `Entity:set_look` and `Entity:look` (issue #28); `game.set_paused`, `game.paused`, `time.scale`, `time.set_scale`, `time.real_delta`, `time.real_now` and the `on_paused_update` callback (issue #29); an optional `{ recursive = true }` options table for `set_visible`, `visible` and `set_peripheral` (issue #34) | `gamut_script_api_1.17.json` |
| 1.16 | No new symbols; the snapshot records the Luau signature of every function, method and `Entity` member (ADR-2400) | `gamut_script_api_1.16.json` |
The repository has no release tag yet, so 1.1 was extended in place by four commits after it was first frozen (2c44a8b, 4d0b22b, f3194ce and the ADR-0205 cloth commit). That is allowed while no engine with 1.1 has been released. After the first release, every addition needs a new minor version.

## For engine developers

Each released API version is frozen as `engine/script/api/gamut_script_api_<version>.json`.
`gamut_script_tests` ("script api: the bindings match the frozen snapshots") fails when the
bindings differ from the newest snapshot, and lists the added (`+`) and removed (`-`) symbols and
the version the change needs. To change the API:

1. Add or change the binding.
2. Raise `kScriptApiVersion` in `engine/script/include/gamut/script/api.hpp` as the table above
   says.
3. Run `gamut script-api --write engine/script/api` to freeze the new version (older snapshots
   stay; they prove each step followed the rules).
4. `gamut script-api --check engine/script/api` (or the test) must pass.

Removing a symbol is a major version: also document the port in the CHANGELOG.

To retire a library function, Entity method or Entity property (`Entity.velocity`), deprecate it first: add an entry
(symbol, the API version, the replacement and an optional note) to the list in
`engine/script/src/api.cpp`. The symbol keeps working, the Studio Script Editor warns on every
line that names it, and the running game logs one warning per VM with the script and line the
first time it is called. Remove it only in the next major version.
