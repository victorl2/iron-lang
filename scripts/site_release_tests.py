#!/usr/bin/env python3
"""Regression tests for the released view of the documentation and the checks
that tie the site to the latest release; run with python3 scripts/test_branding.py
(which loads these) or python3 scripts/site_release_tests.py."""

import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from check_site_release import (highlighter_keywords, keyword_errors, lexer_keywords, manual_keywords,
                                output_errors, shown_outputs, without_addresses)
from check_branding import EXAMPLES
from check_site_release import example_errors, raylib_reference_errors, reachable_tag
from released_docs import REPO, at_release, marked_passages, problems, released_sample, released_view, site_sources

SOURCE = """# Title

A list of `n` copies<!-- unreleased -->; a negative `n` panics<!-- /unreleased -->.
<!-- released: The old sentence. -->

<!-- unreleased -->
A rule the release does not have.

```iron
val x = 1
```
<!-- /unreleased -->

| code | meaning |
|---|---|
| E1 | one |
| <!-- unreleased -->E2 | two<!-- /unreleased --> |
| E3 | <!-- released: old three --><!-- unreleased -->new three<!-- /unreleased --> |

```iron
val kept = 2
```
"""


class ReleasedViewTests(unittest.TestCase):
    def test_unreleased_passages_are_left_out(self):
        view = released_view(SOURCE)
        for gone in ("negative", "does not have", "val x = 1", "E2", "new three", "<!--"):
            self.assertNotIn(gone, view)
        for kept in ("A list of `n` copies.", "The old sentence.", "| E1 | one |", "| E3 | old three |", "val kept = 2"):
            self.assertIn(kept, view)

    def test_a_marked_table_row_leaves_no_empty_row(self):
        rows = [line for line in released_view(SOURCE).split("\n") if line.startswith("|")]
        self.assertEqual(rows, ["| code | meaning |", "|---|---|", "| E1 | one |", "| E3 | old three |"])

    def test_keep_lines_keeps_every_line_number(self):
        view = released_view(SOURCE, keep_lines=True).split("\n")
        source = SOURCE.split("\n")
        self.assertEqual(len(view), len(source))
        self.assertEqual(view[source.index("val kept = 2")], "val kept = 2")
        self.assertEqual(view[source.index("val x = 1")], "")

    def test_a_marked_sentence_on_its_own_lines_leaves_a_clean_paragraph(self):
        # The shapes #2048 needed: a sentence marked from the start of a line
        # between unmarked lines, and the released words kept before the stop.
        source = ("explicitly first (section 6.8).\n"
                  "<!-- unreleased -->A binding can be moved instead\n"
                  "(6.8.1).<!-- /unreleased -->\n"
                  "To share an object, construct it.\n\n"
                  "  Write `x.copy()`<!-- released: ; there is no `take()` -->.\n"
                  "  <!-- unreleased -->`x.take()` moves it (6.8.1).<!-- /unreleased -->\n"
                  "  A fresh value moves.\n")
        view = released_view(source)
        self.assertEqual(view, "explicitly first (section 6.8).\n"
                               "To share an object, construct it.\n\n"
                               "  Write `x.copy()`; there is no `take()`.\n"
                               "  A fresh value moves.\n")
        self.assertEqual(problems(source), [])

    def test_a_document_without_markers_is_unchanged(self):
        plain = "# T\n\ntext <!-- doctest-skip: reason -->\n```iron\nval a = 1\n```\n"
        self.assertEqual(released_view(plain), plain)
        self.assertEqual(at_release(plain), plain)
        self.assertEqual(marked_passages(plain), [])

    def test_at_release_everything_is_released(self):
        cut = at_release(SOURCE)
        self.assertNotIn("unreleased", cut)
        self.assertNotIn("released:", cut)
        self.assertNotIn("old", cut)
        for kept in ("copies; a negative `n` panics.", "A rule the release does not have.", "val x = 1",
                     "| E2 | two |", "| E3 | new three |"):
            self.assertIn(kept, cut)
        self.assertEqual(released_view(cut), cut)

    def test_marked_passages_are_listed(self):
        kinds = [kind for _, kind, _ in marked_passages(SOURCE)]
        self.assertEqual(kinds.count("unreleased"), 4)
        self.assertEqual(kinds.count("released"), 2)

    def test_malformed_markers_are_errors(self):
        for bad in ("<!-- unreleased -->\ntext\n",                      # never closed
                    "text\n<!-- /unreleased -->\n",                     # closed without being opened
                    "<!-- unreleased -->a<!-- unreleased -->b<!-- /unreleased -->\n",  # nested
                    "<!--unreleased-->\ntext\n<!--/unreleased-->\n",    # not the marker: would be published
                    "<!-- Unreleased -->\ntext\n<!-- /unreleased -->\n",
                    "```iron\n<!-- unreleased -->\n```\n",              # inside code
                    "<!-- released: old\n```iron\nval a = 1\n```\n-->\n"):
            self.assertTrue(problems(bad), bad)
            with self.assertRaises(ValueError):
                released_view(bad)


class SiteReleaseTests(unittest.TestCase):
    def test_highlighter_and_manual_know_the_lexers_keywords(self):
        self.assertEqual(keyword_errors(manual_keywords(), lexer_keywords(), highlighter_keywords()), [])
        lexer = lexer_keywords()
        for word in ("shared", "weak", "threadsafe", "readonly", "nocopy", "break", "continue"):
            self.assertIn(word, lexer)
        self.assertNotIn("rc", lexer)

    def test_a_keyword_the_highlighter_lacks_or_keeps_is_reported(self):
        lexer = {"val", "var", "shared"}
        errors = keyword_errors(lexer, lexer, {"val", "var", "rc"})
        self.assertEqual(len(errors), 1)
        self.assertIn("missing shared", errors[0])
        self.assertIn("not keywords: rc", errors[0])

    def test_landing_page_outputs_are_the_checked_outputs(self):
        shown = shown_outputs()
        self.assertEqual(set(shown), set(EXAMPLES) - {"native_summary", "native_subset_sum"})
        self.assertEqual(output_errors(shown), [])
        self.assertTrue(output_errors({"native_memory": "something else\n"}))
        self.assertTrue(output_errors({"not_an_example": "x\n"}))

    def test_addresses_are_not_compared(self):
        one = "3fef:  lea    r13,[rip+0x303ea]        # 343e0 <Iron_g_SUMS__items>\n3ff6:  inc    rbx"
        two = "4aef:  lea    r13,[rip+0x3046a]        # 34460 <Iron_g_SUMS__items>\n4af6:  inc    rbx"
        self.assertEqual(without_addresses(one), without_addresses(two))
        self.assertNotEqual(without_addresses(one), without_addresses(two.replace("inc", "dec")))

    def test_every_page_of_the_site_is_a_checked_source(self):
        # A page added to the site's table and not to the checks would be
        # published without the released compiler ever seeing its samples.
        table = (REPO / "docs" / "site" / "src" / "site.ts").read_text(encoding="utf-8")
        pages = set(re.findall(r"source: '([^']+\.md)'", table))
        self.assertGreaterEqual(len(pages), 11)
        checked = {str(path.relative_to(REPO / "docs")) for path in site_sources()}
        self.assertLessEqual(pages, checked)
        self.assertIn("llms/iron.md", checked)
        reference = {f"site/content/raylib-reference/{path.name}"
                     for path in (REPO / "docs" / "site" / "content" / "raylib-reference").glob("*.md")}
        self.assertLessEqual(reference, checked)


@unittest.skipIf(reachable_tag() is None, "no release tag in this checkout")
class RaylibReferenceTests(unittest.TestCase):
    def check(self, reference: Path) -> str:
        result = subprocess.run([sys.executable, str(REPO / "scripts" / "check_raylib_reference.py"),
                                 "--reference", str(reference)], capture_output=True, text=True)
        return "\n".join(line for line in result.stdout.split("\n")
                         if line.startswith("== ") and not line.endswith(": 0")) + f"\nexit {result.returncode}"

    def test_the_reference_is_the_released_binding(self):
        self.assertEqual(raylib_reference_errors(), [])

    def test_a_name_the_release_does_not_have_and_a_moved_link_are_reported(self):
        with tempfile.TemporaryDirectory() as scratch:
            reference = Path(scratch) / "raylib-reference"
            shutil.copytree(REPO / "docs" / "site" / "content" / "raylib-reference", reference)
            page = reference / "file.md"
            text = page.read_text(encoding="utf-8")
            self.assertIn("Files.compute_sha1(", text)
            page.write_text(text.replace("compute_sha1", "compute_sha9"), encoding="utf-8")
            report = self.check(reference)
            self.assertIn("1a. named by a heading, not in the released binding: 1", report)
            self.assertIn("2a. released public methods no entry names: 1", report)
            self.assertIn("exit 1", report)

            link = re.search(r"raylib\.iron#L(\d+)\)", text)
            page.write_text(text.replace(link.group(0), f"raylib.iron#L{int(link.group(1)) + 3})", 1),
                            encoding="utf-8")
            report = self.check(reference)
            self.assertIn("3a. Iron source links that are not the entry's declaration in the release: 1", report)
            self.assertIn("exit 1", report)


SAMPLE = REPO / "docs" / "site" / "content" / "samples" / "http_service.iron"


@unittest.skipIf(reachable_tag() is None, "no release tag in this checkout")
class ReleasedSampleTests(unittest.TestCase):
    """A site sample is published and checked as the release tag has it (#2048)."""

    def at_tag(self, path: Path) -> str:
        return subprocess.run(["git", "show", f"{reachable_tag()}:{path.relative_to(REPO).as_posix()}"],
                              cwd=REPO, capture_output=True, text=True, check=True).stdout

    def test_a_sample_is_the_tags_text(self):
        self.assertEqual(released_sample(SAMPLE), self.at_tag(SAMPLE))

    def test_view_of_a_sample_is_the_tags_text(self):
        shown = subprocess.run([sys.executable, str(REPO / "scripts" / "released_docs.py"), "view", str(SAMPLE)],
                               capture_output=True, text=True, check=True).stdout
        self.assertEqual(shown, self.at_tag(SAMPLE))

    def test_a_sample_the_tag_lacks_is_the_working_tree_text(self):
        with tempfile.NamedTemporaryFile("w", suffix=".iron", dir=SAMPLE.parent, delete=False) as new:
            new.write("func main() {\n    println(\"new\")\n}\n")
        path = Path(new.name)
        try:
            self.assertEqual(released_sample(path), path.read_text(encoding="utf-8"))
        finally:
            path.unlink()

    def test_the_released_pass_builds_the_tags_sample(self):
        with tempfile.TemporaryDirectory() as scratch:
            work = Path(scratch)
            log = work / "built"
            compiler = work / "iron"
            # A stand-in compiler: it records the text of every file it is asked to build.
            compiler.write_text(f"#!/bin/sh\n[ \"$1\" = build ] && cat \"$2\" >> '{log}' && echo '@@' >> '{log}'\nexit 0\n")
            compiler.chmod(0o755)
            example_errors(compiler, work)
            built = log.read_text(encoding="utf-8").split("@@\n")
            self.assertIn(self.at_tag(SAMPLE), built)


if __name__ == "__main__":
    unittest.main()
