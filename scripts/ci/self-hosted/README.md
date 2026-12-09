# Self-hosted Linux runners

Linux jobs of pushes to `main`, scheduled runs and pull requests from branches
of this repository run on runners labelled `iron` (silvaserver). Pull
requests from forks keep GitHub's `ubuntu-latest`, so code from outside the
repository never runs on them. Each workflow says so in its `runs-on`:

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

```sh
podman build -t localhost/iron-runner:latest scripts/ci/self-hosted
```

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
