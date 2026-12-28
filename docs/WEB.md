# Web export (WebAssembly + WebGL 2)

Send someone a link and they play your game. That is the idea. It works in headless Chromium today,
and nowhere else has been tried yet.

Gamut games can be exported as a folder that runs in a web browser. Players open a link; nothing is installed.

Status: **experimental**. The player has run the 2D and No-Code 3D templates in headless Chromium on SwiftShader (CPU WebGL 2) only. It has never been run on a real GPU, on Firefox or Safari, on a phone, or uploaded to itch.io. See "Limits" below.

## Export a game

From Studio: File > Export, choose **Web browsers**, pick an empty folder and press Export. The option is greyed out when this copy of Gamut has no web player (the `web` folder beside the Studio program).

From the command line:

```sh
gamut export MyGame --out MyGame-web --target web
# or, with a web player from a custom build:
gamut export MyGame --out MyGame-web --target web --player build/web/bin/web
```

The folder holds `index.html`, `gamut_web.js`, `gamut_web.wasm` (about 28 MB, about 10 MB gzip-compressed) and `game/game.vpak`, plus `export.json` and the third-party notices.

## Test it locally

Browsers refuse to load WebAssembly from `file://`, so double-clicking `index.html` shows nothing. Serve the folder:

```sh
python3 -m http.server -d MyGame-web 8000
```

Then open <http://localhost:8000>.

## Publish it

- **itch.io:** zip the contents of the folder (with `index.html` at the top of the zip), create a project of kind "HTML", upload the zip and tick "This file will be played in the browser". Set the viewport to 1280x720 or enable full screen.
- **Any static host** (GitHub Pages, Netlify, your own server): upload the folder as it is. Serving `.wasm` with `Content-Type: application/wasm` and gzip or brotli compression makes it start faster.

The web player needs no special headers: it uses no threads, so `SharedArrayBuffer` and cross-origin isolation are not required.

## Build the web player

You only need this to change the engine; release downloads include the player.

```sh
git clone https://github.com/emscripten-core/emsdk.git ~/emsdk
~/emsdk/emsdk install latest && ~/emsdk/emsdk activate latest
source ~/emsdk/emsdk_env.sh
emcmake cmake -S . -B build/web -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DGAMUT_BUILD_TOOLS=OFF -DGAMUT_BUILD_TESTS=OFF -DGAMUT_BUILD_SAMPLES=OFF -DGAMUT_BUILD_BENCHMARKS=OFF
ninja -C build/web gamut_web
```

The output is `build/web/bin/web/gamut_web.{html,js,wasm}`. Copy that `web` folder next to `gamut_editor` (or pass it with `--player`) so Studio and `gamut export` can find it. Built and tested with Emscripten 7.0.5.

## How it works

- `apps/web/main.cpp` runs the normal player (`player::run`) on `/game/game.vpak`. `apps/web/shell.html` downloads the pack with a progress bar and writes it into Emscripten's in-memory file system before `main` starts.
- Rendering uses the OpenGL ES 3.0 back end on WebGL 2. Shaders are the GLSL ES 3.00 that back end generates.
- There are no threads. The job system runs jobs inline, packs and navigation build on one thread, and the frame loop yields to the browser with `emscripten_sleep(0)` (ASYNCIFY) every frame.
- `fs::user_data_dir()` is `/persist/gamut`, an IDBFS mount that the page loads before `main` and writes back to IndexedDB every 3 s, so saves survive a reload.
- The texture profile is `web`: levels above 2048 px are dropped, ASTC variants are removed, and large model textures are compressed to BC7. Where the browser has no `EXT_texture_compression_bptc` (most phones), the back end decodes BC7 on the CPU at load.

## Limits

- Only checked in headless Chromium with SwiftShader. There the 2D template matches the native player; the 3D template takes about 70 s to its first frame and runs at a few frames per second, because every pixel is shaded on the CPU. Real-GPU frame rates are unknown.
- Loading a scene blocks the page: without threads, asset decoding and shader compilation run on the browser's main thread.
- Audio starts only after the player clicks or presses a key (browser autoplay rules).
- No networking: ENet uses UDP, which browsers do not allow. Multiplayer templates export but cannot connect.
- Escape does not quit (a browser tab cannot close itself).
- Save games and settings are kept in the browser's IndexedDB (`/persist`), written every 3 s and when the tab is hidden. Games served from the same site (all itch.io HTML games share one origin) share that store, each in its own folder. Clearing site data deletes the saves.
- Native plugins are not loaded. The download is large (about 10 MB of compressed engine plus the game pack).
