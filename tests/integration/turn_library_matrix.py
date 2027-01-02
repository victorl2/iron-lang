#!/usr/bin/env python3
"""Turns of a parallel `for` that a function of the library chooses, or something that is not
told (#4263). `val c = b` writes the page of `b` in a `copy` block, so two turns that come there
race. The borrow checker is off.

KNOWN     conditions on library functions whose arguments each turn tells. The program is run
          and prints in which turns each condition holds: two or more are a race, fewer are none.
          So what the compiler calculates is held against what the runtime gives.
OPEN      conditions on numbers, strings and Floats that a caller gives, on clocks, random
          numbers, files and the environment. They are a race when there are values for which
          two turns come there.
RELATED   readings that are not each what they like: a clock does not go back, a directory is
          there when `is_dir` says so, a machine has a processor.
GIVEN_BY  what `main(args)` gives the function: numbers and strings that are written there or
          calculated, and what comes from outside.

Usage: turn_library_matrix.py IRONC
"""
import concurrent.futures
import os
import re
import subprocess
import sys
import tempfile

HEAD = '''import math
import time
import io
import os
object Page {
    var n: Int
    init() { self.n = 0 }
}
object W {
    val p: shared Page
    init(p: shared Page) { self.p = p }
    copy { self.p.n += 1 }
}
func at(n: Int?) -> Int {
    if n == null { return -1 }
    return n
}
'''
TURNS = 6
EACH = 5       # loops of OPEN in one program
AT_ONCE = 2    # programs checked at a time
KNOWN = '''Math.sin(Float(i)) < 2.0
Math.sin(Float(i)) > 0.95
Math.sin(Float(i) * 0.1) < 0.15
Math.sin(Float(i) * 0.1) < 0.05
Math.cos(Float(i)) > 0.5
Math.cos(Float(i)) > 0.9
Math.tan(Float(i)) < 0.0
Math.sqrt(Float(i)) == 2.0
Math.sqrt(Float(i)) < 2.0
Math.pow(2.0, Float(i)) > 15.0
Math.pow(2.0, Float(i)) > 31.0
Math.exp(Float(i)) > 100.0
Math.log(Float(i + 1)) > 1.0
Math.log(Float(i + 1)) > 1.7
Math.log2(Float(i + 1)) < 1.5
Math.hypot(Float(i), 3.0) > 5.5
Math.hypot(Float(i), 3.0) > 4.5
Math.atan2(Float(i), 1.0) < 0.5
Math.atan2(Float(i), 1.0) < 1.2
Math.asin(Float(i) / 10.0) > 0.45
Math.acos(Float(i) / 10.0) > 1.3
Math.floor(Float(i) / 2.0) == 1.0
Math.floor(Float(i) / 2.0 - 1.0) == -1.0
Math.ceil(Float(i) / 2.0) == 0.0
Math.ceil(Float(i) / 2.0) == 1.0
Math.round(Float(i) / 2.0) == 1.0
Math.round(Float(i) / 2.0) == 2.0
Math.round(Float(i) / 4.0) == 0.0
Math.sign(Float(i) - 2.0) == -1
Math.sign(Float(i) - 2.0) == 0
Math.sign(Float(i) - 4.0) == 1
Int(Math.floor(Float(i) * 1.5)) % 3 == 0
Int(Float(i) * 0.7) == 2
Int(Float(i) * 0.4) == 1
Int(-1.5 * Float(i)) == -4
Float(i) * 0.1 + 0.2 < 0.45
Float(i) * 0.1 + 0.2 < 0.25
0.1 * Float(i) * 10.0 > 3.5
"{i}abc".contains("abc")
"{i}abc".contains("3a")
"{i}abc".contains("")
"{i}{i + 1}".starts_with("1")
"1{i}".starts_with("1")
"1{i}".starts_with("12")
"{i}x".ends_with("x")
"{i}x".ends_with("2x")
"x".ends_with("{i}x")
"{i}aB".upper() == "{i}AB"
"{i}aB".lower() == "1ab"
"  {i} ".trim() == "{i}"
"  {i} ".trim() == "4"
"ab{i}".index_of("b") != null
"ab{i}".index_of("3") != null
at("ab{i}b".rindex_of("b")) == 3
at("{i}1{i}".rindex_of("1")) == 2
"01234".index_of("{i}") == null
"{i}{i}".count("3") == 2
"{i}aaa".count("aa") == 1
"1{i}".to_int_or(0) > 12
"1{i}".to_int_or(0) > 14
"+{i}".to_int_or(-1) == 3
" {i} ".to_int_or(-1) < 2
"{i}x".to_int_or(-1) < 2
"{i}99999999999999999999".to_int_or(-1) == -1
"-{i}".to_int_or(1) < -3
"1{i}".to_int().is_ok()
"1{i}x".to_int().is_ok()
"a{i}".replace("a", "bb") == "bb2"
"a{i}".replace("a", "bb").len() == 3
"a1a1a{i}".replace("a1", "").len() == 2
"a1a1a{i}".replace("a1", "").len() == 0
"abcdef".substring(i, 6).len() > 4
"abcdef".substring(i, 6).len() > 5
"abcdef".char_at(i) == "c"
"ababab".char_at(i) == "a"
"abcdef".byte_at(i) > 100
"abcdef".byte_at(i) > 101
"abc".byte_at_or(i, 7) == 7
"abcde".byte_at_or(i, 7) == 7
"ab".repeat(i).len() > 7
"ab".repeat(i).len() > 9
"{i}".pad_left(3, "0") == "002"
"{i}".pad_left(3, "0").starts_with("00")
"{i}".pad_right(3, "").ends_with("  ")
"{i}".pad_right(3, "xy") == "1xx"
"{i},{i + 1},9".split(",").len() == 3
"{i},{i + 1},9".split(",")[1] == "3"
"a,{i},".split(",")[2] == ""
"{i}ab".chars()[1] == "a"
"{i}ab".chars()[0] == "0"
"{i}".split("")[0] == "5"'''.split("\n")

# (is there a race?, the parameter, the condition)
OPEN = [
    (True, "n: Int", "i < n"),
    (False, "n: Int", "i == n"),
    (True, "t: Float", "Float(i) < t"),
    (False, "t: Float", "Float(i) == t"),
    (False, "t: Float", "Float(i) < t and t <= Float(i) + 1.0"),
    (True, "t: Float", "Float(i) < t and t <= Float(i) + 1.5"),
    (True, "t: Float", "Math.sin(Float(i)) < t"),
    (True, "t: Float", "Float(i) * t > 3.0"),
    (False, "t: Float", "t > Float(i) and t < Float(i)"),
    (True, "t: Float", "-t > Float(i)"),
    (True, "n: Int", "Math.hypot(Float(i), Float(n)) < 100.0"),
    (False, "n: Int", "Math.sqrt(Float(n)) == Float(i)"),
    (True, "xs: [Float]", "xs[i] > 0.5"),
    (True, "xs: [String]", "xs[i].contains(\"a\")"),
    (True, "xs: [String]", "xs[i].len() > 2"),
    (True, "xs: [String]", "xs[i] == \"a\""),
    (True, "s: String", "s.contains(\"{i}\")"),
    (False, "s: String", "s.starts_with(\"{i}\")"),
    (False, "s: String", "s.ends_with(\"{i}\")"),
    (True, "s: String", "\"{i}{s}\".len() > 3"),
    (False, "s: String", "s == \"{i}\""),
    (False, "s: String", "s.len() == i"),
    (True, "s: String", "s.len() > i"),
    (False, "s: String", "s.to_int_or(-1) == i"),
    (True, "s: String", "s.to_int_or(-1) >= i"),
    (True, "", "Time.now_ms() > i"),
    (True, "", "Time.now_ms() % 6 == i"),
    (False, "", "Time.now_ms() < i - 5"),
    (True, "", "Math.random() < 0.9"),
    (True, "", "Math.random() * Float(i) < 0.9"),
    (False, "", "Math.random() > Float(i) + 0.5"),
    (True, "", "Math.random_int(0, 5) == i"),
    (False, "", "Math.random_int(0, 5) > i + 4"),
    (True, "", "Math.random_float(1.0, 2.0) > Float(i) * 0.5"),
    (False, "", "Math.random_float(1.0, 2.0) > Float(i) + 1.0"),
    (True, "", "IO.file_exists(\"{i}\")"),
    (True, "", "IO.is_dir(\"x\")"),
    (True, "", "IO.read_file(\"{i}\").is_ok()"),
    (True, "", "IO.read_line() != null"),
    (True, "", "OS.env_or(\"A{i}\", \"x\") == \"x\""),
    (False, "", "OS.env_or(\"A\", \"x\") == \"{i}\""),
    (False, "", "OS.pid() % 6 == i"),
    (True, "", "OS.has_env(\"A\")"),
]

# (race, before the loop, in the turn, the parameter, what `main` gives)
RELATED = [
    (False, "", "val end = Time.now_ms() + 5\nwhile Time.now_ms() < end { }\nif Time.now_ms() < end - i { val c = b }", "", ""),
    (False, "", "val t0 = Time.now_ms()\nval t1 = Time.now_ms()\nif t1 < t0 - i { val c = b }", "", ""),
    (False, "val start = Time.now_ms()", "if Time.now_ms() < start - i { val c = b }", "", ""),
    (False, "", "if Time.now_ms() < start - i { val c = b }", "start: Int", "Time.now_ms()"),
    (True, "", "if Time.now_ms() > 1000 { val c = b }", "", ""),
    (True, "", "if Time.now_ms() % 2 == 0 { val c = b }", "", ""),
    (False, "val n = OS.cpu_count()", "val lo = i * 100 / n\nval hi = (i + 1) * 100 / n\nif lo > hi { val c = b }", "", ""),
    (False, "", "if OS.cpu_count() < 1 - i { val c = b }", "", ""),
    (True, "", "if OS.cpu_count() > i { val c = b }", "", ""),
    (False, "", "if OS.pid() <= 0 { val c = b }", "", ""),
    (False, "", "if IO.is_dir(\"x{i}\") and not IO.file_exists(\"x{i}\") { val c = b }", "", ""),
    (True, "", "if IO.file_exists(\"x{i}\") { val c = b }", "", ""),
    (False, "", "if OS.env_or(\"A{i}\", \"x\") == \"\" and not OS.has_env(\"A{i}\") { val c = b }", "", ""),
    (True, "", "val t0 = Time.now_ms()\nval t1 = Time.now_ms()\nif t1 - t0 > i { val c = b }", "", ""),
    (False, "", "val t0 = Time.now_ms()\nval t1 = Time.now_ms()\nif t1 - t0 < -i { val c = b }", "", ""),
    (True, "", "val t0 = Time.now_ms()\nval d = Time.now_ms() - t0\nif d >= i { val c = b }", "", ""),
    (True, "", "if Time.now_ms() > i and Time.now_ms() > i + 5 { val c = b }", "", ""),
    (False, "", "if Time.now_ms() > i + 50 and Time.now_ms() < i + 4 { val c = b }", "", ""),
    (True, "", "val t0 = Time.unix_ms()\nval t1 = Time.unix_ms()\nif t1 < t0 - i { val c = b }", "", ""),
    (False, "", "val x = Time.now_ms()\nval y = Time.now_ms()\nval z = Time.now_ms()\nif z < x - i and y > 0 { val c = b }", "", ""),
    (True, "", "if IO.file_exists(\"a{i}\") and IO.is_dir(\"b{i}\") { val c = b }", "", ""),
    (True, "", "if IO.file_exists(\"a{i}\") and not IO.is_dir(\"a{i}\") { val c = b }", "", ""),
    (True, "", "if IO.file_exists(\"a{i}\") and IO.is_dir(\"a{i}\") { val c = b }", "", ""),
    (True, "", "if OS.has_env(\"A{i}\") and OS.env_or(\"B{i}\", \"\") == \"x\" { val c = b }", "", ""),
    (True, "", "if OS.has_env(\"A{i}\") and OS.env_or(\"A{i}\", \"\") == \"x\" { val c = b }", "", ""),
    (False, "", "if not OS.has_env(\"A{i}\") and OS.env_or(\"A{i}\", \"\") == \"x\" { val c = b }", "", ""),
    (True, "", "if not OS.has_env(\"A{i}\") and OS.env_or(\"A{i}\", \"y\") == \"y\" { val c = b }", "", ""),
    (True, "", "if Time.now_ms() - start > i { val c = b }", "start: Int", "Time.now_ms()"),
    (False, "", "if Time.now_ms() - start < -i { val c = b }", "start: Int", "Time.now_ms()"),
    (False, "", "if start > Time.now_ms() + i { val c = b }", "start: Int", "Time.now_ms()"),
]

# (the same, but for what `main` gives)
GIVEN_BY = [
    (True, "", "if x > Float(i) + 0.5 { val c = b }", "x: Float", "5.0"),
    (False, "", "if x > Float(i) + 0.5 { val c = b }", "x: Float", "1.0"),
    (True, "", "if x > Float(i) + 0.5 { val c = b }", "x: Float", "Math.random() * 9.0"),
    (False, "", "if x > Float(i) + 0.5 { val c = b }", "x: Float", "Math.random()"),
    (True, "", "if x > Float(i) + 0.5 { val c = b }", "x: Float", "Float(args.len())"),
    (True, "", "if x > Float(i) + 0.5 { val c = b }", "x: Float", "OS.env_or(\"X\", \"\").to_float_or(0.5) * 2.0"),
    (True, "", "if n > i { val c = b }", "n: Int", "args.len()"),
    (True, "", "if n > i { val c = b }", "n: Int", "args.len() % 3"),
    (False, "", "if n > i + 3 { val c = b }", "n: Int", "args.len() % 3"),
    (True, "", "if n > i { val c = b }", "n: Int", "args[0].to_int_or(1)"),
    (False, "", "if n == i { val c = b }", "n: Int", "args.len()"),
    (True, "", "if s.contains(\"{i}\") { val c = b }", "s: String", "\"0123\""),
    (False, "", "if s.contains(\"{i}\") { val c = b }", "s: String", "\"xyz\""),
    (True, "", "if s.contains(\"{i}\") { val c = b }", "s: String", "args[0].trim()"),
    (True, "", "if s.contains(\"{i}\") { val c = b }", "s: String", "args[0] + \"z\""),
    (True, "", "if s.contains(\"{i}\") { val c = b }", "s: String", "\"{args.len()}\""),
    (True, "", "if s.contains(\"{i}\") { val c = b }", "s: String", "args[0]"),
    (False, "", "if s.contains(\"b{i}\") { val c = b }", "s: String", "\"a{args.len()}\""),
    (False, "", "if s.contains(\"a{i}\") { val c = b }", "s: String", "args[0].upper()"),
    (False, "", "if s.starts_with(\" \".repeat(i + 1)) { val c = b }", "s: String", "args[0].trim()"),
    (True, "", "if s.len() > i { val c = b }", "s: String", "args[0]"),
]


def related(ironc, folder, k):
    race, before, turn, parameter, given = (RELATED + GIVEN_BY)[k]
    text = HEAD + "func work(b: W%s) {\n%s    for i in range(%d) parallel {\n%s    }\n}\nfunc main(args: [String]) { work(W(shared Page())%s) }\n" % (
        ", " + parameter if parameter else "", "    " + before + "\n" if before else "", TURNS,
        "".join("        " + line + "\n" for line in turn.split("\n")), ", " + given if given else "")
    path = os.path.join(folder, "related%d.iron" % k)
    with open(path, "w") as f:
        f.write(text)
    p = subprocess.run([ironc, "check", "--borrow-check=off", path], capture_output=True, text=True, timeout=120)
    codes = set(re.findall(r"error\[(E\d+)\]", p.stdout + p.stderr))
    if codes == ({"E0379"} if race else set()) and bool(codes) == (p.returncode != 0):
        return []
    return ["related: %s (%s): %s: %s" % (turn, given, "race" if race else "right", sorted(codes) or p.returncode)]


def loops(conditions, parameters):
    """One function for each: the program, and the line that each one starts at."""
    text, starts = HEAD, []
    for k, (c, p) in enumerate(zip(conditions, parameters)):
        starts.append(text.count("\n") + 1)
        text += "func work%d(b: W%s) {\n    for i in range(%d) parallel {\n        if %s { val c = b }\n    }\n}\n" % (k, ", " + p if p else "", TURNS, c)
    return text, starts


GIVEN = {"Int": "Int(Time.now_ms() % 9)", "Float": "OS.env_or(\"X\", \"\").to_float_or(0.5)", "String": "OS.env_or(\"X\", \"\")"}


def call_of(k, parameter):
    if not parameter:
        return "    work%d(W(shared Page()))\n" % k
    of = parameter.split(": ")[1]
    one = GIVEN[of.strip("[]")]
    return "    work%d(W(shared Page()), %s)\n" % (k, "[%s]" % ", ".join([one] * TURNS) if of[0] == "[" else one)


def refused(ironc, folder, name, conditions, parameters):
    text, starts = loops(conditions, parameters)
    text += "func main() {\n" + "".join(call_of(k, p) for k, p in enumerate(parameters)) + "}\n"
    path = os.path.join(folder, name + ".iron")
    with open(path, "w") as f:
        f.write(text)
    p = subprocess.run([ironc, "check", "--borrow-check=off", path], capture_output=True, text=True, timeout=250)
    out = p.stdout + p.stderr
    found = set()
    for code, line in re.findall(r"error\[(E\d+)\][^\n]*\n\s*--> [^\n]*?:(\d+):\d+", out):
        if code != "E0379":
            sys.exit("turn_library_matrix FAILED: another error\n" + out[:3000])
        found.add(max(k for k, s in enumerate(starts) if s <= int(line)))
    if bool(found) != (p.returncode != 0):
        sys.exit("turn_library_matrix FAILED: %d\n%s" % (p.returncode, out[:3000]))
    return found


def main():
    ironc = os.path.abspath(sys.argv[1])
    wrong = []
    with tempfile.TemporaryDirectory() as folder:
        text = HEAD + "func main() {\n" + "".join(
            "    for i in range(%d) { if %s { println(\"%d\") } }\n" % (TURNS, c, k) for k, c in enumerate(KNOWN)) + "}\n"
        path = os.path.join(folder, "asks.iron")
        with open(path, "w") as f:
            f.write(text)
        p = subprocess.run([ironc, "build", path, "-o", path[:-5]], capture_output=True, text=True, timeout=250)
        if p.returncode:
            sys.exit("turn_library_matrix FAILED: no build\n" + (p.stdout + p.stderr)[:3000])
        r = subprocess.run([path[:-5]], capture_output=True, text=True, timeout=60)
        if r.returncode:
            sys.exit("turn_library_matrix FAILED: %d\n%s" % (r.returncode, r.stderr[:3000]))
        said = r.stdout.split()
        races = [said.count(str(k)) > 1 for k in range(len(KNOWN))]
        found = refused(ironc, folder, "known", KNOWN, [""] * len(KNOWN))
        wrong += ["known: %s: %s" % (c, "race" if races[k] else "right") for k, c in enumerate(KNOWN) if races[k] != (k in found)]
        # (a few loops to a program: what it costs to check grows with the loops before)
        with concurrent.futures.ThreadPoolExecutor(AT_ONCE) as pool:
            parts = pool.map(lambda at: {at + k for k in refused(
                ironc, folder, "open%d" % at, [c for _, _, c in OPEN[at:at + EACH]], [p for _, p, _ in OPEN[at:at + EACH]])}, range(0, len(OPEN), EACH))
            found = set().union(*parts)
            wrong += sum(pool.map(lambda k: related(ironc, folder, k), range(len(RELATED + GIVEN_BY))), [])
        wrong += ["open: %s, %s: %s" % (p, c, "race" if race else "right") for k, (race, p, c) in enumerate(OPEN) if race != (k in found)]
    races += [race for race, _, _ in OPEN] + [r[0] for r in RELATED + GIVEN_BY]
    for w in wrong:
        print(w)
    print("turn_library_matrix %s: %d races, %d correct loops, %d wrong" % ("FAILED" if wrong else "OK", sum(races), len(races) - sum(races), len(wrong)))
    return 1 if wrong else 0


if __name__ == "__main__":
    sys.exit(main())
