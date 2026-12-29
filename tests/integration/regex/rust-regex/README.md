# Test data of Rust's regex

The `.toml` files are the test cases of the `regex` crate, version 1.11.1
(https://github.com/rust-lang/regex, directory `testdata`), unchanged, under
the MIT licence in `LICENSE-MIT`. They are data only: no code of that engine
is in this repository.

The cases that directory has from Glenn Fowler's `testregex` suite are not
copied: they come under a licence of their own, whose text it does not have.
Files about features the `regex` module does not have (sets, overlapping and
earliest searches, CRLF mode) are left out.
`../regex_ops.py` runs the rest and lists the cases whose expected result
differs on purpose: there `\w`, `\d`, `\s` and `\b` know all of Unicode, and
here they are ASCII.
