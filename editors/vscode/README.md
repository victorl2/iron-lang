# Iron Language for Visual Studio Code

Basic language support for the [Iron programming language](https://github.com/victorl2/iron-lang). Open an `.iron` file to start.

- **IntelliSense**: completion, hover documentation, signature help, inlay hints and semantic highlighting. **Go to Definition**, **Find All References**, **Rename Symbol**, the Outline, workspace symbol search and call and type hierarchy navigate a package.
- **Debugging**: **Debug** above `main`, **F5** and the `iron` debug type, with breakpoints, Iron names in the call stack and Iron values.
- **Linting**: the compiler's own errors and warnings as you type, with quick fixes, and the borrow checker's explanation of a diagnostic. **Rewrite with 'try'** is offered on a `match` whose `Err` arm only returns the error it was given.
- **Formatting**: **Format Document** and import organization, with the settings of the package's `iron.toml`.
- **Unit tests**: **Run Test** and **Debug Test** above each named `test` block, and the **iron: test** task for the whole package.
- **And more**: **Run** above `main`, build and check tasks with the compiler's errors in Problems, snippets (`try` and `valmatch` among them, for a `Result`), folding and selection expansion.

Open the package folder to include unopened files in workspace results.

## Install

Search for **Iron Language** in the Extensions view, or run:

```sh
code --install-extension IronLanguage.iron-lsp --pre-release
```

While Iron is an alpha, every version on the Marketplace is a pre-release: choose **Install Pre-Release Version** when VS Code offers it. VS Code picks the package for the operating system and architecture of the extension host (Linux x64, macOS arm64 and x64, Windows x64). For Remote SSH, that is the remote machine. The package includes the extension, `ironls` and the Iron standard library used for analysis, so editing works offline.

The extension's version is the version of the Iron release it comes from, without the pre-release tag: extension 8.0.0 carries `ironls` 8.0.0-alpha. A version that changes only the extension takes the next patch number with the same Iron release inside: 8.0.1 also carries `ironls` 8.0.0-alpha. The status bar shows the version of the running server.

The same packages are attached to each [Iron release](https://github.com/victorl2/iron-lang/releases) as `iron-lsp-<target>-<version>.vsix`. To install one by hand:

```sh
code --install-extension iron-lsp-linux-x64-8.0.1.vsix
```

Running, building and testing require the Iron CLI and its installed compiler toolchain, from the same release. Debugging uses `iron dap`, Python and either LLDB DAP or GDB 14 or newer. Run `iron debug --check` to check the debugger installation.

## Development channel

Set `iron.channel` to `dev` in User Settings on the extension host. On activation and hourly, Iron checks the rolling GitHub prerelease for your operating system and architecture. **Iron: Check for Updates** checks immediately. The default `release` channel leaves updates to VS Code, which installs each new release from the Marketplace.

A development build is installed from a VSIX file, and VS Code does not update an extension installed that way. To return to the releases, set `iron.channel` back to `release` and install the extension again from the Extensions view.

Choose **Install Update**, then **Reload Window** to start the new bundled server. Set `iron.autoUpdate` to `true` to skip the installation prompt. To downgrade, run **Iron: Install Older Development Build** and confirm. An explicit `iron.languageServer.path` disables server replacement. Each development VSIX displays the development number and commit in the Extensions view.

Set `iron.manageToolchain` to `true` to install the matching compiler and host runtime for Run, Test, Debug and Iron tasks. The extension verifies the size and SHA-256 of each download and stages it in VS Code global storage. Managed commands use a private home there for LLVM and compiler caches. An explicit `iron.debug.ironPath` takes priority. Both automatic installation and toolchain management default to off.

The status bar and **Iron: Diagnose** show the channel, running server and selected CLI. Click the status bar item to see update results, including a temporarily missing manifest during a release replacement. Editing with the installed build continues offline.

## Write Iron

```iron
// Double a measurement.
func twice(value: Int) -> Int {
    return value * 2
}

func main() {
    val measure: func(Int) -> Int = twice
    println("result={measure(21)}")
}

test "double a measurement" {
    assert_eq(twice(21), 42)
}
```

Use `val` for single-assignment bindings and `var` for mutable bindings. Function types spell an empty result as `-> Void`. Function declarations and lambdas may omit that result. Place `//` comments directly above a declaration to provide hover documentation. Use `shared` for a shared handle, `weak` for a non-owning handle, `nocopy object` for a move-only object and `threadsafe` for declarations with thread-safety requirements. [Iron language definition](https://github.com/victorl2/iron-lang/blob/main/docs/language_definition.md)

## Run, debug and check

- Click **Run** or **Debug** above `main`, or use the buttons in the editor title. Each named test block has **Run Test** and **Debug Test** actions. Other LSP clients can implement the same commands. `iron.runFile` and `iron.debugFile` receive the document URI string. `iron.runTest` and `iron.debugTest` also receive the decoded test name as their second argument.
- Press **F5** to debug the current file. A launch configuration of type `iron` can specify a file, package directory or existing binary in `program`. Add `args`, `cwd` or `env` as needed. To debug one test, set `program` to its source file and `test` to the block name.
- Use **Tasks: Run Task** and choose **iron: build**, **iron: check** or **iron: test**. Build and test run in the workspace folder. Check uses the active file. Compiler errors and warnings appear in Problems. A task in `.vscode/tasks.json` can specify a source file explicitly.
- Run **Iron: Explain Borrow at Cursor** or **Iron: Explain Function Borrow Summary** from the Command Palette to open the server’s explanation.

```json
{
  "version": "2.0.0",
  "tasks": [{ "type": "iron", "command": "check", "file": "src/main.iron" }]
}
```

## Server and settings

The status bar shows the server version and state. Click it to open the output channel. **Iron: Restart Language Server** rereads the executable path. **Iron: Diagnose** opens a report with the resolved path, compatible version range and current session state.

| Setting | Purpose |
| --- | --- |
| `iron.languageServer.path` | Override the bundled server with an absolute executable path. Development installs also search PATH. |
| `iron.languageServer.trace.server` | Record protocol messages or verbose traffic in the trace channel. |
| `iron.languageServer.logLevel` | Minimum severity of structured extension log entries. |
| `iron.inlayHints.parameterNames` | Show parameter names before arguments. |
| `iron.inlayHints.bindingTypes` | Show inferred binding types. Both hint settings apply during a session. |
| `iron.debug.ironPath` | Absolute path to the CLI for run, debug and tasks. Uses the matching managed CLI when enabled, then searches PATH. |
| `iron.debug.windowsDebugger` | Choose `auto`, `iron-dap` or `cppvsdbg`. The Visual Studio debugger requires the Microsoft C/C++ extension. |

## Build the VSIX

Build the repository’s native `ironls` CMake target into `build/`, then run `npm ci` and `npm run package` in `editors/vscode`. For another build directory, set `IRONLS_PATH` to the native executable. The result is `iron-lsp.vsix`. Its version comes from the server it bundles: a release server gives the release's numbers, a development server its development number and commit. [Publishing to the Marketplace](https://github.com/victorl2/iron-lang/blob/main/docs/dev/vscode-marketplace.md) describes the packages of a release.
