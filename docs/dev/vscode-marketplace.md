# Publishing the VS Code extension

The extension `IronLanguage.iron-lsp` (`editors/vscode`) is published on the
Visual Studio Marketplace from the packages attached to each tagged Iron
release. This page is the whole procedure. It replaces the v4 playbook and the
Marketplace part of the publisher checklist, which described one universal
package and a personal access token.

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
package with the Marketplace's pre-release flag. The rule, and what it means
for the tags that can follow, is in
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
2. **Iron LSP: Diagnose**: the resolved server path is inside the extension's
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

## Upload by hand (what is done today)

The owner uploads on the Marketplace's management page,
<https://marketplace.visualstudio.com/manage>, signed in with the Microsoft
account that owns the publisher `IronLanguage` (created on 2026-12-15).

1. The publisher's ID is part of the extension's identity
   (`IronLanguage.iron-lsp`), is written in `editors/vscode/package.json`
   (`"publisher": "IronLanguage"`, with these capitals) and inside every
   package (`Publisher="IronLanguage"` in `extension.vsixmanifest`), and
   cannot be changed. The Marketplace refuses a package whose publisher is
   not the one it is uploaded to.
2. **New extension**, **Visual Studio Code**, and upload the first of the four
   files. Then, on the extension's row, **Update**, and upload the next, until
   all four are there. Any order. The page shows the version once, with four
   target platforms.
3. Check each file against its `.sha256` before uploading it.
4. The Marketplace verifies each upload for a few minutes. Then
   <https://marketplace.visualstudio.com/items?itemName=IronLanguage.iron-lsp>
   shows the README, and `code --install-extension IronLanguage.iron-lsp
   --pre-release` installs it.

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
  version is deleted. A wrong package is corrected by the next Iron release.
- **Removing the extension reserves its name for ever**, for everybody,
  including this publisher. Unpublish instead: it hides the extension and
  keeps the name and the statistics.
- **The publisher ID and the extension name** (`IronLanguage`, `iron-lsp`) cannot
  be renamed. The display name (`Iron LSP`) and the description can change
  with any later version. The display name must be unique on the Marketplace;
  `Iron` alone is the display name of an unrelated extension.
- **A pre-release flag stays with its version.** A version uploaded as a
  pre-release cannot become a release; a release is a new, higher version
  without the flag.
- An extension with only pre-release versions installs through **Install
  Pre-Release Version**, or `--pre-release` on the command line. The plain
  **Install** of VS Code answers that there is no release version and offers
  the pre-release.

## Automated publishing (written out, not enabled)

Personal access tokens for the Marketplace were retired on 2026-12-01. The
automated path is Trusted Publishing: GitHub Actions proves which repository
and workflow is running, and the Marketplace gives that run a credential that
lasts 15 minutes. No secret is stored anywhere.

To enable it:

1. On the management page, open the publisher `iron-lang`, **Trusted
   Publishing**, **Create**, with:

   | Field | Value |
   | --- | --- |
   | Policy name | `iron-lang release` |
   | Repository owner | `victorl2` |
   | Repository | `iron-lang` |
   | Workflow filename | `release.yml` |
   | Environment | `marketplace` (optional; with it, the job below can require an approval) |

2. Add this job to `.github/workflows/release.yml`. It publishes the files the
   release already has, after the job that attaches them, and only for a
   release somebody published:

   ```yaml
     publish-vscode:
       # The four packages are attached by vscode-packages. Publish exactly those.
       if: github.event_name == 'release' && startsWith(github.event.release.tag_name, 'v')
       needs: [vscode-packages]
       runs-on: ubuntu-latest
       environment: marketplace
       permissions:
         contents: read
         id-token: write        # lets the job ask GitHub for the OIDC token
       steps:
         - uses: actions/checkout@v4
         - uses: actions/setup-node@v4
           with:
             node-version: 24
             cache: npm
             cache-dependency-path: editors/vscode/package-lock.json
         - name: Download and check the packages of this release
           env:
             GH_TOKEN: ${{ github.token }}
             TAG: ${{ github.event.release.tag_name }}
           run: |
             mkdir packages
             gh release download "$TAG" --dir packages --pattern 'iron-lsp-*.vsix' --pattern 'iron-lsp-*.vsix.sha256'
             (cd packages && sha256sum --check --strict ./*.sha256)
             test "$(ls packages/*.vsix | wc -l)" -eq 4
         - name: Publish
           working-directory: editors/vscode
           run: |
             npm ci
             npx vsce publish --oidc --skip-duplicate --packagePath ../../packages/*.vsix
   ```

   The pre-release flag and the target are inside each package, so the
   command does not repeat them. `--skip-duplicate` lets a rerun finish after
   a partial upload. `vsce` asks GitHub for a new OIDC token for each package,
   since a token can be exchanged once.

3. The first run that exchanges a token activates the policy for good.

Until this is enabled, nothing in the repository can publish: no workflow has
`id-token: write` for the Marketplace and no token exists.
