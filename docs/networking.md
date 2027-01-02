<!-- doctest-imports: http websocket net io -->
<!-- doctest-build-only: examples require a network peer or listen on a port -->
# Networking

Iron ships synchronous, deadline-bounded networking layers:

- `import net` provides TCP, UDP, IP address parsing, and DNS.
- `import http` provides bounded HTTP/1.1 client and server models on top of
  TCP. It is designed to compose with `spawn` and `await`; the HTTP layer does
  not hide a scheduler or create handler threads by itself.
- `import websocket` provides RFC 6455 `ws://` and verified `wss://` clients,
  HTTP/HTTPS server upgrades, text and binary messages, fragmentation,
  ping/pong, and the closing handshake.
- `import io` provides the bounded binary-safe file operations commonly needed
  by network services: read, write, append, metadata, copy, and move.

Every Iron example in this guide is compiled in CI. The runnable programs
live in [examples/networking](../examples/networking/).

Timeouts are integer milliseconds. A timeout is a single monotonic budget for
the complete operation, including connect, TLS handshake, all partial writes,
header parsing, and body/frame decoding. An operation of `net`, `http`,
`websocket` or `io` that can fail returns a `Result` whose error is an enum
of the module (`NetError`, `HttpError`, `WebSocketError`, `IOError`) that
keeps what the failure knows; see [TCP](#tcp), [HTTP errors](#http-errors),
[What a failure says](#what-a-failure-says) and
[Text and binary file operations](#text-and-binary-file-operations).

## Your first HTTP client

```iron
import http

func main() {
    match Http.get("http://127.0.0.1:8080/api/status", 5000) {
        Result.Ok(response) -> {
            println("HTTP {response.status} {response.reason}")
            println(response.body)
        }
        Result.Err(e) -> {
            match e {
                HttpError.Connect(host, port, errno, message) -> println("no connection to {host}:{port}: {message}")
                HttpError.TimedOut(phase, status, timeout) -> println("no answer within {timeout} ms ({phase})")
                else -> println("request failed: {e}")
            }
        }
    }
}
```

Build and run it against any local service:

```sh
iron build status_client.iron -o status-client
./status-client
```

Reading the result:

- `Result.Err(e)` means that no complete response was read: the URL, the
  connection, a timeout, a limit or the HTTP framing failed. `e` is an
  `HttpError` that says which and keeps what is known about it (see
  [HTTP errors](#http-errors)); `"{e}"` prints the name of the variant.
- `Result.Ok(response)` is a complete response, whatever its status. A 404
  or 500 is a valid HTTP response, not a failure: look at
  `response.status`.
- The response exists only in the `Ok` arm, so its body cannot be read
  without the error having been looked at, and a failure never hands out a
  partly filled response.
- The timeout is one budget for the whole call: connect, writes, headers and
  body decoding.

## Result ownership

HTTP and WebSocket operations return model values that own their string
fields. Those strings are freed with the value that holds them,
like any other Iron string: nothing needs to be released by hand.

The `release` helpers of `websocket` (`WebSocketResult.release`,
`WebSocketMessage.release`) and `value.release()` on a string remain for
source compatibility and do nothing. `http` has no `release` function.

Resource handles have a separate lifetime: close or transfer the server,
connection, client, or socket when you are done with it. An `HttpServer`,
`HttpConnection`, `HttpClient`, `HttpsServer`, `HttpsPendingConnection` or
`HttpsConnection` is a small
value that copies freely, into a task or a list, and every copy names the
same native resource. Closing it through any copy closes it for all of
them: a second close does nothing, and any other call through any copy
(for a connection also `HttpPoller.park` and `discard`)
fails with `HttpError.Closed` instead of touching what was freed, or a file
or socket the program opened since, even when the system gave that one
the same descriptor number. Values of these types come from the library
only: an `HttpServer` from `Http.listen`, an `HttpConnection` from
`HttpServer.accept` or `HttpPoller.next`; writing one by hand
(`HttpConnection(fd)`) is `E0320`. A close while
another task is inside a call on the same value waits for that call, and
wakes it when it is an accept or a read: it returns with an error at once
rather than at its timeout.  Response
constructors clone their header and body inputs. Low-level `iron_tls.h`
result structs contain only resource handles and numeric `Iron_NetError`
values.

## Client requests

For JSON POST requests, use `Http.post_json`. Literal braces must be escaped
because unescaped `{...}` is Iron string interpolation:

```iron
match Http.post_json(
    "http://127.0.0.1:8080/api/items",
    "\{\"name\":\"anvil\"\}",
    5000,
) {
    Result.Ok(response) -> println("{response.status} {response.body}")
    Result.Err(e) -> println("request failed: {e}")
}
```

`Http.request(method, url, headers, body, max_body_bytes, timeout)` is the
bounded general form:

```iron
match Http.request(
    "PUT",
    "http://127.0.0.1:8080/api/items/42",
    "Authorization: Bearer dev-token\r\nContent-Type: application/json",
    "\{\"name\":\"hammer\"\}",
    1048576,  -- maximum decoded response body
    5000,     -- complete request budget
) {
    Result.Ok(response) -> println("{response.status} {response.body}")
    Result.Err(e) -> println("request failed: {e}")
}
```

User headers are raw `Name: value` lines separated by CRLF, written
`\r\n` in an Iron string. `Host`,
`Connection`, `Content-Length`, and `Transfer-Encoding` are owned by the
client and rejected in the user block to avoid ambiguous message framing
(`HttpError.InvalidArgument("headers")`, before anything is sent).

Each of these calls returns `Result[HttpResponse, HttpError]`. A program
that only needs the response, and has nothing better to do with a failure
than to stop, can say so:

```iron
val response = Http.get("http://127.0.0.1:8080/api/status", 5000).expect("the status service answers")
println("{response.status} {response.body}")
```

Read a response header with `Http.header`, which returns `String?`: `null`
when the response has no field of that name, `""` when it has one with an
empty value:

```iron
match Http.get("http://127.0.0.1:8080/api/status", 5000) {
    Result.Ok(response) -> {
        val kind = Http.header(response.headers, "Content-Type")
        if kind != null {
            println("content type: {kind}")
        } else {
            println("no content type")
        }
    }
    Result.Err(e) -> println("request failed: {e}")
}
```

## Server, REST, and webpages

The server lifecycle is explicit:

```text
Http.listen -> HttpServer.accept -> HttpConnection.read_request
            -> HttpConnection.send_response -> HttpConnection.close
```

A handler reads one bounded request, answers it and closes the connection;
the server spawns one handler per accepted connection:

```iron
import http

func route(request: HttpRequest) -> HttpResponse {
    if request.method == "GET" and request.path == "/" {
        return Http.html_response(200, "<h1>Hello from Iron</h1>")
    }
    return Http.json_response(404, "\{\"error\":\"not found\"\}")
}

func handle(connection: HttpConnection) -> Result[Void, HttpError] {
    var reply = Http.text_response(400, "bad request")
    match HttpConnection.read_request(connection, 65536, 1048576, 5000) {
        Result.Ok(request) -> { reply = route(request) }
        Result.Err(e) -> {
            match e {
                HttpError.BodyTooLarge(status, limit, declared) -> { reply = Http.text_response(413, "the body may hold {limit} bytes") }
                HttpError.HeadersTooLarge(limit) -> { reply = Http.text_response(431, "the head may hold {limit} bytes") }
                else -> {}
            }
        }
    }
    val sent = HttpConnection.send_response(connection, reply, 5000)
    HttpConnection.close(connection)
    return sent
}

func serve(server: HttpServer) {
    var served = 0
    while served < 100 {
        match HttpServer.accept(server, 60000) {
            Result.Ok(connection) -> {
                -- Nothing awaits this task, so it reports its own failure.
                spawn("connection") {
                    match handle(connection) {
                        Result.Ok(_) -> {}
                        Result.Err(e) -> println("request failed: {e}")
                    }
                }
                served += 1
            }
            -- Nobody connected within the minute: wait for the next one.
            Result.Err(_) -> {}
        }
    }
}

func main() {
    match Http.listen("127.0.0.1", 8080) {
        Result.Ok(server) -> {
            serve(server)
            HttpServer.close(server)
        }
        Result.Err(e) -> {
            match e {
                HttpError.Connect(host, port, errno, message) -> println("listen failed: {host}:{port}: {message}")
                else -> println("listen failed: {e}")
            }
        }
    }
}
```

`Http.listen`, `HttpServer.accept` and `read_request` return a `Result`
with the server, the connection or the request; `send_response` returns
`Result[Void, HttpError]`. `HttpServer.port(server)` gives the port a
server listens on, which is how a server opened on port 0 learns the port
the system chose. A failed `read_request` hands out no request, not even
the part that was read before the failure. When the client closed the
connection without sending a request the error is
`HttpError.Truncated(0, 0)`; a larger count is a head or a body that was
cut short.

<!-- unreleased -->
A `read_request` that ends with `HttpError.TimedOut` or `HttpError.Cancelled`
leaves the connection usable: nothing that had arrived is lost, and another
`read_request` on it gives the same request once its rest has come. A
connection given to `poller.park` in that state is ready again when more bytes
arrive. What was read is kept for the connection, up to the limits of the call,
until it is closed. After any other failure where the request ends is not known:
answer if you want to, and close the connection.
<!-- /unreleased -->

`HttpRequest` exposes the parsed request:

| Field | Meaning |
|---|---|
| `method` | Validated HTTP method token such as `GET` or `POST`. |
| `target` | The original path and query. |
| `path` | The path without the query string. |
| `query` | The raw query text without the leading question mark. |
| `version` | `HTTP/1.1`. |
| `headers` | Validated CRLF-separated header lines; `Http.header(headers, name)` looks one up case-insensitively. |
| `body` | The decoded fixed-length or chunked body, bounded by `max_body_bytes`. |

REST and page responses are built with:

- `Http.json_response(status, body)`
- `Http.html_response(status, body)`
- `Http.text_response(status, body)`
- `Http.file_response(status, path, content_type, max_body_bytes)`, which
  reads at most the given limit; the content type is given explicitly, Iron
  does not guess it from the file name
- `Http.response(status, headers, body)`

`json_response`, `html_response` and `text_response` return the response
itself. They write their own header line, so the only thing that can be
wrong is the status: one outside 100..999 is a mistake of the program and
stops it. `response` takes header lines the caller wrote and
`file_response` reads a file, so both return
`Result[HttpResponse, HttpError]`: `InvalidArgument("status")`,
`InvalidArgument("headers")` for lines that are not header lines,
`HttpError.File(path, errno, message)` for a file that cannot be read and
`HttpError.BodyTooLarge(0, limit, size)` for a file larger than the limit,
refused before its contents are read.

```iron
func page(path: String) -> HttpResponse {
    match Http.file_response(200, path, "text/html; charset=utf-8", 1048576) {
        Result.Ok(response) -> return response
        Result.Err(e) -> {
            match e {
                HttpError.File(name, errno, message) -> return Http.text_response(404, "{name}: {message}")
                else -> return Http.text_response(500, "the page cannot be served")
            }
        }
    }
    return Http.text_response(500, "the page cannot be served")
}
```

See [rest_server.iron](../examples/networking/rest_server.iron) for a runnable
webpage plus `GET /api/status` and `POST /api/items` service.

## HTTPS

`Http.get`, `Http.request`, and `Http.post_json` accept both `http://` and
`https://`. HTTPS verifies the certificate chain and hostname or IP address,
uses system trust roots, sends SNI for DNS names, requires TLS 1.2 or newer,
and shares one deadline across TCP connect, TLS handshake, request, and
response.

The source build enables the secure backend when CMake finds the OpenSSL
development headers and libraries. Without them, HTTP/WS and all plain socket
features still work; HTTPS calls fail with
`HttpError.Tls(TlsError.Unavailable)` and WSS calls with error `3000`
(`TlsError.Unavailable`) instead of silently using plaintext.
Linux and macOS CI install OpenSSL explicitly, require the verified TLS test,
and compile an HTTPS program with a cleanly installed `ironc`. CMake passes the
exact include and library paths it validated to that compiler, including
Homebrew's keg-only OpenSSL location.

```iron
match Http.get("https://example.com/api/status", 5000) {
    Result.Ok(response) -> println("{response.status} {response.body}")
    Result.Err(e) -> println("request failed: {e}")
}
```

Private PKI and local development certificates can be supplied explicitly for
GET or any custom REST method:

```iron
match Http.get_with_ca(
    "https://localhost:8443/",
    "cert.pem",
    5000,
) {
    Result.Ok(response) -> println("{response.status} {response.body}")
    Result.Err(e) -> println("request failed: {e}")
}

match Http.request_with_ca(
    "POST",
    "https://localhost:8443/api/items",
    "Content-Type: application/json",
    "\{\"name\":\"anvil\"\}",
    1048576,
    "cert.pem",
    5000,
) {
    Result.Ok(response) -> println("{response.status} {response.body}")
    Result.Err(e) -> println("request failed: {e}")
}
```

`Http.get_insecure` and `Http.request_insecure` are explicitly unsafe
development escape hatches for local development only. They must not be used
with production credentials.

### What a TLS failure knows

The runtime keeps the cause of every TLS failure as a `TlsError`, an enum
that comes with `import http`, `import websocket` and `import mysql`:

| `TlsError` | Cause | `error` of `websocket` today |
|---|---|---|
| `Unavailable` | The program was built without OpenSSL. | 3000 |
| `InvalidArgument(name)` | An argument that is empty or holds a zero byte: `"host"`, `"ca_file"`, `"certificate_file"`, `"private_key_file"`. | 3010 |
| `Context(code, text)` | The TLS context could not be created or configured. | 3001 |
| `TrustStore(file, code, text)` | The CA file (`""` for the system's roots) could not be loaded. | 3002 |
| `Certificate(file, code, text)` | The server's certificate chain could not be loaded: a missing file and a file that is not PEM have different codes. | 3005 |
| `PrivateKey(file, code, text)` | The key could not be loaded, or it is not the certificate's key. | 3006 |
| `Handshake(code, text, errno)` | The handshake failed: a peer that speaks no TLS, no common version or cipher, an alert from the peer, a reset connection (`errno`). | 3003 |
| `Verify(name, result, text)` | The peer's certificate was refused. `result` is the X509 verify result: 10 expired, 18 self signed, 20 unknown issuer, 62 host name mismatch, 64 IP address mismatch. `name` is the name it was checked against. | 3004 |
| `Read(code, text, errno)`, `Write(code, text, errno)` | A failure after the handshake: a damaged record, a reset, a peer that went away without closing the TLS session. | 3009 |
| `ClosedByPeer(phase)` | The peer closed the connection during the `"handshake"` or a `"write"`. | 3008 |
| `TimedOut(phase)` | The deadline passed in the `"handshake"`, a `"read"` or a `"write"`. | 1004 |
| `OutOfMemory` | | 1019 |

`code` and `text` are OpenSSL's packed error code and its text
(`error:0A00010B:SSL routines::wrong version number`); `code` is 0 and
`text` is the system's message when the socket failed and not TLS. `errno`
is the system's error number (the Winsock error on Windows), 0 when the
socket did not fail.

An `http` operation returns the `TlsError` inside its own error,
`HttpError.Tls(cause)` ([HTTP errors](#http-errors)), and a `websocket`
operation inside `WebSocketError.Tls`.
Serve HTTPS with
`Http.listen_tls(host, port, certificate_chain_pem, private_key_pem)`, then use
the `HttpsServer` and `HttpsConnection` methods. See
[https_server.iron](../examples/networking/https_server.iron).
The matching private-CA REST client is
[https_client.iron](../examples/networking/https_client.iron).

A TLS failure of an HTTPS call is `HttpError.Tls(cause)`, where the cause
is a `TlsError` (see [TLS errors](#tls-errors)): the trust roots that did
not load, the certificate that was not accepted and for which name, a
handshake that failed. A pattern cannot look inside the payload of a
payload, so the cause is matched in a second `match`:

```iron
match Http.get_with_ca("https://localhost:8443/", "cert.pem", 5000) {
    Result.Ok(response) -> println("{response.status}")
    Result.Err(e) -> {
        match e {
            HttpError.Tls(cause) -> {
                match cause {
                    TlsError.TrustStore(file, code, text) -> println("the roots in {file} cannot be loaded")
                    TlsError.Verify(name, code, text) -> println("the certificate is not accepted for {name}")
                    else -> println("TLS failed: {cause}")
                }
            }
            else -> println("request failed: {e}")
        }
    }
}
```

Production HTTPS and WSS accept loops should separate TCP admission from TLS:

```iron
func accept_one(server: HttpsServer) {
    match HttpsServer.accept_tcp(server, 60000) {
        Result.Ok(pending) -> {
            spawn("tls-client") {
                match HttpsPendingConnection.handshake(pending, 5000) {
                    Result.Ok(secure) -> {
                        -- read HTTP or upgrade to WebSocket here
                        HttpsConnection.close(secure)
                        return true
                    }
                    Result.Err(_) -> return false
                }
                return false
            }
        }
        -- No client within the minute, or the server was closed.
        Result.Err(_) -> {}
    }
}
```

The accept deadline applies only while waiting for a TCP client. Each spawned
handler has an independent handshake deadline, so a raw client that sends no
TLS ClientHello cannot hold up later clients. `handshake` consumes the pending
connection on success or failure; call `HttpsPendingConnection.close` instead
when abandoning it. Pending and established connections safely retain the TLS
certificate context while an old listener is being drained. The one-step
`HttpsServer.accept` API remains available for simple, controlled servers.

The certificate and key are loaded into the server context at listen time.
There is no in-place hot reload: rotate certificates by starting a new server
context (or restarting the service) with the replacement files, then drain the
old listener. For graceful shutdown, stop scheduling accepts, close the
`HttpServer`/`HttpsServer` to wake or prevent new work, await all bound handler
tasks, and close their remaining connections. Detached handlers cannot be
awaited, so production servers that require draining should retain task handles.

## WebSocket and secure WebSocket

Every operation that can fail returns a `Result` whose error is a
`WebSocketError`: which failure it was and what is known about it. Connect
with a message allocation limit and one deadline:

```iron
import websocket

func main() {
    match WebSocket.connect("wss://events.example.com/v1", "Authorization: Bearer token", 1048576, 5000) {
        Result.Ok(socket) -> {
            WebSocket.send_text(socket, "subscribe", 5000).expect("the subscription is sent")
            match WebSocket.receive(socket, 30000) {
                Result.Ok(message) -> {
                    match message {
                        WebSocketMessage.Text(data) -> println(data)
                        WebSocketMessage.Close(code, reason) -> println("the server closed: {code} {reason}")
                        else -> {}
                    }
                }
                Result.Err(e) -> println("receive failed: {e}")
            }
            val _ = WebSocket.close(socket, 1000, "done", 5000)
        }
        Result.Err(e) -> {
            match e {
                WebSocketError.BadUrl(url, at) -> println("{url} is not a WebSocket URL from byte {at}")
                WebSocketError.Handshake(status, what) -> println("refused with HTTP {status}: {what}")
                else -> println("connect failed: {e}")
            }
        }
    }
}
```

Use `connect_with_ca` for a private root. The explicitly named
`connect_insecure` variant is development-only. A message is one of
`WebSocketMessage.Text(data)`, `Binary(data)`, `Ping(data)`, `Pong(data)`
and `Close(code, reason)`.
Ping is answered automatically before it is returned. Fragmented messages are
reassembled and checked against `max_message_bytes`; text and close reasons
are UTF-8 validated.

Services such as GraphQL or MQTT can request subprotocols in preference order
without overriding handshake-owned headers; `WebSocket.protocol` tells which
one the server selected (`""` when none):

```iron
import websocket

func main() {
    val connected = WebSocket.connect_with_protocols(
        "wss://events.example.com/graphql",
        "Authorization: Bearer token",
        ["graphql-transport-ws", "graphql-ws"],
        1048576,
        5000,
    )
    match connected {
        Result.Ok(socket) -> {
            println("selected {WebSocket.protocol(socket)}")
            WebSocket.abort(socket)
        }
        Result.Err(e) -> println("connect failed: {e}")
    }
}
```

Servers use `upgrade_websocket_protocol(..., selected_protocol, ...)` with
exactly one protocol offered by the request, or use the original upgrade call
to select none. The client rejects unsolicited or multiple server selections.
Raw `Sec-WebSocket-Protocol` and other handshake-owned header overrides remain
forbidden. Extension offers are never accepted silently: Iron currently emits
no `Sec-WebSocket-Extensions` response and rejects any extension selected by a
peer because no extension frame semantics are implemented.

On the server, first read the HTTP request and then transfer connection
ownership with `HttpConnection.upgrade_websocket` or
`HttpsConnection.upgrade_websocket`. A server imports both modules:
`import websocket` alone does not give the names of `http`. A successful upgrade owns the original
connection, so do not close it separately (closing the `HttpConnection` or the `HttpsConnection` afterwards does nothing, and every other call on it fails with `HttpError.Closed`: the WebSocket owns the socket). A
failed upgrade leaves the connection with the caller. See
[websocket_echo_server.iron](../examples/networking/websocket_echo_server.iron)
and
[websocket_echo_secure_server.iron](../examples/networking/websocket_echo_secure_server.iron).

A `WebSocket` is a small value that copies freely, into a task or a list,
and every copy names the same connection. One task may receive from a
socket while multiple tasks send; complete frame writes are serialized.
Receives take turns as well: a second task that calls `receive` waits,
within its own timeout, for the one in progress, and each gets one whole
message.

Closing or aborting the socket in one task is how a program stops another
that waits in `receive`. The call in progress, a receive or a send, fails
with `WebSocketError.Closed` (at once after `abort`, within a tenth of a
second after `close`), and only when it has returned is the connection
closed. `close` still performs its closing handshake: a receive it stopped
between two messages loses nothing, and the handshake reads on from there.
A call that is in the middle of a message when `close` is called may
finish it; if it is still there when the timeout of the `close` has
passed, the connection is cut and the `close` reports `TimedOut`.
Every call after it, through any copy, fails with `WebSocketError.Closed`.

### What a failure says

| `WebSocketError` | When | What it keeps |
|---|---|---|
| `InvalidArgument(name)` | an argument the call cannot use | the parameter: `"timeout"`, `"max_message_bytes"`, `"headers"`, `"protocols"`, `"protocol"`, `"code"`, `"reason"`, `"data"` |
| `BadUrl(url, at)` | the text is not a `ws://` or `wss://` URL | the URL and the byte where it stops being one |
| `Connect(error)` | the server could not be reached | the `NetError` of the dial (`Resolve`, `Refused`, `Unreachable`, `TimedOut`, ...: see [TCP](#tcp)), with the host of the URL or the address that was tried; a program that names its variants imports `net` too |
| `Tls(error)` | TLS failed on a `wss://` connection | the `TlsError` (see [What a TLS failure knows](#what-a-tls-failure-knows)): `Handshake(code, text, errno)`, `Verify(name, result, text)` for a certificate that was refused, `TrustStore(file, code, text)`, `Read`, `Write`, ...; a deadline is `TimedOut(usable)` below, and a peer that ended the TLS stream is `Transport` |
| `Handshake(status, what)` | the opening handshake was refused | client: the HTTP status of the answer (0 when there was none) and what was wrong with it (`"status"`, `"headers"`, `"upgrade"`, `"connection"`, `"accept"`, `"extensions"`, `"protocol"`, `"body"`, `"head too large"`, `"closed"`); server: 0 and what makes the request no upgrade request (`"method"`, `"http version"`, `"body"`, `"upgrade"`, `"connection"`, `"version"`, `"key"`, `"protocol"`) |
| `Protocol(what, code)` | the peer broke the protocol | the violation (`"reserved bits"`, `"masking"`, `"opcode"`, `"control frame fragmented"`, `"control frame too long"`, `"unexpected continuation"`, `"message inside message"`, `"length encoding"`, `"close payload"`, `"close code"`) and the close code sent back (1002) |
| `MessageTooLarge(limit, length)` | a message over `max_message_bytes`, received (close 1009 is sent back) or about to be sent | the limit, and the length as far as it was announced |
| `InvalidUtf8` | text or a close reason that is not UTF-8, received (close 1007 is sent back) or about to be sent | |
| `ClosedByPeer(code, reason)` | the peer's close frame was received earlier | its code and reason |
| `Closed` | this program closed or aborted the socket, or already sent its close frame | |
| `Transport(number, text, inside)` | the connection ended or failed without a close frame | the system's error number (0 for a plain end of the stream), its text, and whether a frame or a message of several frames was cut |
| `TimedOut(usable)` | the deadline passed | whether the socket is still usable |
| <!-- unreleased -->`Cancelled(usable)` | the task was asked to stop ([a task that is asked to stop](#a-task-that-is-asked-to-stop)) | whether the socket is still usable, as for `TimedOut`<!-- /unreleased --> |
| `Failed` | an earlier receive or send stopped inside a frame | |
| `OutOfMemory` | | |

A close frame is not a failure: `receive` returns
`Ok(WebSocketMessage.Close(code, reason))`, with code 1005 when the frame
carries none. What comes after it is: the next `receive`, and every send,
fails with `ClosedByPeer` and the same code and reason.

A deadline tells whether the socket survived it. `receive` with nothing
arriving in its budget fails with `TimedOut(true)`: nothing of a frame was
read, the socket is as it was, and the call can be made again, which is how
a program waits for messages while doing something else:

```iron
func poll(socket: WebSocket) -> Bool {
    match WebSocket.receive(socket, 50) {
        Result.Ok(message) -> println("{message}")
        Result.Err(e) -> {
            match e {
                WebSocketError.TimedOut(usable) -> return usable
                else -> return false
            }
        }
    }
    return true
}

func main() {
    match WebSocket.connect("ws://127.0.0.1:8081/echo", "", 65536, 5000) {
        Result.Ok(socket) -> {
            while poll(socket) {}
            WebSocket.abort(socket)
        }
        Result.Err(e) -> println("connect failed: {e}")
    }
}
```

A deadline that passes inside a frame, or between the frames of one
message, is `TimedOut(false)`. The same holds for a send: a deadline before
any byte of the frame went out is `TimedOut(true)`, one that cut the frame
is `TimedOut(false)`.

A receive that fails with a framing error (`Protocol`), a message over the
limit, invalid UTF-8, a stream that ends (`Transport`) or a deadline inside
a frame fails the connection, and so does a send that stopped inside its
frame: the stream is no longer at a frame boundary, and later receives and
sends fail with `Failed` instead of reading or writing in the middle of a
frame. Nothing is sent after a close frame.

`close` performs the closing handshake within its deadline and then always
closes the transport and frees the socket, whatever it returns: an argument
that cannot be used (`InvalidArgument("code")`, `("reason")`, `("timeout")`,
or `InvalidUtf8` for the reason; no close frame is sent then), a peer that
did not answer in the budget (`TimedOut(false)`), a socket that had failed
(`Failed`). It stops sending after the closing handshake and drains what the
peer still sends (at most a second) before closing, so the peer reads the
close frame instead of a reset. After `close` or `abort`, every copy of the
`WebSocket` value is stale: `is_open` is false and the other calls fail with
`Closed`. `is_open` is also false once a close frame was received or the
connection failed.

## Text and binary file operations

Iron `String` values preserve embedded zero and arbitrary bytes, so the same
functions read and write text and binary files. Each returns a `Result`
whose error is an `IOError`: which failure it was, and the path.

```iron
import io

IO.write_file("asset.bin", "Iron\0binary").expect("asset.bin is writable")
match IO.read_file_max("asset.bin", 1048576) {
    Result.Ok(data) -> println("loaded {data.byte_len()} bytes")
    Result.Err(e) -> {
        match e {
            IOError.NotFound(path) -> println("{path} does not exist")
            IOError.TooLarge(path, limit) -> println("{path} is larger than {limit} bytes")
            else -> println("asset.bin cannot be read")
        }
    }
}
match IO.file_info("asset.bin") {
    Result.Ok(info) -> println("{info.size} bytes, modified at {info.modified_unix}")
    Result.Err(_) -> println("asset.bin cannot be examined")
}

IO.append_file("asset.bin", "\0suffix").expect("asset.bin takes an append")
val copied = IO.copy_file("asset.bin", "asset-copy.bin", false)
println("copied {copied.value_or(0)} bytes")
match IO.move_file("asset-copy.bin", "archive.bin", false) {
    Result.Ok(_) -> println("moved")
    Result.Err(e) -> {
        match e {
            IOError.AlreadyExists(path) -> println("{path} is already there")
            else -> println("the move failed")
        }
    }
}
```

The operations are `read_file`, `read_file_max`, `read_lines`, `write_file`,
`append_file`, `file_info`, `copy_file`, `move_file`, `<!-- unreleased -->make_dir<!-- /unreleased --><!-- released: create_dir -->`,
`<!-- unreleased -->remove<!-- /unreleased --><!-- released: delete_file -->` and `<!-- unreleased -->list_dir`, `remove_dir_all`, `write_atomic<!-- /unreleased --><!-- released: list_files -->`. `read_file_max` refuses a file larger than
the caller's limit before allocating (`IOError.TooLarge`, with the limit).
Writes surface open, write, flush, and close errors; a full disk is
`IOError.DiskFull` with the number of bytes that reached the file. `copy_file`
gives the number of bytes copied. `file_info` of a path that does not exist
is `Ok` with `exists` false. Copy/move take an explicit `overwrite` flag.
See [file_operations.iron](../examples/networking/file_operations.iron).
With `overwrite=false`, move commits the destination atomically: if another
task or process creates that path first, the move returns
`IOError.AlreadyExists` and preserves both the source and the winning
destination. POSIX filesystems use an atomic hard-link commit (including after
a cross-device temporary copy); Windows uses `MoveFileEx` without replacement.
Filesystems that cannot provide that primitive return an error instead of
falling back to a racy check-then-rename.

## Persistent HTTP connections

One-shot calls such as `Http.get` remain the simplest safe option and close
their connection. For chatty same-origin traffic, an explicit `HttpClient`
owns a bounded pool:

```iron
func outcome(response: Result[HttpResponse, HttpError]) -> String {
    match response {
        Result.Ok(answer) -> return "{answer.status}"
        Result.Err(e) -> {
            match e {
                HttpError.TimedOut(phase, status, timeout) -> return "timed out in {phase}"
                else -> return "{e}"
            }
        }
    }
    return ""
}

func main() {
    match HttpClient.open("https://api.example.com", "", false, 4, 30000) {
        Result.Ok(client) -> {
            val first = HttpClient.request(
                client, "GET", "/api/status", "", "", 1048576, 5000)
            val second = HttpClient.request(
                client, "GET", "/api/items", "", "", 1048576, 5000)
            println("{outcome(first)} {outcome(second)}")
            HttpClient.close(client)
        }
        Result.Err(e) -> println("no client: {e}")
    }
}
```

`HttpClient.open` connects nothing: it fails only for an origin or an
option it cannot use (`BadUrl`, `UnsupportedScheme`, `InvalidArgument`
with the parameter's name) or for HTTPS in a build without OpenSSL. A
request waits for a free connection within its own timeout, and when none
comes free the error is `HttpError.TimedOut` with the phase `"pool"`. A
request on a client that was closed is `HttpError.Closed`.

The origin fixes scheme, host, port, certificate roots, and verification mode;
it must not contain a path, query, or fragment (an optional trailing slash is
accepted). TLS-only CA and insecure options are rejected for plain HTTP rather
than ignored. Requests accept only origin-form targets beginning with `/`.
`max_connections` bounds concurrent sockets and `idle_timeout` retires old idle entries. A stale
reused connection is retried once only for bodyless GET or HEAD. POST and other
potentially non-idempotent requests are never replayed automatically.
<!-- unreleased -->

Before a connection is used again the client looks whether the server has closed
it since its last answer, and if so opens a new one, so a POST after a pause does
not fail for that reason. The close can still arrive while the request is on its
way: that request ends with `HttpError.Truncated(0, 0)`, `Receive` or `Send`, and
the server may have acted on it or never have seen it. For an operation that must
not happen twice, set `idle_timeout` below the server's own, and ask the server
about the operation before sending it again.
<!-- /unreleased -->

Servers opt into persistence per response. Use `request.keep_alive` (which
implements HTTP/1.1 and HTTP/1.0 Connection-token rules), an idle timeout on
each next `read_request`, and an application request-count limit:

```iron
func serve_session(connection: HttpConnection) {
    var served = 0
    var running = true
    while running and served < 100 {
        match HttpConnection.read_request(connection, 16384, 1048576, 15000) {
            Result.Ok(request) -> {
                served += 1
                val keep = request.keep_alive and served < 100
                val response = Http.text_response(200, "ok")
                val sent = HttpConnection.send_response_keep_alive(
                    connection, response, keep, 5000)
                running = keep and sent.is_ok()
            }
            -- Truncated(0, 0): the client is done and closed the
            -- connection. TimedOut: it sent nothing for 15 seconds.
            Result.Err(_) -> { running = false }
        }
    }
    HttpConnection.close(connection)
}
```

Every persistent response uses `Content-Length`, so the next message boundary
is unambiguous. Pipelining is intentionally unsupported: send the next request
only after reading the prior response. For graceful shutdown, close the
listener, stop spawning sessions, let bounded handlers finish, then close the
client/session handles. See
[http_keep_alive.iron](../examples/networking/http_keep_alive.iron).

## Framing and limits

- Server requests are HTTP/1.1 with exactly one `Host` header, or HTTP/1.0
  with at most one (an HTTP/1.0 request keeps the connection open only when
  it asks for `Connection: keep-alive`).
- Server request bodies accept one unambiguous `Content-Length` or bounded
  chunked transfer encoding, including validated bounded trailers.
- Client responses accept HTTP/1.0 and HTTP/1.1, `Content-Length`, chunked
  transfer encoding (including trailers), or close-delimited bodies.
- Duplicate framing headers (a `Content-Length` repeated with the same value
  counts as one), obsolete folded headers, control characters,
  malformed header names, and CRLF injection are rejected.
- Server header and body limits are supplied to `read_request`; client body
  limits are supplied to `request`. Convenience client calls use an 8 MiB body
  limit and a 64 KiB header limit.
- One-shot calls send `Connection: close`; explicit sessions use framed
  sequential HTTP persistence without pipelining.

## HTTP errors

Every `http` operation that can fail returns a `Result` whose error is an
`HttpError`: which failure it was and what is known about it. Nothing
reports failure through a field next to the data, a number or an empty
string, and a failure never hands out a partly filled request or response.
A status outside 2xx is not a failure: it is `Ok(response)` with
`response.status`.

| Variant | When |
|---|---|
| `InvalidArgument(name)` | An argument the call cannot use; `name` is the parameter: `"timeout"`, `"max_header_bytes"`, `"max_body_bytes"`, `"method"`, `"headers"` (lines that are not header lines, or a header the library owns), `"status"`, `"reason"`, `"body"`, `"target"`, `"origin"`, `"max_connections"`, `"idle_timeout"`, `"insecure"`, `"ca_file"`, `"port"`, `"host"`, `"server"`, `"connection"`. Nothing was sent. |
| `BadUrl(url, position)` | The URL as given, and the byte position where it stops being one. |
| `UnsupportedScheme(scheme)` | The scheme is not `http` or `https`. |
| `Resolve(host, code, message)` | The name did not resolve: the `getaddrinfo` code and its text. |
| `Connect(host, port, errno, message)` | No connection: a client's connect that was refused or found no route, or a server's listen (the address is in use, the port is privileged). For an accept that the system refused the host is `""` and the port is the listener's. |
| `Tls(cause)` | A TLS failure in any phase; the cause is a `TlsError` (next section). |
| `Send(errno, message, sent)` | Sending failed, for example because the peer went away; `sent` is the bytes sent before it. |
| `Receive(status, errno, message)` | Receiving failed, for example a connection reset. |
| `TimedOut(phase, status, timeout)` | The budget of `timeout` milliseconds ended. `phase` says where: `"connect"`, `"tls"`, `"send"`, `"receive"`, `"pool"` (an `HttpClient` request waiting for a free connection) or `"accept"` (`accept`, `accept_tcp` and `HttpPoller.next` with nothing to return). |
| <!-- unreleased -->`Cancelled(phase, status)` | The task was asked to stop ([a task that is asked to stop](#a-task-that-is-asked-to-stop)). `phase` is one of those of `TimedOut`: up to `"tls"`, and in `"pool"`, nothing of the request was sent; from `"send"` on the server may have acted on it.<!-- /unreleased --> |
| `Truncated(status, received)` | The peer closed before the message was complete; `received` is the bytes of the message that arrived. `Truncated(0, 0)` from `read_request` is a client that closed a connection it no longer uses. |
| `Malformed(status, part)` | The message is not HTTP; `part` is what was wrong: `"status line"`, `"request line"`, `"target"`, `"host"`, `"header"`, `"content-length"`, `"transfer-encoding"`, `"chunk"`, `"trailer"`, `"expect"`, `"informational"` (too many 1xx responses and no final one). |
| `UnsupportedTransfer(status)` | A transfer coding other than `chunked`. |
| `HeadersTooLarge(limit)` | The head, or the trailer of a chunked body, is longer than `limit` bytes. |
| `BodyTooLarge(status, limit, declared)` | The body is longer than `limit` bytes; `declared` is the `Content-Length`, or -1 when the body is chunked or ends with the connection. From `file_response`: 0, the limit and the size of the file. |
| `File(path, errno, message)` | `file_response` could not read the file. |
| `Closed` | The program closed what the call was made on (a server, a connection, a client, a poller), before the call or while it waited, or the value never held one. |
| `OutOfMemory` | |

A status is the status code of the response the failure happened in: 0
when no status line was read yet, and always 0 on the server side. A
failure after the status line (a body over the limit, a body cut short, a
timeout in the body) therefore still says which status the server
answered with, but gives no response. An error number is the system's
(`errno`, the Winsock error on Windows), so its values differ between
Linux, macOS and Windows; `message` is the system's text for it. A host
that does not resolve is `Resolve`, and never a `Connect`.

<!-- unreleased -->
`"{e}"` prints only the name of the variant. `Http.describe(e)` is the whole
of it as one line for a log:

```iron
func main() {
    match Http.get("http://127.0.0.1:8080/api/status", 5000) {
        Result.Ok(response) -> println("{response.status}")
        Result.Err(e) -> println(Http.describe(e))
    }
}
```
<!-- /unreleased -->
<!-- released:
`"{e}"` prints only the name of the variant. A function that turns an
`HttpError` into a line for a log matches the variants it wants to tell
apart:

```released iron
func describe(e: HttpError) -> String {
    match e {
        HttpError.InvalidArgument(name) -> return "the argument {name} cannot be used"
        HttpError.BadUrl(url, position) -> return "{url} is not a URL at byte {position}"
        HttpError.Resolve(host, code, message) -> return "{host}: {message}"
        HttpError.Connect(host, port, errno, message) -> return "{host}:{port}: {message}"
        HttpError.TimedOut(phase, status, timeout) -> return "no progress in {timeout} ms ({phase})"
        HttpError.Truncated(status, received) -> return "the peer closed after {received} bytes"
        HttpError.Malformed(status, part) -> return "not HTTP: {part}"
        HttpError.BodyTooLarge(status, limit, declared) -> return "the body is over {limit} bytes"
        else -> return "{e}"
    }
    return ""
}

func main() {
    match Http.get("http://127.0.0.1:8080/api/status", 5000) {
        Result.Ok(response) -> println("{response.status}")
        Result.Err(e) -> println(describe(e))
    }
}
```
-->

## TLS errors

`HttpError.Tls` holds a `TlsError`; its variants and what each keeps are
listed under [What a TLS failure knows](#what-a-tls-failure-knows) above. The `TlsError` is the one the TLS
layer recorded for the call that failed, so an expired certificate, an
unknown issuer and a wrong host name are told apart by the X509 verify
result of `Verify`, and a protocol failure from a socket failure by the
error number.

Two causes of the TLS layer are reported by `http` as its own: a deadline
that passes inside TLS is `HttpError.TimedOut` (phase `"tls"` for the
handshake, `"send"` or `"receive"` after it), and an allocation failure is
`HttpError.OutOfMemory`. An `http` operation never returns
`TlsError.TimedOut` or `TlsError.OutOfMemory`.

## TCP

Every `net` operation that can fail returns a `Result` whose error is a
`NetError`: which failure it was, the address it concerns and the system's
error number. Nothing reports failure as a socket that is not one, an empty
string or a zero count, so the data cannot be read without the error having
been looked at.

`Net.tcp_dial` connects with a deadline<!-- unreleased -->, which covers looking
up the name as well as the connection<!-- /unreleased -->; `TcpSocket.read` returns up to the
caller's limit as a binary-safe `String` (embedded zero bytes are
preserved), and `null` once the peer has closed the stream:

<!-- unreleased -->
```iron
import net

func main() {
    match Net.tcp_dial("127.0.0.1", 9000, 2000) {
        Result.Ok(socket) -> {
            if TcpSocket.write(socket, "ping", 1000).is_ok() {
                match TcpSocket.read(socket, 65536, 1000) {
                    Result.Ok(payload) -> {
                        if payload != null {
                            println(payload)
                        } else {
                            println("the peer closed the connection")
                        }
                    }
                    Result.Err(e) -> println(Net.describe(e))
                }
            }
            TcpSocket.close(socket)
        }
        Result.Err(e) -> println(Net.describe(e))
    }
}
```
<!-- /unreleased -->
<!-- released:
```released iron
import net

func describe(e: NetError) -> String {
    match e {
        NetError.Refused(endpoint, errno) -> return "nothing listens on {endpoint}"
        NetError.TimedOut(endpoint, timeout, written) -> return "{endpoint} did not answer in {timeout} ms"
        NetError.Resolve(host, code, message) -> return "{host}: {message}"
        else -> return "{e}"
    }
    return ""
}

func main() {
    match Net.tcp_dial("127.0.0.1", 9000, 2000) {
        Result.Ok(socket) -> {
            if TcpSocket.write(socket, "ping", 1000).is_ok() {
                match TcpSocket.read(socket, 65536, 1000) {
                    Result.Ok(payload) -> {
                        if payload != null {
                            println(payload)
                        } else {
                            println("the peer closed the connection")
                        }
                    }
                    Result.Err(e) -> println(describe(e))
                }
            }
            TcpSocket.close(socket)
        }
        Result.Err(e) -> println(describe(e))
    }
}
```
-->

TCP is a byte stream: one write does not guarantee one read. Loop until the
protocol's delimiter or expected length is complete; a read of `null` is the
end of the stream. `TcpSocket.write` writes the whole buffer within its
deadline; a read returns what one receive gives, never more than `max_bytes`
(a large limit does not allocate a large buffer).

The variants of `NetError`, each with what the failure knows:

| Variant | When |
|---|---|
| `InvalidArgument(name)` | An argument the call cannot use; `name` is the parameter: `"port"` (outside 0..65535, never clamped or wrapped), `"max_bytes"`, `"host"` or `"name"` (holds a zero byte), `"zone"` (names no interface). |
| `BadAddress(text)` | Text that is not an IP address, or an address value that names none. |
| `Resolve(host, code, message)` | The name did not resolve: the `getaddrinfo` code and its text. |
| `Refused(endpoint, errno)` | Nothing accepts connections there. |
| `Unreachable(endpoint, errno)` | No route to the host or the network. |
| `AddressInUse(endpoint, errno)` | A listen or a UDP bind on an address that is taken. |
| `AddressNotAvailable(endpoint, errno)` | The address is not one of this machine. |
| `PermissionDenied(endpoint, errno)` | The system refused, for example a privileged port. |
| `Reset(endpoint, errno, written)` | The connection was reset or aborted, or the peer no longer reads; `written` is the bytes a write got out before it. |
| `TimedOut(endpoint, timeout, written)` | The budget of `timeout` milliseconds ended; `written` as for `Reset`. |
| <!-- unreleased -->`Cancelled(endpoint, written)` | The task was asked to stop ([a task that is asked to stop](#a-task-that-is-asked-to-stop)); `written` as for `Reset`.<!-- /unreleased --> |
| `MessageTooLarge(endpoint, length)` | A datagram of `length` bytes is larger than can be sent. |
| `OutOfMemory` | |
| `Closed` | The program closed the socket, before the call or while it waited. |
| `Other(endpoint, errno, message)` | Anything else, with the system's message. |

An endpoint is an address and a port as text, `127.0.0.1:9000` or
`[::1]:9000`: the address a connection was tried to, the peer of a
connection, the address a listener or a UDP socket is bound to, the
destination of a datagram. When no address is known yet it is the host and
port as given (`example.com:80`). An error number is the system's, so its
values differ between Linux, macOS and Windows. A dial tries every address
of a name within the one budget and reports the failure of the last one
tried.

A `TcpSocket`, `TcpListener` or `UdpSocket` is a small value that copies
freely, into a task or a list; every copy names the same socket. Closing
it through any copy closes it for all of them: a second close does
nothing, and a read, write, accept, send or receive through any copy fails
with `NetError.Closed`, also one that another task had in progress (it
returns within a tenth of a second). None of them can reach a file or
socket the program opened since, even when the system gave it the same
descriptor number. Closing a listener is how an accept loop in another task
is told to stop.
<!-- unreleased -->

### A task that is asked to stop

A task of a `TaskGroup` can be asked to stop (manual, section 7.6): by
`g.cancel()`, by a time limit, by the winner of a `race`. A call of `net`, `http`
or `websocket` that waits then ends within about ten milliseconds with the case
`Cancelled` of its error, and one that is made afterwards sends nothing and
takes nothing. The time limits of the calls stay as they are.

`Cancelled` means that the answer is not known, not that nothing happened.
A request that was sent stays sent:

```iron
func order(url: String) -> String {
    match Http.post_json(url, "\{\"buy\":100}", 5000) {
        Result.Ok(response) -> return "answered {response.status}"
        Result.Err(e) -> {
            match e {
                HttpError.Cancelled(phase, _) -> {
                    if phase == "send" or phase == "receive" { return "may be out: ask the broker" }
                    return "not sent"
                }
                else -> return "failed: {e}"
            }
        }
    }
}

func main() {
    val g = TaskGroup()
    val t = spawn("order", g) { return order("http://127.0.0.1:8080/orders") }
    println(g.await_within(500, t))
}
```

A `TcpSocket.write` that ended this way says how much went out. A
`WebSocket` whose `Cancelled` holds `true` can be used again, by a task that was
not asked; with `false` a frame was cut and the connection has failed.
`close` and `abort` always work: `WebSocket.close` in such a task sends its close
frame and does not wait for the peer's.
<!-- /unreleased -->

<!-- unreleased -->
Pass port 0 to `Net.tcp_listen` or `Net.udp_bind` to let the system choose
a free port. Read the assigned port with `TcpListener.port(listener)` or
`UdpSocket.port(socket)` while the socket is still bound. Both return
`Result[Int, NetError]`. A closed socket gives `NetError.Closed`.
<!-- /unreleased -->

## UDP

Bind datagram sockets, send to typed IPv4 or IPv6 addresses, and receive a
bounded `UdpPacket` with the binary-safe payload and the sender's numeric
address and port:

```iron
import net

func main() {
    val receiver = Net.udp_bind("127.0.0.1", 5353).expect("bind the receiver")
    val sender = Net.udp_bind("127.0.0.1", 0).expect("bind the sender")
    val target = IPv4Addr.parse("127.0.0.1").expect("a literal address")

    match Net.udp_sendto_v4(sender, "ping", target, 5353, 1000) {
        Result.Ok(_) -> {
            match UdpSocket.recvfrom(receiver, 65536, 1000) {
                Result.Ok(packet) -> println("{packet.address}:{packet.port} {packet.data}")
                Result.Err(e) -> println("receive failed: {e}")
            }
        }
        Result.Err(e) -> println("send failed: {e}")
    }
    UdpSocket.close(sender)
    UdpSocket.close(receiver)
}
```

Datagram boundaries are preserved: one successful receive consumes one
packet. A datagram longer than `max_bytes` is still a packet: `data` holds
its first `max_bytes` bytes and `truncated` is `true`. A datagram of length
zero is a packet whose `data` is empty; no datagram within the budget is
`NetError.TimedOut`. Sending a datagram larger than the system allows is
`NetError.MessageTooLarge` (65507 bytes over IPv4; macOS limits UDP sends
to 9216 bytes by default, `net.inet.udp.maxdgram`). Binding a port that
another socket has bound is `NetError.AddressInUse`.

<!-- unreleased -->
## Waiting for many sockets

A read, a write or an accept waits for one socket. A program that uses only
those needs a task, and so a thread, for every connection it waits on. A
`NetPoller` watches any number of sockets, and `wait` gives those that are
ready, so one task can serve thousands of connections:

```iron
import net

-- Serves until the poller is closed: every client gets back what it sends.
func serve(poller: NetPoller, listener: TcpListener) {
    var clients = Map[Int, TcpSocket]()
    var next_token = 1
    while true {
        match poller.wait(60000) {
            Result.Ok(ready) -> {
                for r in ready {
                    if r.token == 0 {
                        match TcpListener.accept(listener, 0) {
                            Result.Ok(client) -> {
                                if poller.add(client, next_token, NetInterest.Read).is_ok() {
                                    clients.put(next_token, client)
                                    next_token += 1
                                }
                            }
                            Result.Err(_) -> {}
                        }
                    } else {
                        val client = clients.get(r.token)
                        if not answer(client) {
                            TcpSocket.close(client)    -- the poller forgets it too
                            clients.remove(r.token)
                        }
                    }
                }
            }
            Result.Err(e) -> {
                match e {
                    NetError.TimedOut(_, _, _) -> {}    -- a quiet minute
                    else -> return
                }
            }
        }
    }
}

-- False when the connection is to be closed. A real server keeps what a
-- write could not send; see below.
func answer(client: TcpSocket) -> Bool {
    match TcpSocket.read(client, 4096, 0) {
        Result.Ok(data) -> {
            if data == null { return false }
            return TcpSocket.write(client, data, 0).is_ok()
        }
        Result.Err(_) -> return false
    }
    return false
}

func main() {
    val listener = Net.tcp_listen("127.0.0.1", 9000).expect("port 9000 is free")
    val poller = Net.poller().expect("a poller")
    poller.add(listener, 0, NetInterest.Read).expect("the listener is open")
    serve(poller, listener)
}
```

- `poller.add(socket, token, interest)` watches a `TcpSocket`, a
  `TcpListener` or a `UdpSocket` for `NetInterest.Read`, `Write`, `Both` or
  `Neither`. The token is an `Int` of the program's choice that `wait` gives
  back; the poller does not look at it. A listener is ready to read when a
  connection waits to be accepted.
- `poller.change(socket, interest)` watches it for something else and keeps
  its token. `poller.remove(socket)` stops watching it.
- `poller.wait(timeout)` gives a list of `NetReady`, each with `token`,
  `readable` and `writable`: at most 1024, and the next wait gives the
  others. When nothing is ready within the budget the error is
  `NetError.TimedOut`.
- `poller.wake()` ends one wait early, with an empty list. It is for a loop
  that also takes work from other tasks: leave the work, then wake. One that
  comes while no task waits is kept for the next wait.
- `poller.close()` makes every wait fail with `NetError.Closed`;
  `poller.count()` is how many sockets are watched.

**A socket is given for as long as it is ready.** What one read leaves is
reported again by the next wait, so nothing is lost by reading a part. For
the same reason a socket that is watched for `Write` is given by almost
every wait: most sockets have room most of the time. Watch for `Write` only
while there is something left to send.

**After a wait, use a timeout of 0.** `read`, `write`, `accept` and
`recvfrom` then try once and do not wait. A write that does not fit is
`NetError.TimedOut` with the number of bytes that were taken: keep the rest,
watch for `Write`, and go on when the socket is given again. A server that
stops reading from a client while it has an answer left for it (watching for
`Write` alone) does not fill its memory for a client that never reads.

**A peer that closed, or a connection that failed,** makes the socket ready
for whatever it is watched for, and the read or the write that follows says
which it was. A socket watched for `Neither` reports nothing at all.

**The poller owns no socket.** Closing a socket through any copy of its
value removes it from the poller, and closing the poller, or the end of its
last handle, leaves the sockets open. A socket is in one poller at a time:
adding it again is `NetError.InvalidArgument("socket")`, and adding one that
is closed is `NetError.Closed`.

**Every method may be called from any task,** also while another one waits,
and takes effect in that wait. After `remove` or a close no wait that starts
later gives the socket; one that is just returning in another task still may.
Several tasks can wait on one poller, but they can be given the same socket;
to use several processors, give each task a poller of its own.

The number of open files is limited by the system (`ulimit -n`), and every
connection is one. Past the limit `accept` and `tcp_dial` give
`NetError.Other` with the system's error number. The connection still waits
then, so the listener stays ready: set it to `NetInterest.Neither` until a
connection has been closed.

The poller uses epoll on Linux and kqueue on macOS and the BSDs, whose cost
depends on how many sockets are ready. On Windows it uses `WSAPoll`, whose
cost depends on how many are watched.

A `WebSocket`, an `HttpConnection` and a TLS connection cannot be added: they
keep bytes they have already read, so a quiet socket would not mean that
there is nothing to read. For HTTP use
[`Http.poller`](#many-keep-alive-clients-httppoller).
<!-- /unreleased -->

## DNS and addresses

```iron
import net

func main() {
    match Net.lookup_host("example.com", 2000) {
        Result.Ok(addresses) -> {
            for address in addresses {
                match address {
                    Address.V4(v4) -> println(IPv4Addr.format(v4))
                    Address.V6(v6) -> println(IPv6Addr.format(v6))
                }
            }
        }
        Result.Err(e) -> {
            match e {
                NetError.Resolve(host, code, message) -> println("DNS failed for {host}: {message} ({code})")
                else -> println("DNS failed: {e}")
            }
        }
    }
}
```

`IPv4Addr.parse` and `IPv6Addr.parse` return a `Result`: text that is not an
address is `NetError.BadAddress` with the text, and the zero address is an
address like any other. The matching `format` functions give the text of an
address; asked for the text of a value that is not an address (an
`IPv4Addr` with an octet outside 0..255, an `IPv6Addr` whose `bytes` is not
16 bytes long) they stop the program.

An address literal resolves to itself without a resolver query. A name that
holds a zero byte is `NetError.InvalidArgument("name")` (it is never looked
up as the text before the zero byte), and a name that does not resolve,
the empty name included, is `NetError.Resolve`.

## Concurrency

A standalone `spawn` statement is detached: the handler runs to completion
on its own, as a task on the runtime's worker pool (one thread per CPU core
but one). A handler that keeps a connection open holds its worker for as
long as the client does, so serve keep-alive clients through `Http.poller`
(next section) rather than a handler loop per connection. Bind a spawn when
the parent must await completion or collect a result; a bound spawn runs on
a thread of its own:

```iron
func status(url: String) -> Int {
    match Http.get(url, 5000) {
        Result.Ok(response) -> return response.status
        Result.Err(_) -> return 0
    }
    return 0
}

func main() {
    val url1 = "http://127.0.0.1:8080/api/status"
    val url2 = "http://127.0.0.1:8080/api/items"
    val first = spawn("client-1") { return status(url1) }
    val second = spawn("client-2") { return status(url2) }
    val a = await first
    val b = await second
    println("{a} {b}")
}
```

Every accepted connection has an owner and must be closed on every handler
path.

### Many keep-alive clients: `Http.poller`

`Http.poller(server, idle_timeout)` keeps idle connections away from the
workers. It accepts from the listener itself (non-blocking sockets with
`TCP_NODELAY`) and watches new and parked connections with epoll, kqueue
or poll; `next(timeout)` returns a connection only once a request has
started to arrive on it. The worker reads and answers that one request,
then gives the connection back with `park` (keep-alive) or `discard`
(close). Connections waiting for their first request or parked between
requests are closed after `idle_timeout` milliseconds.

```iron
func serve_one(poller: HttpPoller, connection: HttpConnection) -> Int {
    match HttpConnection.read_request(connection, 16384, 1048576, 5000) {
        Result.Ok(request) -> {
            val sent = HttpConnection.send_response_keep_alive(
                connection, Http.json_response(200, "\{\"ok\":true}"), request.keep_alive, 5000)
            if sent.is_ok() and request.keep_alive {
                -- A connection the poller cannot watch is closed by park.
                val _ = poller.park(connection)
            } else {
                poller.discard(connection)
            }
        }
        Result.Err(_) -> poller.discard(connection)
    }
    return 0
}

func serve(server: HttpServer, poller: HttpPoller) {
    var served = 0
    while served < 1000 {
        match poller.next(1000) {
            Result.Ok(connection) -> {
                spawn("request") {
                    return serve_one(poller, connection)
                }
                served += 1
            }
            Result.Err(e) -> {
                match e {
                    -- Nothing arrived within the second.
                    HttpError.TimedOut(phase, status, timeout) -> {}
                    -- The poller was closed, or the system refuses to
                    -- accept connections.
                    else -> return
                }
            }
        }
    }
}

func main() {
    val server = Http.listen("127.0.0.1", 8080).expect("the port is free")
    match Http.poller(server, 30000) {
        Result.Ok(poller) -> {
            serve(server, poller)
            poller.close()
        }
        Result.Err(e) -> println("no poller: {e}")
    }
    HttpServer.close(server)
}
```

Any number of threads may call `next` at once, and each takes one ready
connection. The fastest way to serve is a few serving threads (bound
spawns, so they do not occupy the task pool) that each serve the
connection they take in place, instead of handing every request to a task:

```iron
import time

func serve_one(poller: HttpPoller, connection: HttpConnection) {
    match HttpConnection.read_request(connection, 16384, 1048576, 5000) {
        Result.Ok(request) -> {
            val sent = HttpConnection.send_response_keep_alive(
                connection, Http.text_response(200, "ok"), request.keep_alive, 5000)
            if sent.is_ok() and request.keep_alive {
                val _ = poller.park(connection)
            } else {
                poller.discard(connection)
            }
        }
        Result.Err(_) -> poller.discard(connection)
    }
}

func serve_loop(poller: HttpPoller) -> Int {
    var served = 0
    while true {
        match poller.next(1000) {
            Result.Ok(connection) -> {
                serve_one(poller, connection)
                served += 1
            }
            Result.Err(e) -> {
                match e {
                    HttpError.TimedOut(phase, status, timeout) -> {}
                    HttpError.Closed -> return served
                    -- The system refused a connection (no descriptor left):
                    -- give it time before asking again.
                    else -> Time.sleep(100)
                }
            }
        }
    }
    return served
}

-- `n` serving threads; returns once the poller is closed and all have stopped.
func run_workers(poller: HttpPoller, n: Int) -> Int {
    if n <= 0 {
        return 0
    }
    val first = spawn("http-worker") {
        return serve_loop(poller)
    }
    val rest = run_workers(poller, n - 1)
    return (await first) + rest
}
```

A request that waits on a database or another service holds only its own
thread, so run about as many threads as requests you want in flight (the
CPU count plus the database pool size is a good start).

`next` fails with `HttpError.TimedOut` (phase `"accept"`) when its
timeout passes and with `HttpError.Closed` once the poller is closed. When
the system refuses to accept a connection, for example because the process
has no descriptor left, `next` returns `HttpError.Connect` with the
system's error number and the server's port at once; it does not wait for
its timeout, so a loop that goes on after it should pause first. `park`
returns `Result[Void, HttpError]`: a connection the poller cannot watch is
closed, and the error says why (`HttpError.Closed` for a poller that was
closed, `HttpError.Connect` with the system's error otherwise). `close`
closes every connection the poller holds and wakes
`next`; a connection handed out by `next` stays its worker's, and parking
it after `close` closes it. The poller does not own the listener.
`closed()` tells a draining server to answer with `Connection: close`;
`parked()`, `waiting()`, `accepted()` and `expired()` report its counts.
[apps/inventory](../apps/inventory/) is a complete service built this way. A slow connection occupies its handler until its deadline expires, so
give every public endpoint bounded header and body sizes and finite
timeouts. Several tasks may send on a WebSocket and receive from it
(complete frames are serialized, and receives take turns), and closing it
in one task stops a receive in another.

## API summary

| API | Use |
|---|---|
| `Http.get(url, timeout)` | Bounded GET. |
| `Http.post_json(url, body, timeout)` | POST with a JSON content type. |
| `Http.request(method, url, headers, body, max_body_bytes, timeout)` | Any method, headers and body. |
| `Http.get_with_ca(...)`, `Http.request_with_ca(...)` | Verified HTTPS with a private trust root. |
| `Http.get_insecure(...)`, `Http.request_insecure(...)` | Unverified HTTPS, local development only. |
| `HttpClient.open(origin, ca, insecure, max_connections, idle_timeout)` | A bounded pool of persistent connections to one origin. |
| `Http.listen(host, port)`, `Http.listen_tls(host, port, chain, key)` | HTTP and HTTPS servers. |
| `HttpServer.accept(server, timeout)` | Accept one connection. |
| `HttpsServer.accept_tcp(server, timeout)`, `HttpsPendingConnection.handshake(pending, timeout)` | TCP admission separated from the TLS handshake. |
| `Http.poller(server, idle_timeout)`, `poller.next(timeout)`, `poller.park(c)`, `poller.discard(c)` | Readiness-driven serving of many keep-alive connections. |
| `HttpConnection.read_request(connection, max_header_bytes, max_body_bytes, timeout)` | Parse one bounded HTTP/1.1 request. |
| `HttpConnection.send_response(connection, response, timeout)` | Send a complete response. |
| `Http.json_response`, `Http.html_response`, `Http.text_response`, `Http.file_response`, `Http.response` | Response constructors. |
| `Http.header(headers, name)` | Case-insensitive header lookup; `null` when there is no such field. |
| `WebSocket.connect(url, headers, max_message_bytes, timeout)` | A `ws://` or verified `wss://` client. |
| `HttpConnection.upgrade_websocket(connection, request, max_message_bytes, timeout)` | Validate an upgrade and take over the connection. |
| `WebSocket.send_text`, `WebSocket.send_bytes`, `WebSocket.receive`, `WebSocket.close` | Frames and the closing handshake. |
| `Net.tcp_dial`, `TcpSocket.read`, `TcpSocket.write`, `TcpSocket.close` | TCP. |
| <!-- unreleased -->`Net.poller()`, `poller.add(socket, token, interest)`, `poller.change`, `poller.remove`, `poller.wait(timeout)`, `poller.wake()` | Wait for many sockets at once.<!-- /unreleased --> |
| `Net.udp_bind`, `Net.udp_sendto_v4`, `UdpSocket.recvfrom`, `UdpSocket.close` | UDP. |
| `Net.lookup_host`, `IPv4Addr.parse`, `IPv6Addr.parse` | DNS and addresses. |
| `IO.read_file_max`, `IO.write_file`, `IO.append_file`, `IO.file_info`, `IO.copy_file`, `IO.move_file` | Bounded binary file operations; each returns a `Result` with an `IOError`. |

## Production checklist

- Bind deliberately: loopback for local tools, a public interface only when
  intended.
- Set finite accept, header, body, handler and upstream timeouts.
- For public HTTPS and WSS listeners, use `accept_tcp` and run each bounded
  TLS handshake in its handler task.
- Set endpoint-specific body limits instead of the convenience maximum.
- Handle the `Err` of every call and check the status of every `Ok`
  response: a 500 is `Ok`.
- Close every accepted connection on every handler path.
- Use HTTPS and WSS, keep certificate verification on, protect private keys.
- Authentication, authorization, rate limiting, logging and graceful
  shutdown belong to the application.

## Verified status

Every example in this guide is compiled by the Doc Test workflow before
every release, with the pinned toolchain. The networking, TLS, WebSocket and file
suites (`test_stdlib_net_*`, `test_stdlib_http`, the chunked decoding,
concurrent client, HTTPS and WSS roundtrip tests, and the pure Iron
fixtures and examples under `examples/networking`) run in CI on Linux and
macOS in Debug (AddressSanitizer and UndefinedBehaviorSanitizer) and Release
builds, and under ThreadSanitizer. The suites also run on Windows, where the
compiler and generated programs build natively with the same pinned
toolchain; HTTPS there needs OpenSSL development files, as on the other
platforms (section "HTTPS").

Iron networking is alpha software: the APIs may evolve as production feedback
accumulates.
