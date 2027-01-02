#!/usr/bin/env python3
"""Does this branch take back what main merged a short while ago? (#1778)

A pull request once deleted another pull request's work an hour after it
merged: its tree had been built on an older main and was committed on top
of the new one, so its diff removed everything merged in between, and
nobody read the file list. This script reads the file list.

It compares the branch with the commit of the base it stands on (the merge
base) and with the commits of the base before that one, and reports a path
when the branch

  - puts it back to what it was before one of those commits (the same
    content, or gone again when the commit added it), or
  - removes every line one of those commits added to it (three or more),
    unless it adds all of them to the same file again: git's diff can show
    a function that nobody touched as removed here and added there, where
    the branch adds much code above it (#4388).

A change that means to do this says so in a commit message of the branch,
one path or shell pattern per line:

    Undoes: tests/integration/old_name.sh

Usage: undo_check.py [--base REF] [--head REF] [--window N] [--allow PATTERN]...
  --base REF     the branch the pull request merges into (default origin/main)
  --head REF     the commit to check (default HEAD)
  --window N     how many commits of the base to look back over (default 40)
  --allow P      a path or pattern that is meant to be undone, as `Undoes:`

Exit status: 0 nothing is taken back; 1 something is; 2 usage, or git could
not answer (not a clone, no such ref, a clone too shallow to compare).
"""

import collections
import fnmatch
import subprocess
import sys

MIN_LINES = 3
ABSENT = "0" * 40


class GitError(Exception):
    pass


def git(repo, *args):
    done = subprocess.run(["git", "-C", repo, *args], capture_output=True)
    if done.returncode != 0:
        raise GitError(f"git {' '.join(args)}: "
                       f"{done.stderr.decode(errors='replace').strip()}")
    return done.stdout.decode(errors="replace")


def blob_changes(repo, old, new):
    """path -> (blob before, blob after); ABSENT for a file that is not there."""
    out = git(repo, "diff-tree", "-r", "-z", "--no-renames", "--no-commit-id", old, new)
    fields = out.split("\0")
    changes = {}
    for i in range(0, len(fields) - 1, 2):
        meta = fields[i].split()
        before, after = meta[2], meta[3]
        changes[fields[i + 1]] = (ABSENT if set(before) == {"0"} else before,
                                  ABSENT if set(after) == {"0"} else after)
    return changes


def changed_lines(repo, old, new, sign):
    """path -> Counter of the lines the change adds ('+') or removes ('-'),
    blank lines left out."""
    out = git(repo, "diff", "--no-renames", "--no-color", "--no-ext-diff", "-U0",
              "--src-prefix=a/", "--dst-prefix=b/", old, new)
    lines = collections.defaultdict(collections.Counter)
    path = None
    in_hunk = False
    for line in out.split("\n"):
        if line.startswith("diff --git "):
            path, in_hunk = None, False
        elif not in_hunk and line.startswith("--- a/"):
            path = line[6:]
        elif not in_hunk and line.startswith("+++ b/"):
            path = line[6:]
        elif line.startswith("@@"):
            in_hunk = True
        elif in_hunk and path is not None and line.startswith(sign) and line[1:].strip():
            lines[path][line[1:]] += 1
    return lines


def allowed_patterns(repo, base, head, extra):
    patterns = list(extra)
    for line in git(repo, "log", "--format=%B", f"{base}..{head}").splitlines():
        if line.startswith("Undoes:"):
            pattern = line[len("Undoes:"):].strip()
            if pattern:
                patterns.append(pattern)
    return patterns


def find_undone(repo, base="origin/main", head="HEAD", window=40, allow=()):
    """A list of (path, commit, what) for every path the branch takes back,
    and the summary of the branch's change: (files, deleted paths)."""
    head_sha = git(repo, "rev-parse", "--verify", f"{head}^{{commit}}").strip()
    base_sha = git(repo, "rev-parse", "--verify", f"{base}^{{commit}}").strip()
    stands_on = git(repo, "merge-base", base_sha, head_sha).strip()
    if not stands_on:
        raise GitError(f"{base} and {head} have no commit in common")
    mine = blob_changes(repo, stands_on, head_sha)
    deleted = sorted(p for p, (_, after) in mine.items() if after == ABSENT)
    if not mine:
        return [], (0, [])
    my_removed = changed_lines(repo, stands_on, head_sha, "-")
    my_added = changed_lines(repo, stands_on, head_sha, "+")
    patterns = allowed_patterns(repo, base_sha, head_sha, allow)
    recent = git(repo, "rev-list", "--first-parent", f"-{window}", stands_on).split()
    found = []
    seen = set()
    for commit in recent:
        parents = git(repo, "rev-list", "--parents", "-1", commit).split()[1:]
        if not parents:
            continue  # the first commit of the repository, or the edge of a shallow clone
        theirs = blob_changes(repo, parents[0], commit)
        touched = [p for p in theirs if p in mine]
        if not touched:
            continue
        their_added = None
        for path in touched:
            if path in seen or any(fnmatch.fnmatchcase(path, p) for p in patterns):
                continue
            before, _ = theirs[path]
            what = None
            if mine[path][1] == before:
                what = ("deletes the file it added" if before == ABSENT
                        else "puts the file back to what it was before it")
            else:
                if their_added is None:
                    their_added = changed_lines(repo, parents[0], commit, "+")
                added = their_added.get(path)
                removed = my_removed.get(path)
                if added and removed and sum(added.values()) >= MIN_LINES \
                        and not added - removed \
                        and added - my_added.get(path, collections.Counter()):
                    what = f"removes all {sum(added.values())} lines it added"
            if what:
                seen.add(path)
                found.append((path, commit, what))
    return found, (len(mine), deleted)


def main(argv):
    base, head, window, allow = "origin/main", "HEAD", 40, []
    args = argv[1:]
    while args:
        arg = args.pop(0)
        if arg in ("-h", "--help"):
            print(__doc__.strip())
            return 0
        if arg in ("--base", "--head", "--window", "--allow") and args:
            value = args.pop(0)
            if arg == "--base":
                base = value
            elif arg == "--head":
                head = value
            elif arg == "--allow":
                allow.append(value)
            elif value.isdigit() and int(value) > 0:
                window = int(value)
            else:
                print("undo_check: --window must be a positive integer", file=sys.stderr)
                return 2
        else:
            print(f"undo_check: unknown or incomplete option {arg}", file=sys.stderr)
            return 2
    try:
        repo = git(".", "rev-parse", "--show-toplevel").strip()
        found, (files, deleted) = find_undone(repo, base, head, window, allow)
        subjects = {c: git(repo, "log", "-1", "--format=%h %s", c).strip()
                    for c in {c for _, c, _ in found}}
    except GitError as err:
        print(f"undo_check: {err}", file=sys.stderr)
        return 2
    print(f"undo_check: {head} changes {files} files against {base}"
          + (f" and deletes {len(deleted)}:" if deleted else ", deletes none"))
    for path in deleted:
        print(f"undo_check:   deleted {path}")
    if not found:
        print(f"undo_check: nothing merged in the last {window} commits of {base} is taken back")
        return 0
    by_commit = collections.OrderedDict()
    for path, commit, what in found:
        by_commit.setdefault(commit, []).append((path, what))
    out = sys.stderr
    print(f"undo_check: {head} takes back {len(found)} files of "
          f"{len(by_commit)} commits merged before it:", file=out)
    for commit, paths in by_commit.items():
        print(f"  {subjects[commit]}", file=out)
        for path, what in paths:
            print(f"      {path}: {what}", file=out)
    print("undo_check: a branch brought up to date with `git fetch origin && git rebase\n"
          "origin/main` cannot do this by accident; a tree built on an older main and\n"
          "committed on top of the new one does. Rebase the branch's own change. If the\n"
          "change means to undo these, say so in a commit message, one line per path or\n"
          "pattern: `Undoes: <path>`.", file=out)
    return 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))
