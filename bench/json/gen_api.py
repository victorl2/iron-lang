"""Recreate the original API and single-request fixtures from 4cf96357."""
import json
from pathlib import Path
import random
import sys

WORDS = "alpha beta gamma delta epsilon zeta eta theta iota kappa lambda mu nu xi omicron pi rho sigma tau".split()


def user(i, rng):
    return {
        "id": 100000 + i,
        "uuid": "%08x-%04x-%04x-%04x-%012x" % tuple(rng.getrandbits(b) for b in (32, 16, 16, 16, 48)),
        "name": " ".join(rng.choice(WORDS).capitalize() for _ in range(2)),
        "email": f"user{i}@example.com",
        "active": rng.random() < 0.7,
        "balance": round(rng.uniform(-1000, 100000), 2),
        "score": rng.random(),
        "created_at": "2026-%02d-%02dT%02d:%02d:%02dZ" % (
            rng.randint(1, 12), rng.randint(1, 28), rng.randint(0, 23), rng.randint(0, 59), rng.randint(0, 59)),
        "tags": rng.sample(WORDS, rng.randint(0, 5)),
        "address": {
            "street": "%d %s St" % (rng.randint(1, 9999), rng.choice(WORDS).capitalize()),
            "city": rng.choice(WORDS).capitalize() + "ville",
            "zip": "%05d" % rng.randint(0, 99999),
            "geo": {"lat": rng.uniform(-90, 90), "lng": rng.uniform(-180, 180)},
        },
        "manager_id": None if rng.random() < 0.5 else rng.randint(1, 1000),
        "note": rng.choice(["", "VIP élève", "line1\nline2", 'quote "x"', "tab\there"]),
    }


def main(directory):
    rng = random.Random(7)
    api = {"status": "ok", "page": 1, "total": 2600, "data": [user(i, rng) for i in range(2600)]}
    small = json.dumps(user(1, rng), ensure_ascii=False).encode("utf-8")
    (directory / "api.json").write_bytes(json.dumps(api, ensure_ascii=False).encode("utf-8"))
    (directory / "small.json").write_bytes(small)
    (directory / "small-repeat.ndjson").write_bytes((small + b"\n") * 4096)


if __name__ == "__main__":
    main(Path(sys.argv[1]))
