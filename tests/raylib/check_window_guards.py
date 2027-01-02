#!/usr/bin/env python3
"""Check that every raylib shim that needs the window is guarded.

raylib keeps its OpenGL state (the function pointers, the render batch, the
matrix stack), its window handle and its default font only between
InitWindow and CloseWindow. A binding call that reaches that state when no
window is open reads through null or freed pointers, so its shim in
src/stdlib/iron_raylib.c starts with IRON_RL_NEED_WINDOW, which stops the
program with a message instead (#1786).

Which shims those are is computed here, not listed by hand: the vendored
raylib and the shim are compiled to LLVM IR, and a shim needs the window
when its calls reach a function that

  - calls through one of glad's OpenGL function pointers,
  - reads or writes rlgl's state (RLGL),
  - reads the platform's window handle or calls GLFW, or
  - reads the default font, or
  - loads something into the GPU: one of rlgl's functions that check
    isGpuReady and, without a window, only log a warning and give an invalid
    handle, which the program would find out about much later (#1938).

The check fails when

  - a shim that needs the window has no guard and is not listed, with its
    reason, in tests/raylib/window_guard_exceptions.txt;
  - a listed exception no longer needs the window, or is guarded;
  - a guarded shim does not need the window (the guard would stop a
    program that does nothing wrong).

Calls through function pointers are not followed. What the exceptions do
without a window is covered by tests/raylib/nowindow/before_window.iron and
tests/raylib/window/after_close.iron.

Usage: check_window_guards.py <repo-root> <c-compiler>
"""
import collections
import re
import subprocess
import sys
import tempfile
from pathlib import Path

SOURCES = ["rcore", "rshapes", "rtextures", "rtext", "rmodels", "raudio"]

# rlgl functions that only read or write plain fields of its state.
HARMLESS = {
    "rlGetFramebufferHeight", "rlGetFramebufferWidth", "rlGetGlTextureFormats",
    "rlGetMatrixModelview", "rlGetMatrixProjection", "rlGetMatrixProjectionStereo",
    "rlGetMatrixTransform", "rlGetMatrixViewOffsetStereo", "rlGetShaderIdDefault",
    "rlGetTextureIdDefault", "rlIsStereoRenderEnabled", "rlSetBlendFactors",
    "rlSetBlendFactorsSeparate", "rlSetFramebufferHeight", "rlSetFramebufferWidth",
    "rlSetMatrixModelview", "rlSetMatrixProjection", "rlSetMatrixProjectionStereo",
    "rlSetMatrixViewOffsetStereo", "rlEnableStereoRender", "rlDisableStereoRender",
    "rlGetProcAddress", "rlglInit", "rlglClose",
}
# Opening and closing the window, which set that state up and tear it down.
LIFECYCLE = {"InitWindow", "CloseWindow", "InitPlatform", "ClosePlatform",
             "LoadFontDefault", "UnloadFontDefault"}


def emit_ir(root, cc, out_dir):
    vendor = root / "src/vendor/raylib"
    jobs = []
    for name in SOURCES:
        jobs.append((vendor / (name + ".c"), out_dir / (name + ".ll")))
    jobs.append((root / "src/stdlib/iron_raylib.c", out_dir / "iron_raylib.ll"))
    procs = []
    for src, out in jobs:
        procs.append((src, subprocess.Popen(
            [cc, "-S", "-emit-llvm", "-O0", "-w", str(src), "-o", str(out),
             "-I", str(vendor), "-I", str(vendor / "external/glfw/include"),
             "-I", str(root / "src"), "-I", str(root / "src/runtime"),
             "-I", str(root / "src/stdlib"), "-DPLATFORM_DESKTOP", "-D_GLFW_X11"],
            stderr=subprocess.PIPE, text=True)))
    for src, proc in procs:
        _, err = proc.communicate()
        if proc.returncode != 0:
            sys.exit("cannot compile %s to LLVM IR:\n%s" % (src, err[-2000:]))
    return [out for _, out in jobs]


def analyse(ll_files):
    bodies = {}
    for path in ll_files:
        text = path.read_text()
        for m in re.finditer(r"^define [^@]*@(\w+)\(.*?\n\}", text, re.M | re.S):
            bodies.setdefault(m.group(1), m.group(0))
    calls, own, checked = {}, {}, set()
    for name, body in bodies.items():
        calls[name] = set(re.findall(r"call [^@\n]*@(\w+)\(", body))
        if "@isGpuReady" in body:
            checked.add(name)
        why = set()
        if re.search(r"@glad_gl\w+", body):
            why.add("OpenGL")
        if "@RLGL" in body:
            why.add("rlgl state")
        if re.search(r"@platform\b", body) or re.search(r"call [^@\n]*@glfw\w+\(", body):
            why.add("window handle")
        if re.search(r"@defaultFont\b", body):
            why.add("default font")
        if name in checked:
            why = {"a load into the GPU"}
        if why and name not in HARMLESS and name not in LIFECYCLE:
            own[name] = why
    needs = {name: set(why) for name, why in own.items()}
    changed = True
    while changed:
        changed = False
        for name in bodies:
            if name in checked or name in HARMLESS or name in LIFECYCLE:
                continue
            got = set()
            for callee in calls[name]:
                got |= needs.get(callee, set())
            if got - needs.get(name, set()):
                needs.setdefault(name, set()).update(got)
                changed = True
    shims = [n for n in bodies if n.startswith("Iron_")]
    guarded = {n for n in shims if "iron_panic_no_window" in calls[n]}
    return shims, {n: needs[n] for n in shims if n in needs}, guarded


def iron_name(symbol, type_names):
    _, kind, method = symbol.split("_", 2)
    return "%s.%s" % (type_names.get(kind, kind), method)


def main():
    root, cc = Path(sys.argv[1]), sys.argv[2]
    iron = (root / "src/stdlib/raylib.iron").read_text()
    type_names = {m.lower(): m for m in re.findall(r"^(?:(?:threadsafe|nocopy)\s+)*object\s+(\w+)", iron, re.M)}
    exceptions = {}
    for line in (root / "tests/raylib/window_guard_exceptions.txt").read_text().splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        name, _, reason = line.partition(" ")
        if not reason.strip():
            sys.exit("window_guard_exceptions.txt: %s has no reason" % name)
        exceptions[name] = reason.strip()
    with tempfile.TemporaryDirectory(prefix="iron-raylib-ir-") as tmp:
        shims, needs, guarded = analyse(emit_ir(root, cc, Path(tmp)))
    if len(shims) < 600 or len(needs) < 100:
        sys.exit("the analysis found %d shims and %d that need the window: the IR was not "
                 "read as expected" % (len(shims), len(needs)))
    problems = []
    names = {s: iron_name(s, type_names) for s in shims}
    for sym in sorted(needs):
        name = names[sym]
        if sym in guarded:
            if name in exceptions:
                problems.append("%s is guarded and also listed as an exception" % name)
        elif name not in exceptions:
            problems.append("%s reaches %s and has no IRON_RL_NEED_WINDOW (or an exception "
                            "with its reason)" % (name, ", ".join(sorted(needs[sym]))))
    known = {names[s] for s in needs}
    for name in sorted(exceptions):
        if name not in known:
            problems.append("%s is listed as an exception and does not need the window" % name)
    for sym in sorted(guarded):
        if sym not in needs:
            problems.append("%s is guarded and does not need the window" % names[sym])
    for line in problems:
        print("PROBLEM " + line)
    print("%d shims: %d need the window, %d guarded, %d exceptions" % (
        len(shims), len(needs), len(guarded), len(exceptions)))
    if problems:
        return 1
    print("check_window_guards OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
