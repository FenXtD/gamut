#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Runs the real-socket network soak (ADR-2617): udp_proxy.py in front of gamut_net_soak.

    soak.py --soak build/dev/bin/gamut_net_soak --minutes 30 --out docs/perf/net_soak_30min.json

The default link is the one the bounds are published for (docs/NETWORKING.md): 50 ms each way
(100 ms RTT), 10 ms jitter, 2% loss, 1% reordered by 30 ms, 0.5% duplicated, both directions.
The output file holds the soak's summary and the proxy's counters. Exit code is the soak's.
"""
from __future__ import annotations

import argparse
import json
import os
import random
import subprocess
import sys
import tempfile
import time
from pathlib import Path


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--soak", required=True, help="path to gamut_net_soak")
    ap.add_argument("--minutes", type=float, default=30.0)
    ap.add_argument("--clients", type=int, default=4)
    ap.add_argument("--interval", type=float, default=60.0, help="seconds between progress lines")
    ap.add_argument("--latency", type=float, default=50.0)
    ap.add_argument("--jitter", type=float, default=10.0)
    ap.add_argument("--loss", type=float, default=0.02)
    ap.add_argument("--reorder", type=float, default=0.01)
    ap.add_argument("--reorder-ms", type=float, default=30.0)
    ap.add_argument("--duplicate", type=float, default=0.005)
    ap.add_argument("--seed", type=int, default=7)
    ap.add_argument("--out", help="write the combined JSON result here")
    ap.add_argument("soak_args", nargs="*", help="extra arguments for gamut_net_soak (after --)")
    args = ap.parse_args()

    base = 41000 + random.Random(os.getpid()).randrange(0, 8000, 2)
    server_port, proxy_port = base, base + 1
    tmp = Path(tempfile.mkdtemp(prefix="gamut_soak_"))
    proxy_stats = tmp / "proxy.json"
    soak_report = tmp / "soak.json"
    proxy = subprocess.Popen(
        [sys.executable, str(Path(__file__).with_name("udp_proxy.py")), "--listen", f"127.0.0.1:{proxy_port}",
         "--target", f"127.0.0.1:{server_port}", "--latency", str(args.latency), "--jitter", str(args.jitter),
         "--loss", str(args.loss), "--reorder", str(args.reorder), "--reorder-ms", str(args.reorder_ms),
         "--duplicate", str(args.duplicate), "--seed", str(args.seed), "--stats", str(proxy_stats)])
    time.sleep(0.5)
    try:
        rc = subprocess.call(
            [args.soak, "--clients", str(args.clients), "--seconds", str(args.minutes * 60.0), "--interval",
             str(args.interval), "--port", str(server_port), "--connect", f"127.0.0.1:{proxy_port}", "--report",
             str(soak_report), *args.soak_args])
    finally:
        proxy.terminate()
        try:
            proxy.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proxy.kill()
    result = {
        "soak": json.loads(soak_report.read_text()) if soak_report.exists() else None,
        "proxy": json.loads(proxy_stats.read_text()) if proxy_stats.exists() else None,
        "exit_code": rc,
    }
    text = json.dumps(result, indent=2)
    if args.out:
        Path(args.out).parent.mkdir(parents=True, exist_ok=True)
        Path(args.out).write_text(text + "\n")
    print(text)
    return rc


if __name__ == "__main__":
    sys.exit(main())
