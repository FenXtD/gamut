# Native plugins

Plugins let you add C or C++ to a game without rebuilding the engine. The ABI is versioned, so a
plugin you build today keeps loading after an engine update.

Gamut loads native plugins: shared libraries (`.so`, `.dll`, `.dylib`) that add per-frame
systems and functions to a game without rebuilding the engine. Luau scripts call plugin
functions with `plugins.call`. The design and its reasons are in ADR-0078
(docs/TECHNOLOGY_DECISIONS.md).

Plugins are trusted native code. They run in the game process with full access to the machine,
like the engine itself. Only install plugins you would run as a program. Native plugins are not
a modding system for untrusted content; see "Limitations" below.

## Quick start

```sh
gamut plugins MyGame --new hello                   # plugins/hello with a C template
cmake -S MyGame/plugins/hello -B MyGame/plugins/hello/build
cmake --build MyGame/plugins/hello/build --config Release
gamut plugins MyGame                               # hello 0.1.0 ready
gamut plugins MyGame --load                        # loads it: system plugin.hello.spin, function hello.greet
gamut check MyGame                                 # manifest, dependency and library checks
```

In any script:

```lua
if plugins.has("hello.greet") then
    log.info(plugins.call("hello.greet", { who = "world" }))   -- "hello from hello"
end
```

`gamut run`, `gamut simulate`, `gamut serve` and the exported player all load
`<project>/plugins` before the first frame. `gamut export` copies each plugin's manifest and the
library for the export platform to `game/plugins/`, next to `game.vpak` (shared libraries cannot
be loaded from inside an archive), and lists them under `"plugins"` in `export.json`.

## Layout

```
MyGame/
  gamut.project
  plugins/
    hello/
      hello.vplugin          manifest (required)
      bin/hello.so           built library (path set in the manifest)
      src/hello.c            sources (only the manifest and library are needed at run time)
      include/gamut/plugin/gamut_plugin.h   the SDK header, copied by --new
      CMakeLists.txt
```

Each plugin lives in `plugins/<name>/`, and its manifest is `<name>.vplugin`. The scaffold puts
`build/` and `bin/` in a `.gitignore`.

## Manifest (`.vplugin`)

```json
{
  "name": "terrain_tools",
  "version": "1.2.0",
  "api": "1.0",
  "description": "Erosion and scatter helpers.",
  "entry": "gamut_plugin_entry",
  "libraries": {
    "linux": "bin/terrain_tools.so",
    "windows": "bin/terrain_tools.dll",
    "macos": "bin/terrain_tools.dylib"
  },
  "dependencies": { "core_utils": ">=1.1" },
  "targets": ["player", "editor"],
  "enabled": true
}
```

| Field | Required | Meaning |
|---|---|---|
| `name` | yes | 1-64 characters of `[a-z0-9_]`, unique in the project; also the directory name and the prefix of the plugin's systems and functions |
| `version` | yes | `major.minor.patch` (missing parts are 0; pre-release suffixes are rejected) |
| `api` | yes | The plugin API version the plugin needs. The engine loads it only when the major matches and the minor is not newer than the engine's |
| `description` | no | Shown by tools |
| `entry` | no | Exported entry function, default `gamut_plugin_entry` |
| `libraries` | no | Library path per platform key, relative to the plugin directory; absolute paths and `..` are rejected |
| `dependencies` | no | Plugin name to minimum version (`"1.1"` or `">=1.1"`); dependencies initialize first |
| `targets` | no | Which hosts load it: `"player"` (run, simulate, serve, exported games) and/or `"editor"`; default both |
| `enabled` | no | `false` keeps the plugin installed but unloaded |

## Load order and failures

1. Every `plugins/*/*.vplugin` is read in path order. An invalid manifest is reported and skipped.
2. Disabled plugins and plugins for another target are skipped.
3. Plugins with a duplicate name, an incompatible `api`, a missing or too-old dependency, or a
   dependency cycle are rejected, and so is every plugin that depends on them.
4. The rest load in dependency order (ties by name). For each one the engine loads the library,
   finds the entry, checks the API version the plugin was built against, and calls `init`.
5. If any step fails, the plugin is marked failed, the systems and functions it registered are
   removed, and the plugins that depend on it are skipped. Other plugins still load.
6. At exit, plugins shut down in reverse init order and their libraries are unloaded. Systems a
   plugin added stop running first.

`gamut plugins <project> --load` prints each plugin's state (`loaded`, `failed`, `rejected`,
`skipped`, `disabled`) with the reason, for example:

```
crashy                   1.0.0      failed: init failed: missing config file
needs_crashy             1.0.0      skipped: dependency 'crashy' did not load
future                   1.0.0      rejected: needs plugin API 1.4, host provides 1.0
```

## Writing a plugin (C ABI)

Plugins include only `gamut/plugin/gamut_plugin.h`, a C header with no engine code to link.
They can be written in C, C++ (with `extern "C"` entry points), Rust, Zig or any language that
can export a C function. The engine never passes C++ types across the boundary.

```c
#include "gamut/plugin/gamut_plugin.h"

static const GamutHostApi* host;
static const GamutSystemsV1* systems;
static const GamutSceneV1* scene_api;

static void bob(void* user, GamutScene* scene, float dt) {
    GamutEntity e = scene_api->find_by_name(scene, "Buoy");
    float p[3];
    if (e && scene_api->get_position(scene, e, p) == GAMUT_PLUGIN_OK) {
        p[1] += dt;
        scene_api->set_position(scene, e, p);
    }
}

static int init(void* user) {
    return systems->add_system(host->host, "bob", GAMUT_PHASE_UPDATE, bob, 0);
}

GAMUT_PLUGIN_EXPORT int gamut_plugin_entry(const GamutHostApi* h, GamutPluginDesc* out) {
    if (h->api_major != GAMUT_PLUGIN_API_MAJOR) return GAMUT_PLUGIN_ERROR;
    host = h;
    systems = h->get_interface(h->host, GAMUT_SYSTEMS_INTERFACE_1);
    scene_api = h->get_interface(h->host, GAMUT_SCENE_INTERFACE_1);
    if (!systems || !scene_api) return GAMUT_PLUGIN_ERROR;
    out->struct_size = sizeof *out;
    out->api_major = GAMUT_PLUGIN_API_MAJOR;
    out->api_minor = GAMUT_PLUGIN_API_MINOR;
    out->init = init;
    return GAMUT_PLUGIN_OK;
}
```

### Interfaces (API 1.2)

| Name | Functions |
|---|---|
| `gamut.log.1` | `write(host, level, message)`: engine log under `plugin.<name>` |
| `gamut.systems.1` | `add_system(host, name, phase, fn, user)`: a per-frame system `plugin.<plugin>.<name>` in PreUpdate, FixedUpdate, Update or PostUpdate; only during `init` |
| `gamut.systems.2` (API 1.2) | `add_system(host, name, phase, fn, user, options)` with `GamutSystemOptions` (ADR-0708): `after`/`before` (comma-separated full system names), `interval`/`offset`, and `parallel` with `reads`/`writes` keys (component names such as `Transform`, or any shared key; `*` = everything) under the engine's parallel-batch rules (ADR-0305). A parallel system may run on a worker thread beside non-conflicting systems: it must be thread-safe, touch only what it declares, and make no structural change (`gamut.scene.1` `create` returns `GAMUT_NULL_ENTITY` and `destroy` does nothing inside it, with an error in the log). Set the manifest's `"api"` to `"1.2"` when you use it |
| `gamut.scene.1` | `find_by_name`, `create`, `destroy`, `alive`, `entity_count`, `get_name`, `get/set_position`, `get/set_rotation` (quaternion xyzw), `get/set_scale`, `parent`; valid inside a system callback |
| `gamut.editor.1` (API 1.1, editor host only) | `add_command(host, name, label, fn, user)` (only during `init`) adds a Studio command `<plugin>.<name>` shown in the Plugins menu, the Plugins panel and the command palette as `label`; `fn(user, scene)` edits the open scene and returns `GAMUT_PLUGIN_OK` or an error after `host->set_error`. `notify(host, message, is_error)` shows a Studio notification and logs it |
| `gamut.editor.2` (API 1.3, editor host only; ADR-0966) | The `gamut.editor.1` functions plus, during `init`: `add_panel(host, name, title, fn, user)` (a Studio window `<plugin>.<name>`, opened from Plugins > Panels; `fn(user, ui, scene)` each frame it is open), `add_inspector(host, component, fn, user)` (`fn(user, ui, scene, entity)` draws the component's Inspector section), `add_gizmo(host, component, fn, user)` (`fn(user, draw, scene, entity)` for each selected entity with the component; draw with `draw_line(draw, a, b, rgba)` and `draw_circle(draw, center, normal, radius, rgba)`; `handle_point(draw, key, rgba)` (ADR-1071, check `struct_size` first) shows a draggable square at the entity-local `[x, y, z]` stored under `key` in the gizmo's component, which Studio moves on the horizontal plane through it (Shift: facing the camera, snapping with the gizmo step) and writes back live, one undo step per drag, Escape or right click cancels), `add_component_type(host, component, label, defaults_json)` (listed in Add Component under Plugins). `request_command(host, name)` (after `init`) queues one of the plugin's commands; Studio runs it as one undo step at the start of the next frame. The scene passed to panels, inspectors and gizmos is read-only |
| `gamut.components.1` (API 1.3; ADR-0966) | `has`, `get_json(scene, entity, component, buffer, cap)` (returns the full length or `GAMUT_NO_COMPONENT`), `set_json` (a JSON object), `remove`, `each(scene, component, fn, user)` (`fn` returns non-zero to stop). Plugin components are JSON objects saved with the scene; engine component names are refused, and writes fail inside parallel systems and on read-only scenes |
| `gamut.ui.1` (Studio only; ADR-0966) | Widgets for panel and inspector callbacks: `text`, `text_muted`, `heading`, `separator`, `same_line`, `button`, `checkbox`, `slider_float`, `drag_float3`, `input_text`, `color_edit`, `combo`. In an inspector, `field_float`, `field_int`, `field_bool`, `field_text`, `field_vec3` and `field_color` read a key of the inspected component (or the fallback) and write it back as one undo step when edited. Functions return non-zero when the value changed or the button was pressed |
| `gamut.functions.1` | `register_function(host, name, fn, user)` (only during `init`) as `<plugin>.<name>`; inside a function, `set_result(result, json)` and `set_error(result, message)`; `call(host, full_name, args_json, buffer, cap, out_len)` to call another plugin's function |

Plugin functions take and return JSON text, so Luau tables, strings, numbers, booleans and nil
cross without shared types. The engine checks that arguments and results are valid JSON.

`host->set_error(host->host, "why")` before returning an error from the entry or `init` puts the
reason in diagnostics.

### Rules

- Everything runs on the simulation thread. Strings and the `GamutScene*` passed to a callback
  are valid only during that call.
- Do not throw C++ exceptions or `longjmp` out of a callback.
- Entity handles are 64-bit values with a generation; `0` is never a live entity. A destroyed
  entity's handle stays dead even if its slot is reused.
- Keep the `GamutHostApi*` pointer; it stays valid until `shutdown` returns.

## Plugins in the Studio

When a project opens (not in safe mode), the Studio reads every manifest under `plugins/` and
loads the ones whose `targets` include `"editor"` in an editor host. Only editor hosts serve
`gamut.editor.1`, so the same library can check `get_interface(..., GAMUT_EDITOR_INTERFACE_1)`
and add commands only when it runs inside the Studio:

```c
static const GamutEditorV1* editor; /* NULL in the player */

static int add_marker(void* user, GamutScene* scene) {
    GamutEntity e = scene_api->create(scene, "Marker", 0);
    editor->notify(host->host, "added a marker", 0);
    return e ? GAMUT_PLUGIN_OK : GAMUT_PLUGIN_ERROR;
}

static int init(void* user) {
    if (editor) editor->add_command(host->host, "add_marker", "Add Marker", add_marker, 0);
    return GAMUT_PLUGIN_OK;
}
/* in gamut_plugin_entry: editor = h->get_interface(h->host, GAMUT_EDITOR_INTERFACE_1); */
```

- Running a command records the whole scene before and after and adds one undo step
  ("Plugin: <label>") if anything changed; a command that fails leaves no undo step and its
  reason appears as a notification.
- The **Plugins** panel (Window > Tools > Plugins, or the Plugins menu) lists every manifest with
  its Studio state and its state in the last Play session, the reason for any failure, what it
  registered, an Enabled checkbox (rewrites `enabled` in the manifest and reloads), a Run button
  per command, the CMake build command for plugins whose library is not built yet, and a
  New Plugin field that writes the same template as `gamut plugins --new`.
- **Automatic hot reload** (ADR-0707): while you edit, the Studio checks `plugins/` once a
  second. When a manifest or this platform's library changes (or a plugin folder appears or
  goes away) and stays unchanged for half a second, the editor plugins reload by themselves
  and a notification says so. Libraries are loaded from copies in `.gamut/cache/plugins/`, so
  you can rebuild a plugin while it is loaded, on Windows too. Play/Stop uses the same copies.
- **Reload** rescans `plugins/` and reloads the editor plugins at once. **Unload** releases
  them and pauses automatic reloading until the next Reload.
- **Play** unloads the editor plugins and loads the `"player"` plugins fresh, like `gamut run`:
  their systems tick, `plugins.call` reaches their functions, and failures appear as
  notifications. **Stop** unloads them and reloads the editor plugins, so each Play starts from
  a clean `init`.
- Editor plugins' systems do not tick while editing; commands are the way to act on the scene.

## Compatibility promise

- `GAMUT_PLUGIN_API_MAJOR` changes only for a breaking change. A plugin built for API 1.x loads
  on any engine offering 1.y with y >= x.
- A minor version only adds interfaces. A published interface (for example `gamut.scene.1`)
  never changes layout or behaviour. New or changed functions ship as a new name
  (`gamut.scene.2`) and the old name keeps working.
- Every struct starts with `struct_size`, so the engine can tell which fields a plugin knows.
- `tests/plugin/abi_layout_tests.cpp` pins the offset of every field and the size of every
  published struct at compile time (ADR-1271), so a moved, removed or resized field fails the
  build. A field appended to an existing struct (as `handle_point` was, ADR-1071) needs a new pin
  there and a `struct_size` check before use.
- The engine checks both the manifest's `api` (before loading the library) and the version the
  library reports it was built against (after loading).

## Limitations

- No sandbox: plugins are native code with full process access. A crash in a plugin crashes the
  game (and writes a crash report, docs/DIAGNOSTICS.md).
- `gamut run` and exported games load plugins once at startup; restart to pick up a rebuilt
  library. Only the Studio reloads automatically, and only while editing (not during Play).
- State inside a plugin does not survive a reload: it gets `shutdown` then a fresh `init`.
- Changes are found by file size and modification time; a rewrite that keeps both (within the
  filesystem's clock resolution) is missed until the next change or a manual Reload.
- Editor commands receive the whole scene but not the selection, and cannot add panels,
  inspectors or viewport drawing.
- No custom components, renderer hooks, asset importers or physics callbacks through the C ABI
  yet; plugins change transforms, create and destroy entities, log, and serve functions.
- `gamut export` copies libraries for the host platform only and does not sign them.
