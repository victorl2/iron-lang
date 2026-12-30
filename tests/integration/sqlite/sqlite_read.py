#!/usr/bin/env python3
"""`import sqlite` against SQLite itself (#3381).

    sqlite_read.py IRONC WORKDIR [SEED [DATABASES [DAMAGED]]]

SQLite (the library in Python) writes databases of many shapes: page sizes,
reserved bytes, auto-vacuum, schemas made at random, large values, deleted
rows, columns added later, indexes. sqlite_dump.iron prints what the Iron
module reads in each, and that has to be what SQLite answers, row for row
and in the same order. Then files with bytes changed or cut off, which have
to give rows or an error and never a stop; and files another program is
writing, or stopped writing."""
import os
import random
import sqlite3
import struct
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
TOOL = os.path.join(HERE, "sqlite_dump.iron")


class Text(bytes):
    """A TEXT value, told apart from a blob."""


def connect(path):
    db = sqlite3.connect(path, isolation_level=None, timeout=0)
    db.text_factory = Text
    return db


def show(v):
    if v is None:
        return "N"
    if isinstance(v, int):
        return f"I{v}"
    if isinstance(v, float):
        return "F%d" % struct.unpack("<Q", struct.pack("<d", v))
    return ("T" if isinstance(v, Text) else "B") + bytes(v).hex()


def quoted(name):
    return '"' + name.replace('"', '""') + '"'


AFFINITY = {}


def affinity(declared, strict):
    """What SQLite does with values given to a column of this type."""
    if strict and declared.upper() == "ANY":
        return "BLOB"
    if declared not in AFFINITY:
        db = sqlite3.connect(":memory:")
        db.execute(f"CREATE TABLE t(c {declared})")
        db.executemany("INSERT INTO t VALUES(?)", [("12",), (12,)])
        first, second = [r[0] for r in db.execute("SELECT typeof(c) FROM t")]
        AFFINITY[declared] = {("text", "integer"): "BLOB", ("text", "text"): "TEXT",
                              ("real", "real"): "REAL", ("integer", "integer"): "NUMERIC"}[first, second]
    return AFFINITY[declared]


def expected(path, indexes):
    """The lines sqlite_dump.iron has to print. `indexes`: for each index
    made by the test, the query that gives its entries, and for each table
    without rowid the order of its key."""
    db = connect(path)
    out = []
    schema = db.execute("SELECT name, type, rootpage FROM sqlite_schema ORDER BY rowid").fetchall()
    tables = [b"sqlite_schema"] + [n for n, t, r in schema if t == b"table" and r]
    options = {r[1].decode(): (bool(r[4]), bool(r[5])) for r in db.execute("PRAGMA table_list")}
    for name in tables:
        name = name.decode()
        without, strict = options.get(name, (False, False))
        out.append(f"table {name.encode().hex()} {'without' if without else 'rowid'}")
        columns = db.execute(f"PRAGMA table_xinfo({quoted(name)})").fetchall()
        for _, column, declared, not_null, _, key, hidden in columns:
            kind = affinity(declared.decode(), strict) if name != "sqlite_schema" else None
            out.append(("column", column, declared, kind, bool(not_null), key, hidden == 2))
        names = ", ".join("NULL" if c[6] == 2 else quoted(c[1].decode()) for c in columns)
        virtual = [c[6] == 2 for c in columns]
        if without:
            rows = db.execute(f"SELECT {names} FROM {quoted(name)} " +
                              (f"ORDER BY {indexes['key of ' + name]}" if indexes else ""))
        else:
            rows = db.execute(f"SELECT _rowid_, {names} FROM {quoted(name)} NOT INDEXED ORDER BY _rowid_")
        for row in rows:
            line = []
            if not without:
                line, row = [str(row[0])], row[1:]
            out.append("row " + " ".join(line + ["?" if h else show(v) for v, h in zip(row, virtual)]))
    for name, kind, _ in schema:
        if kind != b"index":
            continue
        entries = None
        if indexes and name.decode() in indexes:
            entries = [tuple(r) for r in db.execute(indexes[name.decode()])]
        out.append(("index", name, entries))
    db.close()
    return out


def number(text):
    """An index keeps 2.0 as 2, and so does a table before the type of the
    column is looked at."""
    if text[:1] == "F":
        x = struct.unpack("<d", struct.pack("<Q", int(text[1:])))[0]
        if abs(x) < 2 ** 63 and x == int(x):
            return f"I{int(x)}"
    return text


def compare(path, got, want):
    """None, or what differs."""
    lines = got.split("\n")
    if lines and lines[-1] == "":
        lines.pop()
    at = 0
    for w in want:
        if at >= len(lines):
            return f"the output ends, and {w} is missing"
        line = lines[at]
        at += 1
        if isinstance(w, str):
            if line != w:
                return f"got  {line[:300]}\nwant {w[:300]}"
        elif w[0] == "column":
            _, column, declared, kind, not_null, key, virtual = w
            parts = line.split(" ")
            mine = "NUMERIC" if parts[3] == "INTEGER" else parts[3]
            # (SQLite gives its six standard types in capitals)
            spelled = bytes.fromhex(parts[2][1:-1])
            if declared in (b"ANY", b"BLOB", b"INT", b"INTEGER", b"REAL", b"TEXT"):
                spelled = spelled.upper()
            ok = parts[1] == column.hex() and spelled == declared
            ok = ok and (kind is None or mine == kind)
            ok = ok and parts[4:] == [str(not_null).lower(), str(key), str(virtual).lower()]
            if not ok:
                return f"got  {line}\nwant {column} {declared} {kind} {not_null} {key} {virtual}"
        else:
            _, name, entries = w
            if line.split(" ")[1] != name.hex():
                return f"got  {line}\nwant the index {name}"
            mine = []
            while at < len(lines) and lines[at].startswith("entry "):
                mine.append([number(v) for v in lines[at].split(" ")[1:]])
                at += 1
            if entries is not None and mine != [[number(show(v)) for v in e] for e in entries]:
                return f"index {name}: {len(mine)} entries, {len(entries)} expected, or another order"
    if at != len(lines):
        return f"more than expected: {lines[at][:300]}"
    return None


# ── Databases made at random ───────────────────────────────────────────────

TYPES = ["", "INTEGER", "INT", "integer", "BIGINT", "TEXT", "VARCHAR(20)", "varchar( 20 )", "REAL", "DOUBLE PRECISION",
         "FLOAT", "BLOB", "NUMERIC", "DECIMAL(10, 5)", "BOOLEAN", "DATE", "CHARACTER VARYING (7)",
         "FLOATING POINT", "unsigned  big /* wide */ int", "STRING", "TEXT BLOB", "[my type]", '"INT"', "REALBLOB"]


def value(rng, usable):
    pick = rng.randrange(16)
    if pick < 2:
        return None
    if pick < 6:
        bits = rng.choice([1, 3, 7, 8, 15, 16, 23, 24, 31, 32, 47, 48, 62, 63])
        n = rng.randrange(1 << bits)
        return -n - 1 if rng.random() < 0.4 else n
    if pick < 9:
        return rng.choice([0.0, -0.0, 1.5, 2.0, -3.0, 1e300, 5e-324, 1e15, 2.0 ** 47, 2.0 ** 48, 2.0 ** 63, -2.0 ** 63,
                           float("inf"), float("-inf"), rng.random(), rng.gauss(0, 1e6)])
    if pick < 13:
        size = rng.choice([0, 1, 5, 20, 57, 58, 200, rng.randrange(1, 40)])
    else:
        # around the sizes where a value leaves its page
        size = max(0, rng.choice([usable - 35, usable, 2 * usable, (usable - 12) * 64 // 255 - 23,
                                  (usable - 12) * 32 // 255 - 23]) + rng.randrange(-12, 13))
        if rng.random() < 0.1:
            size = usable * rng.randrange(3, 20) + rng.randrange(9)
    if rng.random() < 0.5:
        alphabet = rng.choice(["ab", "abcdefghijklmnopqrstuvwxyz 0123456789", "é漢🙂x"])
        text = "".join(rng.choice(alphabet) for _ in range(min(size, 3000)))
        return text * (size // max(1, len(text)) or 1)
    return rng.randbytes(size)


DEFAULTS = ["5", "-7", "+3", "0", "9223372036854775807", "1.5", "-2.25", "2.0", "'text'", "''", "'it''s'", "NULL",
            "x'00ff'", "TRUE", "false", "(12)", "('in')", "- 4", "word", '"quoted"', "'12'", "'1.5'"]


def number_kept_as_written():
    """Whether this SQLite gives a row older than a TEXT column the number of
    its DEFAULT as it is written, as Iron does: 3.45 to 3.53 give 1e3, 3.55
    gives 1000.0."""
    db = sqlite3.connect(":memory:")
    db.execute("CREATE TABLE t(a)")
    db.execute("INSERT INTO t VALUES(1)")
    db.execute("ALTER TABLE t ADD COLUMN b TEXT DEFAULT 1e3")
    kept = db.execute("SELECT b FROM t").fetchone()[0] == "1e3"
    db.close()
    return kept


# (The place in the list is part of what each seed makes.)
DEFAULTS.append("1e3" if number_kept_as_written() else "1000.0")


def make(rng, path):
    """Writes a database and gives the queries for its indexes."""
    page_size = rng.choice([512, 512, 1024, 1024, 2048, 4096, 4096, 8192, 16384, 32768, 65536])
    reserve = rng.choice([0, 0, 0, 0, 1, 8, 32]) if page_size > 512 else rng.choice([0, 0, 0, 32])
    if reserve:
        db = connect(path)
        db.execute(f"PRAGMA page_size={page_size}")
        db.execute("PRAGMA synchronous=OFF")
        db.execute("CREATE TABLE x(a)")
        db.execute("DROP TABLE x")
        db.execute("VACUUM")
        db.close()
        with open(path, "r+b") as f:
            head = bytearray(f.read(page_size))
            head[20] = reserve
            head[105:107] = struct.pack(">H", (page_size - reserve) & 0xffff)
            f.seek(0)
            f.write(head)
    db = connect(path)
    db.execute(f"PRAGMA page_size={page_size}")
    db.execute("PRAGMA synchronous=OFF")
    if not reserve:
        db.execute(f"PRAGMA auto_vacuum={rng.choice([0, 0, 1, 2])}")
    if rng.random() < 0.1:
        db.execute("PRAGMA legacy_file_format=ON")
    usable = page_size - reserve
    indexes = {}
    db.execute("BEGIN")
    for t in range(rng.randrange(0, 5)):
        table = rng.choice([f"t{t}", f"odd name {t}", f'q"{t}', f"[é{t}]", f"T_{t}"])
        strict = rng.random() < 0.15
        without = rng.random() < 0.3
        columns, extra, key = [], [], None
        count = rng.choice([1, 2, 3, 4, 7, 30])
        style = rng.randrange(4)
        for c in range(count):
            declared = rng.choice(["INT", "INTEGER", "TEXT", "REAL", "BLOB", "ANY"]) if strict else rng.choice(TYPES)
            names = [f"c{c}", f"c{c}", f"key {c}", f"é{c}", f"c'{c}"]
            columns.append([rng.choice(names), declared, "", False])
        if without or style:
            size = rng.randrange(1, min(count, 3) + 1)
            key = rng.sample(range(count), size)
            if size == 1 and rng.random() < 0.5:
                if rng.random() < 0.5 and not strict:
                    columns[key[0]][1] = rng.choice(["INTEGER", "integer", "Integer", "INT"])
                kind = rng.choice([" PRIMARY KEY", " primary key asc", " PRIMARY KEY DESC",
                                   " CONSTRAINT pk PRIMARY KEY ON CONFLICT ABORT"])
                columns[key[0]][2] += kind
                indexes["key of " + table] = quoted(columns[key[0]][0]) + (" DESC" if "DESC" in kind else "")
            else:
                names = ", ".join(quoted(columns[k][0]) + rng.choice(["", " DESC", " ASC", " COLLATE nocase"]) for k in key)
                extra.append(rng.choice(["", "CONSTRAINT k "]) + f"PRIMARY KEY ({names})")
                indexes["key of " + table] = names
        if count > 2 and rng.random() < 0.3:
            c = rng.randrange(1, count)
            if key is None or c not in key:
                columns[c][2] = rng.choice([" GENERATED ALWAYS AS (1 + 2)", " AS ('x' || ')')", " AS (3) VIRTUAL",
                                            " GENERATED ALWAYS AS (upper('s')) STORED", " as (5) stored"])
                columns[c][3] = True
        for c in columns:
            if not c[3] and rng.random() < 0.3:
                c[2] += rng.choice([" DEFAULT 3", " DEFAULT 'a,b)'", " CHECK (1 < 2)", " COLLATE NOCASE", " NULL",
                                    " DEFAULT (1 + (2))", " REFERENCES other(id) ON DELETE SET NULL DEFERRABLE INITIALLY DEFERRED",
                                    " -- a note, with ' and )\n", " /* , */ ", " REFERENCES o NOT DEFERRABLE",
                                    " default current_timestamp"])
        if rng.random() < 0.3:
            extra.append(rng.choice(["CHECK (1)", f"FOREIGN KEY ({quoted(columns[0][0])}) REFERENCES p(x) ON UPDATE CASCADE",
                                     f"CHECK ({quoted(columns[0][0])} IS NULL OR 1)"]))
        parts = [quoted(n) + (" " + d if d else "") + s for n, d, s, _ in columns] + extra
        options = ", ".join((["WITHOUT ROWID"] if without else []) + (["STRICT"] if strict else []))
        try:
            db.execute(f"CREATE TABLE {quoted(table)}({', '.join(parts)}) {options}")
        except sqlite3.OperationalError as e:
            if "generated" in str(e) or "at least one" in str(e):
                continue
            raise
        plain = [quoted(c[0]) for c in columns if not c[3]]
        for i in range(rng.choice([0, 0, 1, 1, 2])):
            picks = rng.sample(plain, rng.randrange(1, min(len(plain), 3) + 1))
            ends = [rng.choice(["", " DESC"]) for _ in picks]
            collate = [rng.choice(["", "", " COLLATE NOCASE", " COLLATE RTRIM", " COLLATE BINARY"]) for _ in picks]
            where = rng.choice(["", "", "", f" WHERE {picks[0]} IS NOT NULL"])
            name = f"index {t} {i}"
            terms = ", ".join(p + c + e for p, c, e in zip(picks, collate, ends))
            db.execute(f"CREATE INDEX {quoted(name)} ON {quoted(table)}({terms}){where}")
            if not without:
                indexes[name] = (f"SELECT {', '.join(picks)}, _rowid_ FROM {quoted(table)}{where} "
                                 f"ORDER BY {terms}, _rowid_")
        fill = f"INSERT OR IGNORE INTO {quoted(table)}({', '.join(plain)}) VALUES({', '.join('?' * len(plain))})"
        rows = rng.choice([0, 1, 5, 60, 60, 400])
        # (as many bytes in every database, whatever the size of the page)
        room = 600000
        for r in range(rows):
            row = [value(rng, usable) for _ in plain]
            room -= sum(len(v) for v in row if isinstance(v, (str, bytes)))
            if room < 0:
                break
            try:
                db.execute(fill, row)
            except sqlite3.IntegrityError:
                pass
        if not without and rng.random() < 0.3:
            for rowid in (-2 ** 63, -5, 2 ** 40, 2 ** 63 - 1):
                try:
                    db.execute(f"UPDATE OR IGNORE {quoted(table)} SET _rowid_ = {rowid} WHERE _rowid_ = "
                               f"(SELECT _rowid_ FROM {quoted(table)} ORDER BY _rowid_ LIMIT 1 OFFSET {rng.randrange(5)})")
                except sqlite3.IntegrityError:
                    pass
        if rng.random() < 0.4:
            db.execute(f"DELETE FROM {quoted(table)} WHERE length(quote({plain[0]})) % 3 = {rng.randrange(3)}")
        for a in range(rng.choice([0, 0, 0, 1, 3])):
            declared = rng.choice(["INT", "INTEGER", "TEXT", "REAL", "BLOB", "ANY"]) if strict else rng.choice(TYPES)
            default = rng.choice(DEFAULTS)
            try:
                db.execute(f"ALTER TABLE {quoted(table)} ADD COLUMN added{a} {declared} DEFAULT {default}")
            except sqlite3.OperationalError:
                pass    # a value a STRICT table does not take
            if rng.random() < 0.5:
                try:
                    db.execute(fill, [value(rng, usable) for _ in plain])
                except sqlite3.IntegrityError:
                    pass
    if rng.random() < 0.3:
        db.execute("CREATE VIEW v AS SELECT 1")
        db.execute("CREATE TABLE au(id INTEGER PRIMARY KEY AUTOINCREMENT, s TEXT UNIQUE, CHECK(s <> 'x') UNIQUE(id, s))")
        db.execute("INSERT INTO au(s) VALUES('one'), ('two'), (CAST(x'ff00fe' AS TEXT))")
        db.execute("CREATE TRIGGER tr AFTER INSERT ON au BEGIN SELECT 1; END")
    db.execute("COMMIT")
    if rng.random() < 0.3:
        db.execute("VACUUM")
    db.close()
    return indexes


class Runner:
    def __init__(self, exe, valgrind=None):
        self.run_with = ([valgrind, "-q", "--error-exitcode=97", "--leak-check=full"] if valgrind else []) + [exe]

    def __call__(self, *args):
        r = subprocess.run(self.run_with + list(args), capture_output=True, text=True, timeout=1800)
        if r.returncode != 0:
            sys.exit(f"{' '.join(args)}: exit {r.returncode}\n{r.stdout[-2000:]}\n{r.stderr[-3000:]}")
        return r.stdout


def remove(path):
    for suffix in ("", "-journal", "-wal", "-shm", ".held", ".go", ".free", ".again"):
        if os.path.exists(path + suffix):
            os.remove(path + suffix)


def written_by_sqlite(tools, work, seed, count):
    rows = 0
    for n in range(count):
        path = os.path.join(work, "made.db")
        remove(path)
        indexes = make(random.Random(f"{seed}/{n}"), path)
        want = expected(path, indexes)
        rows += sum(1 for w in want if isinstance(w, str) and w.startswith("row "))
        for i, (name, tool) in enumerate(tools):
            how = ["dump", "image", "immutable"][(n + i) % 3]
            wrong = compare(path, tool(how, path), want)
            if wrong:
                sys.exit(f"database {n} of seed {seed} ({name}, {how}), kept as {path}:\n{wrong}")
        # some rowids that are there, some that are not
        db = connect(path)
        for (table,) in db.execute("SELECT name FROM sqlite_schema WHERE type='table' AND rootpage > 0").fetchall():
            table = table.decode()
            try:
                ids = [r[0] for r in db.execute(f"SELECT _rowid_ FROM {quoted(table)} ORDER BY _rowid_")]
            except sqlite3.OperationalError:
                continue
            rng = random.Random(n)
            asked = rng.sample(ids, min(len(ids), 12)) + [0, -2 ** 63, 2 ** 63 - 1]
            asked += [min(i + 1, 2 ** 63 - 1) for i in asked[:4]]
            got = tools[0][1]("seek", path, table, *map(str, asked)).split("\n")
            there = set(ids)
            for i, line in zip(asked, got):
                after = next((x for x in ids if x > i), None) if i in there else next((x for x in ids if x >= i), None)
                end = "end" if after is None else f"then {after}"
                head = f"true {i} " if i in there else "false"
                if not (line.startswith(head) and line.endswith(" " + end)):
                    sys.exit(f"database {n} of seed {seed}: seek {i} in {table}: got {line[:200]}, want {head}...{end}")
        db.close()
    return rows


def still_sound(tool, path, answer):
    """A changed file SQLite finds nothing wrong with is read as it reads
    it. 1 when it is one."""
    with open(path, "rb") as f:
        head = f.read(100)
    if len(head) < 100:
        return 0
    # A page that was cut SQLite fills with zeros; here it is an error.
    # Of the encoding it looks at two bits, and the format has three values.
    if any(x in answer for x in ("ends inside the page", "and says it has", "shorter than one page",
                                    "page 1: text encoding")):
        return 0
    try:
        db = connect(path)
        # (text encoding, write-ahead mode: other tests)
        if head[18] != 1 or head[19] != 1 or db.execute("PRAGMA encoding").fetchone()[0] != b"UTF-8":
            return 0
        if [r[0] for r in db.execute("PRAGMA integrity_check")] != [b"ok"]:
            return 0
        db.close()
        want = [w if isinstance(w, str) or w[0] == "column" else (w[0], w[1], None) for w in expected(path, None)]
    except (sqlite3.Error, UnicodeDecodeError):
        return 0
    if "not supported" in answer:
        return 0
    if "error" in answer:
        sys.exit(f"{path}: SQLite finds nothing wrong, and the answer is: {answer}")
    wrong = compare(path, tool("immutable", path), want)
    if wrong:
        sys.exit(f"{path}: a changed file SQLite finds nothing wrong with:\n{wrong}")
    return 1


def damaged(tools, work, seed, count, how="damaged"):
    """Files with bytes changed or cut off."""
    rng = random.Random(f"{seed}/damaged")
    sources = []
    for n in range(12):
        path = os.path.join(work, f"source{n}.db")
        remove(path)
        while True:
            make(rng, path)
            if 2000 < os.path.getsize(path) < 400000:
                break
            remove(path)
        with open(path, "rb") as f:
            sources.append(f.read())
    refused = sound = 0
    batch = []
    for n in range(count):
        data = bytearray(rng.choice(sources))
        page = struct.unpack(">H", data[16:18])[0]
        page = 65536 if page == 1 else page
        kind = rng.randrange(8)
        for _ in range(rng.choice([1, 1, 2, 5, 20])):
            if kind == 0:
                at = rng.randrange(100)
            elif kind < 5:
                # the start of a page: its kind, its cells, their places
                start = rng.randrange(len(data) // page) * page
                at = start + (100 if start == 0 else 0) + rng.randrange(40)
            else:
                at = rng.randrange(len(data))
            data[at % len(data)] = rng.choice([0, 1, 127, 128, 255, rng.randrange(256), data[at % len(data)] ^ (1 << rng.randrange(8))])
        if kind == 7:
            del data[rng.randrange(len(data)):]
        batch.append(bytes(data))
        if len(batch) == 200 or n == count - 1:
            paths = []
            for i, b in enumerate(batch):
                paths.append(os.path.join(work, f"damaged{i}.db"))
                with open(paths[-1], "wb") as f:
                    f.write(b)
            for name, tool in tools:
                out = tool(how, *paths)
                lines = [x for x in out.split("\n") if x]
                if len(lines) != len(paths):
                    sys.exit(f"damaged files ({name}): {len(lines)} answers for {len(paths)} files")
            refused += sum(1 for x in lines if "error" in x)
            if how == "damaged":
                for p, line in zip(paths, lines):
                    sound += still_sound(tools[0][1], p, line)
            for p in paths:
                os.remove(p)
            batch = []
    return refused, sound


def wait_for(path, process):
    end = time.monotonic() + 600
    while not os.path.exists(path):
        if process.poll() is not None or time.monotonic() > end:
            sys.exit(f"{path} did not appear")
        time.sleep(0.01)


WRITER = """
import os, sqlite3, sys
db = sqlite3.connect(sys.argv[1], isolation_level=None)
db.execute("PRAGMA cache_size=5")
db.execute("PRAGMA cache_spill=%s" % ("ON" if sys.argv[2] == "spill" else "OFF"))
db.execute("BEGIN IMMEDIATE")
db.execute("UPDATE t SET a = a + 1000000, b = zeroblob(300)")
open(sys.argv[1] + ".held", "w").close()
sys.stdin.read()
"""


def shared(exe, work):
    """A file that others write."""
    path = os.path.join(work, "shared.db")
    remove(path)
    run = Runner(exe)
    db = connect(path)
    db.execute("PRAGMA page_size=1024")
    db.execute("CREATE TABLE t(a INTEGER, b BLOB)")
    db.executemany("INSERT INTO t VALUES(?, zeroblob(200))", [(i,) for i in range(2000)])

    def say(what, got, want):
        if got != want:
            sys.exit(f"{what}:\ngot  {got[:300]!r}\nwant {want[:300]!r}")

    # A scan keeps a writer out, and only while it runs; the next scan sees
    # what was written in between.
    reader = subprocess.Popen([exe, "hold", path, "t"], stdout=subprocess.PIPE, text=True)
    wait_for(path + ".held", reader)
    try:
        db.execute("DELETE FROM t WHERE a > 5")
        sys.exit("a scan does not keep a writer out")
    except sqlite3.OperationalError as e:
        say("the writer", str(e), "database is locked")
    open(path + ".go", "w").close()
    wait_for(path + ".free", reader)
    db.execute("BEGIN")
    db.execute("INSERT INTO t VALUES(-1, NULL)")
    db.execute("PRAGMA user_version=5")
    db.execute("COMMIT")
    open(path + ".again", "w").close()
    say("the reader", reader.communicate(timeout=600)[0], "rows 2000\nrows 2001\n")

    # A writer in the middle of its change: before it touches the file a
    # reader sees the state before; while it writes the file, nobody reads.
    before = run("dump", path)
    for spill, want in (("keep", before), ("spill", "error the database is being written\n")):
        remove_later = path + ".held"
        if os.path.exists(remove_later):
            os.remove(remove_later)
        writer = subprocess.Popen([sys.executable, "-c", WRITER, path, spill], stdin=subprocess.PIPE)
        wait_for(path + ".held", writer)
        say(f"a writer at work ({spill})", run("dump", path), want)
        writer.kill()
        writer.wait()
        after = run("dump", path)
        if spill == "keep":
            # Its journal was begun and names no page yet, or it is whole:
            # either way it is nobody's, and SQLite is asked to look.
            if after != before and "has to be played back" not in after:
                sys.exit(f"after a writer that stopped: {after[:200]}")
        else:
            say("half of a change", after, f"error a program stopped while it was writing, and {path}-journal has to be played back\n")
            say("half of a change, immutable", run("immutable", path), after)
        # SQLite plays the journal back
        db.execute("BEGIN IMMEDIATE")
        db.execute("COMMIT")
        say("after the recovery", run("dump", path), before)

    # Write-ahead mode.
    db.execute("PRAGMA journal_mode=WAL")
    db.execute("INSERT INTO t VALUES(-2, NULL)")
    say("write-ahead mode", run("dump", path),
        "error not supported: a database in write-ahead mode, unless it is opened with open_immutable\n")
    say("a log with changes", run("immutable", path),
        f"error a program stopped while it was writing, and {path}-wal has to be played back\n")
    db.execute("PRAGMA wal_checkpoint(TRUNCATE)")
    if compare(path, run("immutable", path), expected(path, {})):
        sys.exit("write-ahead mode, the log empty: not what SQLite reads")
    db.close()

    for name, data, want in (("empty", b"", None), ("text", b"hello, this is no database" * 10, "is not an SQLite 3 database"),
                             ("short", b"SQLite", "is not an SQLite 3 database")):
        other = os.path.join(work, f"{name}.db")
        with open(other, "wb") as f:
            f.write(data)
        got = run("dump", other)
        if want is None and not got.startswith("table ") or want is not None and want not in got:
            sys.exit(f"{name}: {got[:200]}")
    if "NotFound" not in run("dump", os.path.join(work, "nothing.db")) and "error file error" not in run("dump", os.path.join(work, "nothing.db")):
        sys.exit("a file that does not exist")
    wide = os.path.join(work, "utf16.db")
    remove(wide)
    db = sqlite3.connect(wide)
    db.execute("PRAGMA encoding='UTF-16'")
    db.execute("CREATE TABLE t(a)")
    db.close()
    say("UTF-16", run("dump", wide), "error not supported: a database whose text is UTF-16\n")


def main():
    ironc, work = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
    seed = sys.argv[3] if len(sys.argv) > 3 else "1"
    count = int(sys.argv[4]) if len(sys.argv) > 4 else 60
    broken = int(sys.argv[5]) if len(sys.argv) > 5 else 2000
    os.makedirs(work, exist_ok=True)
    tools, exes = [], {}
    for mode in ("off", "on", "strict"):
        exes[mode] = os.path.join(work, f"dump_{mode}")
        subprocess.run([ironc, "build", f"--borrow-check={mode}", TOOL, "-o", exes[mode]], check=True, cwd=work,
                       stdout=subprocess.DEVNULL)
        tools.append((mode, Runner(exes[mode])))
    extra = os.environ.get("SQLITE_TOOL")    # a build with sanitizers
    if extra:
        tools = [("given", Runner(extra))]
    rows = written_by_sqlite(tools, work, seed, count)
    print(f"{count} databases, {rows} rows: the same as SQLite {sqlite3.sqlite_version}")
    refused, sound = damaged(tools[:1], work, seed, broken)
    print(f"{broken} damaged files: {refused} refused, the others read, none stopped the program; "
          f"{sound} that SQLite finds nothing wrong with, read as it reads them")
    shared(extra or exes["strict"], work)
    valgrind = "/usr/bin/valgrind"
    if os.path.exists(valgrind) and not extra and seed == "1":
        checked = [("valgrind", Runner(exes["off"], valgrind))]
        written_by_sqlite(checked, work, "valgrind", 4)
        damaged(checked, work, "valgrind", 100)
        print("valgrind: no errors, nothing left")
    print("sqlite read OK")


if __name__ == "__main__":
    main()
