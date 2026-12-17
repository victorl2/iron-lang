"""Exercise promotion against persisted release state, including interrupted writes."""
import copy
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import publish_development as publisher


class MemoryChannel(publisher.Channel):
    def __init__(self):
        super().__init__("owner/repo", "dev-test")
        self.items = {}
        self.ref = None
        self.interrupt = None
        self.history = []       # the commits of main, oldest first
        self.restarted = []     # the runs whose failed jobs were started again

    def checkpoint(self, step):
        if self.interrupt == step:
            self.interrupt = None
            raise InterruptedError(step)

    def releases(self):
        return copy.deepcopy(list(self.items.values()))

    def add(self, rid, tag, draft, manifest):
        self.items[rid] = dict(id=rid, tag_name=tag, draft=draft, prerelease=True, data=manifest)
        return copy.deepcopy(self.items[rid])

    def api(self, path, *args):
        if path.startswith("compare/"):
            base, head = path.removeprefix("compare/").split("...")
            head = self.history[-1] if head == "main" else head
            if base not in self.history or head not in self.history:
                return {"status": "diverged"}
            distance = self.history.index(head) - self.history.index(base)
            return {"status": "identical" if not distance else "ahead" if distance > 0 else "behind"}
        if path == "git/ref/heads/main":
            return {"object": {"sha": self.history[-1]}}
        if path.endswith("/rerun-failed-jobs"):
            assert args == ("-X", "POST")
            self.restarted.append(int(path.split("/")[2]))
            return None
        if path == "releases":
            assert "draft=true" in args and "make_latest=false" in args and "prerelease=true" in args
            return self.add(2, self.pending, True, None)
        return copy.deepcopy(self.items[int(path.split("/")[1])])

    def find_ref(self, name):
        return self.ref

    def point(self, sha):
        self.ref = sha
        self.checkpoint("tag")

    def move(self, release, tag, draft):
        self.items[release["id"]].update(tag_name=tag, draft=draft)
        self.checkpoint("park" if draft else "publish")
        return copy.deepcopy(self.items[release["id"]])

    def remove(self, release):
        del self.items[release["id"]]
        self.checkpoint("delete")

    def clean_refs(self):
        pass

    def manifest(self, release):
        return release["data"]


class DevelopmentPublicationTest(unittest.TestCase):
    def setUp(self):
        self.c = MemoryChannel()
        self.old = {"commit": "a" * 40}
        self.new = {"commit": "b" * 40}
        self.out = Path(self.enterContext(tempfile.TemporaryDirectory()))
        (self.out / "manifest.json").write_text(json.dumps(self.new))
        self.c.add(1, self.c.name, False, self.old)
        self.c.ref = self.old["commit"]

    def upload(self, release, out):
        self.c.checkpoint("upload")
        self.c.items[release["id"]]["data"] = self.new

    def assert_public(self, expected):
        self.assertEqual(len(self.c.items), 1)
        release, = self.c.releases()
        self.assertEqual((release["tag_name"], release["draft"], self.c.ref, release["data"]),
                         (self.c.name, False, expected["commit"], expected))

    def test_good_and_interrupted_handoffs(self):
        for step, expected in [(None, self.new), ("upload", self.old), ("park", self.old),
                               ("tag", self.new), ("publish", self.new), ("delete", self.new)]:
            with self.subTest(step=step):
                self.c.items.clear()
                self.c.add(1, self.c.name, False, self.old)
                self.c.ref = self.old["commit"]
                # Arm immediately after recovery and immediately before upload.
                def upload(release, out):
                    self.c.interrupt = step
                    self.upload(release, out)
                with patch.object(publisher, "upload", upload):
                    if step:
                        with self.assertRaises(InterruptedError):
                            self.c.promote(self.out, "1.0.0", self.new["commit"], "2026-12-11")
                    else:
                        self.c.promote(self.out, "1.0.0", self.new["commit"], "2026-12-11")
                self.assert_public(expected)
                self.c.recover()
                self.assert_public(expected)

    def test_recover_after_runner_loss(self):
        for tag, draft, data, expected in [
                (self.c.name, False, self.old, self.old),
                (self.c.name, False, None, self.new),
                (self.c.backup, True, self.old, self.old),
                (self.c.pending, True, self.new, self.new)]:
            with self.subTest(tag=tag, data=data):
                self.c.items.clear()
                self.c.ref = None
                self.c.add(1, tag, draft, data)
                if tag != self.c.pending:
                    self.c.add(2, self.c.pending, True, self.new)
                self.c.recover()
                self.assert_public(expected)

    def test_replacement_cleans_a_damaged_public_release_and_rollback(self):
        self.c.add(1, self.c.name, False, None)
        self.c.add(3, self.c.backup, False, None)
        with patch.object(publisher, "upload", self.upload):
            self.c.promote(self.out, "1.0.0", self.new["commit"], "2026-12-11")
        self.assert_public(self.new)

    def promote_on_dev(self, commit, history, published="a" * 40):
        """Promote a build of `commit` on the dev channel, whose public build
        is of `published`, with main holding `history`."""
        self.c.name = "dev"
        self.c.items.clear()
        self.c.add(1, self.c.name, False, {"commit": published} if published else None)
        self.c.ref = published
        self.c.history = history
        build = {"commit": commit}
        (self.out / "manifest.json").write_text(json.dumps(build))

        def upload(release, out):
            self.c.items[release["id"]]["data"] = build
        with patch.object(publisher, "upload", upload):
            self.c.promote(self.out, "1.0.0", commit, "2026-12-17")

    def test_dev_moves_forward_when_main_has_moved_on(self):
        a, b, c = "a" * 40, "b" * 40, "c" * 40
        for history in ([a, b], [a, b, c], [a, "d" * 40, b, c]):
            with self.subTest(history=history):
                self.promote_on_dev(b, history)
                self.assert_public({"commit": b})
        # The same commit again (a run started again after it published).
        self.promote_on_dev(a, [a, b])
        self.assert_public({"commit": a})
        # Nothing complete is public: any commit of main is newer than that.
        self.promote_on_dev(b, [a, b, c], published=None)
        self.assert_public({"commit": b})
        # The public build is of a commit main no longer contains.
        self.promote_on_dev(b, [b, c], published=a)
        self.assert_public({"commit": b})

    def test_dev_never_goes_back_and_never_leaves_main(self):
        a, b, c = "a" * 40, "b" * 40, "c" * 40
        for commit, history, published, message in [
                (a, [a, b, c], b, "is older than"),           # a run of an older commit
                (b, [a, c], a, "is not a commit of main")]:   # main was rewritten, or a branch
            with self.subTest(commit=commit, history=history):
                with self.assertRaisesRegex(RuntimeError, message):
                    self.promote_on_dev(commit, history, published)
                self.assert_public({"commit": published})

    def test_main_rewritten_during_the_upload_is_refused(self):
        a, b = "a" * 40, "b" * 40
        self.c.name = "dev"
        self.c.items.clear()
        self.c.add(1, self.c.name, False, {"commit": a})
        self.c.ref = a
        self.c.history = [a, b]
        (self.out / "manifest.json").write_text(json.dumps({"commit": b}))

        def upload(release, out):
            self.c.items[release["id"]]["data"] = {"commit": b}
            self.c.history = [a, "e" * 40]
        with patch.object(publisher, "upload", upload):
            with self.assertRaisesRegex(RuntimeError, "is not a commit of main"):
                self.c.promote(self.out, "1.0.0", b, "2026-12-17")
        self.assert_public({"commit": a})

    def test_only_the_build_of_the_newest_commit_is_started_again(self):
        a, b = "a" * 40, "b" * 40
        self.c.history = [a, b]
        self.assertTrue(self.c.retry(7, 1, b))
        self.assertTrue(self.c.retry(7, 2, b))
        self.assertFalse(self.c.retry(7, 3, b))     # three attempts in all
        self.assertFalse(self.c.retry(6, 1, a))     # the build of b replaces it
        self.assertEqual(self.c.restarted, [7, 7])

    def test_incomplete_draft_cannot_be_published(self):
        self.c.items.clear()
        self.c.add(2, self.c.pending, True, None)
        self.assertIsNone(self.c.recover())
        self.assertEqual(self.c.items, {})


if __name__ == "__main__":
    unittest.main()
