"""Publish a verified set of release assets from this workflow run."""
import datetime
import hashlib
import json
import os
import re
from pathlib import Path
import shutil
import signal
import subprocess
import sys
import time
import urllib.request


def gh(*args):
    return subprocess.check_output(["gh", *args], text=True, stderr=subprocess.STDOUT).strip()


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def stage(version, commit, date):
    out = Path("release-assets")
    out.mkdir()
    paths = [p for p in Path("incoming").rglob("*") if p.is_file()]
    paths.extend(map(Path, ["scripts/install.sh", "scripts/install.ps1"]))
    entries = []
    for src in sorted(paths, key=lambda p: p.name):
        # GitHub normalizes special characters in asset names. Choose the
        # spelling before hashing and keep the full SemVer in the manifest.
        dst = out / src.name.replace("+", ".")
        if dst.exists() or not src.stat().st_size:
            raise ValueError(f"duplicate or empty asset: {src}")
        if src.name.endswith(".sha256"):
            archive = src.with_suffix("")
            checksum = digest(archive)
            if src.read_text().split()[0] != checksum:
                raise ValueError(f"incorrect checksum: {src}")
            dst.write_text(f"{checksum}  {archive.name.replace('+', '.')}\n")
        else:
            shutil.copyfile(src, dst)
        entries.append({"name": dst.name, "size": dst.stat().st_size, "sha256": digest(dst)})

    slug = version.replace("+", ".")
    expected = {"iron.wasm", "install.sh", "install.ps1"}
    archives = []
    for target in ("linux-x86_64", "macos-x86_64", "macos-arm64", "windows-x86_64"):
        expected.add(f"iron-lsp-{target}.vsix")
        ext = "zip" if target.startswith("windows") else "tar.gz"
        archives.extend([f"iron-{slug}-{target}.{ext}",
                         f"ironls-v{slug}-{target.replace('arm64', 'aarch64')}.{ext}"])
    for target in ("linux-x86_64", "linux-arm64", "macos-arm64", "macos-x86_64", "windows-x86_64"):
        archives.append(f"iron-rt-{slug}-{target}.tar.gz")
    for host, flavor in (("linux-x86_64", "cpu"), ("linux-x86_64", "cu132"), ("macos-arm64", "cpu")):
        bridge, = out.glob(f"iron-ml-bridge-{slug}-{host}-{flavor}-abi*.tar.gz")
        archives.append(bridge.name)
    expected.update(archives)
    expected.update(name + ".sha256" for name in archives)
    actual = {entry["name"] for entry in entries}
    if actual != expected:
        raise ValueError(f"unexpected asset inventory: {sorted(actual ^ expected)}")
    (out / "manifest.json").write_text(json.dumps(dict(version=version, commit=commit, date=date,
                                                       assets=entries), indent=2) + "\n")
    return out


def upload(release, out):
    # Upload the manifest last. A draft interrupted before that point is incomplete.
    for path in sorted(out.iterdir(), key=lambda p: (p.name == "manifest.json", p.name)):
        url = release["upload_url"].split("{")[0] + "?name=" + path.name
        with path.open("rb") as stream:
            req = urllib.request.Request(url, data=stream, method="POST", headers={
                "Authorization": "Bearer " + os.environ["GH_TOKEN"],
                "Content-Type": "application/octet-stream",
                "Content-Length": str(path.stat().st_size),
            })
            with urllib.request.urlopen(req, timeout=300) as response:
                asset = json.load(response)
        if (asset["name"], asset["size"], asset["digest"]) != (
                path.name, path.stat().st_size, "sha256:" + digest(path)):
            raise ValueError(f"upload verification failed: {path.name}")


class Channel:
    def __init__(self, repo, name):
        if name not in ("dev", "dev-test"):
            raise ValueError("invalid development channel")
        self.repo = repo
        self.name = name
        self.pending = name + "-staging"
        self.backup = name + "-rollback"

    def api(self, path, *args):
        value = gh("api", f"repos/{self.repo}/{path}", *args)
        return json.loads(value) if value else None

    def find_ref(self, name):
        try:
            return self.api(f"git/ref/tags/{name}")["object"]["sha"]
        except subprocess.CalledProcessError as err:
            if "HTTP 404" in err.output:
                return None
            raise

    def point(self, commit):
        current = self.find_ref(self.name)
        if current is None:
            self.api("git/refs", "-f", "ref=refs/tags/" + self.name, "-f", "sha=" + commit)
        elif current != commit:
            self.api("git/refs/tags/" + self.name, "-X", "PATCH", "-f", "sha=" + commit,
                     "-F", "force=true")

    def releases(self):
        # GET by tag omits drafts. Enumerate all pages, including interrupted first publishes.
        names = json.dumps([self.name, self.backup, self.pending])
        selected = gh("api", f"repos/{self.repo}/releases?per_page=100", "--paginate",
                      "--jq", f".[] | select(.tag_name as $t | {names} | index($t)) | .id")
        return [self.api("releases/" + rid) for rid in selected.splitlines()]

    def move(self, release, tag, draft):
        return self.api(f"releases/{release['id']}", "-X", "PATCH", "-f", "tag_name=" + tag,
                        "-F", "draft=" + str(draft).lower(), "-F", "prerelease=true",
                        "-f", "make_latest=false")

    def remove(self, release):
        self.api(f"releases/{release['id']}", "-X", "DELETE")

    def manifest(self, release):
        assets = {a["name"]: a for a in release["assets"]}
        manifest = assets.pop("manifest.json", None)
        if not manifest or manifest["state"] != "uploaded":
            return None
        raw = gh("api", f"repos/{self.repo}/releases/assets/{manifest['id']}",
                 "-H", "Accept: application/octet-stream")
        try:
            data = json.loads(raw)
            inventory = {a["name"]: (a["size"], "sha256:" + a["sha256"]) for a in data["assets"]}
            remote = {name: (a["size"], a["digest"]) for name, a in assets.items()
                      if a["state"] == "uploaded"}
            if (inventory and len(inventory) == len(data["assets"]) == len(assets)
                    and inventory == remote and re.fullmatch("[a-f0-9]{40}", data["commit"])
                    and data["version"] and data["date"]):
                return data
        except (KeyError, TypeError, ValueError):
            pass
        return None

    def recover(self):
        releases = self.releases()
        # A complete public build wins. Between the two release edits, the
        # fixed ref records which complete generation to expose. This also
        # lets recovery finish a handoff without rewinding to a historical SHA.
        ref = self.find_ref(self.name)
        priority = {self.name: 0, self.backup: 1, self.pending: 2}
        releases.sort(key=lambda r: (priority[r["tag_name"]], r["draft"], -r["id"]))
        candidates = []
        for item in releases:
            data = self.manifest(item)
            if data:
                if item["tag_name"] == self.name and not item["draft"]:
                    candidates = [(item, data)]
                    break
                candidates.append((item, data))
        if candidates:
            winner, data = min(candidates, key=lambda candidate: candidate[1]["commit"] != ref)
            removed = set()
            if winner["tag_name"] != self.name or winner["draft"]:
                for other in releases:
                    if other["id"] != winner["id"] and other["tag_name"] == self.name:
                        self.remove(other)
                        removed.add(other["id"])
                self.point(data["commit"])
                winner = self.move(winner, self.name, False)
            else:
                self.point(data["commit"])
            for other in releases:
                if other["id"] != winner["id"] and other["id"] not in removed:
                    self.remove(other)
            self.clean_refs()
            return winner
        # No complete generation exists. Discard incomplete drafts, but keep
        # an incomplete public release until its verified replacement is ready.
        for other in releases:
            if other["draft"]:
                self.remove(other)
        self.clean_refs()
        return next((r for r in releases if not r["draft"] and r["tag_name"] == self.name), None)

    def clean_refs(self):
        for name in (self.pending, self.backup):
            if self.find_ref(name):
                self.api("git/refs/tags/" + name, "-X", "DELETE")

    def follows(self, base, head):
        """Is `head` the commit `base` or one that comes after it in history?"""
        return self.api(f"compare/{base}...{head}")["status"] in ("identical", "ahead")

    def forward(self, commit, published):
        """The dev channel only moves forward along main.

        A build of main takes a quarter of an hour and main gets a commit
        more often than that on a busy day, so a build is published when
        its commit is on main and is not older than the published one; it
        need not still be the newest (#1904: with that rule, and every push
        cancelling the build before it, 25 of 100 pushes were published and
        the channel stood still for hours). What stays refused: a commit
        that main does not contain, and a build of an older commit than the
        published one (a run of last week started again). A published build
        of a commit that main no longer contains (main was rewritten) is
        older than every commit of main: the channel must not wait for it."""
        if self.name != "dev":
            return
        if not self.follows(commit, "main"):
            raise RuntimeError(f"{commit} is not a commit of main")
        if (published and not self.follows(published, commit)
                and self.follows(published, "main")):
            raise RuntimeError(f"{commit} is older than the published build of {published}")

    def retry(self, run, attempt, commit, limit=3):
        """Start the failed jobs of a build of main again, and say whether it did.

        Most failed builds of main have nothing wrong in the tree: a macOS
        runner GitHub never assigned, a download that did not answer
        (#1904: all 18 failures of 2026-12-15 and 16). Only the build of the
        newest commit is started again, at most `limit` attempts in all: an
        older one is replaced by the build of the commit after it, and
        starting it again would take that build's place in the queue."""
        if attempt >= limit:
            print(f"Run {run} failed {attempt} times; not started again")
            return False
        head = self.api("git/ref/heads/main")["object"]["sha"]
        if head != commit:
            print(f"Run {run} built {commit} and main is at {head}; left to the build of the newer commit")
            return False
        self.api(f"actions/runs/{run}/rerun-failed-jobs", "-X", "POST")
        print(f"Run {run}: failed jobs started again (attempt {attempt + 1} of {limit})")
        return True

    def promote(self, out, version, commit, date):
        previous = self.recover()
        published = (self.manifest(previous) or {}).get("commit") if previous else None
        self.forward(commit, published)
        release = self.api("releases", "-f", "tag_name=" + self.pending,
                           "-f", "name=Iron " + version, "-f",
                           f"body=Iron {version} was built from {commit} on {date} (UTC).",
                           "-F", "draft=true", "-F", "prerelease=true", "-f", "make_latest=false")
        try:
            upload(release, out)
            staged = self.api(f"releases/{release['id']}")
            if self.manifest(staged) != json.loads((out / "manifest.json").read_bytes()):
                raise RuntimeError("remote draft differs from the verified build")
            self.forward(commit, published)
            start = time.monotonic()
            if previous:
                self.move(previous, self.backup, True)
            self.point(commit)
            public = self.move(staged, self.name, False)
            if public["draft"] or public["tag_name"] != self.name or not public["prerelease"]:
                raise RuntimeError("unexpected release after promotion")
            print(f"Published release {public['id']} at {datetime.datetime.now(datetime.timezone.utc)}; "
                  f"handoff API operations took {time.monotonic() - start:.3f}s", flush=True)
            # Validate the public winner before removing every older generation,
            # including remnants of a previously interrupted cleanup.
            self.recover()
        except BaseException:
            # Read after ambiguous writes. The independent recovery workflow
            # uses this same routine when a runner dies before reaching here.
            self.recover()
            raise


def main():
    channel = Channel(os.environ["GITHUB_REPOSITORY"], os.environ["CHANNEL"])
    if sys.argv[1:] == ["--recover"]:
        channel.recover()
        return
    if sys.argv[1:2] == ["--retry"]:
        # --retry RUN ATTEMPT COMMIT: after a failed build of main.
        run, attempt, commit = sys.argv[2:]
        channel.retry(int(run), int(attempt), commit)
        return
    commit = os.environ["GITHUB_SHA"]
    version = os.environ["ARTIFACT_TAG"].removeprefix("v")
    date = datetime.datetime.fromtimestamp(int(os.environ["SOURCE_DATE_EPOCH"]),
                                           datetime.timezone.utc).date().isoformat()
    channel.promote(stage(version, commit, date), version, commit, date)


if __name__ == "__main__":
    def cancel(signum, frame):
        raise InterruptedError("Publication cancelled")

    signal.signal(signal.SIGTERM, cancel)
    main()
