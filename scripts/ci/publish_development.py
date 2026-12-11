"""Publish a verified set of release assets from this workflow run."""
import datetime
import hashlib
import json
import os
from pathlib import Path
import shutil
import signal
import subprocess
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


def main():
    channel = os.environ["CHANNEL"]
    if channel not in ("dev", "dev-test"):
        raise ValueError("invalid development channel")
    repo = os.environ["GITHUB_REPOSITORY"]
    commit = os.environ["GITHUB_SHA"]
    version = os.environ["ARTIFACT_TAG"].removeprefix("v")
    date = datetime.datetime.fromtimestamp(int(os.environ["SOURCE_DATE_EPOCH"]),
                                           datetime.timezone.utc).date().isoformat()
    out = stage(version, commit, date)
    if channel == "dev" and gh("api", f"repos/{repo}/git/ref/heads/main", "--jq", ".object.sha") != commit:
        raise SystemExit("main moved during the build")

    def lookup(path):
        try:
            return json.loads(gh("api", f"repos/{repo}/{path}"))
        except subprocess.CalledProcessError as err:
            if "HTTP 404" in err.output:
                return None
            raise

    if lookup(f"releases/tags/{channel}"):
        raise SystemExit("Existing published release retained: atomic replacement is unavailable")
    ref = lookup(f"git/ref/tags/{channel}")
    if ref and ref["object"]["sha"] != commit:
        raise SystemExit(f"{channel} points at a different commit")
    target = [] if ref else ["-f", f"target_commitish={commit}"]
    release = json.loads(gh("api", f"repos/{repo}/releases", "-f", f"tag_name={channel}",
                            *target, "-f", f"name=Iron {version}",
                            "-f", f"body=Version {version}\\n\\nCommit {commit}\\n\\nBuilt {date}",
                            "-F", "draft=true", "-F", "prerelease=true", "-f", "make_latest=false"))
    endpoint = f"repos/{repo}/releases/{release['id']}"
    try:
        # Address the draft by ID; a tag-based upload can select another release.
        for path in sorted(out.iterdir()):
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
        if channel == "dev" and lookup("git/ref/heads/main")["object"]["sha"] != commit:
            raise RuntimeError("main moved during staging")
        gh("api", endpoint, "-X", "PATCH", "-F", "draft=false", "-F", "prerelease=true",
           "-f", "make_latest=false")
    except BaseException:
        # An ambiguous publish response may already have made the draft live.
        if json.loads(gh("api", endpoint))["draft"]:
            gh("api", endpoint, "-X", "DELETE")
        raise


if __name__ == "__main__":
    def cancel(signum, frame):
        raise InterruptedError("Publication cancelled")

    signal.signal(signal.SIGTERM, cancel)
    main()
