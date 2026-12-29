"""image_checks.py: what image_ops.py, jpeg_ops.py and webp_ops.py have in common: the
program they run (image_tool.iron) and the count of what they compared."""
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
checks = 0
failures = []


def option(name, default):
    for a in sys.argv[2:]:
        if a.startswith(f"--{name}="):
            return a.split("=", 1)[1]
    return default


def check(ok, what):
    global checks
    checks += 1
    if not ok:
        failures.append(what)
        print("FAIL", what, flush=True)
        if len(failures) > 20:
            sys.exit(1)


class Tool:
    def __init__(self, ironc, scratch):
        self.path = os.path.join(scratch, "image_tool")
        self.input, self.output = os.path.join(scratch, "in"), os.path.join(scratch, "out")
        env = dict(os.environ)
        if "--sanitize" in sys.argv:
            env["IRON_CFLAGS"] = "-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer"
        cmd = [ironc, "build", os.path.join(HERE, "image_tool.iron"), "-o", self.path] + option("flags", "").split()
        r = subprocess.run(cmd, env=env, capture_output=True, text=True)
        # (--simd=off warns about lookups that need a loop.)
        if r.returncode or "warning" in r.stderr + r.stdout and not option("flags", ""):
            sys.exit(f"build failed:\n{r.stdout}{r.stderr}")

    def run(self, op, data, under=(), **settings):
        with open(self.input, "wb") as f:
            f.write(data)
        env = dict(os.environ, IM_OP=op, IM_IN=self.input, IM_OUT=self.output,
                   **{f"IM_{k.upper()}": str(v) for k, v in settings.items()})
        r = subprocess.run([*under, self.path], env=env, capture_output=True, text=True)
        if r.returncode:
            return f"stopped {r.returncode}: {r.stderr[-1500:]}"
        return r.stdout.strip()

    def pixels(self):
        with open(self.output, "rb") as f:
            return f.read()


def summary(name):
    if failures:
        sys.exit(f"{len(failures)} of {checks} checks failed")
    print(f"{name} OK: {checks} checks")
