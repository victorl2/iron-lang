#!/usr/bin/env python3
"""What the bundle scripts need from a Windows SDK splat on a Linux host.

A splat is the directory `xwin splat` writes: Microsoft's CRT and Windows
SDK headers and import libraries, installed by
scripts/toolchain/install_winsdk.sh. It is read to compile the Windows
runtime on Linux. Nothing in it may be copied anywhere: not into the
repository, a release, a toolchain or a runtime bundle.

  winsdk.py digest <splat>
      One SHA-256 over every file and link of the splat, in path order. The
      installer compares it with the pin in src/cli/toolchain_pins.h.

  winsdk.py exports [--ordinals-named] <import-library> <dll-pattern>
      The names the import library says the DLL exports, one a line. The
      pattern is matched against the DLL name of each member without regard
      to case (`kernel32.dll`, `api-ms-win-crt-*.dll`). Fails when a member
      names another DLL or nothing matches. A function the library imports
      by ordinal has no export name in it and is left out; with
      --ordinals-named it is listed under its symbol, for a DLL known to
      export its ordinals by name too (ws2_32).

  winsdk.py check <splat> <archive-or-directory>...
      Fails when a file of the splat is inside one of the archives or
      directories: as a file, as a member of a .tar.gz, or as an object
      inside a .lib or .a in either.
"""
import fnmatch
import hashlib
import io
import os
from pathlib import Path
import struct
import sys
import tarfile

AR_MAGIC = b"!<arch>\n"


def fail(message):
    print(f"winsdk.py: {message}", file=sys.stderr)
    sys.exit(1)


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def digest(splat):
    lines = []
    for folder, dirs, files in os.walk(splat):
        dirs.sort()
        # A link to a directory is listed by os.walk among the directories.
        for name in sorted(files + [d for d in dirs if os.path.islink(os.path.join(folder, d))]):
            path = os.path.join(folder, name)
            relative = os.path.relpath(path, splat)
            if relative == "iron-winsdk.txt":  # the installer's own stamp
                continue
            if os.path.islink(path):
                lines.append(f"link {relative} {os.readlink(path)}")
            else:
                with open(path, "rb") as f:
                    lines.append(f"file {relative} {hashlib.file_digest(f, 'sha256').hexdigest()}")
    lines.sort()
    return sha256("\n".join(lines).encode())


def archive_members(data):
    """The (name, bytes) members of an ar archive, the symbol tables and the
    long-name table left out. Names are not resolved: callers need content."""
    if not data.startswith(AR_MAGIC):
        return
    at = len(AR_MAGIC)
    while at + 60 <= len(data):
        header = data[at:at + 60]
        if header[58:60] != b"`\n":
            fail("malformed archive member header")
        name = header[:16].rstrip()
        size = int(header[48:58])
        body = data[at + 60:at + 60 + size]
        at += 60 + size + (size & 1)
        if name in (b"/", b"//", b"/SYM64/", b"__.SYMDEF", b"__.SYMDEF SORTED") or name.startswith(b"#1/"):
            # BSD long names (#1/N) put the name in front of the content.
            if name.startswith(b"#1/") :
                skip = int(name[3:])
                if not body[:skip].startswith(b"__.SYMDEF"):
                    yield name, body[skip:]
            continue
        yield name, body


def import_member(body):
    """(symbol, dll, export name) of a short import object, or None."""
    if len(body) < 20 or body[:4] != b"\x00\x00\xff\xff":
        return None
    _version, _machine, _stamp, size, _hint, kind = struct.unpack_from("<HHIIHH", body, 4)
    strings = body[20:20 + size].split(b"\x00")
    symbol, dll = strings[0].decode(), strings[1].decode()
    name_type = (kind >> 2) & 7
    if name_type == 0:      # by ordinal: the library gives no export name
        export = None
    elif name_type == 1:    # the symbol itself
        export = symbol
    elif name_type == 2:    # without the leading ?, @ or _
        export = symbol[1:] if symbol[:1] in "?@_" else symbol
    elif name_type == 3:    # without it and without the @N suffix
        export = (symbol[1:] if symbol[:1] in "?@_" else symbol).split("@")[0]
    elif name_type == 4:    # named explicitly
        export = strings[2].decode()
    else:
        fail(f"import object for {symbol} has unknown name type {name_type}")
    return symbol, dll, export


def exports(library, pattern, ordinals_named=False):
    data = Path(library).read_bytes()
    if not data.startswith(AR_MAGIC):
        fail(f"{library} is not an import library")
    names, others = set(), set()
    for _, body in archive_members(data):
        member = import_member(body)
        if member is None:
            continue  # the import descriptor and thunk objects
        symbol, dll, export = member
        if not fnmatch.fnmatchcase(dll.lower(), pattern.lower()):
            others.add(dll)
        elif export:
            names.add(export)
        elif ordinals_named:
            names.add(symbol)
    if others:
        fail(f"{library} also imports from {', '.join(sorted(others))}, not only {pattern}")
    if not names:
        fail(f"{library} names no export of {pattern}")
    return sorted(names)


def content_hashes(name, data, into, depth=0):
    """Record data and, for an archive, every object in it. Import objects
    are left out: they hold a function's name and its DLL's name and nothing
    else, so two tools write the same bytes for the same function."""
    if data.startswith(AR_MAGIC):
        for member, body in archive_members(data):
            if body and import_member(body) is None:
                into.setdefault(sha256(body), f"{name}({member.decode(errors='replace')})")
    if data:
        into.setdefault(sha256(data), name)


def splat_hashes(splat):
    hashes = {}
    for folder, _dirs, files in os.walk(splat):
        for name in files:
            path = os.path.join(folder, name)
            if os.path.islink(path) or os.path.relpath(path, splat) == "iron-winsdk.txt":
                continue
            with open(path, "rb") as f:
                content_hashes(os.path.relpath(path, splat), f.read(), hashes)
    if not hashes:
        fail(f"{splat} holds no file: not a Windows SDK splat")
    return hashes


def shipped(target):
    """Every (name, bytes) a target would publish."""
    target = Path(target)
    if target.is_dir():
        for folder, _dirs, files in os.walk(target):
            for name in files:
                path = Path(folder) / name
                if not path.is_symlink():
                    yield str(path), path.read_bytes()
    elif tarfile.is_tarfile(target):
        with tarfile.open(target) as tar:
            for entry in tar:
                if entry.isfile():
                    yield f"{target}:{entry.name}", tar.extractfile(entry).read()
    else:
        yield str(target), target.read_bytes()


def check(splat, targets):
    theirs = splat_hashes(splat)
    found = []
    for target in targets:
        if os.path.commonpath([os.path.realpath(target), os.path.realpath(splat)]) == os.path.realpath(splat):
            fail(f"{target} is inside the SDK splat {splat}")
        for name, data in shipped(target):
            ours = {}
            content_hashes(name, data, ours)
            found += [(where, theirs[h]) for h, where in ours.items() if h in theirs]
    if found:
        for where, origin in found:
            print(f"winsdk.py: {where} is {origin} of the Windows SDK splat", file=sys.stderr)
        fail(f"{len(found)} file(s) of the Windows SDK splat {splat} would be published; "
             "Microsoft's SDK and CRT are never redistributed")


def main(argv):
    if len(argv) == 3 and argv[1] == "digest":
        print(digest(argv[2]))
    elif len(argv) == 4 and argv[1] == "exports":
        print("\n".join(exports(argv[2], argv[3])))
    elif len(argv) == 5 and argv[1:3] == ["exports", "--ordinals-named"]:
        print("\n".join(exports(argv[3], argv[4], ordinals_named=True)))
    elif len(argv) >= 4 and argv[1] == "check":
        check(argv[2], argv[3:])
    else:
        print(__doc__.strip(), file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
