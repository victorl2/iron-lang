# The documentation that ships with the compiler

`iron guide` and `iron explain` print files that were built with the compiler
(#3247). This page says where each comes from and what fails when one is wrong.

`scripts/build_docs.py` writes the directory. The CMake target `iron_docs` runs
it into `<build>/docs`, and `cmake --install` copies that to `lib/docs`, which is
how every release archive and every installer gets it. It needs Python 3; without
it the build warns and ships no documentation.

| In `lib/docs` | Built from | Printed by |
|---|---|---|
| `VERSION` | the version of the build | nothing; a mismatch with the binary is a warning |
| `topics/*.md`, `topics.tsv` | the cards of `docs/guide/` in the order and with the lines of its `index.md`; the long guides listed in `GUIDES` | `iron guide`, `iron guide <topic>` |
| `manual/*.md` | `docs/language_definition.md`, cut at its numbered headings by `scripts/split_manual.py` | `iron guide manual [section]` |
| `std/*.md`, `std.tsv` | the declarations of `src/stdlib/*.iron`, without bodies and private names | `iron guide std [module]` |
| `diagnostics/<code>.md` | `docs/diagnostics/<CODE>.md` | `iron explain <code>` |
| `AGENTS.md` | `docs/llms/AGENTS.project.md` | written by `iron init` |

What ships describes main: the text between `unreleased` markers is kept
without the markers, and the released alternative is dropped
([site-and-releases.md](site-and-releases.md)).

The commands are in `src/project/guide.c`. They look in `$IRON_LIB_DIR/docs`,
then beside the binary, in `../lib/docs` and `docs`.

## Adding to it

- **A card** is one file in `docs/guide/` with a line in `docs/guide/index.md`
  (`scripts/check_guide_cards.py`). Its name is the topic; other words that
  should find it go in `ALIASES`. A long guide on the same subject is
  `<card>-guide` in `GUIDES`.
- **A diagnostic** needs a row in [diagnostic-codes.md](diagnostic-codes.md) and an
  entry `docs/diagnostics/<CODE>.md`, which ships as it is.
- **A stdlib module** needs a place in the lists of `scripts/build_llms.py`.

## What is checked

| Mistake | Fails |
|---|---|
| a code block does not compile, run or get its diagnostic | `scripts/check_doc_examples.sh`; `shipped_docs_programs` runs the entries, the cards and `AGENTS.md` |
| a code without an entry, an entry without a code | `diagnostic_docs` (`scripts/check_diagnostic_docs.py`) |
| a stdlib module without a page | the build of the docs, and `shipped_docs` |
| a command, flag, topic, module, section or code named in the text does not exist, or a link has no file | `shipped_docs` (`scripts/check_shipped_docs.py`) |
| an installation without them | `shipped_docs_install` |

`shipped_docs_breaks` makes each of the four mistakes on purpose and requires the
check to fail.
