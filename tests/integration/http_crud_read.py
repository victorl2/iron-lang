"""Only a clean EOF completes the http_crud clients' reply."""
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import unittest


MAIN = """
func main() {
    val complete = http_request("GET", "/", "")
    println("complete={body_of(complete)}")
    val partial = http_request("GET", "/", "")
    println("partial={partial.byte_len()}")
}
"""


class ClientTest(unittest.TestCase):
    def test_read(self):
        for client in ("client.iron", "client_verify.iron"):
            with self.subTest(client=client), tempfile.TemporaryDirectory() as tmp, \
                    socket.socket() as listener:
                listener.bind(("127.0.0.1", 0))
                listener.listen()
                listener.settimeout(30)
                # Keep the client's request function and real socket timeout.
                code = (examples / client).read_text().split("func main()")[0]
                port = listener.getsockname()[1]
                source = Path(tmp) / client
                source.write_text(code.replace("g_port = 8471", f"g_port = {port}") + MAIN)
                exe = Path(tmp) / "client"
                subprocess.run([ironc, "build", source, "-o", exe], cwd=tmp, check=True)
                proc = subprocess.Popen([exe], cwd=tmp, text=True, stdout=subprocess.PIPE)
                try:
                    for complete in (True, False):
                        with listener.accept()[0] as conn:
                            conn.settimeout(30)
                            request = b""
                            while b"\r\n\r\n" not in request:
                                data = conn.recv(4096)
                                self.assertTrue(data)
                                request += data
                            conn.sendall(b"HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\n")
                            if complete:
                                conn.sendall(b"done")
                            else:
                                # Keep the stream open until the client times out and closes.
                                conn.sendall(b"do")
                                self.assertEqual(conn.recv(1), b"")
                    out, _ = proc.communicate(timeout=30)
                finally:
                    if proc.poll() is None:
                        proc.kill()
                        proc.communicate()
                self.assertEqual(proc.returncode, 0)
                self.assertIn("complete=done", out.splitlines())
                self.assertIn("partial=0", out.splitlines())
                self.assertIn("read failed", out.splitlines())


if __name__ == "__main__":
    ironc, examples = Path(sys.argv[1]).resolve(), Path(sys.argv[2])
    unittest.main(argv=sys.argv[:1])
