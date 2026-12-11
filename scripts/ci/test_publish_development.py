import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch

import publish_development as publisher


class DevelopmentPublicationTest(unittest.TestCase):
    def setUp(self):
        directory = self.enterContext(tempfile.TemporaryDirectory())
        self.enterContext(patch.object(publisher, "stage", return_value=Path(directory)))
        self.gh = self.enterContext(patch.object(publisher, "gh"))
        self.enterContext(patch.dict(os.environ, {
            "CHANNEL": "dev-test", "GITHUB_REPOSITORY": "owner/iron", "GITHUB_SHA": "a" * 40,
            "ARTIFACT_TAG": "v6.0.0-alpha.dev.1+gaaaaaaaa", "SOURCE_DATE_EPOCH": "0",
        }))

    def test_existing_public_build_survives(self):
        self.gh.return_value = json.dumps({"id": 10, "draft": False})
        with self.assertRaisesRegex(SystemExit, "Existing published release retained"):
            publisher.main()
        self.gh.assert_called_once_with("api", "repos/owner/iron/releases/tags/dev-test")

    def test_draft_and_promotion_preserve_prerelease_status(self):
        missing = subprocess.CalledProcessError(1, "gh", output="HTTP 404")
        self.gh.side_effect = [
            missing, missing, json.dumps({"id": 11}), "",
        ]
        publisher.main()
        creation = self.gh.call_args_list[2].args
        self.assertIn("draft=true", creation)
        self.assertIn("prerelease=true", creation)
        self.assertIn("make_latest=false", creation)
        self.assertIn("target_commitish=" + "a" * 40, creation)
        self.assertIn("body=Iron 6.0.0-alpha.dev.1+gaaaaaaaa was built from "
                      + "a" * 40 + " on 1970-01-01 (UTC).", creation)
        self.gh.assert_called_with("api", "repos/owner/iron/releases/11", "-X", "PATCH",
                                   "-F", "draft=false", "-F", "prerelease=true",
                                   "-f", "make_latest=false")


if __name__ == "__main__":
    unittest.main()
