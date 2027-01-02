# Release Runbook

> Phase 7 Plan 07-08 (HARD-24 + D-16). Step-by-step procedure for cutting
> an iron-lang release. The tag cut itself is human-gated; everything
> else is automated via `.github/workflows/release.yml`.

A release is the one place the full CI runs as part of the procedure: start
Full CI on the commit to release, wait until every run it started is green,
then publish (steps 5 and 6). Pull requests run only the quick check, and a
push to main only builds and publishes the development release
([ci-gates.md](ci-gates.md)).

## Versions

CMake follows the first-parent history to the nearest `vX.Y.Z[-pre]` release
tag. A tagged build reports that version. Each subsequent main commit adds
one to the distance, for example `6.0.0-alpha.dev.153+g80c13002`. The
number compares numerically, after alpha and before beta. After a stable tag
development builds use the next patch with `-dev.N`. Each new tag resets
the distance. `dev` and `toolchain-*` are distribution tags.

Use a full checkout for publishing. Source trees without a reachable release
tag use `VERSION` with distance zero. A source archive reports its commit
as `unknown`. All three programs support `--version --json`. The fields
are `version`, `base`, integer `dev`, full `commit` and UTC build `date`.

## Development builds

The release workflow builds native archives and platform VSIX packages from one
revision. Its development jobs stage the assets for one day. The publisher
checks their names, sizes and checksums before publishing a draft as a
prerelease. Clients read `releases/download/dev/manifest.json`.

The manifest at `https://github.com/victorl2/iron-lang/releases/download/dev/manifest.json`
contains `version` (full SemVer), `commit` (full Git SHA), `date` (UTC
`YYYY-MM-DD`) and an `assets` array. Each item has `name`, integer byte
`size` and lowercase hexadecimal `sha256`. Resolve names relative to the
manifest URL. Retry later if the manifest is temporarily absent.

The publisher uploads to a private staging draft and compares GitHub's digests
with the manifest. It parks the previous release as a rollback draft, moves
the channel tag, makes the checked draft public at the fixed URL, then deletes
the previous release. The fixed URL can briefly return HTTP 404. Recovery
keeps a complete public release. During a handoff it exposes the complete
build selected by the channel tag, falling back to the rollback copy when
the tag is missing. It restores missing tags and removes obsolete drafts. Recovery
runs before publication and independently after a failed or cancelled main
run, under the same publication lock.

To exercise the handoff on a branch, dispatch the Release workflow twice on
`dev-test`. Verify the manifest and its assets on both runs, then remove
the scratch release and tag. A maintainer can precreate the scratch ref
when testing commits with workflow changes. To republish main explicitly,
use the same dispatch with `--ref main -f scratch_tag=dev`.

```sh
gh workflow run release.yml --ref "$(git branch --show-current)" -f scratch_tag=dev-test
gh release delete dev-test --cleanup-tag --yes
```

## v1.2.0-alpha.7 — first Core-Value-gated release

This is the first release cut after the full LSP + editors stack lands.
It is published from a `main` SHA where Full CI is green
(see `docs/dev/ci-gates.md`), including the `parity` gate.

## Prerequisites (one-time per maintainer)

- [ ] Apple Developer Program account + 5 GitHub secrets configured
      per `docs/dev/apple-notarization-setup.md`:
      `APPLE_DEV_ID_APP_CERT`, `APPLE_DEV_ID_APP_CERT_PASSWORD`,
      `APPLE_DEV_ID_APP_IDENTITY`, `APPLE_ID_USERNAME`,
      `APPLE_ID_APP_PASSWORD`, `APPLE_TEAM_ID`.
- [ ] The Marketplace publisher `IronLanguage` exists and belongs to the
      owner's account, its Trusted Publishing policy and the GitHub
      environment `marketplace` exist; no token is needed
      ([Publishing the VS Code extension](vscode-marketplace.md#what-exists)),
      and the Zed Registry namespace is claimed per
      `docs/dev/publisher-namespace-checklist.md`.
- [ ] Branch protection configured on `main` per
      `docs/dev/ci-gates.md` — the required status check wired,
      "Do not allow bypassing the above settings" checked.
- [ ] Local clone has push access to `origin`. Release tags push
      directly to `origin` — do not push tags from a fork.

## Cutting the release (v1.2.0-alpha.7)

Checklist; each line is a step below.

- [ ] the local checks pass, and the GPU run passes on a machine with a GPU and is recorded (1)
- [ ] `VERSION`, the CMake version, `CHANGELOG.md` and the release notes are merged (2 to 4)
- [ ] Full CI is green on the commit to release, its tag is pushed and the release is published, not yet latest (5 to 6)
- [ ] the site flip pull request is opened at once after the tag is pushed (10)
- [ ] `release.yml` has published every asset, every checksum matches, the install test passes,
      and the release is made latest (6 to 8)
- [ ] the extensions are published (9)
- [ ] the site describes this release: `python3 scripts/check_site_release.py --no-markers`
      passes, the hero excerpts are the release's, and `python3 scripts/check_site_release.py --live`
      shows the new version (10)
- [ ] announced (11)

### 1. Run the local checks

The full CI runs in step 5. Before that, verify locally:

```
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DIRON_BUILD_LSP=ON
cmake --build build -j4
export IRON_TEST_NO_RESULT_CACHE=1   # a release runs every test (docs/dev/test-result-cache.md)
ctest --test-dir build -L phase-m6-invariant --output-on-failure
ctest --test-dir build -R 'test_parity_ironc_lsp(_fmt)?$' --output-on-failure
bash tests/lsp/invariant/test_phase7_audit.sh
```

All must pass. `IRON_TEST_NO_RESULT_CACHE=1` stays set for every test run
of the release: no test is skipped because it passed before with the same
inputs.

Then the GPU run, on a machine with an NVIDIA GPU: no CI runner has one, so
nothing in step 5 touches CUDA.

```
iron ml install cu132                # the package of this commit's bridge ABI
scripts/ml/gpu_run.sh build
```

Every step must pass; a skipped step fails the run. Add the record it
prints to [ml-gpu-run.md](ml-gpu-run.md) in the version-bump pull request
(step 4). A red step stops the release like a red Full CI run.

### 2. Set the archive fallback

Set the numeric `project(iron VERSION ...)` in CMake and the full release
version in `VERSION` before tagging. Check the tagged build with
`iron --version --json`.

Set `version` in `editors/vscode/package.json` and `package-lock.json` to the
numbers of the release (`8.1.0` for `v8.1.0-alpha`): `npm run package` fails
when it differs from `VERSION`. The numbers must be higher than those of
every earlier tag, and no earlier tag may have the same numbers with another
suffix: the Marketplace takes a number once
([Versioning](../versioning.md#the-vs-code-marketplace-version)). A patch
release also goes above the repackagings of the release before it
(`repackagings` in `editors/vscode/marketplace.mjs`): after 8.0.1 repackaged
`v8.0.0-alpha`, the next patch release is `v8.0.2-alpha`.

```sh
git tag -l 'v8.1.0*'      # must print nothing before v8.1.0-alpha is cut
```

### 3. Update `CHANGELOG.md`

Plan 07-08 Task 2 added the `## v1.2.0-alpha.7` section covering Phase
1-7 highlights. For subsequent releases, append a new section. The
release-notes generation in `.github/workflows/release.yml` reads the
matching CHANGELOG section when building the GitHub Release body.

### 4. Merge the version-bump PR

- Requires: the `quick` check green.
- Squash-merge into `main`.

### 5. Run Full CI, then cut the tag

From a clean local checkout of `main`, start Full CI on it:

```
git checkout main
git pull --ff-only
gh workflow run full-ci.yml -f ref=main    # -f long=true adds soak, fuzz and leaks
```

Full CI starts every test workflow on `main`, each with its whole suite,
and its run summary names the commit they test and the workflows it
started. Wait until every one of them has finished green:

```
gh run list --commit <sha> --event workflow_dispatch
```

A red run stops the release: fix it on `main` and run Full CI again. When
all are green, tag that commit, not a later `main`:

```
git tag -a v1.2.0-alpha.7 -m "Release v1.2.0-alpha.7" <sha>
git push origin v1.2.0-alpha.7
```

**Do not force-push tags.** Once published, a tag is immutable —
see rollback section.

### 6. Publish the release and monitor `release.yml`

Only when Full CI is green, publish the release of the tag:

```
gh release create v1.2.0-alpha.7 --verify-tag --latest=false --title "<title>" \
  --notes-file docs/release/v1.2.0-alpha.7.md
```

`--latest=false` keeps the previous release as latest until step 7 has
checked the assets. `install.sh` and `install.ps1` without a version, and the
Zed extension, take the release GitHub marks latest; a release made latest
before its archives are uploaded makes every such install fail with a 404.
v9.0.0-alpha was created latest at 06:36 UTC and its archives were uploaded
at 11:28, after the packaging run had failed and was run again; latest had to
be put back to v8.0.0-alpha by hand meanwhile (#2632). Nothing in `release.yml`
or `publish-extension.yml` reads the latest flag: both start from the
`release: published` event and name the tag.

Publishing it triggers `.github/workflows/release.yml`, which runs its own
`test` job and the package checks before it uploads anything. Expected
duration is ~30-45 minutes end-to-end, dominated by:

- macOS notarization wait: 5-20 minutes per `ironls` tarball while
  Apple's staple step polls the notarization service.
- The build matrix: Linux x86_64, macOS arm64 and x86_64, Windows x86_64,
  the runtime archives (Linux arm64 too) and the ml bridges.

Watch the run under **Actions → release** for the v1.2.0-alpha.7 tag.

The `test` job of this run leaves out `site_release_static` and
`site_release_tests` (the `-E` of its step "Run unit tests"). At a freshly
pushed tag both compare the site's sources with the tag being released, and
the site describes the previous release until step 10 has merged, so no
commit can pass them both before and after its tag (#2632). They run in Full
CI before the tag (step 5) and in every quick check. Do not put them back in
this job, and do not move the site flip before the tag to make them pass.

If a job of the run fails or is cancelled, fix the cause on `main` and build
the missing assets again with
`gh workflow run release.yml --ref main -f tag=<tag>` (#2642). After such a
run Publish extension must be started by hand (step 9). A cancelled
job that ran no step uploaded and replaced nothing: confirm it in step 7 by
the checksum of each of its assets, which must equal its `.sha256` and the
`sha256` line in the log of the job that uploaded it
(`gh api repos/victorl2/iron-lang/actions/jobs/<id>/logs`). For v9.0.0-alpha
the macOS arm64 ml bridge was cancelled in the second run; the asset is the
first run's, `198252c5...` in all three places (#2678).

### 7. Verify published assets, test the install, make the release latest

`gh release view <tag> --json assets -q '.assets[].name'` lists the assets.
v9.0.0-alpha has 43, and a release has the same shape (`<ver>` is the tag
without its `v`, `X.Y.Z` its numbers):

- the installers and the grammar: `install.sh`, `install.ps1`, `iron.wasm`;
- the compiler: `iron-<ver>-{linux-x86_64,macos-arm64,macos-x86_64}.tar.gz`
  and `iron-<ver>-windows-x86_64.zip`;
- the runtime for cross builds:
  `iron-rt-<ver>-{linux-arm64,linux-x86_64,macos-arm64,macos-x86_64,windows-x86_64}.tar.gz`;
- the language server: `ironls-v<ver>-{linux-x86_64,macos-aarch64,macos-x86_64}.tar.gz`
  and `ironls-v<ver>-windows-x86_64.zip`; the two macOS ones must be signed,
  notarized and stapled (step 8);
- the ml bridges: `iron-ml-bridge-<ver>-{linux-x86_64-cpu,linux-x86_64-cu132,macos-arm64-cpu}-abi<N>.tar.gz`;
- the VS Code packages: `iron-lsp-{linux-x64,darwin-arm64,darwin-x64,win32-x64}-X.Y.Z.vsix`;
- beside each of the 20 archives and packages a `.sha256`.

Check every archive against its sidecar (some sidecars hold only the digest,
some the digest and the name, the two of the Windows zips end in CRLF):

```sh
mkdir /tmp/assets && cd /tmp/assets && gh release download <tag> -R victorl2/iron-lang
for s in *.sha256; do f=${s%.sha256}
  [ "$(tr -d '\r' < "$s" | awk '{print $1}')" = "$(sha256sum "$f" | awk '{print $1}')" ] || echo "BAD $f"
done                                  # prints nothing
```

Then test the install as a user gets it, each time with an empty `HOME`
(the installer writes `$HOME/.iron`), on Linux:

```sh
HOME=/tmp/h1 sh install.sh --version <tag>        # the downloaded asset; "Checksum verified."
curl -fsSL https://ironlang.dev/install.sh -o site-install.sh && cmp site-install.sh install.sh
HOME=/tmp/h2 sh site-install.sh --version <tag>
HOME=/tmp/h1 /tmp/h1/.iron/bin/iron --version --json   # the version and the commit of the tag
```

Build and run a program with each (`docs/examples/native_failure.iron` uses
`try` and a `match` that gives a value; `iron run` and `ironc build`, which
downloads the toolchain into the empty home), and run
`MD_FILE=docs/handling-failure.md HOME=/tmp/h1 scripts/test_doc_examples.sh /tmp/h1/.iron/bin/iron`.
On Windows the same with `install.ps1 -Version <tag>`, with `USERPROFILE`
pointing at an empty directory.

When the assets and the install test pass, make the release latest, then
run the installer once more without a version (it must install the new
release):

```sh
gh release edit <tag> --latest
HOME=/tmp/h3 sh install.sh && HOME=/tmp/h3 /tmp/h3/.iron/bin/iron --version
```

### 8. Verify notarization on a macOS machine

Use the language server archive from step 7 for the Mac's architecture.
Set `tag` to the release tag, including its leading `v`.

```sh
case "$(uname -m)" in arm64) arch=aarch64 ;; x86_64) arch=x86_64 ;; esac
tar -xzf "ironls-${tag}-macos-${arch}.tar.gz"
codesign --verify --verbose=2 ./ironls     # must report "valid on disk"
spctl --assess --type execute --verbose ./ironls   # must report "accepted"
xcrun stapler validate ./ironls                  # must report "stapled and validated"
```

If any of these fail, the notarization pipeline has a bug — do not
announce the release; open an incident.

### 9. Publish the extensions

**VS Code.** Publishing is automatic: nothing is uploaded by hand. After the
Release run has finished, check:

1. The release has four packages, `iron-lsp-<target>-X.Y.Z.vsix` with a
   `.sha256` each (job `vscode-packages`), where `X.Y.Z` is the numbers of
   the tag ([Versioning](../versioning.md#the-vs-code-marketplace-version)).
2. A **Publish extension** run started by itself when the Release run ended,
   and its summary lists four `Uploaded` lines. It starts by itself only for
   a Release run of event `release` that succeeded as a whole (the `if:` of
   its job `plan`): after a failed or cancelled job, or when the assets were
   built by `gh workflow run release.yml --ref main -f tag=<tag>`, it is
   `skipped` and must be started by hand.
3. Some minutes later the listing has X.Y.Z for the four targets. Without
   any credential:

   ```sh
   gh release download <tag> --pattern 'iron-lsp-*.vsix*' --dir /tmp/vsix
   node editors/vscode/publish-plan.mjs <tag> /tmp/vsix    # four skip lines once all are listed
   ```

If 1 is missing, build the packages from the release's own assets with
`scripts/vscode-release-packages.sh <tag>`, attach them with
`gh release upload <tag> dist/vscode/*` (never `--clobber`), then start
**Publish extension** by hand with the tag. If 2 did not start or failed,
start it by hand with the tag, first with `dry_run` on (read the plan), then
off. v9.0.0-alpha was the first release with the `vscode-packages` job: its
four packages were built and attached by the second Release run, but that
run was a dispatch with one cancelled job, so Publish extension did not
start by itself. It was started by hand on 2026-12-22 (run 51082131969), and
the Marketplace lists 9.0.0 for the four targets (#2678).

To change only the extension of a release that is already
uploaded, repackage it under the next patch number
([Repackage a release](vscode-marketplace.md#repackage-a-release)). A version
number cannot be uploaded twice and a removed extension name is reserved for
ever: [Publishing the VS Code extension](vscode-marketplace.md) has what
stops automatic publishing and the fallback.

**Zed.** Per `docs/dev/publisher-namespace-checklist.md`, the Zed Registry
publish is a pull request to the registry, made by hand against the tagged
source.

### 10. The site describes this release

ironlang.dev describes the latest release, and a tag push does not deploy
it (`docs/dev/site-and-releases.md`). The flip comes after the tag and never
before it, but at once: from the push of the tag until this step's pull
request merges, `site_release_static` and `site_release_tests` fail on
`main` and in the quick check of every pull request (#2630), since main then
descends from a tag the site does not describe yet. Open the pull request as
soon as the tag is pushed, without waiting for the assets:

```
python3 scripts/released_docs.py release             # what was marked unreleased is released now
python3 scripts/check_raylib_reference.py --fix-links  # the raylib reference links the binding at the new tag
python3 scripts/released_docs.py lock --update       # docs/site/released-text.lock: the text published from now on
python3 scripts/check_site_release.py --static   # needs no archive
python3 scripts/check_site_release.py --no-markers   # the site's sources, checked with the new release
```

The first three commands and the static check need no archive. The last
downloads the release's archive for the machine (Linux or macOS), so it runs once `release.yml` has
uploaded it, or earlier with `--compiler <iron built from the tagged
commit>`; if the assets are late, merge what the static check passes and
run the full check in a second pull request. `--no-markers` holds only while
main has no unreleased passage; after the next one is marked, run the check
without it.

The full check also compares the hero excerpts of the landing page
(`docs/site/content/hero/`) with what the release produces: regenerate them
with the released compiler as `docs/site/content/hero/README.md` says and
commit them in the same pull request (for v9.0.0-alpha this was missed and
done later, #2678).

The [Handling failure](../handling-failure.md) guide must match the
release: after the commands above its page shows every section (`try`,
a `match` that gives a value, the worked example) and no "arrive with the
next release" note, and `MD_FILE=docs/handling-failure.md
scripts/test_doc_examples.sh` passes with the released compiler. The
landing page's Failure sample (`docs/examples/native_failure.iron`, with
its output in `scripts/check_branding.py` and `docs/site/src/pages/Home.tsx`)
and the networking sample (`docs/site/content/samples/http_service.iron`)
are written with the forms of the release they describe: rewrite them
with `try` and a `match` that gives a value once the release has both.

Merge the result (the merge deploys the site; with nothing to merge, run
`gh workflow run pages.yml --ref main`), wait for the `Deploy Website` run,
then:

```
python3 scripts/check_site_release.py --live         # the deployed site shows the new version
```

### 11. Announce

- Update the project README headline if v1.2.0-alpha.7 is the first
  external-user-facing tag (it is).
- Post to whichever channels the project uses (none yet at alpha.7;
  Discord/Mastodon/HN for v1.2.0 proper).

## Rollback (if a post-release bug is found)

- **Never** rewrite the `v1.2.0-alpha.7` tag. Extensions, package
  managers, and downstream users may already be pinned to the hash.
- Instead: land the fix on `main`, bump to `v1.2.0-alpha.7.1` via a
  new tag, and cut a patch release. Extensions with the pin
  `>= 1.2.0, < 2.0.0` accept the patch without user action.

## Post-v1 increment policy (per D-16)

- `1.2.0-alpha.7 → 1.2.0` (drop alpha suffix) when **all** of:
  - ≥ 3 external users have run ironls for ≥ 24 hours with no crash;
  - ≥ 2 weeks have elapsed since `1.2.0-alpha.7`;
  - No critical bug is open;
  - Zed Linux e2e is green (currently advisory; see CONTEXT D-07).
- Thereafter: semver. MAJOR on breaking LSP contract changes, MINOR
  on new request/notification surface, PATCH on fixes.

## Operating costs to track

- Apple Developer Program: $99/year (HARD-21 unblocks macOS signing).
- GitHub Actions minutes: 8-hour nightly soak × 2 runners, nightly fuzz
  and leak runs, the quick check on every PR, the development build on
  every push to main, and Full CI once per release. Fits within the
  free-tier allowance for alpha-stage projects, but watch for creep
  as test matrix expands.
