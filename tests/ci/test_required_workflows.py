#!/usr/bin/env python3
"""Guard the CI trigger rules and the shared suite planner.

A pull request runs the quick check only, a push to main runs delivery
only, and every test workflow runs its whole suite when started by hand,
as the Full CI workflow starts them (docs/dev/ci-gates.md).

Run with: python -m pip install PyYAML==6.0.2
          python tests/ci/test_required_workflows.py

Uses BaseLoader so GitHub's `on` key stays a string (not YAML 1.1 True).
This checks workflow contracts, not a reimplementation of Actions scheduling.
"""

import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import tomllib
import unittest

import yaml


ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "scripts" / "ci"))
import ci_scope


def read_workflow(name):
    return yaml.load(
        (ROOT / ".github" / "workflows" / name).read_text(),
        Loader=yaml.BaseLoader,
    )


# What the Full CI workflow starts; the long runs only when asked to.
FULL_CI_WORKFLOWS = {
    "ci.yml", "coverage.yml", "doc-test.yml", "docs-check.yml", "install-smoke.yml",
    "ml.yml", "parity.yml", "quick.yml", "tsan.yml", "v4-acceptance.yml", "web.yml",
}
# Soak and fuzz are started by hand only: they run for hours and are not part of CI.
LONG_WORKFLOWS = {"leaks.yml"}


class RequiredWorkflowTests(unittest.TestCase):
    def test_zed_grammar_pin_is_a_real_commit_with_generated_sources(self):
        extension = tomllib.loads(
            (ROOT / "editors" / "zed" / "extension.toml").read_text()
        )
        commit = extension["grammars"]["iron"]["commit"]
        self.assertRegex(commit, re.compile(r"^[0-9a-f]{40}$"))
        exists = subprocess.run(
            ["git", "cat-file", "-e", f"{commit}^{{commit}}"],
            cwd=ROOT,
            capture_output=True,
            text=True,
        )
        self.assertEqual(0, exists.returncode, exists.stderr)
        tree = subprocess.run(
            ["git", "ls-tree", "-r", "--name-only", commit,
             "grammars/tree-sitter/iron"],
            cwd=ROOT,
            check=True,
            capture_output=True,
            text=True,
        ).stdout.splitlines()
        self.assertIn("grammars/tree-sitter/iron/grammar.js", tree)
        self.assertIn("grammars/tree-sitter/iron/src/parser.c", tree)

    def test_pull_requests_run_the_quick_check_only(self):
        for path in sorted((ROOT / ".github" / "workflows").glob("*.yml")):
            events = read_workflow(path.name)["on"]
            with self.subTest(workflow=path.name):
                if "pull_request" in events:
                    self.assertEqual("quick.yml", path.name)
                if "push" in events:
                    # A push to main builds and publishes; it tests nothing more.
                    self.assertIn(path.name, {"release.yml", "pages.yml"})
        quick = read_workflow("quick.yml")
        trigger = quick["on"]["pull_request"] or {}
        # No paths, paths-ignore, activity-type filters, or exclusions.
        self.assertLessEqual(set(trigger), {"branches"})
        self.assertIn("main", trigger["branches"])
        job = quick["jobs"]["quick"]
        self.assertEqual("ubuntu-latest", job["runs-on"])
        self.assertLessEqual(int(job["timeout-minutes"]), 10)

    def test_full_ci_starts_every_test_workflow(self):
        workflow = read_workflow("full-ci.yml")
        self.assertEqual({"workflow_dispatch"}, set(workflow["on"]))
        self.assertEqual("main", workflow["on"]["workflow_dispatch"]["inputs"]["ref"]["default"])
        self.assertEqual("false", workflow["on"]["workflow_dispatch"]["inputs"]["long"]["default"])
        script = workflow["jobs"]["start"]["steps"][0]["run"]
        started = set(re.findall(r"[a-z0-9-]+\.yml", script))
        self.assertEqual(FULL_CI_WORKFLOWS | LONG_WORKFLOWS, started)
        for name in FULL_CI_WORKFLOWS | LONG_WORKFLOWS:
            with self.subTest(workflow=name):
                self.assertIn("workflow_dispatch", read_workflow(name)["on"])

    def test_selected_suites_match_owners_and_union_mixed_changes(self):
        cases = (
            (["editors/vscode/package-lock.json"], {"vscode"}),
            (["editors/vscode/package.json", "editors/vscode/package-lock.json"], {"vscode"}),
            (["editors/zed/Cargo.lock"], {"zed"}),
            (["tests/integration/web/json_vector.iron"],
             {"core", "coverage", "windows", "json_web", "grammar"}),
            (["src/stdlib/json.iron"], ci_scope.NATIVE | {"release", "json_web", "grammar"}),
            # The tree-sitter parse gate reads every program under
            # tests/integration, src/stdlib and examples (#1372).
            (["tests/integration/v4/regressions/new_fixture.iron"],
             {"core", "acceptance", "coverage", "windows", "grammar"}),
            (["examples/hello.iron"], {"core", "acceptance", "windows", "grammar"}),
            (["tests/integration/v4-fail/bad.iron"], {"core", "acceptance", "coverage", "windows"}),
            (["tests/integration/v4/regressions/new_fixture.expected"],
             {"core", "acceptance", "coverage", "windows"}),
            (["scripts/rt/build_windows_bundle.sh", "scripts/rt/assign_imports.sh"],
             {"bundle_windows", "core", "windows"}),
            (["scripts/rt/winsdk.py", "scripts/toolchain/install_winsdk.sh",
              "scripts/toolchain/install_windows_builtins.sh"], {"core", "windows"}),
            (["tests/windows/broker/run.py"], {"windows", "core"}),
            (["scripts/rt/build_linux_bundle.sh", "scripts/rt/macos_stubs.py"],
             {"bundle_linux", "bundle_macos"}),
            (["tests/windows/run_v4.ps1"], {"windows", "core"}),
            (["editors/vscode/src/extension.ts"], {"vscode", "vscode_macos"}),
            (["docs/simd.md", "CONTRIBUTING.md", "bench/json/README.md"], set()),
            (["tests/grammars/textmate/package.json"], {"textmate"}),
            (["editors/neovim/ftplugin/iron.lua", "docs/dev/ci-gates.md"], {"neovim"}),
            (["editors/vscode/package-lock.json", "editors/zed/Cargo.lock"], {"vscode", "zed"}),
            (["editors/vscode/package-lock.json", ".github/workflows/benchmark.yml"],
             {"vscode", "benchmark"}),
            ([".github/workflows/build-time.yml"], {"build_time"}),
            ([".github/workflows/release.yml"], {"release"}),
            ([".github/workflows/web.yml"], set()),
            (["grammars/tree-sitter/iron/grammar.js"], {"grammar", "neovim", "zed", "zed_e2e"}),
            (["editors/vscode/package-lock.json", "src/runtime/iron_string.c"],
             {"vscode", "release"} | ci_scope.NATIVE),
            (["editors/vscode/package-lock.json", ".github/workflows/ci.yml"], ci_scope.ALL),
            ([".github/workflows/ci-scope.yml"], ci_scope.ALL),
            ([".github/actions/toolchain/action.yml"], ci_scope.ALL),
            (["new-component/package-lock.json"], ci_scope.ALL),
            ([], ci_scope.ALL),
        )
        for paths, expected in cases:
            with self.subTest(paths=paths):
                self.assertEqual(expected, ci_scope.classify(paths))

    def test_independent_workflows_run_their_whole_suite(self):
        for name in ci_scope.SELF_TRIGGERED_WORKFLOWS:
            with self.subTest(workflow=name):
                workflow = read_workflow(name)
                self.assertIn("workflow_dispatch", workflow["on"])
                for job in workflow["jobs"].values():
                    self.assertNotIn("ci-scope.yml", job.get("uses", ""))

    def test_real_git_diff_includes_renames_and_all_commits(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)

            def git(*args):
                return subprocess.check_output(["git", "-C", directory, *args], text=True).strip()

            def write(path):
                destination = root / path
                destination.parent.mkdir(parents=True, exist_ok=True)
                destination.write_text("fixture")

            def run_scope(event, sha, before=""):
                output = root / ".git" / "scope-output"
                output.write_text("")
                subprocess.run([sys.executable, ci_scope.__file__], cwd=root, check=True,
                               stdout=subprocess.PIPE,
                               env=dict(os.environ, GITHUB_EVENT_NAME=event, GITHUB_SHA=sha,
                                        GITHUB_OUTPUT=str(output), PUSH_BEFORE=before))
                return set(json.loads(output.read_text().removeprefix("suites=")))

            git("init", "-q", "-b", "main")
            git("config", "user.name", "CI test")
            git("config", "user.email", "ci@example.invalid")
            write("editors/neovim/old.lua")
            git("add", ".")
            git("commit", "-qm", "base")
            base = git("rev-parse", "HEAD")
            git("checkout", "-qb", "topic")
            (root / "editors/vscode").mkdir()
            git("mv", "editors/neovim/old.lua", "editors/vscode/package-lock.json")
            git("commit", "-qm", "move between owners")
            write("docs/file with a\nnewline.md")
            git("add", "docs")
            git("commit", "-qm", "docs")
            head = git("rev-parse", "HEAD")
            git("checkout", "-q", "main")
            git("merge", "--no-ff", "-qm", "test merge", "topic")
            merge = git("rev-parse", "HEAD")
            expected = {"neovim", "vscode"}
            self.assertEqual(expected, run_scope("pull_request", merge))
            self.assertEqual(expected, run_scope("push", head, base))
            for event in ("release", "workflow_dispatch"):
                self.assertEqual(ci_scope.ALL, run_scope(event, head))
            self.assertEqual(ci_scope.ALL, run_scope("push", head, "0" * 40))

    def test_platform_required_checks_report_selected_work_and_scope_errors(self):
        for workflow, reporter, workload, suite in (
            ("release.yml", "build", "package", "release"),
        ):
            jobs = read_workflow(workflow)["jobs"]
            report = jobs[reporter]
            with self.subTest(workflow=workflow):
                self.assertNotIn("name", report)
                self.assertIn("!cancelled()", report["if"])
                self.assertEqual("ubuntu-latest", report["runs-on"])
                dependencies = {"scope", workload}
                if workflow == "release.yml":
                    dependencies.update({"build-windows", "runtime-bundles"})
                self.assertEqual(dependencies, set(report["needs"]))
                self.assertEqual(jobs[workload]["strategy"]["matrix"], report["strategy"]["matrix"])
                if workflow == "release.yml":
                    rows = report["strategy"]["matrix"]["include"]
                    self.assertEqual({("ubuntu-24.04", "linux-x86_64"),
                                      ("macos-26", "macos-arm64"),
                                      ("macos-26-intel", "macos-x86_64")},
                                     {(row["os"], row["target"]) for row in rows})
                else:
                    self.assertEqual({"ubuntu-latest", "macos-latest"},
                                     set(report["strategy"]["matrix"]["os"]))
                command = report["steps"][0]["run"]
                for suites, plan, work, success in (
                    (json.dumps([suite]), "success", "success", True),
                    ('["vscode"]', "success", "skipped", True),
                    ("[]", "failure", "skipped", False),
                    (json.dumps([suite]), "success", "skipped", False),
                    (json.dumps([suite]), "success", "failure", False),
                    ("{}", "success", "skipped", False),
                ):
                    result = subprocess.run(["bash", "-e", "-o", "pipefail", "-c", command],
                                            env=dict(os.environ, SUITES=suites, SCOPE_RESULT=plan,
                                                     WORK_RESULT=work, PACKAGE_RESULT=work,
                                                     WINDOWS_RESULT=work, UNIX_BUNDLE_RESULT=work),
                                            capture_output=True)
                    self.assertEqual(success, result.returncode == 0, (suites, plan, work))

    def test_single_bundle_requires_its_own_platform(self):
        jobs = read_workflow("release.yml")["jobs"]
        self.assertIn("needs.stamp.outputs.channel == ''", jobs["test"]["if"])
        command = jobs["build"]["steps"][0]["run"]
        for suites, windows, unix, success in (
            (["bundle_linux"], "skipped", "success", True),
            (["bundle_macos"], "skipped", "skipped", False),
            (["bundle_windows"], "success", "skipped", True),
            (["bundle_windows"], "failure", "skipped", False),
            (["bundle_windows", "bundle_linux"], "success", "success", True),
        ):
            result = subprocess.run(["bash", "-e", "-o", "pipefail", "-c", command],
                                    env=dict(os.environ, SUITES=json.dumps(suites),
                                             SCOPE_RESULT="success", PACKAGE_RESULT="skipped",
                                             WINDOWS_RESULT=windows, UNIX_BUNDLE_RESULT=unix),
                                    capture_output=True)
            self.assertEqual(success, result.returncode == 0, (suites, windows, unix))

    def test_scoped_workflows_share_the_same_planner(self):
        for workflow in ("ci", "release", "benchmark", "parity",
                         "v4-acceptance", "coverage"):
            with self.subTest(workflow=workflow):
                scope = read_workflow(workflow + ".yml")["jobs"]["scope"]
                self.assertEqual("./.github/workflows/ci-scope.yml", scope["uses"])
        jobs = read_workflow("ci.yml")["jobs"]
        self.assertEqual({"ubuntu-latest", "macos-latest"},
                         set(jobs["build-and-test"]["strategy"]["matrix"]["os"]))
        self.assertIn("|| 'ubuntu-latest'", jobs["build-and-test"]["runs-on"])
        cases = {"tree-sitter-wasm": "grammar", "textmate": "textmate",
                 "vscode-package-dryrun": "vscode", "vscode-e2e": "vscode",
                 "neovim-e2e": "neovim", "zed-package-validate": "zed", "zed-e2e": "zed_e2e"}
        for job, suite in cases.items():
            self.assertIn("'" + suite + "'", jobs[job]["if"])
        self.assertIn("vscode_macos", jobs["vscode-e2e"]["strategy"]["matrix"]["os"])

    def test_required_gate_blocks_the_change_when_its_owner_fails(self):
        gate = read_workflow("ci.yml")["jobs"]["build-and-test-release"]
        command = gate["steps"][0]["run"]
        jobs = {name: {"result": "skipped"} for name in gate["needs"]}
        jobs["scope"] = {"result": "success", "outputs": {"suites": '["vscode"]'}}
        jobs["changes"]["result"] = "success"
        jobs["vscode-package-dryrun"]["result"] = "success"
        for result in ("success", "failure", "skipped", "cancelled"):
            jobs["vscode-e2e"]["result"] = result
            run = subprocess.run([sys.executable, "-c", command], capture_output=True,
                                 env=dict(os.environ, JOBS=json.dumps(jobs)))
            self.assertEqual(result == "success", run.returncode == 0, result)
        jobs["vscode-e2e"]["result"] = "success"
        jobs["scope"]["result"] = "failure"
        run = subprocess.run([sys.executable, "-c", command], capture_output=True,
                             env=dict(os.environ, JOBS=json.dumps(jobs)))
        self.assertNotEqual(0, run.returncode)

    def test_coverage_has_manual_dependencies_and_runtime_budget(self):
        coverage = read_workflow("coverage.yml")["jobs"]["coverage"]
        self.assertGreaterEqual(int(coverage["timeout-minutes"]), 210)
        install = next(step["run"] for step in coverage["steps"]
                       if step.get("name") == "Install dependencies")
        for package in ("libgl1-mesa-dev", "libx11-dev", "libxrandr-dev",
                        "libxinerama-dev", "libxcursor-dev", "libxi-dev",
                        "libasound2-dev"):
            with self.subTest(package=package):
                self.assertIn(package, install)

    def test_superseded_runs_share_a_cancellable_group(self):
        # The long runs are never cancelled by another run.
        for name in ("soak", "leaks"):
            with self.subTest(workflow=name):
                concurrency = read_workflow(name + ".yml")["concurrency"]
                self.assertIn("github.run_id", concurrency["group"])
                self.assertEqual("false", str(concurrency["cancel-in-progress"]).lower())
        # Neither is a run started by hand or by Full CI (#2188): a release
        # waits for it.
        for name in ("ci", "coverage", "doc-test", "docs-check", "install-smoke",
                     "ml", "parity", "tsan", "v4-acceptance", "web"):
            with self.subTest(workflow=name):
                concurrency = read_workflow(name + ".yml")["concurrency"]
                self.assertIn("github.run_id", concurrency["group"])
                self.assertEqual("false", str(concurrency["cancel-in-progress"]).lower())

    def test_performance_runs_after_a_release_and_never_blocks(self):
        for name in ("benchmark.yml", "build-time.yml", "slos.yml"):
            with self.subTest(workflow=name):
                workflow = read_workflow(name)
                self.assertEqual({"release", "workflow_dispatch"}, set(workflow["on"]))
                self.assertEqual(["published"], workflow["on"]["release"]["types"])
                self.assertEqual("false", str(workflow["concurrency"]["cancel-in-progress"]).lower())
                for job_name, job in workflow["jobs"].items():
                    if "uses" in job:
                        continue
                    self.assertEqual("true", str(job.get("continue-on-error")).lower(), job_name)

    def test_a_release_built_by_hand_starts_publish_extension(self):
        # A run started by hand for a tag is not a `release` run, and the
        # workflow_run event does not say which tag it built, so the run
        # starts Publish extension itself (#2678).
        jobs = read_workflow("release.yml")["jobs"]
        if "publish-extension" not in jobs:
            self.skipTest("release.yml does not have the job yet (#2678)")
        job = jobs["publish-extension"]
        # Every other job must have succeeded: an upload cannot be undone.
        self.assertEqual(set(jobs) - {"publish-extension", "publish-development"},
                         set(job["needs"]))
        condition = " ".join(job["if"].split())
        self.assertNotIn("||", condition)
        self.assertEqual(
            {"!cancelled()",
             "github.event_name == 'workflow_dispatch'",
             "github.ref == 'refs/heads/main'",
             "startsWith(inputs.tag, 'v')",
             "!inputs.scratch_tag",
             "!inputs.dry_run",
             "!contains(needs.*.result, 'failure')",
             "!contains(needs.*.result, 'cancelled')",
             "!contains(needs.*.result, 'skipped')"},
            set(condition.split(" && ")))
        self.assertEqual({"actions": "write"}, job["permissions"])
        self.assertNotIn("environment", job)
        self.assertEqual(1, len(job["steps"]))
        step = job["steps"][0]
        self.assertEqual("${{ needs.stamp.outputs.artifact_tag }}", step["env"]["TAG"])
        self.assertNotIn("${{", step["run"])
        for part in ("gh workflow run publish-extension.yml", "--ref main",
                     '-f tag="$TAG"', "-f dry_run=false"):
            self.assertIn(part, step["run"])

    def test_only_publish_extension_reaches_the_marketplace(self):
        workflow = read_workflow("publish-extension.yml")
        self.assertEqual({"workflow_run", "workflow_dispatch"}, set(workflow["on"]))
        self.assertEqual({"workflows": ["Release"], "types": ["completed"]},
                         workflow["on"]["workflow_run"])
        inputs = workflow["on"]["workflow_dispatch"]["inputs"]
        self.assertEqual("true", inputs["tag"]["required"])
        self.assertEqual("true", inputs["dry_run"]["default"])
        plan, publish = workflow["jobs"]["plan"], workflow["jobs"]["publish"]
        self.assertIn("github.event.workflow_run.event == 'release' && "
                      "github.event.workflow_run.conclusion == 'success'",
                      " ".join(plan["if"].split()))
        self.assertNotIn("id-token", plan["permissions"])
        self.assertEqual("plan", publish["needs"])
        self.assertIn("github.ref == 'refs/heads/main'", publish["if"])
        self.assertEqual("write", publish["permissions"]["id-token"])
        users = set()
        for path in sorted((ROOT / ".github" / "workflows").glob("*.yml")):
            for name, job in read_workflow(path.name)["jobs"].items():
                environment = job.get("environment")
                if isinstance(environment, dict):
                    environment = environment["name"]
                if environment == "marketplace":
                    users.add((path.name, name))
        self.assertEqual({("publish-extension.yml", "publish")}, users)

    def test_contract_tests_run_on_every_ci_event(self):
        job = read_workflow("ci.yml")["jobs"]["changes"]
        self.assertIn("!cancelled()", job["if"])
        test = next(step for step in job["steps"]
                    if "python tests/ci/test_required_workflows.py" in step.get("run", ""))
        self.assertNotIn("if", test)


if __name__ == "__main__":
    unittest.main()
