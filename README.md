# The Iron Programming Language

**Native performance. Explicit control. Readable code.**

[Iron] is a general-purpose native programming language for command-line tools,
network services, data processing, simulations, and games. It combines explicit
memory management and first-class concurrency with a clear, strongly typed syntax.

This repository contains the compiler, standard library, and documentation.

> **Alpha** — early release, expect breaking changes.

[Iron]: https://github.com/victorl2/iron-lang

## Install

```sh
curl --proto '=https' --tlsv1.2 -sSfL https://ironlang.dev/install.sh | sh
```

On Windows, in PowerShell:

```powershell
irm https://ironlang.dev/install.ps1 | iex
```

Pre-built binaries are available for **macOS** (arm64, x86_64), **Linux** (x86_64) and **Windows** (x86_64) on the [releases page](https://github.com/victorl2/iron-lang/releases). Iron compiles programs with its own pinned C toolchain, downloaded on first use. The system provides the C library: the C library development package on Linux and the Xcode command line tools on macOS; the Windows archive carries the runtime, so neither Visual Studio nor its Build Tools is needed.

## Why Iron?

- **Performance:** Iron compiles to C and produces native binaries with the runtime statically linked. No tracing garbage collector or Iron VM.

- **Control:** Choose stack allocation, explicit heap lifetimes, or reference-counted shared ownership, with compiler and runtime checks.

- **Concurrency:** Spawned tasks, parallel loops, channels and mutexes are first-class language features, not library afterthoughts.

- **Legibility:** No operator overloading, no implicit conversions, no hidden control flow. When you read Iron code, you know what it does.

- **No package manager:** A broad standard library covers the common ground. Third-party code is vendored as source into your project's `vendor/` directory, so builds are reproducible and never touch the network. See the [project guide](https://ironlang.dev/guide/#vendoring).

## Quick Start

From a checkout of this repository, try the runnable [native summary example](docs/examples/native_summary.iron):

```sh
iron run docs/examples/native_summary.iron
```

To start a project, run `iron init` in an empty directory, then `iron run`.

Read the [reference manual](docs/language_definition.md) for the complete
language: syntax, types, memory model, standard library and grammar.

For TCP, UDP, DNS, HTTP/HTTPS, REST servers, webpages, WebSocket/WSS, and
binary-safe file examples, see the [networking guide](docs/networking.md).
For MySQL and MariaDB (`import mysql`: TLS, prepared statements, typed
results and a connection pool, with no client library to install), see the
[MySQL guide](docs/mysql.md).

For how a function reports failure and how a caller deals with it
(`Result`, `try` and `match`, with a complete program), see
[Handling failure](docs/handling-failure.md).

To have the compiler reject use after free, dangling pointers, lists
changed while iterated and unsynchronized sharing between threads, function
by function or for a whole package, see the
[borrow checking guide](docs/borrow-checking.md).

For hashing, HMAC, password hashing, secure random numbers, AES-GCM and
ChaCha20-Poly1305, hex and base64, see the
[cryptography guide](docs/crypto.md).

For graphics, interactive applications, and games, explore the
[Raylib guide](https://ironlang.dev/raylib/) and [Pong example](examples/pong/README.md).
These are part of what you can build with Iron, not a requirement for using it.

## Building from Source

If you prefer to build from source, see [INSTALL.md](INSTALL.md) for instructions.

## Getting Help

This project is in early alpha. If you run into problems, please
[open an issue](https://github.com/victorl2/iron-lang/issues) on GitHub.

## Contributing

See [CONTRIBUTING.md](CONTRIBUTING.md).

## License

Iron is distributed under the terms of the Apache License (Version 2.0).

See [LICENSE](LICENSE) for details.
