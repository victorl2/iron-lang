# Installing from Source
This guide builds Iron, a general-purpose native programming language, from source.
For pre-built binaries, use the [installation guide](https://ironlang.dev/install/).

**Tracks:** Iron v4.0.0-alpha and newer (main branch). Older v1.2.x source tarballs follow their own per-release INSTALL.md.

Iron compiles to C and produces native binaries for tools, services, simulations,
games, and other software. You need CMake to build the Iron compiler itself;
the C compiler is the toolchain Iron pins, which the build instructions
below download. The Iron runtime is linked into compiled programs; applications
may still depend on system or external libraries they use.

## Development builds

The installers default to the latest numbered release. To select the
rolling development channel on Linux or macOS (requires Python 3), run

```sh
curl -fsSL https://ironlang.dev/install.sh | sh -s -- --dev
```

On Windows, download `https://ironlang.dev/install.ps1` and run
`.\install.ps1 -Dev`. Check the installed build with `iron --version`
or `iron --version --json`. The dev installer verifies the selected
archive against the SHA-256 in the channel manifest.

For a standalone language server, find the `ironls` archive for your
platform in the [development manifest](https://github.com/victorl2/iron-lang/releases/download/dev/manifest.json).
Check its digest before extracting it. Development macOS servers are
ad-hoc signed after stripping. A command-line download and extraction
that do not set the quarantine attribute normally need no approval.
For a quarantined download, use the macOS Privacy & Security approval
after verifying the digest.

## Requirements

| Tool | Version | Notes |
|------|---------|-------|
| CMake | 3.25+ | Build system |
| Iron toolchain | pinned | `scripts/toolchain/install.sh` downloads it |
| Ninja | any | Recommended (faster builds) |

Iron is built with the compiler Iron programs are compiled with: the
pinned LLVM toolchain (see "How Iron Compilation Works" below).
`scripts/toolchain/install.sh` downloads it to `~/.iron/toolchain/` and
checks its SHA-256; CMake then uses its clang and stops with a message if
it is not there. The system still provides the C library: the Xcode
command line tools on macOS, `gcc` and `libc6-dev` (or the equivalent) on
Linux, the Visual Studio Build Tools on Windows.

On Linux, building/running the raylib manual test suite additionally
requires the X11/GL development headers:

```bash
sudo apt-get install -y libx11-dev libxcursor-dev libxrandr-dev \
  libxinerama-dev libxi-dev libgl1-mesa-dev libxkbcommon-dev
```

## Quick Install

### macOS

```bash
# Install build tools (if not already present)
brew install cmake ninja

# Clone and build
git clone https://github.com/victorl2/iron-lang.git
cd iron-lang
scripts/toolchain/install.sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -G Ninja
cmake --build build

# Verify
./build/iron --version
```

### Linux (Ubuntu/Debian)

```bash
sudo apt-get update
sudo apt-get install -y cmake ninja-build gcc libc6-dev curl

git clone https://github.com/victorl2/iron-lang.git
cd iron-lang
scripts/toolchain/install.sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -G Ninja
cmake --build build

./build/iron --version
```

### Linux (Fedora/RHEL)

```bash
sudo dnf install cmake ninja-build gcc glibc-devel curl

git clone https://github.com/victorl2/iron-lang.git
cd iron-lang
scripts/toolchain/install.sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -G Ninja
cmake --build build

./build/iron --version
```

### Windows

Run these in a "Developer PowerShell for VS" window (it sets up the MSVC
libraries the pinned clang links against). `bash` comes with Git for
Windows.

```powershell
# Install CMake and Ninja (if not already present)
choco install cmake --installargs 'ADD_CMAKE_TO_PATH=System' -y
choco install ninja -y

git clone https://github.com/victorl2/iron-lang.git
cd iron-lang
bash scripts/toolchain/install.sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -G Ninja
cmake --build build

.\build\iron.exe --version
```

## Add to PATH

To use `iron` from anywhere, add the build directory to your PATH.

### macOS / Linux

```bash
# Add to your shell profile (~/.bashrc, ~/.zshrc, etc.)
export PATH="/path/to/iron-lang/build:$PATH"
```

### Windows

```powershell
# Add to user PATH (PowerShell)
[Environment]::SetEnvironmentVariable("Path", "$env:Path;C:\path\to\iron-lang\build", "User")
```

## Verify Installation

```bash
iron --version       # Print version
iron run docs/examples/hello.iron   # Compile and run a program
```

## Read the documentation

The build and every release archive carry the documentation of their version,
so nothing here needs a network:

```bash
iron guide                 # how to start, and the topics
iron guide ownership       # one topic
iron guide std json        # the declarations of a standard library module
iron guide manual 6.7      # a section of the reference manual
iron explain E0377         # what a diagnostic means and how to fix it
iron guide --path          # the directory of the files
```

The files are Markdown, in `lib/docs/` of an installation (`~/.iron/lib/docs`)
and in `docs/` of a build directory. Building them needs Python 3; a build on a
machine without it works and has nothing for these commands to print. `iron init`
writes an `AGENTS.md` for coding agents into a new project, which names them.

## Install the editor extension

After building `ironls` (the Iron Language Server — built automatically
by the `cmake --build build` step above), install the extension for
your editor to get syntax highlighting + LSP integration (diagnostics,
go-to-definition, rename, hover, formatting, quickfixes).

The three extensions share a single language-intelligence source: all
semantic answers flow through `ironls` and stay byte-for-byte
consistent with the `ironc` compiler. See
[docs/dev/editor-extensions.md](docs/dev/editor-extensions.md) for the
architecture + dev-reload steps.

### VSCode

See [editors/vscode/README.md](editors/vscode/README.md).

Quick start:

- **From the VS Code Marketplace**: search **Iron Language** (publisher
  `IronLanguage`) and choose **Install Pre-Release Version**, or run
  `code --install-extension IronLanguage.iron-lsp --pre-release`. While Iron is
  an alpha, every version there is a pre-release.
- **From a release**: download `iron-lsp-<target>-<version>.vsix` for your
  platform (`linux-x64`, `darwin-arm64`, `darwin-x64`, `win32-x64`) from the
  [releases](https://github.com/victorl2/iron-lang/releases) and run
  `code --install-extension` on the file.
- **From source**: build `ironls`, then
  ```bash
  cd editors/vscode
  npm ci
  npm run package      # produces iron-lsp.vsix for this platform
  code --install-extension iron-lsp.vsix
  ```

Minimum VSCode: 1.92+.

### Neovim (0.11.3+)

See [editors/neovim/README.md](editors/neovim/README.md).

Quick start — ensure `editors/neovim/{lsp,ftdetect,plugin}` is on your
runtimepath, then in your `init.lua`:

```lua
vim.lsp.enable('ironls')
```

Minimum Neovim: **0.11.3** (for the native `vim.lsp.config()` API).
Earlier versions are not supported; `editors/neovim/lsp/ironls.lua`
emits a clear `vim.notify` error if launched on an older Neovim.

The plugin manager snippets for `lazy.nvim` + `pckr.nvim` are in
[editors/neovim/README.md](editors/neovim/README.md).

### Zed

See [editors/zed/README.md](editors/zed/README.md).

Quick start:

- **From the Zed extensions registry** (recommended — coming soon):
  search **Iron LSP** (publisher `iron-lang`). The extension downloads
  a SHA-256-verified `ironls` binary from the matching GitHub Release
  automatically — no manual install.
- **From source** (dev-loaded until registry publish lands):
  ```bash
  cd editors/zed
  cargo build --target wasm32-wasip2 --release
  zed --dev-extension .
  ```

Minimum Zed: **0.200+**. Linux support is best-effort in v1 per the
caveat in `editors/zed/README.md`. macOS `ironls` release binaries are
Developer-ID signed, notarized, and stapled by the release workflow
(HARD-21), so the extension's binary download runs without any
Gatekeeper override.

### Architecture + contributing

See [docs/dev/editor-extensions.md](docs/dev/editor-extensions.md) for
the extension → LSP client → `ironls` → compiler pipeline, per-editor
dev-reload steps, and LSP wire tracing tips.

## Running Tests

```bash
# Unit tests
ctest --test-dir build --output-on-failure

# Integration tests (macOS/Linux only)
./tests/integration/run_integration.sh ./build/iron
```

The suite builds over a thousand Iron programs. Each build keeps the
compiled runtime, standard library and program objects in the C object
cache (`~/.iron/cache/c/`), so the runtime is compiled once per set of
flags and a program built again by another test only links. Set
`IRON_CACHE_DIR` to keep a run's cache apart, or `IRON_NO_C_CACHE=1` to
compile every source on every build; `tests/integration/c_cache_smoke.sh`
checks both paths.

A fixture that passed is not run again while its generated C, the runtime,
the compiler flags, the toolchain, its expected output and its runner are
all unchanged: it is reported as `[SAME]` and counted as `UNCHANGED`, never
as a pass. `IRON_TEST_NO_RESULT_CACHE=1` runs every test, as a release must.
See [docs/dev/test-result-cache.md](docs/dev/test-result-cache.md).

## Build Options

| Option | Default | Description |
|--------|---------|-------------|
| `CMAKE_BUILD_TYPE` | Debug | `Debug` enables sanitizers, `Release` enables `-O3` |
| `IRON_SYSTEM_COMPILER` | OFF | `ON` builds with the system's C compiler instead of the pinned toolchain. Coverage and fuzzing builds need it (the bundle has no profile or libFuzzer runtime); such a build is not what releases and CI use |
| `-G Ninja` | — | Use Ninja instead of Make (faster) |

## How Iron Compilation Works

```
your_program.iron
       |
       v
 [Iron compiler]   ← this is what you just built
       |
       v
  generated .c file
       |
       v
 [Iron toolchain]  ← pinned clang, downloaded on first use
       |
       v
 native binary     ← standalone, no Iron runtime needed
```

Iron programs are compiled by a pinned C toolchain that Iron ships: clang,
lld and compiler-rt from one LLVM release, built by the Toolchain workflow
and published as release assets. `ironc` looks for it at `$IRON_TOOLCHAIN`,
then `<prefix>/lib/iron/toolchain/`, then `~/.iron/toolchain/<version>/`,
downloading the per-user copy on first use and checking its SHA-256
against the pins in `src/cli/toolchain_pins.h`. It never uses the clang
on `PATH`. `iron --version` prints the toolchain in use and
`iron toolchain install` fetches it ahead of time. The resulting binaries
are self-contained and can be distributed without any Iron or C toolchain.
On Linux and macOS the runtime objects compiled by the first build are
kept under `~/.iron/cache/c/` and reused by later builds with the same
compiler and flags (`--no-c-cache` or `IRON_NO_C_CACHE=1` turns this off).

Until the runtime ships precompiled, macOS still needs the Xcode command
line tools (for the SDK headers the runtime sources are compiled against),
Linux the C library headers (`libc6-dev` or equivalent) and Windows the
Visual Studio Build Tools. When one is missing, `ironc` says so instead of
failing with a compiler error about `stdio.h`, and from a terminal offers
to run the installer (`xcode-select --install`, the distribution's package
manager, `winget install Microsoft.VisualStudio.2022.BuildTools`).
`iron toolchain check` runs that probe on demand.

## Troubleshooting

**CMake version too old**: Install a newer version from https://cmake.org/download/ or via your package manager.

**The pinned toolchain is not at ~/.iron/toolchain/...** (from CMake): run `scripts/toolchain/install.sh` and configure again. Iron is built with the toolchain it pins; `-DIRON_SYSTEM_COMPILER=ON` builds with the system's compiler instead.

**The Iron toolchain is not installed**: run `iron toolchain install`, or
unpack the bundle for your host from the `toolchain-*` release into
`~/.iron/toolchain/<version>/`. Developers with their own LLVM can run
`scripts/toolchain/pack.sh` on it and point `IRON_TOOLCHAIN` at the result
(a version mismatch warns instead of failing).

**The Iron toolchain cannot run on this system**: a Linux bundle is linked
against glibc and needs the version it was built with or a newer one; on an
older distribution `ironc` names the glibc the bundle needs and the one the
system has. Use a newer distribution (a container of one is enough), or
build a bundle on the machine: `scripts/toolchain/linux_bundle.sh` builds
one inside the image the release bundles are built in, and
`scripts/toolchain/build_llvm.sh` with `pack.sh` builds one against the
system's own C library. Point `IRON_TOOLCHAIN` at the result.

**Tests fail with sanitizer errors**: This is expected in Debug mode on some platforms. Build with `-DCMAKE_BUILD_TYPE=Release` to disable sanitizers.

**Windows**: the release archive is `iron-<version>-windows-x86_64.zip` (installed by `irm https://ironlang.dev/install.ps1 | iex`). To build from source, install the Visual Studio Build Tools with the "Desktop development with C++" workload plus clang, open a Developer PowerShell (or run `VsDevCmd.bat -arch=x64`) and configure with `cmake -B build -G Ninja -DCMAKE_C_COMPILER=clang`. The language server builds too (`ironls.exe`, released as `ironls-v<version>-windows-x86_64.zip`), including its `--supervised` restart mode.
