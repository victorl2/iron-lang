#!/usr/bin/env python3
"""Regression tests for the released view of the documentation and the checks
that tie the site to the latest release; run with python3 scripts/test_branding.py
(which loads these) or python3 scripts/site_release_tests.py."""

import unittest

from check_site_release import (highlighter_keywords, keyword_errors, lexer_keywords, manual_keywords,
                                output_errors, shown_outputs, without_addresses)
from check_branding import EXAMPLES
from released_docs import at_release, marked_passages, problems, released_view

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


if __name__ == "__main__":
    unittest.main()
