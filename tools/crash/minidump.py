#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Read a Gamut minidump (crash-<time>-<pid>-<app>.dmp, ADR-2620) and symbolise its crashing stack.

    python3 tools/crash/minidump.py crash-1795007111-31174-gamut.dmp [--symbols DIR ...] [--json]

The dump is written by the out-of-process handler (apps/crash_handler) in the standard minidump
format, so WinDbg, Visual Studio, Breakpad's minidump_stackwalk and rust-minidump read it too.
This reader needs only Python: it prints the exception, the threads and the modules, and walks
the crashing thread. Frame 0 is the instruction pointer from the fault context; later frames are
found by scanning the saved stack for return addresses inside executable module ranges (the
same fallback Breakpad uses without CFI), so a few spurious frames can appear between real
ones. Each frame is resolved with llvm-symbolizer or addr2line against symbol files found as in
tools/crash/symbolize.py: only a file whose GNU build id matches the module's is used.
"""
from __future__ import annotations

import argparse
import json
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import symbolize  # noqa: E402  (same directory)

THREAD_LIST, MODULE_LIST, MEMORY_LIST, EXCEPTION, SYSTEM_INFO = 3, 4, 5, 6, 7
LINUX_MAPS = 0x47670009
CPU = {9: "amd64", 12: "arm64", 0: "x86", 5: "arm"}
PLATFORM = {2: "windows", 0x8101: "macos", 0x8201: "linux"}


class Dump:
    def __init__(self, data: bytes):
        if data[:4] != b"MDMP":
            raise ValueError("not a minidump (no MDMP signature)")
        self.data = data
        _, _, count, dir_rva = struct.unpack_from("<4sIII", data, 0)
        self.streams: dict[int, tuple[int, int]] = {}
        for i in range(count):
            t, size, rva = struct.unpack_from("<III", data, dir_rva + 12 * i)
            self.streams.setdefault(t, (size, rva))
        self.cpu, self.platform = "unknown", "unknown"
        if SYSTEM_INFO in self.streams:
            _, rva = self.streams[SYSTEM_INFO]
            arch = struct.unpack_from("<H", data, rva)[0]
            plat = struct.unpack_from("<I", data, rva + 20)[0]
            self.cpu, self.platform = CPU.get(arch, str(arch)), PLATFORM.get(plat, hex(plat))
        self.threads = self._threads()
        self.modules = self._modules()
        self.memory = self._memory()
        self.exception = self._exception()
        self.maps = self._text(LINUX_MAPS)

    def _string(self, rva: int) -> str:
        n = struct.unpack_from("<I", self.data, rva)[0]
        return self.data[rva + 4:rva + 4 + n].decode("utf-16-le", "replace")

    def _text(self, t: int) -> str:
        if t not in self.streams:
            return ""
        size, rva = self.streams[t]
        return self.data[rva:rva + size].decode("utf-8", "replace")

    def _threads(self) -> list[dict]:
        if THREAD_LIST not in self.streams:
            return []
        _, rva = self.streams[THREAD_LIST]
        out = []
        for i in range(struct.unpack_from("<I", self.data, rva)[0]):
            tid, _, _, _, _, stack_start, ssize, srva, csize, crva = struct.unpack_from("<IIIIQQIIII", self.data, rva + 4 + 48 * i)
            out.append({"id": tid, "stack_start": stack_start, "stack": self.data[srva:srva + ssize],
                        "context": self.data[crva:crva + csize]})
        return out

    def _modules(self) -> list[dict]:
        if MODULE_LIST not in self.streams:
            return []
        _, rva = self.streams[MODULE_LIST]
        out = []
        for i in range(struct.unpack_from("<I", self.data, rva)[0]):
            at = rva + 4 + 108 * i
            base, size, _, _, name_rva = struct.unpack_from("<QIIII", self.data, at)
            cv_size, cv_rva = struct.unpack_from("<II", self.data, at + 24 + 52)
            build_id = None
            if cv_size >= 4:
                sig = self.data[cv_rva:cv_rva + 4]
                if sig == b"LEpB":  # 'BpEL' little-endian: Breakpad ELF record with the GNU build id
                    build_id = self.data[cv_rva + 4:cv_rva + cv_size].hex()
                elif sig == b"RSDS" and cv_size >= 20:
                    build_id = self.data[cv_rva + 4:cv_rva + 20].hex()
            out.append({"base": base, "size": size, "name": self._string(name_rva), "build_id": build_id})
        return out

    def _memory(self) -> list[tuple[int, bytes]]:
        if MEMORY_LIST not in self.streams:
            return []
        _, rva = self.streams[MEMORY_LIST]
        out = []
        for i in range(struct.unpack_from("<I", self.data, rva)[0]):
            start, size, mrva = struct.unpack_from("<QII", self.data, rva + 4 + 16 * i)
            out.append((start, self.data[mrva:mrva + size]))
        return out

    def _exception(self) -> dict | None:
        if EXCEPTION not in self.streams:
            return None
        _, rva = self.streams[EXCEPTION]
        tid, _, code, flags, _, address, nparams = struct.unpack_from("<IIIIQQI", self.data, rva)
        info = list(struct.unpack_from(f"<{min(nparams, 15)}Q", self.data, rva + 40)) if nparams else []
        csize, crva = struct.unpack_from("<II", self.data, rva + 160)
        return {"thread": tid, "code": code, "flags": flags, "address": address, "information": info,
                "context": self.data[crva:crva + csize]}

    def module_of(self, addr: int) -> dict | None:
        for m in self.modules:
            if m["base"] <= addr < m["base"] + m["size"]:
                return m
        return None

    def executable_ranges(self) -> list[tuple[int, int]]:
        out = []
        for line in self.maps.splitlines():
            parts = line.split()
            if len(parts) >= 2 and "x" in parts[1]:
                s, e = parts[0].split("-")
                out.append((int(s, 16), int(e, 16)))
        if not out:
            out = [(m["base"], m["base"] + m["size"]) for m in self.modules]
        return out


def registers(context: bytes, cpu: str) -> tuple[int, int] | None:
    """(instruction pointer, stack pointer) from a CONTEXT record."""
    if cpu == "amd64" and len(context) >= 256:
        return struct.unpack_from("<Q", context, 248)[0], struct.unpack_from("<Q", context, 152)[0]
    if cpu == "arm64" and len(context) >= 272:  # Breakpad CONTEXT_ARM64: flags, cpsr, x0..x31 (x31 = sp), pc
        x = struct.unpack_from("<33Q", context, 8)
        return x[32], x[31]
    return None


def walk(d: Dump, max_frames: int = 48) -> list[int]:
    """Frame addresses of the crashing thread: the fault pc, then return addresses on its stack."""
    if not d.exception:
        return []
    thread = next((t for t in d.threads if t["id"] == d.exception["thread"]), None)
    context = d.exception["context"] or (thread["context"] if thread else b"")
    regs = registers(context, d.cpu)
    if not regs or not thread:
        return []
    pc, sp = regs
    frames = [pc]
    ranges = d.executable_ranges()
    stack, start = thread["stack"], thread["stack_start"]
    off = max(0, sp - start)
    off -= off % 8
    while off + 8 <= len(stack) and len(frames) < max_frames:
        v = struct.unpack_from("<Q", stack, off)[0]
        if v != pc and any(s <= v < e for s, e in ranges) and d.module_of(v):
            frames.append(v)
        off += 8
    return frames


def is_exec_elf(path: str) -> bool:
    try:
        with open(path, "rb") as f:
            head = f.read(18)
        return head[:4] == b"\x7fELF" and struct.unpack_from("<H", head, 16)[0] == 2  # ET_EXEC
    except OSError:
        return False


def resolve_pe(obj: str, rva: int, dirs: list[str]) -> list[str]:
    """Windows: llvm-symbolizer finds the .pdb through the executable's debug directory (or in
    --symbols folders via --dsym-hint-like search paths) and takes an image-relative address."""
    import shutil
    import subprocess
    tool = next((t for t in ("llvm-symbolizer", "llvm-symbolizer.exe") if shutil.which(t)), None)
    if not tool:
        return []
    cmd = [tool, "--functions=linkage", "--demangle", "--inlining", "--relative-address", f"--obj={obj}", hex(rva)]
    try:
        out = subprocess.run(cmd, capture_output=True, text=True, timeout=60).stdout
    except (OSError, subprocess.TimeoutExpired):
        return []
    lines = [l.strip() for l in out.splitlines() if l.strip()]
    return [f"{lines[i]} at {lines[i + 1]}" for i in range(0, len(lines) - 1, 2) if lines[i] != "??"]


def resolve_macho(obj: str, base: int, addr: int) -> list[str]:
    """macOS: atos reads the binary's dSYM or its debug map and takes the load address."""
    import shutil
    import subprocess
    if not shutil.which("atos"):
        return []
    try:
        out = subprocess.run(["atos", "-o", obj, "-l", hex(base), hex(addr)], capture_output=True, text=True, timeout=60).stdout
    except (OSError, subprocess.TimeoutExpired):
        return []
    return [l.strip() for l in out.splitlines() if l.strip() and not l.strip().startswith("0x")]


def symbolise(d: Dump, frames: list[int], dirs: list[str]) -> list[dict]:
    tool = symbolize.symbolizer()
    cache: dict = {}
    out = []
    for i, addr in enumerate(frames):
        m = d.module_of(addr)
        entry = {"frame": i, "address": addr, "module": m["name"] if m else None,
                 "offset": addr - m["base"] if m else None, "build_id": m["build_id"] if m else None, "symbols": []}
        if m and d.platform == "windows":
            base = os.path.basename(m["name"].replace("\\", "/"))
            obj = next((p for p in [os.path.join(x, base) for x in dirs] + [m["name"]] if os.path.isfile(p)), None)
            if obj:
                entry["symbols"] = resolve_pe(obj, addr - m["base"] if i == 0 else addr - m["base"] - 1, dirs)
        elif m and d.platform == "macos":
            base = os.path.basename(m["name"])
            obj = next((p for p in [os.path.join(x, base) for x in dirs] + [m["name"]] if os.path.isfile(p)), None)
            if obj:
                entry["symbols"] = resolve_macho(obj, m["base"], addr if i == 0 else addr - 1)
        elif m and tool:
            obj, _ = symbolize.find_symbols(m["name"], m["build_id"], dirs, cache)
            if obj:
                off = addr if is_exec_elf(obj) else addr - m["base"]
                # resolve() looks up address - 1 (a return address); frame 0 is the faulting pc itself.
                entry["symbols"] = symbolize.resolve(tool, obj, off + 1 if i == 0 else off)
        out.append(entry)
    return out


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("dump")
    ap.add_argument("--symbols", action="append", default=[], help="directory with symbol files (repeatable)")
    ap.add_argument("--json", action="store_true")
    a = ap.parse_args()
    with open(a.dump, "rb") as f:
        d = Dump(f.read())
    frames = symbolise(d, walk(d), a.symbols)
    if a.json:
        json.dump({"cpu": d.cpu, "platform": d.platform, "exception": {k: v for k, v in (d.exception or {}).items() if k != "context"},
                   "threads": [t["id"] for t in d.threads],
                   "modules": [{k: v for k, v in m.items()} for m in d.modules], "frames": frames}, sys.stdout, indent=1)
        print()
        return 0
    print(f"Gamut minidump: {a.dump}")
    print(f"platform: {d.platform} {d.cpu}")
    if d.exception:
        e = d.exception
        print(f"exception: code {e['code']} flags {e['flags']} address {e['address']:#x} thread {e['thread']}")
    print(f"threads: {len(d.threads)}  modules: {len(d.modules)}")
    print("--- crashing thread (frame 0 from the fault context, then a stack scan) ---")
    for fr in frames:
        where = f"{fr['module']}+{fr['offset']:#x}" if fr["module"] else "?"
        bid = f" [build-id {fr['build_id']}]" if fr["build_id"] else ""
        print(f"#{fr['frame']} {fr['address']:#x} {where}{bid}")
        for s in fr["symbols"]:
            print(f"    {s}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
