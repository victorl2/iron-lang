# Self-hosted Linux runners

Linux jobs of the test workflows run on runners labelled `iron`
(silvaserver) when they are started by hand (Full CI included) or on a
schedule. A pull request or a push to `main` uses none of them: the quick
check and the delivery workflows run on GitHub's runners. Each workflow
names the runner in its `runs-on`; the expression would keep a run for a
pull request from a fork on GitHub's `ubuntu-latest`:

```yaml
runs-on: ${{ (github.event_name != 'pull_request' || github.event.pull_request.head.repo.full_name == github.repository) && fromJSON('["self-hosted","iron"]') || 'ubuntu-latest' }}
```

Windows and macOS jobs stay on GitHub's runners. So do the jobs that measure
time against stored numbers (`benchmark`, `bench-calibrate`, `build-time`,
`slos`), whose baselines belong to GitHub's hardware, and `release` and
`toolchain`, which build the published bundles.

## The image

`Containerfile` builds `localhost/iron-runner` from `localhost/iron-dev` (the
pinned toolchain image) and the GitHub Actions runner, plus the packages the
workflows install and a MySQL server, which the `build-and-test` job starts
when there is no `docker`. The runner runs as root inside the container;
`sudo` is present for the workflows' install steps. After every job
`runner-job-cleanup.sh` empties the work directory and `/tmp`.

The image is built from the root of a checkout, because it runs two
scripts of the repository:

```sh
podman build -t localhost/iron-runner:latest -f scripts/ci/self-hosted/Containerfile .
```

## The Windows SDK in the image

The image holds Microsoft's Windows SDK and CRT headers and import
libraries at `/opt/iron-winsdk` (`IRON_WINSDK`) and the Windows compiler
builtins of the pinned toolchain at `/opt/iron-windows-builtins`
(`IRON_WINDOWS_BUILTINS`). With them `scripts/rt/build_windows_bundle.sh`
compiles the Windows runtime of the checkout on Linux, and the Wine tests
(`test_windows_broker_standin`, `test_windows_callbacks`) run against it on
every run instead of being skipped when the runtime sources changed
(#1797).

- `scripts/toolchain/install_winsdk.sh --accept-license` fetches the SDK
  with `xwin`. The flag accepts Microsoft's licence terms (linked from
  xwin's README); the project owner accepted them for this image on
  2026-12-14.
- The SDK and CRT never leave the image. They are not committed, not
  attached to a release, and not put in a toolchain or runtime bundle:
  the bundle and toolchain scripts run `scripts/rt/winsdk.py check` on
  every archive they write on a machine where `IRON_WINSDK` is set, and
  fail if a file of the SDK is in it.
- What is fetched is pinned in `src/cli/toolchain_pins.h`: the xwin
  release and its checksum, the Visual Studio channel manifest (by an
  address that names its content, and its checksum), the SDK and CRT
  versions, and the digest of the installed tree. The installer fails on
  any difference. **Rebuild the image when those pins or the toolchain
  pins change**: `test_windows_runtime_on_linux` fails on a runner whose
  SDK is not the pinned one, and the bundle script refuses to compile
  against it.
- The workflows set `IRON_WINDOWS_TESTS_REQUIRED=1` on these runners, which
  turns "skipped" into "failed" for the Wine tests.

## Registering and running

Registration is kept in a volume per runner. A token comes from
`gh api -X POST repos/victorl2/iron-lang/actions/runners/registration-token -q .token`
and is valid for an hour:

```sh
printf '%s\n' "$TOKEN" | podman run --rm -i -v iron-runner-1:/runner \
  -e RUNNER_URL=https://github.com/victorl2/iron-lang \
  -e RUNNER_NAME=silvaserver-iron-1 -e RUNNER_LABELS=iron \
  localhost/iron-runner:latest register
podman run -d --name iron-runner-1 --restart=always --memory=20g \
  -v iron-runner-1:/runner localhost/iron-runner:latest run
```

Four runners run this way (`silvaserver-iron-1` to `-4`), restarted after a
reboot by `podman-restart.service` (user unit, lingering enabled). The
repository requires approval for every pull request from an outside
contributor.
