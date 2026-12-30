"""Exercise the report script with saved stderr and a local stand-in for gh."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


SCRIPT = Path(__file__).resolve().parents[2] / "scripts/fuzz_crash_to_fixture.sh"
TRACE = """\
    #0 0xADDR01 in __sanitizer_print_stack_trace (binary+0xADDR01)
    #1 0xADDR02 in fuzzer::PrintStackTrace() compiler-rt/lib/fuzzer/FuzzerUtil.cpp:32:7
    #2 0xADDR03 in fuzzer::Fuzzer::CrashCallback() (BuildId: ADDR)
    #3 0xADDR04 in __interceptor_raise
    #4 0xADDR05 in __pthread_kill_implementation ./nptl/pthread_kill.c:22:2
    #5 0xADDR06 in abort /lib/libc.so.6
    #6 0xADDR07 in iron_example /build/ADDR/src/example.c:27:5 (BuildId: ADDR)
    #7 0xADDR08 in second (binary+0xADDR08)
    #8 0xADDR09 in LLVMFuzzerTestOneInput /build/ADDR/tests/fuzz/example.c:13
    #9 0xADDR10 in later
"""


class ReportTest(unittest.TestCase):
    def report(self, log, target="comments", data=b"same"):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            script = root / "scripts" / SCRIPT.name
            script.parent.mkdir()
            shutil.copyfile(SCRIPT, script)
            binary = root / "build/tests/fuzz" / ("fuzz_" + target)
            binary.parent.mkdir(parents=True)
            binary.write_text("""#!/bin/sh
case "$1" in
    -minimize*) for arg do
        case "$arg" in -exact_artifact_path=*) cp "$INPUT" "${arg#*=}" ;; esac
    done ;;
    *) cat "$LOG" >&2 ;;
esac
""")
            binary.chmod(0o755)
            (root / "stderr").write_text(log)
            gh = root / "gh"
            gh.write_text("""#!/bin/sh
case "$2" in
    list) echo 0 ;;
    create) printf '%s\\n' "$@" > "$BODY" ;;
    *) exit 1 ;;
esac
""")
            gh.chmod(0o755)
            (root / "crash-1").write_bytes(data)
            env = dict(os.environ, PATH=tmp + ":" + os.environ["PATH"],
                       LOG=str(root / "stderr"), BODY=str(root / "issue"),
                       INPUT=str(root / "crash-1"))
            result = subprocess.run(
                ["bash", script, "--target", target, "--crash-dir", root,
                 "--run-id", "123", "--sha", "1234", "--open-issue"],
                env=env, check=True, capture_output=True, text=True)
            signature = result.stdout.split("signature: ")[1].splitlines()[0]
            body = (root / "issue").read_text()
            self.assertIn("Fuzz crash: " + signature, body)
            return signature, body

    def test_minimized_input_belongs_to_this_report(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            script = root / "scripts" / SCRIPT.name
            script.parent.mkdir()
            shutil.copyfile(SCRIPT, script)
            binary = root / "build/tests/fuzz/fuzz_comments"
            binary.parent.mkdir(parents=True)
            binary.write_text("""#!/bin/sh
for arg do
    case "$arg" in -exact_artifact_path=*) out=${arg#*=} ;; esac
    input=$arg
done
case "$1" in
    -minimize*) case "$(cat "$input")" in
        original) exit 1 ;;
        *) printf 'short-' > "$out"; cat "$input" >> "$out" ;;
    esac ;;
    *) cat "$input" >> replayed ;;
esac
""")
            binary.chmod(0o755)
            reports = root / "input files"
            reports.mkdir()
            (root / "unrelated").write_text("unrelated\n")
            (reports / "crash-1").write_text("original\n")
            cmd = ["bash", script, "--target", "comments", "--crash-dir", reports,
                   "--run-id", "123", "--sha", "1234"]
            subprocess.run(cmd, cwd=root, check=True, capture_output=True)
            replayed = root / "replayed"
            self.assertEqual(replayed.read_text(), "original\n")
            (reports / "min-stale").write_text("stale\n")
            (reports / "crash-2").write_text("second\n")
            (reports / "timeout-1").write_text("third\n")
            replayed.write_text("")
            subprocess.run(cmd, cwd=root, check=True, capture_output=True)
            self.assertEqual(replayed.read_text().splitlines(), ["original", "short-second", "short-third"])

    def test_normalized_frames(self):
        trace = TRACE.replace("ADDR", "aaa")
        sig, body = self.report(trace)
        self.assertEqual(sig, self.report(TRACE.replace("ADDR", "bbb"))[0])
        self.assertNotEqual(sig, self.report(trace.replace("iron_example", "another"))[0])
        self.assertNotEqual(sig, self.report(trace.replace(":27:", ":28:"))[0])
        self.assertNotEqual(sig, self.report(trace, target="typecheck")[0])
        self.assertEqual(sig, self.report(trace.replace("later", "changed"))[0])
        self.assertIn("iron_example src/example.c:27\nsecond\nLLVMFuzzerTestOneInput tests/fuzz/example.c:13", body)
        for noise in ("0xaaa", "BuildId", "fuzzer::", "abort", "__sanitizer", "later"):
            self.assertNotIn(noise, body)

    def test_no_frames(self):
        log = "/work/src/numbers.c:42:8: runtime error: invalid value 3"
        sig, body = self.report(log)
        self.assertNotEqual(sig, "da39a3ee")
        self.assertIn("src/numbers.c:42", body)
        self.assertEqual(sig, self.report(log.replace("work", "other"))[0])
        self.assertNotEqual(sig, self.report(log.replace("42", "43"))[0])
        self.assertNotEqual(self.report("")[0], self.report("", data=b"other")[0])


if __name__ == "__main__":
    unittest.main()
