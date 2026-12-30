"""Runs the programs of a suite that uses several processors.

bbench pins what it measures to one processor and compares every byte a
program prints. The programs of the scheduler suite use eight threads, and
print one line with their own measurements:

  RESULT workload=s2 runtime=iron threads=8 ... elapsed_ns=N ops=N p99_ns=N checksum=N

The time is the program's own, from the first task to the last, as in Blood's
run.sh of the suite: the start of the process and of its threads is outside.
The programs of the one billion row challenge print their answer instead, as
everybody's program for it does: the time is of the whole process, and every
byte is compared.

Instructions and cycles are of user mode, of the whole process with all its
threads.
"""
import ctypes
import hashlib
import os
import struct
import time

THREADS = 8
FIELDS = ("wall_ns", "user_ns", "sys_ns", "peak_rss_bytes", "instructions", "cycles", "p99_ns")
_PERF_EVENT_OPEN = 298     # x86-64
_CYCLES, _INSTRUCTIONS = 0, 1
# A processor with two kinds of cores counts each kind with a unit of its own.
_UNITS = [f"/sys/bus/event_source/devices/{kind}/type" for kind in ("cpu_core", "cpu_atom")]
libc = ctypes.CDLL(None, use_errno=True)


def _open_counter(event, unit, pid):
    """Counts from exec on, in every thread the process starts; user mode only."""
    a = bytearray(120)
    struct.pack_into("IIQ", a, 0, 0, len(a), unit << 32 | event)
    struct.pack_into("Q", a, 32, 1 | 2)             # with the times it was wanted and on
    disabled, inherit, exclude_kernel, exclude_hv, enable_on_exec = (1 << b for b in (0, 1, 5, 6, 12))
    struct.pack_into("Q", a, 40, disabled | inherit | exclude_kernel | exclude_hv | enable_on_exec)
    fd = libc.syscall(_PERF_EVENT_OPEN, (ctypes.c_char * len(a)).from_buffer(a), pid, -1, -1, 0)
    if fd < 0:
        raise OSError(ctypes.get_errno(), "the counters are not open to this user (perf_event_open)")
    return fd


def _read_counters(fds):
    """The count of one event over all the units. A thread is on one kind of
    core at a time, so the units share the time it was wanted; scaling each
    of them to all of that time would count the work once for every unit."""
    read = [struct.unpack("QQQ", os.read(fd, 24)) for fd in fds]
    for fd in fds:
        os.close(fd)
    on = sum(r[2] for r in read)
    return int(sum(r[0] for r in read) * max(r[1] for r in read) / on) if on else 0


def _cpu_list(path):
    """The processors of a list as the kernel writes it, 0-3,8."""
    with open(path) as f:
        ends = [part.split("-") for part in f.read().strip().split(",") if part]
    return [n for e in ends for n in range(int(e[0]), int(e[-1]) + 1)]


def processors(count):
    """`count` processors, one of each core, the performance cores first."""
    allowed, fast = os.sched_getaffinity(0), "/sys/devices/cpu_core/cpus"
    fast = _cpu_list(fast) if os.path.exists(fast) else []
    first = [n for n in sorted(allowed) if n == min(_cpu_list(f"/sys/devices/system/cpu/cpu{n}/topology/thread_siblings_list"))]
    order = sorted(first, key=lambda n: (n not in fast, n)) + sorted(allowed - set(first))
    if len(order) < count:
        raise RuntimeError(f"{count} processors are wanted and {len(order)} can be used")
    return order[:count]


def result(text):
    """The fields of the RESULT line, the last line a program prints."""
    line = text.strip().splitlines()[-1] if text.strip() else ""
    if not line.startswith("RESULT "):
        raise ValueError(f"no RESULT line: {text[-200:]!r}")
    return dict(part.split("=", 1) for part in line.split()[1:])


def same_work(fields):
    """What every program has to agree on. (How many ticks `steady` gets done
    in its time is what it measures.)"""
    if fields["workload"] == "steady":
        return ("steady",)
    return fields["workload"], fields["ops"], fields["checksum"]


def run(argv, environment, cwd, count=THREADS, answer=False):
    """One run: what it has to agree on with the others, and a sample of FIELDS.
    A program that prints its answer gets `count` processors to itself, for
    the ones that start a thread for each processor there is."""
    environment = {**environment, "BLOOD_THREADS": str(count), "GOMAXPROCS": str(count)}
    given = processors(count) if answer else None
    units = [int(open(p).read()) for p in _UNITS if os.path.exists(p)] or [0]
    go_read, go_write = os.pipe()
    out_read, out_write = os.pipe()
    pid = os.fork()
    if pid == 0:
        try:
            os.close(go_write)
            os.close(out_read)
            os.read(go_read, 1)
            os.dup2(out_write, 1)
            os.chdir(cwd)
            if given:
                os.sched_setaffinity(0, given)
            os.execve(argv[0], argv, environment)
        finally:
            os._exit(127)
    os.close(go_read)
    os.close(out_write)
    counters = {}
    try:
        counters = {e: [_open_counter(e, u, pid) for u in units] for e in (_INSTRUCTIONS, _CYCLES)}
        start = time.monotonic_ns()
        os.write(go_write, b"x")
    finally:
        os.close(go_write)
        with os.fdopen(out_read, "rb") as f:
            text = f.read()
        _, status, used = os.wait4(pid, 0)
        wall = time.monotonic_ns() - start
    if status:
        raise RuntimeError(f"{' '.join(argv)} ended with status {status}")
    counted = {e: _read_counters(fds) for e, fds in counters.items()}
    if answer:
        agreed, wall, p99 = (hashlib.sha256(text).hexdigest(), len(text)), wall, 0
    else:
        fields = result(text.decode())
        agreed, wall, p99 = same_work(fields), int(fields["elapsed_ns"]), int(fields["p99_ns"])
    return agreed, {"wall_ns": wall, "user_ns": int(used.ru_utime * 1e9), "sys_ns": int(used.ru_stime * 1e9),
                    "peak_rss_bytes": used.ru_maxrss * 1024, "instructions": counted[_INSTRUCTIONS], "cycles": counted[_CYCLES],
                    "p99_ns": p99}
