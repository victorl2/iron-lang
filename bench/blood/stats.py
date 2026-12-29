"""The statistics of a receipt, from its samples alone.

capture.py writes what these functions give and validate_receipts.py computes
them again, so a receipt cannot say more than its samples do.
"""
import random
import statistics

RESAMPLES, SEED = 2000, 42


def interval(values):
    """95 % percentile bootstrap interval of the median, always the same for the same values."""
    rng, n = random.Random(SEED), len(values)
    medians = sorted(statistics.median([values[rng.randrange(n)] for _ in range(n)]) for _ in range(RESAMPLES))
    return [medians[int(0.025 * RESAMPLES)], medians[int(0.975 * RESAMPLES)]]


def summary(samples):
    """`samples`: field -> one value a round; a field may be null where the machine has no counter for it."""
    out = {f"{field}_median": statistics.median(values) for field, values in samples.items() if values is not None}
    out["wall_ns_ci95"] = interval(samples["wall_ns"])
    return out


def comparison(of, against, results):
    """How fast `of` is against `against`: above 1, `of` is faster. The interval is of the ratios of the same round."""
    mine, other = results[of]["samples"]["wall_ns"], results[against]["samples"]["wall_ns"]
    low, high = interval([b / a for a, b in zip(mine, other)])
    out = {"of": of, "against": against, "ratio": round(statistics.median(other) / statistics.median(mine), 4),
           "ci95": [round(low, 4), round(high, 4)],
           "verdict": "faster" if low > 1 else "slower" if high < 1 else "inconclusive"}
    a, b = results[of]["samples"]["instructions"], results[against]["samples"]["instructions"]
    out["same_tier"] = results[of]["tier"] == results[against]["tier"]
    out["instructions_ratio"] = round(statistics.median(b) / statistics.median(a), 4) if a and b else None
    return out


def comparisons(roles, results):
    """Iron against everything, and Blood against the reference: `roles` maps a program to its role."""
    def of(role):
        return [p for p in results if roles[p] == role]
    pairs = [(i, p) for i in of("iron") for p in results if p != i]
    pairs += [(b, r) for b in of("blood") for r in of("reference")]
    return [comparison(a, b, results) for a, b in pairs]
