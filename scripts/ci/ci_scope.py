#!/usr/bin/env python3
"""Select GitHub Actions suites for the effective change to the tested tree."""

import json
import os
from pathlib import Path
import re
import subprocess
import sys


EDITORS = {"vscode", "vscode_macos", "neovim", "zed", "zed_e2e"}
NATIVE = {"core", "windows", "parity", "acceptance", "benchmark", "build_time", "coverage"}
ALL = NATIVE | EDITORS | {"json_web", "release", "grammar", "textmate", "bundle_linux", "bundle_macos", "bundle_windows"}

# Standalone workflows that consult this planner when their own file changes.
WORKFLOW_SUITES = {
    "benchmark.yml": "benchmark",
    "build-time.yml": "build_time",
    "coverage.yml": "coverage",
    "parity.yml": "parity",
    "release.yml": "release",
    "v4-acceptance.yml": "acceptance",
}
# These workflows do not consult this planner: they always run every check.
SELF_TRIGGERED_WORKFLOWS = {
    "doc-test.yml", "docs-check.yml", "install-smoke.yml",
    "ml.yml", "soak.yml", "tsan.yml", "web.yml",
}
# Performance measurements run after a release is published, or by hand.
# Editing one selects no pull request suite.
RELEASE_ONLY_WORKFLOWS = {"slos.yml"}

JSON_WEB_INPUTS = {
    ".emsdk-version", "src/cli/build_web.c", "src/lir/emit_c.c", "src/lir/emit_web.c",
    "src/lir/emit_helpers.h", "src/runtime/iron_simd.h", "src/runtime/iron_os.c",
    "src/runtime/iron_runtime.h", "src/stdlib/json.iron", "tests/integration/web/json_vector.iron",
}


def suites_for_path(path):
    if path.startswith(".github/workflows/"):
        workflow = path.removeprefix(".github/workflows/")
        if workflow in WORKFLOW_SUITES:
            return {WORKFLOW_SUITES[workflow]}
        if workflow in SELF_TRIGGERED_WORKFLOWS | RELEASE_ONLY_WORKFLOWS:
            return set()
    if path in {"editors/vscode/package.json", "editors/vscode/package-lock.json"}:
        return {"vscode"}
    if path in {"editors/zed/Cargo.toml", "editors/zed/Cargo.lock"}:
        return {"zed"}
    if path.startswith("editors/vscode/"):
        return {"vscode", "vscode_macos"}
    if path.startswith("editors/zed/"):
        return {"zed", "zed_e2e"}
    if path.startswith("editors/neovim/"):
        return {"neovim"}
    if path.endswith(".md") and path.startswith(("apps/", "bench/", "examples/", "tests/", "grammars/")):
        return set()
    if path.startswith("tests/editors/fixtures/"):
        return EDITORS
    if path.startswith("grammars/textmate/"):
        return {"textmate", "vscode", "vscode_macos"}
    if path.startswith("tests/grammars/textmate/"):
        return {"textmate"}
    if path.startswith(("grammars/tree-sitter/", "tests/grammars/tree_sitter/")):
        return {"grammar", "neovim", "zed", "zed_e2e"}
    if path in {"scripts/sync-editor-queries.sh", "scripts/regenerate-grammars.sh"}:
        return EDITORS | {"grammar", "textmate"}
    if path.startswith(("docs/", "scripts/templates/")) or path in {
        "README.md", "CONTRIBUTING.md", "INSTALL.md", "CHANGELOG.md",
        "scripts/build_llms.py", "scripts/check_branding.py",
        "scripts/test_branding.py", "scripts/check_site.py", "scripts/check_doc_examples.sh",
        "scripts/test_doc_examples.sh", "scripts/check_doc_links.py",
        "scripts/check_diagnostic_docs.py", "scripts/check_guide_cards.py",
        "scripts/guide_eval.py", "scripts/split_manual.py", "scripts/grammar_check.py",
    }:
        # The documentation and site workflows already select their own inputs.
        return set()
    if path == "build-time-baseline.json" or path == "scripts/ci/build_time_check.py":
        return {"build_time"}
    if path.startswith(("bench/", "tests/benchmark/", "tests/benchmarks/")) or path == "scripts/bench_audit.sh":
        return {"benchmark", "core"}
    if path.startswith(("src/lsp/", "tests/lsp/")):
        return EDITORS | {"core", "parity", "coverage", "build_time"}
    if path.startswith("src/debug/"):
        return EDITORS | {"core", "release", "coverage"}
    if path.startswith(("src/runtime/", "src/stdlib/", "src/vendor/", "src/cli/")):
        return NATIVE | {"release"}
    if path.startswith(("src/lexer/", "src/parser/")):
        return NATIVE | EDITORS | {"grammar", "textmate"}
    if path.startswith(("src/analyzer/", "src/comptime/", "src/fmt/", "src/hir/",
                        "src/lir/", "src/diagnostics/", "src/project/", "src/util/")):
        return NATIVE
    if path in {"scripts/rt/build_windows_bundle.sh", "scripts/rt/assign_imports.sh"}:
        # The Linux job builds the bundle too, for the Wine tests (#1797).
        return {"bundle_windows", "core"}
    if path in {"scripts/rt/winsdk.py", "scripts/toolchain/install_winsdk.sh",
                "scripts/toolchain/install_windows_builtins.sh"}:
        return {"core"}
    if path in {"scripts/rt/build_linux_bundle.sh", "scripts/rt/fetch_verified.sh"}:
        return {"bundle_linux"}
    if path in {"scripts/rt/build_macos_bundle.sh", "scripts/rt/macos_stubs.py"}:
        return {"bundle_macos"}
    if path.startswith("tests/windows/"):
        # The Wine tests are in the Linux job.
        return {"windows", "core"}
    if path.startswith(("scripts/rt/", "scripts/toolchain/")) or path in {
        "scripts/build-release-artifacts.sh", "scripts/sign-and-notarize-macos.sh",
        "scripts/ci/sign_and_notarize_macos.sh", "scripts/install.sh", "scripts/install.ps1",
        "LICENSE", ".emsdk-version",
    }:
        return {"release"}
    if path == "scripts/coverage.sh":
        return {"coverage"}
    if path.startswith(("tests/integration/v4/", "tests/integration/v4-fail/")):
        return {"core", "acceptance", "coverage"}
    if path.startswith("examples/"):
        return {"core", "acceptance"}
    if path.startswith("apps/inventory/"):
        return {"core"}  # Includes the inventory service and benchmark fixtures.
    if path.startswith("tests/") and not path.startswith("tests/ci/"):
        return {"core", "coverage"}
    # Shared build definitions, CI policy, and newly introduced components.
    return ALL


def parsed_by_tree_sitter_gate(path):
    """An Iron program tests/grammars/tree_sitter/parse_fixtures.sh parses
    (the grammar job runs it): a new fixture the grammar cannot parse
    fails the pull request that adds it, not a later grammar change."""
    return (path.endswith(".iron")
            and path.startswith(("tests/integration/", "src/stdlib/", "examples/"))
            and "/v4-fail/" not in path and "/diagnostics/" not in path)


def classify(paths):
    if not paths:
        return ALL.copy()
    selected = set()
    for path in paths:
        selected.update(suites_for_path(path))
        if parsed_by_tree_sitter_gate(path):
            selected.add("grammar")
        if path in JSON_WEB_INPUTS or path.startswith(("src/stdlib/iron_json", "src/stdlib/kernels/json")):
            selected.update({"core", "json_web"})
        if selected == ALL:
            break
    if "core" in selected:
        selected.add("windows")
    return selected


def git(*args):
    return subprocess.check_output(["git", *args])


def changed_paths(event, head, before):
    if event not in {"pull_request", "push"} or not re.fullmatch(r"[0-9a-f]{40}", head):
        return []
    if event == "pull_request":
        # Actions checks out the synthetic merge. Its first parent is the exact
        # base used for the tested tree, even if the PR or base has since moved.
        base = git("rev-parse", "--verify", head + "^1").decode().strip()
    else:
        if not re.fullmatch(r"[0-9a-f]{40}", before) or before == "0" * 40:
            return []
        base = before
        if subprocess.run(["git", "cat-file", "-e", base + "^{commit}"],
                          stderr=subprocess.DEVNULL).returncode:
            git("fetch", "--no-tags", "--depth=1", "--filter=blob:none", "origin", base)
    # Renames must select both owners. NUL delimiters retain literal newlines.
    changed = git("diff", "--no-renames", "--name-only", "-z", base, head, "--")
    return [os.fsdecode(path) for path in changed.split(b"\0") if path]


def main():
    event = os.environ["GITHUB_EVENT_NAME"]
    if event not in {"pull_request", "push"}:
        # A manual run (workflow_dispatch, as the Full CI workflow starts
        # them) and a release run every suite: no diff is consulted.
        suites = sorted(ALL)
        result = json.dumps(suites)
        print(f"A {event} run selects every suite: {result}")
    else:
        try:
            paths = changed_paths(event, os.environ["GITHUB_SHA"],
                                  os.environ.get("PUSH_BEFORE", ""))
        except subprocess.CalledProcessError as exc:
            print(f"Cannot resolve the tested diff ({exc}). Running all suites.", file=sys.stderr)
            paths = []
        suites = sorted(classify(paths))
        result = json.dumps(suites)
        print(f"{len(paths)} changed paths. Selected suites: {result}")
    with Path(os.environ["GITHUB_OUTPUT"]).open("a") as output:
        print(f"suites={result}", file=output)


if __name__ == "__main__":
    main()
