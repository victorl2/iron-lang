"""The pieces that build the Windows runtime on Linux (#1797).

Checks, without the Windows SDK:
  - scripts/rt/winsdk.py check finds a file of an SDK directory inside a
    directory, a .tar.gz and a library in either, and passes a clean one;
  - winsdk.py exports reads names from an import library, by name and by
    ordinal, and refuses a library for another DLL;
  - winsdk.py digest is stable and sees a changed file and a changed link;
  - the SDK pins in src/cli/toolchain_pins.h are complete, and the
    installer does nothing without --accept-license;
  - tests/windows/winrt.py keys the bundle on the runtime sources, and
    turns "cannot run" into a failure under IRON_WINDOWS_TESTS_REQUIRED=1,
    also when wineserver is missing and wine is not;
  - scripts/ci/self-hosted/check-image.sh names every missing program of
    its list and a missing IRON_WINSDK, its list holds the programs the
    Wine tests run, and the runner image installs the package `wine` and
    runs the check after it sets IRON_WINSDK.
With IRON_WINSDK set (the CI runner image), also:
  - the installed SDK is the pinned one, by its stamp and by its digest;
  - build_windows_bundle.sh refuses a directory that is not the pinned SDK.
"""
import argparse
import contextlib
import io
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tarfile
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
WINSDK = ROOT / "scripts/rt/winsdk.py"
PINS = ROOT / "src/cli/toolchain_pins.h"
CHECK_IMAGE = ROOT / "scripts/ci/self-hosted/check-image.sh"
CONTAINERFILE = ROOT / "scripts/ci/self-hosted/Containerfile"
sys.path.insert(0, str(HERE))
import winrt  # noqa: E402

checks = 0


def expect(condition, what):
    global checks
    checks += 1
    if not condition:
        print(f"FAIL: {what}")
        sys.exit(1)


def winsdk(*args):
    return subprocess.run([sys.executable, str(WINSDK), *map(str, args)], capture_output=True, text=True)


def archive(members):
    """An ar archive of (name, bytes) members with an empty symbol table."""
    out = b"!<arch>\n"
    for name, body in [("/", b"\0\0\0\0"), *members]:
        header = f"{name + ('' if name == '/' else '/'):<16}{0:<12}{0:<6}{0:<6}{0:<8}{len(body):<10}`\n"
        out += header.encode() + body + (b"\n" if len(body) & 1 else b"")
    return out


def import_object(symbol, dll, ordinal=None):
    strings = symbol.encode() + b"\0" + dll.encode() + b"\0"
    kind = 0 if ordinal is not None else 1 << 2  # code; by ordinal or by name
    return struct.pack("<HHHHIIHH", 0, 0xFFFF, 0, 0x8664, 0, len(strings), ordinal or 0, kind) + strings


def tar_of(path, files):
    with tarfile.open(path, "w:gz") as tar:
        for name, data in files.items():
            info = tarfile.TarInfo(f"bundle/{name}")
            info.size = len(data)
            tar.addfile(info, io.BytesIO(data))
    return path


def check_redistribution(work):
    sdk = work / "sdk"
    (sdk / "crt/include").mkdir(parents=True)
    (sdk / "crt/lib").mkdir()
    header = b"/* a header of the SDK */\n"
    sdk_object = b"an object of the SDK's static CRT" * 4
    stub = import_object("CloseHandle", "KERNEL32.dll")
    (sdk / "crt/include/sdk.h").write_bytes(header)
    (sdk / "crt/lib/libcmt.lib").write_bytes(archive([("a.obj", sdk_object), ("k.dll", stub)]))
    (sdk / "iron-winsdk.txt").write_text("sdk 1\n")

    own_object = b"an object compiled from Iron's runtime" * 4
    # An import stub for the same function is the same bytes from any tool.
    own_lib = archive([("iron.obj", own_object), ("k.dll", stub)])
    clean = {"lib/iron_rt.lib": own_lib, "rt.txt": b"iron-rt 2\n", "lib/kernel32.def": b"EXPORTS\n"}
    ok = winsdk("check", sdk, tar_of(work / "clean.tar.gz", clean))
    expect(ok.returncode == 0, f"a bundle with nothing of the SDK is refused: {ok.stderr}")

    cases = {
        "a header": {**clean, "include/copied.h": header},
        "an object in a library": {**clean, "lib/iron_rt.lib": archive([("iron.obj", own_object), ("x.obj", sdk_object)])},
        "a whole library": {**clean, "lib/other.lib": (sdk / "crt/lib/libcmt.lib").read_bytes()},
    }
    for what, files in cases.items():
        bad = winsdk("check", sdk, tar_of(work / "bad.tar.gz", files))
        expect(bad.returncode == 1 and "never redistributed" in bad.stderr,
               f"{what} of the SDK in a .tar.gz is not found: {bad.returncode} {bad.stderr}")
    expect("sdk.h" in winsdk("check", sdk, tar_of(work / "bad.tar.gz", cases["a header"])).stderr,
           "the report does not name the SDK file")
    expect("libcmt.lib(a.obj/)" in winsdk("check", sdk, tar_of(work / "bad.tar.gz", cases["an object in a library"])).stderr,
           "the report does not name the SDK object")

    folder = work / "bundle dir"
    (folder / "lib").mkdir(parents=True)
    (folder / "lib/iron_rt.lib").write_bytes(own_lib)
    expect(winsdk("check", sdk, folder).returncode == 0, "a clean directory is refused")
    (folder / "lib/x.lib").write_bytes(archive([("x.obj", sdk_object)]))
    expect(winsdk("check", sdk, folder).returncode == 1, "an SDK object in a directory's library is not found")
    expect(winsdk("check", sdk, sdk / "crt").returncode == 1, "a target inside the SDK is accepted")
    # A second target is checked as well as the first.
    expect(winsdk("check", sdk, work / "clean.tar.gz", work / "bad.tar.gz").returncode == 1,
           "only the first target is checked")
    empty = work / "empty"
    empty.mkdir()
    expect(winsdk("check", empty, work / "clean.tar.gz").returncode == 1, "an empty SDK directory passes everything")


def check_exports(work, toolchain):
    lib = work / "ws.lib"
    lib.write_bytes(archive([("d.obj", b"descriptor"), ("a", import_object("WSAStartup", "WS2_32.dll")),
                             ("b", import_object("socket", "WS2_32.dll", ordinal=23))]))
    named = winsdk("exports", lib, "ws2_32.dll")
    expect(named.returncode == 0 and named.stdout.split() == ["WSAStartup"], f"exports by name: {named}")
    both = winsdk("exports", "--ordinals-named", lib, "ws2_32.dll")
    expect(both.stdout.split() == ["WSAStartup", "socket"], f"exports with ordinals: {both}")
    other = winsdk("exports", lib, "kernel32.dll")
    expect(other.returncode == 1 and "WS2_32.dll" in other.stderr, "a library for another DLL is accepted")
    lib.write_bytes(archive([("a", import_object("strlen", "api-ms-win-crt-string-l1-1-0.dll")),
                             ("b", import_object("fopen", "api-ms-win-crt-stdio-l1-1-0.dll"))]))
    expect(winsdk("exports", lib, "api-ms-win-crt-*.dll").stdout.split() == ["fopen", "strlen"],
           "the UCRT's API-set DLLs are not matched by a pattern")
    # A library the pinned llvm-dlltool wrote reads back as its .def file.
    names = ["AcquireSRWLockExclusive", "GetLastError", "Sleep"]
    (work / "k.def").write_text("LIBRARY kernel32.dll\nEXPORTS\n" + "".join(f"    {n}\n" for n in names))
    subprocess.run([str(toolchain / "bin/llvm-dlltool"), "-m", "i386:x86-64", "-d", str(work / "k.def"),
                    "-l", str(work / "k.lib")], check=True)
    back = winsdk("exports", work / "k.lib", "kernel32.dll")
    expect(back.stdout.split() == names, f"llvm-dlltool's library reads back differently: {back}")


def check_digest(work):
    tree = work / "tree"
    (tree / "sdk/Include").mkdir(parents=True)
    (tree / "sdk/Include/Windows.h").write_text("one")
    os.symlink("Windows.h", tree / "sdk/Include/windows.h")
    os.symlink("Include", tree / "sdk/include")
    first = winsdk("digest", tree).stdout.strip()
    expect(re.fullmatch(r"[0-9a-f]{64}", first or ""), "digest prints no SHA-256")
    (tree / "iron-winsdk.txt").write_text("the installer's stamp")
    expect(winsdk("digest", tree).stdout.strip() == first, "the stamp changes the digest")
    (tree / "sdk/Include/Windows.h").write_text("two")
    second = winsdk("digest", tree).stdout.strip()
    expect(second != first, "a changed header keeps the digest")
    os.remove(tree / "sdk/include")
    os.symlink("Elsewhere", tree / "sdk/include")
    expect(winsdk("digest", tree).stdout.strip() != second, "a changed link keeps the digest")


def pins():
    text = PINS.read_text().replace("\\\n", " ")
    return dict(re.findall(r'^#define IRON_WINSDK_(\w+)\s+"([^"]*)"', text, re.M))


def check_pins(work):
    found = pins()
    expect(set(found) == {"XWIN", "XWIN_SHA256", "MANIFEST_URL", "MANIFEST_SHA256", "SDK", "CRT", "TREE_SHA256"},
           f"the SDK pins in toolchain_pins.h are {sorted(found)}")
    for name in ("XWIN_SHA256", "MANIFEST_SHA256", "TREE_SHA256"):
        expect(re.fullmatch(r"[0-9a-f]{64}", found[name]), f"IRON_WINSDK_{name} is not a SHA-256")
    expect(found["MANIFEST_URL"].startswith("https://download.visualstudio.microsoft.com/"),
           "the channel manifest is not Microsoft's content-addressed address")
    # The licence is accepted by whoever passes the flag, never silently.
    dest = work / "no licence"
    refused = subprocess.run(["bash", str(ROOT / "scripts/toolchain/install_winsdk.sh"), str(dest)],
                             capture_output=True, text=True)
    expect(refused.returncode == 2 and not dest.exists(), "install_winsdk.sh runs without --accept-license")
    return found


def _quiet(call, *args):
    with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
        return call(*args)


def check_winrt(work):
    saved = os.environ.pop("IRON_WINDOWS_TESTS_REQUIRED", None)
    # The reasons are the tests' own output, not this one's: only the calls
    # are quiet, so a failed expect still prints.
    try:
        expect(_quiet(winrt.cannot_run, "no wine") == winrt.SKIP, "a test that cannot run is not a skip")
        os.environ["IRON_WINDOWS_TESTS_REQUIRED"] = "1"
        expect(_quiet(winrt.cannot_run, "no wine") == 1, "IRON_WINDOWS_TESTS_REQUIRED=1 still skips")
        expect(_quiet(winrt.tools, "no-such-mingw-compiler") == 1, "a missing compiler is still a skip when required")
        del os.environ["IRON_WINDOWS_TESTS_REQUIRED"]
        rt = os.environ.pop("IRON_RT_DIR", None)
        expect(_quiet(winrt.runtime, "ironc", None) == winrt.SKIP, "no runtime and no cache is not a skip")
        if rt:
            os.environ["IRON_RT_DIR"] = rt
    finally:
        if saved is not None:
            os.environ["IRON_WINDOWS_TESTS_REQUIRED"] = saved
    # The bundle is rebuilt for any change to what it is compiled from.
    tree = work / "checkout"
    for name in winrt.RUNTIME_SOURCES + winrt.BUILD_INPUTS:
        path = tree / name
        if "." in Path(name).name:
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(name)
        else:
            path.mkdir(parents=True, exist_ok=True)
            (path / "file.c").write_text(name)
    real, winrt.ROOT = winrt.ROOT, tree
    try:
        base = winrt._source_key("ironc 1", ["sdk"])
        expect(winrt._source_key("ironc 1", ["sdk"]) == base, "the same sources give two keys")
        expect(winrt._source_key("ironc 2", ["sdk"]) != base, "another compiler keeps the key")
        expect(winrt._source_key("ironc 1", ["other sdk"]) != base, "another SDK keeps the key")
        for name in winrt.RUNTIME_SOURCES + winrt.BUILD_INPUTS:
            path = tree / name
            file = path if path.is_file() else path / "file.c"
            before = file.read_text()
            file.write_text(before + " changed")
            expect(winrt._source_key("ironc 1", ["sdk"]) != base, f"a change to {name} keeps the bundle")
            file.write_text(before)
        (tree / "src/runtime/new.c").write_text("new")
        expect(winrt._source_key("ironc 1", ["sdk"]) != base, "a new runtime source keeps the bundle")
    finally:
        winrt.ROOT = real


def stubs(folder, names):
    """A directory of programs that do nothing, one per name."""
    folder.mkdir()
    for name in names:
        (folder / name).write_text("#!/bin/sh\nexit 0\n")
        (folder / name).chmod(0o755)
    return folder


def check_image_programs():
    match = re.search(r"^programs=\((.*?)\)", CHECK_IMAGE.read_text(), re.M | re.S)
    expect(match, f"no programs=(...) array in {CHECK_IMAGE}")
    return [word for line in match.group(1).splitlines() for word in line.split("#")[0].split()]


def check_image(work):
    """The runner image's own check fails on what the Wine tests would miss (#1797)."""
    programs = check_image_programs()
    for name in (*winrt.WINE_PROGRAMS, "x86_64-w64-mingw32-gcc", "python3"):
        expect(name in programs, f"check-image.sh does not check for {name}")

    def run(folder, **env):
        return subprocess.run(["/bin/bash", str(CHECK_IMAGE)], env={"PATH": str(folder), **env},
                              capture_output=True, text=True)

    sdk = {"IRON_WINSDK": str(work / "sdk"), "IRON_WINDOWS_BUILTINS": str(work / "builtins")}
    for index, missing in enumerate(programs):
        out = run(stubs(work / f"without {index}", [p for p in programs if p != missing]), **sdk)
        expect(out.returncode != 0 and missing in out.stderr.split(),
               f"check-image.sh passes without {missing}: {out.returncode} {out.stderr}")
    out = run(stubs(work / "without two", programs[2:]), **sdk)
    expect(out.returncode != 0 and set(programs[:2]) <= set(out.stderr.split()),
           f"check-image.sh does not name both missing programs: {out.stderr}")
    out = run(stubs(work / "all", programs))
    expect(out.returncode != 0 and "IRON_WINSDK" in out.stderr,
           f"check-image.sh passes without IRON_WINSDK: {out.returncode} {out.stderr}")
    (work / "sdk").mkdir()
    (work / "builtins").mkdir()
    out = run(work / "all", **sdk)
    expect(out.returncode != 0 and "iron-winsdk.txt" in out.stderr,
           f"check-image.sh passes an SDK directory the installer did not fill: {out.stderr}")

    # The image installs the package that puts wine and wineserver on PATH
    # (wine64 alone has neither) and runs the check once IRON_WINSDK is set.
    text = CONTAINERFILE.read_text()
    lines = text.replace("\\\n", " ").splitlines()
    installs = [line for line in lines if "apt-get install" in line]
    expect(any(re.search(r"(?<![\w-])wine(?![\w-])", line) for line in installs),
           "the Containerfile does not install the package wine")
    expect(re.search(r"^COPY\s.*scripts/ci/self-hosted/check-image\.sh\s", text, re.M),
           "the Containerfile does not copy check-image.sh")
    at = lambda pattern: next((i for i, line in enumerate(lines) if re.search(pattern, line)), None)
    sets, checks, entry = at(r"^ENV\s.*IRON_WINSDK="), at(r"^RUN\s.*check-image"), at(r"^ENTRYPOINT")
    expect(None not in (sets, checks, entry) and sets < checks < entry,
           f"the Containerfile does not run check-image after IRON_WINSDK is set: {sets} {checks} {entry}")

    # The tests themselves ask for wineserver as well as wine.
    if winrt.WINDOWS:
        return
    saved = {name: os.environ.get(name) for name in ("PATH", "IRON_WINDOWS_TESTS_REQUIRED")}
    said = io.StringIO()
    try:
        os.environ["PATH"] = str(stubs(work / "wine only", ["wine", "x86_64-w64-mingw32-gcc"]))
        os.environ.pop("IRON_WINDOWS_TESTS_REQUIRED", None)
        with contextlib.redirect_stdout(said), contextlib.redirect_stderr(said):
            skipped = winrt.tools("x86_64-w64-mingw32-gcc")
            os.environ["IRON_WINDOWS_TESTS_REQUIRED"] = "1"
            failed = winrt.tools("x86_64-w64-mingw32-gcc")
        expect(skipped == winrt.SKIP, f"a missing wineserver is not a skip: {skipped}")
        expect(failed == 1, f"a missing wineserver is not a failure when required: {failed}")
        expect("wineserver" in said.getvalue(), f"the reason does not name wineserver: {said.getvalue()}")
    finally:
        for name, value in saved.items():
            if value is None:
                os.environ.pop(name, None)
            else:
                os.environ[name] = value


def check_installed_sdk(work, toolchain, found):
    sdk = winrt.sdk_root()
    stamp = dict(line.split(" ", 1) for line in (sdk / "iron-winsdk.txt").read_text().splitlines())
    expect(stamp == {"xwin": found["XWIN"], "manifest": found["MANIFEST_SHA256"], "sdk": found["SDK"],
                     "crt": found["CRT"], "tree": found["TREE_SHA256"]},
           f"{sdk} is not the SDK pinned in toolchain_pins.h: {stamp}")
    expect(winsdk("digest", sdk).stdout.strip() == found["TREE_SHA256"],
           f"the files in {sdk} are not the pinned ones")
    # A directory that is not the pinned SDK compiles nothing.
    for what, lines in [("no stamp", None), ("another SDK", "tree " + "0" * 64 + "\n")]:
        fake = work / what
        fake.mkdir()
        if lines:
            (fake / "iron-winsdk.txt").write_text(lines)
        out = work / f"out {what}"
        env = dict(os.environ, IRON_TOOLCHAIN=str(toolchain), IRON_WINSDK=str(fake))
        refused = subprocess.run(["bash", str(ROOT / "scripts/rt/build_windows_bundle.sh"), "windows-x86_64",
                                  "0.0.0", str(out)], env=env, capture_output=True, text=True)
        expect(refused.returncode != 0 and "install_winsdk.sh" in refused.stderr
               and not list(out.glob("*.tar.gz")), f"a directory with {what} is compiled against: {refused.stderr}")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("ironc", type=Path)
    args = parser.parse_args()
    toolchain = Path(subprocess.check_output([str(args.ironc), "toolchain", "path"], text=True).strip())
    with tempfile.TemporaryDirectory(prefix="iron winrt ") as temp:
        work = Path(temp)
        for part in (check_redistribution, check_digest, check_winrt, check_image):
            folder = work / part.__name__
            folder.mkdir()
            part(folder)
        (work / "exports").mkdir()
        check_exports(work / "exports", toolchain)
        (work / "pins").mkdir()
        found = check_pins(work / "pins")
        if winrt.sdk_root():
            (work / "installed").mkdir()
            check_installed_sdk(work / "installed", toolchain, found)
            print("the installed Windows SDK is the pinned one")
        else:
            print("IRON_WINSDK is not set: the installed SDK was not checked")
    print(f"winrt_test OK ({checks} checks)")


if __name__ == "__main__":
    main()
