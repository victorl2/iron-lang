#!/usr/bin/env python3
"""regex_ops.py: the regex module (#3291).

One Iron program (regex_tool.iron) is built once; it reads a file of cases
and prints the outcome of each. For every text it asks for the matches in
each way the module has (find_from, find_after, find_all, captures_from,
captures_all, is_match) and says so when two disagree.

  1. The cases of this file: the syntax, what is refused and where, text
     that is not UTF-8, empty matches, replace and split.
  2. The cases of Rust's regex (rust-regex/, see its README).
  3. Generated patterns on generated texts, against Python's `re`, in the
     syntax and the semantics both have, text and bytes.
  4. Patterns and texts that take a backtracking engine exponential time.
  5. Mistakes of the program stop it with a message.
  6. Eight tasks search with one Regex.

With --sanitize the program is built with AddressSanitizer and
UndefinedBehaviorSanitizer (IRON_CFLAGS). --seed=N and --count=N choose the
generated patterns of part 3; the test of the suite uses fixed ones.

Usage: regex_ops.py IRONC_BIN [--sanitize] [--seed=N] [--count=N]
"""
import glob
import os
import random
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import tomllib
import warnings

HERE = os.path.dirname(os.path.abspath(__file__))
failures = []
checks = 0


def check(ok, what):
    global checks
    checks += 1
    if not ok:
        failures.append(what)
        if len(failures) <= 40:
            print("FAIL: " + what)


def field(data):
    if isinstance(data, str):
        data = data.encode()
    return data.hex() or "-"


def shown(matches):
    """The spans of matches as regex_tool prints them."""
    return "|".join(";".join("%d,%d" % tuple(g) for g in m) for m in matches)


class Batch:
    """Cases collected, then run together."""

    def __init__(self):
        self.lines, self.wanted = [], []

    def add(self, name, line, want):
        self.lines.append(line)
        self.wanted.append((name, want))

    def all(self, name, mode, pattern, text, want, start=0):
        self.add(name, "all %s %s %s %d" % (mode, field(pattern), field(text), start), want)

    def run(self, tool, scratch):
        path = os.path.join(scratch, "cases.txt")
        with open(path, "w") as f:
            f.write("\n".join(self.lines) + "\n")
        done = subprocess.run([tool, path], stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=1800)
        got = done.stdout.decode().replace("\r\n", "\n").split("\n")[:-1]
        check(done.returncode == 0 and len(got) == len(self.lines),
              "exit %d after %d of %d cases: %s" % (done.returncode, len(got), len(self.lines),
                                                    done.stderr.decode("utf-8", "replace")[-2000:]))
        for (name, want), have in zip(self.wanted, got):
            check(want(have) if callable(want) else have == want,
                  "%s: got %s%s" % (name, have, "" if callable(want) else ", want " + want))


# ── 1. The cases of this file ───────────────────────────────────────────────

# pattern, text, the spans of every match (of the whole match only when it is
# a list of pairs).
MATCHES = [
    ("abc", "xabcabc", [(1, 4), (4, 7)]),
    ("a|ab", "ab", [(0, 1)]),                       # the first alternative wins
    ("ab|a", "ab", [(0, 2)]),
    ("a*?b", "aab", [(0, 3)]),
    ("a+?", "aaa", [(0, 1), (1, 2), (2, 3)]),
    ("a{2,3}", "aaaaa", [(0, 3), (3, 5)]),
    ("a{2,3}?", "aaaaa", [(0, 2), (2, 4)]),
    ("a{2}", "aaaaa", [(0, 2), (2, 4)]),
    ("a{2,}", "aaaaa", [(0, 5)]),
    ("a{0}b", "ab", [(1, 2)]),
    ("", "ab", [(0, 0), (1, 1), (2, 2)]),
    ("a*", "baac", [(0, 0), (1, 3), (4, 4)]),        # not (3, 3): right after a match
    (".", "a\n\u00e9", [(0, 1), (2, 4)]),
    ("(?s).", "a\n\u00e9", [(0, 1), (1, 2), (2, 4)]),
    ("(?s:.)b.", "\nb\nxbx", [(3, 6)]),
    ("^a", "aa\na", [(0, 1)]),
    ("(?m)^a", "aa\na", [(0, 1), (3, 4)]),
    ("a$", "a\na\n", []),                            # not before a last \n
    ("(?m)a$", "a\na\n", [(0, 1), (2, 3)]),
    ("(?m)^$", "\n\n", [(0, 0), (1, 1), (2, 2)]),
    ("(?m)\\Aa|a\\z", "a\naa", [(0, 1), (3, 4)]),
    ("\\bfoo\\b", "foo foobar foo", [(0, 3), (11, 14)]),
    ("\\Boo", "foo oo", [(1, 3)]),
    ("\\b", "ab c", [(0, 0), (2, 2), (3, 3), (4, 4)]),
    ("\\B", "", [(0, 0)]),
    ("\\d\\w\\s", "1_ \u0661a ", [(0, 3)]),          # ASCII digits only
    ("\\w+", "h\u00e9llo", [(0, 1), (3, 6)]),
    ("\\W+", "h\u00e9llo", [(1, 3)]),
    ("[^a-z]+", "ab\u00e9\nZc", [(2, 6)]),
    ("[]a]+", "a]b", [(0, 2)]),
    ("[^]a]", "a]b", [(2, 3)]),
    ("[a-]+", "-a-b", [(0, 3)]),
    ("[-a]+", "-a-b", [(0, 3)]),
    ("[\\d\\-x]+", "a1-x", [(1, 4)]),
    ("[[:alpha:][:digit:]_]+", "a1_-", [(0, 3)]),
    ("[[:^digit:]]+", "a1", [(0, 1)]),
    ("[^[:space:]]+", " ab ", [(1, 3)]),
    ("[\\]\\\\]+", "a]\\", [(1, 3)]),
    ("[.*+?(){}|^$]+", "a.*+?(){}|^$", [(1, 12)]),
    ("[a-c\u00e0-\u00ff\u4e00-\u9fff]+", "xb\u00e9\u4e2d", [(1, 7)]),
    ("\\x41\\x{42}\\x{1F600}", "AB\U0001F600", [(0, 6)]),
    ("\\t\\n\\r\\f\\v\\a\\.\\/\\-\\ \\\"", "\t\n\r\f\v\a./- \"", [(0, 11)]),
    ("\\p{Lu}\\p{Ll}+", "x\u00c9cole \u0416\u0443\u043a", [(1, 7), (8, 14)]),
    ("\\pN+", "a1\u0661\u00bd", [(1, 6)]),
    ("\\p{Nd}+", "a1\u0661\u00bd", [(1, 4)]),
    ("\\PL+", "a1 \u00e9", [(1, 3)]),
    ("[\\p{^L}\\p{Lu}]+", "a1B", [(1, 3)]),
    ("\\p{Sc}", "\u20ac5", [(0, 3)]),
    ("(?i)stra\u00dfe", "STRA\u1e9eE", [(0, 8)]),
    ("(?i)\u03c3+", "\u03a3\u03c3\u03c2", [(0, 6)]),
    ("(?i)k", "K\u212a", [(0, 1), (1, 4)]),
    ("(?i)[a-c]+", "xAbC", [(1, 4)]),
    ("(?i)[^a]", "Aab", [(2, 3)]),
    ("(?i:a)b", "Ab AB", [(0, 2)]),
    ("a(?i)b|c", "aB C", [(0, 2), (3, 4)]),          # to the end of the group
    ("(a(?i)b)c", "aBc aBC", [(0, 3)]),
    ("(?i)a(?-i)b", "Ab AB", [(0, 2)]),
    ("(?x) a b # c\n c \\  [ ]", "abc  ", [(0, 5)]),
    ("(?x) a +? b", "aab", [(0, 3)]),
    ("(?ms)^.b$", "\nb\na", [(0, 2)]),
    ("a||b", "ab", [(0, 1), (2, 2)]),
    ("}", "a}", [(1, 2)]),
    ("]", "a]", [(1, 2)]),
    ("[^\\x{0}-\\x{10FFFF}]|b", "ab", [(1, 2)]),     # an empty class matches nothing
    ("\u00e9+", "\u00e9\u00e9e", [(0, 4)]),
    ("a\0b", "xa\0b", [(1, 4)]),
]

# pattern, text, every group of the matches.
GROUPS = [
    ("(a)|(b)", "ab", [[(0, 1), (0, 1), (-1, -1)], [(1, 2), (-1, -1), (1, 2)]]),
    ("(a+)(b*)", "aab", [[(0, 3), (0, 2), (2, 3)]]),
    ("(a+?)(a*)", "aaa", [[(0, 3), (0, 1), (1, 3)]]),
    ("(?:(a)|b)*", "ab", [[(0, 2), (0, 1)]]),        # the last time it took part
    ("(?P<y>\\d{4})-(?<m>\\d\\d)", "2026-12", [[(0, 7), (0, 4), (5, 7)]]),
    ("((a)(b(c)?))", "ab", [[(0, 2), (0, 2), (0, 1), (1, 2), (-1, -1)]]),
    ("()", "", [[(0, 0), (0, 0)]]),
    ("(a|ab)(c|bcd)(d*)", "abcd", [[(0, 4), (0, 1), (1, 4), (4, 4)]]),
]

# Bytes that are not UTF-8, in both modes: mode, pattern, text, spans.
RAW = [
    ("t", ".", b"a\xffb", [(0, 1), (2, 3)]),
    ("t", "[^a]+", b"b\xffc\xc3", [(0, 1), (2, 3)]),
    ("t", "a.*z", b"a\xffz a-z", [(4, 7)]),
    ("t", "", b"\xc3\xa9\xff", [(0, 0), (2, 2), (3, 3)]),
    ("t", ".", b"\xed\xa0\x80\xc0\x80\xf4\x90\x80\x80\xe2\x82", []),   # surrogate, overlong, over 10FFFF, cut
    ("t", "\\W", b"\xe2\x82\xac\x80", [(0, 3)]),
    ("t", "b\\b", b"ab\xff", [(1, 2)]),
    ("b", ".", b"a\xff\n", [(0, 1), (1, 2)]),
    ("b", "\\xff+", b"a\xff\xff", [(1, 3)]),
    ("b", "[^\\x00-\\x7f]+", "a\u00e9b".encode(), [(1, 3)]),
    ("b", "\u00e9+", "\u00e9\u00e9".encode(), [(0, 4)]),
    ("b", "", "\u00e9".encode(), [(0, 0), (1, 1), (2, 2)]),
    ("b", "(?i)K\\xe9", b"k\xe9k\xc9", [(0, 2)]),
    ("b", "\\D", b"1\xff", [(1, 2)]),
]

# pattern, the refusal: kind and byte.
REFUSED = [
    ("a(b", "invalid 1"), ("a)", "invalid 1"), ("(?", "invalid 0"), ("(?i", "invalid 0"),
    ("(?)", "invalid 0"), ("(?i-)", "invalid 0"), ("a[b", "invalid 1"), ("[]", "invalid 0"),
    ("[b-a]", "invalid 1"), ("[a-\\d]", "invalid 1"), ("[\\d-z]", "invalid 1"), ("[a-c-e]", "invalid 4"),
    ("[[:foo:]]", "invalid 1"), ("[\\b]", "invalid 1"), ("*a", "invalid 0"), ("a|*", "invalid 2"),
    ("(+)", "invalid 1"), ("^*", "invalid 1"), ("\\b+", "invalid 2"), ("(?i)*", "invalid 4"),
    ("a**", "invalid 2"), ("(?x)a+ ?", "invalid 7"), ("a{2}{3}", "invalid 4"), ("a{", "invalid 1"), ("a{,3}", "invalid 1"),
    ("a{x}", "invalid 1"), ("a{3,2}", "invalid 1"), ("a{2", "invalid 1"), ("{", "invalid 0"),
    ("a\\", "invalid 1"), ("\\q", "invalid 0"), ("\\0", "invalid 0"), ("\\x4", "invalid 0"),
    ("\\x{}", "invalid 0"), ("\\x{110000}", "invalid 0"), ("\\x{D800}", "invalid 0"),
    ("\\x{41", "invalid 0"), ("\\p", "invalid 0"), ("\\p{L", "invalid 0"), ("\\p{}", "invalid 0"),
    ("(?<a>x)(?<a>y)", "invalid 7"), ("(?<1a>x)", "invalid 0"), ("(?<a", "invalid 0"),
    ("(?<>x)", "invalid 0"), ("(?<a-b>x)", "invalid 0"), (b"a\xff", "invalid 1"), ("\u00e9(", "invalid 2"),
    ("(a)\\1", "unsupported 3"), ("(?P<a>x)(?P=a)", "unsupported 8"), ("\\k<a>", "unsupported 0"),
    ("a(?=b)", "unsupported 1"), ("a(?!b)", "unsupported 1"), ("(?<=a)b", "unsupported 0"),
    ("(?<!a)b", "unsupported 0"), ("(?>a)", "unsupported 0"), ("(?(1)a|b)", "unsupported 0"),
    ("(?|a)", "unsupported 0"), ("(?R)", "unsupported 0"), ("(?#c)", "unsupported 0"),
    ("a*+", "unsupported 1"), ("a++", "unsupported 1"), ("a{2}+", "unsupported 1"),
    ("a\\Z", "unsupported 1"), ("\\Ga", "unsupported 0"), ("\\Qa\\E", "unsupported 0"),
    ("\\u0041", "unsupported 0"), ("\\p{Greek}", "unsupported 0"), ("(?U)a", "unsupported 0"),
    ("(*FAIL)", "unsupported 0"),
    ("a{1001}", "toolarge 1"), ("a{2,1001}", "toolarge 1"), ("a{99999999999999999999}", "toolarge 1"),
    ("(" * 251 + ")" * 251, "toolarge 250"), ("((a{1000}){1000}){1000}", "toolarge 23"),
    ("(?:(?:(?:(?:){1000}){1000}){1000}){1000}", "toolarge 40"), ("\\p{L}{1000}", "toolarge 11"),
    ("(a)" * 3000, "toolarge 9000"),
]
REFUSED_BYTES = [("\\p{L}", "unsupported 0"), ("[\u00e9]", "invalid 1"), ("\\x{100}", "invalid 0")]

# op, pattern, text, with, result
REPLACED = [
    ("replace", "a", "banana", "o", "bonono"), ("first", "a", "banana", "o", "bonana"),
    ("replace", "(\\w)(\\w)", "ab-c-de", "$2$1", "ba-c-ed"),
    ("replace", "(?<x>\\d)", "a1b2", "<$x>", "a<1>b<2>"), ("replace", "(\\d)", "1", "${1}0", "10"),
    ("replace", "a", "a", "$$1$0", "$1a"), ("replace", "(a)|(b)", "ab", "[$1$2]", "[a][b]"),
    ("replace", "", "ab", "-", "-a-b-"), ("replace", "", "\u00e9", "-", "-\u00e9-"),
    ("replace", "x*", "abxc", "-", "-a-b-c-"), ("replace", "z", "abc", "-", "abc"),
    ("replace", "\u00e9", "\u00e9t\u00e9", "\u20ac", "\u20act\u20ac"), ("first", "b(c)?", "abab", "$1!", "a!ab"),
]
SPLIT = [
    (",", "a,b,,c", ["a", "b", "", "c"]), (",", "", [""]), (",", ",", ["", ""]), ("\\s+", " a  b", ["", "a", "b"]),
    ("", "ab", ["", "a", "b", ""]), ("x", "abc", ["abc"]), ("(,)", "a,b", ["a", "b"]),
]


def own_cases(batch):
    for pattern, text, want in MATCHES:
        # A pattern without groups: one span for a match.
        def fits(have, want=want):
            return [tuple(map(int, m.split(";")[0].split(","))) for m in have.split("|") if m] == want \
                if not have.startswith("!") else False
        batch.all("%r on %r (want %s)" % (pattern, text, want), "t", pattern, text, fits)
    for pattern, text, want in GROUPS:
        batch.all("groups of %r on %r" % (pattern, text), "t", pattern, text, shown(want))
    for mode, pattern, text, want in RAW:
        batch.all("%s %r on %r" % (mode, pattern, text), mode, pattern, text, shown([[w] for w in want]))
    # The search from a position sees what is before it.
    batch.all("^ from 1", "t", "^a", "aa", "", 1)
    batch.all("\\b from 1", "t", "\\ba", "aa a", "3,4", 1)
    batch.all("from inside a character", "t", "", "\u00e9a", "2,2|3,3", 1)
    batch.all("from the end", "t", "", "ab", "2,2", 2)
    batch.all("bytes from inside a character", "b", "", "\u00e9", "1,1|2,2", 1)
    for mode, cases in (("t", REFUSED), ("b", REFUSED_BYTES)):
        for pattern, want in cases:
            batch.all("%s %.60r is refused" % (mode, pattern), mode, pattern, "",
                      lambda have, want=want: have.startswith("!" + want + " "))
    for op, pattern, text, replacement, want in REPLACED:
        batch.add("%s %r in %r with %r" % (op, pattern, text, replacement),
                  "%s t %s %s %s" % (op, field(pattern), field(text), field(replacement)), field(want))
    for pattern, text, want in SPLIT:
        batch.add("split %r by %r" % (text, pattern), "split t %s %s" % (field(pattern), field(text)),
                  "|".join(field(w) for w in want))


# ── 2. Rust's regex ─────────────────────────────────────────────────────────

# Cases whose result differs on purpose, by reason.
RUST_DIFFERENT = {
    "\\w, \\d, \\s and \\b are ASCII here": """
        bytes/word-boundary-unicode bytes/word-boundary-unicode-not bytes/perl-word-unicode
        bytes/perl-decimal-unicode bytes/perl-whitespace-unicode no-unicode/word-unicode
        no-unicode/decimal-unicode no-unicode/space-unicode substring/unicode-word-start
        unicode/wb-100 unicode/wb-300 unicode/perl1 unicode/perl4 unicode/perl7
        word-boundary/unicode3 word-boundary/unicode4""",
    "text mode finds no match inside a character or a damaged one": """
        no-unicode/iter1-bytes utf8/empty-utf8no utf8/empty-utf8no-startbound
        word-boundary/unicode5-not-noutf8 bytes/mixed-dot no-unicode/mixed""",
    "bytes mode reads bytes": """
        regex-lite/dot-always-matches-codepoint regex-lite/negated-class-always-matches-codepoint""",
    "(?i) is Unicode in text mode": "regex-lite/case-insensitive-is-ascii-only",
}


def unescape(text):
    out, i, data = b"", 0, text.encode()
    simple = {ord("n"): b"\n", ord("r"): b"\r", ord("t"): b"\t", ord("0"): b"\0", ord("\\"): b"\\"}
    while i < len(data):
        if data[i] != 92:
            out += data[i:i + 1]
            i += 1
        elif data[i + 1] == ord("x"):
            out += bytes([int(data[i + 2:i + 4], 16)])
            i += 4
        else:
            out += simple[data[i + 1]]
            i += 2
    return out


def spans(match):
    """One entry of `matches` as the list of its groups."""
    if isinstance(match, dict):
        match = match["span"] if "span" in match else match["spans"]
    if match and isinstance(match[0], int):
        match = [match]
    return [tuple(g) if g else (-1, -1) for g in match]


def rust_cases(batch):
    skip = {name for names in RUST_DIFFERENT.values() for name in names.split()}
    seen = set()
    refused = []
    for path in sorted(glob.glob(os.path.join(HERE, "rust-regex", "*.toml"))):
        with open(path, "rb") as f:
            tests = tomllib.load(f)["test"]
        for t in tests:
            name = os.path.basename(path)[:-5] + "/" + t["name"]
            pattern = t["regex"]
            if isinstance(pattern, list):
                if len(pattern) != 1:
                    continue
                pattern = pattern[0]
            if t.get("match-kind", "leftmost-first") != "leftmost-first" or "line-terminator" in t \
                    or t.get("search-kind", "leftmost") != "leftmost" or t.get("anchored"):
                continue
            text = unescape(t["haystack"]) if t.get("unescape") else t["haystack"].encode()
            bounds = t.get("bounds", [0, len(text)])
            if isinstance(bounds, dict):
                bounds = [bounds["start"], bounds["end"]]
            if bounds[1] != len(text) or name in skip:
                seen.add(name)
                continue
            # \b is ASCII without the flag that says so.
            pattern = pattern.replace("(?-u:", "(?:").replace("(?-u)", "").replace("(?i-u)", "(?i)")
            if t.get("case-insensitive"):
                pattern = "(?i)" + pattern
            mode = "t" if t.get("unicode", True) else "b"
            want = [spans(m) for m in t["matches"]]

            def fits(have, t=t, want=want, name=name):
                if have.startswith("!unsupported") or have.startswith("!toolarge"):
                    refused.append(name)
                    return True
                if have.startswith("!"):
                    # `^*` and the like are refused here.
                    return not t.get("compiles", True) or "nothing before it" in have \
                        or ("&&" in t["regex"] or "~~" in t["regex"] or "--" in t["regex"])
                got = [[tuple(map(int, g.split(","))) for g in m.split(";")] for m in have.split("|") if m]
                got = got[:t.get("match-limit", len(got))]
                if any(len(w) != len(g) for w, g in zip(want, got)):
                    return [g[0] for g in got] == [w[0] for w in want]
                return t.get("compiles", True) and got == want
            batch.all("rust %s %r on %r (want %s)" % (name, pattern, text[:60], str(want)[:200]), mode, pattern, text,
                      fits, bounds[0])
    check(skip <= seen, "cases of RUST_DIFFERENT that are not there: %s" % sorted(skip - seen))
    return refused


# ── 3. Against Python's re ──────────────────────────────────────────────────

class Generator:
    """Patterns in the syntax both engines have. A repeated group never
    matches the empty text: the two end such a loop at different rounds."""
    CHARS = "ab0_ \n\u00e9\u20ac"

    def __init__(self, seed):
        self.r = random.Random(seed)

    def atom(self, depth, raw):
        r = self.r
        kind = r.randrange(12)
        chars = self.CHARS[:6] if raw else self.CHARS
        if kind < 4 or depth <= 0:
            return (re.escape(r.choice(chars)) if r.random() < .9 else r.choice(["\\x61", "\\n"])), False, True
        if kind == 4:
            return ".", False, True
        if kind == 5:
            return "\\" + r.choice("dwsDWS"), False, True
        if kind == 6:
            items = ["a", "b", "0-9", "a-c", "\\w", "\\s", "\\n", "_"]
            if not raw:
                items += ["\u00e9", "\u20ac", "\u00e9-\u20ac"]
            return "[" + r.choice(["", "^"]) + "".join(r.choice(items) for _ in range(r.randint(1, 3))) + "]", False, True
        if kind == 7:
            return r.choice(["\\b", "\\B", "^", "$", "\\A"]), True, False
        inner, empty = self.alternation(depth - 1, raw)
        if kind == 8:
            return "(?:" + inner + ")", empty, True
        if kind == 9:
            return "(?%s:%s)" % (r.choice(["i", "s", "is"]), inner), empty, True
        return "(" + inner + ")", empty, True

    def sequence(self, depth, raw):
        r, out, all_empty = self.r, "", True
        for _ in range(r.choice([0, 1, 1, 2, 2, 3, 4]) if depth < 3 else r.randint(1, 4)):
            text, empty, repeatable = self.atom(depth, raw)
            if repeatable and r.random() < .4:
                rep = "?" if empty else r.choice(["*", "+", "?", "{2}", "{1,3}", "{0,2}", "{2,}"])
                text += rep + r.choice(["", "", "?"])
                empty = empty or rep in ("*", "?", "{0,2}")
            out += text
            all_empty = all_empty and empty
        return out, all_empty

    def alternation(self, depth, raw):
        parts = [self.sequence(depth, raw) for _ in range(self.r.choice([1, 1, 1, 2, 3]))]
        return "|".join(p for p, _ in parts), any(e for _, e in parts)


class TooSlow(Exception):
    pass


def python_matches(compiled, text, start):
    """Every match by the module's rule, found one at a time: Python's own
    iteration allows an empty match next to another match."""
    out, last, at = [], None, start
    while at <= len(text):
        m = compiled.search(text, at)
        if not m:
            break
        if m.start() == m.end() == last:
            at = last + 1
            last = None
            continue
        out.append([m.span(g) for g in range(compiled.groups + 1)])
        last = m.end()
        at = last + 1 if m.start() == last else last
        if m.start() == last:
            last = None
    return out


def differential(batch, seed, count):
    def alarm(*_):
        raise TooSlow
    timed = hasattr(signal, "setitimer")
    if timed:
        signal.signal(signal.SIGALRM, alarm)
    gen = Generator(seed)
    r = gen.r
    made = 0
    while made < count:
        raw = r.random() < .3
        multiline = r.random() < .2
        pattern = gen.alternation(3 if timed else 1, raw)[0]
        theirs = pattern if multiline else pattern.replace("$", "\\Z")
        try:
            compiled = re.compile(theirs.encode() if raw else theirs,
                                  (0 if raw else re.ASCII) | (re.MULTILINE if multiline else 0))
        except re.error:
            continue
        for _ in range(4):
            text = "".join(r.choice(Generator.CHARS[:6] if raw else Generator.CHARS) for _ in range(r.randint(0, 14)))
            if not text and "\\B" in pattern:
                continue      # Python before 3.14 finds no \B in an empty text
            start = r.randint(0, len(text)) if r.random() < .3 else 0
            try:
                if timed:
                    signal.setitimer(signal.ITIMER_REAL, 0.5)
                found = python_matches(compiled, text.encode() if raw else text, start)
                if timed:
                    signal.setitimer(signal.ITIMER_REAL, 0)
            except TooSlow:
                continue
            offset = [0]
            for c in text:
                offset.append(offset[-1] + len(c.encode()))
            want = shown([[(offset[a], offset[b]) if a >= 0 else (-1, -1) for a, b in m] for m in found])
            batch.all("%r on %r from %d" % (pattern, text, start), "b" if raw else "t",
                      ("(?m)" if multiline else "") + pattern, text, want, offset[start])
            made += 1


# ── 4. to 6. ────────────────────────────────────────────────────────────────

def hard_cases(batch):
    n = 50000
    a = "a" * n
    for pattern, text, want in [
            ("(a*)*b", a, ""), ("(a+)+$", a + "!", ""), ("(a|a)*b", a, ""), ("(a|aa)+$", a + "b", ""),
            ("(.*)*x", a, ""), ("^(\\w+\\s?)*$", a + "!", ""),
            ("(x+x+)+y", "x" * n, ""), ("(?:a?){100}a{100}", "a" * 100, "0,100")]:
        batch.all("the hard pattern %r" % pattern, "t", pattern, text, want)
    batch.all("a long match", "t", "[a-z]*", a, "0,%d" % n)
    batch.all("a thousand alternatives", "t", "|".join("w%dx" % i for i in range(1000)), a + "w999x",
              "%d,%d" % (n, n + 5))


STOPS = {
    "start": "a search that starts at byte 4 of a text of 3 bytes",
    "negative": "a search that starts at byte -1 of a text of 3 bytes",
    "replacement": "a replacement names the group b, which the regular expression does not have",
    "dollar": "a $ in a replacement names a group",
    "brace": "a $ in a replacement names a group",
    "group": "index out of bounds",
    "name": "the regular expression has no group named b",
}


def main():
    ironc = sys.argv[1]
    flags = sys.argv[2:]
    seed, count = 3291, 12000
    for f in flags:
        if f.startswith("--seed="):
            seed = int(f[7:])
        if f.startswith("--count="):
            count = int(f[8:])
    warnings.simplefilter("ignore")
    scratch = tempfile.mkdtemp(prefix="regex_ops_")
    try:
        env = dict(os.environ)
        if "--sanitize" in flags:
            env["IRON_CFLAGS"] = "-fsanitize=address,undefined -fno-sanitize-recover=undefined -g"
        modes = ["--borrow-check=strict"] if "--sanitize" in flags else \
            ["--borrow-check=off", "--borrow-check=on", "--borrow-check=strict"]
        for mode in modes:
            tool = os.path.join(scratch, "regex_tool")
            built = subprocess.run([ironc, "build", mode, os.path.join(HERE, "regex_tool.iron"), "-o", tool], env=env,
                                   stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
            if built.returncode != 0:
                print(built.stdout.decode("utf-8", "replace"))
                print("regex_ops FAILED: the program does not build with " + mode)
                return 1
        batch = Batch()
        own_cases(batch)
        refused = rust_cases(batch)
        differential(batch, seed, count)
        hard_cases(batch)
        batch.run(tool, scratch)
        for what, message in STOPS.items():
            done = subprocess.run([tool, "stop", what], stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=600)
            err = done.stderr.decode("utf-8", "replace")
            check(done.returncode != 0 and message in err and b"went on" not in done.stdout,
                  "stop %s: exit %d, %s" % (what, done.returncode, err[:400]))
        done = subprocess.run([tool, "tasks"], stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=1200)
        check(done.returncode == 0 and done.stdout.split() == [b"tasks", b"0"],
              "tasks: exit %d, %s %s" % (done.returncode, done.stdout[:200], done.stderr[-1500:].decode("utf-8", "replace")))
    finally:
        shutil.rmtree(scratch, ignore_errors=True)
    print("%d checks, %d cases of Rust's regex use what this module does not have" % (checks, len(refused)))
    if failures:
        print("regex_ops FAILED: %d" % len(failures))
        return 1
    print("regex_ops OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
