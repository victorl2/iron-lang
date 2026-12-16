"""Link a C library into a program that is built without a runtime bundle (#1460).

Native Windows only, from an x64 Developer prompt: without a bundle ironc
compiles the runtime from source with clang-cl and links with the SDK's
linker. The -L directory has a space in its name.
"""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]


def main():
    if os.name != "nt":
        print("skipped: the no-bundle build exists on a Windows host only")
        return 77
    ironc = Path(sys.argv[1]).resolve()
    iron = ironc.with_name("iron.exe")
    tc = Path(subprocess.check_output([str(ironc), "toolchain", "path"], text=True).strip()) / "bin"
    env = {k: v for k, v in os.environ.items() if k.upper() != "IRON_RT_DIR"}
    with tempfile.TemporaryDirectory(prefix="iron no bundle ") as temp:
        work = Path(temp).resolve()
        libs = work / "lib dir"
        libs.mkdir()
        package = work / "link pkg"
        shutil.copytree(ROOT / "tests/integration/package_adapter", package)
        subprocess.run([str(tc / "clang.exe"), "--target=x86_64-pc-windows-msvc", "-O2", "-c",
                        str(package / "answer.c"), "-o", str(work / "answer.obj")], check=True)
        # Once under the name the SDK uses and once under the one an Iron
        # library package produces.
        subprocess.run([str(tc / "llvm-ar.exe"), "rcs", str(libs / "answer.lib"), str(work / "answer.obj")], check=True)
        other = work / "other dir"
        other.mkdir()
        shutil.copy(libs / "answer.lib", other / "libanswer.a")
        for directory, exe in ((libs, "single.exe"), (other, "archive.exe")):
            result = subprocess.run([str(ironc), "build", "--verbose", f"-L{directory}", "-lanswer",
                                     str(package / "src" / "main.iron"), "-o", str(work / exe)],
                                    env=env, capture_output=True, text=True)
            if result.returncode != 0:
                print(result.stdout, result.stderr, sep="\n", file=sys.stderr)
                return 1
            if "clang-cl invocation" not in result.stderr:
                print("the build used a runtime bundle; this test is for the build without one", file=sys.stderr)
                return 1
            subprocess.run([str(work / exe)], check=True, timeout=600)
        subprocess.run([str(iron), "build", f"-L{libs}", "-lanswer", "-o", str(work / "pkg.exe")],
                       cwd=package, env=env, check=True)
        subprocess.run([str(work / "pkg.exe")], check=True, timeout=600)
    print("no-bundle link: a library in a directory with a space links and runs")
    return 0


if __name__ == "__main__":
    sys.exit(main())
