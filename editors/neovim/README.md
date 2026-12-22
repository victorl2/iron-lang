# Iron LSP — Neovim configuration

This directory ships the canonical Neovim integration for the Iron language
server (`ironls`). It is a single Lua config file consumed by Neovim's native
`vim.lsp.config()` / `vim.lsp.enable()` API — no plugin-wrapper layer, no
framework dependency.

**Tracks:** Iron v10.0.0-alpha (current main-branch alpha). See the
**Version compatibility** section below for the exact `ironls` range the
config accepts.

## Iron syntax overview

Iron's current surface includes first-class features surfaced by `ironls`
diagnostics, hover, completion, and rename — all exercised from Neovim via
the standard LSP client:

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

The core keywords (`val`, `var`, `object`, `interface`, `impl`, etc.)
are all part of the current v4 surface. The complete roster is 49
keywords, drift-guarded at build time by
`test_grammar_keyword_drift_tree_sitter`.

The same `lsp/ironls.lua` file is byte-compatible with
[nvim-lspconfig][nvim-lspconfig] v2's `lsp/*.lua` contribution shape; a
future PR moves a copy of it upstream. The tracking doc for that PR is
`docs/dev/nvim-lspconfig-upstream.md` (post-v1).

[nvim-lspconfig]: https://github.com/neovim/nvim-lspconfig

---

## Requirements

- **Neovim 0.11.3 or newer.** The native `vim.lsp.config()` API was added
  in 0.11.3. On older Neovim, `lsp/ironls.lua` emits a visible error via
  `vim.notify` and returns an empty config; the server will not start. Use
  [Bob][bob] to manage Neovim versions without touching your OS package
  manager.
- **`ironls` on `PATH`**, _or_ configure an absolute path via
  `vim.lsp.config('ironls', { cmd = { '/full/path/to/ironls' } })` in your
  `init.lua`. Install `ironls` from https://iron-lang.dev/install.
- **Tree-sitter parser** (optional but recommended for syntax highlighting)
  — see [Tree-sitter](#tree-sitter) below.

[bob]: https://github.com/MordechaiHadad/bob

---

## Install

Three install flows. Pick one.

### Manual

Put `editors/neovim` on your runtimepath (simplest, keeps every piece
together), or copy its directories into `~/.config/nvim`:

```lua
-- init.lua
vim.opt.rtp:append('/path/to/iron-lang/editors/neovim')
```

```sh
cd editors/neovim
for d in lsp ftdetect ftplugin plugin syntax queries; do
  [ -d "$d" ] && mkdir -p ~/.config/nvim/$d && cp -r $d/* ~/.config/nvim/$d/
done
```

Then add to `~/.config/nvim/init.lua`:

```lua
vim.lsp.enable('ironls')
```

### lazy.nvim

Add a spec entry pointing at this repo (or any fork). `lazy.nvim` puts the
plugin's root on `&runtimepath`, which makes `lsp/ironls.lua`,
`ftdetect/iron.lua`, and `plugin/iron_lsp.lua` auto-discovered:

```lua
{
  'iron-lang/iron-lang',
  -- Scope to .iron buffers so Neovim does not load the plugin for other filetypes.
  ft = 'iron',
  config = function()
    vim.lsp.enable('ironls')
  end,
}
```

### pckr.nvim

```lua
require('pckr').add({
  { 'iron-lang/iron-lang',
    config = function()
      vim.lsp.enable('ironls')
    end,
  },
})
```

---

## Activate

After one of the install flows, verify the server attaches:

1. Open any `.iron` file.
2. `:checkhealth lsp` — under **Active Clients**, expect an entry named
   `ironls`.
3. Type a deliberate error (`val x: int = undefined_symbol`) — a diagnostic
   should surface within ~1 second.

If step 2 shows no `ironls` client, run `:IronLspDiagnose` (see below) and
copy the output into a bug report.

---

## Features and settings

With `vim.lsp.enable('ironls')`, Iron buffers get everything ironls offers
through Neovim's built-in client: diagnostics while typing, hover (`K`),
completion (`<C-x><C-o>`, or `vim.lsp.completion.enable()`), signature
help (`<C-s>` in insert mode), go to definition, references (`grr`),
rename (`grn`), code actions (`gra`), formatting
(`vim.lsp.buf.format()`), document symbols (`gO`), semantic tokens and
inlay hints. LSP folding is available with
`vim.wo.foldexpr = 'v:lua.vim.lsp.foldexpr()'` and `foldmethod=expr`.

Inlay hints are turned on in Iron buffers. Set
`vim.g.iron_inlay_hints = false` to keep them off. The two kinds follow the
same settings as VS Code:

```lua
vim.lsp.config('ironls', {
  settings = { iron = { inlayHints = {
    parameterNames = false, -- area(width: 2.0, height: 3.0)
    bindingTypes = true,    -- val total: Float = ...
  } } },
})
```

Change them in a running session with `:IronInlayHints parameterNames off`
(`on`, `off` or `toggle`; `bindingTypes` likewise); the hints update
without a restart.

The ftplugin sets `commentstring` to `// %s` (so `gc` comments with `//`),
four-space indentation and brace indentation. Without a tree-sitter parser,
`syntax/iron.vim` highlights keywords, strings, numbers and comments, and
ironls semantic tokens color types, functions, parameters and fields.

---

## Tree-sitter

`queries/iron/` in this directory holds the highlight, fold, indent,
locals and text object queries (copied from
`grammars/tree-sitter/iron/queries` by `scripts/sync-editor-queries.sh`).
Once a parser named `iron` is installed, the ftplugin starts tree-sitter
highlighting by itself; set `vim.g.iron_treesitter = false` to keep the
regex syntax instead. Two ways to get the parser:

1. **nvim-treesitter** (recommended once the upstream parser registration
   PR lands — tracked post-v1):

   ```lua
   -- After Iron is registered in nvim-treesitter/parsers:
   require('nvim-treesitter.configs').setup({
     ensure_installed = { 'iron' },
     highlight = { enable = true },
   })
   ```

   Until that PR lands, nvim-treesitter users can point at the in-tree
   grammar as a custom parser (see nvim-treesitter's own "Adding parsers"
   docs).

2. **Local build** from the in-tree grammar:

   ```sh
   cd grammars/tree-sitter/iron
   npx tree-sitter build -o ~/.local/share/nvim/site/parser/iron.so
   ```

   Neovim loads `parser/iron.so` from any runtimepath directory; the
   queries come from this plugin's `queries/iron/`.

---

## `:checkhealth lsp`

Neovim's built-in `:checkhealth lsp` is the smoke gate for the config. A
healthy state looks like:

```
vim.lsp: Active Clients
- ironls (id: 1)
  - Root directory: /abs/path/to/your/project
  - Command: { "ironls" }
  - Settings: vim.empty_dict()
```

If `ironls` is not listed, check: (a) you opened a `.iron` file before
running `:checkhealth`; (b) the server is on `PATH`; (c) your Neovim is
0.11.3+.

---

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

---

## `:IronLspDiagnose`

Run `:IronLspDiagnose` in Neovim to produce a bug-report payload (UI-SPEC
S3 — same contract as the VSCode and Zed extensions). The result is:

1. Printed to `:messages` (view with `:messages`).
2. Copied to the `+` register (system clipboard — paste anywhere).

Include the payload verbatim when filing an issue at
https://github.com/iron-lang/iron-lang/issues.

---

## Running and testing

| Command | Does |
|---|---|
| `:IronRun` | build and run the current file in a terminal split |
| `:IronTest [name]` | run one test: the named one, else the `test "..."` block the cursor is in; every test of the file when there is neither |
| `:IronTestFile` | run every test of the current file |
| `:IronDebug` | debug the current file (nvim-dap, below) |
| `:IronDebugTest [name]` | debug one test alone, built with `--test` (nvim-dap) |

Map them as you like, for example
`vim.keymap.set('n', '<leader>tt', '<cmd>IronTest<cr>')`.

## Debugging (nvim-dap)

`lua/iron_dap.lua` registers the Iron debug adapter with
[nvim-dap](https://github.com/mfussenegger/nvim-dap). The adapter is
`iron dap`, the same one VS Code and Zed use: it builds the program with
`iron build --debug`, runs `lldb-dap` (LLVM, or Xcode on macOS) or gdb 14
or later, loads the Iron value formatters, lists locals under their Iron
names without the compiler's temporaries, and stops on the Iron line when
the program panics. It needs Python 3 and one of those debuggers.

With `editors/neovim` on the runtimepath (see Install) and nvim-dap
installed, `plugin/iron_dap.lua` sets it up at startup. When nvim-dap is
loaded lazily, call setup from its config instead:

```lua
-- lazy.nvim
{
  'mfussenegger/nvim-dap',
  config = function()
    require('iron_dap').setup()              -- or setup({ iron = '/path/to/iron' })
  end,
}
```

Then, in a `.iron` buffer, `:lua require('dap').toggle_breakpoint()` and
`:lua require('dap').continue()` offer three configurations:

| Configuration | `program` |
|---|---|
| Iron: debug this file | `${file}` |
| Iron: debug the package | `${workspaceFolder}` (asks for arguments) |
| Iron: debug the test under the cursor | `${file}`, with `test` the nearest `test "..."` block at or above the cursor |

Your own entries in `dap.configurations.iron` take the same fields as the
VS Code `iron` type: `program` (a `.iron` file, a package directory or a
built binary), `args`, `cwd`, `env`, `stopOnEntry`, `stopOnPanic`,
`build`, and `test` (a test block of the `.iron` file to run alone).
While paused, `:lua require('dap').repl.open()` and watch expressions
take Iron expressions (`xs.len() > 2 and not done`), and breakpoint
conditions (`require('dap').set_breakpoint('i == 7')`) and log points are
Iron too.

`test/e2e/dap_harness.sh <iron>` checks this headlessly: it stops on
`tests/integration/debug/stepping.iron:3` and reads the locals of
`area(w, h)` through nvim-dap (nvim-dap checkout in `NVIM_DAP_DIR`).

---

## Troubleshooting

### `[iron-lsp] ironls not found on PATH.`

The server binary is not on `PATH`. Either install it
(https://iron-lang.dev/install) or set an absolute path:

```lua
vim.lsp.config('ironls', {
  cmd = { '/full/path/to/ironls' },
})
vim.lsp.enable('ironls')
```

### `[iron-lsp] configured ironls path "..." is not executable.`

The `cmd[1]` you provided does not resolve to an executable file. Check
the path and the file's exec bit (`chmod +x`).

### `[iron-lsp] Neovim 0.11.3+ is required (found X.Y.Z).`

Upgrade via your package manager or use [Bob][bob] to install a newer
Neovim alongside the system one.

### `attempt to call field 'config' (a nil value)`

You are on Neovim < 0.11.3 and something else is calling `vim.lsp.config`
before our version guard gets a chance to `return {}`. Upgrade Neovim.

### Version mismatch (`[iron-lsp] detected ironls X.Y.Z, but this config requires …`)

Phase 7 HARD-22 / D-10 / UI-SPEC S9 — when the attached `ironls` reports
a `serverInfo.version` outside the range `>= 6.0.0, < 11.0.0`
(`IRON_LSP_COMPATIBLE_VERSION_RANGE` in `lsp/ironls.lua`), the
`on_attach` hook refuses the attach:

1. `vim.notify` ERROR surfaces the detected version, the compatible
   range, and a one-line install command.
2. `vim.lsp.buf_detach_client(bufnr, client.id)` removes the client
   from the buffer so no language features fire.

To recover: install the latest `ironls` from
<https://github.com/iron-lang/iron-lang/releases/latest>, then reopen
the `.iron` buffer (or restart Neovim). The detach is buffer-scoped;
the LSP client is not silently left running in a half-active state.

---

## Version compatibility

This config targets `ironls` in `>= 6.0.0, < 11.0.0` per the
`IRON_LSP_COMPATIBLE_VERSION_RANGE` constant in `lsp/ironls.lua`. The
`on_attach` hook enforces the range as a hard refuse (Phase 7 HARD-22
/ D-10). Minor/patch bumps within the current `5.x` major are
compatible by definition; a `11.0.0` release signals breaking LSP
semantics and will require an updated config.

---

## `nvim-lspconfig` upstream

The `lsp/ironls.lua` file in this directory matches the
[nvim-lspconfig v2 CONTRIBUTING][contrib] contribution shape byte-for-byte
(return a `vim.lsp.Config`-typed table with `cmd` / `filetypes` /
`root_markers` / `settings`). After ≥ 1 external user validates this
config, a PR moves a copy to `nvim-lspconfig/lsp/ironls.lua` upstream.
Tracking lives in `docs/dev/nvim-lspconfig-upstream.md` (landed in Plan
06-06; post-v1 follow-up).

[contrib]: https://github.com/neovim/nvim-lspconfig/blob/master/CONTRIBUTING.md

---

## Layout

```
editors/neovim/
├── README.md                       # this file
├── lsp/
│   └── ironls.lua                  # canonical vim.lsp.Config (user entry point)
├── ftdetect/
│   └── iron.lua                    # *.iron -> filetype 'iron' + tree-sitter register
├── ftplugin/
│   └── iron.lua                    # comments, indentation, tree-sitter start
├── lua/
│   └── iron_dap.lua                # nvim-dap adapter + configurations (iron dap)
├── plugin/
│   ├── iron_lsp.lua                # :IronLspDiagnose, :IronInlayHints, inlay hints on attach
│   └── iron_dap.lua                # calls iron_dap.setup() when nvim-dap is loaded
├── queries/iron/                   # tree-sitter queries (generated copies)
├── syntax/
│   └── iron.vim                    # regex highlighting without tree-sitter
└── test/
    └── e2e/
        ├── diag_error_spec.lua     # plenary.nvim e2e test
        ├── features_spec.lua       # every editing feature against ironls
        ├── harness.sh              # CI driver (nvim --headless + plenary)
        ├── dap_test.lua            # nvim-dap check of the Iron debug adapter
        └── dap_harness.sh          # its driver (nvim --headless -l)
```
