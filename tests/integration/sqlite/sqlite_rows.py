"""Rows read into objects (#3381).

    sqlite_rows.py IRONC WORKDIR

sqlite_rows.iron reads a database made here, in the three modes of the
borrow checker; at each line that ends in "?" the database is changed. A
type that cannot be read from a row has to be refused when it is compiled.
"""
import os
import sqlite3
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))

ROWS = [(1, "ABC", 10.5, None, 1), (2, "XYZ", 3, "late", 0), (3, "ABC", 11, "x", 0), (4, "XYZ", 4.25, None, 1), (200, "ABC", 1.0, None, 1)]

SAID = """\
2 2
1 ABC 10.5 - true -1
3 ABC 11 x false -1
2 XYZ 3 late false -1
4 XYZ 4.25 - true -1
first 2
none true
ABC 3 false
XYZ 2 false
the column symbol holds a text
there is no column nothing in the result
the column px holds NULL
the column open holds 2, which is no truth
0 rows
there is no trade
5 trades
the table is made again, its columns in another order?
1 ABC 10.5
the column symbol holds a text
a row goes?
4 trades
"""

BAD = """import sqlite
object Bad impl DbRow {
    FIELD
}
func main(args: [String]) {
    val db = Database.open(args[0]).expect("a database")
    var s = db.prepare("SELECT 1 AS x").expect("a statement")
    println("{s.all[Bad]([]).expect("rows").len()}")
}
"""


def make(path):
    if os.path.exists(path):
        os.remove(path)
    db = sqlite3.connect(path, isolation_level=None)
    db.execute("PRAGMA busy_timeout=0")
    db.execute("CREATE TABLE trades(ID INTEGER PRIMARY KEY, symbol TEXT, px REAL, note TEXT, open INT)")
    db.executemany("INSERT INTO trades VALUES(?, ?, ?, ?, ?)", ROWS)
    return db


def run(exe, path):
    db = make(path)
    child = subprocess.Popen([exe, path], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
    out = []
    for line in child.stdout:
        out.append(line)
        if not line.endswith("?\n"):
            continue
        if "made again" in line:
            db.executescript("BEGIN; DROP TABLE trades; CREATE TABLE trades(px REAL, open INT, note TEXT, symbol TEXT, id INTEGER PRIMARY KEY);")
            db.executemany("INSERT INTO trades(id, symbol, px, note, open) VALUES(?, ?, ?, ?, ?)", ROWS)
            db.execute("COMMIT")
        else:
            db.execute("DELETE FROM trades WHERE id = 200")
        child.stdin.write("\n")
        child.stdin.flush()
    db.close()
    if child.wait() != 0:
        sys.exit(f"sqlite_rows: it did not end well\n{''.join(out)}")
    return "".join(out)


def main():
    ironc, work = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
    os.makedirs(work, exist_ok=True)
    path = os.path.join(work, "rows.db")
    for mode in ("off", "on", "strict"):
        exe = os.path.join(work, f"rows_{mode}")
        subprocess.run([ironc, "build", f"--borrow-check={mode}", os.path.join(HERE, "sqlite_rows.iron"), "-o", exe],
                       check=True, cwd=work, stdout=subprocess.DEVNULL)
        said = run(exe, path)
        if said != SAID:
            sys.exit(f"sqlite_rows ({mode}) printed\n{said}\nand not\n{SAID}")
    for field, why in (("val x: [Int]", "this field cannot be read from a column"),
                       ("//db:\n    val x: Int", "//db: needs the name of the column")):
        source = os.path.join(work, "bad.iron")
        with open(source, "w") as f:
            f.write(BAD.replace("FIELD", field))
        done = subprocess.run([ironc, "build", source, "-o", os.path.join(work, "bad")], cwd=work, capture_output=True, text=True)
        if done.returncode == 0 or why not in done.stdout + done.stderr:
            sys.exit(f"sqlite_rows: {field!r} was not refused with {why!r}\n{done.stdout}{done.stderr}")
    print("sqlite rows OK")


if __name__ == "__main__":
    main()
