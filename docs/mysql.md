<!-- doctest-imports: mysql -->
<!-- doctest-build-only: examples require a running MySQL or MariaDB server -->
# MySQL

`import mysql` is a client for MySQL 5.7 and 8.x and MariaDB 10.x and 11.x.
It speaks the MySQL client/server protocol itself, so programs need no
client library: the module brings TLS, the authentication plugins, the text
and binary protocols, prepared statements and a thread-safe connection
pool, and links the same OpenSSL as `http`.

Every Iron example in this guide is compiled in CI. The
module's declarations are in
[src/stdlib/mysql.iron](../src/stdlib/mysql.iron).

## Connecting

<!-- unreleased -->
```iron
import mysql

func run() -> Result[Void, MysqlError] {
    var conn = try Mysql.connect_url("mysql://app:secret@127.0.0.1:3306/shop")
    try conn.ping()
    println("connected to {conn.server_version()}")
    return Result.Ok()
}

func main() {
    match run() {
        Result.Ok(_) -> {}
        Result.Err(e) -> {
            match e {
                MysqlError.Server(code, sqlstate, message) -> println("the server refused: {code} ({sqlstate}) {message}")
                MysqlError.Network(_, _, message, _) -> println("no connection: {message}")
                else -> println("connect failed: {e}")
            }
        }
    }
}
```

`Mysql.connect_url` returns a `Result[MysqlConn, MysqlError]`: a connection
exists only when the server accepted one, and a failure is a `MysqlError`
that says why (see [Errors](#errors)). `try` takes the connection out of
the `Ok` and returns the `Err` to the caller, so the work is done in a
function that returns a `Result` whose error is a `MysqlError`, and `main`
decides what to do about a failure.

A `MysqlConn` has one owner, and so have a statement and a result. Where
the function's own error type is not `MysqlError`, or it returns no
`Result` at all (`main`, a task body, a callback), the connection is
taken out of the call's `Result` by a `match` that gives it as a value,
or by `expect`, both of which move it:

```text
val conn = match Mysql.connect_url(url) {
    Result.Ok(c) -> c
    Result.Err(e) -> return Result.Err(AppError.Database(e))
}
val other = Mysql.connect_url(url).expect("the test database is up")
```

A `Result` kept in a binding goes on owning its connection: `expect` on
the binding is `E0286`, and the `Ok` arm of a `match` on it only lends
the connection for reading (`server_version()`, `is_open()`), which is not
enough to run a query. Take the value out of the call itself.
<!-- /unreleased -->
<!-- released:
```text
import mysql

func main() {
    var conn = Mysql.connect_url("mysql://app:secret@127.0.0.1:3306/shop")
    if conn.error.failed() {
        println("connect failed: {conn.error.code} {conn.error.message}")
        return
    }
    println("connected to {conn.server_version()}")
}
```
-->

A connection is a `MysqlConn`. It owns a socket, so it is `nocopy` and is
closed (with `COM_QUIT`) when its binding goes out of scope; `close()` closes
it earlier. Bind it with `var`: the methods that talk to the server change
the connection's state. A function that uses a caller's connection takes
`var conn: MysqlConn`, and the call passes the binding as is.

`Mysql.connect(config)` takes a `MysqlConfig`. Construct one with the host,
port, user, password and database, then adjust the rest:

<!-- unreleased -->
```iron
func run() -> Result[Void, MysqlError] {
    var cfg = MysqlConfig("db.internal", 3306, "app", "secret", "shop")
    cfg.tls = MysqlTls.VerifyIdentity
    cfg.ca_file = "/etc/ssl/db-ca.pem"
    cfg.connect_timeout = 3000
    cfg.timeout = 5000
    var conn = try Mysql.connect(cfg)
    try conn.ping()
    println("TLS: {conn.is_tls()}, auth: {conn.auth_plugin()}")
    return Result.Ok()
}

func main() {
    match run() {
        Result.Ok(_) -> {}
        Result.Err(e) -> println("database: {e}")
    }
}
```
<!-- /unreleased -->
<!-- released:
```text
func main() {
    var cfg = MysqlConfig("db.internal", 3306, "app", "secret", "shop")
    cfg.tls = MysqlTls.VerifyIdentity
    cfg.ca_file = "/etc/ssl/db-ca.pem"
    cfg.connect_timeout = 3000
    cfg.timeout = 5000
    var conn = Mysql.connect(cfg)
    if conn.ok() {
        println("TLS: {conn.is_tls()}, auth: {conn.auth_plugin()}")
    }
}
```
-->

| Field | Default | Meaning |
|---|---|---|
| `tls` | `Preferred` | `Disabled`, `Preferred` (TLS when offered, unverified), `Required` (unverified), `VerifyCa` (chain), `VerifyIdentity` (chain and host name) |
| `ca_file` | `""` | PEM trust roots for verification; `""` uses the system's |
| `server_public_key` | `""` | PEM file with the server's RSA key, for the password exchange without TLS |
| `allow_public_key_retrieval` | `false` | fetch that key from the server when none is configured |
| `allow_cleartext_password` | `false` | allow `mysql_clear_password` without TLS |
| `collation` | `""` | connection collation; `""` is utf8mb4 with the server's default |
| `connect_timeout` | `10000` | milliseconds for TCP, TLS and authentication |
| `timeout` | `0` | milliseconds for each command's round trip; `0` is no limit |
| `multi_statements` | `false` | let a query string hold several statements |
| `max_allowed_packet` | 1 GB | the largest packet accepted from the server |
| `init_command` | `""` | SQL run on each new connection (and after a pool reset), such as `SET time_zone = '+00:00'`; a failure fails the connection |

<!-- unreleased -->`Mysql.parse_url(url)` returns `Result[MysqlConfig, MysqlError]` (a URL that does not parse is `MysqlError.BadUrl(message)`, and the message names the part) and<!-- /unreleased --><!-- released: `Mysql.parse_url(url)` returns `(MysqlConfig, MysqlError)` and -->
`Mysql.connect_url(url)` connects with it. The URL is
`mysql://user:password@host:port/database?option=value&...` (`mariadb://`
also works); user, password, database and values are percent-decoded, and
an IPv6 host goes in brackets. The options are the fields above:
`tls` (or `ssl-mode`) with `disabled`, `preferred`, `required`,
`verify_ca` or `verify_identity`; `ca`, `server_public_key`,
`allow_public_key_retrieval`, `allow_cleartext_password`, `collation`,
`connect_timeout`, `timeout`, `multi_statements`, `max_allowed_packet` and
`init_command`.

### Authentication

The client supports `caching_sha2_password` (the MySQL 8 default, both the
fast path and full authentication), `mysql_native_password`,
`sha256_password` and `mysql_clear_password`, and follows the server's auth
switch requests. Full authentication with `caching_sha2_password` or
`sha256_password` sends the password inside TLS, or, on a connection
without TLS, encrypted with the server's RSA public key (from
`server_public_key`, or fetched when `allow_public_key_retrieval` is set).
Without either, the client refuses to send the password and reports
<!-- unreleased -->`MysqlError.InsecureAuth`<!-- /unreleased --><!-- released: `IRON_ERR_MYSQL_INSECURE_AUTH` (7013) --> rather than exposing it.
<!-- unreleased -->
A wrong password is the server's answer, `MysqlError.Server` with 1045.
`MysqlError.Auth` is an exchange that could not be carried out: a plugin
the client does not support, or a password that could not be encrypted
with the server's key.
<!-- /unreleased -->

## Queries

`exec(sql, params)` runs SQL with `?` placeholders as a prepared statement
over the binary protocol. It is the safe way to include values from outside
the program, and the fast one: each connection prepares a statement once
and keeps it in a cache keyed by the SQL text (256 per connection, least
recently used first out), so a repeated query costs one round trip.
`query(sql)` runs SQL with the text protocol, and `run(sql)` runs SQL that
<!-- unreleased -->whose rows, if any, are not wanted. `exec` and `query` return a
`Result[MysqlResult, MysqlError]` and `run` a `Result[Void, MysqlError]`:
a `MysqlResult` that exists is the result of a statement that ran.<!-- /unreleased --><!-- released: returns no rows and reports only the error. -->

<!-- unreleased -->
```iron
func run() -> Result[Void, MysqlError] {
    var conn = try Mysql.connect_url("mysql://app:secret@127.0.0.1:3306/shop")
    try conn.run("CREATE TABLE IF NOT EXISTS users (id BIGINT PRIMARY KEY AUTO_INCREMENT, name VARCHAR(100) NOT NULL, email VARCHAR(200), born DATE)")
    val ins = try conn.exec("INSERT INTO users (name, email, born) VALUES (?, ?, ?)",
        [MysqlValue.Text("Ada"), MysqlValue.Null, MysqlValue.Date(Mysql.date(1815, 12, 10))])
    println("inserted id {ins.last_insert_id()}, {ins.affected_rows()} row")
    val res = try conn.exec("SELECT id, name, email, born FROM users WHERE name = ?", [MysqlValue.Text("Ada")])
    var row = 0
    while row < res.row_count() {
        println("{res.int_or(row, 0, 0)} {res.text_or(row, 1, "")} email={res.text_or(row, 2, "none")} born={res.text_or(row, 3, "")}")
        row += 1
    }
    return Result.Ok()
}

func main() {
    match run() {
        Result.Ok(_) -> {}
        Result.Err(e) -> println("database: {e}")
    }
}
```

A `Result` written as a statement of its own is a warning (`W0620`),
because its failure would vanish there: `conn.run(sql)` alone does not
say whether the table exists afterwards. `try conn.run(sql)` passes the
failure on, and `val _ = conn.rollback()` discards one on purpose.
<!-- /unreleased -->
<!-- released:
```text
func main() {
    var conn = Mysql.connect_url("mysql://app:secret@127.0.0.1:3306/shop")
    if conn.error.failed() {
        return
    }
    conn.run("CREATE TABLE IF NOT EXISTS users (id BIGINT PRIMARY KEY AUTO_INCREMENT, name VARCHAR(100) NOT NULL, email VARCHAR(200), born DATE)")
    val ins = conn.exec("INSERT INTO users (name, email, born) VALUES (?, ?, ?)",
        [MysqlValue.Text("Ada"), MysqlValue.Null, MysqlValue.Date(Mysql.date(1815, 12, 10))])
    if ins.ok() {
        println("inserted id {ins.last_insert_id()}, {ins.affected_rows()} row")
    }
    val res = conn.exec("SELECT id, name, email, born FROM users WHERE name = ?", [MysqlValue.Text("Ada")])
    if res.failed() {
        println("query failed: {res.error.message}")
        return
    }
    var row = 0
    while row < res.row_count() {
        val email = res.text(row, res.col("email"))
        println("{res.int(row, 0)} {res.text(row, 1)} email={email} born={res.text(row, 3)}")
        row += 1
    }
}
```
-->

### Parameters

A parameter is a `MysqlValue`:

| Variant | Sent as |
|---|---|
| `Null` | NULL |
| `Int(Int)`, `UInt(UInt)` | BIGINT, BIGINT UNSIGNED |
| `Float(Float)` | DOUBLE |
| `Decimal(String)` | DECIMAL, exactly as written (`"12.50"`) |
| `Text(String)`, `Bytes(String)` | character string, binary string |
| `Bool(Bool)` | TINYINT 0 or 1 |
| `Date(MysqlDateTime)`, `DateTime(MysqlDateTime)` | DATE, DATETIME (with microseconds) |
| `Time(MysqlTime)` | TIME (negative and over 24 hours allowed) |

`Mysql.date(y, m, d)` and `Mysql.datetime(y, m, d, h, mi, s)` build the date
values. Passing more or fewer parameters than the statement has
placeholders is <!-- unreleased -->`MysqlError.ParamCount(placeholders, given)`, and a date or time
that is out of range is `MysqlError.InvalidArgument` with a message that
names the parameter; the statement is not run, and the connection stays
usable.<!-- /unreleased --><!-- released: `IRON_ERR_MYSQL_PARAM_COUNT` (7011). -->

### Reading results

<!-- unreleased -->
Every result is read from the server before `exec` or `query` returns: the
connection is free for the next command at once, and a `MysqlResult` holds
its rows in one buffer until its binding goes out of scope. `row_count()`
and `column_count()` give its shape. `col(name)` finds a column by name or
label (case-insensitive) and returns an `Int?`, `null` when the result has
no such column. The readers take a row and a column index:

| Reader | Returns |
|---|---|
| `int`, `uint`, `float`, `bool` | `Result[Int?, MysqlReadError]` and the same for `UInt`, `Float` and `Bool`: the value, or `null` for SQL NULL |
| `text`, `bytes` | `Result[String?, MysqlReadError]`: any value as text (dates as `YYYY-MM-DD HH:MM:SS`), or the raw bytes; `null` for SQL NULL |
| `datetime`, `time` | `Result[MysqlDateTime?, MysqlReadError]`, `Result[MysqlTime?, MysqlReadError]` |
| `int_or`, `uint_or`, `float_or`, `text_or`, `bool_or` | the value, or the fallback given as the third argument |
| `value` | `Result[MysqlValue, MysqlReadError]`: a `MysqlValue` chosen from the column type, `MysqlValue.Null` only for SQL NULL |
| `is_null` | `Bool` |

A read fails when the value does not convert to the type asked for: text
that is not a number, `1.5` or a BIGINT UNSIGNED over the `Int` range read
as `Int`, a negative number read as `UInt`, text that is not a date read
as a date. The error is `MysqlReadError.Conversion(column_type, wanted)`
with the SQL type name of the column (`"VARCHAR"`, `"BIGINT UNSIGNED"`)
and the type asked for (`"Int"`). SQL NULL is never a failure: a reader
gives `null` for it. A column that may not be NULL is read with the same
reader and the `null` tested, or with an `_or` reader when a default will
do: it gives the fallback for SQL NULL and for a value that does not
convert (`res.int_or(0, 1, 0)`). The text and binary
protocols read the same way: `text` of a DOUBLE or a DATETIME gives the
same string whichever produced it.

A row or column index that the result does not have is a mistake of the
program, like an index past the end of a list, and stops it: every reader
(the `_or` ones too), `is_null` and `column(i)` panic with
`iron: MysqlResult: no cell at row 3, column 0 (the result has 2 rows of 4 columns)`.
Loop over `row_count()`, and test what `col(name)` returned for `null`
before using it as an index.

```iron
object User {
    val id: Int
    val name: String
    val email: String?
}

-- A user, or null for a row whose id or name is NULL.
func user_at(res: MysqlResult, row: Int) -> Result[User?, MysqlReadError] {
    val id = try res.int(row, 0)
    val name = try res.text(row, 1)
    val email = try res.text(row, 2)
    if id == null or name == null {
        return Result.Ok(null)
    }
    return Result.Ok(User(id, name, email))
}

func show(var conn: MysqlConn) -> Result[Void, MysqlError] {
    val res = try conn.query("SELECT id, name, email FROM users ORDER BY id")
    var row = 0
    while row < res.row_count() {
        match user_at(res, row) {
            Result.Ok(user) -> {
                if user == null {
                    println("row {row}: NULL in a column that must have a value")
                } else {
                    println("{user.id} {user.name}")
                }
            }
            Result.Err(e) -> {
                match e {
                    MysqlReadError.Conversion(column_type, wanted) -> println("row {row}: a {column_type} does not read as {wanted}")
                }
            }
        }
        row += 1
    }

    val one = try conn.query("SELECT 41 + 1 AS answer, NULL AS nothing")
    val answer = one.col("answer")
    if answer != null {
        println("answer {one.int_or(0, answer, 0)}")
    }
    println("nothing is NULL: {one.is_null(0, 1)}")
    match one.value(0, 0) {
        Result.Ok(v) -> {
            match v {
                MysqlValue.Int(n) -> println("an Int: {n}")
                else -> println("something else")
            }
        }
        Result.Err(e) -> println("not readable: {e}")
    }
    return Result.Ok()
}

func main() {
    match Mysql.connect_url("mysql://app:secret@127.0.0.1:3306/shop") {
        Result.Ok(_) -> println("connected")
        Result.Err(e) -> println("database: {e}")
    }
}
```

`user_at` returns a `Result` whose error is a `MysqlReadError`, so each
read in it is one `try`, and a NULL where a value is required is its
`null`, not an error. `show` cannot use `try` on `user_at`, because its
own error is a `MysqlError`: it handles the read error with `match`. A
function that reports both kinds declares an enum of its own (see
[Errors](#errors)).
<!-- /unreleased -->
<!-- released:
Every result is read from the server before `exec` or `query` returns: the
connection is free for the next command at once, and a `MysqlResult` holds
its rows in one buffer until its binding goes out of scope. `row_count()`
and `column_count()` give its shape, `col(name)` finds a column by name or
label (case-insensitive; `-1` when missing), and the readers take a row and
a column index:

| Reader | Returns |
|---|---|
| `int`, `uint`, `float`, `bool` | `Int?`, `UInt?`, `Float?`, `Bool?` |
| `int_or`, `uint_or`, `float_or`, `text_or`, `bool_or` | the value, or the fallback given as the third argument |
| `text`, `bytes` | `String?`: any value as text (dates as `YYYY-MM-DD HH:MM:SS`), or the raw bytes |
| `datetime`, `time` | `MysqlDateTime?`, `MysqlTime?` |
| `value` | `MysqlValue` chosen from the column type |
| `is_null` | `Bool` |

The short readers return `null` for SQL NULL and for a value that does not
convert (text to `Int`, `1.5` to `Int`, a BIGINT UNSIGNED over the `Int`
range); check them before use (`v != null and v > 0`), or read with an
`_or` form when a default will do (`res.int_or(0, 1, 0)`). The `get_` forms (`get_int`, `get_text`, ...) return the value with
a `MysqlError` that says which: `IRON_ERR_MYSQL_NULL` (7005),
`IRON_ERR_MYSQL_CONVERSION` (7006) or `IRON_ERR_MYSQL_RANGE` (7007). The
text and binary protocols read the same way: `text` of a DOUBLE or a
DATETIME gives the same string whichever produced it.

```text
func main() {
    var conn = Mysql.connect_url("mysql://app:secret@127.0.0.1:3306/shop")
    val res = conn.query("SELECT 41 + 1 AS answer, NULL AS nothing")
    val (answer, err) = res.get_int(0, res.col("answer"))
    if err.ok() {
        println("answer {answer}")
    }
    val (_, null_err) = res.get_int(0, 1)
    println("NULL is error {null_err.code}")
    match res.value(0, 0) {
        MysqlValue.Int(v) -> println("an Int: {v}")
        else -> println("something else")
    }
}
```
-->

`column(i)` describes a column: `name`, `org_name`, `table`, `org_table`,
`schema`, the wire `type` and its SQL `type_name`, `flags`, `decimals`,
`length` and the `charset` collation id, with `is_unsigned()`,
`is_nullable()`, `is_primary_key()` and `is_binary()`. `affected_rows()`,
`last_insert_id()`, `warnings()` and `info()` report what a statement
changed.
<!-- unreleased -->
`column(i)` with an index the result does not have stops the program
(`iron: MysqlResult.column: no column 9 (the result has 5 columns)`).
<!-- /unreleased -->

### Several result sets

With `multi_statements` set, one `query` may hold several statements, and a
stored procedure returns a result set per SELECT it runs (through `exec`
too). The result starts at the first set; `next_result()` moves to the next
one and returns `false` after the last. <!-- unreleased -->An error in any statement of the
batch is the `Err` of the call: no result set is handed out, though the
statements before the failing one have run on the server.<!-- /unreleased --><!-- released: An error stops the batch: the sets
before it stay readable and `error` describes the failure. -->

<!-- unreleased -->
```iron
func run() -> Result[Void, MysqlError] {
    var cfg = MysqlConfig("127.0.0.1", 3306, "app", "secret", "shop")
    cfg.multi_statements = true
    var conn = try Mysql.connect(cfg)
    var res = try conn.query("SELECT 1 AS a; SELECT 'two' AS b")
    println("{res.result_count()} sets, first {res.int_or(0, 0, 0)}")
    if res.next_result() {
        println("second {res.text_or(0, 0, "")}")
    }
    return Result.Ok()
}

func main() {
    match run() {
        Result.Ok(_) -> {}
        Result.Err(e) -> println("database: {e}")
    }
}
```
<!-- /unreleased -->
<!-- released:
```text
func main() {
    var cfg = MysqlConfig("127.0.0.1", 3306, "app", "secret", "shop")
    cfg.multi_statements = true
    var conn = Mysql.connect(cfg)
    var res = conn.query("SELECT 1 AS a; SELECT 'two' AS b")
    println("{res.result_count()} sets, first {res.int(0, 0)}")
    if res.next_result() {
        println("second {res.text(0, 0)}")
    }
}
```
-->

### Prepared statements

`exec` is usually all a program needs. `prepare(sql)` returns a
`MysqlStmt`<!-- unreleased --> (in a `Result`)<!-- /unreleased --> to manage a statement directly: `exec(params)`, `reset()`,
`close()`, `param_count()` and `column_count()`. A statement belongs to its
connection and must not outlive it; using one after its connection closed
or went back to its pool is <!-- unreleased -->`MysqlError.StatementClosed`.<!-- /unreleased --><!-- released: `IRON_ERR_MYSQL_STMT_CLOSED` (7015). -->

<!-- unreleased -->
```iron
func add_users(var conn: MysqlConn, names: [String]) -> Result[Int, MysqlError] {
    var stmt = try conn.prepare("INSERT INTO users (name) VALUES (?)")
    var added = 0
    for name in names {
        val done = try stmt.exec([MysqlValue.Text(name)])
        added += done.affected_rows()
    }
    return Result.Ok(added)
}

func main() {
    match Mysql.connect_url("mysql://app:secret@127.0.0.1:3306/shop") {
        Result.Ok(_) -> println("connected")
        Result.Err(e) -> println("database: {e}")
    }
}
```
<!-- /unreleased -->

### Escaping

Prefer parameters. When SQL text must be built, `conn.escape(s)` escapes a
string for a quoted literal following the session's `NO_BACKSLASH_ESCAPES`
mode, `conn.quote(s)` also adds the quotes, `Mysql.escape(s)` assumes
backslash escapes, and `Mysql.quote_identifier(name)` quotes a table or
column name in backticks.
<!-- unreleased -->
An escaped text that would not fit in a `String` (4 GiB) stops the
program; `escape` and `quote` never return a shortened or empty text in
its place.
<!-- /unreleased -->

## Transactions

<!-- unreleased -->
`begin()`, `commit()` and `rollback()` return a `Result[Void, MysqlError]`;
`in_transaction()` reports the server's view.

```iron
-- The two updates. false: the balance does not cover the amount.
func move(var conn: MysqlConn, from: Int, to: Int, amount: Int) -> Result[Bool, MysqlError] {
    val debit = try conn.exec("UPDATE accounts SET balance = balance - ? WHERE id = ? AND balance >= ?",
        [MysqlValue.Int(amount), MysqlValue.Int(from), MysqlValue.Int(amount)])
    if debit.affected_rows() != 1 {
        return Result.Ok(false)
    }
    try conn.exec("UPDATE accounts SET balance = balance + ? WHERE id = ?",
        [MysqlValue.Int(amount), MysqlValue.Int(to)])
    return Result.Ok(true)
}

func transfer(var conn: MysqlConn, from: Int, to: Int, amount: Int) -> Result[Bool, MysqlError] {
    try conn.begin()
    val moved = match move(conn, from, to, amount) {
        Result.Ok(done) -> done
        Result.Err(e) -> {
            val _ = conn.rollback()
            return Result.Err(e)
        }
    }
    if not moved {
        try conn.rollback()
        return Result.Ok(false)
    }
    try conn.commit()
    return Result.Ok(true)
}

func run() -> Result[Void, MysqlError] {
    var conn = try Mysql.connect_url("mysql://app:secret@127.0.0.1:3306/bank")
    val moved = try transfer(conn, 1, 2, 50)
    println("transfer: {moved}")
    return Result.Ok()
}

func main() {
    match run() {
        Result.Ok(_) -> {}
        Result.Err(e) -> println("database: {e}")
    }
}
```

`transfer` gives `Ok(true)` only after the commit succeeded. A failure
between `begin` and `commit` rolls the transaction back before the error
is passed on; the result of that `rollback` is discarded on purpose
(`val _ =`), because the first error is the one to report and a
connection that broke has no transaction left to roll back. When `commit`
itself fails with `MysqlError.Network` or `MysqlError.Tls`, look at the
variant's last value before repeating anything: see
[Errors](#errors).
<!-- /unreleased -->
<!-- released:
`begin()`, `commit()` and `rollback()` return a `MysqlError`;
`in_transaction()` reports the server's view.

```text
func transfer(var conn: MysqlConn, from: Int, to: Int, amount: Int) -> MysqlError {
    val started = conn.begin()
    if started.failed() {
        return started
    }
    val debit = conn.exec("UPDATE accounts SET balance = balance - ? WHERE id = ? AND balance >= ?",
        [MysqlValue.Int(amount), MysqlValue.Int(from), MysqlValue.Int(amount)])
    if debit.failed() or debit.affected_rows() != 1 {
        conn.rollback()
        return debit.error
    }
    val credit = conn.exec("UPDATE accounts SET balance = balance + ? WHERE id = ?",
        [MysqlValue.Int(amount), MysqlValue.Int(to)])
    if credit.failed() {
        conn.rollback()
        return credit.error
    }
    return conn.commit()
}

func main() {
    var conn = Mysql.connect_url("mysql://app:secret@127.0.0.1:3306/bank")
    val err = transfer(conn, 1, 2, 50)
    println("transfer: {err.code}")
}
```
-->

## Connection pools

A service that handles requests concurrently shares a `shared MysqlPool`. Any
number of tasks may use it at once; each borrows its own connection.

<!-- unreleased -->
```iron
import http

-- The name of a user, or null when there is none.
func user_name(db: shared MysqlPool, id: Int) -> Result[String?, MysqlError] {
    val res = try db.exec("SELECT name FROM users WHERE id = ?", [MysqlValue.Int(id)])
    if res.row_count() == 0 {
        return Result.Ok(null)
    }
    return Result.Ok(res.text_or(0, 0, ""))
}

func answer(db: shared MysqlPool, request: HttpRequest) -> HttpResponse {
    if request.path != "/user" {
        return Http.json_response(404, "\{\"error\":\"not found\"\}")
    }
    val id = match request.query.replace("id=", "").to_int() {
        Result.Ok(n) -> n
        Result.Err(_) -> return Http.json_response(400, "\{\"error\":\"id is not a number\"\}")
    }
    val name = match user_name(db, id) {
        Result.Ok(found) -> found
        Result.Err(_) -> return Http.json_response(500, "\{\"error\":\"database\"\}")
    }
    if name == null {
        return Http.json_response(404, "\{\"error\":\"not found\"\}")
    }
    return Http.json_response(200, "\{\"name\":\"{name}\"\}")
}


func handle(db: shared MysqlPool, connection: HttpConnection) -> Bool {
    var response = Http.json_response(400, "\{\"error\":\"bad request\"\}")
    match HttpConnection.read_request(connection, 65536, 1048576, 5000) {
        Result.Ok(request) -> { response = answer(db, request) }
        Result.Err(_) -> {}
    }
    val sent = HttpConnection.send_response(connection, response, 5000)
    HttpConnection.close(connection)
    return sent.is_ok()
}

func serve(db: shared MysqlPool, server: HttpServer) {
    while true {
        match HttpServer.accept(server, 60000) {
            Result.Ok(connection) -> {
                spawn("request") {
                    return handle(db, connection)
                }
            }
            Result.Err(_) -> {}
        }
    }
}

func run() -> Result[Void, MysqlError] {
    val cfg = try Mysql.parse_url("mysql://app:secret@127.0.0.1:3306/shop")
    var options = MysqlPoolOptions(4, 32)
    options.acquire_timeout = 2000
    val db = try Mysql.open_pool(cfg, options)
    match Http.listen("127.0.0.1", 8080) {
        Result.Ok(server) -> serve(db, server)
        Result.Err(e) -> println("listen: {e}")
    }
    return Result.Ok()
}

func main() {
    match run() {
        Result.Ok(_) -> {}
        Result.Err(e) -> println("pool: {e}")
    }
}
```
<!-- /unreleased -->
<!-- released:
Open the pool once with `Mysql.open_pool(cfg, options)` and hand the
`shared MysqlPool` to the task that serves each connection, for example
`spawn("request") { return handle(db, connection) }` in an HTTP accept loop
(see the [networking guide](networking.md)); the handler calls
`db.exec("SELECT name FROM users WHERE id = ?", [MysqlValue.Int(id)])`.
-->

`query`, `exec` and `run` on the pool borrow a connection for one statement.
`acquire()` hands out a `MysqlConn` for several statements, such as a
transaction; it goes back to the pool when its binding goes out of scope,
and a transaction still open then is rolled back.

<!-- unreleased -->
```iron
func move_stock(db: shared MysqlPool, item: Int) -> Result[Void, MysqlError] {
    var conn = try db.acquire()
    try conn.begin()
    try conn.exec("UPDATE stock SET qty = qty - 1 WHERE item = ?", [MysqlValue.Int(item)])
    try conn.exec("INSERT INTO moves (item) VALUES (?)", [MysqlValue.Int(item)])
    try conn.commit()
    return Result.Ok()
}

func run() -> Result[Void, MysqlError] {
    val db = try Mysql.open_pool(MysqlConfig("127.0.0.1", 3306, "app", "secret", "shop"), MysqlPoolOptions(1, 8))
    try move_stock(db, 7)
    println("moved; size={db.size()} idle={db.idle()} in use={db.in_use()}")
    return Result.Ok()
}

func main() {
    match run() {
        Result.Ok(_) -> {}
        Result.Err(e) -> println("database: {e}")
    }
}
```

`move_stock` needs no `rollback`: when a `try` returns early, `conn` goes
out of scope with its transaction open, and the pool rolls it back.
<!-- /unreleased -->
<!-- released:
```text
func move_stock(db: shared MysqlPool, item: Int) -> Bool {
    var conn = db.acquire()
    if conn.error.failed() {
        return false
    }
    conn.begin()
    conn.exec("UPDATE stock SET qty = qty - 1 WHERE item = ?", [MysqlValue.Int(item)])
    conn.exec("INSERT INTO moves (item) VALUES (?)", [MysqlValue.Int(item)])
    return conn.commit().ok()
}

func main() {
    val db = Mysql.open_pool(MysqlConfig("127.0.0.1", 3306, "app", "secret", "shop"), MysqlPoolOptions(1, 8))
    println("{move_stock(db, 7)} size={db.size()} idle={db.idle()} in use={db.in_use()}")
}
```
-->

`MysqlPoolOptions(min, max)` sets the size; `min` connections open with the
pool, so a bad configuration fails at `open_pool`.<!-- unreleased --> Sizes outside
`0 <= min <= max` and `1 <= max <= 4096` are `MysqlError.InvalidArgument`.<!-- /unreleased --> The other fields:

| Field | Default | Meaning |
|---|---|---|
| `acquire_timeout` | 10000 | wait this long for a free connection, then <!-- unreleased -->`MysqlError.PoolTimeout(waited, max)`<!-- /unreleased --><!-- released: `IRON_ERR_MYSQL_POOL_TIMEOUT` (7009) --> |
| `idle_timeout` | 300000 | close connections idle this long, beyond `min` |
| `health_check` | 30000 | ping a connection idle this long before handing it out (0: never) |
| `max_lifetime` | 1800000 | replace connections older than this |
| `reset_on_release` | `false` | send `COM_RESET_CONNECTION` when a connection comes back (clears session state, and the statement cache) |

Before handing out an idle connection, the pool checks that the server has
not closed it (a `wait_timeout`, a restart, `KILL`): dead connections are
replaced without the caller seeing an error.<!-- unreleased --> `query`, `exec` and `run` on
the pool also repeat a statement once, on another connection, when the
connection they borrowed turned out to be dead before the statement
reached the server.<!-- /unreleased --> `close()` closes idle
connections and refuses new work<!-- unreleased --> (`MysqlError.PoolClosed`)<!-- /unreleased -->; connections in use close when they come
back. `size()`, `idle()` and `in_use()` report the counts.

## Errors

<!-- unreleased -->
An operation that talks to the server returns a `Result` whose error is a
`MysqlError`, and nothing panics on a server or network failure.
`MysqlError` is an enum: the variant says what happened and carries what
is known about it, and `"{e}"` prints the variant's name. After any error
`conn.is_open()` says exactly whether the connection can still be used;
a connection that cannot answers every command with `MysqlError.Closed`
(open a new one, or let the pool do it).

| Variant | Meaning | The connection afterwards |
|---|---|---|
| `Server(code, sqlstate, message)` | the server answered with an error: its number (1045 access denied, 1062 duplicate key, 1064 syntax, 1146 no such table, ...), its SQLSTATE and its message | usable, except for the server errors that end a session; during the handshake there is no connection |
| `Network(class, errno, message, not_delivered)` | a socket failure. `class` is 1001 refused, 1002 reset, 1004 timeout, 1005 unreachable, 1009 host not found, 1013 closed by the server, 1000 anything else; `errno` is the system's error number, 0 when there is none (a timeout, the server closing) | not usable |
| `Tls(cause, not_delivered)` | a TLS failure; `cause` is a `TlsError` (see [TLS errors](networking.md#tls-errors)), which `import mysql` brings with it. A deadline that passes inside the TLS handshake, a read or a write is `Network(1004, ...)`, and an allocation that fails there is `OutOfMemory` | not usable |
| `Protocol(message)` | a malformed or unexpected packet | not usable |
| `PacketTooLarge(size, limit)` | a packet from the server larger than `max_allowed_packet` | not usable |
| `StatementTooLarge(size, limit)` | a statement larger than the server's `max_allowed_packet`; nothing was sent | usable |
| `Closed` | the connection was closed, or broken by an earlier error | not usable |
| `StatementClosed` | the statement was closed, or its connection went back to the pool | as it was |
| `Auth(message)` | authentication could not be carried out: an unsupported plugin, or the password could not be encrypted with the server's key | none: the connection was not made |
| `InsecureAuth(message)` | the password would travel unprotected: use TLS, `server_public_key` or `allow_public_key_retrieval` | none |
| `TlsRequired` | TLS was required and the server does not offer it | none |
| `ParamCount(placeholders, given)` | `exec` was given more or fewer parameters than the statement has placeholders | usable |
| `InvalidArgument(message)` | a setting or parameter is not acceptable, and the message names it: an empty host, a port outside 1 to 65535, a `server_public_key` file that cannot be read, an unknown collation, pool sizes, a date or time parameter out of range | usable when it came from `exec` |
| `BadUrl(message)` | the URL does not parse; the message names the part (`invalid port`) | none |
| `PoolTimeout(waited, max)` | no pooled connection within `acquire_timeout` milliseconds; `max` is the pool's size | none was handed out |
| `PoolClosed` | the pool was closed | none was handed out |
| `ResultTooLarge` | the rows do not fit in 4 GiB | not usable |
| `LocalInfile` | the server asked for a local file (`LOAD DATA LOCAL INFILE`), which is refused | usable |
| `OutOfMemory` | an allocation failed | ask `is_open()` |
| `Unavailable` | the client was built without OpenSSL | none |

The last value of `Network` and `Tls` answers the question that matters
before a statement is repeated: `true` means the statement is known not to
have reached the server (its write failed before any byte of a reply was
read, or the connection could not be made: the dial, the TLS handshake or
the server's greeting failed before any statement was sent), so repeating it cannot
run it twice. `false` means it may have run: an `INSERT` or a `COMMIT`
whose reply was lost must be checked, not repeated blindly.

```iron
func safe_to_repeat(e: MysqlError) -> Bool {
    return match e {
        MysqlError.Network(_, _, _, not_delivered) -> not_delivered
        MysqlError.Tls(_, not_delivered) -> not_delivered
        MysqlError.PoolTimeout(_, _) -> true
        else -> false
    }
}

func describe(e: MysqlError) -> String {
    return match e {
        MysqlError.Server(code, sqlstate, message) -> "server error {code} ({sqlstate}): {message}"
        MysqlError.Network(class, errno, message, _) -> "network error {class} (errno {errno}): {message}"
        MysqlError.Tls(cause, _) -> "TLS: {cause}"
        MysqlError.BadUrl(message) -> "bad URL: {message}"
        MysqlError.InvalidArgument(message) -> "invalid argument: {message}"
        MysqlError.ParamCount(placeholders, given) -> "{placeholders} placeholders, {given} parameters"
        else -> "{e}"
    }
}

func main() {
    match Mysql.connect_url("mysql://app:secret@127.0.0.1:3306/shop") {
        Result.Ok(_) -> println("connected")
        Result.Err(e) -> println("{describe(e)}; safe to repeat: {safe_to_repeat(e)}")
    }
}
```

Reading a cell has its own, smaller error, `MysqlReadError`
(`Conversion(column_type, wanted)`, see
[Reading results](#reading-results)), because a result is complete in
memory and a read cannot fail for any reason of the server or the
network. `try` passes an error on only to a function with the same error
type, so a function that both runs a query and reads its rows declares an
enum for the two and builds it in the `Err` arm of a `match`:

```iron
enum LoadError {
    Database(MysqlError),
    Row(MysqlReadError),
    Missing,
}

func first_name(res: MysqlResult) -> Result[String, LoadError] {
    if res.row_count() == 0 {
        return Result.Err(LoadError.Missing)
    }
    return match res.text(0, 0) {
        Result.Ok(name) -> {
            if name == null {
                return Result.Err(LoadError.Missing)
            }
            Result.Ok(name)
        }
        Result.Err(e) -> Result.Err(LoadError.Row(e))
    }
}

func name_of(var conn: MysqlConn, id: Int) -> Result[String, LoadError] {
    return match conn.exec("SELECT name FROM users WHERE id = ?", [MysqlValue.Int(id)]) {
        Result.Ok(res) -> first_name(res)
        Result.Err(e) -> Result.Err(LoadError.Database(e))
    }
}

func main() {
    match Mysql.connect_url("mysql://app:secret@127.0.0.1:3306/shop") {
        Result.Ok(_) -> println("connected")
        Result.Err(e) -> println("database: {e}")
    }
}
```

The `Ok` arm lends the `MysqlResult` to `first_name`, which is all a
reader needs.
<!-- /unreleased -->
<!-- released:
Every operation returns a `MysqlError`, directly or in the `error` field of
what it returns, and nothing panics on a server or network failure.
`ok()` and `failed()` test it, and `is_connection_error()` says whether the
connection is unusable afterwards (a closed connection then answers every
command with `IRON_ERR_MYSQL_CLOSED`, 7004; open a new one, or let the pool
do it).

| `code` | `server` | Meaning |
|---|---|---|
| 1000 to 4999 or more | `true` | the server's error number, with its `sqlstate` (1045 access denied, 1062 duplicate key, 1064 syntax, 1146 no such table, ...) |
| 1000 to 1099 | `false` | network: 1001 refused, 1004 timeout, 1013 connection lost, ... |
| 3000 to 3099 | `false` | TLS: 3003 handshake, 3004 certificate or host name verification, ... |
| 7000 to 7099 | `false` | MySQL client: protocol (7000), auth (7001), argument (7002), packet too large (7003), closed (7004), NULL (7005), conversion (7006), range (7007), TLS required (7008), pool timeout (7009), pool closed (7010), parameter count (7011), URL (7012), insecure auth (7013), out of memory (7014), statement closed (7015), result too large (7016), `LOAD DATA LOCAL INFILE` refused (7017), built without OpenSSL (7018) |
-->

## Limits

<!-- unreleased -->
- A packet of 16 MB or more is split and reassembled as the protocol
  requires, in both directions. Before sending a statement over 1 MB the
  client asks the server for its `max_allowed_packet` once and refuses a
  larger statement with `MysqlError.StatementTooLarge(size, limit)`
  without breaking the connection. A packet from the server larger than
  the client's `max_allowed_packet` ends the connection with
  `MysqlError.PacketTooLarge(size, limit)`.
- Results are read completely into memory. Page large queries with
  `LIMIT`, or keep `max_allowed_packet` to the size you expect. A result
  whose rows do not fit in 4 GiB is `MysqlError.ResultTooLarge`.
- `LOAD DATA LOCAL INFILE` is refused (`MysqlError.LocalInfile`),
  compression is not negotiated, connections are TCP only (no Unix socket
  or named pipe), and MariaDB's `client_ed25519` plugin is not supported.
- A connection is for one task at a time; share a pool across tasks.
<!-- /unreleased -->
<!-- released:
- A packet of 16 MB or more is split and reassembled as the protocol
  requires, in both directions. Before sending a statement over 1 MB the
  client asks the server for its `max_allowed_packet` once and refuses a
  larger statement with 7003 without breaking the connection. A packet
  from the server larger than the client's `max_allowed_packet` ends the
  connection with 7003.
- Results are read completely into memory. Page large queries with
  `LIMIT`, or keep `max_allowed_packet` to the size you expect.
- `LOAD DATA LOCAL INFILE` is refused (7017), compression is not
  negotiated, connections are TCP only (no Unix socket or named pipe), and
  MariaDB's `client_ed25519` plugin is not supported.
- A connection is for one task at a time; share a pool across tasks.
-->
