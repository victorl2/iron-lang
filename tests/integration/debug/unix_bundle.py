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
            # dsymutil retains runtime records only when the program uses them.
            handles_source = source.with_name("regress.iron")
            handles = work / "handles"
            built = subprocess.run([compiler, "build", "--debug", "--target=" + target,
                                    handles_source, "-o", handles], cwd=work,
                                   stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
            print(built.stdout, end="")
            built.check_returncode()
            assert "excess elements in struct initializer" not in built.stdout, target
            symbols = Path(str(handles) + ".dSYM") if target.startswith("macos-") else handles
            writer = subprocess.check_output([dump, "--name=JsonWriter", symbols], text=True)
            assert "DW_TAG_typedef" in writer and "iron_json.c" in writer, (target, writer)
            for header in ("IronAllocHdr", "Iron_RcHeader"):
                record = subprocess.check_output([dump, "--name=" + header, symbols], text=True)
                assert "DW_TAG_structure_type" in record and "DW_AT_byte_size" in record, (target, record)
            kept = work / "retained"
            subprocess.run([compiler, "build", "--debug-build", "--target=" + target,
                            source, "-o", kept], cwd=work, check=True)
            assert (work / ".iron-build" / "retained.c").is_file()
            assert not (work / "retained.dSYM").exists()
            release = work / "release"
            subprocess.run([compiler, "build", "--release", "--debug", "--target=" + target,
                            handles_source, "-o", release], cwd=work, check=True)
            assert not (work / "release.dSYM").exists()
            release_info = subprocess.check_output(
                [dump, "--name=jw", "--name=JsonWriter", release], text=True)
            assert "DW_TAG_" not in release_info, (target, release_info)
            count += 1
    if not count:
        print("No ELF or Mach-O cross runtime configured")
        return 77
    return 0


if __name__ == "__main__":
    sys.exit(main())
