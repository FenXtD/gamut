#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Coverage-guided fuzzing with libFuzzer (ADR-2497) of the glTF importer, the KTX2 reader and the
# `.vpak` reader, under AddressSanitizer and UBSan. The parsers are recompiled with clang, using
# the flags the plain build gave them (libfuzzer/flags.py), so they carry coverage
# instrumentation; everything else is linked from a plain build (default build/dev; build
# gamut_core, gamut_render and gamut_assets there first).
#
# Usage: tools/fuzz/libfuzzer.sh [seconds per target]   (default 60)
#        tools/fuzz/libfuzzer.sh --seeds                   rewrite the seed inputs of the corpus
#        tools/fuzz/libfuzzer.sh --replay <target> <file>  run one saved input
# Each target starts from its stored corpus (tools/fuzz/corpus/<target>) and keeps what it finds
# in $GAMUT_FUZZ_DIR/corpus/<target>; set GAMUT_LIBFUZZER_MERGE=1 to merge the new coverage back
# into the stored corpus (a minimised set) after the run. Environment, shared with run.sh:
#   GAMUT_FUZZ_LIBS       build directory the libraries are linked from (default build/dev)
#   GAMUT_FUZZ_DIR        where the fuzzers are built (default build/fuzz)
#   GAMUT_FUZZ_ARTIFACTS  where reproducers are written (default $GAMUT_FUZZ_DIR/artifacts)
#   CLANG / CLANGXX       compilers (default clang / clang++)
# A failing input is written as <target>-crash-<sha1> (or -leak-, -oom-, -timeout-) with a .txt
# beside it giving the replay command. Every target runs even after one fails.
set -uo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
out=${GAMUT_FUZZ_DIR:-$root/build/fuzz}
dev=${GAMUT_FUZZ_LIBS:-$root/build/dev}
cc=${CLANG:-clang}
cxx=${CLANGXX:-clang++}
artifacts=${GAMUT_FUZZ_ARTIFACTS:-$out/artifacts}
targets=(${GAMUT_LIBFUZZER_TARGETS:-gltf ktx2 vpak})
mkdir -p "$out/libfuzzer" "$artifacts"
artifacts=$(cd "$artifacts" && pwd)
san=(-fsanitize=address,undefined -fno-sanitize-recover=undefined -g -O1 -D_GLIBCXX_ASSERTIONS)
includes=()
for d in "$root"/engine/*/include; do includes+=("-I$d"); done
# The importer's archives pull in the RHI and physics, which need SDL and the other libraries
# built from source into _deps.
libs=(-Wl,--start-group "$dev"/engine/*/lib*.a "$dev"/lib*.a $(find "$dev/_deps" -name '*.a' 2>/dev/null) -Wl,--end-group
      -ldl -lpthread -lm)

# instrument <object> <source suffix>: recompiles one engine source with coverage instrumentation.
instrument() {
    local obj=$1 info file flags
    info=$(python3 "$root/tools/fuzz/libfuzzer/flags.py" "$dev/compile_commands.json" "$2") || return 1
    file=$(sed -n 1p <<<"$info")
    flags=$(sed -n 2p <<<"$info")
    local compiler=$cxx
    [[ $file == *.c ]] && compiler=$cc
    eval "\"$compiler\" -c ${san[*]} -fsanitize=fuzzer-no-link -w $flags \"$file\" -o \"$obj\""
}
# build <target> <source suffixes...>: the instrumented sources plus the target's entry point.
build() {
    local t=$1; shift
    local objs=() i=0
    for s in "$@"; do
        local obj="$out/libfuzzer/$t-$i.o"
        instrument "$obj" "$s" || return 1
        objs+=("$obj"); i=$((i + 1))
    done
    "$cxx" -std=c++20 "${san[@]}" -fsanitize=fuzzer "${includes[@]}" -I"$dev/engine/core/include" \
        "$root/tools/fuzz/libfuzzer/${t}_libfuzzer.cpp" "${objs[@]}" "${libs[@]}" -o "$out/${t}_libfuzzer"
}
build_target() {
    case $1 in
    gltf) build gltf engine/assets/src/importers.cpp engine/assets/src/cgltf_impl.c ;;
    ktx2) build ktx2 engine/render/src/ktx2_image.cpp engine/render/src/image.cpp transcoder/basisu_transcoder.cpp ;;
    vpak) build vpak engine/core/src/pack.cpp ;;
    esac
}

if [[ ${1:-} == --seeds ]]; then
    python3 "$root/tools/fuzz/libfuzzer/make_gltf_seeds.py" "$root/tools/fuzz/corpus/gltf" || exit 1
    mkdir -p "$root/tools/fuzz/corpus/ktx2" "$root/tools/fuzz/corpus/vpak"
    cp "$root"/tests/data/ktx2/*.ktx2 "$root/tools/fuzz/corpus/ktx2/"
    g++ -std=c++20 "${includes[@]}" -I"$dev/engine/core/include" "$root/tools/fuzz/libfuzzer/make_vpak_seeds.cpp" \
        "${libs[@]}" -o "$out/make_vpak_seeds" && "$out/make_vpak_seeds" "$root/tools/fuzz/corpus/vpak"
    exit
fi
if [[ ${1:-} == --replay ]]; then
    [[ $# == 3 ]] || { echo "usage: $0 --replay <gltf|ktx2|vpak> <file>" >&2; exit 2; }
    [[ -x $out/${2}_libfuzzer ]] || build_target "$2" || exit 1
    exec "$out/${2}_libfuzzer" "$3"
fi
seconds=${1:-60}
export ASAN_OPTIONS=${ASAN_OPTIONS:-handle_abort=1:detect_leaks=1}
export UBSAN_OPTIONS=${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=1}
failed=()
for t in "${targets[@]}"; do
    echo "libfuzzer.sh: $t (${seconds} s)"
    if ! build_target "$t"; then failed+=("$t (build)"); continue; fi
    work="$out/corpus/$t"
    mkdir -p "$work"
    dict=()
    [[ -f $root/tools/fuzz/libfuzzer/$t.dict ]] && dict=(-dict="$root/tools/fuzz/libfuzzer/$t.dict")
    before=$(ls "$artifacts" | wc -l)
    if ! "$out/${t}_libfuzzer" "$work" "$root/tools/fuzz/corpus/$t" "${dict[@]}" -max_total_time="$seconds" \
        -rss_limit_mb=2560 -timeout=30 -max_len=131072 -print_final_stats=1 -artifact_prefix="$artifacts/$t-" 2>&1 |
        tail -n 60; then
        failed+=("$t")
        echo "libfuzzer.sh: $t FAILED" >&2
    fi
    for f in "$artifacts/$t"-*; do
        [[ -f $f && $f != *.txt && ! -f $f.txt ]] || continue
        echo "tools/fuzz/libfuzzer.sh --replay $t $(basename "$f")" > "$f.txt"
    done
    (( $(ls "$artifacts" | wc -l) > before )) && [[ ! " ${failed[*]} " == *" $t "* ]] && failed+=("$t")
    if [[ ${GAMUT_LIBFUZZER_MERGE:-0} == 1 ]]; then
        mkdir -p "$out/merge/$t"
        "$out/${t}_libfuzzer" -merge=1 "$out/merge/$t" "$root/tools/fuzz/corpus/$t" "$work" 2>&1 | tail -n 2
        rm -rf "$root/tools/fuzz/corpus/$t" && mv "$out/merge/$t" "$root/tools/fuzz/corpus/$t"
    fi
done
if (( ${#failed[@]} )); then
    echo "libfuzzer.sh: FAILED: ${failed[*]}; reproducers in $artifacts" >&2
    ls -l "$artifacts" >&2
    exit 1
fi
echo "libfuzzer.sh: no sanitizer reports"
