"""Keep a generated test and its descendants inside the CTest limit (#2457)."""
from contextlib import contextmanager
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile


def end_group(process):
    try:
        os.killpg(process.pid, signal.SIGKILL)
    except ProcessLookupError:
        pass


def timed_run(cmd, *, timeout, **options):
    # Inside a watched test, stay in the test group. A new session here
    # would let the program survive the test's deadline. Outside CTest,
    # give the individual command its own group instead.
    if os.name != 'posix' or 'PF_ACTIVE_DIR' in os.environ:
        return subprocess.run(cmd, capture_output=True, timeout=timeout, **options)
    with subprocess.Popen(cmd, start_new_session=True, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, **options) as p:
        try:
            out, err = p.communicate(timeout=timeout)
        except BaseException:
            end_group(p)
            raise
        return subprocess.CompletedProcess(cmd, p.returncode, out, err)


@contextmanager
def active(area, seed):
    directory = os.environ.get('PF_ACTIVE_DIR')
    if not directory:
        yield
        return
    marker = Path(directory, str(os.getpid()))
    marker.write_text(f'{area} seed {seed}', encoding='utf-8')
    try:
        yield
    finally:
        marker.unlink()


def supervise(cmd, limit):
    # The only process that holds CTest's output pipe is the supervisor.
    # This also covers the process pool and the compiler, linker and
    # runtime setup, which can hang before any program has run.
    env = os.environ.copy()
    env.pop('PF_CTEST_TIMEOUT', None)
    with tempfile.TemporaryDirectory(prefix='prog-fuzz-') as directory:
        env['PF_ACTIVE_DIR'] = directory
        with tempfile.TemporaryFile() as log:
            p = subprocess.Popen(cmd, env=env, start_new_session=True,
                                 stdout=log, stderr=subprocess.STDOUT)
            try:
                # Leave room to reap the child and print the active seeds.
                result = p.wait(timeout=max(1, limit - 2))
            except subprocess.TimeoutExpired:
                result = 124
            finally:
                # Also catch a grandchild left behind by an earlier timeout.
                end_group(p)
                p.wait()
            log.seek(0)
            for line in log:
                sys.stdout.buffer.write(line)
            sys.stdout.flush()
        if result == 124:
            pending = [m.read_text(encoding='utf-8') for m in Path(directory).iterdir()]
            print('prog_fuzz timed out:', ' '.join(cmd), flush=True)
            print('active:', ', '.join(sorted(pending)) or 'setup or shutdown', flush=True)
        return result
