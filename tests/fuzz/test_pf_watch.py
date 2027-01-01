"""A worker and a grandchild must both end when the generator times out."""
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
from unittest.mock import patch

import pf_watch


def test_timeout():
    # Trigger the deadline only after a grandchild is holding the write
    # end open. EOF proves it ended, independent of scheduling speed.
    with tempfile.TemporaryDirectory() as d:
        fifo = str(Path(d, 'ready'))
        os.mkfifo(fifo)
        wait = subprocess.Popen.wait
        readers = []

        def deadline(proc, timeout=None):
            if timeout is None:
                return wait(proc)
            pipe = open(fifo, 'rb', buffering=0)
            readers.append(pipe)
            assert pipe.read(1) == b'!'
            raise subprocess.TimeoutExpired(proc.args, timeout)

        with patch.object(subprocess.Popen, 'wait', deadline):
            result = pf_watch.supervise([sys.executable, __file__, 'worker', fifo], 600)
        assert result == 124
        with readers[0] as pipe:
            assert pipe.read(1) == b''


if __name__ == '__main__':
    if len(sys.argv) == 1:
        result = subprocess.run([sys.executable, __file__, 'watch'], check=True,
                                stdout=subprocess.PIPE, text=True)
        assert 'active: borrow seed 37' in result.stdout, result.stdout
        assert pf_watch.supervise([sys.executable, '-c', 'exit(7)'], 600) == 7
    elif sys.argv[1] == 'watch':
        test_timeout()
    elif sys.argv[1] == 'worker':
        with pf_watch.active('borrow', 37):
            subprocess.run([sys.executable, __file__, 'hold', sys.argv[2]], check=True)
    else:
        with open(sys.argv[2], 'wb', buffering=0) as pipe:
            pipe.write(b'!')
            # A grandchild left behind reports a failure before leaving.
            signal.signal(signal.SIGALRM, lambda *_: None)
            signal.alarm(60)
            signal.pause()
            pipe.write(b'?')
