"""Check the Windows bundle's source-debugging artifacts without starting a debugger."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def main():
    if "IRON_RT_DIR" not in os.environ:
        print("Windows runtime bundle not configured")
        return 77
    compiler = Path(sys.argv[1]).resolve()
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp)
        source = work / "debug_bundle_source.iron"
        source.write_text('func main() { println("debug") }\n', encoding="utf-8")
        subprocess.run([compiler, "build", "--target=windows-x86_64", "--debug",
                        source, "-o", "example.exe"], cwd=work, check=True)
        assert (work / "example.exe").is_file()
        pdb = (work / "example.pdb").read_bytes()
        assert pdb.startswith(b"Microsoft C/C++ MSF"), "missing PDB header"
        assert source.name.encode() in pdb, "PDB missing the Iron source file"
        assert not (work / ".iron-build").exists(), "--debug retained the generated C"
    return 0


if __name__ == "__main__":
    sys.exit(main())
