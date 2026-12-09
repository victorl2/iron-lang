# Iron LSP — VSCode extension

Iron language support for [Visual Studio Code](https://code.visualstudio.com/):
TextMate syntax highlighting and a full LSP 3.17 client that delegates to
[`ironls`](https://github.com/iron-lang/iron-lang), the Iron language server.

**Tracks:** Iron v6.0.0-alpha (current main-branch alpha). See the
**Version mismatch** section below for the exact `ironls` binary the
extension accepts.

## Iron syntax overview

Iron's current surface includes the following first-class features (all
highlighted by the TextMate grammar and understood by `ironls`):

- **`init` blocks** — anonymous (`init(x: Int, y: Int) { ... }`) and named
  (`init Named(x: Int) { ... }`) constructors declared as first-class
  object members; replaces the v2 receiver-method initializer pattern.
- **`patch` extensions** — reopen an existing object or primitive type
  (`patch Int { ... }`, `patch Player { ... }`) to add methods.
- **`pub` visibility** — symbol-level export modifier distinguishing
  module-public from module-private decls.
- **`pure` methods** — side-effect-restricted method annotation used by
  the compiler for memoization + reordering safety.
- **`readonly` + `mut` mutation tiers** — transitive-readonly bindings
  and explicit mutable bindings; the type system enforces compatibility
  at call boundaries.

The core keywords (`val`, `var`, `object`, `interface`, `impl`,
`func`, `for`, `while`, `if/else/elif/match`, `return`, `import`,
`comptime`, etc.) are all part of the current v4 surface. The complete
roster is 49 keywords, drift-guarded at build time by
`test_grammar_keyword_drift_*`.

## Features

- Syntax highlighting for `.iron` files via the drift-guarded TextMate
  grammar (keywords are extracted directly from the compiler's lexer).
- Diagnostics, hover, go-to-definition, rename, format, code actions — all
  delivered by `ironls` via the Language Server Protocol over stdio.
- Configurable log level + trace channel for debugging.
- `Iron LSP: Diagnose` command (Command Palette) producing a self-contained
  report for bug filing.

## Iron schematic example

```iron
pub object Player {
    val name: String
    val hp: Int

    init(name: String, hp: Int) {
        self.name = name
        self.hp = hp
    }

    pure func is_alive(self) -> Bool {
        return self.hp > 0
    }
}

patch Player {
    func take_damage(mut self, amount: Int) {
        self.hp = self.hp - amount
    }
}
```

## Requirements

- VSCode 1.92.0 or newer.
- `ironls` available on `$PATH` **or** configured via the
  `iron.languageServer.path` setting. Releases of the Iron toolchain ship
  `ironls` alongside `ironc`; follow the install instructions at
  <https://iron-lang.dev/install>.
- Compatible `ironls` versions: see `ironLspCompatibleIronlsRange` in
  `package.json` (currently `>= 6.0.0, < 7.0.0`). An incompatible server
  triggers a **hard refuse** — see the "Version mismatch" section below.

## Install

Once published to the Marketplace:

```text
ext install iron-lang.iron-lsp
```

Until then, package locally:

```bash
cd editors/vscode
npm ci
npm run package      # produces iron-lsp-<version>.vsix
code --install-extension iron-lsp-*.vsix
```

## Configuration

| Setting | Default | Description |
|---------|---------|-------------|
| `iron.languageServer.path` | `""` | Absolute path to `ironls`. Empty → search `$PATH` via `which`/`where`. |
| `iron.languageServer.trace.server` | `"off"` | LSP trace output level (`off` \| `messages` \| `verbose`). |
| `iron.languageServer.logLevel` | `"info"` | Editor-side log severity (`error` \| `warn` \| `info` \| `debug`). |
| `iron.inlayHints.parameterNames` | `true` | Parameter names before call arguments: `area(w: 2, h: 3)`. |
| `iron.inlayHints.bindingTypes` | `true` | Inferred types after `val` / `var` written without one: `val n: Int = 3`. |
| `iron.debug.ironPath` | `""` | Path to the `iron` CLI used by the `iron` debug type. Empty: search `$PATH`. |

The `iron.inlayHints.*` settings apply without a restart. VS Code's own
`editor.inlayHints.enabled` turns every inlay hint on or off. Other
editors pass the same settings to `ironls` as
`initializationOptions.inlayHints` (`{"parameterNames": false}`) or
through `workspace/didChangeConfiguration` under `iron.inlayHints`.

Changes to `iron.languageServer.*` restart the server after a 500 ms
debounce — no manual reload required.

## Debugging

Press F5 in a `.iron` file, or use the Run / Debug buttons at the top
right of the editor, to build it with `iron build --debug` and debug it
(Run builds and runs it in a terminal): breakpoints in `.iron` files, stepping on Iron lines, the call
stack of Iron functions, locals under their Iron names (the compiler's
temporaries hidden), values shown as Iron values (strings, lists, maps,
optionals, enums, `shared`, closures), and a stop on the failing Iron line
when the program panics.

While paused, hover, the Watch view and the Debug Console take Iron
expressions (`xs.len() > 2 and not done`, `name == "ann"`,
`ages.get("ann")`). Right-click a breakpoint to give it an Iron condition
(`i == 7 and total > 20`), a hit count (`5`, `>= 5`, `% 5`) or a log
message (`i = {i}, total = {total}`), which prints without stopping.

Each `test "..."` block has **Run Test** and **Debug Test** above it.
Debug Test builds the file with `--test --debug` and runs that test
alone under the debugger, so breakpoints in the test and in the code it
calls stop. In `launch.json` the same is `"test": "<name>"` next to a
`.iron` file as `program`.

A `launch.json` configuration of type `iron`:

```jsonc
{
  "type": "iron",
  "request": "launch",
  "name": "Iron: debug the package",
  "program": "${workspaceFolder}",   // or a .iron file, or a built binary
  "args": [],
  "stopOnPanic": true
}
```

The extension runs `iron dap`, the Iron debug adapter, which needs
Python 3 and either `lldb-dap` (LLVM, or Xcode on macOS) or gdb 14 or
later. On Windows that is LLVM's installer (`winget install LLVM.LLVM`,
which includes `lldb-dap.exe`) and Python 3.10 or later (`winget install
Python.Python.3.12`); `iron debug --check` says what is missing. Without
them the extension builds the program and hands it to the Visual Studio
debugger of the C/C++ extension (`ms-vscode.cpptools`), which reads the
PDB and the natvis that `--debug` writes, but shows C function names,
stops panics in `abort()` and evaluates C rather than Iron. The
`iron.debug.windowsDebugger` setting (`auto`, `iron-dap`, `cppvsdbg`)
picks one explicitly.

## Troubleshooting

### "ironls not found"

If the extension cannot locate the server, you will see one of:

- `Iron LSP: could not find "ironls" on PATH. Install from https://iron-lang.dev/install or set "iron.languageServer.path" in settings.`
- `Iron LSP: "iron.languageServer.path" points to "<path>" which is not executable. Check the path in settings.`

Each error has an **Open Settings** button that jumps to the
`iron.languageServer` settings scope.

### Version mismatch

Phase 7 HARD-22 / UI-SPEC S9 — when the extension detects an `ironls`
version outside `ironLspCompatibleIronlsRange` (`>= 6.0.0, < 7.0.0`),
it refuses to activate the language client:

> **Iron LSP: detected ironls X.Y.Z, but this extension requires
> &gt;= 6.0.0 .. &lt; 7.0.0. The language server will NOT activate.
> Install the latest ironls to continue.**

Click **Update Iron LSP** in the toast to open
<https://github.com/iron-lang/iron-lang/releases/latest>. Install the
updated binary, then reload the window (**Developer: Reload Window**).

This also triggers if the installed `ironls` is old enough that it does
not report a version via `--version`. Upgrade to the latest release and
the language client will activate normally.

### Diagnose report

Run **Iron LSP: Diagnose** from the Command Palette. The extension opens
an untitled document with the resolved `ironls` path, reported version,
detected workspace roots, LSP session status, and a log tail — attach the
report to any bug filed against `iron-lang`.

### Output channels

- **Iron Language Server** — editor-side structured log (always on).
- **Iron Language Server (trace)** — raw LSP traffic (lazily created when
  `iron.languageServer.trace.server` is not `"off"`).

## Contributing

This extension lives inside the main Iron compiler repository at
[iron-lang/iron-lang](https://github.com/iron-lang/iron-lang) under
`editors/vscode/`. File issues and PRs against the main repo. The grammar
is generated from `src/lexer/lexer.c`; see `grammars/textmate/README.md`
for the regeneration workflow.

## License

Apache-2.0 — see `LICENSE` in this directory.
