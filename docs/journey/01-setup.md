# 1. Set up your machine

There's no installer yet, so the first hour is you and a C++ compiler getting to know each other.
It's a one-time cost. Put the kettle on while CMake downloads half the internet (a pinned,
checksummed half, I promise).

By the end of this chapter you'll have the three Gamut programs built, a project made from a
template, and the Studio open on it.

| Program | What it is |
|---|---|
| `gamut` | The command-line tool. It creates, runs, checks, tests, profiles and exports projects. |
| `gamut_editor` | The Studio, where you build scenes, write scripts and press Play. |
| `gamut_player` | The runtime that ships inside your exported game. You rarely start it yourself. |

## Install the tools

Clone the repository and let the setup script install what your platform needs:

```bash
git clone https://github.com/FenXtD/gamut.git
cd gamut
tools/setup/install_deps.sh          # Linux and macOS; on Windows install Visual Studio 2022 with C++
python3 tools/setup/check_env.py     # lists anything still missing and exits non-zero if so
```

On Windows you need Visual Studio 2022 (17.8 or newer) with "Desktop development with C++", Python
3.10+ and Git. The full table is in [Getting started](../GETTING_STARTED.md#1-install-the-tools).

## Build

Pick a preset. `studio` builds just the Studio, the player and the CLI, which is all you need for
this journey. `dev` adds every test suite, if you want to work on the engine itself.

```bash
cmake --preset studio
cmake --build --preset studio
B=build/studio/bin
```

The first build is the slow one: roughly 40 minutes on 2 cores for a full Debug build with tests.
Later builds only recompile what changed. Install `ccache` (and `mold` on Linux) and the build uses
them without being asked.

## Make your first project

Gamut ships eleven templates. List them, then make one:

```bash
$B/gamut templates
$B/gamut new Sandbox --template nocode
$B/gamut run Sandbox
```

A window opens with a side-scrolling level. Run with A and D (or the arrows), jump with Space,
double jump in the air, and stomp a slime. That entire level is made of Behaviours with no script,
and you'll build one like it yourself in the next chapter.

| Template | What you get |
|---|---|
| `nocode` | A complete 2D platformer made from Behaviours: double jump, coins, stompable slimes, spikes, checkpoint, goal, score, lives, timer. |
| `nocode3d` | A third-person obstacle course over lava with coins, a patrolling robot, a turret and a gold gate. |
| `firstperson` | A sunny first-person course: walk, look, climb, collect, reach the tower. |
| `horror` | A dark L-shaped hallway with dying lamps, fog, film grain and a flashlight that runs out of battery. |
| `bodycam` | A rainy warehouse yard through a grainy chest camera, with a REC overlay and evidence to find. |
| `2d` | A Luau-scripted platformer on Box2D with a one-way ledge, a swinging lantern and coins. |
| `3d` | A scripted Mannequin character, physics crates, a hinged gate, a companion that follows on the navmesh. |
| `multiplayer` | A networked coin arena you host and join. |
| `simulation` | 576 entities driven by native systems and a scripted orbit camera. |
| `empty`, `empty2d` | A camera and a sun, or just an orthographic camera. Start from zero. |

The 3D and multiplayer templates come with a Mannequin M starter character. Pass
`--character none` if you plan to bring your own.

## Open the Studio

```bash
$B/gamut_editor Sandbox
```

Run it with no argument for the launcher, where the Samples, New, Recent and Learn pages live. A few
switches are worth knowing:

| Command | What it does |
|---|---|
| `$B/gamut_editor --lesson 2d` | Opens the guided 2D lesson (`3d` for the 3D one). |
| `$B/gamut_editor --page samples` | Opens the launcher on the samples page. |
| `$B/gamut_editor Sandbox --layout scripting` | Opens with a layout: `default`, `level-design`, `animation`, `scripting` or `debugging`. |
| `$B/gamut_editor --new MyGame --template horror` | Creates a project and opens it. |
| `$B/gamut_editor --safe-mode` | Starts without your saved layout and preferences, for when something got weird. |

### A tour in one minute

1. Workspaces run across the top. Build is where you place things. World holds terrain, lighting and
   streaming. Logic has scripts and graphs, Art has materials and the Asset Store, and Animate
   covers clips and controllers. Characters has the Character Creator. Audio, UI and Debug do what
   they say, and Ship is where exports happen.
2. The Hierarchy lists what's in the scene. The Inspector shows the selected object's components.
3. Play is Ctrl+P (or Alt+P). Play runs on a copy, so Stop puts everything back the way it was.
   Click the viewport so the game gets your keyboard.
4. Ctrl+Shift+P opens the command palette. If you're not sure where a feature lives, type its name.
5. F2 opens Help.
6. Edit > Preferences sets your experience level. Guided hides the advanced panels, Creator is the
   middle ground, and Expert shows everything.

The first time a project opens, a Getting Started checklist appears under the Hierarchy. It has
seven steps: add an object, move it, change a setting, give it a behaviour, press Play, save, and
export. Each one ticks itself off when you do it, and each has a button that does it for you.
Do them all once. It takes five minutes and you'll know your way around after.

## The shape of a project

```text
Sandbox/
  gamut.project          name, startup scene, window, quality, input actions, network settings
  scenes/main.vscene     scenes are JSON, so they diff and merge in git
  assets/
    scripts/             Luau (.luau) and visual scripts (.vgraph)
    prefabs/             reusable objects (.vprefab)
    textures/ audio/ models/ materials/ anim/ ...
  tests/                 automated playtests (.test.luau), from chapter 9
```

Paths inside scripts and components are relative to `assets/`, so a Script component points at
`scripts/player.luau` and prefabs spawn as `prefabs/crate.vprefab`.

## Four commands you'll use all the time

```bash
$B/gamut run Sandbox                              # play it in a window
$B/gamut check Sandbox                            # find every broken script, scene and reference
$B/gamut simulate Sandbox --frames 600 --hold D   # play headless for 10 seconds holding D
$B/gamut export Sandbox --out Sandbox-export      # a build you can zip and send
```

`gamut check` is worth running often. It catches problems like a `scene.load` that names a level
which doesn't exist before a player ever finds them.

## Things to try

1. Open each template once with `gamut new` and `gamut run`. Fifteen minutes, and you'll know which
   one is closest to the game in your head.
2. Clone [gamut-demo-projects](https://github.com/FenXtD/gamut-demo-projects) next to your `gamut` folder (release packages already have
   it as `samples/`) and open the launcher's Samples page. Ruin Runner (`platformer`), the dungeon
   crawler and Robot Arena are complete scripted games, and the code is commented for you to steal
   from.

Next: [2. Your first game, no code](02-first-game-without-code.md).
