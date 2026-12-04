"""Check source locations and locals in DWARF from configured ELF/Mach-O bundles."""
import os
from pathlib import Path
import platform
import shutil
import subprocess
import sys
import tempfile


def main():
    root = os.environ.get("IRON_RT_DIR")
    if not root:
        print("No runtime bundles configured")
        return 77
    compiler = Path(sys.argv[1]).resolve()
    source = Path(__file__).resolve().with_name("stepping.iron")
    dump = shutil.which("llvm-dwarfdump") or shutil.which("dwarfdump")
    if not dump:
        print("llvm-dwarfdump unavailable")
        return 77

    host_arch = {"aarch64": "arm64"}.get(platform.machine(), platform.machine())
    count = 0
    for manifest in sorted(Path(root).glob("*/rt.txt")):
        target = manifest.parent.name
        if not target.startswith(("macos-", "linux-")):
            continue
        # On Linux the host spelling selects the native glibc compiler path.
        if sys.platform.startswith("linux") and target == "linux-" + host_arch:
            continue
        with tempfile.TemporaryDirectory() as directory:
            work = Path(directory)
            exe = work / "debug sample"
            subprocess.run([compiler, "build", "--debug", "--target=" + target,
                            source, "-o", exe], cwd=work, check=True)
            assert not (work / ".iron-build").exists(), "source debug retained the generated C"
            obj = Path(str(exe) + ".dSYM") if target.startswith("macos-") else exe
            info = subprocess.check_output([dump, "--name=product", obj], text=True)
            assert "DW_TAG_variable" in info and str(source) in info, (target, info)
            kept = work / "retained"
            subprocess.run([compiler, "build", "--debug-build", "--target=" + target,
                            source, "-o", kept], cwd=work, check=True)
            assert (work / ".iron-build" / "retained.c").is_file()
            assert not (work / "retained.dSYM").exists()
            release = work / "release"
            subprocess.run([compiler, "build", "--release", "--debug", "--target=" + target,
                            source, "-o", release], cwd=work, check=True)
            assert not (work / "release.dSYM").exists()
            assert "DW_TAG_variable" not in subprocess.check_output(
                [dump, "--name=product", release], text=True)
            count += 1
    if not count:
        print("No ELF or Mach-O cross runtime configured")
        return 77
    return 0


if __name__ == "__main__":
    sys.exit(main())
