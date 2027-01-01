#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Builds the mutation fuzzers in tools/fuzz with AddressSanitizer and UBSan and runs them
# (ADR-1317). Usage: tools/fuzz/run.sh [iterations] [seed]. The defaults (20000, 1) take well
# under a minute; the campaign recorded in ADR-1317 used 200000 (heightmaps) and 1500000 (IES).
# json_zip_fuzz links the rest of gamut_core from build/dev, so build gamut_core there first
# (cmake --preset dev && cmake --build build/dev --target gamut_core).
#
# CI (.github/workflows/fuzz.yml, ADR-2300) and local runs share these environment variables:
#   GAMUT_FUZZ_LIBS       build directory the libraries are linked from (default build/dev)
#   GAMUT_FUZZ_DIR        where the fuzzers are built (default build/fuzz)
#   GAMUT_FUZZ_ARTIFACTS  where reproducers are written (default $GAMUT_FUZZ_DIR/artifacts)
#   GAMUT_FUZZ_SECONDS    time budget per fuzzer; a fuzzer stops cleanly when it is spent
#   GAMUT_FUZZ_REQUIRE_ALL=1  fail instead of skipping a fuzzer whose libraries are not built
# Every fuzzer runs even after one fails, so one run collects every reproducer. A failing input
# is written as <fuzzer>-<target>-seed<seed>.bin with a .txt giving the replay command.
set -uo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
iters=${1:-20000}
seed=${2:-1}
out=${GAMUT_FUZZ_DIR:-$root/build/fuzz}
artifacts=${GAMUT_FUZZ_ARTIFACTS:-$out/artifacts}
mkdir -p "$artifacts"
export GAMUT_FUZZ_ARTIFACTS=$(cd "$artifacts" && pwd)
# ASan reports aborts (failed _GLIBCXX_ASSERTIONS checks) too, so they also leave a reproducer.
export ASAN_OPTIONS=${ASAN_OPTIONS:-handle_abort=1:detect_leaks=1}
export UBSAN_OPTIONS=${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=1}
failed=()
skipped=()
# fuzz <name> <command...>: runs one fuzzer and records a failure without stopping the script.
fuzz() {
    local name=$1; shift
    echo "run.sh: $name (iterations $iters, seed $seed)"
    if ! "$@"; then failed+=("$name"); echo "run.sh: $name FAILED" >&2; fi
}
skip() {
    skipped+=("$1")
    echo "run.sh: $2; skipping $1" >&2
}
# compile <name> <args...>: builds one fuzzer; a build failure counts as a failure of that fuzzer.
compile() {
    local name=$1; shift
    if ! "$cxx" "$@" -o "$out/$name"; then failed+=("$name (build)"); return 1; fi
}
cxx=${CXX:-g++}
mkdir -p "$out"
flags=(-std=c++20 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined -D_GLIBCXX_ASSERTIONS)
includes=()
for d in "$root"/engine/*/include; do includes+=("-I$d"); done

dev=${GAMUT_FUZZ_LIBS:-$root/build/dev}

compile heightmap_fuzz "${flags[@]}" "${includes[@]}" -I"$root/engine/terrain/src" -I"$root/third_party/stb" \
    "$root/tools/fuzz/heightmap_fuzz.cpp" "$root/engine/terrain/src/heightmap_formats.cpp" &&
    fuzz heightmap_fuzz "$out/heightmap_fuzz" "$iters" "$seed" "$root"/tests/data/heightmaps/*.{exr,tif,pfm}
compile ies_fuzz "${flags[@]}" "${includes[@]}" "$root/tools/fuzz/ies_fuzz.cpp" "$root/engine/assets/src/ies.cpp" &&
    fuzz ies_fuzz "$out/ies_fuzz" "$iters" "$seed"

core="$dev/engine/core/libgamut_core.a"
if [[ -f "$core" ]]; then
    compile json_zip_fuzz "${flags[@]}" "${includes[@]}" -I"$dev/engine/core/include" -I"$dev/engine/core" \
        "$root/tools/fuzz/json_zip_fuzz.cpp" "$root/engine/core/src/json.cpp" "$root/engine/core/src/zip.cpp" "$core" -lpthread &&
        fuzz json_zip_fuzz "$out/json_zip_fuzz" "$iters" "$seed"
else
    skip json_zip_fuzz "$core not found"
fi

# text_formats_fuzz (ADR-1336) links gamut_gameui, gamut_gameplay and their dependencies from
# build/dev (cmake --build build/dev --target gamut_gameui gamut_gameplay); the parsers it
# exercises are recompiled here with the sanitizers.
if [[ -f "$dev/engine/gameui/libgamut_gameui.a" && -f "$dev/engine/gameplay/libgamut_gameplay.a" ]]; then
    compile text_formats_fuzz "${flags[@]}" "${includes[@]}" "$root/tools/fuzz/text_formats_fuzz.cpp" \
        "$root"/engine/gameplay/src/{dialogue,data_table,curve,input_map}.cpp "$root/engine/core/src/text_search.cpp" \
        "$root"/engine/gameui/src/{localization_exchange,localization_formats,plural,gameui}.cpp \
        "$dev/engine/gameui/libgamut_gameui.a" "$dev/engine/gameplay/libgamut_gameplay.a" "$dev/engine/scene/libgamut_scene.a" \
        "$dev/engine/ecs/libgamut_ecs.a" "$core" "$dev/libgamut_zstd.a" "$dev/libgamut_monocypher.a" -ldl -lpthread &&
        fuzz text_formats_fuzz "$out/text_formats_fuzz" "$iters" "$seed"
else
    skip text_formats_fuzz "gamut_gameui / gamut_gameplay not built in $dev"
fi
# character_formats_fuzz (ADR-1424) links every library in build/dev (cmake --build build/dev);
# the parsers it exercises are recompiled here with the sanitizers.
if [[ -f "$dev/engine/anatomy/libgamut_anatomy.a" && -f "$dev/engine/human/libgamut_human.a" && -f "$dev/engine/traffic/libgamut_traffic.a" ]]; then
    compile character_formats_fuzz "${flags[@]}" "${includes[@]}" -I"$dev/engine/core/include" -I"$root/engine/anatomy/src" -DGAMUT_ROOT="\"$root\"" \
        "$root/tools/fuzz/character_formats_fuzz.cpp" \
        "$root"/engine/anatomy/src/{capture,mimic_creator,mimic_appearance,mimic_heritage,mimic_conform,anatomy,tissue}.cpp \
        "$root"/engine/human/src/{human,proxy}.cpp "$root/engine/traffic/src/traffic.cpp" \
        "$root/engine/gameplay/src/framework.cpp" "$root"/engine/animation/src/{expression,retarget}.cpp \
        -Wl,--start-group "$dev"/engine/*/lib*.a "$dev"/lib*.a -Wl,--end-group -ldl -lpthread &&
        fuzz character_formats_fuzz "$out/character_formats_fuzz" "$iters" "$seed"
else
    skip character_formats_fuzz "gamut_anatomy / gamut_human / gamut_traffic not built in $dev"
fi

# alembic_fuzz (ADR-2302) links gamut_groom and its dependencies from build/dev
# (cmake --build build/dev --target gamut_groom); the Alembic reader is recompiled here with the
# sanitizers. The seeds are the fixtures written by the reference Alembic library.
if [[ -f "$dev/engine/groom/libgamut_groom.a" ]]; then
    compile alembic_fuzz "${flags[@]}" "${includes[@]}" -I"$dev/engine/core/include" \
        "$root/tools/fuzz/alembic_fuzz.cpp" "$root/engine/groom/src/alembic.cpp" \
        -Wl,--start-group "$dev"/engine/*/lib*.a "$dev"/lib*.a -Wl,--end-group -ldl -lpthread &&
        fuzz alembic_fuzz "$out/alembic_fuzz" "$iters" "$seed" "$root"/tests/data/groom/*.abc
else
    skip alembic_fuzz "gamut_groom not built in $dev"
fi

# collab_fuzz (ADR-2616) links gamut_collab and its dependencies from build/dev
# (cmake --build build/dev --target gamut_collab); the collaboration module is recompiled here
# with the sanitizers. The seeds are recorded from a session it runs itself.
if [[ -f "$dev/engine/collab/libgamut_collab.a" ]]; then
    compile collab_fuzz "${flags[@]}" "${includes[@]}" -I"$dev/engine/core/include" \
        "$root/tools/fuzz/collab_fuzz.cpp" "$root"/engine/collab/src/{merge,protocol,host,client,session}.cpp \
        -Wl,--start-group "$dev"/engine/*/lib*.a "$dev"/lib*.a -Wl,--end-group -ldl -lpthread &&
        fuzz collab_fuzz "$out/collab_fuzz" "$iters" "$seed"
else
    skip collab_fuzz "gamut_collab not built in $dev"
fi

if (( ${#skipped[@]} )) && [[ ${GAMUT_FUZZ_REQUIRE_ALL:-0} == 1 ]]; then
    failed+=("${skipped[@]/%/ (not built)}")
fi
if (( ${#failed[@]} )); then
    echo "run.sh: FAILED: ${failed[*]}; reproducers in $GAMUT_FUZZ_ARTIFACTS" >&2
    ls -l "$GAMUT_FUZZ_ARTIFACTS" >&2
    exit 1
fi
echo "run.sh: no sanitizer reports${skipped[*]:+ (skipped: ${skipped[*]})}"
