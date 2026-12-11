"""Exercise the same CMake entry point that stamps the three executables."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


class GitVersion(unittest.TestCase):
    def test_history_and_fallback(self):
        source = Path(__file__).resolve().parents[2]
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp) / "repo"
            module = Path("cmake/IronVersion.cmake")
            (repo / "cmake").mkdir(parents=True)
            shutil.copy(source / module, repo / module)
            (repo / "VERSION").write_text("5.2.0-alpha\n")

            def git(*args):
                return subprocess.check_output(["git", *args], cwd=repo, text=True).strip()

            def version(at=repo):
                return subprocess.check_output(["cmake", "-P", str(module)], cwd=at, text=True).strip()

            self.assertEqual(version(), "5.2.0-alpha")
            git("init", "-q", "-b", "main")
            git("config", "user.name", "Version fixture")
            git("config", "user.email", "fixture@example.invalid")
            git("config", "commit.gpgsign", "false")
            git("config", "tag.gpgsign", "false")
            git("add", ".")
            git("commit", "-qm", "release")
            git("tag", "v6.0.0-alpha")
            self.assertEqual(version(), "6.0.0-alpha")
            git("switch", "-qc", "side")
            git("commit", "-q", "--allow-empty", "-m", "side")
            git("tag", "v7.0.0")
            git("switch", "-q", "main")
            git("merge", "--no-ff", "-qm", "merge", "side")
            for tag in ("toolchain-23.1.2", "dev", "v6.0.0-invalid_pre"):
                git("tag", tag)
            self.assertEqual(version(), "6.0.0-alpha.dev.1+g" + git("rev-parse", "--short=8", "HEAD"))
            shallow = Path(tmp) / "shallow"
            git("clone", "-q", "--depth=1", "--no-tags", repo.as_uri(), str(shallow))
            self.assertEqual(version(shallow), "5.2.0-alpha")
            git("tag", "v6.0.0-beta.1")
            git("commit", "-q", "--allow-empty", "-m", "next")
            self.assertEqual(version(), "6.0.0-beta.1.dev.1+g" + git("rev-parse", "--short=8", "HEAD"))
            git("tag", "v6.0.0")
            git("commit", "-q", "--allow-empty", "-m", "after stable")
            self.assertEqual(version(), "6.0.1-dev.1+g" + git("rev-parse", "--short=8", "HEAD"))


if __name__ == "__main__":
    unittest.main()
