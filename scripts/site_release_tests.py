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

from check_site_release import (at_tag, code_errors, highlighter_keywords, keyword_errors, lexer_keywords,
                                manual_keywords, output_errors, released_manual_keywords, shown_outputs,
                                without_addresses)
from check_branding import EXAMPLES
from check_site_release import example_errors, raylib_reference_errors, reachable_tag
import build_llms
import released_docs
sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "docs" / "site" / "scripts"))
import hero_excerpts  # noqa: E402
from released_docs import (REPO, at_release, lock_errors, lock_text, marked_passages, problems, released_sample,
                           released_view, site_sources)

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


    def test_a_passage_closed_on_a_later_line_leaves_one_line(self):
        # The fragments #1935 found on the site: "panics" and ". Map keys" on
        # lines of their own, rendered "panics . Map keys", and a list item
        # whose text moved to a paragraph after an empty bullet.
        source = ("the key is absent<!-- unreleased --> and `find`\n"
                  "gives null<!-- /unreleased -->. Map keys are\n"
                  "- <!-- unreleased -->Handle the `Err`\n"
                  "  of every call.<!-- /unreleased --><!-- released: Check the error. -->\n"
                  "- Close every connection.\n")
        self.assertEqual(released_view(source), "the key is absent. Map keys are\n"
                                                "- Check the error.\n"
                                                "- Close every connection.\n")
        kept = released_view(source, keep_lines=True).split("\n")
        self.assertEqual(len(kept), len(source.split("\n")))
        self.assertEqual(kept[0], "the key is absent. Map keys are")
        # A passage opened at the start of a line is left as it was.
        self.assertEqual(released_view("one.\n<!-- unreleased -->two\nthree.<!-- /unreleased -->\nfour.\n"),
                         "one.\nfour.\n")

    def test_a_released_alternative_may_hold_a_code_block(self):
        # The keyword list of manual section 1.3 is a code block: main's is
        # marked whole and the release's is kept in the comment.
        source = ("Keywords:\n\n<!-- unreleased -->\n```text\nval   try\n```\n<!-- /unreleased -->\n"
                  "<!-- released:\n```text\nval\n```\n-->\n\nNext.\n")
        self.assertEqual(problems(source), [])
        self.assertEqual(released_view(source), "Keywords:\n\n```text\nval\n```\n\nNext.\n")
        self.assertEqual(len(released_view(source, keep_lines=True).split("\n")), len(source.split("\n")))
        self.assertEqual(at_release(source), "Keywords:\n\n```text\nval   try\n```\n\nNext.\n")
        self.assertEqual([kind for _, kind, _ in marked_passages(source)], ["unreleased", "released"])
        # Text after the comment on its last line is ordinary text.
        after = "<!-- released: old\nwords --><!-- unreleased -->new<!-- /unreleased -->\n"
        self.assertEqual(problems(after), [])
        self.assertEqual(released_view(after), "old\nwords\n")
        self.assertTrue(problems("<!-- released: old <!-- unreleased -->\n-->\n"))


class ReleasedTextLockTests(unittest.TestCase):
    """docs/site/released-text.lock: a change to what the site publishes shows."""

    def setUp(self):
        self.repo = Path(tempfile.mkdtemp(prefix="iron-lock-test-"))
        self.addCleanup(shutil.rmtree, self.repo)
        self.page = self.repo / "docs" / "page.md"
        self.page.parent.mkdir(parents=True)
        self.page.write_text("# Page\n\nThe release does this.\n", encoding="utf-8")
        self.lock = lock_text([self.page], self.repo)

    def errors(self):
        return lock_errors(self.lock, [self.page], self.repo, tag="v1.0.0")

    def test_the_lock_of_the_repository_is_current(self):
        recorded = released_docs.LOCK.read_text(encoding="utf-8")
        self.assertEqual(lock_errors(recorded), [])
        self.assertEqual(len(recorded.strip().split("\n")), len(site_sources()))

    def test_an_unmarked_paragraph_fails_and_a_marked_one_does_not(self):
        self.assertEqual(self.errors(), [])
        text = self.page.read_text(encoding="utf-8")
        self.page.write_text(text + "\n<!-- unreleased -->\nA rule of main.\n<!-- /unreleased -->\n", encoding="utf-8")
        self.assertEqual(self.errors(), [])
        self.page.write_text(text + "\nA rule of main.\n", encoding="utf-8")
        errors = self.errors()
        self.assertEqual(len(errors), 1)
        self.assertIn("the text the site publishes for docs/page.md changed", errors[0])
        self.assertIn("mark it unreleased", errors[0])
        self.assertIn("v1.0.0", errors[0])
        # Recording it (a correction checked against the release) passes.
        self.lock = lock_text([self.page], self.repo)
        self.assertEqual(self.errors(), [])

    def test_a_released_alternative_changes_the_lock(self):
        self.page.write_text("# Page\n\n<!-- released: The release does that. -->\n", encoding="utf-8")
        self.assertEqual(len(self.errors()), 1)

    def test_a_file_missing_from_the_lock_fails(self):
        self.assertEqual(len(lock_errors("", [self.page], self.repo)), 1)


@unittest.skipIf(reachable_tag() is None, "no release tag in this checkout")
class ReleasedCodesAndKeywordsTests(unittest.TestCase):
    """What the site publishes is held to the release tag, not to main."""

    def test_the_site_cites_only_codes_of_the_tag(self):
        tag = reachable_tag()
        self.assertEqual(code_errors(tag, at_tag(tag, "src/diagnostics/diagnostics.h")), [])

    def test_a_code_the_tag_lacks_fails(self):
        tag = reachable_tag()
        header = at_tag(tag, "src/diagnostics/diagnostics.h")
        # E0243 is cited by the released manual (section 5.3).
        without = re.sub(r"^#define\s+IRON_ERR\w*\s+243\b.*$", "", header, flags=re.MULTILINE)
        errors = code_errors(tag, without)
        self.assertTrue(errors)
        self.assertTrue(all("E0243" in error for error in errors), errors)

    def test_the_released_keyword_list_is_the_tags(self):
        tag = reachable_tag()
        tagged = lexer_keywords(at_tag(tag, "src/lexer/lexer.c"))
        self.assertEqual(released_manual_keywords(), tagged)
        main = lexer_keywords()
        self.assertEqual(keyword_errors(manual_keywords(), main, highlighter_keywords(), None,
                                        (tag, released_manual_keywords(), tagged)), [])
        # A keyword of main published as a keyword of the release fails, as
        # does a highlighter that lacks a keyword of the tag.
        errors = keyword_errors(main, main, highlighter_keywords(), None, (tag, tagged | {"try"}, tagged - {"try"}))
        self.assertEqual(len(errors), 1)
        self.assertIn("not keywords in", errors[0])
        errors = keyword_errors(main, main, highlighter_keywords() - {"weak"}, None, (tag, tagged, tagged))
        self.assertEqual(len(errors), 1)
        self.assertIn("lacks keywords", errors[0])
        errors = keyword_errors(main, main, highlighter_keywords() | {"rc"}, None, (tag, tagged, tagged))
        self.assertIn("not keywords: rc", errors[0])


@unittest.skipIf(reachable_tag() is None, "no release tag in this checkout")
class LlmsModulesTests(unittest.TestCase):
    """The llms files publish the standard library of the release (#2116)."""

    def test_every_module_is_listed_and_one_the_tag_lacks_is_not_published(self):
        import build_llms
        self.assertEqual(build_llms.unlisted(), [])
        tag = reachable_tag()
        everything = (*build_llms.PRIMARY_MODULES, *build_llms.CORE_MODULES, *build_llms.OPTIONAL_MODULES)
        shown = build_llms.published(everything, tag)
        self.assertIn("http", shown)
        self.assertEqual(build_llms.published(everything, None), list(everything))
        lacking = [name for name in everything if at_tag(tag, f"src/stdlib/{name}.iron") is None]
        self.assertEqual(sorted(set(everything) - set(shown)), sorted(lacking))
        site = Path(tempfile.mkdtemp(prefix="iron-llms-test-"))
        self.addCleanup(shutil.rmtree, site)
        build_llms.build(site)
        listing = (site / "llms.txt").read_text(encoding="utf-8")
        full = (site / "llms-full.txt").read_text(encoding="utf-8")
        for name in lacking:
            self.assertFalse((site / "llms" / "stdlib" / f"{name}.md").exists(), name)
            self.assertNotIn(f"llms/stdlib/{name}.md", listing)
            self.assertNotIn(f"llms/stdlib/{name}.md", full)
        self.assertIn("llms/stdlib/http.md", listing)
        self.assertEqual((site / "llms" / "stdlib" / "http.md").read_text(encoding="utf-8"),
                         build_llms.stdlib_page("http", tag))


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
        checked = {path.relative_to(REPO / "docs").as_posix() for path in site_sources()}
        self.assertLessEqual(pages, checked)
        self.assertIn("llms/iron.md", checked)
        reference = {f"site/content/raylib-reference/{path.name}"
                     for path in (REPO / "docs" / "site" / "content" / "raylib-reference").glob("*.md")}
        self.assertLessEqual(reference, checked)


def objdump(lines: list[str]) -> str:
    """An objdump -d listing of the given 'address:  instruction' lines."""
    return "\n".join(["", "Disassembly of section .text:", ""] +
                      ["    " + line.replace("  ", "\t", 1) for line in lines]) + "\n"


HERO_KERNEL = objdump([
    "4380:  push   rbp", "4384:  vmovd  xmm0,edi", "4388:  vpbroadcastb ymm0,xmm0", "43a5:  popcnt rax,rax",
    "43aa:  ret"])
HERO_LOOP = [
    "3ff6:  xor    ebx,ebx",
    "3ff8:  jmp    4009 <Iron_main+0xe9>",
    "3ffa:  nop    WORD PTR [rax+rax*1+0x0]",
    "4000:  inc    rbx",
    "4003:  cmp    rbx,0x40",
    "4007:  je     402d <Iron_main+0x10d>",
    "4009:  movzx  ebp,BYTE PTR [rbx+r13*1]",
    "4013:  call   QWORD PTR [rsp+0x38]",
    "4019:  je     4000 <Iron_main+0xe0>",
    "4024:  call   QWORD PTR [rsp+0x30]",
    "402b:  jmp    4000 <Iron_main+0xe0>",
]
HERO_TABLE = "3fef:  lea    r13,[rip+0x303ea]        # 343e0 <Iron_g_SUMS__items>"
HERO_AFTER = ["402d:  call   c380 <Iron_println>", "4032:  ret"]


class HeroExcerptTests(unittest.TestCase):
    """The assembly excerpt is the table load and the fused loop, wherever the table is loaded (#2678)."""

    def test_table_loaded_just_before_the_loop(self):
        # The shape of v8.0.0-alpha: the excerpt is every line from the load to the loop's jmp.
        main = objdump(["3fe0:  push   r15", HERO_TABLE] + HERO_LOOP + HERO_AFTER)
        out, marks = hero_excerpts.asm_excerpt(main, HERO_KERNEL)
        self.assertEqual(out, ["iron__simd_Iron_count_exact_2:", "4384:  vmovd  xmm0,edi",
                               "4388:  vpbroadcastb ymm0,xmm0", "43a5:  popcnt rax,rax", "", "Iron_main:",
                               HERO_TABLE] + HERO_LOOP)
        self.assertEqual(marks["simd"], [2, 3, 4])
        self.assertEqual(marks["comptime"], [7, 12])
        self.assertEqual(marks["fused"], list(range(11, 19)))

    def test_table_loaded_long_before_the_loop(self):
        # The shape of v9.0.0-alpha: the table is loaded, pinned and copied 40
        # instructions before the loop; those lines are elided, not shown.
        between = ["3ff0:  mov    rdi,r15", "3ff3:  call   1bf20 <iron_list_iter_pin>",
                   "3ff8:  call   QWORD PTR [rax+0x8]", "3ffc:  call   15e90 <iron_mem_copy>",
                   "4001:  call   QWORD PTR [rax+0x10]", "4005:  jmp    4010 <Iron_main+0x50>",
                   "4010:  xor    r14d,r14d", "4013:  mov    r13,QWORD PTR [rsp+0x80]"]
        main = objdump(["3fe0:  push   r15", HERO_TABLE] + between + HERO_LOOP + HERO_AFTER)
        out, marks = hero_excerpts.asm_excerpt(main, HERO_KERNEL)
        self.assertEqual(out[6:], [HERO_TABLE, hero_excerpts.ELIDED] + HERO_LOOP)
        self.assertFalse([line for line in out if "iron_list_iter_pin" in line or "iron_mem_copy" in line])
        self.assertEqual(marks["comptime"], [7, 13])
        self.assertEqual(marks["fused"], list(range(12, 20)))
        self.assertEqual(out[marks["fused"][0] - 1], "4000:  inc    rbx")

    def test_the_committed_excerpt_is_short_enough_for_the_hero(self):
        shown = (REPO / "docs" / "site" / "content" / "hero" / "subset_sum.asm.txt").read_text(encoding="utf-8")
        self.assertLessEqual(len(shown.rstrip("\n").split("\n")), 34)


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

    def test_the_examples_page_shows_the_tags_text(self):
        # game.iron calls the raylib binding, whose calls changed after
        # v9.0.0-alpha: main's text does not build with that release (#2117).
        page = build_llms.examples_page()
        self.assertIn(self.at_tag(REPO / "docs" / "examples" / "game.iron").rstrip(), page)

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

    # The stand-in compiler is a shell script, which Windows cannot start as a program.
    @unittest.skipIf(sys.platform == "win32", "the stand-in compiler is a shell script")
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
