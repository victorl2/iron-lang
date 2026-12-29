# Iron networking examples

Build and run the REST/page server from the repository root:

```sh
build/ironc build examples/networking/rest_server.iron -o rest_server
./rest_server
```

Then visit `http://127.0.0.1:8080/` or call:

```sh
curl http://127.0.0.1:8080/api/status
curl -X POST -H 'Content-Type: application/json' \
  --data '{"name":"anvil"}' http://127.0.0.1:8080/api/items
```

The server deliberately uses a standalone fire-and-forget `spawn` for each
accepted connection. Bind a spawn expression to a task handle when its result
must be awaited; leave it standalone for an intentionally detached handler.
Nothing can read the result of a detached task, so the handler's `Result` is
taken apart inside the task and a failed request is printed there.

The complete practical guide is published at
[ironlang.dev/networking](https://ironlang.dev/networking/).
The HTTP examples take every result apart with `match`: an operation that
can fail returns a `Result` whose error is an `HttpError`, and the server,
connection, request or response exists only in the `Ok` arm. Close or
transfer a resource handle when you are done with it; strings are freed
with the value that holds them.
The WebSocket examples have nothing to release: each operation returns a
`Result`, and `close` or `abort` ends the socket.

Additional compiler-tested examples:

- `https_server.iron` serves an HTML page over TLS; `https_client.iron` makes
  a verified private-CA REST request.
- `http_keep_alive.iron` shows an explicit same-origin client pool and a
  server handler with idle and maximum-request bounds.
- `websocket_echo_server.iron` and `websocket_client.iron` demonstrate
  `ws://`, text/binary messages, and a graceful close.
- `websocket_echo_secure_server.iron` serves the same protocol over verified
  `wss://`.
- `file_operations.iron` demonstrates binary-safe whole-file read/write,
  a read with a limit, metadata, copy, and move, and how each failure is
  reported as an `IOError`.
