#!/usr/bin/env python3
"""Capture Studio screenshots of every workspace layout, several at a time.

Used by .github/workflows/studio.yml; also runs locally:

    python3 tools/screenshots/ci_shots.py --editor build/dev/bin/gamut_editor --out /tmp/shots [name ...]

Each shot is `name:template:extra args`, extra args separated by commas. The LAYOUTS environment
variable (space-separated shots) overrides the default list. A template with a slash in it is a
project folder instead (e.g. `monument:../gamut-demo-projects/monument:--quality,ultra`), copied and opened as is.
"""
from __future__ import annotations

import argparse
import concurrent.futures
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

DEFAULT = [
    'build_2d:nocode:--select,Player',
    'build_3d:nocode3d:--select,Player',
    'world:nocode3d:--layout,level-design',
    'logic:nocode3d:--layout,scripting',
    'art:nocode3d:--layout,art',
    'animate:nocode3d:--layout,animation',
    'characters:nocode3d:--layout,characters',
    'audio:nocode3d:--layout,audio',
    'ui:nocode3d:--layout,interface',
    'debug:nocode3d:--layout,debugging',
]


def parse(spec: str) -> tuple[str, str, list[str]]:
    name, template, *rest = spec.split(':')
    extra = [a for a in ':'.join(rest).split(',') if a] if rest else []
    return name, template, extra


def shoot(editor: str, out: Path, spec: str) -> tuple[str, int]:
    name, template, extra = parse(spec)
    with tempfile.TemporaryDirectory() as work:
        env = dict(os.environ, XDG_RUNTIME_DIR=tempfile.mkdtemp())
        if '/' in template:
            project = Path(work) / Path(template).name
            shutil.copytree(template, project)
            source = [str(project)]
        else:
            source = ['--new', str(Path(work) / 'SampleGame'), '--template', template]
        cmd = ['xvfb-run', '-a', '-s', '-screen 0 1920x1080x24', editor, *source,
               '--data-dir', str(Path(work) / 'data'), '--width', '1600', '--height', '900', '--frames', '40',
               '--screenshot', str(out / f'{name}.png'), *extra]
        with open(out / f'{name}.log', 'w') as log:
            code = subprocess.run(cmd, env=env, stdout=log, stderr=subprocess.STDOUT, timeout=900).returncode
    return name, code


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument('--editor', required=True)
    ap.add_argument('--out', required=True)
    ap.add_argument('--jobs', type=int, default=max(1, (os.cpu_count() or 2) // 2))
    ap.add_argument('shots', nargs='*')
    a = ap.parse_args()
    shots = a.shots or os.environ.get('LAYOUTS', '').split() or DEFAULT
    out = Path(a.out)
    out.mkdir(parents=True, exist_ok=True)
    failed = 0
    with concurrent.futures.ThreadPoolExecutor(a.jobs) as pool:
        for name, code in pool.map(lambda s: shoot(a.editor, out, s), shots):
            ok = code == 0 and (out / f'{name}.png').exists()
            print(f'{name}: {"ok" if ok else f"FAILED ({code})"}', flush=True)
            failed += not ok
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
