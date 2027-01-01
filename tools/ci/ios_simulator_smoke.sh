#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# iOS Simulator smoke test (ADR-2617): boot an iPhone simulator, install the app, run the bundled
# game for a fixed number of frames and copy back the player's screenshot and the app's log.
# Usage: ios_simulator_smoke.sh <GamutGame.app> <out-dir> [frames]
set -euo pipefail
app=$1
out=$2
frames=${3:-120}
mkdir -p "$out"
bundle_id=$(/usr/libexec/PlistBuddy -c "Print :CFBundleIdentifier" "$app/Info.plist")

# The newest available iPhone simulator.
udid=$(xcrun simctl list devices available -j | python3 -c '
import json, sys
devs = json.load(sys.stdin)["devices"]
best = None
for runtime, items in devs.items():
    if "iOS" not in runtime: continue
    for d in items:
        if d["name"].startswith("iPhone") and d.get("isAvailable", True):
            best = (runtime, d["udid"]) if best is None or runtime > best[0] else best
print(best[1] if best else "")')
if [ -z "$udid" ]; then echo "::error::no iPhone simulator is available"; xcrun simctl list devices; exit 1; fi
echo "simulator: $udid"
xcrun simctl boot "$udid" 2>/dev/null || true
xcrun simctl bootstatus "$udid" -b
xcrun simctl install "$udid" "$app"

status=0
# --console-pty streams the app's stdout/stderr and waits until it exits; a watchdog (perl's
# alarm: macOS has no `timeout`) stops a game that hangs, so its log and screen still come back.
limit=${GAMUT_IOS_SMOKE_SECONDS:-300}
perl -e 'alarm shift; exec @ARGV' "$limit" xcrun simctl launch --console-pty --terminate-running-process "$udid" "$bundle_id" \
    --frames "$frames" --screenshot smoke.png > "$out/app.log" 2>&1 || status=$?
if [ "$status" -eq 142 ]; then echo "::error::the game was still running after $limit s"; fi
# The system log of the app (crashes, Metal and SDL messages that do not reach stdout).
xcrun simctl spawn "$udid" log show --last 10m --style compact --predicate 'process == "GamutGame"' > "$out/system.log" 2>&1 || true
tail -n 80 "$out/system.log" || true
ls "$HOME/Library/Logs/DiagnosticReports" 2>/dev/null | grep -i gamut && cp "$HOME"/Library/Logs/DiagnosticReports/*Gamut* "$out/" 2>/dev/null || true
tail -n 60 "$out/app.log"
# Whatever the app did, also keep the simulator's own view of the screen.
xcrun simctl io "$udid" screenshot "$out/simulator.png" || true

data=$(xcrun simctl get_app_container "$udid" "$bundle_id" data)
if [ -f "$data/Documents/smoke.png" ]; then
    cp "$data/Documents/smoke.png" "$out/frame.png"
    echo "player screenshot: $(wc -c < "$out/frame.png") bytes"
else
    ls -la "$data/Documents" || true
    if [ -f "$data/Documents/gamut_error.txt" ]; then echo "::error::$(cat "$data/Documents/gamut_error.txt")"; cp "$data/Documents/gamut_error.txt" "$out/"; fi
    echo "::error::the game wrote no screenshot (exit status $status)"
    [ "$status" -eq 0 ] && status=1
fi
if ! grep -q "game ended after $frames frames" "$out/app.log" "$out/system.log"; then
    echo "::error::the game did not finish $frames frames"
    [ "$status" -eq 0 ] && status=1
fi
xcrun simctl terminate "$udid" "$bundle_id" 2>/dev/null || true
xcrun simctl shutdown "$udid" || true
exit "$status"
