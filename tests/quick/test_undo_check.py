#!/usr/bin/env python3
"""The check that a branch takes back nothing merged shortly before it
(#1778, scripts/ci/undo_check.py): a tree built on an older main and
committed on top of the new one is refused, file by file; the same change
rebased, a branch that is merely behind, and a follow-up that edits what a
recent commit added are let through; a deliberate removal needs its line.

Usage: test_undo_check.py UNDO_CHECK_PY
"""

import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

SCRIPT = Path(sys.argv[1]).resolve()

ENV = dict(os.environ,
           GIT_AUTHOR_NAME="t", GIT_AUTHOR_EMAIL="t@example.invalid",
           GIT_COMMITTER_NAME="t", GIT_COMMITTER_EMAIL="t@example.invalid",
           GIT_CONFIG_GLOBAL=os.devnull, GIT_CONFIG_SYSTEM=os.devnull)


class Repo:
    def __init__(self, path):
        self.path = Path(path)
        self.git("init", "-q", "-b", "main")

    def git(self, *args):
        done = subprocess.run(["git", "-C", str(self.path), *args], env=ENV,
                              capture_output=True, text=True)
        if done.returncode != 0:
            raise AssertionError(f"git {args}: {done.stderr}")
        return done.stdout.strip()

    def commit(self, message, files=None, delete=()):
        for name, text in (files or {}).items():
            target = self.path / name
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_text(text)
        for name in delete:
            (self.path / name).unlink()
        self.git("add", "-A")
        self.git("commit", "-q", "--allow-empty", "-m", message)
        return self.git("rev-parse", "HEAD")

    def check(self, *args):
        done = subprocess.run([sys.executable, str(SCRIPT), "--base", "main", *args],
                              cwd=self.path, env=ENV, capture_output=True, text=True)
        return done.returncode, done.stdout + done.stderr


def lines(prefix, count):
    return "".join(f"{prefix} line {i}\n" for i in range(count))


class UndoCheck(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.repo = Repo(self.tmp.name)
        r = self.repo
        r.commit("first", {"shared.txt": lines("shared", 30), "kept.txt": lines("kept", 5),
                           "topic.c": lines("topic", 10)})
        self.old_main = r.commit("second", {"other.txt": "other\n"})
        # The branch starts here, on what main was.
        r.git("checkout", "-q", "-b", "topic")
        shared = (r.path / "shared.txt").read_text()
        self.own = {"topic.c": lines("topic", 10) + "my change\n",
                    "shared.txt": shared.replace("shared line 3\n", "shared line 3, mine\n"),
                    "new_fixture.iron": "func main() {}\n"}
        self.topic = r.commit("my change", self.own)
        # Meanwhile main merges another pull request.
        r.git("checkout", "-q", "main")
        self.merged = r.commit("the other pull request (#2)", {
            "quick/list.txt": lines("test", 20),
            "kept.txt": lines("kept", 5) + "a line of #2\n",
            "shared.txt": shared + lines("added by #2", 4)})

    def tearDown(self):
        self.tmp.cleanup()

    def transplant(self, message="my change"):
        """The accident: the branch's tree, as it is, with main as parent."""
        r = self.repo
        r.git("checkout", "-q", "topic")
        r.git("reset", "-q", "--soft", "main")
        r.git("commit", "-q", "-m", message)

    def test_a_tree_of_an_older_main_on_top_of_the_new_one_is_refused(self):
        self.transplant()
        rc, out = self.repo.check()
        self.assertEqual(rc, 1, out)
        self.assertIn("the other pull request (#2)", out)
        self.assertIn("quick/list.txt: deletes the file it added", out)
        self.assertIn("kept.txt: puts the file back to what it was before it", out)
        self.assertIn("shared.txt: removes all 4 lines it added", out)
        self.assertIn("deleted quick/list.txt", out)
        # What the branch changed on purpose is not reported.
        self.assertNotIn("topic.c:", out)
        self.assertNotIn("new_fixture.iron:", out)

    def test_the_same_change_rebased_is_let_through(self):
        r = self.repo
        r.git("checkout", "-q", "topic")
        r.git("rebase", "-q", "main")
        rc, out = r.check()
        self.assertEqual(rc, 0, out)
        self.assertIn("changes 3 files", out)
        self.assertIn("deletes none", out)

    def test_a_branch_that_is_behind_takes_nothing_back(self):
        # Not rebased: merging it keeps what main merged since.
        self.repo.git("checkout", "-q", "topic")
        rc, out = self.repo.check()
        self.assertEqual(rc, 0, out)

    def test_main_merged_into_the_branch_is_let_through(self):
        r = self.repo
        r.git("checkout", "-q", "topic")
        r.git("merge", "-q", "--no-edit", "main")
        rc, out = r.check()
        self.assertEqual(rc, 0, out)

    def test_main_merged_with_the_branch_side_only_is_refused(self):
        r = self.repo
        r.git("checkout", "-q", "topic")
        r.git("merge", "-q", "--no-edit", "-s", "ours", "main")
        rc, out = r.check()
        self.assertEqual(rc, 1, out)
        self.assertIn("quick/list.txt: deletes the file it added", out)

    def test_a_follow_up_that_edits_part_of_a_recent_change_is_let_through(self):
        r = self.repo
        r.git("checkout", "-q", "-b", "follow", "main")
        text = (r.path / "shared.txt").read_text()
        r.commit("follow up", {
            "shared.txt": text.replace("added by #2 line 1\n", "added by #2 line 1, better\n"),
            "quick/list.txt": lines("test", 20) + "one more\n"})
        rc, out = r.check()
        self.assertEqual(rc, 0, out)

    def fix_in_a_file_the_branch_grows(self, keep):
        """Main merges a fix of four lines to `asked`, and the branch, which
        has it, adds functions above `asked` and rewrites the one below. The
        new code has the lines that `tail` had. With `keep` false the branch
        drops the fix."""
        r = self.repo
        tail = "    if (!node) return false;\n    }\n    return true;\n}\n" * 3
        fix = lines("the fix of #4338", 4)
        r.git("checkout", "-q", "main")
        r.commit("the code", {"threads.c": "bool asked(void) {\n" + tail})
        r.commit("the fix (#4338)", {"threads.c": "bool asked(void) {\n" + fix + tail})
        r.git("checkout", "-q", "-b", "grows", "main")
        r.commit("more functions", {
            "threads.c": "bool added(void) {\n" + tail + "bool asked(void) {\n"
                         + (fix if keep else "") + lines("rewritten", 3)})
        # The case is worth something only while git's default diff shows
        # the lines of the fix as removed.
        shown = r.git("diff", "--diff-algorithm=myers", "-U0", "main", "grows")
        self.assertIn("-the fix of #4338 line 0", shown)
        return r.check()

    def test_lines_that_only_moved_down_are_not_taken_back(self):
        # (#4388: `iron_borrow_takes_held`, 1,310 lines further down.)
        rc, out = self.fix_in_a_file_the_branch_grows(keep=True)
        self.assertEqual(rc, 0, out)

    def test_lines_that_are_gone_from_a_file_that_grew_are_taken_back(self):
        rc, out = self.fix_in_a_file_the_branch_grows(keep=False)
        self.assertEqual(rc, 1, out)
        self.assertIn("the fix (#4338)", out)
        self.assertIn("threads.c: removes all 4 lines it added", out)

    def test_a_removal_on_purpose_needs_its_line(self):
        r = self.repo
        r.git("checkout", "-q", "-b", "cleanup", "main")
        r.commit("remove the list", delete=["quick/list.txt"])
        rc, out = r.check()
        self.assertEqual(rc, 1, out)
        self.assertIn("quick/list.txt: deletes the file it added", out)
        r.git("commit", "-q", "--amend", "-m", "remove the list\n\nUndoes: quick/list.txt")
        rc, out = r.check()
        self.assertEqual(rc, 0, out)
        self.assertIn("deleted quick/list.txt", out)

    def test_the_line_covers_the_paths_it_names_and_no_others(self):
        self.transplant("my change\n\nUndoes: quick/*")
        rc, out = self.repo.check()
        self.assertEqual(rc, 1, out)
        self.assertNotIn("quick/list.txt: deletes", out)
        self.assertIn("kept.txt: puts the file back", out)
        rc, out = self.repo.check("--allow", "kept.txt", "--allow", "shared.txt")
        self.assertEqual(rc, 0, out)

    def test_a_commit_older_than_the_window_is_not_looked_at(self):
        r = self.repo
        for i in range(3):
            r.commit(f"later {i}", {f"later{i}.txt": "x\n"})
        r.git("checkout", "-q", "-b", "cleanup", "main")
        r.commit("remove the list", delete=["quick/list.txt"])
        self.assertEqual(r.check("--window", "3")[0], 0)
        self.assertEqual(r.check("--window", "4")[0], 1)

    def test_a_branch_with_no_change_passes(self):
        self.repo.git("checkout", "-q", "-b", "empty", "main")
        rc, out = self.repo.check()
        self.assertEqual(rc, 0, out)

    def test_a_base_that_is_not_there_is_an_error_not_a_pass(self):
        rc, out = self.repo.check("--base", "origin/nowhere")
        self.assertEqual(rc, 2, out)


if __name__ == "__main__":
    unittest.main(argv=sys.argv[:1])
