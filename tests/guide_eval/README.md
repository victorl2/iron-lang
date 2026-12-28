# The guide evaluation

Are the guide cards (`docs/guide/`) enough to write Iron that compiles the
first time? A language model that has never seen Iron reads the cards, writes
twenty programs, and each program is compiled once. What fails says what the
cards leave out. It is run by hand when the cards change much, not by CI: it
measures text, and it needs a reader.

- `tasks.toml`: the twenty tasks, with the exact output each program has to give.
- `scripts/guide_eval.py`: builds and runs each program one time and prints the table below.
- `first/`: the programs of the last evaluation, as they were written, wrong ones included.

## Protocol

1. Copy the cards into an empty directory, and beside them the names and the
   `prompt` of the tasks. The expected output stays out.
2. The writer is a language model in a fresh session. It may read that
   directory and nothing else: not the manual, the library, the tests, the
   examples or the compiler. It has no compiler and is not shown a diagnostic.
   Whoever has read the manual cannot be the writer.
3. It writes one program for each task, once, and says afterwards which facts
   it needed and did not find.
4. The programs are made read-only and copied to the machine with the
   compiler. `python3 scripts/guide_eval.py build/iron DIR --flags=--borrow-check=on`
   runs once. Its table is the result. Nothing is corrected before.
5. Record here the date, the commits, the table and the reasons of the
   failures, and put the programs into `first/`. Then change the cards: a
   mistake goes into the table of `traps.md`, a missing fact into the card of
   its topic.

## Last result: 2026-12-27

Cards of commit 3f2b0555b (fifteen, without `traps`), compiler of main at
933083841, borrow checker on.

| Task | First attempt | Diagnostics |
|---|---|---|
| `calculator` | right |  |
| `word_count` | right |  |
| `worker_pool` | right |  |
| `bank` | right |  |
| `lru_cache` | right |  |
| `json_orders` | right |  |
| `search_tree` | right |  |
| `shapes` | right |  |
| `generic_queue` | wrong result |  |
| `roman_tests` | right |  |
| `line_filter` | right |  |
| `csv_table` | does not compile | E0328 |
| `shared_counters` | does not compile | E0328 |
| `shortest_path` | right |  |
| `binary_record` | does not compile | E0102 |
| `scoped_resource` | right |  |
| `vending_machine` | right |  |
| `file_tree` | right |  |
| `c_functions` | right | W0601 |
| `train_line` | right |  |

16 of 20 right, 1 compiled with a wrong result, 3 did not compile, 0 not written.

The four that failed:

- `csv_table`: `return Result.Ok(records)` with a local list. A bare `return records` moves; inside another value the move is written, `records.take()`. The cards did not say so.
- `shared_counters`: `g.set(counts)` with a local map, the same rule.
- `binary_record`: `Result.Ok(_) -> return` above another arm. A line break ends nothing, so the next arm was read as the value to return. The `language` card said the opposite.
- `generic_queue`: the program is right and the task was not: it asked to pop "until it is empty" and expected one pop more. The text of the task now says three times. The result stands as it was measured.

Facts that the writer guessed, now in the cards: the methods of a JSON array, the arm of a `Result[Void, E]`, that `read_line` leaves out the line break, that a file of tests needs no `main`, that a list may run over several lines, `Math.PI`. The text of `shared_counters` left open how the total is printed, and says it now.

The writer reported that it read only the directory it was given, and every card but `raylib`. It ran in the same tool as the work on the cards and so could have seen a few notes about the project; it reported not using them.
