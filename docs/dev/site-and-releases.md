# The site describes the latest release

ironlang.dev is built from `main` on every push (`.github/workflows/pages.yml`)
and renders the Markdown of `docs/` directly. `main` runs ahead of the latest
release, so without care the site documents rules, codes and library calls
that nobody who installed Iron has. The rule: **the site says what the latest
release does.** `docs/` on main still describes main; what is not released
yet is marked, and the site leaves it out until the next release.

## What the site publishes

| Source | Published as |
|---|---|
| `docs/language_definition.md`, `guide.md`, `handling-failure.md`, `borrow-checking.md`, `networking.md`, `json.md`, `crypto.md`, `mysql.md`, `simd.md`, `ml.md`, `foreign-libraries.md`, `raylib.md` | one page each (`GUIDE_PAGES` in `docs/site/src/site.ts`) and a Markdown copy under `/llms/` |
| `docs/language_definition.md`, cut at its numbered headings by `scripts/split_manual.py` | `/llms/manual/<number>.md`, with the contents in `index.md` |
| `docs/site/content/raylib-reference/*.md` | `/raylib/reference/<name>.html` |
| `docs/llms/iron.md` | `/llms/iron.md` and `llms-full.txt` |
| `docs/guide/*.md`, the guide cards | `/llms/guide/<topic>.md`, listed in `llms.txt` with the lines of `docs/guide/index.md` |
| `docs/examples/*.iron`, `docs/site/content/hero/*` | the landing page |
| `docs/examples/*.iron` **as of the release tag** | `/llms/examples.md` |
| `docs/site/content/samples/*.iron` **as of the release tag** | the landing page |
| `src/stdlib/*.iron` **as of the release tag** | `/llms/stdlib/<module>.md` |
| `scripts/install.sh`, `scripts/install.ps1` | `/install.sh`, `/install.ps1` |
| `docs/site/src/pages/*.tsx` | the landing, install and LSP pages |

The version the landing page shows is the latest release tag
(`git describe --first-parent`), set by `pages.yml`.

## Writing about something that is not released

When a pull request changes what a page of the site says, because it adds a
rule, a diagnostic, a library call or changes behaviour, mark the new text:

```text
<!-- unreleased -->
A function with a `var` parameter has no function value (`E0395`).
<!-- /unreleased -->
```

The markers may sit on their own lines, around paragraphs and whole code
blocks, or inside a line around part of it. Where the new text replaces what
the release does, keep the released wording beside it, in a comment that
GitHub hides and the site shows:

```text
`fill(n, v)` builds a list of `n` copies of `v`<!-- unreleased -->; a negative `n` panics<!-- /unreleased -->.

<!-- unreleased -->The handle can be copied freely.<!-- /unreleased --><!-- released: The handle must not be copied. -->
```

A table row is marked from inside its cells; a line left with nothing but
bars and spaces is dropped:

```text
| <!-- unreleased -->E0395 | a function with a `var` parameter used as a value<!-- /unreleased --> |
```

A marker inside a code fence is an error: mark the whole block from outside.
The released text may hold a code block, as the keyword list of manual
section 1.3 does. An `iron` one is written <code>\`\`\`released iron</code>,
because the doc tests of main would compile it otherwise; the released view
shows it as an `iron` block, and the released compiler's doc tests build it:

````text
<!-- unreleased -->
```text
... try ...
```
<!-- /unreleased -->
<!-- released:
```text
... (the release's list) ...
```
-->
````

A passage that starts after text on one line and ends before text on a
later line leaves that text as one line in the released view, so
`panics<!-- unreleased -->` ... `<!-- /unreleased -->. Map keys` reads
"panics. Map keys" on the site.
A site sample (`docs/site/content/samples/*.iron`) and an example of
`/llms/examples.md` (`docs/examples/*.iron`) cannot carry markers, so
the site shows it as the latest release tag has it (`released_docs.py view`
of a `.iron` file; a sample the tag does not have is shown as main has it). A
change to a sample therefore reaches the site with the next release, and
nothing has to be done for it when the release is cut.
A correction of text that was simply wrong about the release is not marked:
it should reach the site at once.

`scripts/released_docs.py` is the one implementation of this: the site build
(`docs/site/vite.config.ts`), `scripts/build_llms.py` and the released doc
tests all call it.

```sh
python3 scripts/released_docs.py list            # every marked passage
python3 scripts/released_docs.py view FILE       # FILE as the site shows it
python3 scripts/released_docs.py check           # the markers are well formed
python3 scripts/released_docs.py lock            # the published text is the recorded one
python3 scripts/released_docs.py lock --update   # record it, after checking it against the release
```

## What checks it

Marking is done by hand, so the first check is one every pull request runs
(`quick`, three tests, a few seconds, no network and no site build):

- **`site_released_text`**: `docs/site/released-text.lock` holds the SHA-256
  of the released view of every source above (`released_docs.py lock`). A
  passage marked unreleased leaves the released view as it was (runs of
  empty lines count as one), so it does not touch the lock. Anything else
  that changes what the site publishes fails the test, which prints the
  change against the merge base with `origin/main` and says what to do: mark
  it unreleased if the release does not do it; if it is a correction that is
  true of the release, check it with the released compiler
  (`python3 scripts/check_site_release.py`) and record it with
  `python3 scripts/released_docs.py lock --update`. The lock's line then
  shows in the pull request's diff. The lock cannot tell a checked
  correction from an unchecked one; it makes a change to the published
  text visible instead of silent.
- **`site_release_static`** (`check_site_release.py --static
  --skip-without-tag`): the static checks below, which compare what the site
  publishes with the release tag; skipped (exit 77) in a checkout without
  tags.
- **`site_release_tests`** (`scripts/site_release_tests.py`): the tests of
  the released view and of these checks.

`scripts/check_site_release.py` is the check that the site describes the
release:

- **Static** (run by `scripts/check_site.py` on the built site, so by the
  `docs-check`, `doc-test` and `pages` workflows): markers are well formed;
  no page of the built site carries a marker or a marked passage; the
  landing page shows the latest release tag; the keyword list of manual
  section 1.3 is the lexer's, main's in the source and the tag's
  (`git show <tag>:src/lexer/lexer.c`) in the released view; the grammar
  check knows main's keywords; the syntax highlighter
  (`docs/site/src/ironLanguage.ts`) knows every keyword of the tag and
  nothing that is not a keyword on main; every diagnostic code (`E0243`,
  `W0614`) a released view cites is declared at the tag
  (`src/diagnostics/diagnostics.h`); the outputs the landing page shows are the
  ones CI checks; the raylib reference, which is written by hand, names
  only what the released binding declares, with its signatures, documents
  every public method, type, enum and constant of it, and links each
  declaration in the file at the release tag, where line numbers do not
  move (`scripts/check_raylib_reference.py`). `check_site.py` also resolves
  links to ironlang.dev and to files of the repository on GitHub against
  the built site and the tree, and loads every page into jsdom with the
  site's client bundle (`docs/site/scripts/hydration_check.mjs`, about 20
  seconds): React must hydrate it without an error, links to fragments must
  resolve in the hydrated page, and `shared`, `weak`, `threadsafe` and
  `readonly` in Iron code must carry the keyword class. Layout and colours
  need a browser, which no check runs yet (#1935).
- **With the released compiler** (run by `scripts/check_doc_examples.sh`,
  so by the `doc-test` workflow, after the pass with the build of main):
  `scripts/released_compiler.sh` downloads the archive of the latest release
  and checks its SHA-256; every `iron` block of every source above, in its
  released view, builds and runs with it, prints the output shown and fails
  with the diagnostic shown; the featured examples print what the pages
  show; every example and sample builds; the fragments of the raylib
  reference type-check (building each would link raylib about 380 times);
  on Linux x86-64 the generated C and assembly of the landing page are what
  it produces.

A sample that passes with main and fails with the release is either about
something unreleased (mark the passage) or wrong for the release (fix it).

The released pass does not run for a pull request: the Doc Test workflow is
part of Full CI, started by hand, and a pull request runs only `quick`. So a
pull request that changes a published document, an example or a sample runs
`python3 scripts/check_site_release.py` before it is merged and says so.
`scripts/build_llms.py --check` fails when a module of `src/stdlib` or a
page of the site has no llms copy. A module the release tag does not have
is listed there all the same and published once a release has it.

```sh
python3 scripts/check_site_release.py                 # everything; downloads the release
python3 scripts/check_site_release.py --compiler PATH  # with a compiler you have
python3 scripts/check_site_release.py --static --site docs/site/dist
python3 scripts/check_site_release.py --live          # the deployed site shows the release
```

## When a release is cut

Open this pull request at once after the tag is pushed: until it merges,
`site_release_static` and `site_release_tests` fail on main and in every
quick check (#2630), and the Release run leaves them out for the same reason
(#2632; [release runbook](release-runbook.md), steps 6 and 10). In one pull
request:

```sh
python3 scripts/released_docs.py release             # everything marked is now released
python3 scripts/check_raylib_reference.py --fix-links  # the reference links the binding at the new tag
python3 scripts/released_docs.py lock --update       # record the text published from now on
python3 scripts/check_site_release.py --static   # needs no archive
python3 scripts/check_site_release.py --no-markers   # downloads the new release and checks the site's sources with it
```

The last command needs the release's archive (or `--compiler` with a build
of the tagged commit), so it runs once `release.yml` has uploaded it.
`--no-markers` passes only while main has no unreleased passage.

(`release` records the lock as well; `--fix-links` changes the reference
pages, so the lock is recorded again after it.)

Regenerate the hero excerpts with the released compiler if the check says
they changed (`docs/site/content/hero/README.md`) and commit them in the same
pull request. Merging that pull request deploys the
site; when nothing was marked and there is nothing to merge, deploy it by
hand (`gh workflow run pages.yml --ref main`), since a tag push alone does
not. Then:

```sh
python3 scripts/check_site_release.py --live
```

The markers are removed after the tag and not before it, so that the checks
on main never compare unmarked text about the new release with the compiler
of the old one.
