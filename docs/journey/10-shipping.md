# 10. Shipping

A game nobody can run is a very elaborate screenshot. This chapter gets yours out of the Studio and
onto other people's machines: desktop, phone and browser. It also sets up a robot that rebuilds it
every time you push. Shipping is a skill too, and the first time is the hardest.

## Before you export

```bash
$B/gamut check MyGame        # exits 1 on any error: scripts, scenes, prefabs, materials, trees, dialogue...
$B/gamut test MyGame         # your playtests and recorded runs from chapter 9
$B/gamut migrate MyGame      # lists files from older Gamut versions that would be upgraded
```

Then the boring list that saves you an embarrassing patch:

1. Edit > Project Settings: the game's name, startup scene, window size, vsync and default quality.
2. A window icon: `"window": { "icon": "assets/textures/icon.png" }` in `gamut.project`.
3. Credits: `CREDITS.md` lists every Asset Store item and its licence. Put the attribution ones on
   a credits screen.
4. A title screen and a quit button. Game Rules' Title field is the zero-effort version.
5. Play the whole thing once at Low quality.

## Desktop

```bash
$B/gamut export MyGame --out build/MyGame
./build/MyGame/MyGame
```

The export re-imports stale assets, validates everything, and writes the player executable,
`game/game.vpak` (cooked assets, byte-reproducible, zstd-compressed),
`THIRD_PARTY_NOTICES.txt` and `export.json`. It builds for the platform you're on. Zip the folder
and send it.

| Platform | Extra |
|---|---|
| Linux | `--bundle appimage` makes a single double-clickable `MyGame.AppImage` (needs `appimagetool`) |
| macOS | The export is a `MyGame.app` bundle with your icon. It isn't notarized, so players right-click > Open the first time |
| Windows | A folder with `MyGame.exe` |

In the Studio, File > Export Game opens the same thing as a dialog. Save your settings there as a
preset, which is stored in `export_presets.json` in the project, and reuse it from the terminal:

```bash
$B/gamut export MyGame --list-presets
$B/gamut export MyGame --preset "Steam build" --out build/steam
```

### Sign the pack

```bash
$B/gamut pack keygen --out mygame.key                    # once; keep it private and out of git
$B/gamut export MyGame --out build/MyGame --sign-key mygame.key
$B/gamut pack verify build/MyGame/game/game.vpak
```

A signed game refuses to start if someone swaps `game.vpak` for a pack your key didn't sign.
The key is written into the shipped executable, so editing `export.json` doesn't get around it.
That protects the content, not the executable, so for store releases also code-sign the
executable with your platform's tools. The export can run them for you once everything is written:

```bash
$B/gamut export MyGame --out build/MyGame --sign-key mygame.key \
    --sign-command "codesign --force --options runtime --sign 'Developer ID Application: Me' {path}" \
    --dry-run-hooks   # prints the command; drop it to run
```

Touch input is there: `input.touch_count()` and `input.touch(i)` give normalised finger positions.
Put on-screen buttons on a UiCanvas, and test at the phone preview sizes in the UI Editor.

## Web

```bash
$B/gamut export MyGame --out MyGame-web --target web
python3 -m http.server -d MyGame-web 8000      # browsers won't load WebAssembly from file://
```

Open <http://localhost:8000>. For itch.io, zip the folder's contents with `index.html` at the top,
make an HTML project and tick "played in the browser". Any static host (GitHub Pages, Netlify)
works as is, and no special headers are needed. Web export is experimental. It has only run in
headless Chromium so far. [Web export](../WEB.md) lists the limits.

## Continuous integration

```bash
$B/gamut ci MyGame                      # writes .github/workflows/gamut.yml in your game's repo
$B/gamut ci MyGame --engine-ref <commit>   # pin the engine so builds repeat
$B/gamut ci MyGame --provider gitlab    # .gitlab-ci.yml instead
```

Commit the file. From then on, every push and pull request builds Gamut, then imports, checks,
simulates for 600 frames, runs your tests (with a JUnit report) and exports. The exported Linux game
is uploaded as a downloadable artifact. Version Control > Add CI Workflow in the Studio does the same.

## Working with other people

1. Scenes are JSON, so they diff in git. `gamut merge base ours theirs --output merged.vscene`
   merges two people's edits to the same scene entity by entity, and the Studio's Version Control
   panel has branches, merging and Git LFS locks for big binary files.
2. Commit `gamut.project`, `scenes/`, `assets/`, `tests/` and `export_presets.json`. Don't commit
   the `.gamut/` folder (per-machine state), signing keys or build output.
3. If something crashes, `gamut diagnose MyGame --out bug.zip` collects crash reports, logs and
   check results, with your user name and paths blanked out. Nothing is uploaded.

## Things to try

1. Export for your own platform and run it on a machine that has never seen Gamut.
2. Put a web build on itch.io and send the link to three friends. Watch them play without saying
   anything. It's painful and it's the most useful thing you'll do all month.
3. Add `gamut ci` and break a test on purpose, to see the red cross before a player does.

Next: [11. Recipes for big games](11-recipes-for-big-games.md).
