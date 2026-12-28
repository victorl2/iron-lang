"""scripts/ci/mysql_server.sh: a MySQL server of one CI job's own (#1726).

Always: the server is started with libeatmydata preloaded, the durability
flags, on no fixed port, with the arguments the runners need; without the
library `start` fails before it creates anything unless
IRON_MYSQL_ALLOW_SYNCS=1; without a mysqld the script says so with exit 77.

With a real mysqld (IRON_MYSQLD, PATH or /usr/sbin/mysqld), a libeatmydata
(IRON_EATMYDATA_LIB or the system's) and a C compiler: two servers started
at once get their own ports and directories, both answer, stdout is the two
lines for $GITHUB_ENV, and `stop` ends the server and removes its
directory. Behind them tests/ci/count_sync.c counts the disk syncs that
reach it: none may (the flags alone leave syncs, #1726), and a server
started with IRON_MYSQL_ALLOW_SYNCS=1 and no library must make some, which
shows the counter sees them. Without a mysqld, library or compiler that
part is skipped and the test exits 77 after the first part passed.

Usage: test_mysql_server.py REPO_ROOT"""
import os
from pathlib import Path
import shutil
import socket
import subprocess
import sys
import tempfile
import time

BASH = shutil.which("bash")
SCRIPT = Path(sys.argv[1]).resolve() / "scripts" / "ci" / "mysql_server.sh"
failures = []

DURABILITY = ["--innodb-flush-log-at-trx-commit=0", "--sync-binlog=0",
              "--skip-log-bin", "--innodb-doublewrite=OFF",
              "--innodb-flush-method=nosync"]


def run(*args, env=None, timeout=60):
    return subprocess.run([BASH, str(SCRIPT), *map(str, args)],
                          env=env if env is not None else os.environ,
                          capture_output=True, text=True, timeout=timeout)


def expect(name, ok, detail=""):
    if not ok:
        failures.append(f"{name}: {detail}")


def stub(root, version):
    p = root / f"mysqld-{version}"
    p.write_text("#!/bin/sh\n"
                 f'[ "$1" = --version ] && echo "{p}  Ver {version} for Linux on x86_64"\n'
                 "exit 0\n")
    p.chmod(0o755)
    return p


def clean_env(**over):
    """The environment without a library choice of the caller's."""
    env = dict(os.environ)
    for k in ("IRON_EATMYDATA_LIB", "IRON_EATMYDATA_SEARCH", "IRON_MYSQL_ALLOW_SYNCS", "LD_PRELOAD"):
        env.pop(k, None)
    env.update(over)
    return env


with tempfile.TemporaryDirectory() as d:
    root = Path(d)
    lib = root / "lib" / "libeatmydata.so.1"
    lib.parent.mkdir()
    lib.write_bytes(b"")
    nolib = root / "nolib"
    nolib.mkdir()
    for version, native in (("8.0.46", False), ("8.4.3", True), ("9.1.0", True)):
        env = clean_env(IRON_MYSQLD=str(stub(root, version)), IRON_EATMYDATA_LIB=str(lib),
                        IRON_MYSQLD_EXTRA_ARGS="--extra-one --extra-two")
        r = run("command", root / "srv", env=env)
        args = r.stdout.split("\n")
        expect(f"command {version} exit", r.returncode == 0, r.stderr)
        expect(f"command {version}: the library is preloaded", args[0] == f"LD_PRELOAD={lib}", r.stdout)
        for a in DURABILITY + ["--no-defaults", "--secure-file-priv=NULL",
                               "--bind-address=127.0.0.1", "--mysqlx=OFF",
                               f"--datadir={root}/srv/data"]:
            expect(f"command {version} has {a}", a in args, r.stdout)
        expect(f"command {version}: no fixed port",
               not any(a.startswith("--port=3306") for a in args), r.stdout)
        expect(f"command {version}: native password {native}",
               ("--mysql-native-password=ON" in args) == native, r.stdout)
        expect(f"command {version}: extra arguments split and last",
               args[-3:-1] == ["--extra-one", "--extra-two"], r.stdout)
        expect(f"command {version}: --user=root only as root",
               ("--user=root" in args) == (os.getuid() == 0), r.stdout)
    m = str(stub(root, "8.0.46"))
    # The library first, a caller's preload after it.
    r = run("command", root / "srv", env=clean_env(IRON_MYSQLD=m, IRON_EATMYDATA_LIB=str(lib), LD_PRELOAD="/x/y.so"))
    expect("library before the caller's preload", r.stdout.split("\n")[0] == f"LD_PRELOAD={lib} /x/y.so", r.stdout)
    # Found where a package puts it: <search>/<triplet>/libeatmydata.so.1.
    found = root / "search" / "x86_64-linux-gnu" / "libeatmydata.so.1"
    found.parent.mkdir(parents=True)
    found.write_bytes(b"")
    r = run("command", root / "srv", env=clean_env(IRON_MYSQLD=m, IRON_EATMYDATA_SEARCH=str(root / "search")))
    expect("library found in the search root", r.stdout.split("\n")[0] == f"LD_PRELOAD={found}", r.stdout + r.stderr)
    r = run("command", root / "srv", env=clean_env(IRON_MYSQLD=m, IRON_EATMYDATA_LIB=str(root / "missing.so")))
    expect("IRON_EATMYDATA_LIB that is no file: exit 1", r.returncode == 1 and "not a file" in r.stderr,
           f"{r.returncode} {r.stderr}")
    # No library: start fails before it creates anything, and says why.
    for action in ("start", "command"):
        r = run(action, root / "srv", env=clean_env(IRON_MYSQLD=m, IRON_EATMYDATA_SEARCH=str(nolib)))
        expect(f"{action} without the library: exit 1", r.returncode == 1, f"{r.returncode} {r.stderr}")
        expect(f"{action} without the library: says so", "no libeatmydata" in r.stderr
               and "IRON_MYSQL_ALLOW_SYNCS=1" in r.stderr, r.stderr)
        expect(f"{action} without the library: stdout empty", r.stdout == "", r.stdout)
    expect("start without the library: no directory", not (root / "srv").exists())
    r = run("command", root / "srv", env=clean_env(IRON_MYSQLD=m, IRON_EATMYDATA_SEARCH=str(nolib),
                                                   IRON_MYSQL_ALLOW_SYNCS="1"))
    expect("IRON_MYSQL_ALLOW_SYNCS=1 without the library: runs", r.returncode == 0, r.stderr)
    expect("IRON_MYSQL_ALLOW_SYNCS=1 without the library: nothing preloaded",
           r.stdout.split("\n")[0] == "LD_PRELOAD=", r.stdout)
    expect("IRON_MYSQL_ALLOW_SYNCS=1 without the library: warns", "WITH disk syncs" in r.stderr, r.stderr)
    # No mysqld anywhere: 77 with one line on stderr.
    env = dict(os.environ, PATH=str(root / "empty"))
    env.pop("IRON_MYSQLD", None)
    if not Path("/usr/sbin/mysqld").exists():
        r = run("command", root / "srv", env=env)
        expect("no mysqld: exit 77", r.returncode == 77, f"{r.returncode} {r.stderr}")
        expect("no mysqld: says so", "no mysqld" in r.stderr, r.stderr)
    r = run("start", root / ("x" * 100), env=clean_env(IRON_MYSQLD=str(stub(root, "8.0.1")), IRON_EATMYDATA_LIB=str(lib)))
    expect("too long a directory is refused", r.returncode == 2 and "too long" in r.stderr,
           f"{r.returncode} {r.stderr}")
    # mysqld removes its pid file and then goes on ending: stop waits for the
    # process, not for the file, before it removes the directory.
    ending = root / "ending"
    ending.mkdir()
    server = subprocess.Popen([sys.executable, "-c", """
import os, signal, sys, time
def end(*_):
    os.remove(sys.argv[1])
    time.sleep(1.5)
    os._exit(0 if os.path.isdir(os.path.dirname(sys.argv[1])) else 3)
signal.signal(signal.SIGTERM, end)
with open(sys.argv[1] + ".new", "w") as f:
    f.write(str(os.getpid()))
os.rename(sys.argv[1] + ".new", sys.argv[1])
while True:
    time.sleep(0.05)
""", str(ending / "mysqld.pid")])
    deadline = time.monotonic() + 30
    while not (ending / "mysqld.pid").exists() and time.monotonic() < deadline:
        time.sleep(0.02)
    r = run("stop", ending)
    expect("stop of a server that removes its pid file first", r.returncode == 0, r.stderr)
    expect("the directory is there until the server has ended", server.wait(timeout=30) == 0,
           "it was removed under the running server")
    expect("stop removes the directory of that server", not ending.exists())
    r = run("stop", root / "never-started")
    expect("stop without a server", r.returncode == 0, r.stderr)

if failures:
    print("\n".join(failures))
    sys.exit(1)


def real_mysqld():
    m = os.environ.get("IRON_MYSQLD")
    if m:
        return m if os.access(m, os.X_OK) else None
    return shutil.which("mysqld") or ("/usr/sbin/mysqld" if os.access("/usr/sbin/mysqld", os.X_OK) else None)


def real_eatmydata():
    lib = os.environ.get("IRON_EATMYDATA_LIB")
    if lib:
        return lib if os.path.isfile(lib) else None
    found = sorted(Path("/usr/lib").glob("*/libeatmydata.so*")) + sorted(Path("/usr/lib").glob("libeatmydata.so*"))
    return str(found[0]) if found else None


CC = shutil.which("cc") or shutil.which("gcc") or shutil.which("clang")
missing = [what for what, have in (("mysqld", real_mysqld()), ("libeatmydata", real_eatmydata()),
                                   ("a C compiler", CC)) if have is None]
if missing:
    print(f"SKIP: no {', '.join(missing)}; only the arguments were checked (mysql_server OK so far)")
    sys.exit(77)

# Short directories: the socket path holds at most 107 bytes.
base = Path(tempfile.mkdtemp(prefix="ims", dir=os.environ.get("TMPDIR", "/tmp")))
dirs = [base / "a", base / "b"]
counter = base / "count_sync.so"
cc = subprocess.run([CC, "-shared", "-fPIC", "-O1", "-o", str(counter),
                     str(SCRIPT.parent.parent.parent / "tests" / "ci" / "count_sync.c")],
                    capture_output=True, text=True, timeout=120)
if cc.returncode != 0:
    print(f"count_sync.c did not build:\n{cc.stderr}")
    sys.exit(1)


# Ubuntu's AppArmor profile of /usr/sbin/mysqld lets the server read and
# write under /tmp but map no code from there, so the loader leaves the
# counter out and the server runs uncounted (#3210). The profile goes by
# path: a copy of the binary runs without it. A copy looks for its messages
# beside itself, so it is told where they are.
server = {}
if not os.environ.get("IRON_MYSQLD"):
    installed = Path(real_mysqld()).resolve()
    copy = base / "mysqld"
    shutil.copy2(installed, copy)
    server = {"IRON_MYSQLD": str(copy),
              "IRON_MYSQLD_EXTRA_ARGS": f"--basedir={installed.parent.parent} "
                                        + os.environ.get("IRON_MYSQLD_EXTRA_ARGS", "")}


def counted(name):
    p = base / name
    return p.stat().st_size if p.exists() else 0


def with_counter(name, **over):
    env = dict(os.environ, IRON_SYNC_COUNT_FILE=str(base / name), **server, **over)
    env["LD_PRELOAD"] = str(counter) + (" " + os.environ["LD_PRELOAD"] if os.environ.get("LD_PRELOAD") else "")
    return env


try:
    procs = [subprocess.Popen([BASH, str(SCRIPT), "start", str(p)], stdout=subprocess.PIPE,
                              stderr=subprocess.PIPE, text=True, env=with_counter(f"syncs-{p.name}"))
             for p in dirs]
    outs = []
    for p in procs:
        out, err = p.communicate(timeout=600)
        expect("start exit", p.returncode == 0, err[-3000:])
        outs.append(out)
    ports = []
    for out, dr in zip(outs, dirs):
        lines = out.splitlines()
        expect("stdout is two lines", len(lines) == 2, out)
        if len(lines) != 2:
            continue
        url, ca = lines
        expect("url line", url.startswith("IRON_MYSQL_URL=mysql://root:ironci@127.0.0.1:")
               and url.endswith("/iron_test"), url)
        expect("ca line", ca == f"IRON_MYSQL_CA={dr}/data/ca.pem", ca)
        expect("ca.pem exists", (dr / "data" / "ca.pem").is_file(), ca)
        port = int(url.rsplit(":", 1)[1].split("/")[0])
        ports.append(port)
        try:
            socket.create_connection(("127.0.0.1", port), timeout=10).close()
        except OSError as e:
            expect(f"connect to {port}", False, repr(e))
    expect("two servers, two ports", len(set(ports)) == 2, ports)
    pids = [int((dr / "mysqld.pid").read_text()) for dr in dirs if (dr / "mysqld.pid").exists()]
    for dr in dirs:
        r = run("stop", dr, timeout=120)
        expect("stop exit", r.returncode == 0, r.stderr)
        expect("stop removes the directory", not dr.exists(), str(dr))
        r = run("stop", dr)
        expect("second stop exit", r.returncode == 0, r.stderr)

    def running(pid):
        try:
            state = Path(f"/proc/{pid}/status").read_text()
        except OSError:
            return False
        # Where PID 1 does not reap, a stopped server stays as a zombie.
        return not any(l.startswith("State:") and l.split()[1] in ("Z", "X")
                       for l in state.splitlines())
    for pid in pids:
        expect(f"mysqld {pid} ended", not running(pid))
    for port in ports:
        try:
            socket.create_connection(("127.0.0.1", port), timeout=2).close()
            expect(f"port {port} closed after stop", False)
        except OSError:
            pass
    for dr in dirs:
        expect(f"no disk sync reached the counter behind libeatmydata ({dr.name})",
               counted(f"syncs-{dr.name}") == 0, f"{counted(f'syncs-{dr.name}')} syncs")
    # The counter sees mysqld's syncs: a server without the library.
    synced = base / "c"
    dirs.append(synced)
    env = with_counter("syncs-c", IRON_MYSQL_ALLOW_SYNCS="1", IRON_EATMYDATA_SEARCH=str(base / "none"))
    env.pop("IRON_EATMYDATA_LIB", None)
    r_start = run("start", synced, env=env, timeout=900)
    expect("start with IRON_MYSQL_ALLOW_SYNCS=1", r_start.returncode == 0, r_start.stderr[-3000:])
    expect("start with IRON_MYSQL_ALLOW_SYNCS=1 warns", "WITH disk syncs" in r_start.stderr, r_start.stderr[-3000:])
    r = run("stop", synced, timeout=120)
    expect("stop of the server with syncs", r.returncode == 0, r.stderr)
    expect("the counter saw the syncs of a server without the library", counted("syncs-c") > 0,
           f"0 syncs\n{r_start.stderr[-3000:]}")
finally:
    for dr in dirs:
        if dr.exists():
            run("stop", dr, timeout=120)
    shutil.rmtree(base, ignore_errors=True)

if failures:
    print("\n".join(failures))
    sys.exit(1)
print("mysql_server OK")
