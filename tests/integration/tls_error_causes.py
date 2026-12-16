"""The TlsError a program gets for a real TLS failure (#1880, #1881).

iron_tls.c records the cause of a failure and `__tls_error` of
src/stdlib/tls.iron builds the enum TlsError from the record. The function
is private to the library; a program gets its result inside the error of
the http operation that failed, `HttpError.Tls(cause)`. The program below
provokes the failures that need no certificate, each through the http
operation a program would call, and prints the TlsError it was given.
Every cause, with certificates made for the purpose, is checked on the
record itself in tests/unit/test_stdlib_tls_errors.c.

A deadline that passes inside the handshake is the http call's own
`HttpError.TimedOut` with the phase "tls", not a TlsError.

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

PRIVATE = """import http
func main() {
    val e = __tls_error()
}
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

-- What a failed http operation says, with the TlsError inside it.
func cause[T](r: Result[T, HttpError]) -> String {
    match r {
        Result.Ok(_) -> { return "no failure" }
        Result.Err(e) -> {
            match e {
                HttpError.Tls(t) -> { return describe(t) }
                HttpError.TimedOut(phase, status, timeout) -> { return "HttpError.TimedOut({phase}, {status}, {timeout})" }
                else -> { return "another HttpError: {e}" }
            }
        }
    }
    return "?"
}

func refuse(server: HttpServer) -> Bool {
    match HttpServer.accept(server, 10000) {
        Result.Ok(connection) -> {
            val refused = HttpConnection.read_request(connection, 8192, 1024, 2000).is_err()
            val sent = HttpConnection.send_response(connection, Http.text_response(400, "not TLS"), 2000)
            HttpConnection.close(connection)
            return refused
        }
        Result.Err(e) -> { return false }
    }
    return false
}

func main() {
    -- The server's certificate and key.
    println("certificate missing: {cause(Http.listen_tls("127.0.0.1", 0, "/iron-no-such-dir/cert.pem", "/iron-no-such-dir/key.pem"))}")

    val not_pem = IO.join_path(OS.env_or("TEMP", "/tmp"), "iron_tls_error_causes_not_pem.pem")
    IO.write_file(not_pem, "this is not a certificate\n").expect("the file can be written")
    var same_file = false
    var set = false
    match Http.listen_tls("127.0.0.1", 0, not_pem, "/iron-no-such-dir/key.pem") {
        Result.Ok(_) -> {}
        Result.Err(e) -> {
            match e {
                HttpError.Tls(t) -> {
                    match t {
                        TlsError.Certificate(file, code, text) -> {
                            same_file = file == not_pem
                            set = code != 0 and text != ""
                        }
                        else -> {}
                    }
                }
                else -> {}
            }
        }
    }
    println("certificate not PEM: Certificate names the file: {same_file}, code and text set: {set}")
    IO.delete_file(not_pem).expect("the file can be deleted")

    println("certificate name empty: {cause(Http.listen_tls("127.0.0.1", 0, "", "/iron-no-such-dir/key.pem"))}")
    println("key name empty: {cause(Http.listen_tls("127.0.0.1", 0, "/iron-no-such-dir/cert.pem", ""))}")

    -- A peer that accepts connections and never answers: a listener
    -- nobody accepts from.
    val quiet = Http.listen("127.0.0.1", 0).expect("a listener")
    val quiet_port = HttpServer.port(quiet).expect("its port")

    println("CA file missing: {cause(Http.get_with_ca("https://127.0.0.1:{quiet_port}/", "/iron-no-such-dir/ca.pem", 5000))}")
    println("handshake timeout: {cause(Http.get_insecure("https://127.0.0.1:{quiet_port}/", 300))}")
    HttpServer.close(quiet)

    -- A peer that speaks HTTP, not TLS.
    val plain = Http.listen("127.0.0.1", 0).expect("a listener")
    val plain_port = HttpServer.port(plain).expect("its port")
    val h = spawn("plain-server") { return refuse(plain) }
    println("peer speaks no TLS: {cause(Http.get_insecure("https://127.0.0.1:{plain_port}/", 5000))}")
    println("the plain server refused the ClientHello: {await h}")
    HttpServer.close(plain)
}
'''

EXPECTED = """certificate missing: Certificate(/iron-no-such-dir/cert.pem, code set: true, text set: true)
certificate not PEM: Certificate names the file: true, code and text set: true
certificate name empty: InvalidArgument(certificate_file)
key name empty: InvalidArgument(private_key_file)
CA file missing: TrustStore(/iron-no-such-dir/ca.pem, code set: true, text set: true)
handshake timeout: HttpError.TimedOut(tls, 0, 300)
peer speaks no TLS: Handshake(code set: true, text set: true, errno 0)
the plain server refused the ClientHello: true
"""


def main():
    with tempfile.TemporaryDirectory() as temp:
        work = Path(temp)
        env = dict(os.environ, IRON_OFFLINE="1")
        (work / "causes.iron").write_text(PROGRAM)
        # The function that builds a TlsError is the library's own.
        (work / "private.iron").write_text(PRIVATE)
        p = subprocess.run([CC, "check", "private.iron"], cwd=work, capture_output=True, text=True,
                           env=env)
        if p.returncode != 1 or "__tls_error" not in p.stderr:
            raise SystemExit(f"a program can call __tls_error\n{p.stdout[-2000:]}{p.stderr[:2000]}")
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
