"""#1480: importing a module must not import the client into the module."""
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

CC = Path(sys.argv[1]).resolve()
ROOT = Path(__file__).resolve().parents[2]
LIB = ROOT / "src/stdlib"
ENV = dict(os.environ, IRON_STDLIB_WHOLE="1", IRON_ML_NO_PRUNE="1", IRON_OFFLINE="1")
FORMS = ("func %s() {}", "object %s { val probe: Int }", "var %s: Int = 17", "enum %s { Probe }")


def names():
    # Take a superset: every lower-case word in code, including destructured
    # and nested pattern bindings and member names. Include capitalized
    # bindings too. Never maintain a list of the names involved in a failure.
    source = "\n".join(p.read_text() for p in sorted(LIB.rglob("*.iron")))
    code = re.sub(r'"(?:[^"\\\n]|\\.)*"|//[^\n]*|--[^\n]*', ' ', source)
    words = set(re.findall(r'\b[a-z_]\w*', code))
    words.update(re.findall(r'\b([A-Z]\w*)\s*:', code))
    words.update(re.findall(r'\b(?:var|val|for)\s+([A-Z]\w*)', code))
    keywords = set(re.findall(r'{\s*"(\w+)",\s*IRON_TOK_', (ROOT / "src/lexer/lexer.c").read_text()))
    builtins = set("print println len min max clamp abs range assert read_file fill".split())
    helpers = {p.stem: set(re.findall(r'^(?:extern )?(?:func|object|enum|val|var) (\w+)',
                                     p.read_text(), re.M))
               for p in LIB.glob("*.iron")}
    helpers["builtins"] = builtins
    return words - keywords - {"_", "main"}, helpers


def invoke(path, text, cmd="check", env=ENV, error=None):
    path.write_text(text)
    p = subprocess.run([CC, cmd, path], cwd=path.parent, env=env, capture_output=True, text=True)
    if error is None:
        ok = p.returncode == 0
    else:
        ok = p.returncode == 1 and error in p.stderr
    if not ok:
        raise SystemExit(f"{cmd} {path.name} exited {p.returncode}\n{p.stderr[:3000]}")
    return p.stdout, p.stderr


def check_duplicates(file, program, form, names, helpers, errors):
    # Each generated declaration occupies one line after the fixture. If a
    # new helper is only visible with some imports, the useful name is the
    # one that did *not* get E0201 (#2075).
    lines = {int(n) for n in re.findall(
        r"error\[E0201\][^\n]*\n\s*--> [^\n]*client\.iron:(\d+):", errors)}
    for line, name in enumerate(names, program.count("\n") + 1):
        if line not in lines:
            owners = ", ".join(mod + ".iron" for mod, decls in helpers.items()
                               if mod != "builtins" and name in decls)
            raise SystemExit(f"{file} expected E0201 for `{form % name}` on line {line}. "
                             f"Check which imports bring {owners or file} into scope.")
    if errors.count("error[E0201]") != len(names) or "/stdlib/" in errors:
        raise SystemExit(errors[-1500:])


def test(work):
    words, helpers = names()
    if "idx" not in words or "json_validate_blocks" not in helpers["json"]:
        raise SystemExit("incomplete stdlib name inventory")
    print(f"{len(words)} names", flush=True)
    path = work / "client.iron"
    # raylib and json cannot be imported together. Check every body, even
    # those that are normally pruned, under every kind of client declaration.
    fixtures = ROOT / "tests/integration/borrow_stdlib"
    for file in ("all_modules.iron", "raylib.iron"):
        program = (fixtures / file).read_text()
        baseline = invoke(path, program)
        for form in FORMS:
            # Top-level declarations share a namespace. A second definition
            # is illegal, even for an unmarked stdlib function. Exercise these
            # names with the other imports as well as checking the rejection.
            # (tls.iron comes with http and websocket only; decimal.iron and
            # binary.iron, like compress, csv and the image module, have helpers that only a program importing them holds)
            excluded = {"raylib"} if file == "all_modules.iron" else {"json", "ml", "tls", "decimal", "binary", "compress", "csv", "image", "image_png", "image_jpeg", "image_webp"}
            # (so have time.iron and its zone table, which comes with time,
            # math.iron, sqlite.iron with its statements, and the engine of
            # regex)
            if file != "all_modules.iron":
                excluded = excluded | {"time", "time_zones", "math", "sqlite", "sqlite_sql"} | {k for k in helpers if k.startswith("regex")}
            reserved = set().union(*(v for k, v in helpers.items() if k not in excluded))
            duplicate = words & reserved
            if file == "raylib.iron" and form.startswith(("func", "var")):
                duplicate.update(words.intersection(re.findall(r'^\s+(\w+)\s*=\s*\d+',
                                                               (LIB / file).read_text(), re.M)))
            print(file, form, len(words - duplicate), flush=True)
            decls = "".join(form % n + "\n" for n in sorted(words - duplicate))
            if invoke(path, program + decls) != baseline:
                raise SystemExit(f"changed diagnostics for {file} with {form}")
            if duplicate:
                ordered = sorted(duplicate)
                invalid = "".join(form % n + "\n" for n in ordered)
                _, errors = invoke(path, program + invalid, error="E0201")
                check_duplicates(file, program, form, ordered, helpers, errors)
    program = '''import json
import math
func main() {
    println(Json.int(7).to_string())
    if Json.validate("[1,2,3]") and Math.sqrt(9.0) == 3.0 { println("ok") }
}
'''
    baseline, _ = invoke(path, program, "run")
    if baseline != "7\nok\n":
        raise SystemExit(f"unexpected baseline {baseline!r}")
    for form in FORMS:
        # (the top-level names of json, of math and of the prelude files that
        # declare any: a second definition is E0201, as checked above)
        usable = (words - helpers["json"] - helpers["math"] - helpers["list"] - helpers["concurrency"]
                  - helpers["result"] - helpers["string"] - helpers["filehandle"]
                  - helpers["int"] - helpers["float_text"] - helpers["builtins"])
        decls = "".join(form % n + "\n" for n in sorted(usable))
        if invoke(path, program + decls, "run")[0] != baseline:
            raise SystemExit(f"changed output with {form}")
    # Ordinary lookup, independently of shadow diagnostics. A broken
    # library reference cannot be supplied by a public client function.
    shutil.copytree(LIB, work / "stdlib")
    with (work / "stdlib/math.iron").open("a") as lib:
        lib.write("\nfunc scope_probe() -> Int { return client_only() }\n")
    invoke(path, "import math\npub func client_only() -> Int { return 7 }\nfunc main() {}\n",
           env=dict(ENV, IRON_LIB_DIR=str(work)), error="undefined identifier 'client_only'")
    # A concrete argument is visible inside its specialization.
    with (work / "stdlib/math.iron").open("w") as lib:
        lib.write("func scope_first[T](xs: [T]) -> T { return xs[0] }\n")
    invoke(path, """import math
object ClientItem { val x: Int }
func main() { val item = scope_first([ClientItem(7)]) }
""", env=dict(ENV, IRON_LIB_DIR=str(work)))
    # A real shadow in the same program remains an error.
    invoke(path, """enum E { Ok(Int) }
func idx() {}
func main() { match E.Ok(1) { E.Ok(idx) -> println("{idx}") } }
""", error="E0227")


with tempfile.TemporaryDirectory() as temp:
    test(Path(temp))
print("stdlib_scope OK")
