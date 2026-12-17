/* What a failed MySQL operation leaves behind (#1915). First, what a
 * failed command says about the connection and about the statement,
 * through the Iron_mysqlnative_* entry points on the in-process transport:
 * whether the connection is still usable (conn_info 0, which
 * MysqlConn.is_open reads) and whether the statement is known not to have
 * reached the server (MysqlFailure.undelivered, the Bool of
 * MysqlError.Network and MysqlError.Tls). Then the text builders, which
 * stop the program rather than return "" (a valid literal that means
 * something else). */
#include "unity.h"
#include "runtime/iron_errors.h"
#include "stdlib/iron_mysql.h"

#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#ifndef _WIN32
  #include <signal.h>
  #include <sys/wait.h>
  #include <unistd.h>
#endif

#define T_LONGLONG 8
#define T_VAR_STRING 253

typedef struct Buf {
    uint8_t *p;
    size_t n;
    size_t cap;
} Buf;

void setUp(void) { iron_runtime_init(0, NULL); }
void tearDown(void) {
    /* The hooks are process-wide: a test that fails between arming and
     * taking back must not move the failure into the next test. */
    (void)iron_mysql_test_fail_write(-1, 0);
    (void)iron_mysql_test_fail_growth(-1);
    iron_runtime_shutdown();
}

static Iron_String S(const char *s) { return iron_string_from_cstr(s, strlen(s)); }

static void failure_free(Iron_MysqlFailure *f) {
    iron_string_release(&f->sqlstate);
    iron_string_release(&f->message);
}

static void bytes(Buf *b, const void *p, size_t n) {
    if (b->n + n > b->cap) {
        size_t cap = b->cap ? b->cap : 256;
        while (cap < b->n + n) cap *= 2;
        b->p = (uint8_t *)realloc(b->p, cap);
        TEST_ASSERT_NOT_NULL(b->p);
        b->cap = cap;
    }
    if (n) memcpy(b->p + b->n, p, n);
    b->n += n;
}

static void u8(Buf *b, uint8_t v) { bytes(b, &v, 1); }
static void u16(Buf *b, uint16_t v) { u8(b, (uint8_t)v); u8(b, (uint8_t)(v >> 8)); }
static void u32(Buf *b, uint32_t v) { u16(b, (uint16_t)v); u16(b, (uint16_t)(v >> 16)); }

static void lenstr(Buf *b, const char *s) {
    size_t n = strlen(s);
    TEST_ASSERT_TRUE(n < 251);
    u8(b, (uint8_t)n);
    bytes(b, s, n);
}

static void packet(Buf *wire, uint8_t seq, const Buf *payload) {
    uint8_t h[4] = { (uint8_t)payload->n, (uint8_t)(payload->n >> 8),
                     (uint8_t)(payload->n >> 16), seq };
    bytes(wire, h, 4);
    bytes(wire, payload->p, payload->n);
}

static void column(Buf *p, const char *name, uint8_t type) {
    lenstr(p, "def"); lenstr(p, "db"); lenstr(p, "t"); lenstr(p, "t");
    lenstr(p, name); lenstr(p, name);
    u8(p, 0x0c); u16(p, 45); u32(p, 255); u8(p, type); u16(p, 0); u8(p, 0); u16(p, 0);
}

static void ok_packet(Buf *wire, uint8_t seq) {
    Buf p = { 0 };
    u8(&p, 0); u8(&p, 0); u8(&p, 0); u16(&p, 2); u16(&p, 0);
    packet(wire, seq, &p);
    free(p.p);
}

static void eof_ok(Buf *wire, uint8_t seq) {
    Buf p = { 0 };
    u8(&p, 0xfe); u8(&p, 0); u8(&p, 0); u16(&p, 2); u16(&p, 0);
    packet(wire, seq, &p);
    free(p.p);
}

/* A one-column text result with one row holding `value`. Returns the next
 * sequence number. */
static uint8_t one_value(Buf *wire, uint8_t seq, const char *value) {
    Buf p = { 0 };
    u8(&p, 1); packet(wire, seq++, &p);
    p.n = 0; column(&p, "v", T_VAR_STRING); packet(wire, seq++, &p);
    p.n = 0; lenstr(&p, value); packet(wire, seq++, &p);
    free(p.p);
    eof_ok(wire, seq++);
    return seq;
}

/* The packets the client wrote: their count and the first byte of each. */
static size_t commands(const Iron_MysqlTestBytes *w, uint8_t *first, size_t cap) {
    size_t off = 0, k = 0;
    while (off + 4 <= w->len) {
        size_t n = (size_t)w->data[off] | ((size_t)w->data[off + 1] << 8) |
                   ((size_t)w->data[off + 2] << 16);
        TEST_ASSERT_TRUE(off + 4 + n <= w->len);
        if (k < cap) first[k] = n ? w->data[off + 4] : 0;
        k++;
        off += 4 + n;
    }
    TEST_ASSERT_EQUAL_size_t(w->len, off);
    return k;
}

static size_t written_commands(int64_t conn, uint8_t *first, size_t cap) {
    Iron_MysqlTestBytes w;
    iron_mysql_test_conn_written(conn, &w);
    size_t k = commands(&w, first, cap);
    iron_mysql_test_bytes_free(&w);
    return k;
}

typedef struct Outcome {
    int64_t code;
    bool undelivered;
    int64_t a, b;
    int64_t open;          /* conn_info 0 after the command */
} Outcome;

/* Run `sql` as a query on a fresh connection reading `wire`. */
static Outcome query_on(const Buf *wire, const char *sql, int64_t server_max, uint64_t max_packet,
                        int64_t *conn_out) {
    int64_t conn = iron_mysql_test_conn(wire->p, wire->n, wire->n, server_max, max_packet);
    TEST_ASSERT_NOT_EQUAL(0, conn);
    Iron_String q = S(sql);
    int64_t res = Iron_mysqlnative_query(conn, q);
    iron_string_release(&q);
    Iron_MysqlFailure f = Iron_mysqlnative_res_error(res);
    Outcome o = { f.code, f.undelivered, f.a, f.b, Iron_mysqlnative_conn_info(conn, 0) };
    failure_free(&f);
    Iron_mysqlnative_res_free(res);
    if (conn_out) *conn_out = conn;
    else iron_mysql_test_conn_free(conn);
    return o;
}

/* ── Is the connection still usable ─────────────────────────────────────── */

/* Before #1885, MysqlError.is_connection_error guessed from the code and
 * was wrong for 7014 while a result is read (the connection is broken) and
 * for a statement over the server's limit (nothing was sent; the
 * connection is fine). These pin the state is_open reports. */

/* Memory running out at any growth of a query: out of memory every time,
 * and the connection is usable exactly when nothing of the query was
 * written. */
static void test_out_of_memory_breaks_the_connection_only_after_sending(void) {
    Buf wire = { 0 };
    one_value(&wire, 1, "hello");
    int before_send = 0, while_reading = 0;
    for (int64_t n = 0; ; n++) {
        TEST_ASSERT_TRUE(n < 64);
        int64_t conn;
        TEST_ASSERT_EQUAL_INT64(-1, iron_mysql_test_fail_growth(n));
        Outcome o = query_on(&wire, "SELECT v FROM t", -1, 0, &conn);
        int failed = iron_mysql_test_fail_growth(-1) < 0;
        uint8_t first[4];
        size_t sent = written_commands(conn, first, 4);
        iron_mysql_test_conn_free(conn);
        if (!failed) {
            TEST_ASSERT_EQUAL_INT64(0, o.code);
            TEST_ASSERT_EQUAL_INT64(1, o.open);
            break;
        }
        TEST_ASSERT_EQUAL_INT64(IRON_ERR_MYSQL_NO_MEMORY, o.code);
        TEST_ASSERT_FALSE(o.undelivered);
        if (sent) {
            /* Sent, then out of memory while the reply was read: the rest
             * of the reply is still on the wire, the session is lost. */
            while_reading++;
            TEST_ASSERT_EQUAL_size_t(1, sent);
            TEST_ASSERT_EQUAL_UINT8(0x03, first[0]);
            TEST_ASSERT_EQUAL_INT64(0, o.open);
        } else if (o.open) {
            /* Given up while the command was built: still in step. */
            before_send++;
        }
        /* Not sent and not open: the in-process transport's own buffer
         * (the stand-in for the socket) could not grow, which reads as a
         * failed write and breaks the session, as a real one would. */
    }
    TEST_ASSERT_TRUE(before_send >= 1);
    TEST_ASSERT_TRUE(while_reading >= 1);
    free(wire.p);
}

/* A statement over the server's max_allowed_packet is refused before it is
 * sent: StatementTooLarge with (size, limit), the connection stays usable
 * and the next statement works. With the limit not yet known, the client
 * asks for it and sends nothing else. */
static void test_statement_too_large_keeps_the_connection(void) {
    size_t big = (1u << 20) + 100000;
    char *sql = (char *)malloc(big + 1);
    TEST_ASSERT_NOT_NULL(sql);
    memcpy(sql, "SELECT '", 8);
    memset(sql + 8, 'x', big - 9);
    sql[big - 1] = '\'';
    sql[big] = '\0';

    for (int asked = 0; asked < 2; asked++) {
        Buf wire = { 0 };
        if (!asked) one_value(&wire, 1, "1048576");    /* SELECT @@max_allowed_packet */
        one_value(&wire, 1, "after");
        int64_t conn = iron_mysql_test_conn(wire.p, wire.n, wire.n, asked ? 1048576 : -1, 0);
        Iron_String q = S(sql);
        int64_t res = Iron_mysqlnative_query(conn, q);
        iron_string_release(&q);
        Iron_MysqlFailure f = Iron_mysqlnative_res_error(res);
        TEST_ASSERT_EQUAL_INT64(IRON_ERR_MYSQL_STATEMENT_TOO_LARGE, f.code);
        TEST_ASSERT_EQUAL_INT64((int64_t)big + 1, f.a);
        TEST_ASSERT_EQUAL_INT64(1048576, f.b);
        failure_free(&f);
        Iron_mysqlnative_res_free(res);
        TEST_ASSERT_EQUAL_INT64(1, Iron_mysqlnative_conn_info(conn, 0));
        uint8_t first[4];
        TEST_ASSERT_EQUAL_size_t(asked ? 0 : 1, written_commands(conn, first, 4));

        q = S("SELECT 'after'");
        res = Iron_mysqlnative_query(conn, q);
        iron_string_release(&q);
        f = Iron_mysqlnative_res_error(res);
        TEST_ASSERT_EQUAL_INT64(0, f.code);
        failure_free(&f);
        Iron_MysqlStringResult t = Iron_mysqlnative_res_text(res, 0, 0);
        TEST_ASSERT_EQUAL_INT64(0, t.v1);
        TEST_ASSERT_EQUAL_size_t(5, iron_string_byte_len(&t.v0));
        iron_string_release(&t.v0);
        Iron_mysqlnative_res_free(res);
        TEST_ASSERT_EQUAL_size_t(1, written_commands(conn, first, 4));
        TEST_ASSERT_EQUAL_UINT8(0x03, first[0]);
        TEST_ASSERT_EQUAL_INT64(1, Iron_mysqlnative_conn_info(conn, 0));
        iron_mysql_test_conn_free(conn);
        free(wire.p);
    }
    free(sql);
}

/* ── Did the statement reach the server ─────────────────────────────────── */

/* The write of the query fails, through the public query: nothing reached
 * the server and the connection is broken. The next command stops at
 * Closed before anything is sent or reset, and does not report the flag of
 * the command before. */
static void test_undelivered_does_not_outlive_its_command(void) {
    Buf wire = { 0 };
    one_value(&wire, 1, "never read");
    int64_t conn;
    TEST_ASSERT_EQUAL_INT64(-1, iron_mysql_test_fail_write(0, IRON_ERR_NET_CONN_RESET));
    Outcome o = query_on(&wire, "INSERT INTO t VALUES (1)", -1, 0, &conn);
    TEST_ASSERT_EQUAL_INT64(-1, iron_mysql_test_fail_write(-1, 0));
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_NET_CONN_RESET, o.code);
    TEST_ASSERT_TRUE(o.undelivered);
    TEST_ASSERT_EQUAL_INT64(0, o.open);
    uint8_t first[2];
    TEST_ASSERT_EQUAL_size_t(0, written_commands(conn, first, 2));

    /* The connection is broken: the next command is Closed, and it does
     * not carry the flag of the command before. */
    Iron_String q = S("SELECT 1");
    Iron_MysqlFailure f = Iron_mysqlnative_run(conn, q);
    iron_string_release(&q);
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_MYSQL_CLOSED, f.code);
    TEST_ASSERT_FALSE(f.undelivered);
    failure_free(&f);
    iron_mysql_test_conn_free(conn);
    free(wire.p);
}

/* conn.exec with parameters prepares, then executes. The prepare was
 * answered; the write of the execute fails: the statement did not run. */
static void test_failed_execute_write_is_undelivered(void) {
    Buf wire = { 0 }, p = { 0 };
    /* COM_STMT_PREPARE_OK: id, 0 columns, 1 parameter, then its definition. */
    u8(&p, 0); u32(&p, 0x0701); u16(&p, 0); u16(&p, 1); u8(&p, 0); u16(&p, 0);
    packet(&wire, 1, &p);
    p.n = 0; column(&p, "?", T_LONGLONG); packet(&wire, 2, &p);
    free(p.p);
    ok_packet(&wire, 1);                      /* never read */
    int64_t conn = iron_mysql_test_conn(wire.p, wire.n, wire.n, -1, 0);
    Iron_MysqlValue param;
    memset(&param, 0, sizeof(param));
    param.tag = Iron_MysqlValue_TAG_Int;
    param.data.Int._0 = 41;
    Iron_MysqlValueList params = { .items = &param, .count = 1, .capacity = 1 };
    TEST_ASSERT_EQUAL_INT64(-1, iron_mysql_test_fail_write(1, IRON_ERR_NET_CONN_RESET));
    Iron_String q = S("INSERT INTO t VALUES (?)");
    int64_t res = Iron_mysqlnative_exec(conn, q, params);
    iron_string_release(&q);
    TEST_ASSERT_EQUAL_INT64(-1, iron_mysql_test_fail_write(-1, 0));
    Iron_MysqlFailure f = Iron_mysqlnative_res_error(res);
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_NET_CONN_RESET, f.code);
    TEST_ASSERT_TRUE(f.undelivered);
    failure_free(&f);
    Iron_mysqlnative_res_free(res);
    uint8_t first[4];
    TEST_ASSERT_EQUAL_size_t(1, written_commands(conn, first, 4));
    TEST_ASSERT_EQUAL_UINT8(0x16, first[0]);  /* only the prepare went out */
    TEST_ASSERT_EQUAL_INT64(0, Iron_mysqlnative_conn_info(conn, 0));
    iron_mysql_test_conn_free(conn);
    free(wire.p);
}

/* The query that asks for the server's limit is lost after its write:
 * the user's statement was not sent, but what is known is only that the
 * last write reached the kernel, so the flag stays false (safe). When the
 * limit query's own write fails, it is true. */
static void test_lost_limit_query(void) {
    size_t big = (1u << 20) + 10;
    char *sql = (char *)malloc(big + 1);
    TEST_ASSERT_NOT_NULL(sql);
    memset(sql, ' ', big);
    memcpy(sql, "SELECT 1", 8);
    sql[big] = '\0';
    Buf wire = { 0 };
    Outcome o = query_on(&wire, sql, -1, 0, NULL);
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_NET_CLOSED, o.code);
    TEST_ASSERT_FALSE(o.undelivered);
    TEST_ASSERT_EQUAL_INT64(0, o.open);

    TEST_ASSERT_EQUAL_INT64(-1, iron_mysql_test_fail_write(0, IRON_ERR_NET_CONN_RESET));
    o = query_on(&wire, sql, -1, 0, NULL);
    TEST_ASSERT_EQUAL_INT64(-1, iron_mysql_test_fail_write(-1, 0));
    TEST_ASSERT_EQUAL_INT64(IRON_ERR_NET_CONN_RESET, o.code);
    TEST_ASSERT_TRUE(o.undelivered);
    free(wire.p);
    free(sql);
}

/* ── Text builders ──────────────────────────────────────────────────────── */

#ifndef _WIN32
/* Run `body` in a child with stderr captured; the child must die by
 * SIGABRT with `want` on stderr. */
static void expect_abort(void (*body)(void), const char *want) {
    int fds[2];
    TEST_ASSERT_EQUAL_INT(0, pipe(fds));
    fflush(stdout);
    pid_t child = fork();
    TEST_ASSERT_TRUE(child >= 0);
    if (child == 0) {
        close(fds[0]);
        dup2(fds[1], 2);
        body();
        _exit(99);                       /* it returned: the parent fails */
    }
    close(fds[1]);
    char buf[1024] = { 0 };
    size_t total = 0;
    for (;;) {
        ssize_t n = read(fds[0], buf + total, sizeof(buf) - 1 - total);
        if (n <= 0) break;
        total += (size_t)n;
        if (total >= sizeof(buf) - 1) break;
    }
    close(fds[0]);
    int status = 0;
    TEST_ASSERT_EQUAL_INT(child, waitpid(child, &status, 0));
    if (!WIFSIGNALED(status)) {
        char msg[1200];
        snprintf(msg, sizeof(msg), "child exited (status %d), stderr: %s",
                 WIFEXITED(status) ? WEXITSTATUS(status) : -1, buf);
        TEST_FAIL_MESSAGE(msg);
    }
    TEST_ASSERT_EQUAL_INT(SIGABRT, WTERMSIG(status));
    if (!strstr(buf, want)) {
        char msg[1200];
        snprintf(msg, sizeof(msg), "stderr lacks \"%s\": %s", want, buf);
        TEST_FAIL_MESSAGE(msg);
    }
}

static void escape_over_the_limit(void) {
    iron_mysql_test_escape_limit(8);
    Iron_String in = S("''''''");               /* 6 bytes, 12 escaped */
    Iron_String out = Iron_mysqlnative_escape(0, in);
    fprintf(stderr, "returned %zu bytes\n", iron_string_byte_len(&out));
}

static void quote_identifier_out_of_memory(void) {
    (void)iron_mysql_test_fail_growth(0);
    Iron_String in = S("orders");
    Iron_String out = Iron_mysqlnative_quote_identifier(in);
    fprintf(stderr, "returned %zu bytes\n", iron_string_byte_len(&out));
}
#endif

/* Escaped text over 4 GiB used to come back as "", so conn.quote gave ''
 * and a WHERE clause compared with the empty string. The limit is lowered
 * so that the test does not build 4 GB; at the real limit the same input
 * escapes. */
static void test_escape_over_the_limit_stops(void) {
    Iron_String in = S("''''''");
    Iron_String out = Iron_mysqlnative_escape(0, in);
    TEST_ASSERT_EQUAL_size_t(12, iron_string_byte_len(&out));
    TEST_ASSERT_EQUAL_MEMORY("\\'\\'\\'\\'\\'\\'", iron_string_cstr(&out), 12);
    iron_string_release(&out);
    iron_string_release(&in);
#ifdef _WIN32
    TEST_IGNORE_MESSAGE("needs fork");
#else
    expect_abort(escape_over_the_limit, "Mysql.escape");
#endif
}

/* quote_identifier returned "" when its buffer could not grow, which made
 * "SELECT * FROM " + "" a statement. */
static void test_quote_identifier_out_of_memory_stops(void) {
    Iron_String in = S("or`ders");
    Iron_String out = Iron_mysqlnative_quote_identifier(in);
    TEST_ASSERT_EQUAL_size_t(10, iron_string_byte_len(&out));
    TEST_ASSERT_EQUAL_MEMORY("`or``ders`", iron_string_cstr(&out), 10);
    iron_string_release(&out);
    iron_string_release(&in);
#ifdef _WIN32
    TEST_IGNORE_MESSAGE("needs fork");
#else
    expect_abort(quote_identifier_out_of_memory, "out of memory");
#endif
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_out_of_memory_breaks_the_connection_only_after_sending);
    RUN_TEST(test_statement_too_large_keeps_the_connection);
    RUN_TEST(test_undelivered_does_not_outlive_its_command);
    RUN_TEST(test_failed_execute_write_is_undelivered);
    RUN_TEST(test_lost_limit_query);
    RUN_TEST(test_escape_over_the_limit_stops);
    RUN_TEST(test_quote_identifier_out_of_memory_stops);
    return UNITY_END();
}
