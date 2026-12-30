#!/usr/bin/env python3
"""The databases of the suite's cells, made by SQLite from its formulas."""
import os, sqlite3, sys
d = sys.argv[1]
os.makedirs(d, exist_ok=True)
kind = lambda i, m=100: (i - 1) % m
score = lambda i: (i * 48271) % 100003 - 50000
val = lambda i: (i * 1103515245 + 12345) & 0x7FFFFFFF
def make(name, fill):
    p = os.path.join(d, name)
    if os.path.exists(p): os.remove(p)
    db = sqlite3.connect(p)
    db.execute("PRAGMA page_size=4096")
    fill(db)
    db.commit(); db.close()
def items(n, table="items", m=100):
    def f(db):
        db.execute(f"CREATE TABLE {table}(id INTEGER PRIMARY KEY, kind INT, score INT, val INT)")
        db.executemany(f"INSERT INTO {table} VALUES(?,?,?,?)", ((i, kind(i, m), score(i), val(i)) for i in range(1, n + 1)))
    return f
def full(db):
    items(100000)(db)
    db.execute("CREATE TABLE keys(k INTEGER PRIMARY KEY)")
    db.executemany("INSERT INTO keys VALUES(?)", ((i,) for i in range(0, 90, 3)))
    db.execute("CREATE TABLE a(id INTEGER PRIMARY KEY, kind INT, val INT)")
    db.executemany("INSERT INTO a VALUES(?,?,?)", ((i, (i - 1) % 1000, val(i)) for i in range(1, 10001)))
    db.execute("CREATE TABLE b(k INTEGER PRIMARY KEY, v INT)")
    db.executemany("INSERT INTO b VALUES(?,?)", ((i, i) for i in range(1000)))
def indexed(db):
    items(100000, "items_idx", 1000)(db)
    db.execute("CREATE INDEX idx_kind ON items_idx(kind)")
make("fix_10k.db", items(10000)); make("fix_100k_del.db", full); make("fix_100k_idx.db", indexed)
