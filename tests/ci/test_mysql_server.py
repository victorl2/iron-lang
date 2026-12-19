"""scripts/ci/mysql_server.sh: a MySQL server of one CI job's own (#1726).

Always: the server is started without disk syncs, on no fixed port, with
the arguments the runners need; without a mysqld the script says so with
exit 77. With a real mysqld (IRON_MYSQLD, PATH or /usr/sbin/mysqld): two
servers started at once get their own ports and directories, both answer,
stdout is the two lines for $GITHUB_ENV, and `stop` ends the server and
removes its directory. Without one that part is skipped and the test exits
77 after the first part passed.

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


with tempfile.TemporaryDirectory() as d:
    root = Path(d)
    for version, native in (("8.0.46", False), ("8.4.3", True), ("9.1.0", True)):
        env = dict(os.environ, IRON_MYSQLD=str(stub(root, version)),
                   IRON_MYSQLD_EXTRA_ARGS="--extra-one --extra-two")
        r = run("command", root / "srv", env=env)
        args = r.stdout.split("\n")
        expect(f"command {version} exit", r.returncode == 0, r.stderr)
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
    # No mysqld anywhere: 77 with one line on stderr.
    env = dict(os.environ, PATH=str(root / "empty"))
    env.pop("IRON_MYSQLD", None)
    if not Path("/usr/sbin/mysqld").exists():
        r = run("command", root / "srv", env=env)
        expect("no mysqld: exit 77", r.returncode == 77, f"{r.returncode} {r.stderr}")
        expect("no mysqld: says so", "no mysqld" in r.stderr, r.stderr)
    r = run("start", root / ("x" * 100), env=dict(os.environ, IRON_MYSQLD=str(stub(root, "8.0.1"))))
    expect("too long a directory is refused", r.returncode == 2 and "too long" in r.stderr,
           f"{r.returncode} {r.stderr}")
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


if real_mysqld() is None:
    print("SKIP: no mysqld; only the arguments were checked (mysql_server OK so far)")
    sys.exit(77)

# Short directories: the socket path holds at most 107 bytes.
base = Path(tempfile.mkdtemp(prefix="ims", dir=os.environ.get("TMPDIR", "/tmp")))
dirs = [base / "a", base / "b"]
try:
    procs = [subprocess.Popen([BASH, str(SCRIPT), "start", str(p)], stdout=subprocess.PIPE,
                              stderr=subprocess.PIPE, text=True) for p in dirs]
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
finally:
    for dr in dirs:
        if dr.exists():
            run("stop", dr, timeout=120)
    shutil.rmtree(base, ignore_errors=True)

if failures:
    print("\n".join(failures))
    sys.exit(1)
print("mysql_server OK")
