"""When the numbers of a session may be published. See METHOD.md."""
MAX_LOAD, MIN_RUNS, MIN_PERFORMANCE_SHARE = 0.5, 10, 0.95


def gates(system, session, workloads):
    """The gates of a machine, each with what was seen. Every one has to hold."""
    def gate(name, required, observed, ok):
        return {"name": name, "required": required, "observed": observed, "ok": bool(ok)}
    worst = lambda key: max((w[key] for w in workloads), default=None)
    before, other = worst("load_before"), worst("other_cpu")
    counted = all(r["samples"][f] for w in workloads for r in w["results"].values() for f in ("instructions", "cycles"))
    out = [
        gate("parity", "every program prints the same bytes", all(w["parity"]["ok"] for w in workloads), all(w["parity"]["ok"] for w in workloads)),
        gate("order", "ABBA", session["order"], session["order"] == "ABBA"),
        gate("runs", f">= {MIN_RUNS}", session["runs"], session["runs"] >= MIN_RUNS),
        gate("lock", "one session at a time", session["locked"], session["locked"]),
        gate("instructions and cycles counted", True, counted, counted),
        gate("load before each workload", f"<= {MAX_LOAD}", before, before is not None and before <= MAX_LOAD),
        gate("processors busy with other work", f"<= {MAX_LOAD}", other, other is not None and other <= MAX_LOAD),
    ]
    if system == "macOS":
        share = min((min(r["samples"]["performance_core_share"]) for w in workloads for r in w["results"].values()), default=0)
        out += [gate("mains power", True, session["mains_power"], session["mains_power"]),
                gate("cycles on performance cores", f">= {MIN_PERFORMANCE_SHARE}", share, share >= MIN_PERFORMANCE_SHARE)]
    else:
        out.append(gate("pinned", "one processor", session["pinned_cpu"], session["pinned_cpu"] is not None))
    return out


def tier(found):
    return "publishable" if all(g["ok"] for g in found) else "exploratory"
