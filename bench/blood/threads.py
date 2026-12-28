"""Runs the programs of a suite that uses several processors.

bbench pins what it measures to one processor and compares every byte a
program prints. The programs of the scheduler suite use eight threads, and
print one line with their own measurements:

  RESULT workload=s2 runtime=iron threads=8 ... elapsed_ns=N ops=N p99_ns=N checksum=N

The time is the program's own, from the first task to the last, as in Blood's
run.sh of the suite: the start of the process and of its threads is outside.
Instructions and cycles are of user mode, of the whole process with all its
threads.
"""
import ctypes
import os
import struct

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


def run(argv, environment, cwd):
    """One run: the fields of its RESULT line and a sample of FIELDS."""
    environment = {**environment, "BLOOD_THREADS": str(THREADS), "GOMAXPROCS": str(THREADS)}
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
            os.execve(argv[0], argv, environment)
        finally:
            os._exit(127)
    os.close(go_read)
    os.close(out_write)
    counters = {}
    try:
        counters = {e: [_open_counter(e, u, pid) for u in units] for e in (_INSTRUCTIONS, _CYCLES)}
        os.write(go_write, b"x")
    finally:
        os.close(go_write)
        with os.fdopen(out_read) as f:
            text = f.read()
        _, status, used = os.wait4(pid, 0)
    if status:
        raise RuntimeError(f"{' '.join(argv)} ended with status {status}")
    fields = result(text)
    count = {e: _read_counters(fds) for e, fds in counters.items()}
    return fields, {"wall_ns": int(fields["elapsed_ns"]), "user_ns": int(used.ru_utime * 1e9), "sys_ns": int(used.ru_stime * 1e9),
                    "peak_rss_bytes": used.ru_maxrss * 1024, "instructions": count[_INSTRUCTIONS], "cycles": count[_CYCLES],
                    "p99_ns": int(fields["p99_ns"])}
