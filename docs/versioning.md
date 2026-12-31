# Versioning

Phase 70 (VER-01). Declares the canonical release-tag scheme for Iron, the
rationale for the choice, the drift incident that motivated formalizing it,
and the verification path the CI workflow uses to enforce it.

## Canonical Scheme

Release tags use `vMAJOR.MINOR.PATCH` with an optional SemVer prerelease
suffix. The release runbook describes the commit distance, build metadata
and archive fallback in its [Versions section](dev/release-runbook.md#versions).

## The VS Code Marketplace version

The Visual Studio Marketplace accepts only `MAJOR.MINOR.PATCH`: it refuses
`8.0.0-alpha`. A pre-release there is a flag on the package, not part of the
version. A version number can be uploaded once, for ever.

- **The extension of a tagged release carries the numbers of the tag.**
  `v8.0.0-alpha` gives extension `8.0.0`; `v8.1.0` gives `8.1.0`.
- **A tag with a pre-release suffix is packaged as a Marketplace
  pre-release** (`vsce package --pre-release`); a tag without one as a
  release. While every Iron release is an alpha, every Marketplace version is
  a pre-release, and VS Code offers **Install Pre-Release Version**.
- **The numbers of a tag are used once.** `v8.0.0` can never follow
  `v8.0.0-alpha`, and `v8.0.0-beta` cannot either: both would need the
  Marketplace number `8.0.0` a second time. The release after
  `vX.Y.Z-alpha` takes higher numbers whether it is another alpha or the
  first stable release. Every tag so far has had its own numbers.
  `scripts/update_changelog_from_release.py` refuses a tag whose numbers
  another tag already has.
- **Tags only go up.** VS Code installs the highest version the Marketplace
  has, so a release with lower numbers than one already uploaded would reach
  nobody; it is not uploaded.
- **A package cannot be corrected under the same number.** A defect in the
  `ironls` or the standard library of an uploaded package is fixed by the
  next Iron release (a patch release if it cannot wait). A change of the
  extension alone is a repackaging.
- **A repackaging of the same Iron release takes the next patch number.**
  A repackaging changes only the extension (its icon, README, manifest or
  own code): the bundled `ironls` and standard library stay those of the
  release, byte for byte, and the extension still reports that Iron version.
  `v8.0.0-alpha` was uploaded as `8.0.0`; its first repackaging (the icon)
  is `8.0.1`, a second would be `8.0.2`. A repackaging keeps the pre-release
  flag of its release.
  - Every repackaging is recorded in `repackagings` in
    `editors/vscode/marketplace.mjs` (Iron release, how many) before it is
    built. `packageVersion` gives the latest one, so the record decides the
    number wherever a package is built or checked, and a repackaging that is
    not recorded cannot be built.
  - **The Iron release that follows goes above the repackagings.** After
    `8.0.1` was used for `v8.0.0-alpha`, a patch release of Iron 8.0 is
    `v8.0.2-alpha` at the lowest: `v8.0.1-alpha` would need `8.0.1` a second
    time. A minor or major release (`v8.1.0-alpha`, `v9.0.0-alpha`) is not
    affected. `packageVersion` and
    `scripts/update_changelog_from_release.py` refuse a tag whose numbers a
    repackaging has.
  - Only the latest release is repackaged: a repackaging of an older release
    would be lower than what the Marketplace has, and reach nobody.
  - The files are attached to the release they repackage, beside the ones
    they replace (`iron-lsp-<target>-8.0.1.vsix` beside
    `iron-lsp-<target>-8.0.0.vsix` on `v8.0.0-alpha`). What is on the
    Marketplace is never deleted from the release.
- **Development builds are never uploaded.** Their packages keep the
  development version (`8.0.0-alpha.dev.13.g93780c6c`), are installed from
  the `dev` release by the extension itself, and VS Code does not replace
  an extension installed from a file with a Marketplace version.
- `editors/vscode/package.json` holds the latest Marketplace version of the
  release in `VERSION` (`8.0.1` for `8.0.0-alpha` since its repackaging); the
  release preparation changes both, a repackaging changes it together with
  the record, and `npm run package` fails when they disagree. The package build
  takes the version from the `ironls` it bundles
  (`editors/vscode/marketplace.mjs`), so a package can never claim a release
  its server is not from.

The versions the extension accepts for `ironls` and the Iron CLI
(`ironLspCompatibleIronlsRange`) and the version in the status bar are those
of Iron (`8.0.0-alpha`), not of the package, so a repackaging changes neither.
The development channel compares Iron builds (the running `ironls` against
the `dev` release), never the package's own number, and is not affected
either. **Iron: Diagnose** prints both: `Extension version: 8.0.1` and the
version the server reports.
[Publishing the VS Code extension](dev/vscode-marketplace.md) has the
procedure.

## Rationale

Public release tags are immutable once published. Renaming `v1.0.0-alpha`
or any later public tag would break every downstream consumer that pulls
release artifacts by tag — release-asset URLs, `git clone --branch`
checkouts, third-party mirrors, and any documentation that links to the
tag's GitHub page. Internal planning-doc names have no such constraint, so
the internal scheme conforms to the public one, never the reverse.

Adopting the older internal `v0.x.y-alpha` scheme was rejected because it
would require renaming the already-published public tags `v1.0.0-alpha`,
`v1.1.0-alpha`, and `v1.2.0-alpha`, which GitHub does not support without
breaking tag-referencing consumers.

## Drift History

Commit `e8b9f7a` (feat: static interface dispatch + collection methods +
layout optimizations + compiler hardening, #11, 2026-04-07) published the
public release `v1.0.0-alpha` directly after the internal milestone
`v0.0.8-alpha`, skipping the intermediate `v0.0.9-alpha` / `v0.1.0-alpha` /
... names entirely. The jump landed without a corresponding planning-doc
rename, so the two schemes diverged at that commit.

The `.planning/` planning documents continued numbering under the internal
scheme (`v0.1.0-alpha`, `v0.1.1-alpha`, `v0.1.2-alpha`, `v0.1.3-alpha`,
`v0.1.4-alpha`) while public releases continued under the new scheme
(`v1.0.0-alpha`, `v1.1.0-alpha`, `v1.2.0-alpha`). By Phase 65 the two
schemes had drifted by a full major version.

The drift went unnoticed because no CI check enforced a canonical regex on
release tags, and no cross-doc link tied planning-doc milestone headings to
CMake `IRON_VERSION_FULL` or to the published release tags. Phase 70 closes
that gap.

## Rules for Future Releases

- **Bump rules.** Increment the major version for breaking changes, minor for
  features and patch for fixes. Published versions begin at major 1.
- **Planning-doc milestone headings.** `.planning/PROJECT.md`,
  `.planning/ROADMAP.md`, and `.planning/REQUIREMENTS.md` must use the same
  scheme for forward-looking references. Historical prose in `last_activity`
  fields and archived `REQUIREMENTS-vX.Y.Z.md` files is NOT retroactively
  rewritten — the archived filename IS the historical name at time of
  archival.
- **CMakeLists.txt sync.** `project(iron VERSION X.Y.Z ...)` and
  `VERSION` must match the latest published
  release tag. The `.github/workflows/changelog-on-release.yml` workflow
  (triggered on `release: published`) keeps these in sync automatically via
  `scripts/update_changelog_from_release.py`.
- **The site.** ironlang.dev describes the latest release. After a release is published,
  the passages of `docs/` marked as unreleased are unmarked and the site is
  checked against the new release and deployed: step 10 of the
  [release runbook](dev/release-runbook.md), with
  `python3 scripts/check_site_release.py`.

## Verification

### Rejected tag — dry-run

The canonical regex rejects any tag starting with `v0.`, which is exactly
the drift the rule exists to prevent. Run locally with no network and no
`gh` CLI:

```
$ python3 scripts/update_changelog_from_release.py --tag v0.5.0-alpha --dry-run
ERROR: release tag 'v0.5.0-alpha' does not match canonical scheme '^v[1-9][0-9]*\.[0-9]+\.[0-9]+(-alpha)?$'. See docs/versioning.md for the canonical version scheme. Reject this release or delete the tag and re-tag with the correct format.
(exit code 1)
```

The validation runs as the first action in `main()`, before `parse_tag()`
and before `fetch_release()`, so the rejection path does not depend on a
configured `gh` CLI or network connectivity. This is the locally-runnable
portion of the verification flow.

### Accepted tag — dry-run

```
$ python3 scripts/update_changelog_from_release.py --tag v1.4.0-alpha --dry-run
```

The validation passes and the script proceeds to `parse_tag` and
`fetch_release` as normal. The dry-run exits `0` on change or `2` on no-op
depending on whether `CHANGELOG.md` and `CMakeLists.txt` already have
entries for the tag. The happy-path dry-run requires `gh` CLI and network
access to fetch the release body, so it is only fully runnable in a
configured workflow environment — the rejected-tag example above is the
locally-runnable portion.

### Remediation if drift ever re-lands

- **Non-canonical tag reaches `main`.** Delete the tag and re-tag with the
  correct format, then re-dispatch the workflow:
  ```
  git tag -d <tag> && git push origin :refs/tags/<tag>
  git tag -a <correct-tag> -m "..." <sha> && git push origin <correct-tag>
  gh workflow run changelog-on-release.yml --ref main -f tag=<correct-tag>
  ```
- **The archive fallback drifts from the latest tag.** Run the changelog
  sync and merge its update to `VERSION` and the numeric CMake project version.
  Full-history builds already use the tag.
- **Planning-doc milestone headings drift.** Update `.planning/PROJECT.md`,
  `.planning/ROADMAP.md`, and `.planning/REQUIREMENTS.md` on disk. These
  files are not committed per the Phase 67 repo convention — the fix is a
  one-line edit to each affected heading and survives in the local working
  tree.

## Internal-to-Public Milestone Mapping

A reader who encounters old planning docs or commit messages can use the
following table to translate internal milestone names to the public release
tag they correspond to.

| Internal milestone name | Public release tag | Notes |
|---|---|---|
| `v0.0.1-alpha` through `v0.0.8-alpha` | `v0.0.1-alpha` through `v0.0.8-alpha` | First eight internal milestones shipped under matching public tags; no drift yet. |
| (drift gap at commit `e8b9f7a`) | `v1.0.0-alpha` | Jump from `v0.0.8-alpha` to `v1.0.0-alpha` without intermediate `v0.0.9` / `v0.1.0` public tags. |
| `v0.1-alpha` (internal: Static Interface Dispatch) | `v1.0.0-alpha` | Same work, two different names. |
| `v0.1.1-alpha` (internal: Collection Methods, Full Captures, Layout) | rolled into `v1.1.0-alpha` | Later bundled. |
| `v0.1.2-alpha` (internal: Compiler Hardening) | `v1.1.0-alpha` | |
| `v0.1.3-alpha` (internal: Known Limitations Cleanup) | parallel worker, not yet cut | Still in flight on a separate worker. |
| `v0.2.0-alpha` (internal: Networking, paused) | `v1.2.0-alpha` (partial, Phase 59 only) | Phase 59 shipped INFRA-04..10 + NET-01..13 + URL-01..07 as `v1.2.0-alpha` via PR #17; Phases 60-64 still paused. |
| `v0.1.4-alpha` (internal: Compiler Correctness & Maintenance) | `v1.3.0-alpha` — never cut | The tag was not published; the next public release was `v2.0.0-alpha`. |
| (public tags, no internal drift) | `v2.0.0-alpha`, `v2.2.0-alpha` | "Iron Builds Real Games" and the ergonomics follow-up; milestones tracked under their public tag names. |
| (public tags, no internal drift) | `v3.0.0-alpha` through `v3.3.0-alpha` | Method ergonomics (v3.0), raylib 6 (v3.1), fresh-install fix (v3.1.1), library authoring polish (v3.2), editor support / LSP (v3.3). |
| "Milestone v3.0" (internal: Iron v4 Memory Model) | `v4.0.0-alpha` | Internal planning tracked the memory-model overhaul as "milestone v3.0" (see `docs/release/v4.0.0-alpha.md`); it shipped publicly as `v4.0.0-alpha`. |
| (public tag, no internal drift) | `v4.1.0-alpha` | Networking (HTTP/HTTPS/WebSocket), v4 remediation, and removal of the package manager in favor of vendoring. |
| (public tag, no internal drift) | `v4.2.0-alpha` | llms.txt and the compiler-verified LLM guide, W0613 fixes, removal of the migrate command, and working release archives. |
| (public tag, no internal drift) | `v4.3.0-alpha` | Correctness hardening, explicit list ownership (`copy()` / `take()`), interface type tests and type match, and owned interface lists. |
| (public tag, no internal drift) | `v4.4.0-alpha` | Strings and closure environments freed through reference counts, `shared [T]` shared lists, closures borrow lists only for a call, map / filter / reduce / forEach on any list, func typed fields callable. |
| (public tag, no internal drift) | `v4.5.0-alpha` | Temporaries dropped, captured vars in shared cells, field narrowing, list slicing, functions as values, string ordering, generation-safe pointer reuse, the rewritten reference manual with a checked grammar, parallel test runner. |
| (public tag, no internal drift) | `v4.6.0-alpha` | `Map[K, V]` and `Set[T]` hash containers with list-style ownership, one construction syntax for every stdlib container (`Channel[Int](4)`, `Box(v)`, `Arena(n)`; E0333 for `.new`), the website generated from the manual, a leak oracle and the test-runner panic race fixed. |
| (public tag, no internal drift) | `v4.7.0-alpha` | Windows as a first-class host with no Visual Studio needed, `--target` cross compilation to Linux, macOS and Windows from any host, precompiled runtime bundles with TLS and raylib, the pinned LLVM toolchain, system trust for HTTPS, and enums, closures, spawns and fixed-size arrays owning what they hold. |
| (public tag, no internal drift) | `v4.8.0-alpha` | `test "name" { ... }` blocks with `assert_eq` and a parallel, process-isolated `iron test`, `main(args: [String])` and `OS.env`, `break` and `continue`, the fuzz targets running nightly again with the parser hangs, crashes and analysis leaks they found fixed. |
| (public tag, no internal drift) | `v4.9.0-alpha` | The language server analyzes a buffer like `ironc check` (hover, definition, completion, signature help, rename, semantic tokens and inlay hints in function bodies), source-level debugging with `iron debug` and `--debug` in gdb, LLDB, the Visual Studio debugger and VS Code, error messages that propose a fix, and collections of nullable elements. |
| (public tag, no internal drift) | `v4.10.0-alpha` | Correctness found by testing everything the manual lists: for loops over iterables only (`range(n)`), narrowing through assignment, pattern bindings that borrow, leaks and pointer bugs fixed, errors that say what to write instead, and a spec coverage measure at 582 of 583 units. |
| (public tag, no internal drift) | `v4.11.0-alpha` | Debugging in VS Code, Neovim and Zed through one adapter (`iron dap`), with Iron names and values for every kind of variable and a stop on the line that panicked; completion, signature help, references and rename inside function bodies; four expression miscompiles found by a differential fuzzer fixed, and enums with explicit values carried by value. |
| (public tag, no internal drift) | `v4.12.0-alpha` | Debugging in Iron terms: Iron expressions in hover, watch and the debug console, Iron breakpoint conditions, hit counts and logpoints, Step Into that stays in Iron code, debugging a single test, and run / debug buttons in VS Code, Zed and Neovim. |
| (public tag, no internal drift) | `v5.0.0-alpha` | One debugger on every OS and editor: `iron dap` on Windows through LLVM's lldb-dap, panics that stop on the Iron line in gdb, LLDB and the Visual Studio debugger, no compiler temporaries in Locals; ironls without duplicate diagnostics and with `ironc check`'s strict errors; four program fuzzers and the 22 bugs they found fixed; E0328 for a list passed twice to a call with a `var` parameter. Editors accept ironls 5.x. |
| (public tag, no internal drift) | `v6.0.0-alpha` | An optional borrow checker (`//iron:borrow`, `borrow_check = "on"` / `"strict"`, `--report-borrow`) with rules B1-B5 and B7, summaries across calls and in library stubs; `shared`/`weak` replace `rc`/`weak rc`; no `&` and no `*var T` (addresses from context, `var` parameters by reference); `*unchecked Void` and `Ptr.of` replace `RawPtr`; `threadsafe`; `nocopy` lending; json, mysql, crypto and encoding modules. Editors accept ironls 6.x. |
| (public tag, no internal drift) | `v7.0.0-alpha` | A checkpoint of main: a function type states its return type (E0177); interface values are never copied implicitly (E0328); lock guards held only by locals and locks not taken twice (E0386, E0387); `Void` only as a result type (E0388); constraints satisfied only by `impl`; standard library internals private; capabilities (`//iron:caps`); borrow checker explanations, verified fixes, witness runs, contracts and a thread rule checked against a reference model; ml layers, optimizers, data loading, hooks and reproducible training, with the backend installed on first use. Editors accept ironls 6.x and 7.x. |
| (public tag, no internal drift) | `v8.0.0-alpha` | A checkpoint of main two days after v7.0.0-alpha: `Result[T, E]` in the prelude, with `String.to_int()` and `to_float()` returning `Result[_, ParseError]` and every `IO` operation and `FileHandle.open` returning `Result[_, IOError]`; `Simd[T, N]` and `Mask[T, N]` are the only spelling of the vector types (E0200, E0202 for the short names); an assignment target is a place (E0389); a value holding a `Mutex`, `Channel` or `RWLock` has a single owner (E0286); a private enum of another file cannot be constructed or matched (E0320); a library's globals are initialized in the programs that use it, and its stub declares its `pub` globals, keeps its private fields private and declares the private functions its generic code calls; borrow rules B1, B3 and the thread rule follow functions a callee keeps, `drop`, `copy` and `init` blocks, function values held by a local `val`, one list under two names, lists inside elements, a local copy of a global handle and methods that change a captured `var` (rules version 151); a guide and a stand-in for binding a Windows DLL under Wine; a quick subset of the suite on every pull request. Editors accept ironls 6.x, 7.x and 8.x. |
| (public tag, no internal drift) | `v9.0.0-alpha` | A checkpoint of main four days after v8.0.0-alpha: `net`, `http`, `websocket`, TLS, `json`, `url`, `encoding`, `crypto`, `mysql` and `os` return `Result` with error enums that keep the cause (`NetError`, `HttpError`, `WebSocketError`, `TlsError`, `JsonError`), and `String` positions panic while `index_of` returns `Int?`; `try` gives the value of an `Ok` and returns the `Err` (E0340 to E0347), and a `match` gives a value (E0396 to E0399); a `Result` dropped as a statement warns (W0620) and `--warnings-as-errors` stops a build; `take()` moves a local binding (E0337, E0338), `copy()` exists on every type, `Map.find` returns `V?`; a function with a `var` parameter has no function value (E0395); a type test does not narrow a binding other code can replace (E0348) and the narrowing of a field path ends at a call; a `match` arm may not replace its subject and a `for` body may not replace an element it reads (E0377); function and interface types handed to an `extern func` are `threadsafe` (E0841); `Task[Void]`; default builds hold, pin or stop where they read freed memory; sockets and HTTP handles survive a second close; the raylib binding is run and checked; `Decimal`, calendar dates and time zones, checked integer conversions, `IO.read_range` and an open `FileHandle` with `OpenMode` and `LineReader` (`FileHandle.open(path)` is gone); a field write on a call result (E0389), integer `match` arms that are constants of the subject's type (E0349, E0292) and holders of an interface value that are never copied implicitly (E0328); the turns of a parallel `for` are compared in every build (E0379) and a turn that writes its own element reaches no other (E0208); a write through a view ends the views of the part it replaces (E0370) and nothing is written through a read-only view (E0235); the VS Code extension is published on the Marketplace by the release workflow (rules version 170, stub borrow format 9). Editors accept ironls 6.x to 9.x. |
| (public tag, no internal drift) | `v10.0.0-alpha` | A checkpoint of main nine days after v9.0.0-alpha: a growable list of interface values has no view (E0220); a view is not the payload of an enum and a lambda is held to the view rules of a function signature (E0369); with the borrow checker on, a view is held against a change made through an interface method, a stored function value, a function given beside it, a `shared` handle without a name and a closure that is returned or kept (E0377); a closure or a task borrows a captured value that keeps a `nocopy` part in a list, a map or a set, or is rejected (E0328, E0286); a method that changes what `get` lends is a write of the collection for tasks and a parallel `for` (E0379, E0380, E0208); `Json.get` and `JsonDoc.get` are removed for `find`, and a float that is not finite is not written as JSON; the round of a `for` loop keeps what its element owns; a view behind a `shared` handle, of a global or of a part of a value given by value is held on every build (E0377, E0370), and a value changed while a call, a loop or a view uses it stops the program; `raylib` calls that can be refused return a `Result` and its lookups `T?`; `compress`, `binary`, `regex`, `csv`, `image`, `sqlite` (reads only) and every `torch::nn` module in `ml` (rules version 245, stub borrow format 17; every library must be rebuilt). Editors accept ironls 6.x to 10.x. **Current release.** |

Archived requirements files `.planning/REQUIREMENTS-v0.1.0.md`,
`.planning/REQUIREMENTS-v0.1.x.md`, and `.planning/REQUIREMENTS-v0.2.0.md`
retain their historical internal-scheme filenames on disk. Per the Phase 70
decision, archived filenames are NOT retroactively renamed — the filename
IS the historical name at time of archival.
