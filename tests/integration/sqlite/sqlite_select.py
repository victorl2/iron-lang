#!/usr/bin/env python3
"""SELECT statements of `import sqlite` against SQLite itself (#3381).

    sqlite_select.py IRONC WORKDIR [SEED [STATEMENTS]]

The statements of QUERIES, and then STATEMENTS more made at random, are run
by SQLite (the library in Python) and by sqlite_query.iron over the same
databases. The names of the columns and the rows have to be the same: in
the same order where the statement says one, and as a set where it does
not. A statement SQLite refuses has to be refused. One this library says it
does not have is counted, and none of QUERIES may be one."""
import os
import random
import re
import sqlite3
import struct
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import sqlite_read as shared  # noqa: E402

TOOL = os.path.join(HERE, "sqlite_query.iron")

SCHEMA = """
CREATE TABLE t(id INTEGER PRIMARY KEY, a INT, b TEXT, c REAL, d, e TEXT COLLATE NOCASE, f NUMERIC);
CREATE TABLE u(k INT, name TEXT, x BLOB, a INT);
CREATE TABLE w(p TEXT, q INT, r, PRIMARY KEY(p, q)) WITHOUT ROWID;
CREATE TABLE empty(a, b);
CREATE TABLE late(a);
CREATE INDEX t_a ON t(a);
CREATE INDEX t_ab ON t(a, b DESC);
CREATE INDEX t_e ON t(e);
CREATE INDEX u_k ON u(k);
CREATE TABLE k(s TEXT PRIMARY KEY, n INT UNIQUE, r REAL, m, o TEXT COLLATE NOCASE, UNIQUE(m, n), UNIQUE(o COLLATE BINARY, r), UNIQUE(s));
CREATE INDEX k_rn ON k(r DESC, n);
CREATE INDEX k_mo ON k(m, o DESC, r);
CREATE INDEX k_part ON k(m) WHERE m > 3;
CREATE INDEX k_expr ON k(n + 1);
CREATE TABLE kw(a INT, b TEXT, c, d REAL, PRIMARY KEY(b DESC, a), UNIQUE(c, a)) WITHOUT ROWID;
CREATE VIEW v AS SELECT a, count(*) AS n, sum(c) total FROM t GROUP BY a;
CREATE VIEW v2(x, y) AS SELECT id, b FROM t WHERE id < 20;
CREATE VIEW v3 AS SELECT * FROM v2 JOIN u ON v2.x = u.k;
"""


def fill(db, rng):
    db.executescript(SCHEMA)
    texts = ["", "a", "A", "b", "B", "abc", "ABC", "abd", " a", "a ", "10", "9", "1.5", "0x10", "1e2", " 12 ", "12abc", "é", "É",
             "漢字", "zz", "a%b", "a_b", "x'y", "-3", "+4", ".5", "5.", "inf", "nan"]
    odd = [None, 0, 1, -1, 2, 1.0, 2.5, -0.0, 1e20, 9007199254740993, 2 ** 63 - 1, -2 ** 63, 1e-7, 123456789012345678,
           0.1, 1 / 3, 1e15, 1e14, 100.0, b"", b"abc", b"\x00\xff", "a\0b"]

    def any_value():
        return rng.choice([rng.choice(texts), rng.choice(odd), rng.randrange(-5, 30)])

    for i in range(300):
        db.execute("INSERT INTO t(a, b, c, d, e, f) VALUES(?, ?, ?, ?, ?, ?)",
                   (rng.choice([None, rng.randrange(12)]), rng.choice(texts + [None]),
                    rng.choice([None, rng.randrange(100) / 4, rng.random()]), any_value(), rng.choice(texts + [None]), any_value()))
    db.execute("DELETE FROM t WHERE id % 7 = 3")
    db.execute("INSERT INTO t(id, a, b) VALUES(-5, 3, 'low'), (5000000000, 4, 'high')")
    for i in range(40):
        db.execute("INSERT INTO u VALUES(?, ?, ?, ?)", (rng.randrange(25), rng.choice(texts), any_value(), rng.randrange(12)))
    for i in range(60):
        db.execute("INSERT OR IGNORE INTO w VALUES(?, ?, ?)", (rng.choice(texts), rng.randrange(6), any_value()))
    for i in range(120):
        db.execute("INSERT OR IGNORE INTO k VALUES(?, ?, ?, ?, ?)",
                   (rng.choice([None, f"s{rng.randrange(200)}", rng.choice(texts)]), rng.choice([None, rng.randrange(400), any_value()]),
                    rng.choice([None, rng.randrange(20) / 2]), rng.choice([None, rng.randrange(6), any_value()]), rng.choice(texts + [None])))
        db.execute("INSERT OR IGNORE INTO kw VALUES(?, ?, ?, ?)",
                   (rng.randrange(8), rng.choice(texts), any_value(), rng.choice([None, rng.randrange(20) / 2])))
    db.execute("INSERT INTO late VALUES(1), (2)")
    db.execute("ALTER TABLE late ADD COLUMN b TEXT DEFAULT 'later'")
    db.execute("ALTER TABLE late ADD COLUMN c INT DEFAULT 7")
    db.execute("INSERT INTO late VALUES(3, NULL, 8)")


QUERIES = r"""
SELECT t . * , u . a FROM t , u WHERE t . id = 5
SELECT s, rowid FROM k WHERE s = 's5' OR s > 's9' ORDER BY s
SELECT n, rowid FROM k WHERE n > 5 AND n <= 40 ORDER BY n
SELECT count(*), sum(n) FROM k WHERE m = 3 AND o < 'b'
SELECT count(*), sum(n), max(rowid) FROM k WHERE r > 2 AND r < 7.5
SELECT a, c FROM kw WHERE b = 'a' AND a >= 2 ORDER BY a
SELECT * FROM (VALUES (3, 'c'), (1, 'a') UNION ALL VALUES (2, 'b')) ORDER BY column2
VALUES (3, 'c'), (1, 'a'), (2, 'b')
SELECT 1
SELECT 1, 'a', 2.5, NULL, x'00ff', -3, 'it''s'
SELECT 1 AS one, 2 two, 3 "three", 4 'four'
SELECT 1+2*3, (1+2)*3, 7/2, -7/2, 7%3, -7%3, 7/2.0, 7%0, 7/0, 7.5%2, 1/0.0
SELECT 9223372036854775807+1, 9223372036854775807*2, -9223372036854775808, -9223372036854775808-1, 9223372036854775808
SELECT 3037000500*3037000500, 3037000499*3037000499, -9223372036854775808*-1, -9223372036854775808/-1, 4611686018427387904*-2
SELECT 0x10, 0xffffffffffffffff, 1e3, .5, 5., 1.5e-3, 1e400, -1e400
SELECT 1<2, 1<=1, 2>3, 1=1, 1==1, 1<>1, 1!=2, NULL=NULL, NULL IS NULL, 1 IS NULL, 1 IS NOT NULL, 1 ISNULL, 1 NOTNULL, 1 NOT NULL
SELECT 1 AND 0, 1 AND NULL, 0 AND NULL, 1 OR NULL, 0 OR NULL, NOT 1, NOT NULL, NOT 0, NOT 'a', NOT '1'
SELECT '1'=1, 1='1', '1'+1, '1a'+1, 'a'+1, '1.5'+1, '1e2'+0, ' 12 '+0, x'31'+1, '0x10'+0
SELECT 1 & 3, 5 | 2, ~5, 1<<3, -1>>1, 1<<64, -1>>70, 1<<-1, 8>>-1, 5.9 & 7, '6' | 1
SELECT 'a'||'b', 1||2, 1.5||'x', NULL||'a', x'41'||'b', 1.0||'', 1e20||'', 1e15||'', 123456789012345.0||'', 0.1||'', 1e-5||'', 1e-4||'', 100.0||'', -0.0||''
SELECT 1/3.0||'', 2/3.0||'', 1e100||'', 1.7976931348623157e308||'', 5e-324||'', 0.30000000000000004||'', 999999999999999.9||'', 9.99999999999999999||''
SELECT -(-5), - 'a', -'5', +5, +'a', - 1.5, -NULL, -0.0, - - 3
SELECT 'a' < 'b', 'a' < 'B', 'a' < 'B' COLLATE NOCASE, 'a ' = 'a', 'a ' = 'a' COLLATE RTRIM, 'A' = 'a' COLLATE NOCASE, 'A' COLLATE NOCASE = 'a'
SELECT 1 < 'a', 'a' < x'00', NULL < 1, 1 < 1.5, 9007199254740993 = 9007199254740992.0, 9007199254740993 > 9007199254740992.0
SELECT 5 BETWEEN 1 AND 10, 5 NOT BETWEEN 1 AND 10, NULL BETWEEN 1 AND 2, 5 BETWEEN NULL AND 3, 5 BETWEEN NULL AND 7, 5 BETWEEN 6 AND NULL
SELECT 1 IN (1,2), 3 IN (1,2), 3 IN (1,NULL), NULL IN (1), 1 IN (), 1 NOT IN (), NULL IN (), '1' IN (1), 1 IN ('1'), 1.0 IN (1)
SELECT 1 IS 1, 1 IS 2, NULL IS NULL, 1 IS NOT 2, 1 IS DISTINCT FROM 2, 1 IS NOT DISTINCT FROM 1, 5 IS TRUE, 0 IS FALSE, NULL IS TRUE, NULL IS NOT TRUE, 0.5 IS TRUE
SELECT CASE 1 WHEN 1 THEN 'a' ELSE 'b' END, CASE WHEN 0 THEN 1 END, CASE NULL WHEN NULL THEN 1 ELSE 2 END, CASE WHEN NULL THEN 1 WHEN 2 THEN 3 END
SELECT CAST('12abc' AS INTEGER), CAST('1.9' AS INTEGER), CAST(1.9 AS INT), CAST(-1.9 AS INT), CAST('a' AS REAL), CAST('1e3' AS INTEGER), CAST(1e30 AS INTEGER), CAST(NULL AS TEXT)
SELECT CAST(5 AS TEXT), CAST(5.0 AS TEXT), CAST('5' AS NUMERIC), CAST('5.0' AS NUMERIC), CAST('5.5' AS NUMERIC), CAST('1e3' AS NUMERIC), CAST(5.0 AS NUMERIC), CAST('abc' AS NUMERIC), CAST('99999999999999999999' AS INTEGER)
SELECT typeof(CAST('5' AS BLOB)), CAST(x'616263' AS TEXT), typeof(1), typeof(1.0), typeof('a'), typeof(x''), typeof(NULL), typeof('1'+1), typeof(1||1)
SELECT 'abc' LIKE 'ABC', 'abc' LIKE 'a%', 'abc' LIKE '%c', 'abc' LIKE '_b_', 'abc' LIKE 'ab', '' LIKE '%', '' LIKE '', 'a%c' LIKE 'a\%c' ESCAPE '\', 'abc' LIKE 'a\%c' ESCAPE '\', 'É' LIKE 'é', NULL LIKE 'a', 12 LIKE '1%'
SELECT 'aXbXc' LIKE '%x%x%', 'mississippi' LIKE '%iss%ppi', 'mississippi' LIKE '%iss%ppx', 'a' LIKE '%%%', 'ab' NOT LIKE 'a_', 'é漢' LIKE '__', 'é' LIKE '_'
SELECT 'abc' GLOB 'a*', 'abc' GLOB 'A*', 'abc' GLOB '?b?', 'abc' GLOB '[a-c]bc', 'abc' GLOB '[^a]bc', 'a]c' GLOB 'a[]]c', 'a-c' GLOB 'a[a-]c', 'abc' GLOB '[ab', 'é' GLOB '?', '*' GLOB '[*]'
SELECT abs(-5), abs(5.5), abs(-5.5), abs('a'), abs('-3'), abs(NULL), abs(x'31'), sign(-3), sign(0), sign(2.5), sign('a'), sign('5'), sign(NULL)
SELECT length('abc'), length('é漢'), length(x'00ff00'), length(123), length(1.5), length(NULL), length(''), octet_length('é'), octet_length(12), length('a' || char(0) || 'b')
SELECT upper('aéz'), lower('AÉZ'), hex('abc'), hex(x'00ff'), hex(12), hex(NULL), quote('a''b'), quote(1), quote(1.5), quote(NULL), quote(x'ab')
SELECT substr('hello',2), substr('hello',2,3), substr('hello',-3), substr('hello',-3,2), substr('hello',0), substr('hello',0,3), substr('hello',2,-1), substr('hello',-10,7), substr('hello',10), substr('é漢字x',2,2), hex(substr(x'0102030405',2,3)), substring('abc',2), substr('hello', 3, -2), substr('hello', -1, -2), substr(12345, 2, 2), substr('abc', NULL)
SELECT trim('  a b '), ltrim('  a '), rtrim(' a  '), trim('xxaxx','x'), trim('xyaxy','yx'), ltrim('éa','é'), rtrim('aéé','é'), trim('abc','')||'|', trim(NULL), trim('a',NULL)
SELECT replace('aaa','a','bb'), replace('abc','','x'), replace('abc','b',''), replace(NULL,'a','b'), replace('abc','b',NULL), replace('a1b1',1,2)
SELECT instr('hello','l'), instr('hello','z'), instr('é漢字','字'), instr(x'0102','a'), instr(x'0102',x'02'), instr('a',''), instr(NULL,'a'), instr(12345, 34)
SELECT round(2.5), round(-2.5), round(2.4), round(1.005,2), round(2.675,2), round(0.125,2), round(-0.125,2), round(1234.5678,2), round(5), round('2.5'), round(1e20), round(1.5,NULL), round(1.25,1), round(0.045,2), round(99.995,2), round(1.45, 1), round(0.0005,3), round(0.00049,3)
SELECT coalesce(NULL,NULL,3), coalesce(1,2), ifnull(NULL,'x'), ifnull(1,2), nullif(1,1), nullif(1,2), nullif('a','A'), nullif('a' COLLATE NOCASE,'A'), iif(1,2,3), iif(0,2,3), iif(NULL,2,3)
SELECT max(1,2,3), min(1,2,3), max(1,NULL), max('a',1), min('a',1), max(1,1.0), min(1.0,1), max('a','B'), max('a' COLLATE NOCASE,'B'), min(x'00','z')
SELECT unicode('a'), unicode('é'), unicode('漢'), unicode(''), unicode(NULL), char(65,66,8364,128512), char(), hex(zeroblob(3)), typeof(zeroblob(0)), likely(5), unlikely(NULL), likelihood(3, 0.5)
SELECT concat('a',NULL,1), concat_ws(',','a',NULL,2), concat_ws(NULL,1,2), concat(NULL), like('a%','abc'), like('a\%','a%','\'), glob('a*','abc')
SELECT 1 WHERE 1
SELECT 1 WHERE 0
SELECT 1 WHERE NULL
SELECT 1 LIMIT 0
SELECT 5 AS x WHERE x = 5
VALUES (1, 2), (3, 'a')
VALUES (1)
SELECT * FROM (VALUES (1, 2), (3, 4))
SELECT column1 + column2 FROM (VALUES (1, 2), (3, 4))
SELECT * FROM t ORDER BY id
SELECT * FROM t WHERE a = 3 ORDER BY id
SELECT t.* FROM t WHERE id > 20 AND id <= 40 ORDER BY id
SELECT rowid, _rowid_, oid, id FROM t WHERE rowid = 12
SELECT id FROM t WHERE id = '12'
SELECT id FROM t WHERE id = 12.0
SELECT id FROM t WHERE id = 12.5
SELECT id FROM t WHERE id = 'x'
SELECT id FROM t WHERE id = NULL
SELECT id FROM t WHERE id < 'x' AND id > 290 ORDER BY id
SELECT id FROM t WHERE id > 'x'
SELECT id FROM t WHERE id > 10.5 AND id < 14.5 ORDER BY id
SELECT id FROM t WHERE id >= 10.0 AND id <= 14.0 ORDER BY id
SELECT id FROM t WHERE id > -5.5 AND id < 2.5 ORDER BY id
SELECT id FROM t WHERE id >= -4.5 AND id <= 0.5 ORDER BY id
SELECT id FROM t WHERE id > 9223372036854775807
SELECT id FROM t WHERE id > 1e30
SELECT id FROM t WHERE id < 1e30 AND id > 298 ORDER BY id
SELECT id FROM t WHERE id < -9223372036854775808
SELECT id FROM t WHERE id BETWEEN 5 AND 9 ORDER BY id
SELECT id FROM t WHERE id BETWEEN '5' AND 9.5 ORDER BY id
SELECT id FROM t WHERE 5 < id AND 9 >= id ORDER BY id
SELECT id FROM t WHERE id = 5 AND id = 6
SELECT id FROM t WHERE id > 5 AND id > 280 AND id < 290 AND id < 284 ORDER BY id
SELECT id FROM t WHERE id IN (5, 7, 9, 'x', NULL, 7) ORDER BY id
SELECT id, b FROM t WHERE b = 'a' ORDER BY id
SELECT id, e FROM t WHERE e = 'a' ORDER BY id
SELECT id, e FROM t WHERE 'A' = e ORDER BY id
SELECT id, e FROM t WHERE e = 'a' COLLATE BINARY ORDER BY id
SELECT id, d FROM t WHERE d = 1 ORDER BY id
SELECT id, d FROM t WHERE d = '1' ORDER BY id
SELECT id, f FROM t WHERE f = '10' ORDER BY id
SELECT id, f, typeof(f) FROM t WHERE f > 5 ORDER BY id
SELECT id, b FROM t WHERE b > 5 ORDER BY id
SELECT id, b FROM t WHERE b < 5 ORDER BY id
SELECT id FROM t WHERE b = 9 ORDER BY id
SELECT id FROM t WHERE a = '3' ORDER BY id
SELECT id FROM t WHERE a = b ORDER BY id
SELECT id FROM t WHERE b = f ORDER BY id
SELECT id FROM t WHERE b = d ORDER BY id
SELECT id FROM t WHERE c = d ORDER BY id
SELECT id, d FROM t WHERE d ORDER BY id
SELECT id, d FROM t WHERE NOT d ORDER BY id
SELECT id, d FROM t WHERE d IS NULL ORDER BY id
SELECT id, d FROM t ORDER BY d, id
SELECT id, d FROM t ORDER BY d DESC, id DESC
SELECT id, e FROM t ORDER BY e, id
SELECT id, e FROM t ORDER BY e COLLATE BINARY, id
SELECT id, b FROM t ORDER BY b COLLATE NOCASE DESC, id
SELECT id, b FROM t ORDER BY b COLLATE RTRIM, id
SELECT id, a FROM t ORDER BY a NULLS LAST, id
SELECT id, a FROM t ORDER BY a DESC NULLS FIRST, id
SELECT id, a FROM t ORDER BY 2, 1
SELECT id, -a AS n FROM t ORDER BY n, id LIMIT 10
SELECT id, a FROM t ORDER BY a*2+1, id LIMIT 10 OFFSET 5
SELECT id FROM t ORDER BY id LIMIT 5, 3
SELECT id FROM t ORDER BY id LIMIT -1 OFFSET 250
SELECT id FROM t ORDER BY id LIMIT 3 OFFSET -1
SELECT id FROM t ORDER BY id LIMIT 2+1
SELECT id FROM t ORDER BY id LIMIT '4'
SELECT a AS b, b AS a FROM t WHERE id < 30 ORDER BY a, id
SELECT count(*), count(a), count(DISTINCT a), sum(a), avg(a), total(a), min(a), max(a) FROM t
SELECT count(*), sum(c), avg(c), min(c), max(c), total(c) FROM t
SELECT min(b), max(b), min(e), max(e), min(d), max(d) FROM t
SELECT sum(d) FROM t WHERE typeof(d) = 'integer' AND abs(d) < 1000
SELECT sum(f), typeof(sum(f)) FROM t WHERE f < 1000 AND f > -1000
SELECT count(*), sum(a), max(a), avg(a), total(a), group_concat(a) FROM empty
SELECT count(*) FROM t WHERE 0
SELECT a, count(*) FROM t GROUP BY a
SELECT a, count(*), sum(c) FROM t GROUP BY a ORDER BY 2 DESC, 1
SELECT a, count(*) AS n FROM t GROUP BY a HAVING n > 20 ORDER BY a
SELECT a, count(*) FROM t GROUP BY a HAVING a > 5
SELECT a % 3 AS m, count(*) FROM t GROUP BY m ORDER BY m
SELECT a % 3, count(*) FROM t GROUP BY 1 ORDER BY 1
SELECT e, count(*) FROM t GROUP BY e ORDER BY count(*) DESC, min(id)
SELECT count(*), upper(e) FROM t GROUP BY e ORDER BY 2, 1
SELECT b, a, count(*) FROM t GROUP BY b, a ORDER BY b, a
SELECT d, count(*) FROM t GROUP BY d ORDER BY count(*), min(id)
SELECT a, max(id), b FROM t GROUP BY a ORDER BY a
SELECT a, min(id), b, c FROM t GROUP BY a ORDER BY a
;; SELECT 1;
SELECT max(id), b FROM t
SELECT likelihood(3, 0.5), min(1, NULL, 2)
SELECT lower(b), count(*) FROM t GROUP BY 1 COLLATE NOCASE ORDER BY 1
SELECT t.a, u.k, t.id FROM t, u ORDER BY t.a, u.k DESC, t.id, u.rowid LIMIT 7 OFFSET 3
SELECT t.b, u.k, t.id FROM t, u ORDER BY t.c DESC, u.k, t.id, u.rowid LIMIT 40
SELECT m, sum(n) FROM (SELECT 1 AS m, 9223372036854775807 AS n UNION ALL SELECT 1, -5) GROUP BY m
SELECT b, b = (SELECT max(a) FROM t WHERE a = 5), b IN (SELECT min(a) FROM t WHERE a = 5), b = (SELECT a FROM t WHERE a = 5 LIMIT 1) FROM t WHERE b LIKE '5%'
SELECT max(id, e, 'a '), min(t.rowid, e, 'B'), max(k.o, e) FROM t, (SELECT 'b' AS o) AS k ORDER BY id
SELECT count(*) + 1, sum(a) * 2 FROM t
SELECT sum(a + 1), sum(a) + count(*) FROM t WHERE a > 3
SELECT a, sum(c) FILTER (WHERE id > 100), count(*) FILTER (WHERE b = 'a') FROM t GROUP BY a ORDER BY a
SELECT a, group_concat(id) FROM t WHERE id < 50 GROUP BY a ORDER BY a
SELECT group_concat(b, '-') FROM (SELECT b FROM t WHERE id < 30 ORDER BY id)
SELECT a, group_concat(DISTINCT e) FROM (SELECT * FROM t ORDER BY id) GROUP BY a ORDER BY a
SELECT 'x', count(*) FROM t HAVING count(*) > 1
SELECT count(*) FROM t GROUP BY a ORDER BY a LIMIT 3
SELECT sum(DISTINCT a), avg(DISTINCT a) FROM t
SELECT DISTINCT a FROM t ORDER BY a
SELECT DISTINCT e FROM t ORDER BY e COLLATE NOCASE
SELECT DISTINCT a, typeof(d) FROM t ORDER BY 1, 2
SELECT DISTINCT a FROM t ORDER BY a LIMIT 3 OFFSET 2
SELECT DISTINCT count(*) FROM t GROUP BY a ORDER BY 1
SELECT t.id, u.k, u.name FROM t, u WHERE t.id = u.k ORDER BY t.id, u.rowid
SELECT t.id, u.name FROM u JOIN t ON t.id = u.k ORDER BY t.id, u.rowid
SELECT t.id, u.name FROM t JOIN u ON t.a = u.a WHERE t.id < 20 ORDER BY t.id, u.rowid
SELECT t.id, u.name FROM t LEFT JOIN u ON t.id = u.k ORDER BY t.id, u.rowid
SELECT t.id, u.name FROM t LEFT JOIN u ON t.id = u.k WHERE u.k IS NULL ORDER BY t.id
SELECT t.id, u.name FROM t LEFT JOIN u ON t.id = u.k AND u.a > 5 ORDER BY t.id, u.rowid
SELECT u.k, t.id FROM u LEFT JOIN t ON t.id = u.k AND t.a > 3 ORDER BY u.rowid
SELECT u.k, t.id, w.q FROM u LEFT JOIN t ON t.id = u.k LEFT JOIN w ON w.q = t.a AND w.p = t.b ORDER BY u.rowid, w.q
SELECT u.k, e.a FROM u LEFT OUTER JOIN empty e ON 1 ORDER BY u.rowid
SELECT u.k, e.a FROM u LEFT JOIN empty e ON e.a = u.k WHERE e.a = 1
SELECT count(*) FROM u CROSS JOIN w
SELECT count(*) FROM u INNER JOIN w
SELECT count(*) FROM u a, u b WHERE a.k = b.k
SELECT * FROM t JOIN u USING (a) WHERE t.id < 10 ORDER BY t.id, u.rowid
SELECT a, count(*) FROM t JOIN u USING (a) GROUP BY a ORDER BY a
SELECT * FROM t NATURAL JOIN u WHERE t.id < 10 ORDER BY t.id, u.rowid
SELECT * FROM u NATURAL LEFT JOIN empty ORDER BY u.rowid
SELECT * FROM w ORDER BY p, q
SELECT p, q FROM w WHERE p = 'a'
SELECT count(*), sum(q) FROM w WHERE p > 'a' AND q < 3
SELECT * FROM late ORDER BY a
SELECT b, count(*), sum(c) FROM late GROUP BY b ORDER BY b
SELECT (SELECT max(id) FROM t), (SELECT id FROM empty), (SELECT 5)
SELECT id FROM t WHERE a = (SELECT max(a) FROM t) ORDER BY id
SELECT id FROM t WHERE id IN (SELECT k FROM u) ORDER BY id
SELECT id FROM t WHERE id NOT IN (SELECT k FROM u) ORDER BY id
SELECT id FROM t WHERE a NOT IN (SELECT a FROM t WHERE id < 50) ORDER BY id
SELECT id FROM t WHERE b IN (SELECT name FROM u) ORDER BY id
SELECT id FROM t WHERE e IN (SELECT name FROM u) ORDER BY id
SELECT id FROM t WHERE f IN (SELECT name FROM u) ORDER BY id
SELECT id FROM t WHERE d IN (SELECT x FROM u) ORDER BY id
SELECT id FROM t WHERE a IN (SELECT a FROM empty)
SELECT count(*) FROM t WHERE a NOT IN (SELECT a FROM empty)
SELECT 1 IN empty, 1 IN (SELECT 1 UNION SELECT 2)
SELECT EXISTS (SELECT 1 FROM t WHERE a = 3), EXISTS (SELECT 1 FROM empty), NOT EXISTS (SELECT 1 FROM empty)
SELECT id, (SELECT name FROM u WHERE u.k = t.id ORDER BY u.rowid LIMIT 1) FROM t WHERE id < 25 ORDER BY id
SELECT id, (SELECT count(*) FROM u WHERE u.a = t.a) FROM t WHERE id < 25 ORDER BY id
SELECT id FROM t WHERE EXISTS (SELECT 1 FROM u WHERE u.k = t.id AND u.a > 3) ORDER BY id
SELECT id FROM t WHERE a > (SELECT avg(a) FROM t t2 WHERE t2.b = t.b) ORDER BY id
SELECT id FROM t WHERE a IN (SELECT a FROM u WHERE u.k = t.id) ORDER BY id
SELECT u.k, (SELECT (SELECT max(id) FROM t WHERE t.a = u.a AND t.id > w.q) FROM w WHERE w.q = 2 LIMIT 1) FROM u ORDER BY u.rowid
SELECT * FROM (SELECT id, a FROM t WHERE a > 3) WHERE id < 40 ORDER BY id
SELECT x.a, y.n FROM (SELECT DISTINCT a FROM u) x JOIN (SELECT a, count(*) n FROM t GROUP BY a) y ON x.a = y.a ORDER BY 1
SELECT s.id FROM (SELECT * FROM t ORDER BY id DESC LIMIT 5) AS s
SELECT * FROM v ORDER BY a
SELECT v.a, u.name FROM v JOIN u ON u.a = v.a ORDER BY v.a, u.rowid
SELECT * FROM v2 ORDER BY x
SELECT * FROM v3 ORDER BY x, name, k, 4
SELECT 1 UNION SELECT 2 UNION SELECT 1 ORDER BY 1
SELECT 1 UNION ALL SELECT 2 UNION ALL SELECT 1
SELECT a FROM t UNION SELECT a FROM u ORDER BY a
SELECT a FROM t INTERSECT SELECT k FROM u ORDER BY 1
SELECT a FROM t EXCEPT SELECT k FROM u ORDER BY 1
SELECT id, b FROM t WHERE id < 5 UNION ALL SELECT k, name FROM u WHERE k < 5 ORDER BY id DESC, b LIMIT 5
SELECT 1 AS a UNION ALL SELECT 2 EXCEPT SELECT 1 UNION SELECT 9 ORDER BY a DESC
SELECT * FROM (SELECT 1 AS n UNION ALL SELECT 2 UNION ALL SELECT 2) ORDER BY n DESC
SELECT 1 UNION SELECT 1.0
SELECT count(*) FROM (SELECT b FROM t UNION SELECT name FROM u)
WITH x AS (SELECT a, count(*) n FROM t GROUP BY a) SELECT * FROM x WHERE n > 20 ORDER BY a
WITH x(p, q) AS (SELECT 1, 2), y AS (SELECT p + q AS s FROM x) SELECT s, x.p FROM y, x
WITH x AS (SELECT id FROM t WHERE id < 5) SELECT a.id, b.id FROM x a, x b ORDER BY 1, 2
WITH x AS (SELECT 1 AS n) SELECT (WITH x AS (SELECT 2 AS n) SELECT n FROM x), n FROM x
WITH x AS (SELECT 1 AS n UNION SELECT 2) SELECT sum(n) FROM x
WITH t AS (SELECT 7 AS seven) SELECT * FROM t
SELECT (WITH c AS (SELECT t.a AS z) SELECT z FROM c) FROM t WHERE id < 10 ORDER BY id
SELECT name, type FROM sqlite_master ORDER BY name
SELECT count(*) FROM sqlite_schema WHERE type = 'table'
SELECT main.t.id FROM main.t WHERE id = 12
SELECT T.ID, "B", [c], `a` FROM T WHERE "id" = 12
SELECT id /* a comment */ FROM t -- to the end
SELECT 1;
SELECT TRUE, FALSE, true + true, CAST('1' AS)
SELECT id FROM t WHERE (a, b) = (1, 2)
SELECT length(b), count(*) FROM t WHERE b IS NOT NULL GROUP BY length(b) ORDER BY 1
SELECT count(*) FROM t WHERE a > 3 AND (b < 'b' OR c > 10) AND NOT (d IS NULL)
SELECT a, b FROM t WHERE (a = 3 OR a = 4) AND e LIKE 'a%' ORDER BY id
SELECT id, CASE a WHEN 1 THEN 'one' WHEN 2 THEN 'two' ELSE a END FROM t WHERE id < 40 ORDER BY id
SELECT sum(9223372036854775807), sum(1.5) FROM t WHERE id = 5
SELECT min(a, 5), max(a, id) FROM t WHERE id < 20 ORDER BY id
SELECT max(a + 1) - min(a), max(b) || 'x' FROM t
SELECT id FROM t WHERE c IS a ORDER BY id
SELECT id FROM t WHERE c IS NOT a ORDER BY id
SELECT typeof(sum(a)), typeof(avg(a)), typeof(total(a)), typeof(count(a)), typeof(min(c)) FROM t
SELECT lower(b COLLATE NOCASE), count(*) FROM t GROUP BY b COLLATE NOCASE ORDER BY 1
SELECT lower(x) FROM (SELECT DISTINCT b COLLATE NOCASE AS x FROM t) ORDER BY 1
SELECT rowid FROM u WHERE rowid IN (SELECT 3 UNION SELECT 5) ORDER BY 1
SELECT sum(a) FROM (SELECT a FROM t UNION ALL SELECT a FROM u)
SELECT avg(x) FROM (SELECT 0.1 AS x UNION ALL SELECT 0.2 UNION ALL SELECT 0.3)
SELECT sum(x) FROM (SELECT 1e100 AS x UNION ALL SELECT 1.0 UNION ALL SELECT -1e100)
""".strip().split("\n")

# refused by SQLite, so refused here
WRONG = r"""
SELECT
SELECT 1 +
SELECT * FROM
SELECT nothing FROM t
SELECT x.id FROM t
SELECT id FROM nothing
SELECT a FROM t, u
SELECT 1 2 3
SELECT 'a
SELECT (1
SELECT likelihood(3, 2)
SELECT min(NULL, abs(-9223372036854775807 - 1))
SELECT b FROM t GROUP BY 3 COLLATE NOCASE
SELECT id FROM t WHERE
SELECT id FROM t ORDER BY 9
SELECT id FROM t GROUP BY 3
SELECT count(*) FROM t WHERE count(*) > 1
SELECT sum(count(*)) FROM t
SELECT *
SELECT abs(1, 2)
SELECT 1 UNION SELECT 1, 2
SELECT 1 IN (SELECT 1, 2)
SELECT 12abc
SELECT x'1'
SELECT x'zz'
SELECT id FROM t LIMIT 'a'
SELECT sum(9223372036854775807) FROM t
SELECT abs(-9223372036854775808)
SELECT id FROM t HAVING id > 1
SELECT 1; SELECT 2
SELECT a FROM t UNION SELECT a FROM u ORDER BY z
SELECT CASE END
SELECT t.* FROM u
SELECT 'a' LIKE 'b' ESCAPE 'ab'
SELECT id FROM t WHERE a BETWEEN 1
SELECT count(DISTINCT) FROM t
WITH x(a, b) AS (SELECT 1) SELECT * FROM x
""".strip().split("\n")


def encode(value):
    return shared.show(value)


def argument(value):
    if isinstance(value, float):
        return "F%d" % struct.unpack("<q", struct.pack("<d", value))
    return "T" + value.encode().hex() if isinstance(value, str) else shared.show(value)


# What SQLite takes and this library does not: "x" for a text where there is
# no column x, the words of a join in any number, DISTINCT in any function,
# LIMIT and ORDER BY of a VALUES. And what only its later versions take:
# rowid without a table where one of several tables has it, or take no more:
# the rowid of a subquery. In x IN () it does not look x up.
LAX = re.compile(r'"|NATURAL|(LEFT|INNER|CROSS|OUTER) +(LEFT|INNER|CROSS|OUTER)|\( DISTINCT|\browid|IN \( \)')


class Batch:
    def __init__(self, tools, work, path):
        self.tools, self.work, self.path = tools, work, path
        self.db = shared.connect(path)

    def reference(self, sql, args):
        """(names, rows) or None when SQLite refuses it."""
        try:
            cursor = self.db.execute(sql, args)
            if cursor.description is None:
                return None    # nothing but a ";"
            rows = [" ".join(["row"] + [encode(v) for v in r]) for r in cursor.fetchall()]
            names = " ".join(["columns"] + [d[0].encode().hex() for d in cursor.description])
            return names, rows
        except (sqlite3.Error, sqlite3.Warning):
            return None

    def run(self, statements):
        """[(sql, args)] -> for each tool, for each statement, its lines."""
        path = os.path.join(self.work, "statements")
        with open(path, "w") as f:
            for sql, args in statements:
                f.write(" ".join([sql.encode().hex()] + [argument(a) for a in args]) + "\n")
        out = []
        for _, tool in self.tools:
            answers, current = [], []
            for line in tool(self.path, path).split("\n"):
                if line == "end" or line.startswith("error "):
                    if line != "end":
                        current = [line]
                    answers.append(current)
                    current = []
                elif line:
                    current.append(line)
            if len(answers) != len(statements):
                sys.exit(f"{len(answers)} answers to {len(statements)} statements")
            out.append(answers)
        return out

    def check(self, statements, all_there, counted=False):
        missing = 0
        answers = self.run(statements)
        for (name, _), answer in zip(self.tools, answers):
            for (sql, args), got in zip(statements, answer):
                want = self.reference(sql, args)
                text = bytes.fromhex(got[0][6:]).decode(errors="replace") if got[0].startswith("error ") else None
                if text and text.startswith("not supported"):
                    missing += 1
                    if all_there and want is not None and "row of values" not in text:
                        fail(name, sql, args, text, want)
                    continue
                if text and "integer overflow" in text and not all_there and sql not in WRONG:
                    continue    # SQLite may never come to that expression
                if counted and text and LAX.search(sql):
                    continue
                if want is None or text:
                    if (want is None) != bool(text):
                        fail(name, sql, args, text or got, want)
                    continue
                names, rows = want
                mine = got[1:]
                if counted:
                    # (which row of a group a column is from is not said, nor
                    # which one a query gives that stands for a value)
                    if "= ( SELECT" in sql or "( SELECT" in sql and "LIMIT" not in sql or "HAVING" in sql:
                        continue
                    names, rows, mine = got[0], [f"{len(rows)} rows"], [f"{len(mine)} rows"]
                if not in_order(sql):
                    rows, mine = sorted(rows), sorted(mine)
                if rows != mine and names == got[0]:
                    rows, mine = rounded(rows), rounded(mine)
                    if not in_order(sql):
                        rows, mine = sorted(rows), sorted(mine)
                if names != got[0] or rows != mine:
                    fail(name, sql, args, got, [names] + rows)
        return missing


def rounded(rows):
    """Floats far from 1 to 15 digits: SQLite reads '1e210' as the float beside
    the nearest one."""
    def word(w):
        if w[:1] != "F":
            return w
        x = struct.unpack("<d", struct.pack("<Q", int(w[1:]) % 2 ** 64))[0]
        return f"F{x:.14e}" if x != 0 and not 1e-100 < abs(x) < 1e100 else w
    return [" ".join(word(w) for w in row.split(" ")) for row in rows]


def in_order(sql):
    """Whether the statement itself, and not a query in it, has ORDER BY."""
    depth = 0
    for i, c in enumerate(sql):
        depth += (c == "(") - (c == ")")
        if depth == 0 and sql[i:i + 8].upper() == "ORDER BY":
            return True
    return False


def readable(line):
    if not isinstance(line, str):
        return line
    out = []
    for w in line.split(" "):
        if w[:1] in "TB" and len(w) % 2 == 1:
            try:
                out.append(w[:1] + repr(bytes.fromhex(w[1:]).decode(errors="replace")))
                continue
            except ValueError:
                pass
        if w[:1] == "F" and w[1:].lstrip("-").isdigit():     # (rounded() writes the others)
            out.append("F" + repr(struct.unpack("<d", struct.pack("<Q", int(w[1:]) % 2 ** 64))[0]))
        else:
            out.append(w)
    return " ".join(out)


class Maker:
    """Statements at random over the tables of SCHEMA."""

    TABLES = {"t": ["id", "a", "b", "c", "d", "e", "f"], "u": ["k", "name", "x", "a"], "w": ["p", "q", "r"],
              "late": ["a", "b", "c"], "empty": ["a", "b"], "v2": ["x", "y"], "k": ["s", "n", "r", "m", "o"], "kw": ["a", "b", "c", "d"]}
    ROWID = {"t", "u", "late", "empty", "k"}
    # The columns that begin an index, and those that follow.
    KEYS = {"t": [["a", "b"], ["e"]], "u": [["k"]], "w": [["p", "q"]],
            "k": [["s"], ["n"], ["m", "n"], ["o", "r"], ["r", "n"], ["m", "o", "r"]], "kw": [["b", "a"], ["c", "a"]]}

    def __init__(self, rng):
        self.rng = rng

    def literal(self):
        return self.rng.choice(["0", "1", "2", "3", "5", "7", "-1", "10", "1.5", "2.0", "0.1", "1e20", "9223372036854775807", "NULL",
                                "''", "'a'", "'A'", "'abc'", "'b'", "'10'", "'1.5'", "'2abc'", "' 12 '", "'%a%'", "x'6162'", "x''", "'é'",
                                str(self.rng.randrange(300)), str(self.rng.randrange(12)), "?", "?"])

    def column(self, scope):
        if not scope:
            return self.literal()
        alias, table = self.rng.choice(scope)
        return f"{alias}.{self.rng.choice(self.TABLES[table])}"

    def value(self, scope, depth):
        r = self.rng
        if depth <= 0 or r.random() < 0.25:
            return self.column(scope) if r.random() < 0.65 else self.literal()
        v = lambda: self.value(scope, depth - 1)
        pick = r.randrange(16)
        if pick < 4:
            return f"({v()} {r.choice(['+', '-', '*', '/', '%', '||', '&', '|', '<<', '>>'])} {v()})"
        if pick < 5:
            return f"({r.choice(['-', '+', '~', 'NOT '])}{v()})"
        if pick < 9:
            name, count = r.choice([("abs", 1), ("length", 1), ("lower", 1), ("upper", 1), ("typeof", 1), ("hex", 1), ("ifnull", 2),
                                    ("nullif", 2), ("coalesce", 3), ("substr", 2), ("substr", 3), ("trim", 1), ("trim", 2), ("ltrim", 2),
                                    ("rtrim", 2), ("replace", 3), ("instr", 2), ("round", 1), ("round", 2), ("min", 2), ("max", 3),
                                    ("iif", 3), ("sign", 1), ("unicode", 1), ("octet_length", 1), ("concat", 2), ("likely", 1)])
            values = [v() for _ in range(count)]
            if name in ("substr", "round"):
                # (SQLite looks at 32 bits of these)
                values[1:] = [f"CAST({x} AS INTEGER) % 40" for x in values[1:]]
            return f"{name}({', '.join(values)})"
        if pick < 11:
            return f"CAST({v()} AS {r.choice(['INTEGER', 'TEXT', 'REAL', 'NUMERIC', 'BLOB'])})"
        if pick < 13:
            other = f" ELSE {v()}" if r.random() < 0.6 else ""
            if r.random() < 0.5:
                return f"CASE {v()} WHEN {v()} THEN {v()} WHEN {v()} THEN {v()}{other} END"
            return f"CASE WHEN {self.truth(scope, depth - 1)} THEN {v()}{other} END"
        if pick < 14:
            return f"{v()} COLLATE {r.choice(['NOCASE', 'RTRIM', 'BINARY'])}"
        if pick < 15 and depth > 1:
            return f"({self.inner(scope, 1)})"
        return self.truth(scope, depth - 1)

    def truth(self, scope, depth):
        r = self.rng
        v = lambda: self.value(scope, depth - 1)
        pick = r.randrange(14)
        if pick < 6 or depth <= 0:
            return f"({v()} {r.choice(['=', '<>', '<', '<=', '>', '>=', 'IS', 'IS NOT', '=='])} {v()})"
        if pick < 8:
            return f"({self.truth(scope, depth - 1)} {r.choice(['AND', 'OR'])} {self.truth(scope, depth - 1)})"
        if pick == 8:
            return f"({v()} {r.choice(['', 'NOT '])}BETWEEN {v()} AND {v()})"
        if pick == 9:
            return f"({v()} {r.choice(['', 'NOT '])}IN ({', '.join(v() for _ in range(r.randrange(1, 5)))}))"
        if pick == 10:
            return f"({v()} {r.choice(['IS NULL', 'IS NOT NULL', 'IS TRUE', 'IS NOT FALSE'])})"
        if pick == 11:
            # (a blob in LIKE is a text or matches nothing, as SQLite was built)
            return f"(CAST({v()} AS TEXT) {r.choice(['LIKE', 'NOT LIKE', 'GLOB'])} CAST({v()} AS TEXT))"
        if pick == 12:
            return f"({v()} {r.choice(['', 'NOT '])}IN ({self.inner(scope, 1)}))"
        return f"{r.choice(['', 'NOT '])}EXISTS ({self.inner(scope, 1)})"

    def inner(self, scope, width):
        """A query inside an expression, which may use the row outside."""
        r = self.rng
        table = r.choice(["u", "w", "late", "empty", "v2", "k", "kw"])
        alias = f"i{r.randrange(1000)}"
        mine = [(alias, table)]
        seen = mine + (scope if r.random() < 0.4 else [])
        where = f" WHERE {self.truth(seen, 1)}" if r.random() < 0.7 else ""
        if r.random() < 0.5:
            f = r.choice(["count", "max", "min", "sum", "total"])
            return f"SELECT {f}({self.column(mine)}) FROM {table} AS {alias}{where}"
        # a scalar takes the first row: said in full which that is
        return (f"SELECT {self.column(mine)} FROM {table} AS {alias}{where} "
                f"ORDER BY {', '.join(f'{alias}.{c}, typeof({alias}.{c})' for c in self.TABLES[table])} LIMIT {r.choice([1, 1, 3])}")

    def rowid_condition(self, alias, table):
        r = self.rng
        name = f"{alias}.{r.choice(['rowid', 'id']) if table == 't' else 'rowid'}"
        edge = lambda: r.choice([str(r.randrange(-6, 310)), str(r.randrange(40)), f"{r.randrange(300)}.5", f"'{r.randrange(300)}'", "NULL",
                                 "'x'", "x'00'", "9223372036854775807", "-1e30", "1e30", "?"])
        if r.random() < 0.2:
            return f"{name} BETWEEN {edge()} AND {edge()}"
        parts = []
        for _ in range(r.choice([1, 1, 2, 3])):
            op = r.choice(["=", "<", "<=", ">", ">="])
            parts.append(f"{name} {op} {edge()}" if r.random() < 0.8 else f"{edge()} {op} {name}")
        return " AND ".join(parts)

    def key_conditions(self, alias, table, before):
        """What an index can answer: = for its first columns, a range next."""
        r = self.rng
        v = lambda: self.column(before) if before and r.random() < 0.3 else r.choice([self.literal(), str(r.randrange(12)), "?"])
        out = []
        for name in r.choice(self.KEYS[table]):
            column = f"{alias}.{name}"
            if r.random() < 0.1:
                column += f" COLLATE {r.choice(['NOCASE', 'BINARY'])}"
            pick = r.randrange(10)
            if pick < 5:
                out.append(f"{column} = {v()}" if r.random() < 0.8 else f"{v()} = {column}")
                continue
            if pick < 6:
                out.append(f"{column} BETWEEN {v()} AND {v()}")
            elif pick < 9:
                out.append(f"{column} {r.choice(['<', '<=', '>', '>='])} {v()}")
                if r.random() < 0.4:
                    out.append(f"{v()} {r.choice(['<', '<=', '>', '>='])} {column}")
            if r.random() < 0.7:
                break
        return out

    def statement(self):
        r = self.rng
        kind = r.randrange(10)
        scope, source = [], ""
        for i in range(r.choice([1, 1, 1, 2, 2, 3])):
            table = r.choice(["t", "t", "u", "w", "late", "empty", "v2", "k", "kw"]) if i < 2 else r.choice(["late", "u"])
            alias = f"s{i}"
            scope.append((alias, table))
            if i == 0:
                source = f"{table} AS {alias}"
                continue
            how = r.randrange(6)
            if how == 0:
                source += f", {table} AS {alias}"
            else:
                on = (f"{self.column([scope[-1]])} = {self.column(scope[:-1])}" if r.random() < 0.7 else self.truth(scope, 1))
                if table in self.ROWID and r.random() < 0.3:
                    on = f"{alias}.rowid = {self.column(scope[:-1])}"
                source += f" {r.choice(['JOIN', 'LEFT JOIN', 'LEFT JOIN', 'INNER JOIN'])} {table} AS {alias} ON {on}"
        conditions = []
        if r.random() < 0.6:
            conditions.append(self.truth(scope, 2))
        for alias, table in scope:
            if table in self.ROWID and r.random() < 0.3:
                conditions.append(self.rowid_condition(alias, table))
        for i, (alias, table) in enumerate(scope):
            if table in self.KEYS and r.random() < 0.5:
                conditions += self.key_conditions(alias, table, scope[:i])
        if r.random() < 0.2:
            conditions.append(self.truth(scope, 1))
        r.shuffle(conditions)
        where = " WHERE " + " AND ".join(conditions) if conditions else ""
        if kind < 5:
            values = [self.value(scope, 2) for _ in range(r.randrange(1, 4))]
            sql = f"SELECT {', '.join(values)} FROM {source}{where}"
            if r.random() < 0.4:
                every = ", ".join(f"{a}.{c}, typeof({a}.{c})" for a, t in scope for c in self.TABLES[t])
                sql += f" ORDER BY {self.value(scope, 1)}{r.choice(['', ' DESC', ' NULLS LAST', ' DESC NULLS FIRST'])}, {every}"
                if r.random() < 0.5:
                    sql += f" LIMIT {r.randrange(12)}" + r.choice(["", f" OFFSET {r.randrange(5)}"])
            return sql
        if kind < 7:
            keys = [f"typeof({self.column(scope)})" if r.random() < 0.3 else r.choice(
                [f"length({self.column(scope)})", f"hex({self.column(scope)})", f"typeof({self.column(scope)})"]) for _ in range(r.randrange(0, 3))]
            totals = [self.total(scope) for _ in range(r.randrange(1, 4))]
            sql = f"SELECT {', '.join(keys + totals)} FROM {source}{where}"
            if keys:
                sql += f" GROUP BY {', '.join(str(i + 1) for i in range(len(keys)))}"
            if r.random() < 0.3:
                sql += f" HAVING {self.total(scope)} > {self.literal()}"
            return sql
        if kind < 8:
            return f"SELECT DISTINCT {r.choice(['hex', 'typeof', 'length'])}({self.value(scope, 1)}) FROM {source}{where}"
        width = r.randrange(1, 3)
        parts = []
        for _ in range(r.randrange(2, 4)):
            table = r.choice(["t", "u", "w", "late", "empty"])
            parts.append(f"SELECT {', '.join('hex(' + self.column([('z', table)]) + ')' for _ in range(width))} FROM {table} AS z"
                         + (f" WHERE {self.truth([('z', table)], 1)}" if r.random() < 0.5 else ""))
        sql = parts[0]
        for part in parts[1:]:
            sql += f" {r.choice(['UNION', 'UNION ALL', 'INTERSECT', 'EXCEPT'])} {part}"
        if r.random() < 0.3:
            return f"SELECT count(*), min(m) FROM ({sql.replace('SELECT hex(', 'SELECT hex(', 1)}) AS q, (SELECT 1 AS m)"
        return sql

    def total(self, scope):
        r = self.rng
        name = r.choice(["count", "count", "sum", "avg", "total", "min", "max"])
        if name == "count" and r.random() < 0.4:
            return "count(*)"
        x = self.value(scope, 1)
        # which of 1, 1.0 and 'a', 'A' is the least is not said
        if name in ("min", "max"):
            x = f"hex({x})"
        if name in ("sum", "avg", "total"):
            x = f"length({x})" if r.random() < 0.5 else f"CAST({x} AS INTEGER) % 1000"
        extra = f" FILTER (WHERE {self.truth(scope, 1)})" if r.random() < 0.2 else ""
        return f"{name}({'DISTINCT ' if r.random() < 0.2 and name != 'count' else ''}{x}){extra}"

    def argument(self):
        r = self.rng
        return r.choice([None, 0, 1, 5, -7, 2 ** 40, 1.5, -0.25, "a", "Abc", "12", "", b"ab", r.randrange(300), r.randrange(12)])


WORDS = re.compile(r"\s+|--[^\n]*|/\*.*?\*/|'(?:[^']|'')*'|\"[^\"]*\"|[A-Za-z_][A-Za-z_0-9]*|[0-9][0-9.a-zA-Z]*|<=|>=|<>|<<|>>|\|\||==|!=|.", re.S)


def mutant(rng):
    """One of QUERIES with a word or two gone, doubled, moved or another."""
    words = [w for w in WORDS.findall(rng.choice(QUERIES)) if not w.isspace()]
    for _ in range(rng.choice([1, 1, 2, 3])):
        at = rng.randrange(len(words))
        how = rng.randrange(6)
        if how == 0 and len(words) > 1:
            del words[at]
        elif how == 1:
            words.insert(at, words[at])
        elif how == 2:
            other = rng.randrange(len(words))
            words[at], words[other] = words[other], words[at]
        else:
            other = [w for w in WORDS.findall(rng.choice(QUERIES)) if not w.isspace()]
            words[at:at + (how == 3)] = [rng.choice(other)]
    return " ".join(words)


FAILURES = []


def fail(tool, sql, args, got, want):
    print(f"── {tool}: {sql}   {args or ''}")
    if isinstance(got, list) and isinstance(want, list):
        for g, w in zip(got + ["(nothing)"] * len(want), want + ["(nothing)"] * len(got)):
            if g != w:
                print(f"  got  {readable(g)[:400]}\n  want {readable(w)[:400]}")
                break
    else:
        shown = want if want is None else [readable(x)[:200] for x in ([want[0]] + want[1])[:4]]
        print(f"  got  {got if isinstance(got, str) else [readable(x)[:200] for x in got[:4]]}\n  want {shown}")
    FAILURES.append(sql)
    if len(FAILURES) >= int(os.environ.get("SQLITE_FAILURES", "10")):
        sys.exit("too many differences")


SAID = """\
2 1 2 0
rows without a bound @high: false
2 two 2.5 true null
the column name holds a text
7 2
3 - 0.5 false null
null
7 3
after the last: false
SELECT * FROM o
scan o
SELECT * FROM o WHERE rowid = 3
look up o by rowid
SELECT * FROM o WHERE rowid > 3
range of o by rowid
SELECT * FROM o WHERE sym = 'a' AND day > 3
look up o by the index o_sym (sym =, day from to)
SELECT day FROM o WHERE sym = 'a'
look up o by the index o_sym (sym =), which has all it needs
SELECT * FROM o WHERE day = 3
scan o
SELECT * FROM o WHERE sym = 'a' OR day = 3
scan o
SELECT * FROM o WHERE sym = 'a' COLLATE NOCASE
scan o
SELECT * FROM o WHERE code BETWEEN 'a' AND 'c'
look up o by the index sqlite_autoindex_o_1 (code from to)
SELECT * FROM o WHERE px = 1.5
scan o
SELECT * FROM p WHERE a = 1 AND b = 2
look up p by the primary key (a =, b =)
SELECT p.c, x.px FROM p JOIN o AS x ON x.code = p.c
scan p
look up o AS x by the index sqlite_autoindex_o_1 (code =)
4 columns
true 5 columns, the last more
there is no t
there is no t
true 5 columns
there is no column missing
there is no missing
not supported: window functions
not supported: the statement DELETE: only SELECT is there
in the statement, at byte 9: a ) is missing
in the statement, at byte 0: no statement
"""


def statement(exe, work):
    """The program of sqlite_statement.iron, and what another program can do
    to the database between its lines."""
    path = os.path.join(work, "statement.db")
    shared.remove(path)
    db = shared.connect(path)
    db.execute("PRAGMA busy_timeout=0")
    db.execute("CREATE TABLE t(id INTEGER PRIMARY KEY, name TEXT, price REAL, data)")
    db.execute("CREATE TABLE o(sym TEXT, day INT, px REAL, code TEXT UNIQUE)")
    db.execute("CREATE INDEX o_sym ON o(sym, day)")
    db.execute("CREATE INDEX o_px ON o(px) WHERE px > 1")
    db.execute("CREATE TABLE p(a INT, b INT, c TEXT, PRIMARY KEY(a, b)) WITHOUT ROWID")
    db.executemany("INSERT INTO t VALUES(?, ?, ?, ?)", [(1, "one", 1.5, 0), (2, "two", 2.5, None), (3, None, None, b"x")])
    child = subprocess.Popen([exe, path], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
    out = []
    for line in child.stdout:
        out.append(line)
        if not line.endswith("?\n"):
            continue
        out[-1] = ""
        try:
            if "a column is added" in line:
                db.execute("ALTER TABLE t ADD COLUMN more INT DEFAULT 5")
            elif "the table goes" in line:
                db.execute("ALTER TABLE t RENAME TO other")
            elif "the table is back" in line:
                db.execute("ALTER TABLE other RENAME TO t")
            else:
                db.execute("INSERT INTO t(name) VALUES('more')")
            went = True
        except sqlite3.OperationalError as e:
            assert "locked" in str(e), e
            went = False
        if went == ("waits" in line):
            sys.exit(f"sqlite_statement: {line.strip()} and it was the other way")
        child.stdin.write("\n")
        child.stdin.flush()
    if child.wait() != 0:
        sys.exit("sqlite_statement: it did not end well")
    db.close()
    return "".join(out)


NUMBER_REPLACED = "SELECT typeof(replace(5, '', 'x')), typeof(1.5), typeof(replace(1.5, '', ''))"


def main():
    if sqlite3.sqlite_version_info < (3, 44):
        # (concat, and how a float is written and summed, are of 3.43 and 3.44)
        print(f"sqlite select OK: not compared, SQLite {sqlite3.sqlite_version} answers otherwise")
        return
    if sqlite3.connect(":memory:").execute("SELECT 1e15 || ''").fetchone()[0] != "1.0e+15":
        # (3.53 writes a float with 17 digits and not 15, 3.55 reads 'inf' as
        # a number too; the library answers as 3.44 to 3.51 do)
        print(f"sqlite select OK: not compared, SQLite {sqlite3.sqlite_version} answers otherwise")
        return
    ironc, work = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
    seed = sys.argv[3] if len(sys.argv) > 3 else "1"
    count = int(sys.argv[4]) if len(sys.argv) > 4 else 2000
    os.makedirs(work, exist_ok=True)
    tools = []
    given = os.environ.get("SQLITE_TOOL")
    if given:
        tools = [("given", shared.Runner(given))]
    else:
        for mode in ("off", "on", "strict"):
            exe = os.path.join(work, f"query_{mode}")
            subprocess.run([ironc, "build", f"--borrow-check={mode}", TOOL, "-o", exe], check=True, cwd=work, stdout=subprocess.DEVNULL)
            tools.append((mode, shared.Runner(exe)))
            exe = os.path.join(work, f"statement_{mode}")
            subprocess.run([ironc, "build", f"--borrow-check={mode}", os.path.join(HERE, "sqlite_statement.iron"), "-o", exe],
                           check=True, cwd=work, stdout=subprocess.DEVNULL)
            said = statement(exe, work)
            if said != SAID:
                sys.exit(f"sqlite_statement ({mode}) printed\n{said}\nand not\n{SAID}")
    rng = random.Random(f"select/{seed}")
    path = os.path.join(work, "select.db")
    shared.remove(path)
    db = shared.connect(path)
    db.execute("PRAGMA synchronous=OFF")
    db.execute("PRAGMA page_size=1024")
    fill(db, rng)
    db.close()
    batch = Batch(tools, work, path)
    batch.check([(q, []) for q in QUERIES], True)
    batch.check([(q, []) for q in WRONG], False)
    # The answer of SQLite 3.46 and later, whatever version Python has.
    for (name, _), answer in zip(batch.tools, batch.run([(NUMBER_REPLACED, [])])):
        if answer[0][1:] != ["row T" + b"text".hex() + " T" + b"real".hex() + " T" + b"text".hex()]:
            fail(name, NUMBER_REPLACED, [], str(answer[0]), None)
    print(f"{len(QUERIES)} statements as SQLite {sqlite3.sqlite_version} answers them, {len(WRONG)} refused as it does")
    maker = Maker(rng)
    missing = done = 0
    while done < count:
        statements = []
        while len(statements) < 200:
            sql = maker.statement()
            if "replace(" in sql and sqlite3.sqlite_version_info < (3, 46):
                continue    # it gives a number back as a number when there is nothing to look for
            statements.append((sql, [maker.argument() for _ in range(sql.count("?"))]))
        missing += batch.check(statements, False)
        done += len(statements)
    print(f"{done} statements made at random, {missing // len(tools)} of them not supported")
    missing = done = 0
    while done < count:
        batch.check([(mutant(rng), []) for _ in range(200)], False, True)
        done += 200
    print(f"{done} statements with words changed: refused where SQLite refuses them")
    refused, _ = shared.damaged(tools[-1:], work, f"select/{seed}", max(count // 4, 200), "--damaged")
    print(f"statements over {max(count // 4, 200)} damaged files: {refused} refused, none stopped the program")
    if FAILURES:
        sys.exit(f"{len(FAILURES)} differences")
    print("sqlite select OK")


if __name__ == "__main__":
    main()
