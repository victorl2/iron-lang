"""Directory entry boundaries, link traversal and atomic publication (#1821)."""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

compiler = str(Path(sys.argv[1]).resolve())
program = r'''
import io

func main() {
    assert(IO.list_dir("missing").is_err(), "missing directory")
    assert(IO.make_dir("a/b/c", false).is_err(), "parents required")
    assert(IO.make_dir("a//b/c/", true).is_ok(), "make parents")
    assert(IO.make_dir("a/b/c", true).is_ok(), "already exists")
    assert(IO.list_dir("a/b").expect("parent").len() == 1, "one entry")
    assert(IO.list_dir("a/b/c").expect("empty").len() == 0, "empty")
    assert(IO.remove("a").is_err(), "nonempty directory")
    val names = IO.list_dir("names").expect("names")
    assert(names.len() == 5, "one name per entry")
    assert(names[0] == ".first" and names[1] == "B", "hidden and upper case")
    assert(names[2] == "a" and names[3] == "a\nb" and names[4] == "é", "byte order")
    assert(IO.remove_dir_all("outside/file").is_err(), "a file")
    assert(IO.remove_dir_all("link/").is_err(), "a link")
    assert(IO.remove_dir_all("names/.").is_err(), "dot")
    assert(IO.remove_dir_all("names/..").is_err(), "dot dot")
    IO.remove_dir_all("names").expect("remove tree with links")
    assert(IO.read_file("outside/file").expect("link target") == "keep", "link followed")
    IO.write_atomic("a/b/c/new", "one").expect("create")
    IO.write_atomic("a/b/c/new", "two").expect("replace")
    assert(IO.read_file("a/b/c/new").expect("contents") == "two", "replacement")
    assert(IO.write_atomic("a/b/c", "bad").is_err(), "directory")
    assert(IO.write_atomic("missing/new", "bad").is_err(), "missing parent")
    assert(IO.make_dir("a/b/c/new/sub", true).is_err(), "parent is a file")
    assert(IO.list_dir("a/b/c").expect("one file").len() == 1, "temporary left behind")
    IO.write_atomic("link", "new file").expect("replace link")
    IO.remove("a/b/c/new").expect("remove file")
    IO.remove_dir_all("a").expect("remove directories")
    assert(IO.remove_dir_all("a").is_err(), "missing tree")
    println("ok")
}
'''
with tempfile.TemporaryDirectory() as work:
    os.chdir(work)
    Path("dirs.iron").write_text(program)
    for mode in ("on", "off", "strict"):
        subprocess.run([compiler, "build", "--borrow-check=" + mode, "dirs.iron", "-o", "dirs"],
                       check=True)
        root = Path(mode)
        names = root / "names"
        names.mkdir(parents=True)
        (root / "outside").mkdir()
        (root / "outside/file").write_text("keep")
        (root / "link").symlink_to("outside")
        (names / "a\nb").symlink_to("../outside")
        (names / ".first").symlink_to("..")
        for name in ("é", "a", "B"):   # (`A` is `a` on the disks of macOS)
            (names / name).touch()
        cmd = ["../dirs"]
        if mode == "off" and shutil.which("valgrind"):
            cmd = ["valgrind", "-q", "--error-exitcode=77", "--leak-check=full", *cmd]
        out = subprocess.check_output(cmd, cwd=root, text=True)
        if (out != "ok\n" or sorted(p.name for p in root.iterdir()) != ["link", "outside"]
                or (root / "link").is_symlink() or (root / "link").read_text() != "new file"
                or (root / "outside/file").read_text() != "keep"):
            sys.exit(f"unexpected result in {mode}: {out}")
    print("io_directories OK")
