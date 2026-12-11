# Iron for Visual Studio Code

Open an `.iron` file for completion, hover documentation, signature help and diagnostics. Use **Go to Definition**, **Find All References**, **Rename Symbol**, the Outline and workspace symbol search to navigate a package. The extension also provides type hierarchy, inlay hints, semantic highlighting, folding, selection expansion, quick fixes, import organization and formatting. Open the package folder to include unopened files in workspace results.

## Install

Install the VSIX for the operating system and architecture of your VS Code extension host. For Remote SSH, that is the remote machine. The file includes the extension, `ironls` and the Iron standard library used for analysis. Installation and editing work offline.

```sh
code --install-extension iron-lsp.vsix
```

Running, building and testing require the Iron CLI and its installed compiler toolchain. Debugging uses `iron dap`, Python and either LLDB DAP or GDB 14 or newer. Run `iron debug --check` to check the debugger installation. [Iron releases](https://github.com/victorl2/iron-lang/releases)

## Development channel

Set `iron.channel` to `dev` in User Settings on the extension host. On activation and hourly, Iron checks the rolling GitHub prerelease for your operating system and architecture. **Iron: Check for Updates** checks immediately. The default `release` channel keeps the installed extension.

Choose **Install Update**, then **Reload Window** to start the new bundled server. Set `iron.autoUpdate` to `true` to skip the installation prompt. To downgrade, run **Iron: Install Older Development Build** and confirm. An explicit `iron.languageServer.path` disables server replacement. Each development VSIX displays the development number and commit in the Extensions view.

Set `iron.manageToolchain` to `true` to install the matching compiler and host runtime for Run, Test, Debug and Iron tasks. The extension verifies the size and SHA-256 of each download and stages it in VS Code global storage. Managed commands use a private home there for LLVM and compiler caches. An explicit `iron.debug.ironPath` takes priority. Both automatic installation and toolchain management default to off.

The status bar and **Iron LSP: Diagnose** show the channel, running server and selected CLI. Click the status bar item to see update results, including a temporarily missing manifest during a release replacement. Editing with the installed build continues offline.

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

The status bar shows the server version and state. Click it to open the output channel. **Iron: Restart Language Server** rereads the executable path. **Iron LSP: Diagnose** opens a report with the resolved path, compatible version range and current session state.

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

Build the repository’s native `ironls` CMake target into `build/`, then run `npm ci` and `npm run package` in `editors/vscode`. For another build directory, set `IRONLS_PATH` to the native executable. The result is `iron-lsp.vsix`.
