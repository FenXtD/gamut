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

Not included: argument lists and types, and the fields of returned tables.

## Compatibility rules

| Change | Version change |
|---|---|
| Add a function, library, method, member or callback; make a read-only member writable | MINOR + 1 |
| Remove or rename any of the above; make a writable member read-only | MAJOR + 1, MINOR = 0 |
| Behaviour or bug fix with the same names | none |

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
function and Entity/Bridge member of this API (ADR-0434), plus `.vscode/settings.json` that
loads it into [luau-lsp](https://github.com/JohnnyMorganz/luau-lsp) and
`.vscode/extensions.json` recommending that extension. Open the project folder in VS Code,
install luau-lsp when asked, and scripts get completion for `scene.`, `self.entity:` and the
rest, with misspelt engine names underlined. Other editors with luau-lsp (Neovim, Zed, Helix)
use the same file through `luau-lsp.types.definitionFiles`, and `luau-analyze
--definitions=gamut.d.luau script.luau` checks scripts from the command line.

After upgrading the engine, refresh the file with `gamut script-api --luau-defs <project>`
(existing `.vscode` files are kept). The snapshot has no argument lists, so functions accept
any arguments and return `any`: completion and unknown-name checks work, argument checks do not.

## Versions

| Version | Added | Snapshot |
|---|---|---|
| 1.0 | First frozen API (ADR-0155) | `gamut_script_api_1.0.json` |
| 1.1 | `entity:ragdoll_get_up` (ADR-0158); `entity:set_vehicle_input`, `entity:vehicle_state` (ADR-0166); `entity:ui_value`, `entity:set_ui_value` and the `on_value_changed` and `on_submit` callbacks (ADR-0169); `entity:find_descendant`, `entity:attach` (ADR-0181); `entity:cloth_state`, `entity:cloth_impulse`, `entity:set_wind` (ADR-0205) | `gamut_script_api_1.1.json` |
| 1.2 | `net.rewind_raycast` and the `rewinds` and `rewinds_clamped` fields of `net.stats()` (ADR-0271); `audio.set_reverb_damping`, `audio.reverb_damping` and the `damping` field of `audio.acoustics()` (ADR-0273); `audio.set_ducking` and `audio.ducking` (ADR-0281); `entity:set_render_layer`, `entity:render_layer` (ADR-0282); `entity:set_peripheral`, `entity:peripheral` (ADR-0284); `entity.world_forward`, `world_right`, `world_up` (ADR-0285); `loc.plural`, `loc.plural_category` (ADR-0286); `loc.ordinal`, `loc.ordinal_category` (ADR-0294); `entity:set_hand_pose`, `entity:set_hand_curl`, `entity:hand_pose` (hand poses); `entity:set_body`, `entity:body` (ADR-0352); `entity:set_gaze`, `entity:blink`, `entity:gaze` (ADR-0362); `entity:set_emotion`, `entity:emotion`, `entity:react` (ADR-0364); `entity:talk`, `entity:is_talking`, `dialogue.get`, `dialogue.set`, `dialogue.active`, `dialogue.stop`, `dialogue.check` (ADR-0351); `entity:set_text_count`, `entity:shown_text` (ADR-0296); `entity:anim_events` (ADR-0321); `input.capture_mouse`, `input.mouse_captured` (ADR-0343); `game.add_score`, `game.score`, `game.win`, `game.lose`, `entity:hurt`, `entity:heal` (ADR-0344); `graphics.quality`, `graphics.set_quality`, `graphics.render_scale`, `graphics.set_render_scale`, `graphics.fps`, `graphics.set_draw_world`, `graphics.draw_world`, `game.quit` (ADR-0404); `audio.microphone_start`, `audio.microphone_stop`, `audio.microphone` (ADR-0393); `terrain.brush`, `terrain.reset` (ADR-0406); `ai.query` (ADR-0460); `world.available`, `world.name`, `world.cells`, `world.state`, `world.is_loaded`, `world.cell_at`, `world.cell_of`, `world.stats` and the `on_cell_loaded`, `on_cell_unloaded` callbacks (ADR-0472); `world.pin`, `world.unpin`, `world.is_pinned`, `world.set_layer`, `world.layer`, `world.layers` and the `layers` and `pinned` fields of `world.cells()` entries (ADR-0713); `traffic.available`, `traffic.stats`, `traffic.nearest_road`, `traffic.route_time` (ADR-0473); `physics.layer`, `physics.mask`, `physics.layer_name` (ADR-0505); the `send_kbps`, `relevant` and `deferred` fields of server-side `net.clients()` entries and the `entities_deferred` field of `net.stats()` (ADR-0506); `cvar.get`, `cvar.set`, `cvar.add`, `cvar.exec`, `cvar.list` (ADR-0513); `spline.length`, `spline.sample`, `spline.closest` (ADR-0596); `input.text` (ADR-1056) | `gamut_script_api_1.2.json` |
| 1.3 | `data.get`, `data.rows`, `data.keys`, `data.columns` (ADR-1153); `ui.safe_area` (ADR-1155); `curve.eval`, `curve.sample`, `curve.range`, `curve.channels` (ADR-1158) | `gamut_script_api_1.3.json` |
| 1.4 | `entity:set_face_weights`, `entity:face_performance` (ADR-1193); `loc.plural_range`, `loc.plural_range_category` (ADR-1194); `loc.select` (ADR-1196); `audio.define_snapshot`, `audio.start_snapshot`, `audio.stop_snapshot`, `audio.snapshot_weight` (ADR-1238); `physics.query_mask` (ADR-1288); `terrain.paint_detail`, `terrain.set_paint_detail` (ADR-1295); `audio.set_reverb_impulse`, `audio.reverb_impulse` (ADR-1297) | `gamut_script_api_1.4.json` |
| 1.5 | `entity:embody_state`, `entity:embody_hit`, `entity:embody_injure`, `entity:embody_injury`, `entity:embody_heal`, `entity:embody_step`, `entity:embody_reset` (ADR-1321) | `gamut_script_api_1.5.json` |
| 1.6 | `entity:interact`, `entity:interact_focus`, `entity:interactable_state` and the `on_interact` callback (ADR-1339) | `gamut_script_api_1.6.json` |
| 1.7 | `entity:make_ik_rig`, `entity:remove_ik_rig` (ADR-1344) | `gamut_script_api_1.7.json` |
| 1.8 | `entity:motion_matching` (ADR-1360) | `gamut_script_api_1.8.json` |
| 1.9 | `traffic.signals`, `traffic.set_signal_timing`, `traffic.spawn` (ADR-1436) | `gamut_script_api_1.9.json` |
| 1.10 | The `on_link_clicked` callback for rich-text `<link>` spans (ADR-1458) | `gamut_script_api_1.10.json` |
| 1.11 | `ui.focused_link`, `ui.hovered_link` and `ui.focus_link` for keyboard navigation over rich-text links (ADR-1461) | `gamut_script_api_1.11.json` |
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

To retire a library function, Entity method or Entity property (`Entity.velocity`, ADR-1195), deprecate it first (ADR-1187): add an entry
(symbol, the API version, the replacement and an optional note) to the list in
`engine/script/src/api.cpp`. The symbol keeps working, the Studio Script Editor warns on every
line that names it, and the running game logs one warning per VM with the script and line the
first time it is called. Remove it only in the next major version.
