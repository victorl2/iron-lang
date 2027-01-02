"""Which types of the standard library two threads may share (manual 6.9.8),
when what their methods change is in C and not in a field (#4177).

Such a type holds a number (`handle`, `fd`, `raw`, `map`, `_data`), so its
fields say nothing of what is written. One that two threads may use at once is
declared `threadsafe object`, and is shared freely; every other counts as
written, like an object with a `var` field.

ANSWER names every type of src/stdlib/*.iron that holds such a number. A type
that is missing from it fails the test: read its C code, run two threads on one
value under the thread sanitizer (tests/integration/borrow_accept/thread_native_*.iron
do that for the types declared `threadsafe`), and write the answer down. The
answer is then checked in every shape of SHAPES, by `on` and `strict`.

    native_state_matrix.py IRONC STDLIB_DIR
"""
import concurrent.futures
import glob
import os
import re
import subprocess
import sys
import tempfile

SAFE, WRITTEN, BY_METHOD = "safe", "written", "by method"

# type that holds the number: (answer, how a program names it, module)
# None: a program cannot hold one of its own.
ANSWER = {
    "CompressReader": (SAFE, "CompressReader", "compress"),
    "CompressWriter": (SAFE, "CompressWriter", "compress"),
    "FileHandle": (SAFE, "FileHandle", "filehandle"),
    "MappedFile": (SAFE, "MappedFile", "io"),
    "TcpSocket": (SAFE, "TcpSocket", "net"),
    "TcpListener": (SAFE, "TcpListener", "net"),
    "UdpSocket": (SAFE, "UdpSocket", "net"),
    "NetPollerCore": (SAFE, "NetPoller", "net"),
    "HttpServer": (SAFE, "HttpServer", "http"),
    "HttpConnection": (SAFE, "HttpConnection", "http"),
    "HttpsServer": (SAFE, "HttpsServer", "http"),
    "HttpsConnection": (SAFE, "HttpsConnection", "http"),
    "HttpsPendingConnection": (SAFE, "HttpsPendingConnection", "http"),
    "HttpClient": (SAFE, "HttpClient", "http"),
    "HttpPollerCore": (SAFE, "HttpPoller", "http"),
    "WebSocket": (SAFE, "WebSocket", "websocket"),
    "MysqlPool": (SAFE, "MysqlPool", "mysql"),
    "MysqlConn": (WRITTEN, "MysqlConn", "mysql"),
    "MysqlStmt": (WRITTEN, "MysqlStmt", "mysql"),
    "MysqlResult": (WRITTEN, "MysqlResult", "mysql"),
    "Hasher": (WRITTEN, "Hasher", "crypto"),
    "JsonBuffer": (WRITTEN, "JsonWriter", "json"),
    # Its draw methods write the pixels in place, through a shared handle too.
    "Image": (WRITTEN, "Image", "raylib"),
    "Wave": (SAFE, "Wave", "raylib"),
    "Sound": (SAFE, "Sound", "raylib"),
    "Music": (SAFE, "Music", "raylib"),
    "AudioStream": (SAFE, "AudioStream", "raylib"),
    # These belong to the thread of the window.
    "Texture": (WRITTEN, "Texture", "raylib"),
    "Font": (WRITTEN, "Font", "raylib"),
    "Mesh": (WRITTEN, "Mesh", "raylib"),
    "Shader": (WRITTEN, "Shader", "raylib"),
    "Material": (WRITTEN, "Material", "raylib"),
    "Model": (WRITTEN, "Model", "raylib"),
    "ModelSkeleton": (WRITTEN, None, "raylib"),
    "ModelAnimation": (WRITTEN, "ModelAnimation", "raylib"),
    "MlGeneratorOwner": (WRITTEN, "MlGenerator", "ml"),
    "MlSamplerOwner": (WRITTEN, "MlSampler", "ml"),
    "MlOptimizerOwner": (WRITTEN, "MlOptimizer", "ml"),
    "MlSchedulerOwner": (WRITTEN, "MlScheduler", "ml"),
    "MlGradScalerOwner": (WRITTEN, "MlGradScaler", "ml"),
    "MlOutputArchiveOwner": (WRITTEN, "MlOutputArchive", "ml"),
    "MlInputArchiveOwner": (WRITTEN, "MlInputArchive", "ml"),
    # Registering and removing a hook takes a lock in the bridge; the rest reads.
    "MlNodeOwner": (SAFE, "MlNode", "ml"),
    "MlIValueOwner": (WRITTEN, "MlIValue", "ml"),
    "MlScriptModuleOwner": (WRITTEN, "MlScriptModule", "ml"),
    # Written by some methods only (#4184); tasks that compute stay accepted.
    "MlTensorOwner": (BY_METHOD, "Tensor", "ml"),
    "MlModuleOwner": (BY_METHOD, "MlModule", "ml"),
    # Of the thread that made them, or lent for one call.
    "MlAutogradContext": (WRITTEN, None, "ml"),
    "MlNoGradGuard": (WRITTEN, None, "ml"),
    "MlGradModeGuard": (WRITTEN, None, "ml"),
    "MlInferenceModeGuard": (WRITTEN, None, "ml"),
    "MlAnomalyGuard": (WRITTEN, None, "ml"),
    "MlAutocastGuard": (WRITTEN, None, "ml"),
}

# The library's own locks and what carries tasks (iron_sync_type).
SYNC = {"AtomicCell", "Pool", "TaskGroup"}

# Hold the number in a part: Sound in its AudioStream.
IN_A_PART = {"Sound"}

# (name, type of the field; None: the handle is to the type itself)
SHAPES = [
    ("alone", None),
    ("field", "%s"),
    ("optional", "%s?"),
    ("handle", "shared %s"),
    ("list", "[%s]"),
    ("map", "Map[String, %s]"),
]


def native_types(stdlib):
    """{type: declared threadsafe} of the objects that hold a native number."""
    found = {}
    for path in sorted(glob.glob(os.path.join(stdlib, "*.iron"))):
        with open(path, encoding="utf-8") as f:
            lines = f.read().split("\n")
        for i, line in enumerate(lines):
            m = re.match(r"((?:pub |threadsafe |nocopy )*)object (\w+)[^{]*\{(?!\})", line)
            if not m:
                continue
            for body in lines[i + 1:]:
                if body.startswith("}"):
                    break
                if re.match(r"    (?:pub )?val (?:_\w+|handle|fd|raw|map): Int\b(?!\d)", body):
                    found[m[2]] = "threadsafe" in m[1]
                    break
    return found


def cell(tag, name, kind):
    """A function both threads of which use one shared object."""
    if kind is None:
        return (f"func {tag}(h: shared {name}) {{\n"
                f"    val t = spawn(\"w\") {{\n        val a = h.copy()\n        return 0\n    }}\n"
                f"    val b = h.copy()\n    println(\"{{await t}}\")\n}}\n")
    return (f"object Hold_{tag} {{\n    val x: {kind % name}\n    val n: Int\n}}\n"
            f"func {tag}(h: shared Hold_{tag}) {{\n"
            f"    val t = spawn(\"w\") {{\n        val a = h.copy()\n        return 0\n    }}\n"
            f"    val b = h.copy()\n    println(\"{{await t}}\")\n}}\n")


def check(job):
    ironc, work, module, text, mode = job
    path = os.path.join(work, f"{module}_{mode}.iron")
    with open(path, "w", encoding="utf-8") as f:
        f.write(text)
    run = subprocess.run([ironc, "check", "--borrow-check=" + mode, path], capture_output=True, text=True, timeout=240)
    out = run.stdout + run.stderr
    errors = re.findall(r"^error\[(E\d+)\]: (.*)\n\s*--> [^:\n]+:(\d+)", out, re.M)
    return module, mode, errors, run.returncode, out


def main():
    ironc, stdlib = os.path.abspath(sys.argv[1]), sys.argv[2]
    bad = []
    found = native_types(stdlib)
    for name in sorted(set(found) - set(ANSWER) - SYNC):
        bad.append(f"{name} holds a native number and has no answer in ANSWER: see the head of this file")
    for name in sorted(set(ANSWER) - set(found) - IN_A_PART):
        bad.append(f"{name} is in ANSWER and not in the library")
    for name, (answer, _, _) in ANSWER.items():
        if name in found and found[name] != (answer == SAFE):
            bad.append(f"{name}: declared {'' if found[name] else 'not '}`threadsafe`, and ANSWER says {answer}")

    texts, places = {}, {}
    for name, (answer, spelled, module) in ANSWER.items():
        if not spelled:
            continue
        text = texts.setdefault(module, [f"import {module}\n"])
        for shape, kind in SHAPES:
            tag = f"{spelled.lower()}_{shape}"
            body = cell(tag, spelled, kind)
            first = "".join(text).count("\n") + 1
            text.append(body)
            # Only a list, a map or a set of tensors counts by its type.
            race = answer == WRITTEN or (answer == BY_METHOD and shape in ("list", "map"))
            places.setdefault(module, []).append((first, first + body.count("\n"), tag, race))
    cells = 0
    with tempfile.TemporaryDirectory() as work, concurrent.futures.ThreadPoolExecutor(2) as pool:
        jobs = [(ironc, work, m, "".join(t) + "func main() {}\n", mode) for m, t in texts.items() for mode in ("on", "strict")]
        for module, mode, errors, code, out in pool.map(check, jobs):
            for c, msg, line in errors:
                if not any(first <= int(line) < end for first, end, _, _ in places[module]):
                    bad.append(f"{module} [{mode}]: line {line}: {c}: {msg}")
            if code != (1 if any(race for _, _, _, race in places[module]) else 0):
                bad.append(f"{module} [{mode}]: ironc ended with {code}\n{out[-2000:]}")
            for first, end, tag, race in places[module]:
                cells += 1
                here = [(c, msg) for c, msg, line in errors if first <= int(line) < end]
                got = [c for c, _ in here]
                if any(c != "E0379" for c in got) or bool(got) != race:
                    bad.append(f"{tag} [{mode}]: expected {'E0379' if race else 'no error'}, got {here or 'none'}")
    if bad:
        print("\n".join(bad))
        print(f"native_state_matrix FAILED: {len(bad)}")
        return 1
    print(f"native_state_matrix OK: {len(ANSWER)} types, {cells} cells")
    return 0


if __name__ == "__main__":
    sys.exit(main())
