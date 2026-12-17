# Contributing to Iron

Thanks for your interest in Iron! Contributions of all sizes are welcome, whether this is your first open-source contribution or you have been building compilers for years. You do not need to know the whole codebase to get involved.

## Ways to help

- Report bugs or share a small example of something that surprised you.
- Improve documentation, fix typos, or add examples.
- Add tests, fix bugs, or improve tooling and performance.
- Try Iron in a project and share what works and what could be better.
- Help answer questions or review proposed changes.

Not sure where to start? [Open an issue](https://github.com/victorl2/iron-lang/issues) and tell us what interests you. Questions and suggestions are welcome too.

## Getting started

1. Check existing issues and pull requests for related work.
2. Follow [INSTALL.md](INSTALL.md) to build Iron locally if your change needs it.
3. Make a focused change on a branch in your fork, then open a pull request.

Small fixes can go straight to a PR—no prior approval or separate issue is needed. For larger features or changes to language behavior, starting a discussion in an issue can help agree on a direction before you invest a lot of time.

Draft PRs and work in progress are welcome. You do not need a complete solution to ask for feedback or help.

## Opening a pull request

A short written description is enough. Explain what changed and why, and link a related issue if there is one. Mention how you checked the change and any known limitations or questions you would like help with.

Videos, screen recordings, and voice narration are not required. Screenshots or other demonstrations are optional—include them only if they help explain the change.

For code changes, add or update relevant tests when practical, especially for bug fixes and behavior changes. Run the tests related to your change and share the results. Documentation-only changes generally just need a check for clarity, formatting, and working links.

Before a pull request merges, the quick subset must pass on the exact commit being merged: run `scripts/ci/quick.sh` locally after your last rebase on `main`, and wait for the `quick` check on the pull request. It takes a few minutes at most. A push or a rebase after a pass means running it again. `quick` is the only CI a pull request runs, so before pushing, also run the tests of what you changed on your own machine. The full CI runs by hand and before every release. See [docs/dev/quick-tests.md](docs/dev/quick-tests.md) and [docs/dev/ci-gates.md](docs/dev/ci-gates.md).

Bring a branch up to date with `git fetch origin && git rebase origin/main` (or by merging `origin/main` into it), never by committing your tree on top of a newer `main`. Before merging, read the file list of the pull request (`gh pr diff <n> --name-only`): every file in it should be one you meant to change. `scripts/ci/quick.sh` fails when the branch takes back what `main` merged shortly before it; a change that means to do so says `Undoes: <path>` in a commit message.

The website describes the latest release, and it is built from `docs/` on `main`. When a change adds or changes something a page of the site says (a rule, a diagnostic, a library call), put the new text between `<!-- unreleased -->` and `<!-- /unreleased -->` so the site leaves it out until the next release; a correction of text that was wrong about the release needs no marker, but it changes what the site publishes, so check it against the release (`python3 scripts/check_site_release.py`) and record it with `python3 scripts/released_docs.py lock --update`. The `quick` check fails when the published text changed and the lock was not updated. See [docs/dev/site-and-releases.md](docs/dev/site-and-releases.md).

If you cannot run a test or are unsure how to test something, say so in the PR. That is a good place to ask for guidance, not a reason to avoid contributing.

## Working together

Be kind, respectful, and constructive. Assume good intentions, explain feedback, and focus on the work rather than the person. Learning and asking questions are part of contributing.

Reviews are a conversation. Keep changes focused where possible, and feel free to ask for clarification or explain a different approach. Use the language you are most comfortable with; clear communication matters more than perfect English.

## AI-assisted contributions

AI tools are welcome, but never required. Please review and test their output as you would any other code, and be ready to discuss the approach. If something is unclear, ask for help—there is no special walkthrough or proof-of-authorship requirement.

## License

Please only submit work you have the right to contribute under the project's [Apache License 2.0](LICENSE), and preserve any required third-party notices.

Thanks for helping make Iron better!
