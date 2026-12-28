#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Physical-GPU validation run for a rented or donated Linux machine (ADR-0459).
#
#   tools/hardware/run_validation.sh [--build-dir DIR] [--out DIR] [--skip-build] [--skip-deps]
#                                    [--bench-reps N] [--allow-software] [--no-werror]
#
# Builds Release with tests and benchmarks, then records, into one results folder:
#   - the machine (CPU, RAM, GPU, driver, Vulkan device list) and the exact revision,
#   - the whole ctest suite and the GPU suite on the machine's real Vulkan driver,
#   - the GPU suite on the OpenGL ES backend, a windowed player run and its screenshot,
#   - gamut.bench.v1 JSON from every benchmark executable (compare with tools/perf/compare_bench.py).
# It refuses to call a run "hardware" when Vulkan only reports a software device (lavapipe,
# llvmpipe, SwiftShader), unless --allow-software is passed; then the summary says so.
# --no-werror builds without -Werror, so a new compiler's warning cannot block a hardware run.
# Nothing is uploaded: copy the results folder (or the .tar.gz next to it) wherever you keep them.
set -uo pipefail

root="$(cd "$(dirname "$0")/../.." && pwd)"
build="$root/build/hw"
out=""
skip_build=0
skip_deps=0
bench_reps=15
allow_software=0
werror=ON
while [ $# -gt 0 ]; do
    case "$1" in
        --build-dir) build="$2"; shift ;;
        --out) out="$2"; shift ;;
        --skip-build) skip_build=1 ;;
        --skip-deps) skip_deps=1 ;;
        --bench-reps) bench_reps="$2"; shift ;;
        --allow-software) allow_software=1 ;;
        --no-werror) werror=OFF ;;
        -h|--help) sed -n '2,16p' "$0"; exit 0 ;;
        *) echo "unknown option: $1" >&2; exit 64 ;;
    esac
    shift
done
case "$bench_reps" in ''|*[!0-9]*) echo "--bench-reps needs a whole number" >&2; exit 64 ;; esac
[ "$(uname -s)" = "Linux" ] || { echo "run_validation.sh supports Linux only for now" >&2; exit 1; }

stamp="$(date -u +%Y%m%dT%H%M%SZ)"
rev="$(git -C "$root" rev-parse --short=12 HEAD 2>/dev/null || echo unknown)"
[ -n "$out" ] || out="$root/build/hardware-results/$stamp-$rev"
mkdir -p "$out"
log="$out/run.log"
summary="$out/SUMMARY.md"
: > "$log"
failures=0
declare -a steps=()

note() { echo "[hw] $*" | tee -a "$log"; }
# step NAME LOGFILE CMD... : runs CMD, keeps its output, records pass/fail without stopping the run.
step() {
    local name="$1" file="$2"; shift 2
    note "$name"
    if "$@" > "$out/$file" 2>&1; then
        steps+=("| $name | pass | \`$file\` |")
    else
        local code=$?
        steps+=("| $name | **fail (exit $code)** | \`$file\` |")
        failures=$((failures + 1))
    fi
}

if [ "$skip_deps" -eq 0 ]; then
    step "Install build packages" deps.log "$root/tools/setup/install_deps.sh"
    if command -v apt-get >/dev/null; then
        sudo_cmd=(); [ "$(id -u)" -ne 0 ] && sudo_cmd=(sudo)
        step "Install vulkan-tools and mesa-utils" deps-extra.log \
            "${sudo_cmd[@]}" env DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends vulkan-tools mesa-utils
    fi
fi

# Machine description.
{
    echo "date_utc: $stamp"
    echo "revision: $(git -C "$root" rev-parse HEAD 2>/dev/null || echo unknown)"
    echo "kernel: $(uname -srm)"
    [ -r /etc/os-release ] && . /etc/os-release && echo "os: ${PRETTY_NAME:-unknown}"
    echo "cpu: $(grep -m1 'model name' /proc/cpuinfo | cut -d: -f2- | sed 's/^ //')"
    echo "threads: $(nproc)"
    echo "memory: $(awk '/MemTotal/ {printf "%.1f GiB", $2/1048576}' /proc/meminfo)"
    if command -v nvidia-smi >/dev/null; then
        echo "nvidia: $(nvidia-smi --query-gpu=name,driver_version,memory.total --format=csv,noheader 2>/dev/null)"
    fi
    command -v lspci >/dev/null && lspci | grep -i -E 'vga|3d|display' | sed 's/^/pci: /'
} > "$out/machine.txt" 2>&1
command -v vulkaninfo >/dev/null && vulkaninfo --summary > "$out/vulkaninfo.txt" 2>&1
command -v glxinfo >/dev/null && xvfb-run -a glxinfo -B > "$out/glxinfo.txt" 2>&1

hardware_gpu=0
if [ -s "$out/vulkaninfo.txt" ]; then
    # A physical device line that is not a CPU/software implementation.
    if grep -E 'deviceType\s*=\s*PHYSICAL_DEVICE_TYPE_(DISCRETE|INTEGRATED)_GPU' "$out/vulkaninfo.txt" >/dev/null; then
        hardware_gpu=1
    fi
fi
if [ "$hardware_gpu" -eq 0 ] && [ "$allow_software" -eq 0 ]; then
    note "No hardware Vulkan device found (see vulkaninfo.txt). Install the GPU driver, or pass --allow-software."
    exit 3
fi

if [ "$skip_build" -eq 0 ]; then
    launcher=()
    command -v ccache >/dev/null && launcher=(-DCMAKE_C_COMPILER_LAUNCHER=ccache -DCMAKE_CXX_COMPILER_LAUNCHER=ccache)
    step "Configure (Release, tests, benchmarks)" configure.log \
        cmake -S "$root" -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DGAMUT_BUILD_TESTS=ON \
        -DGAMUT_BUILD_BENCHMARKS=ON -DGAMUT_WARNINGS_AS_ERRORS=$werror "${launcher[@]}"
    start=$(date +%s)
    step "Build" build.log cmake --build "$build" --parallel "$(nproc)"
    echo "build_seconds: $(( $(date +%s) - start ))" >> "$out/machine.txt"
fi
bin="$build/bin"
[ -x "$bin/gamut_gpu_tests" ] || { note "gamut_gpu_tests not built in $bin"; failures=$((failures + 1)); }

export SDL_VIDEO_DRIVER=offscreen
step "GPU suite on Vulkan" gpu-vulkan.log env GAMUT_REQUIRE_GPU=1 "$bin/gamut_gpu_tests"
grep '\[gamut\]' "$out/gpu-vulkan.log" > "$out/gpu-backend.txt" || true
step "GPU suite on OpenGL ES" gpu-gles.log env GAMUT_REQUIRE_GPU=1 GAMUT_GPU_DRIVER=gles "$bin/gamut_gpu_tests"
step "Full test suite" ctest.log env GAMUT_REQUIRE_GPU=1 ctest --test-dir "$build" --output-on-failure --parallel "$(( $(nproc) / 2 > 1 ? $(nproc) / 2 : 1 ))"
unset SDL_VIDEO_DRIVER

if command -v xvfb-run >/dev/null; then
    rm -rf "$out/smoke3d"
    step "Create 3D starter project" smoke-new.log "$bin/gamut" new "$out/smoke3d" --template 3d
    step "Windowed player, 300 frames" smoke-run.log \
        xvfb-run -a "$bin/gamut" run "$out/smoke3d" --frames 300 --screenshot "$out/player.png"
    step "Windowed player, 300 frames at 1920x1080" showcase.log \
        xvfb-run -a "$bin/gamut" run "$out/smoke3d" --frames 300 --width 1920 --height 1080 --screenshot "$out/showcase.png"
    rm -rf "$out/smoke3d"
fi
mkdir -p "$out/test_output"
cp "$build"/test_output/*.png "$out/test_output/" 2>/dev/null || true

mkdir -p "$out/bench"
for exe in "$bin"/gamut_bench_*; do
    [ -x "$exe" ] || continue
    name="$(basename "$exe")"
    step "Benchmark $name" "bench/$name.log" "$exe" --reps "$bench_reps" --json "$out/bench/$name.json"
done

{
    echo "# Gamut hardware validation: $stamp"
    echo
    if [ "$hardware_gpu" -eq 1 ]; then
        echo "Hardware Vulkan device present (see \`vulkaninfo.txt\`)."
    else
        echo "**No hardware Vulkan device: this run used a software renderer and is not a hardware result.**"
    fi
    echo
    echo '```'
    cat "$out/machine.txt"
    echo '```'
    echo
    echo "| Step | Result | Log |"
    echo "|---|---|---|"
    printf '%s\n' "${steps[@]}"
    echo
    echo "Failures: $failures. Compare benchmarks with \`tools/perf/compare_bench.py\` against a capture from the same machine."
} > "$summary"
tar -czf "$out.tar.gz" -C "$(dirname "$out")" "$(basename "$out")"
note "Results: $out (and $out.tar.gz). Failures: $failures"
[ "$failures" -eq 0 ]
