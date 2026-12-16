"""The TlsError a program gets for a real TLS failure (#1880).

iron_tls.c records the cause of a failure and `__tls_error` of
src/stdlib/tls.iron builds the enum TlsError from the record. The function
is private to the library: http and websocket will hand its result to the
program inside their own errors once they return Result (#1881, #1882).
Until then no operation of the library returns a TlsError, so this test
reads it through a copy of the library whose tls.iron has one more line, a
public function that returns `__tls_error()`. The program below provokes
the failures that need no certificate, each through the http operation a
program would call, and prints the TlsError behind the number in `error`.
Every cause, with certificates made for the purpose, is checked on the
record itself in tests/unit/test_stdlib_tls_errors.c.

OpenSSL's codes and texts differ between versions and the system's error
text between systems, so the program prints only what does not differ.

Usage: tls_error_causes.py IRONC
"""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

CC = Path(sys.argv[1]).resolve()
SRC = Path(__file__).resolve().parents[2] / "src"

PROBE = """
func tls_error_probe() -> TlsError { return __tls_error() }
"""

PROGRAM = r'''import http
import net
import io
import os

func describe(e: TlsError) -> String {
    match e {
        TlsError.Unavailable -> { return "Unavailable" }
        TlsError.InvalidArgument(name) -> { return "InvalidArgument({name})" }
        TlsError.Context(code, text) -> { return "Context(code {code}, text '{text}')" }
        TlsError.TrustStore(file, code, text) -> {
            return "TrustStore({file}, code set: {code != 0}, text set: {text != ""})"
        }
        TlsError.Certificate(file, code, text) -> {
            return "Certificate({file}, code set: {code != 0}, text set: {text != ""})"
        }
        TlsError.PrivateKey(file, code, text) -> {
            return "PrivateKey({file}, code set: {code != 0}, text set: {text != ""})"
        }
        TlsError.Handshake(code, text, errno) -> {
            return "Handshake(code set: {code != 0}, text set: {text != ""}, errno {errno})"
        }
        TlsError.Verify(name, result, text) -> { return "Verify({name}, {result}, {text})" }
        TlsError.Read(code, text, errno) -> { return "Read(text set: {text != ""})" }
        TlsError.Write(code, text, errno) -> { return "Write(text set: {text != ""})" }
        TlsError.ClosedByPeer(phase) -> { return "ClosedByPeer({phase})" }
        TlsError.TimedOut(phase) -> { return "TimedOut({phase})" }
        TlsError.OutOfMemory -> { return "OutOfMemory" }
    }
    return "?"
}

func main() {
    -- Nothing failed yet on this thread.
    println("nothing recorded: {describe(tls_error_probe())}")

    -- The server's certificate and key.
    val missing = Http.listen_tls("127.0.0.1", 0, "/iron-no-such-dir/cert.pem", "/iron-no-such-dir/key.pem")
    println("certificate missing: {missing.error} {describe(tls_error_probe())}")

    val not_pem = IO.join_path(OS.env_or("TEMP", "/tmp"), "iron_tls_error_causes_not_pem.pem")
    IO.write_file(not_pem, "this is not a certificate\n").expect("the file can be written")
    val garbage = Http.listen_tls("127.0.0.1", 0, not_pem, "/iron-no-such-dir/key.pem")
    var same_file = false
    var set = false
    match tls_error_probe() {
        TlsError.Certificate(file, code, text) -> {
            same_file = file == not_pem
            set = code != 0 and text != ""
        }
        else -> {}
    }
    println("certificate not PEM: {garbage.error} Certificate names the file: {same_file}, code and text set: {set}")
    IO.delete_file(not_pem).expect("the file can be deleted")

    val unnamed = Http.listen_tls("127.0.0.1", 0, "", "/iron-no-such-dir/key.pem")
    println("certificate name empty: {unnamed.error} {describe(tls_error_probe())}")
    val no_key = Http.listen_tls("127.0.0.1", 0, "/iron-no-such-dir/cert.pem", "")
    println("key name empty: {no_key.error} {describe(tls_error_probe())}")

    -- A peer that accepts connections and never answers: a listener
    -- nobody accepts from.
    val quiet = Http.listen("127.0.0.1", 0)
    if quiet.error != 0 {
        println("listen failed")
        return
    }
    val quiet_port = HttpServer.port(quiet.server)

    val no_ca = Http.get_with_ca("https://127.0.0.1:{quiet_port}/", "/iron-no-such-dir/ca.pem", 5000)
    println("CA file missing: {no_ca.error} {describe(tls_error_probe())}")

    val slow = Http.get_insecure("https://127.0.0.1:{quiet_port}/", 300)
    println("handshake timeout: {slow.error} {describe(tls_error_probe())}")
    HttpServer.close(quiet.server)

    -- A peer that speaks HTTP, not TLS.
    val plain = Http.listen("127.0.0.1", 0)
    if plain.error != 0 {
        println("listen failed")
        return
    }
    val plain_port = HttpServer.port(plain.server)
    val srv = plain.server
    val h = spawn("plain-server") {
        val acc = HttpServer.accept(srv, 10000)
        val req = HttpConnection.read_request(acc.connection, 8192, 1024, 2000)
        val s = HttpConnection.send_response(acc.connection, Http.text_response(400, "not TLS"), 2000)
        HttpConnection.close(acc.connection)
        return req.error != 0
    }
    val wrong = Http.get_insecure("https://127.0.0.1:{plain_port}/", 5000)
    println("peer speaks no TLS: {wrong.error} {describe(tls_error_probe())}")
    println("the plain server refused the ClientHello: {await h}")
    HttpServer.close(srv)
}
'''

EXPECTED = """nothing recorded: Context(code 0, text '')
certificate missing: 3005 Certificate(/iron-no-such-dir/cert.pem, code set: true, text set: true)
certificate not PEM: 3005 Certificate names the file: true, code and text set: true
certificate name empty: 3010 InvalidArgument(certificate_file)
key name empty: 3010 InvalidArgument(private_key_file)
CA file missing: 3002 TrustStore(/iron-no-such-dir/ca.pem, code set: true, text set: true)
handshake timeout: 1004 TimedOut(handshake)
peer speaks no TLS: 3003 Handshake(code set: true, text set: true, errno 0)
the plain server refused the ClientHello: true
"""


def library(work):
    """src with one file changed: links to everything else."""
    lib = work / "lib"
    (lib / "stdlib").mkdir(parents=True)
    for entry in SRC.iterdir():
        if entry.name != "stdlib":
            os.symlink(entry, lib / entry.name)
    for entry in (SRC / "stdlib").iterdir():
        if entry.name != "tls.iron":
            os.symlink(entry, lib / "stdlib" / entry.name)
    (lib / "stdlib" / "tls.iron").write_text((SRC / "stdlib" / "tls.iron").read_text() + PROBE)
    return lib


def main():
    with tempfile.TemporaryDirectory() as temp:
        work = Path(temp)
        env = dict(os.environ, IRON_LIB_DIR=str(library(work)), IRON_OFFLINE="1")
        (work / "causes.iron").write_text(PROGRAM)
        # The function is private in the library as it is.
        p = subprocess.run([CC, "check", "causes.iron"], cwd=work, capture_output=True, text=True,
                           env=dict(os.environ, IRON_OFFLINE="1"))
        if p.returncode != 1 or "undefined" not in p.stderr or "tls_error_probe" not in p.stderr:
            raise SystemExit(f"the probe exists without the changed library\n{p.stderr[:2000]}")
        p = subprocess.run([CC, "build", "-o", "causes", "causes.iron"], cwd=work,
                           capture_output=True, text=True, env=env)
        if p.returncode != 0:
            raise SystemExit(f"build failed\n{p.stdout[-2000:]}\n{p.stderr[-4000:]}")
        p = subprocess.run([str(work / "causes")], cwd=work, capture_output=True, text=True,
                           timeout=120)
        if p.returncode != 0 or p.stdout != EXPECTED:
            raise SystemExit(f"exit {p.returncode}\n--- expected\n{EXPECTED}--- got\n{p.stdout}"
                             f"{p.stderr[-2000:]}")
    print("tls_error_causes OK")


main()
