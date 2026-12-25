#!/usr/bin/env python3
"""Turn a MemoryWatchdog crash report into a Python-style traceback.

The Quest has no source files and no debug symbols for most mods. MemoryWatchdog
writes module + offset for every address in the crash report. This script maps
those offsets back to source files and line numbers with the NDK llvm-symbolizer
and a matching debug build of the .so (the unstripped libX.so, usually in
build/debug/).

Usage:
  python tools/symbolize_crash.py crash_1234.txt --debug-dir <build/debug>
  python tools/symbolize_crash.py --pull --debug-dir <build/debug>
  python tools/symbolize_crash.py --pull --debug-dir <beatcam>/build/debug --debug-dir <other>/build/debug

Examples of debug builds:
  BeatCam:        .../BeatCam-main/build/debug/libbeatcam.so
  MemoryWatchdog: MemoryWatchdog/build/debug/libmemorywatchdog.so
  NoodleExtensions, Chroma, etc.: their own build/debug/ or unstripped .so.

Use --pull to fetch the newest crash report from the Quest with adb
(override the device with --serial or ANDROID_SERIAL).
"""

import argparse
import glob
import os
import re
import shutil
import subprocess
import sys

DEVICE_DIR = "/sdcard/ModData/com.beatgames.beatsaber/logs2/MemoryWatchdog"

ADDR_RE = re.compile(
    r"^(?P<label>pc|lr|frame \d+):?\s+0x(?P<addr>[0-9a-fA-F]+)\s+in\s+(?P<mod>\S+)\s+\+0x(?P<off>[0-9a-fA-F]+)\s*$"
)
SIGNAL_RE = re.compile(r"==== MemoryWatchdog crash ==== signal (?P<sig>\S+) \((?P<num>\d+)\)")
FAULT_RE = re.compile(r"^fault address: (?P<fault>0x[0-9a-fA-F]+)(?P<rest>.*)$")
OWNER_RE = re.compile(r"FAULT ADDRESS IS (?:INSIDE THE SUBHEAP OF MOD|IN A GUARD PAGE OF MOD) '(?P<mod>[^']+)'")


def find_symbolizer(explicit):
    if explicit:
        return explicit if os.path.exists(explicit) else None
    env = os.environ.get("ANDROID_NDK_HOME")
    if env:
        hits = glob.glob(os.path.join(env, "toolchains/llvm/prebuilt/*/bin/llvm-symbolizer*"))
        if hits:
            return hits[0]
    which = shutil.which("llvm-symbolizer")
    if which:
        return which
    sdk = os.environ.get("ANDROID_SDK_ROOT") or os.environ.get("ANDROID_HOME")
    if not sdk:
        local = os.environ.get("LOCALAPPDATA")
        if local:
            sdk = os.path.join(local, "Android", "Sdk")
    if sdk:
        patterns = [
            os.path.join(sdk, "ndk", "*", "toolchains/llvm/prebuilt/*/bin/llvm-symbolizer*"),
            os.path.join(sdk, "ndk", "*", "*", "toolchains/llvm/prebuilt/*/bin/llvm-symbolizer*"),
            os.path.join(sdk, "ndk", "*", "*", "*", "toolchains/llvm/prebuilt/*/bin/llvm-symbolizer*"),
        ]
        for pattern in patterns:
            hits = sorted(glob.glob(pattern))
            if hits:
                return hits[0]
    return None


def pull_crash(serial):
    env = dict(os.environ)
    if serial:
        env["ANDROID_SERIAL"] = serial
    cmd = ["adb", "shell", f"ls -t {DEVICE_DIR}/crash_*.txt 2>/dev/null | head -1"]
    try:
        out = subprocess.run(cmd, env=env, capture_output=True, text=True, timeout=30)
    except (OSError, subprocess.TimeoutExpired) as exc:
        print(f"Cannot run adb: {exc}", file=sys.stderr)
        return None
    path = out.stdout.strip().splitlines()[0].strip() if out.stdout.strip() else ""
    if not path:
        print("No crash report found on the device.", file=sys.stderr)
        return None
    out = subprocess.run(["adb", "exec-out", "cat", path], env=env, capture_output=True, text=True, timeout=30)
    if out.returncode != 0 or not out.stdout:
        print(f"Cannot read {path} from the device.", file=sys.stderr)
        return None
    print(f"[pulled {path}]")
    return out.stdout


def find_debug_files(debug_dirs):
    """Map basename -> list of candidate files, preferring files with debug info."""
    table = {}
    for directory in debug_dirs:
        if not directory or not os.path.isdir(directory):
            continue
        for root, _dirs, files in os.walk(directory):
            for name in files:
                if not name.endswith(".so"):
                    continue
                table.setdefault(name, []).append(os.path.join(root, name))
    return table


def candidates_for(module, table):
    names = [module]
    if module.startswith("lib") and module.endswith(".so"):
        stem = module[3:-3]
        names += [f"lib{stem}.debug.so", f"{stem}.debug.so", f"{module}.debug"]
    result = []
    for name in names:
        for path in table.get(name, []):
            if path not in result:
                result.append(path)
    return result


class Symbolizer:
    def __init__(self, exe, debug_dirs):
        self.exe = exe
        self.table = find_debug_files(debug_dirs)
        self.symbol_cache = {}
        self.file_cache = {}

    def raw_symbolize(self, so_path, offset):
        try:
            out = subprocess.run(
                [self.exe, f"--obj={so_path}", "--demangle", "--inlines", f"0x{offset:x}"],
                capture_output=True,
                text=True,
                timeout=15,
            )
        except (OSError, subprocess.TimeoutExpired):
            return []
        lines = [line.rstrip("\r") for line in out.stdout.splitlines()]
        frames = []
        i = 0
        while i + 1 < len(lines):
            func = lines[i].strip()
            loc = lines[i + 1].strip()
            i += 2
            if not loc or loc.startswith("??"):
                continue
            frames.append((func, loc))
        return frames

    def resolve(self, module, offset):
        key = (module, offset)
        if key in self.symbol_cache:
            return self.symbol_cache[key]
        frames = []
        for path in candidates_for(module, self.table):
            frames = self.raw_symbolize(path, offset)
            if frames:
                self.file_cache[module] = path
                break
        self.symbol_cache[key] = frames
        return frames

    def module_file(self, module):
        return self.file_cache.get(module)


def format_loc(loc):
    # llvm-symbolizer gives "path/file.cpp:line:col"
    parts = loc.rsplit(":", 2)
    if len(parts) == 3 and parts[1].isdigit():
        return f'File "{parts[0]}", line {parts[1]}'
    return f'File "{loc}"'


def symbolize_report(text, sym):
    signal_text = "Crash"
    fault_text = ""
    owner_text = ""
    pc = None
    lr = None
    frames = []
    raw_lines = text.splitlines()

    for line in raw_lines:
        m = SIGNAL_RE.search(line)
        if m:
            signal_text = f"{m.group('sig')} ({m.group('num')})"
            continue
        m = FAULT_RE.search(line)
        if m:
            fault_text = line.strip()
            continue
        m = OWNER_RE.search(line)
        if m:
            owner_text = line.strip()
            continue
        m = ADDR_RE.match(line.strip())
        if not m:
            continue
        entry = {
            "label": m.group("label"),
            "addr": m.group("addr"),
            "mod": m.group("mod"),
            "off": int(m.group("off"), 16),
        }
        if entry["label"] == "pc":
            pc = entry
        elif entry["label"] == "lr":
            lr = entry
        else:
            frames.append(entry)

    # Oldest frame first, like a Python traceback.
    print("Traceback (most recent call first):")
    printed_any = False
    for frame in reversed(frames):
        resolved = sym.resolve(frame["mod"], frame["off"])
        if resolved:
            for func, loc in resolved:
                print(f"  {format_loc(loc)}, in {func}")
                printed_any = True
        else:
            print(f"  {frame['mod']} +0x{frame['off']:x} (no debug symbols found)")
            printed_any = True
    if not printed_any:
        print("  <no stack frames captured>")

    print()
    print(f"MemoryWatchdog: {signal_text}: {fault_text or 'fault'}")
    if owner_text:
        print(f"  {owner_text}")
    if pc is not None:
        resolved = sym.resolve(pc["mod"], pc["off"])
        if resolved:
            for func, loc in resolved:
                print(f"  {format_loc(loc)}, in {func}")
        else:
            print(f'  File "??", line 0, in {pc["mod"]} +0x{pc["off"]:x}  (no debug symbols found)')
    if lr is not None and lr["mod"] != (pc["mod"] if pc else None):
        resolved = sym.resolve(lr["mod"], lr["off"])
        if resolved:
            func, loc = resolved[0]
            print(f"  caller: {format_loc(loc)}, in {func}")
        else:
            print(f'  caller: {lr["mod"]} +0x{lr["off"]:x} (no debug symbols found)')

    missing = []
    for entry in ([pc, lr] if lr else ([pc] if pc else [])) + frames:
        if entry and sym.module_file(entry["mod"]) is None:
            name = entry["mod"]
            if name not in missing:
                missing.append(name)
    if missing:
        print()
        print("No debug symbols for: " + ", ".join(missing))
        print("Pass the folder that holds the unstripped build of each mod with --debug-dir.")
        print("QPM mods usually have it at <mod source>/build/debug/lib<mod>.so.")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("report", nargs="?", help="crash report text file (omit with --pull)")
    parser.add_argument("--pull", action="store_true", help="fetch the newest crash report from the Quest with adb")
    parser.add_argument("--serial", help="adb device serial for --pull")
    parser.add_argument(
        "--debug-dir",
        action="append",
        default=[],
        help="folder with debug builds of mods (repeatable; searched recursively)",
    )
    parser.add_argument("--symbolizer", help="path to llvm-symbolizer (default: find in Android NDK)")
    args = parser.parse_args()

    text = None
    if args.pull:
        text = pull_crash(args.serial)
    elif args.report:
        if not os.path.isfile(args.report):
            print(f"File not found: {args.report}", file=sys.stderr)
            return 1
        with open(args.report, "r", encoding="utf-8", errors="replace") as handle:
            text = handle.read()
    else:
        parser.error("give a crash report file or --pull")

    if not text:
        return 1

    exe = find_symbolizer(args.symbolizer)
    if not exe:
        print("llvm-symbolizer not found. Pass --symbolizer or set ANDROID_NDK_HOME.", file=sys.stderr)
        return 1

    debug_dirs = list(args.debug_dir)
    if not debug_dirs:
        here = os.path.dirname(os.path.abspath(__file__))
        project = os.path.dirname(here)
        for candidate in (os.path.join(project, "build", "debug"), os.path.join(project, "build")):
            if os.path.isdir(candidate):
                debug_dirs.append(candidate)

    symbolize_report(text, Symbolizer(exe, debug_dirs))
    return 0


if __name__ == "__main__":
    sys.exit(main())
