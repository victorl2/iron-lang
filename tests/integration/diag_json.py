"""The JSON lines of `--format=json` (manual 10.7), for the tests that read them."""
import json


def parse(text):
    """The report in `text`: its `diagnostics` in order, and its `summary`,
    the last line. ValueError when it is not such a report."""
    lines = [json.loads(line) for line in text.splitlines()]
    if not lines or lines[-1].get("type") != "summary" or \
            any(d.get("type") != "diagnostic" for d in lines[:-1]):
        raise ValueError("not a --format=json report: " + text[:300])
    return {"diagnostics": lines[:-1], "summary": lines[-1]}


def fixes(d):
    """The fixes of a diagnostic, best first."""
    return ([d["fix"]] if d["fix"] else []) + d["other_fixes"]


def apply(text, edits):
    """`text` (bytes) after the edits of a fix."""
    starts = [0]
    for i, b in enumerate(text):
        if b == 10:
            starts.append(i + 1)
    starts.append(len(text))

    def off(line, col):
        return starts[line - 1] + col - 1
    for e in sorted(edits, key=lambda e: (e["line"], e["col"]), reverse=True):
        a, b = off(e["line"], e["col"]), off(e["end_line"], e["end_col"])
        text = text[:a] + e["new_text"].encode() + text[b:]
    return text
