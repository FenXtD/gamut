#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Builds the mutation fuzzers in tools/fuzz with AddressSanitizer and UBSan and runs them
# (ADR-1317). Usage: tools/fuzz/run.sh [iterations] [seed]. The defaults (20000, 1) take well
# under a minute; the campaign recorded in ADR-1317 used 200000 (heightmaps) and 1500000 (IES).
# json_zip_fuzz links the rest of gamut_core from build/dev, so build gamut_core there first
# (cmake --preset dev && cmake --build build/dev --target gamut_core).
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
iters=${1:-20000}
seed=${2:-1}
out=${GAMUT_FUZZ_DIR:-$root/build/fuzz}
cxx=${CXX:-g++}
mkdir -p "$out"
flags=(-std=c++20 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined -D_GLIBCXX_ASSERTIONS)
includes=()
for d in "$root"/engine/*/include; do includes+=("-I$d"); done

"$cxx" "${flags[@]}" "${includes[@]}" -I"$root/engine/terrain/src" -I"$root/third_party/stb" \
    "$root/tools/fuzz/heightmap_fuzz.cpp" "$root/engine/terrain/src/heightmap_formats.cpp" -o "$out/heightmap_fuzz"
"$cxx" "${flags[@]}" "${includes[@]}" "$root/tools/fuzz/ies_fuzz.cpp" "$root/engine/assets/src/ies.cpp" -o "$out/ies_fuzz"
(cd "$root/tests/data/heightmaps" && "$out/heightmap_fuzz" "$iters" "$seed" *.exr *.tif *.pfm)
"$out/ies_fuzz" "$iters" "$seed"

core="$root/build/dev/engine/core/libgamut_core.a"
if [[ -f "$core" ]]; then
    "$cxx" "${flags[@]}" "${includes[@]}" -I"$root/build/dev/engine/core/include" -I"$root/build/dev/engine/core" \
        "$root/tools/fuzz/json_zip_fuzz.cpp" "$root/engine/core/src/json.cpp" "$root/engine/core/src/zip.cpp" "$core" -lpthread \
        -o "$out/json_zip_fuzz"
    "$out/json_zip_fuzz" "$iters" "$seed"
else
    echo "run.sh: $core not found; skipping json_zip_fuzz" >&2
fi

# text_formats_fuzz (ADR-1336) links gamut_gameui, gamut_gameplay and their dependencies from
# build/dev (cmake --build build/dev --target gamut_gameui gamut_gameplay); the parsers it
# exercises are recompiled here with the sanitizers.
dev="$root/build/dev"
if [[ -f "$dev/engine/gameui/libgamut_gameui.a" && -f "$dev/engine/gameplay/libgamut_gameplay.a" ]]; then
    "$cxx" "${flags[@]}" "${includes[@]}" "$root/tools/fuzz/text_formats_fuzz.cpp" \
        "$root"/engine/gameplay/src/{dialogue,data_table,curve,input_map}.cpp "$root/engine/core/src/text_search.cpp" \
        "$root"/engine/gameui/src/{localization_exchange,localization_formats,plural,gameui}.cpp \
        "$dev/engine/gameui/libgamut_gameui.a" "$dev/engine/gameplay/libgamut_gameplay.a" "$dev/engine/scene/libgamut_scene.a" \
        "$dev/engine/ecs/libgamut_ecs.a" "$core" "$dev/libgamut_zstd.a" "$dev/libgamut_monocypher.a" -ldl -lpthread \
        -o "$out/text_formats_fuzz"
    "$out/text_formats_fuzz" "$iters" "$seed"
else
    echo "run.sh: gamut_gameui / gamut_gameplay not built in build/dev; skipping text_formats_fuzz" >&2
fi
# character_formats_fuzz (ADR-1424) links every library in build/dev (cmake --build build/dev);
# the parsers it exercises are recompiled here with the sanitizers.
if [[ -f "$dev/engine/anatomy/libgamut_anatomy.a" && -f "$dev/engine/human/libgamut_human.a" && -f "$dev/engine/traffic/libgamut_traffic.a" ]]; then
    "$cxx" "${flags[@]}" "${includes[@]}" -I"$dev/engine/core/include" -I"$root/engine/anatomy/src" -DGAMUT_ROOT="\"$root\"" \
        "$root/tools/fuzz/character_formats_fuzz.cpp" \
        "$root"/engine/anatomy/src/{capture,mimic_creator,mimic_appearance,mimic_heritage,anatomy,tissue}.cpp \
        "$root"/engine/human/src/{human,proxy}.cpp "$root/engine/traffic/src/traffic.cpp" \
        "$root/engine/gameplay/src/framework.cpp" "$root"/engine/animation/src/{expression,retarget}.cpp \
        -Wl,--start-group "$dev"/engine/*/lib*.a "$dev"/lib*.a -Wl,--end-group -ldl -lpthread \
        -o "$out/character_formats_fuzz"
    "$out/character_formats_fuzz" "$iters" "$seed"
else
    echo "run.sh: gamut_anatomy / gamut_human / gamut_traffic not built in build/dev; skipping character_formats_fuzz" >&2
fi
echo "run.sh: no sanitizer reports"
