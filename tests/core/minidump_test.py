#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""End-to-end test of out-of-process minidumps (ADR-2620).

    minidump_test.py <crash_probe> <gamut_crash_handler> <repo root>

Runs crash_probe, which starts a crash::Session with the handler and dereferences null. Checks
that the handler (a separate process) wrote crash-*.dmp, that the text report names it, and
that tools/crash/minidump.py reads the exception and symbolises the crashing frame to
crash::trigger's null store.
"""
import glob
import os
import subprocess
import sys
import tempfile


def main() -> int:
    probe, handler, root = sys.argv[1:4]
    sys.path.insert(0, os.path.join(root, "tools", "crash"))
    import minidump  # noqa: E402

    with tempfile.TemporaryDirectory() as tmp:
        run = subprocess.run([probe, tmp, handler, "segv"], capture_output=True, text=True, timeout=120)
        print(run.stdout, run.stderr, sep="\n")
        if "minidumps_active: 1" not in run.stdout:
            print("FAIL: the handler did not start")
            return 1
        if run.returncode >= 0:
            print(f"FAIL: the probe did not die from a signal (exit {run.returncode})")
            return 1
        dumps = glob.glob(os.path.join(tmp, "crashes", "crash-*-crash_probe.dmp"))
        reports = glob.glob(os.path.join(tmp, "crashes", "crash-*-crash_probe.txt"))
        if len(dumps) != 1 or len(reports) != 1:
            print(f"FAIL: expected one dump and one report, got {dumps} {reports}")
            return 1
        with open(reports[0]) as f:
            report = f.read()
        if f"minidump: {os.path.basename(dumps[0])}" not in report:
            print("FAIL: the text report does not name the minidump")
            return 1
        with open(dumps[0], "rb") as f:
            d = minidump.Dump(f.read())
        problems = []
        if not d.exception or d.exception["code"] != 11:
            problems.append(f"exception code {d.exception and d.exception['code']} (want 11, SIGSEGV)")
        if d.exception and d.exception["address"] != 0:
            problems.append(f"fault address {d.exception['address']:#x} (want 0)")
        if not d.threads or not any(m["build_id"] for m in d.modules):
            problems.append("no threads or no module with a build id")
        if not any(os.path.basename(m["name"]) == os.path.basename(probe) for m in d.modules):
            problems.append("the probe executable is not in the module list")
        frames = minidump.symbolise(d, minidump.walk(d), [])
        text = "\n".join(s for fr in frames for s in fr["symbols"])
        print(text)
        if minidump.symbolize.symbolizer() and "store_through_null" not in text and "trigger" not in text:
            problems.append("the crashing frames do not resolve to crash::trigger")
        if frames and frames[0]["module"] is None:
            problems.append("frame 0 is outside every module")
        for p in problems:
            print("FAIL:", p)
        if not problems:
            print(f"ok: {len(d.threads)} threads, {len(d.modules)} modules, {len(frames)} frames")
        return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
