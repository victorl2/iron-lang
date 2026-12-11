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

    def test_incomplete_draft_cannot_be_published(self):
        self.c.items.clear()
        self.c.add(2, self.c.pending, True, None)
        self.assertIsNone(self.c.recover())
        self.assertEqual(self.c.items, {})


if __name__ == "__main__":
    unittest.main()
