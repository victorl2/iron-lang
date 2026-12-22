# Publishing the VS Code extension

The extension `IronLanguage.iron-lsp` (`editors/vscode`), listed as **Iron
Language**, is on the Visual Studio Marketplace:
<https://marketplace.visualstudio.com/items?itemName=IronLanguage.iron-lsp>.
The packages attached to each tagged Iron release are published
automatically by `.github/workflows/publish-extension.yml` once the Release
workflow of that release has succeeded; the upload on the management page is
the fallback. This page is the whole procedure. It replaces the v4 playbook
and the Marketplace part of the publisher checklist, which described one
universal package and a personal access token.

## What a release has

Four packages, one per platform, each with a `.sha256` beside it:

| Release asset | Marketplace target | Bundled server asset |
| --- | --- | --- |
| `iron-lsp-linux-x64-X.Y.Z.vsix` | `linux-x64` | `ironls-vX.Y.Z[-pre]-linux-x86_64.tar.gz` |
| `iron-lsp-darwin-arm64-X.Y.Z.vsix` | `darwin-arm64` | `ironls-vX.Y.Z[-pre]-macos-aarch64.tar.gz` |
| `iron-lsp-darwin-x64-X.Y.Z.vsix` | `darwin-x64` | `ironls-vX.Y.Z[-pre]-macos-x86_64.tar.gz` |
| `iron-lsp-win32-x64-X.Y.Z.vsix` | `win32-x64` | `ironls-vX.Y.Z[-pre]-windows-x86_64.zip` |

Each holds the extension, the `ironls` of the release for that platform, byte
for byte, and the standard library of the tag. The target is written inside
the package (`TargetPlatform` in `extension.vsixmanifest`), so the Marketplace
knows which platform a file is for without being told.

`X.Y.Z` is the numbers of the tag, and a tag with a pre-release suffix gives a
package with the Marketplace's pre-release flag. A release that was
[repackaged](#repackage-a-release) also has the packages of each repackaging,
under the next patch numbers; the highest is the one on the Marketplace. The
rule, and what it means for the tags that can follow, is in
[Versioning](../versioning.md#the-vs-code-marketplace-version).

There is no package for Linux arm64, Windows arm64 or Alpine, because there is
no `ironls` release for them, and no universal package: VS Code on those
platforms does not find the extension.

## Build the packages

For a release that has them, download them from the release. To build or
rebuild them from the release's own assets:

```sh
git checkout vX.Y.Z-alpha        # the extension as tagged
scripts/vscode-release-packages.sh vX.Y.Z-alpha dist/vscode
```

The script downloads the four `ironls` archives of the release, checks each
against its published `.sha256`, takes the standard library from the tag with
`git archive`, packages, and checks that each package holds the downloaded
server. It uploads nothing. One package of the platform you are on, from a
server you built:

```sh
cd editors/vscode && npm ci
IRONLS_PATH=../../build/ironls npm run package      # writes iron-lsp.vsix
```

`editors/vscode/package.mjs` documents the other variables. The version comes
from the server (`ironls --version --json`), never from the command line, so a
package cannot claim a release its server is not from.

## Repackage a release

To change the extension of a release that is already on the Marketplace
without a new Iron release (the icon, the README, the manifest, a fix in the
extension's own code): the same `ironls` and standard library, the next patch
number. `v8.0.0-alpha` was uploaded as 8.0.0 and repackaged as 8.0.1 for the
icon.

1. On `main`, with the change to the extension: add one to the release's
   count in `repackagings` in `editors/vscode/marketplace.mjs` (a new line
   for a first repackaging), set `version` in `editors/vscode/package.json`
   and `package-lock.json` to the new number, and add its entry to
   `editors/vscode/CHANGELOG.md`. `npm run package` runs the tests that hold
   the three together.
2. Build from that checkout, not from the tag:

   ```sh
   scripts/vscode-release-packages.sh v8.0.0-alpha dist/vscode      # the latest repackaging: 8.0.1
   scripts/vscode-release-packages.sh v8.0.0-alpha dist/vscode 0    # 8.0.0 again, for comparison
   ```

   The script refuses a repackaging that is not recorded, and checks as
   always that each package holds the release's server byte for byte.
3. Check the packages as below, then attach them to the same release with
   `gh release upload <tag> dist/vscode/iron-lsp-*-8.0.1.vsix*`, never with
   `--clobber`, and never deleting the files of the version before: they are
   what the Marketplace has.
4. Start **Publish extension** by hand with the tag, first with `dry_run`
   on (read the plan), then off: no Release run starts it for a
   repackaging. `publish-plan.mjs` takes the latest repackaging of the tag,
   ignores the files of its earlier versions, and uploads the four because
   their number is higher than what is listed. If the workflow cannot run,
   [upload by hand](#upload-by-hand-fallback).

The next Iron release must take numbers above the repackaging
([Versioning](../versioning.md#the-vs-code-marketplace-version)).

## Check a package before it is uploaded

```sh
unzip -l dist/vscode/iron-lsp-linux-x64-X.Y.Z.vsix          # what this package holds
unzip -p dist/vscode/iron-lsp-linux-x64-X.Y.Z.vsix extension.vsixmanifest   # version, target, pre-release flag
(cd editors/vscode && npx vsce ls --no-dependencies)        # the extension's own files, without server and library
```

A package holds exactly: `package.json`, `readme.md`, `changelog.md`,
`LICENSE.txt`, `icon.png`, `language-configuration.json`, `dist/extension.js`,
`snippets/iron.code-snippets`, `syntaxes/iron.tmLanguage.json`,
`server/bin/ironls` (`ironls.exe` on Windows) and `server/lib/stdlib/**/*.iron`.
No source map, no TypeScript, no test, no `node_modules`.

Run the editor suite against the package as VS Code installs it, on every
platform you can:

```sh
cd editors/vscode && npm ci && npx tsc -p . --outDir out
IRON_VSCODE_VSIX=../../dist/vscode/iron-lsp-linux-x64-X.Y.Z.vsix \
  IRON_E2E_EXPECT_IRON=X.Y.Z-alpha xvfb-run -a node ./out/test/runTest.js   # no xvfb-run on macOS and Windows
```

`IRON_VSCODE_VSIX` makes the runner install the file with VS Code's own
command line into an empty extensions directory and a new profile, and run
every suite against that installation: the checks of
`test/e2e/installed.test.ts`, the editor providers, tasks, debugging, and the
development channel. Put the release's `iron` first on `PATH` and name its
version in `IRON_E2E_EXPECT_IRON` to check that the extension finds the
release's CLI and that server and CLI agree.

By hand, on macOS and on Windows, with the release's CLI installed:

1. `code --install-extension iron-lsp-<target>-X.Y.Z.vsix`, open a folder with
   an `.iron` file. The status bar reads `Iron X.Y.Z-alpha: Running | release
   | CLI X.Y.Z-alpha`.
2. **Iron: Diagnose**: the resolved server path is inside the extension's
   own directory, under `server/bin`.
3. A misspelled name is underlined; completion after `IO.` lists the file
   functions; hover on a function shows its signature; **Go to Definition** on
   `IO.read_file` opens `io.iron` inside the extension's `server/lib/stdlib`;
   **Format Document** changes a badly indented file.
4. **Run** above `main` prints the program's output; **Debug** stops on a
   breakpoint (`iron debug --check` first).
5. macOS: the server starts without a Gatekeeper prompt. Windows: no SmartScreen
   prompt for `ironls.exe`.
6. Set `iron.channel` to `dev` and run **Iron: Check for Updates**: the
   extension offers the development build, installs it and asks for a reload.
   Before that, check that the `dev` packages name the same extension
   (`Publisher="IronLanguage"`, `Id="iron-lsp"`):

   ```sh
   gh release download dev --pattern 'iron-lsp-linux-x86_64.vsix' &&
     unzip -p iron-lsp-linux-x86_64.vsix extension.vsixmanifest | grep -o '<Identity[^>]*>'
   ```

   The extension itself refuses a development package of another publisher
   or name, before installing anything, with a warning that names both.

## How a release is published

Personal access tokens for the Marketplace were retired on 2026-12-01. The
automated path is Trusted Publishing: GitHub Actions proves which repository,
workflow and environment is running, and the Marketplace gives that run a
credential that lasts 15 minutes. No secret is stored anywhere.

`.github/workflows/publish-extension.yml` uploads the packages of every
tagged release. History: 8.0.0 (the packages of `v8.0.0-alpha`) was uploaded
by hand on 2026-12-15. Of 8.0.1, `darwin-arm64` and `linux-x64` were uploaded
by hand and `darwin-x64` and `win32-x64` by the workflow, started by hand
(run 49699754485, 2026-12-16), which proved the token exchange and the
upload. 9.0.0 (the packages of `v9.0.0-alpha`) was uploaded for the four
targets on 2026-12-22 by the workflow, started by hand (dry run 51081909967,
then run 51082131969), because nothing had started it for that release
(#2678).

### What the workflow does

It starts when the Release workflow has finished for a published release
(`workflow_run`), and does nothing unless that run succeeded as a whole, so
nothing is uploaded when a build, a test, an archive check or the packaging
of the release failed. It is the last thing that happens to a release.

1. `plan`, without any credential: resolves the tag (the tag must be the
   commit the Release run built, and the release must not be a draft),
   downloads the packages and their checksums from the release, and runs
   `editors/vscode/publish-plan.mjs`. That refuses unless there are exactly
   four packages of the version to publish, each matching its `.sha256` and the tag: publisher
   `IronLanguage`, name, the tag's Marketplace version (its latest
   repackaging when it has one; the packages of its earlier versions are
   ignored), its target, and the pre-release flag the tag implies. It then asks the Marketplace's public
   listing which versions exist:
   - the extension is not listed, or the listing cannot be read: refused;
   - a higher version is listed: refused;
   - every listed version is lower: all four packages are uploaded;
   - this version is the highest listed: only the targets that are not listed
     are uploaded. This is how a rerun finishes a partial upload.
2. `publish`, in the environment `marketplace`, with `id-token: write`, only
   on `main`: repeats the plan on the files it received, then runs
   `vsce publish --oidc --skip-duplicate --packagePath <file>` once per
   package. `vsce` exchanges a new OIDC token for each package. It is the
   `vsce` locked in `editors/vscode/package-lock.json` (4.1.1 or later:
   `--oidc` does not exist before 4.1).

To try the path without uploading, start the workflow by hand
(**Actions**, **Publish extension**, **Run workflow**) with a tag and
`dry_run` on, which is the default: `plan` runs and prints what would be
uploaded, `publish` does not run. A dry run does not exchange a token, so it
does not prove the policy; the first real run does. With `dry_run` off the
same manual run publishes, for a release whose automatic run was missed.

### What exists

1. On the management page, the publisher `IronLanguage` has a **Trusted
   Publishing** policy, active since its first token exchange (2026-12-16).
   The policy belongs to the publisher, not to an extension.

   | Field | Value |
   | --- | --- |
   | Policy name | `iron-lang publish-extension` (free text) |
   | Provider | GitHub Actions |
   | Repository owner | `victorl2` |
   | Repository | `iron-lang` |
   | Workflow | `publish-extension.yml` |
   | Environment | `marketplace` |

   The values are compared exactly. The policy trusts one workflow file,
   which is why publishing is not a job of `release.yml`; renaming the file
   or the environment stops publishing until the policy is changed to match.
2. In the repository's settings, **Environments**, `marketplace` exists,
   with its deployment branches restricted to `main` and no required
   reviewer, by the owner's decision: publishing is automatic.

Nothing else in the repository can publish: no other workflow has
`id-token: write` for the Marketplace, and no token exists.

### Not exercised yet

The `workflow_run` start has never published a release. `v9.0.0-alpha` was
the first tagged release after it was written, and it did not apply there:
the Release run of the `release` event failed in `test`, and the run that
built the packages (50783117430, 2026-12-21) was started by hand and ended
`failure`, because one macOS job was never given a runner (#2678). Every
**Publish extension** run after the two was `skipped`, as the conditions
below say, until it was started by hand. The next tagged release whose Release run succeeds as a whole is
the first run of this start; step 9 of the
[release runbook](release-runbook.md) says what to look at.

The `vscode-packages` job of `release.yml` has run once for a release, in
that same run: it built and attached the four packages of 9.0.0, and
`publish-plan.mjs` accepts all four.

### What stops automatic publishing

- **The Release run did not end with `success` as a whole.** Any failed or
  cancelled job counts, including a macOS job that was never given a runner
  (#2707). `plan` does not run, and nothing is published.
- **Release was started by hand** (`workflow_dispatch`) instead of by
  publishing the release: only a run for the `release` event starts
  publishing. A last job of `release.yml` that starts it for such a run is
  written and waits on #2678 for a push that may change workflow files;
  until it is there, start Publish extension by hand as below.
- **A repackaging**: no Release run happens, so nothing starts the workflow.
- **`plan` refuses**: a package is missing or does not match its `.sha256`
  or the tag, the tag is not the commit the Release run built, the release
  is a draft, or the listing shows a higher version or cannot be read.

In each case: fix the cause or attach the missing packages
(`scripts/vscode-release-packages.sh <tag>`, then `gh release upload <tag>
dist/vscode/*`, never `--clobber`), then **Actions**, **Publish extension**,
**Run workflow** with the tag, first with `dry_run` on (read the plan), then
off.

### When an upload fails halfway

Run the failed workflow again (or start it by hand with the tag and
`dry_run` off). Targets the Marketplace lists are skipped by the plan; a
target that was uploaded a moment ago and is still being verified is not
listed yet, and `--skip-duplicate` skips it. If the Marketplace refused a
package for its content, that version is spent for that target: the fix is
a [repackaging](#repackage-a-release) or the next Iron release.

## Upload by hand (fallback)

Used only when the workflow cannot run (GitHub Actions or the Trusted
Publishing policy is unavailable) and the release cannot wait.

The owner uploads on the Marketplace's management page,
<https://marketplace.visualstudio.com/manage>, signed in with the Microsoft
account that owns the publisher `IronLanguage` (created on 2026-12-15).

1. The publisher's ID is part of the extension's identity
   (`IronLanguage.iron-lsp`), is written in `editors/vscode/package.json`
   (`"publisher": "IronLanguage"`, with these capitals) and inside every
   package (`Publisher="IronLanguage"` in `extension.vsixmanifest`), and
   cannot be changed. The Marketplace refuses a package whose publisher is
   not the one it is uploaded to.
2. The extension exists, so every file goes through **Update** on the
   extension's row, one after the other, until all four are there. Any
   order. The page shows the version once, with four target platforms.
   (**New extension** was used once, for the first file of 8.0.0.)
3. Check each file against its `.sha256` before uploading it.
4. The Marketplace verifies each upload for a few minutes. Then
   <https://marketplace.visualstudio.com/items?itemName=IronLanguage.iron-lsp>
   shows the README, and `code --install-extension IronLanguage.iron-lsp
   --pre-release` installs it.

After a manual upload, a later run of **Publish extension** for the same tag
prints `skip` for the targets that are listed.

### Capitals in the identifier

The identifier is written `IronLanguage.iron-lsp`, as the Marketplace shows
it, in the manifest, in the documentation and in the source. Neither side
distinguishes case when it looks an extension up:

- The Marketplace answers `itemName=ironlanguage.iron-lsp` and any other
  capitalization with the same extension, in the web page and in the query
  VS Code sends (checked on 2026-12-15 with another publisher that has
  capitals in its ID).
- `code --install-extension`, `--uninstall-extension` and
  `vscode.extensions.getExtension` accept any capitalization (VS Code 1.109.5).
- VS Code itself writes the identifier in lower case: the installed directory
  is `~/.vscode/extensions/ironlanguage.iron-lsp-X.Y.Z[-target]`, and
  `code --list-extensions` prints `ironlanguage.iron-lsp`. Scripts and tests
  that look at the extensions directory use the lower-case name
  (`editors/vscode/test/runTest.ts`).

## What cannot be undone

- **A version number is used once.** After `8.0.0` is uploaded for a target,
  no other file can be uploaded as `8.0.0` for that target, even after the
  version is deleted. A wrong package is corrected by a
  [repackaging](#repackage-a-release) under the next patch number when the
  extension is wrong, and by the next Iron release when the server or the
  standard library is.
- **Removing the extension reserves its name for ever**, for everybody,
  including this publisher. Unpublish instead: it hides the extension and
  keeps the name and the statistics.
- **The publisher ID and the extension name** (`IronLanguage`, `iron-lsp`) cannot
  be renamed. The display name (`Iron Language`) and the description can
  change with any later version. The display name must be unique on the
  Marketplace; `Iron` alone is the display name of an unrelated extension.
  Inside the editor the extension uses the short prefix `Iron`: commands read
  **Iron: ...**, and the settings section is **Iron**.
- **A pre-release flag stays with its version.** A version uploaded as a
  pre-release cannot become a release; a release is a new, higher version
  without the flag.
- An extension with only pre-release versions installs through **Install
  Pre-Release Version**, or `--pre-release` on the command line. The plain
  **Install** of VS Code answers that there is no release version and offers
  the pre-release.
