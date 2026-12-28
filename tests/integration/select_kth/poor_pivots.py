#!/usr/bin/env python3
"""Inputs on which Math.select_kth chooses a poor pivot in every round, so
that it finishes with its heap sort (#3268), one per line.

The method is McIlroy's ("A Killer Adversary for Quicksort", 1999): run the
selection on elements whose values are not chosen yet, and fix a value only
when a comparison needs one, as low as possible for the element that looks
like the next pivot. The loop below is that of src/stdlib/math.iron; when the
library changes its pivot or its partition, change it here too.
"""
import sys


def poor(n):
    k = n - 1                      # looking for the largest: the pivots are small
    free = n                       # the value of an element not fixed yet
    value, state = [free] * n, {"next": 0, "candidate": 0}

    def compare(x, y):
        if x == y:
            return 0
        if value[x] == free and value[y] == free:
            fixed = x if x == state["candidate"] else y
            value[fixed] = state["next"]
            state["next"] += 1
        if value[x] == free:
            state["candidate"] = x
        elif value[y] == free:
            state["candidate"] = y
        return value[x] - value[y]

    def least(x, y):
        return x if compare(x, y) < 0 else y

    def most(x, y):
        return x if compare(x, y) > 0 else y

    xs, low, high, budget, draw = list(range(n)), 0, n, 8 * n, [n]

    def sample():
        draw[0] = (draw[0] * 6364136223846793005 + 1442695040888963407) % 2**64
        return xs[low + (draw[0] >> 20) % (high - low)]

    while high - low > 1:
        if budget < high - low:
            break
        budget -= high - low
        a, b, c = sample(), sample(), sample()
        pivot = most(least(a, b), least(most(a, b), c))
        below = at = low
        above = high
        while at < above:
            x = xs[at]
            order = compare(x, pivot)
            if order < 0:
                xs[at], xs[below] = xs[below], x
                below += 1
                at += 1
            elif order > 0:
                above -= 1
                xs[at], xs[above] = xs[above], x
            else:
                at += 1
        if k < below:
            high = below
        elif k >= above:
            low = above
        else:
            raise SystemExit(f"{n}: found in {8 * n - budget} steps, not a poor input")
    else:
        raise SystemExit(f"{n}: finished without the sort")
    # What was never fixed is larger than all the rest, in any order.
    top = state["next"]
    for i in range(n):
        if value[i] == free:
            value[i] = top
            top += 1
    return value


for size in map(int, sys.argv[1:]):
    print(" ".join(map(str, poor(size))))
