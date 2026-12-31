#!/usr/bin/env python3
"""Two tasks answer on one HttpsConnection (#4177).

HttpsConnection is declared `threadsafe`. A TLS write that waits has a record
begun, and OpenSSL takes the next write for the rest of it, so two tasks that
sent at once lost bytes of one response and repeated bytes of the other. The
client here has a small receive buffer, so that the senders wait again and
again, and checks that every response arrives whole.

usage: https_two_senders.py IRONC
"""
import os
import re
import socket
import ssl
import subprocess
import sys
import tempfile

EACH, SIZE = 20, 600000

PROGRAM = '''
import http
import io

object Link { val c: HttpsConnection }

func send(l: shared Link, body: String) -> Int {
    var n = 0
    for i in range(%d) {
        val r = Http.text_response(200, body)
        match HttpsConnection.send_response_keep_alive(l.c, r, true, 60000) {
            Result.Ok(_) -> { n += 1 }
            Result.Err(_) -> return n
        }
    }
    return n
}

func main() {
    val server = Http.listen_tls("127.0.0.1", 0, "cert.pem", "key.pem").expect("listen")
    val port = HttpsServer.port(server).expect("port")
    IO.write_stdout("{port}\\n").expect("write")
    val l = shared Link(HttpsServer.accept(server, 60000).expect("accept"))
    val t = spawn("a") { return send(l, "a".repeat(%d)) }
    val b = send(l, "b".repeat(%d))
    val a = await t
    println("sent {a} {b}")
    HttpsConnection.close(l.c)
    HttpsServer.close(server)
}
''' % (EACH, SIZE, SIZE - 7)


def read_exactly(f, n):
    data = f.read(n)
    if len(data) != n:
        sys.exit(f"FAIL: the connection ended after {len(data)} of {n} bytes")
    return data


def main():
    ironc = os.path.abspath(sys.argv[1])
    with tempfile.TemporaryDirectory() as tmp:
        made = subprocess.run(
            ["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "2",
             "-subj", "/CN=localhost", "-keyout", "key.pem", "-out", "cert.pem"],
            cwd=tmp, capture_output=True, text=True)
        if made.returncode:
            sys.exit("FAIL: no certificate: " + made.stderr[-500:])
        with open(os.path.join(tmp, "two.iron"), "w") as f:
            f.write(PROGRAM)
        built = subprocess.run([ironc, "build", "two.iron", "-o", "two"], cwd=tmp,
                               capture_output=True, text=True)
        if built.returncode:
            sys.exit("FAIL: the program does not build:\n" + built.stdout + built.stderr)
        server = subprocess.Popen(["./two"], cwd=tmp, stdout=subprocess.PIPE, text=True)
        try:
            port = int(server.stdout.readline())
            context = ssl.create_default_context(cafile=os.path.join(tmp, "cert.pem"))
            context.check_hostname = False
            raw = socket.socket()
            raw.settimeout(60)
            raw.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
            raw.connect(("127.0.0.1", port))
            with context.wrap_socket(raw) as conn:
                f = conn.makefile("rb")
                seen = {b"a": 0, b"b": 0}
                for i in range(2 * EACH):
                    head = b""
                    while not head.endswith(b"\r\n\r\n"):
                        head += read_exactly(f, 1)
                        if len(head) > 2000:
                            sys.exit(f"FAIL: response {i} has no head: {head[:60]!r}")
                    found = re.match(rb"HTTP/1\.1 200 OK\r\nContent-Length: (\d+)\r\n", head)
                    if not found:
                        sys.exit(f"FAIL: response {i} begins with {head[:60]!r}")
                    body = read_exactly(f, int(found[1]))
                    who = body[:1]
                    want = {b"a": SIZE, b"b": SIZE - 7}.get(who)
                    if len(body) != want or body.strip(who):
                        sys.exit(f"FAIL: response {i} of {who!r} is mixed with another")
                    seen[who] += 1
            out = server.stdout.read().strip()
            code = server.wait(60)
        finally:
            server.kill()
            server.wait()
        if code or out != f"sent {EACH} {EACH}" or set(seen.values()) != {EACH}:
            sys.exit(f"FAIL: exit {code}, {out!r}, {seen}")
    print(f"https_two_senders OK: {2 * EACH} whole responses from two tasks")


main()
