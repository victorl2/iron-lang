#!/usr/bin/env python3
"""`check --extern-header=FILE` writes a C header that holds an Iron
program and the C code behind its extern funcs together (#2448).

The header has the prototype of every `extern func` of the program and,
for every object their signatures hand to C, assertions that the C type of
the same name has the Iron object's size, alignment and fields. A C file
that includes it does not compile when a definition or a record differs.

What runs, with the toolchain ironc pins:

1. records.iron with adapter.c over library.h: the header is written, the
   adapter compiles against it for this machine and for 64-bit Windows,
   and the linked program passes records by value and by pointer in both
   directions, in a development and a release build. One of the records
   is returned by value and is also a field, a list element and an
   optional: on main the generated C named that struct two ways and did
   not compile.
2. Each BAD_ macro of library.h and adapter.c breaks one thing (a width, a
   sign, an order, an integer where a float is, packing, a missing or an
   extra field, another record of the same size, a pointer to another
   record, a number where a pointer is, a parameter, a result, a
   parameter count), and so does packing left in force at the include
   (`#pragma pack` without its pop, `-fpack-struct`): each must be an
   error of the C compiler that names what differs.
3. shapes.iron: declarations with no C form (a list, an interface value,
   an object holding a list or a fixed-size array) are written as
   comments that say why, a record held by value by the record it points
   to is written after it, and no parameter name reaches the C file. The
   text is compared with shapes_extern.h.
4. The option: a program with errors writes nothing and fails; an
   unchanged header keeps its modification time; it belongs to `check`;
   `iron check` takes it for a package; the standard library's own extern
   funcs are not the program's.

Usage: extern_header.py IRONC
"""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent / "extern_header"
ROOT = HERE.parents[2]
TIMEOUT = 600

# (macro, what the C compiler must say)
BROKEN = [
    ("BAD_SIGN", "the field kind of the C type FeedSource is not IRON_EXTERN_SIGNED"),
    ("BAD_PACKED", "the C type FeedOrder does not have the alignment of the Iron object FeedOrder"),
    ("BAD_WIDTH", "the field code of the C type FeedOrder is not at the offset of the Iron field"),
    ("BAD_ORDER", "the field price of the C type FeedState is not at the offset of the Iron field"),
    ("BAD_KIND", "the field price of the C type FeedState is not IRON_EXTERN_FLOATING"),
    ("BAD_BOOL", "the field live of the C type FeedState is not IRON_EXTERN_BOOL"),
    ("BAD_MISSING", "no member named 'last' in 'FeedState'"),
    ("BAD_EXTRA", "the C type FeedState does not have the size of the Iron object FeedState"),
    ("BAD_PARAM", "conflicting types for 'feedOrderSum'"),
    ("BAD_RESULT", "conflicting types for 'feedBump'"),
    ("BAD_COUNT", "conflicting types for 'feedBump'"),
    ("BAD_SCALAR", "conflicting types for 'feedName'"),
    ("BAD_NESTED", "the field source of the C type FeedState is not a FeedSource"),
    ("BAD_POINTEE", "the field last of the C type FeedState is not a pointer to FeedOrder"),
    ("BAD_NOT_POINTER", "incompatible operand types ('double' and 'void *')"),
    ("BAD_ARRAY", "the field user of the C type FeedState is not a pointer as the Iron field is"),
    ("BAD_ARRAY_OF_RECORD", "the field last of the C type FeedState is not a pointer to FeedOrder"),
    ("BAD_PACK_LEFT_ON", "this header is included while #pragma pack or -fpack-struct is in force"),
    ("-fpack-struct=1", "this header is included while #pragma pack or -fpack-struct is in force"),
]

failures = []


def fail(what, run=None):
    failures.append(what)
    print(f"FAIL: {what}")
    if run is not None:
        print(run.stdout[-3000:], run.stderr[-3000:])


def sh(command, cwd, **kwargs):
    return subprocess.run([str(c) for c in command], cwd=cwd, capture_output=True, text=True,
                          encoding="utf-8", errors="replace", timeout=TIMEOUT, **kwargs)


def main():
    ironc = Path(sys.argv[1]).resolve()
    exe = ".exe" if os.name == "nt" else ""
    tc = Path(subprocess.check_output([str(ironc), "toolchain", "path"], text=True).strip()) / "bin"
    clang, ar = tc / f"clang{exe}", tc / f"llvm-ar{exe}"
    resource = subprocess.check_output([str(clang), "-print-resource-dir"], text=True).strip()
    with tempfile.TemporaryDirectory(prefix="iron-extern-header-") as temp:
        work = Path(temp).resolve()
        cc = [clang, "-std=gnu17", "-Wall", "-Wextra", "-Werror", "-I", work, "-I", HERE,
              "-I", ROOT / "src"]

        # 1. The header, the adapter against it, the program.
        header = work / "records_extern.h"
        run = sh([ironc, "check", f"--extern-header={header}", HERE / "records.iron"], work)
        if run.returncode != 0 or not header.is_file() or run.stderr.strip():
            fail("records.iron: the header was not written quietly", run)
            return
        run = sh([*cc, "-c", HERE / "adapter.c", "-o", "adapter.o"], work)
        if run.returncode != 0:
            fail("adapter.c does not compile against the header", run)
            return
        run = sh([*cc, "--target=x86_64-pc-windows-msvc", "-nostdinc", "-isystem",
                  Path(resource) / "include", "-c", HERE / "adapter.c", "-o", "adapter.obj"], work)
        if run.returncode != 0:
            fail("adapter.c does not compile against the header for 64-bit Windows", run)
        sh([ar, "rcs", "libadapter.a", "adapter.o"], work)
        for mode in ([], ["--release"]):
            run = sh([ironc, "build", *mode, f"-L{work}", "-ladapter", HERE / "records.iron",
                      "-o", work / f"records{exe}"], work)
            if run.returncode == 0:
                run = sh([work / f"records{exe}"], work)
            if run.returncode != 0 or "extern header program ok" not in run.stdout:
                fail(f"records.iron {' '.join(mode) or 'development build'}", run)

        # 2. Every difference is a C compile error that names it.
        for macro, message in BROKEN:
            option = macro if macro.startswith("-") else f"-D{macro}"
            run = sh([*cc, option, "-c", HERE / "adapter.c", "-o", "broken.o"], work)
            if run.returncode == 0 or message not in run.stderr:
                fail(f"{macro}: expected a C error with `{message}`", run)

        # A pointer the library declares volatile is still that pointer.
        run = sh([*cc, "-DGOOD_VOLATILE", "-Wno-incompatible-pointer-types-discards-qualifiers",
                  "-c", HERE / "adapter.c", "-o", "volatile.o"], work)
        if run.returncode != 0:
            fail("a `const volatile FeedOrder *` field was refused", run)

        # Two Iron spellings, one C prototype (#3428).
        source = work / "aliases.iron"
        for first, second in [
            ("(width: Int32, height: Int32)", "(width: Int32)"),
            ("(x: UInt32)", "(x: Int32)"),
            ("(x: *unchecked Int32)", "(x: *unchecked Float32)"),
            ("() -> Int", "() -> Int32"),
            ("() -> String", "()"),
        ]:
            for a, b in [("open_box", "OpenBox"), ("OpenBox", "open_box")]:
                source.write_text(f"extern func {a}{first}\nextern func {b}{second}\n"
                                  'func main() { println("a") }\n', encoding="utf-8")
                run = sh([ironc, "check", source], work)
                if run.returncode == 0 or not all(s in run.stderr for s in
                        ("E0201", "OpenBox", "open_box", "aliases.iron:2:", "first declaration here")):
                    fail(f"conflicting declarations of {a} and {b}", run)

        source.write_text(
            "extern func open_box(width: Int32, height: Int32)\n"
            "extern func OpenBox(w: Int32, h: Int32) -> Void\n"
            "extern func read_id(a: Int, b: UInt, p: *unchecked Void) -> String?\n"
            "extern func ReadId(x: Int64, y: UInt64, q: ?*unchecked Void) -> String\n"
            "func main() {}\n", encoding="utf-8")
        run = sh([ironc, "build", source, "-o", work / f"aliases{exe}"], work)
        if run.returncode != 0:
            fail("compatible extern declarations", run)

        # 3. What has no C form is a comment, and the header still compiles.
        shapes = work / "shapes_extern.h"
        run = sh([ironc, "check", f"--extern-header={shapes}", HERE / "shapes.iron"], work)
        note = "note: --extern-header: 8 declarations have no C form"
        if run.returncode != 0 or note not in run.stderr:
            fail("shapes.iron: expected the header and the note of 8 declarations", run)
        elif shapes.read_text(encoding="utf-8") != (HERE / "shapes_extern.h").read_text(encoding="utf-8"):
            diff = sh(["diff", "-u", HERE / "shapes_extern.h", shapes], work)
            fail("shapes.iron: the header differs from tests/integration/extern_header/shapes_extern.h", diff)
        else:
            run = sh([*cc, "-c", HERE / "shapes_user.c", "-o", "shapes.o"], work)
            if run.returncode != 0:
                fail("shapes_user.c does not compile against the header", run)

        # 4. The option.
        os.utime(header, (1_000_000_000, 1_000_000_000))
        run = sh([ironc, "check", f"--extern-header={header}", HERE / "records.iron"], work)
        if run.returncode != 0 or header.stat().st_mtime != 1_000_000_000:
            fail("an unchanged header was written again", run)
        changed = work / "changed.iron"
        changed.write_text((HERE / "records.iron").read_text(encoding="utf-8")
                           + "\nextern func feedMore(n: Int32) -> Int32\n", encoding="utf-8")
        run = sh([ironc, "check", f"--extern-header={header}", changed], work)
        if (run.returncode != 0 or header.stat().st_mtime == 1_000_000_000
                or "int32_t feedMore(int32_t _p0);" not in header.read_text(encoding="utf-8")):
            fail("a changed program did not rewrite the header", run)

        wrong = work / "wrong.iron"
        wrong.write_text("extern func cAnswer() -> Int32\nfunc main() { val n: Int = \"text\" }\n",
                         encoding="utf-8")
        absent = work / "wrong_extern.h"
        run = sh([ironc, "check", f"--extern-header={absent}", wrong], work)
        if run.returncode == 0 or absent.exists() or "is not written, because the program has errors" not in run.stderr:
            fail("a program with errors wrote a header or passed", run)
        run = sh([ironc, "check", f"--extern-header={work / 'no such dir' / 'x.h'}",
                  HERE / "records.iron"], work)
        if run.returncode == 0 or "cannot write" not in run.stderr:
            fail("a header that cannot be written did not fail the check", run)
        source = work / "source.iron"
        shutil.copy(HERE / "records.iron", source)
        run = sh([ironc, "check", f"--extern-header={source}", source], work)
        if (run.returncode == 0 or "exists and was not written by this option" not in run.stderr
                or source.read_text(encoding="utf-8") != (HERE / "records.iron").read_text(encoding="utf-8")):
            fail("--extern-header naming a file it did not write wrote over it or passed", run)
        cxx = sh([*cc[:1], "-x", "c++", "-I", work, "-I", HERE, "-I", ROOT / "src", "-fsyntax-only",
                  "-include", "stdint.h", header], work)
        if cxx.returncode == 0 or "this header is C (C11)" not in cxx.stderr:
            fail("the header included in C++ does not say that it is C", cxx)
        for command, message in [
                (["build", f"--extern-header={header}", HERE / "records.iron"],
                 "--extern-header belongs to the check command"),
                (["check", "--extern-header", HERE / "records.iron"],
                 "--extern-header takes a file"),
                (["check", "--extern-header=", HERE / "records.iron"],
                 "--extern-header takes a file")]:
            run = sh([ironc, *command], work)
            if run.returncode == 0 or message not in run.stderr:
                fail(f"ironc {command[0]} {command[1]}: expected `{message}`", run)

        # The library's own extern funcs (the worker pool's) are not the
        # program's, and a program without any gets a header without any.
        pool = work / "pool.iron"
        pool.write_text("func main() {\n    val workers = Pool(\"p\", 1)\n    println(\"made\")\n}\n",
                        encoding="utf-8")
        none = work / "pool_extern.h"
        run = sh([ironc, "check", f"--extern-header={none}", pool], work)
        text = none.read_text(encoding="utf-8") if none.is_file() else ""
        if run.returncode != 0 or "iron_worker_pool" in text or "extern func" in text.split("#endif", 1)[-1]:
            fail("the standard library's extern funcs were written for a program without any", run)

        # A package, through `iron check`.
        package = work / "package"
        shutil.copytree(ROOT / "tests/integration/package_adapter", package)
        iron = ironc.with_name(f"iron{exe}")
        run = sh([iron, "check", "--extern-header=answer_extern.h"], package)
        written = package / "answer_extern.h"
        if (run.returncode != 0 or not written.is_file()
                or "int64_t adapterAnswer(void);" not in written.read_text(encoding="utf-8")):
            fail("iron check --extern-header in a package", run)
        else:
            (package / "checked.c").write_text('#include "answer_extern.h"\n#include "answer.c"\n',
                                               encoding="utf-8")
            run = sh([*cc, "-I", package, "-c", package / "checked.c", "-o", "checked.o"], work)
            if run.returncode != 0:
                fail("the package's adapter does not compile against its header", run)
        for bare in ("--extern-header", "--extern-header="):
            run = sh([iron, "check", bare], package)
            if run.returncode == 0 or "--extern-header takes a file" not in run.stderr:
                fail(f"iron check {bare}: expected `--extern-header takes a file`", run)

    if failures:
        print(f"extern_header: {len(failures)} failure(s)")
        return 1
    print(f"extern_header OK ({len(BROKEN)} differences refused by the C compiler)")
    return 0


if __name__ == "__main__":
    sys.exit(main() or (1 if failures else 0))
