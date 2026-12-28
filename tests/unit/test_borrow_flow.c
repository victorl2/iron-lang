/* test_borrow_flow.c — the dataflow engine the borrow-check rules run on
 * (#958), driven by a toy "definitely assigned" client and by a tracing
 * client. */

#include "unity.h"
#include "analyzer/analyzer.h"
#include "analyzer/borrow_flow.h"
#include "util/arena.h"
#include "diagnostics/diagnostics.h"
#include "stb_ds.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static Iron_Arena    arena;
static Iron_DiagList diags;

void setUp(void) {
    arena = iron_arena_create(262144);
    diags = iron_diaglist_create();
}

void tearDown(void) {
    iron_diaglist_free(&diags);
    iron_arena_free(&arena);
}

#define PRELUDE "func note(n: Int) {}\nfunc flag() -> Bool { return true }\n"

static Iron_Program *parse(const char *src) {
    Iron_AnalyzeResult r = iron_analyze_buffer(src, strlen(src), "flow.iron",
                                               IRON_ANALYSIS_MODE_CLI, &arena, &diags, NULL, 0);
    TEST_ASSERT_NOT_NULL(r.program);
    return r.program;
}

static Iron_Node *func_named(Iron_Program *p, const char *name) {
    for (int i = 0; i < p->decl_count; i++) {
        Iron_Node *d = p->decls[i];
        if (d->kind == IRON_NODE_FUNC_DECL && strcmp(((Iron_FuncDecl *)d)->name, name) == 0)
            return d;
    }
    TEST_FAIL_MESSAGE(name);
    return NULL;
}

static Iron_Node *stmt_at(Iron_Node *func, int i) {
    Iron_Block *b = (Iron_Block *)((Iron_FuncDecl *)func)->body;
    TEST_ASSERT_TRUE(i < b->stmt_count);
    return b->stmts[i];
}

static bool is_local(Iron_FlowBinding b) {
    if (!b.decl) return false;
    switch ((int)b.decl->kind) {
        case IRON_NODE_PARAM: case IRON_NODE_VAL_DECL: case IRON_NODE_VAR_DECL:
        case IRON_NODE_FOR: case IRON_NODE_PATTERN: case IRON_NODE_SPAWN:
            return true;
        default:
            return false;
    }
}

/* ── A client that writes down what it is told ───────────────────────────── */

typedef struct {
    char trace[2048];
    Iron_FlowClosureAction closures;
    int  exits;
} Tracer;

static void say(Tracer *t, const char *word) {
    if (t->trace[0]) strncat(t->trace, " ", sizeof(t->trace) - strlen(t->trace) - 1);
    strncat(t->trace, word, sizeof(t->trace) - strlen(t->trace) - 1);
}

static void tr_init(Iron_Flow *f, void *s) { (void)f; (void)s; }
static void tr_copy(Iron_Flow *f, void *d, const void *s) { (void)f; (void)d; (void)s; }
static bool tr_join(Iron_Flow *f, void *d, const void *s) { (void)f; (void)d; (void)s; return false; }

static void tr_declare(Iron_Flow *f, void *s, Iron_FlowBinding b, const Iron_Node *init) {
    (void)s; (void)init;
    if (!iron_flow_final(f)) return;
    char w[96];
    snprintf(w, sizeof(w), "decl:%s", b.name ? b.name : "_");
    say((Tracer *)iron_flow_ctx(f), w);
}

static void tr_expr(Iron_Flow *f, void *s, Iron_Node *e) {
    (void)s;
    if (!iron_flow_final(f)) return;
    Tracer *t = (Tracer *)iron_flow_ctx(f);
    char w[96];
    if (e->kind == IRON_NODE_IDENT && is_local(iron_flow_ident_binding(e))) {
        snprintf(w, sizeof(w), "use:%s", ((Iron_Ident *)e)->name);
        say(t, w);
    } else if (e->kind == IRON_NODE_CALL &&
               ((Iron_CallExpr *)e)->callee->kind == IRON_NODE_IDENT) {
        Iron_CallExpr *c = (Iron_CallExpr *)e;
        if (c->arg_count == 1 && c->args[0]->kind == IRON_NODE_INT_LIT)
            snprintf(w, sizeof(w), "call:%s%s", ((Iron_Ident *)c->callee)->name,
                     ((Iron_IntLit *)c->args[0])->value);
        else
            snprintf(w, sizeof(w), "call:%s", ((Iron_Ident *)c->callee)->name);
        say(t, w);
    }
}

static void tr_stmt(Iron_Flow *f, void *s, Iron_Node *n) {
    (void)s;
    if (!iron_flow_final(f)) return;
    Tracer *t = (Tracer *)iron_flow_ctx(f);
    if (n->kind == IRON_NODE_ASSIGN && ((Iron_AssignStmt *)n)->target->kind == IRON_NODE_IDENT) {
        char w[96];
        snprintf(w, sizeof(w), "set:%s", ((Iron_Ident *)((Iron_AssignStmt *)n)->target)->name);
        say(t, w);
    } else if (n->kind == IRON_NODE_RETURN) {
        say(t, "return");
    }
}

static void tr_exit(Iron_Flow *f, void *s, const Iron_Node *scope, const Iron_FlowBinding *locals,
                    int count, Iron_FlowExitKind kind) {
    (void)s; (void)scope;
    if (!iron_flow_final(f) || count == 0) return;
    static const char *kinds[] = { "fall", "ret", "break", "continue" };
    char w[256];
    snprintf(w, sizeof(w), "exit(%s):", kinds[kind]);
    for (int i = 0; i < count; i++) {
        if (i) strncat(w, ",", sizeof(w) - strlen(w) - 1);
        strncat(w, locals[i].name ? locals[i].name : "_", sizeof(w) - strlen(w) - 1);
    }
    say((Tracer *)iron_flow_ctx(f), w);
}

static Iron_FlowClosureAction tr_closure(Iron_Flow *f, void *s, Iron_Node *n,
                                         Iron_FlowClosureKind kind) {
    (void)s; (void)n;
    Tracer *t = (Tracer *)iron_flow_ctx(f);
    if (iron_flow_final(f))
        say(t, kind == IRON_FLOW_CLOSURE_LAMBDA ? "lambda" :
               kind == IRON_FLOW_CLOSURE_SPAWN ? "spawn" : "pfor");
    return t->closures;
}

static void tr_func_exit(Iron_Flow *f, const void *s) {
    (void)s;
    ((Tracer *)iron_flow_ctx(f))->exits++;
}

static const char *trace_of(const char *body_src, Iron_FlowClosureAction closures) {
    static Tracer t;
    memset(&t, 0, sizeof(t));
    t.closures = closures;
    char src[4096];
    snprintf(src, sizeof(src), PRELUDE "%s", body_src);
    Iron_Program *p = parse(src);
    Iron_FlowClient c = { &t, 1, tr_init, tr_copy, tr_join, tr_declare, tr_expr, tr_stmt,
                          tr_exit, tr_closure, tr_func_exit, NULL, NULL };
    TEST_ASSERT_TRUE(iron_flow_run(&c, func_named(p, "t"), &arena, NULL));
    return t.trace;
}

void test_evaluation_order(void) {
    TEST_ASSERT_EQUAL_STRING(
        "decl:a decl:b use:a use:b call:two use:a call:one use:b decl:r use:r return "
        "exit(ret):r exit(ret):b,a",
        trace_of("func one(x: Int, y: Int) -> Int { return x }\n"
                 "func two(x: Int) -> Int { return x }\n"
                 "func t(a: Int, b: Int) -> Int {\n"
                 "    val r = one(a + two(b), a) + b\n"
                 "    return r\n"
                 "}\n", IRON_FLOW_CLOSURE_SKIP));
}

void test_literal_conditions_visit_only_reachable_bodies(void) {
    TEST_ASSERT_EQUAL_STRING("call:note2 call:note5",
        trace_of("func t() {\n"
                 "    if false { note(1) } elif true { note(2) } else { note(3) }\n"
                 "    while false { note(4) }\n    note(5)\n}\n", IRON_FLOW_CLOSURE_SKIP));
}

void test_negated_conditions_preserve_evaluation(void) {
    TEST_ASSERT_EQUAL_STRING("call:note2 call:flag call:note3 call:note4",
        trace_of("func t() {\n"
                 "    if not (not false) { note(1) } elif not false { note(2) }\n"
                 "    if not flag() { note(3) } else { note(4) }\n"
                 "}\n", IRON_FLOW_CLOSURE_SKIP));
}

void test_assignment_reads_before_it_writes(void) {
    TEST_ASSERT_EQUAL_STRING(
        "decl:a decl:x use:a set:x use:x use:a set:x exit(fall):x exit(fall):a",
        trace_of("func t(a: Int) {\n"
                 "    var x = 0\n"
                 "    x = a\n"
                 "    x = x + a\n"
                 "}\n", IRON_FLOW_CLOSURE_SKIP));
}

void test_defers_run_at_every_exit_last_first_before_locals(void) {
    TEST_ASSERT_EQUAL_STRING(
        "decl:a decl:b use:a "
        "return call:note2 call:note1 exit(ret):b,a "
        "call:note3 call:note2 call:note1 exit(fall):b,a",
        trace_of("func t() {\n"
                 "    val a = 1\n"
                 "    defer note(1)\n"
                 "    val b = 2\n"
                 "    defer note(2)\n"
                 "    if a > 0 {\n"
                 "        return\n"
                 "    }\n"
                 "    note(3)\n"
                 "}\n", IRON_FLOW_CLOSURE_SKIP));
}

/* Writes down the full expressions that are over, by the call they are. */
static void tr_full(Iron_Flow *f, void *s, Iron_Node *stmt, Iron_Node *e, bool left) {
    (void)s; (void)stmt;
    if (!iron_flow_final(f)) return;
    char w[96];
    const char *name = e->kind == IRON_NODE_CALL &&
                       ((Iron_CallExpr *)e)->callee->kind == IRON_NODE_IDENT
        ? ((Iron_Ident *)((Iron_CallExpr *)e)->callee)->name : "value";
    snprintf(w, sizeof(w), "%s:%s", left ? "left" : "over", name);
    say((Tracer *)iron_flow_ctx(f), w);
}

/* The temporaries of an expression end after the statement took effect,
 * and the subject of a `match` when it is left, by a jump as well, after
 * the locals of the arm. The parts of a tuple without a name are one
 * binding without a name. */
void test_full_expressions_end_after_their_statement(void) {
    static Tracer t;
    memset(&t, 0, sizeof(t));
    Iron_Program *p = parse(PRELUDE
        "func num() -> Int { return 1 }\n"
        "func t() -> Int {\n"
        "    var x = num()\n"
        "    x = num()\n"
        "    if flag() { note(1) }\n"
        "    val (_, z) = (num(), 1)\n"
        "    match num() {\n"
        "        1 -> {\n"
        "            val y = 2\n"
        "            return num()\n"
        "        }\n"
        "        else -> { note(3) }\n"
        "    }\n"
        "    return x\n"
        "}\n");
    Iron_FlowClient c = { &t, 1, tr_init, tr_copy, tr_join, tr_declare, tr_expr, tr_stmt,
                          tr_exit, tr_closure, tr_func_exit, NULL, tr_full };
    TEST_ASSERT_TRUE(iron_flow_run(&c, func_named(p, "t"), &arena, NULL));
    TEST_ASSERT_EQUAL_STRING(
        "call:num decl:x over:num call:num set:x over:num call:flag over:flag call:note1 over:note "
        "call:num decl:_ decl:z over:value "
        "call:num over:num decl:y over:value call:num return over:num exit(ret):y left:num "
        "exit(ret):z,_,x call:note3 over:note left:num use:x return over:value exit(ret):z,_,x", t.trace);
}

/* A client that writes down how the scope is being left when a deferred
 * call runs. */
static void kind_expr(Iron_Flow *f, void *s, Iron_Node *e) {
    (void)s;
    if (!iron_flow_final(f) || e->kind != IRON_NODE_CALL) return;
    static const char *kinds[] = { "fall", "ret", "break", "continue" };
    Tracer *t = (Tracer *)iron_flow_ctx(f);
    say(t, iron_flow_exiting_scope(f) ? kinds[iron_flow_exiting_kind(f)] : "body");
    TEST_ASSERT_TRUE(iron_flow_exiting_scope(f) ||
                     iron_flow_exiting_kind(f) == IRON_FLOW_EXIT_FALL);
}

void test_deferred_statements_know_how_their_scope_is_left(void) {
    static Tracer t;
    memset(&t, 0, sizeof(t));
    Iron_Program *p = parse(PRELUDE
        "func t(a: Int) {\n"
        "    defer note(1)\n"
        "    while a > 0 {\n"
        "        defer note(2)\n"
        "        if a > 5 {\n"
        "            break\n"
        "        }\n"
        "        if a > 3 {\n"
        "            return\n"
        "        }\n"
        "        note(3)\n"
        "    }\n"
        "}\n");
    Iron_FlowClient c = { &t, 1, tr_init, tr_copy, tr_join, NULL, kind_expr, NULL,
                          NULL, NULL, NULL, NULL, NULL };
    TEST_ASSERT_TRUE(iron_flow_run(&c, func_named(p, "t"), &arena, NULL));
    /* break; return (the loop body, then the function); the body's end;
     * the function's end. */
    TEST_ASSERT_EQUAL_STRING("break ret ret body fall fall", t.trace);
}

void test_a_defer_not_yet_registered_does_not_run(void) {
    TEST_ASSERT_EQUAL_STRING(
        "decl:c use:c return call:note1 exit(ret):c call:note2 call:note1 exit(fall):c",
        trace_of("func t(c: Bool) {\n"
                 "    defer note(1)\n"
                 "    if c {\n"
                 "        return\n"
                 "    }\n"
                 "    defer note(2)\n"
                 "}\n", IRON_FLOW_CLOSURE_SKIP));
}

void test_break_and_continue_leave_the_scopes_of_the_loop_body(void) {
    TEST_ASSERT_EQUAL_STRING(
        "decl:c decl:i use:i decl:k "
        "use:c call:note8 call:note7 exit(break):k "
        "use:k call:note9 call:note7 exit(continue):k "
        "call:note7 exit(fall):k "
        "call:note5 exit(fall):i exit(fall):c",
        trace_of("func t(c: Bool) {\n"
                 "    var i = 0\n"
                 "    while i < 3 {\n"
                 "        val k = 1\n"
                 "        defer note(7)\n"
                 "        if c {\n"
                 "            defer note(8)\n"
                 "            break\n"
                 "        }\n"
                 "        if k > 0 {\n"
                 "            defer note(9)\n"
                 "            continue\n"
                 "        }\n"
                 "    }\n"
                 "    note(5)\n"
                 "}\n", IRON_FLOW_CLOSURE_SKIP));
}

void test_for_declares_its_variable_each_iteration(void) {
    TEST_ASSERT_EQUAL_STRING(
        "decl:xs use:xs decl:x use:x call:note exit(fall):x exit(fall):xs",
        trace_of("func t(xs: [Int]) {\n"
                 "    for x in xs {\n"
                 "        note(x)\n"
                 "    }\n"
                 "}\n", IRON_FLOW_CLOSURE_SKIP));
}

void test_short_circuit_and_code_after_return(void) {
    /* The right side of `and` is on a branch; nothing after `return` runs. */
    TEST_ASSERT_EQUAL_STRING(
        "decl:a use:a call:flag return exit(ret):a",
        trace_of("func t(a: Bool) -> Bool {\n"
                 "    return a and flag()\n"
                 "    note(1)\n"
                 "}\n", IRON_FLOW_CLOSURE_SKIP));
}

void test_lambda_is_skipped_or_run_in_place(void) {
    const char *src = "func t() {\n"
                      "    val k = 1\n"
                      "    val f = func(p: Int) -> Int {\n"
                      "        return k + p\n"
                      "    }\n"
                      "    note(2)\n"
                      "}\n";
    TEST_ASSERT_EQUAL_STRING("decl:k lambda decl:f call:note2 exit(fall):f,k",
                             trace_of(src, IRON_FLOW_CLOSURE_SKIP));
    TEST_ASSERT_EQUAL_STRING(
        "decl:k lambda decl:p use:k use:p return exit(ret):p decl:f call:note2 exit(fall):f,k",
        trace_of(src, IRON_FLOW_CLOSURE_INLINE));
}

void test_func_exit_is_told_once(void) {
    static Tracer t;
    memset(&t, 0, sizeof(t));
    Iron_Program *p = parse(PRELUDE "func t(c: Bool) -> Int {\n"
                                    "    if c {\n        return 1\n    }\n"
                                    "    return 2\n}\n");
    Iron_FlowClient c = { &t, 1, tr_init, tr_copy, tr_join, NULL, NULL, NULL, NULL, NULL,
                          tr_func_exit, NULL, NULL };
    TEST_ASSERT_TRUE(iron_flow_run(&c, func_named(p, "t"), &arena, NULL));
    TEST_ASSERT_EQUAL_INT(1, t.exits);
}

/* ── A toy client: definitely assigned ───────────────────────────────────── */

typedef struct {
    const Iron_Node *vars[64];   /* `var` declarations without a value */
    int   count;
    int   reports;
    char  first[64];
} Assigned;

static int da_index(Assigned *a, const Iron_Node *decl) {
    for (int i = 0; i < a->count; i++) if (a->vars[i] == decl) return i;
    return -1;
}
static void da_init(Iron_Flow *f, void *s) { (void)f; *(uint64_t *)s = 0; }
static void da_copy(Iron_Flow *f, void *d, const void *s) { (void)f; *(uint64_t *)d = *(const uint64_t *)s; }
static bool da_join(Iron_Flow *f, void *d, const void *s) {
    (void)f;
    uint64_t next = *(uint64_t *)d & *(const uint64_t *)s;
    bool changed = next != *(uint64_t *)d;
    *(uint64_t *)d = next;
    return changed;
}
static void da_declare(Iron_Flow *f, void *s, Iron_FlowBinding b, const Iron_Node *init) {
    Assigned *a = (Assigned *)iron_flow_ctx(f);
    if (b.decl->kind != IRON_NODE_VAR_DECL || init) return;
    int i = da_index(a, b.decl);
    if (i < 0 && a->count < 64) { i = a->count; a->vars[a->count++] = b.decl; }
    if (i >= 0) *(uint64_t *)s &= ~((uint64_t)1 << i);   /* a fresh, unassigned variable */
}
static void da_expr(Iron_Flow *f, void *s, Iron_Node *e) {
    Assigned *a = (Assigned *)iron_flow_ctx(f);
    if (e->kind != IRON_NODE_IDENT) return;
    int i = da_index(a, iron_flow_ident_binding(e).decl);
    if (i < 0 || ((*(uint64_t *)s >> i) & 1) || !iron_flow_final(f)) return;
    if (a->reports++ == 0) snprintf(a->first, sizeof(a->first), "%s", ((Iron_Ident *)e)->name);
}
static void da_stmt(Iron_Flow *f, void *s, Iron_Node *n) {
    Assigned *a = (Assigned *)iron_flow_ctx(f);
    if (n->kind != IRON_NODE_ASSIGN) return;
    Iron_Node *t = ((Iron_AssignStmt *)n)->target;
    int i = t->kind == IRON_NODE_IDENT ? da_index(a, iron_flow_ident_binding(t).decl) : -1;
    if (i >= 0) *(uint64_t *)s |= (uint64_t)1 << i;
}
static Iron_FlowClosureAction da_closure(Iron_Flow *f, void *s, Iron_Node *n,
                                         Iron_FlowClosureKind k) {
    (void)f; (void)s; (void)n; (void)k;
    return IRON_FLOW_CLOSURE_INLINE;
}

static Iron_FlowClient da_client(Assigned *a) {
    Iron_FlowClient c = { a, sizeof(uint64_t), da_init, da_copy, da_join, da_declare, da_expr,
                          da_stmt, NULL, da_closure, NULL, NULL, NULL };
    return c;
}

/* The number of reads of an unassigned variable in `t`, and whether the
 * compiler's own check (E0314) agrees that there is one. */
static int unassigned_reads(const char *body_src, bool cross_check) {
    Assigned a;
    memset(&a, 0, sizeof(a));
    char src[4096];
    snprintf(src, sizeof(src), PRELUDE "%s", body_src);
    Iron_Program *p = parse(src);
    Iron_FlowClient c = da_client(&a);
    TEST_ASSERT_TRUE(iron_flow_run(&c, func_named(p, "t"), &arena, NULL));
    if (cross_check) {
        bool e0314 = false;
        for (int i = 0; i < diags.count; i++)
            if (diags.items[i].code == IRON_ERR_POSSIBLY_UNINITIALIZED) e0314 = true;
        TEST_ASSERT_EQUAL_MESSAGE(e0314, a.reports > 0, body_src);
    }
    return a.reports;
}

void test_definite_assignment_agrees_with_e0314(void) {
    static const char *cases[] = {
        "func t() {\n    var x: Int\n    note(x)\n}\n",
        "func t() {\n    var x: Int\n    x = 1\n    note(x)\n}\n",
        "func t(c: Bool) {\n    var x: Int\n    if c {\n        x = 1\n    }\n    note(x)\n}\n",
        "func t(c: Bool) {\n    var x: Int\n    if c {\n        x = 1\n    } else {\n        x = 2\n    }\n    note(x)\n}\n",
        "func t(c: Bool, d: Bool) {\n    var x: Int\n    if c {\n        x = 1\n    } elif d {\n        x = 2\n    } else {\n        x = 3\n    }\n    note(x)\n}\n",
        "func t(c: Bool, d: Bool) {\n    var x: Int\n    if c {\n        x = 1\n    } elif d {\n        note(0)\n    } else {\n        x = 3\n    }\n    note(x)\n}\n",
        "func t(c: Bool) {\n    var x: Int\n    if c {\n        return\n    } else {\n        x = 2\n    }\n    note(x)\n}\n",
        "func t(c: Bool) {\n    var x: Int\n    while c {\n        x = 1\n    }\n    note(x)\n}\n",
        "func t(xs: [Int]) {\n    var x: Int\n    for v in xs {\n        x = v\n    }\n    note(x)\n}\n",
        "func t(c: Bool) {\n    var x: Int\n    while c {\n        x = 1\n        note(x)\n    }\n}\n",
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        tearDown();
        setUp();
        unassigned_reads(cases[i], true);
    }
}

void test_loop_state_is_the_fixed_point_and_reported_once(void) {
    /* x is unassigned on the first pass and assigned on later ones: the
     * read is reported, once. */
    TEST_ASSERT_EQUAL_INT(1, unassigned_reads(
        "func t() {\n"
        "    var x: Int\n"
        "    var i = 0\n"
        "    while i < 3 {\n"
        "        if i > 0 {\n"
        "            note(x)\n"
        "        }\n"
        "        x = i\n"
        "        i = i + 1\n"
        "    }\n"
        "}\n", false));
}

void test_break_state_joins_the_loop_exit(void) {
    /* Assigned on the `break` path, not when the condition fails. */
    TEST_ASSERT_EQUAL_INT(1, unassigned_reads(
        "func t(c: Bool) {\n"
        "    var x: Int\n"
        "    while c {\n"
        "        x = 1\n"
        "        break\n"
        "    }\n"
        "    note(x)\n"
        "}\n", false));
    /* The only way out is the `break`, after the assignment... but `while`
     * may also end by its condition, so a second variable shows the
     * difference: y is assigned before every exit. */
    TEST_ASSERT_EQUAL_INT(0, unassigned_reads(
        "func t(c: Bool) {\n"
        "    var y: Int\n"
        "    y = 0\n"
        "    while c {\n"
        "        if flag() {\n"
        "            continue\n"
        "        }\n"
        "        break\n"
        "    }\n"
        "    note(y)\n"
        "}\n", false));
}

void test_continue_state_joins_the_loop_head(void) {
    /* On the path through `continue`, x is not assigned when the next
     * iteration reads it. */
    TEST_ASSERT_EQUAL_INT(1, unassigned_reads(
        "func t(c: Bool) {\n"
        "    var x: Int\n"
        "    x = 0\n"
        "    while c {\n"
        "        note(x)\n"
        "        var z: Int\n"
        "        if flag() {\n"
        "            continue\n"
        "        }\n"
        "        z = 1\n"
        "        note(z)\n"
        "    }\n"
        "    var w: Int\n"
        "    while c {\n"
        "        if flag() {\n"
        "            w = 1\n"
        "            continue\n"
        "        }\n"
        "        note(w)\n"
        "    }\n"
        "}\n", false));
}

void test_return_inside_nested_loops_and_inline_lambda(void) {
    TEST_ASSERT_EQUAL_INT(0, unassigned_reads(
        "func t(xs: [Int]) -> Int {\n"
        "    var x: Int\n"
        "    for a in xs {\n"
        "        for b in xs {\n"
        "            while flag() {\n"
        "                if a > b {\n"
        "                    return 0\n"
        "                }\n"
        "            }\n"
        "        }\n"
        "    }\n"
        "    x = 1\n"
        "    return x\n"
        "}\n", false));
    /* A lambda run in place may run zero times: what it assigns is not
     * assigned afterwards, and what it reads is read. */
    TEST_ASSERT_EQUAL_INT(2, unassigned_reads(
        "func t() {\n"
        "    var x: Int\n"
        "    var y: Int\n"
        "    val f = func() {\n"
        "        note(y)\n"
        "        x = 1\n"
        "    }\n"
        "    note(x)\n"
        "}\n", false));
}

#define SHAPE "enum Shape {\n    Dot,\n    Circle(Int),\n    Rect(Int, Int),\n}\n"

void test_match_arms_bind_join_and_may_diverge(void) {
    TEST_ASSERT_EQUAL_STRING(
        "decl:s use:s call:note1 decl:r use:r call:note exit(fall):r "
        "decl:w decl:h use:w return exit(ret):h,w exit(ret):s "
        "call:note9 return exit(ret):s",
        trace_of(SHAPE
                 "func t(s: Shape) -> Int {\n"
                 "    match s {\n"
                 "        Shape.Dot -> { note(1) }\n"
                 "        Shape.Circle(r) -> { note(r) }\n"
                 "        Shape.Rect(w, h) -> { return w }\n"
                 "    }\n"
                 "    note(9)\n"
                 "    return 0\n"
                 "}\n", IRON_FLOW_CLOSURE_SKIP));
    /* Only arms that reach the end of the exhaustive match take part in the join. */
    TEST_ASSERT_EQUAL_INT(0, unassigned_reads(
        SHAPE
        "func t(s: Shape) -> Int {\n"
        "    var x: Int\n"
        "    match s {\n"
        "        Shape.Dot -> { x = 1 }\n"
        "        Shape.Circle(r) -> { x = r }\n"
        "        else -> { return 0 }\n"
        "    }\n"
        "    return x\n"
        "}\n", false));
    TEST_ASSERT_EQUAL_INT(0, unassigned_reads(
        SHAPE
        "func t(s: Shape) -> Int {\n"
        "    var x: Int\n"
        "    match s {\n"
        "        Shape.Dot -> { x = 1 }\n"
        "        Shape.Circle(r) -> { x = r }\n"
        "        Shape.Rect(w, h) -> { x = w }\n"
        "    }\n"
        "    return x\n"
        "}\n", false));
}

/* ── Places ──────────────────────────────────────────────────────────────── */

static Iron_FlowPlace place_of_stmt(Iron_Node *func, int stmt) {
    Iron_FlowPlace p;
    Iron_Node *call = stmt_at(func, stmt);
    TEST_ASSERT_EQUAL_INT(IRON_NODE_CALL, call->kind);
    TEST_ASSERT_TRUE(iron_flow_place_of(((Iron_CallExpr *)call)->args[0], &p));
    return p;
}

void test_places(void) {
    Iron_Program *p = parse(PRELUDE
        "object In {\n    var n: Int\n    var m: Int\n}\n"
        "object Out {\n    var a: In\n    var items: [In]\n}\n"
        "func t(o: Out, q: Out, i: Int) {\n"
        "    note(o.a.n)\n"            /* 0 */
        "    note(o.a.m)\n"            /* 1 */
        "    note(o.items[i].n)\n"     /* 2 */
        "    note(o.items[0].n)\n"     /* 3 */
        "    note(q.a.n)\n"            /* 4 */
        "    note(i)\n"                /* 5 */
        "    note(i + 1)\n"            /* 6 */
        "}\n");
    Iron_Node *t = func_named(p, "t");
    Iron_FlowPlace an = place_of_stmt(t, 0), am = place_of_stmt(t, 1);
    Iron_FlowPlace ei = place_of_stmt(t, 2), e0 = place_of_stmt(t, 3);
    Iron_FlowPlace qn = place_of_stmt(t, 4), i = place_of_stmt(t, 5);
    TEST_ASSERT_EQUAL_INT(2, an.depth);
    TEST_ASSERT_EQUAL_STRING("a", an.path[0]);
    TEST_ASSERT_EQUAL_STRING("n", an.path[1]);
    TEST_ASSERT_EQUAL_INT(3, ei.depth);
    TEST_ASSERT_TRUE(ei.path[1] == IRON_FLOW_ELEMENTS);
    TEST_ASSERT_EQUAL_INT(0, i.depth);

    Iron_FlowPlace a = an;      /* o.a */
    a.depth = 1;
    Iron_FlowPlace o = an;      /* o */
    o.depth = 0;
    TEST_ASSERT_TRUE(iron_flow_place_is_prefix(&a, &an));
    TEST_ASSERT_TRUE(iron_flow_place_is_prefix(&o, &ei));
    TEST_ASSERT_TRUE(iron_flow_place_is_prefix(&an, &an));
    TEST_ASSERT_FALSE(iron_flow_place_is_prefix(&an, &a));
    TEST_ASSERT_TRUE(iron_flow_place_overlaps(&an, &a));
    /* Sibling fields do not overlap; every element is the same place. */
    TEST_ASSERT_FALSE(iron_flow_place_overlaps(&an, &am));
    TEST_ASSERT_TRUE(iron_flow_place_overlaps(&ei, &e0));
    TEST_ASSERT_FALSE(iron_flow_place_overlaps(&an, &ei));
    /* Different roots never do. */
    TEST_ASSERT_FALSE(iron_flow_place_overlaps(&an, &qn));
    TEST_ASSERT_FALSE(iron_flow_place_overlaps(&o, &i));

    Iron_FlowPlace none;
    TEST_ASSERT_FALSE(iron_flow_place_of(((Iron_CallExpr *)stmt_at(t, 6))->args[0], &none));
}

/* ── Termination and cancellation ────────────────────────────────────────── */

static bool never_settles(Iron_Flow *f, void *d, const void *s) {
    (void)f; (void)d; (void)s;
    return true;
}

void test_a_join_that_never_settles_is_an_error_not_a_hang(void) {
    Tracer t;
    memset(&t, 0, sizeof(t));
    Iron_Program *p = parse(PRELUDE "func t(c: Bool) {\n    while c {\n        note(1)\n    }\n}\n");
    Iron_FlowClient c = { &t, 1, tr_init, tr_copy, never_settles, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL };
    TEST_ASSERT_FALSE(iron_flow_run(&c, func_named(p, "t"), &arena, NULL));
}

static void increment_until_300(Iron_Flow *f, void *state, Iron_Node *n) {
    (void)f;
    if (n->kind == IRON_NODE_CALL && *(int *)state < 300) ++*(int *)state;
}

static void count_copy(Iron_Flow *f, void *dst, const void *src) {
    (void)f;
    *(int *)dst = *(const int *)src;
}

static bool count_join(Iron_Flow *f, void *dst, const void *src) {
    (void)f;
    if (*(int *)dst >= *(const int *)src) return false;
    *(int *)dst = *(const int *)src;
    return true;
}

void test_a_finite_loop_can_need_more_than_the_default_pass_limit(void) {
    Iron_Program *p = parse(PRELUDE "func t(c: Bool) { while c { note(1) } }\n");
    Iron_FlowClient client = {
        .state_size = sizeof(int), .init = tr_init, .copy = count_copy,
        .join = count_join, .expr = increment_until_300
    };
    Iron_Node *fn = func_named(p, "t");
    TEST_ASSERT_FALSE(iron_flow_run(&client, fn, &arena, NULL));
    TEST_ASSERT_TRUE(iron_flow_run_bounded(&client, fn, &arena, NULL, 301));
}

void test_deeply_nested_loops_terminate(void) {
    char src[8192] = PRELUDE "func t(c: Bool) {\n    var x: Int\n";
    for (int i = 0; i < 12; i++) strcat(src, "    while c {\n");
    strcat(src, "    note(x)\n    x = 1\n");
    for (int i = 0; i < 12; i++) strcat(src, "    }\n");
    strcat(src, "}\n");
    Assigned a;
    memset(&a, 0, sizeof(a));
    Iron_Program *p = parse(src);
    Iron_FlowClient c = da_client(&a);
    TEST_ASSERT_TRUE(iron_flow_run(&c, func_named(p, "t"), &arena, NULL));
    TEST_ASSERT_EQUAL_INT(1, a.reports);
}

void test_cancel_flag_stops_the_engine(void) {
    Assigned a;
    memset(&a, 0, sizeof(a));
    Iron_Program *p = parse(PRELUDE "func t(c: Bool) {\n    while c {\n        note(1)\n    }\n}\n");
    Iron_FlowClient c = da_client(&a);
    _Atomic bool cancel = true;
    TEST_ASSERT_FALSE(iron_flow_run(&c, func_named(p, "t"), &arena, &cancel));
    TEST_ASSERT_NULL(iron_flow_liveness(func_named(p, "t"), NULL, 0, &arena, &cancel));
}

/* ── Liveness ────────────────────────────────────────────────────────────── */

static Iron_FlowBinding local(Iron_Node *func, int stmt) {
    Iron_Node *d = stmt_at(func, stmt);
    Iron_FlowBinding b = { d, d->kind == IRON_NODE_VAL_DECL ? ((Iron_ValDecl *)d)->name
                                                            : ((Iron_VarDecl *)d)->name };
    return b;
}

void test_liveness_straight_line(void) {
    Iron_Program *p = parse(PRELUDE "func t() {\n"
                                    "    val a = 1\n"
                                    "    val b = a + 1\n"
                                    "    note(b)\n"
                                    "    note(0)\n"
                                    "}\n");
    Iron_Node *t = func_named(p, "t");
    Iron_FlowLiveness *lv = iron_flow_liveness(t, NULL, 0, &arena, NULL);
    TEST_ASSERT_NOT_NULL(lv);
    Iron_FlowBinding a = local(t, 0), b = local(t, 1);
    TEST_ASSERT_TRUE(iron_flow_live_after(lv, stmt_at(t, 0), a));
    TEST_ASSERT_FALSE(iron_flow_live_after(lv, stmt_at(t, 1), a));
    TEST_ASSERT_TRUE(iron_flow_live_after(lv, stmt_at(t, 1), b));
    TEST_ASSERT_FALSE(iron_flow_live_after(lv, stmt_at(t, 2), b));
    /* Unknown things are live. */
    Iron_FlowBinding other = { t, "nope" };
    TEST_ASSERT_TRUE(iron_flow_live_after(lv, stmt_at(t, 0), other));
    TEST_ASSERT_TRUE(iron_flow_live_after(lv, t, a));
}

void test_liveness_across_loop_iterations_and_branches(void) {
    Iron_Program *p = parse(PRELUDE "func t(c: Bool) {\n"
                                    "    var prev = 0\n"
                                    "    var i = 0\n"
                                    "    var once = 5\n"
                                    "    while i < 3 {\n"
                                    "        note(prev)\n"
                                    "        prev = i\n"
                                    "        i = i + 1\n"
                                    "    }\n"
                                    "    if c {\n"
                                    "        note(once)\n"
                                    "    }\n"
                                    "    note(0)\n"
                                    "}\n");
    Iron_Node *t = func_named(p, "t");
    Iron_FlowLiveness *lv = iron_flow_liveness(t, NULL, 0, &arena, NULL);
    Iron_FlowBinding prev = local(t, 0), i = local(t, 1), once = local(t, 2);
    Iron_Block *body = (Iron_Block *)((Iron_WhileStmt *)stmt_at(t, 3))->body;
    /* Used only by the next iteration. */
    TEST_ASSERT_TRUE(iron_flow_live_after(lv, body->stmts[1], prev));
    TEST_ASSERT_TRUE(iron_flow_live_after(lv, body->stmts[2], prev));
    TEST_ASSERT_TRUE(iron_flow_live_after(lv, body->stmts[2], i));
    /* After the loop only `once` is still needed, and only until the `if`. */
    TEST_ASSERT_FALSE(iron_flow_live_after(lv, stmt_at(t, 3), prev));
    TEST_ASSERT_FALSE(iron_flow_live_after(lv, stmt_at(t, 3), i));
    TEST_ASSERT_TRUE(iron_flow_live_after(lv, stmt_at(t, 3), once));
    TEST_ASSERT_TRUE(iron_flow_live_after(lv, body->stmts[0], once));
    TEST_ASSERT_FALSE(iron_flow_live_after(lv, stmt_at(t, 4), once));
}

void test_liveness_drop_defer_and_closures(void) {
    Iron_Program *p = parse(PRELUDE
        "object Res {\n"
        "    val id: Int\n"
        "    init(id: Int) {\n"
        "        self.id = id\n"
        "    }\n"
        "    drop {\n"
        "    }\n"
        "}\n"
        "func t() {\n"
        "    val r = Res(1)\n"
        "    val d = 2\n"
        "    val k = 3\n"
        "    val plain = 4\n"
        "    defer note(d)\n"
        "    val f = func() -> Int {\n"
        "        return k\n"
        "    }\n"
        "    note(plain)\n"
        "    note(0)\n"
        "}\n");
    TEST_ASSERT_EQUAL_INT(0, diags.error_count);
    Iron_Node *t = func_named(p, "t");
    int n = 0;
    const char *const *drops = iron_flow_drop_types(p, &arena, &n);
    TEST_ASSERT_EQUAL_INT(1, n);
    TEST_ASSERT_EQUAL_STRING("Res", drops[0]);
    Iron_FlowLiveness *lv = iron_flow_liveness(t, drops, n, &arena, NULL);
    Iron_Node *last = stmt_at(t, 7);
    /* Destroyed, deferred and captured bindings are needed to the end. */
    TEST_ASSERT_TRUE(iron_flow_live_after(lv, last, local(t, 0)));
    TEST_ASSERT_TRUE(iron_flow_live_after(lv, last, local(t, 1)));
    TEST_ASSERT_TRUE(iron_flow_live_after(lv, last, local(t, 2)));
    TEST_ASSERT_FALSE(iron_flow_live_after(lv, stmt_at(t, 6), local(t, 3)));
    /* Without the drop types, `r` is an ordinary value. */
    lv = iron_flow_liveness(t, NULL, 0, &arena, NULL);
    TEST_ASSERT_FALSE(iron_flow_live_after(lv, last, local(t, 0)));
}

void test_liveness_return_break_and_match_free_paths(void) {
    Iron_Program *p = parse(PRELUDE "func t(c: Bool) -> Int {\n"
                                    "    val a = 1\n"
                                    "    val b = 2\n"
                                    "    while c {\n"
                                    "        if flag() {\n"
                                    "            break\n"
                                    "        }\n"
                                    "        return a\n"
                                    "    }\n"
                                    "    return b\n"
                                    "}\n");
    Iron_Node *t = func_named(p, "t");
    Iron_FlowLiveness *lv = iron_flow_liveness(t, NULL, 0, &arena, NULL);
    Iron_Block *body = (Iron_Block *)((Iron_WhileStmt *)stmt_at(t, 2))->body;
    /* After the `if`, only the `return a` path remains. */
    TEST_ASSERT_TRUE(iron_flow_live_after(lv, body->stmts[0], local(t, 0)));
    TEST_ASSERT_FALSE(iron_flow_live_after(lv, body->stmts[0], local(t, 1)));
    /* Before it, the `break` path still needs b. */
    TEST_ASSERT_TRUE(iron_flow_live_after(lv, stmt_at(t, 1), local(t, 1)));
    TEST_ASSERT_FALSE(iron_flow_live_after(lv, stmt_at(t, 2), local(t, 0)));
}

void test_binding_indices_follow_parameter_order(void) {
    Iron_Param params[] = {
        { .kind = IRON_NODE_PARAM, .name = "b" },
        { .kind = IRON_NODE_PARAM, .name = "a" }
    };
    Iron_Node *args[] = { (Iron_Node *)&params[1], (Iron_Node *)&params[0] };
    Iron_FuncDecl fn = { .kind = IRON_NODE_FUNC_DECL, .params = args, .param_count = 2 };
    Iron_FlowBindings *bindings = iron_flow_bindings((Iron_Node *)&fn, &arena);
    TEST_ASSERT_EQUAL_INT(2, iron_flow_binding_count(bindings));
    for (int i = 0; i < 2; i++) {
        Iron_FlowBinding b = iron_flow_binding_at(bindings, i);
        TEST_ASSERT_EQUAL_PTR(args[i], b.decl);
        TEST_ASSERT_EQUAL_INT(i, iron_flow_binding_index(bindings, b));
    }
}

/* `loop_exit` sees the edge on which a `while` condition was false, and
 * not a `break`: a client can learn what the condition says there. */
static void le_init(Iron_Flow *f, void *s) { (void)f; *(uint8_t *)s = 1; }
static void le_copy(Iron_Flow *f, void *d, const void *s) { (void)f; *(uint8_t *)d = *(const uint8_t *)s; }
static bool le_join(Iron_Flow *f, void *d, const void *s) {
    (void)f;
    uint8_t o = *(uint8_t *)d;
    *(uint8_t *)d |= *(const uint8_t *)s;
    return o != *(uint8_t *)d;
}
static void le_exit(Iron_Flow *f, void *s, Iron_Node *loop) {
    (void)f;
    TEST_ASSERT_EQUAL_INT(IRON_NODE_WHILE, loop->kind);
    *(uint8_t *)s = 0;
}
static uint8_t le_result;
static void le_done(Iron_Flow *f, const void *s) { (void)f; le_result = *(const uint8_t *)s; }

static uint8_t left_by_condition(const char *body) {
    char src[512];
    snprintf(src, sizeof(src), PRELUDE "func t(a: Int) {\n%s}\n", body);
    Iron_Program *p = parse(src);
    Iron_FlowClient c = { NULL, 1, le_init, le_copy, le_join, NULL, NULL, NULL, NULL, NULL,
                          le_done, le_exit, NULL };
    le_result = 2;
    TEST_ASSERT_TRUE(iron_flow_run(&c, func_named(p, "t"), &arena, NULL));
    return le_result;
}

void test_loop_exit_is_the_condition_edge_alone(void) {
    TEST_ASSERT_EQUAL_INT(0, left_by_condition("    while flag() {\n        note(1)\n    }\n"));
    TEST_ASSERT_EQUAL_INT(1, left_by_condition(
        "    while flag() {\n        if a > 1 {\n            break\n        }\n    }\n"));
    TEST_ASSERT_EQUAL_INT(1, left_by_condition(
        "    while flag() {\n        if a > 1 {\n            return\n        }\n    }\n"));
    /* `while true` is left only by `break`. */
    TEST_ASSERT_EQUAL_INT(1, left_by_condition("    while true {\n        break\n    }\n"));
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_binding_indices_follow_parameter_order);
    RUN_TEST(test_evaluation_order);
    RUN_TEST(test_literal_conditions_visit_only_reachable_bodies);
    RUN_TEST(test_negated_conditions_preserve_evaluation);
    RUN_TEST(test_assignment_reads_before_it_writes);
    RUN_TEST(test_defers_run_at_every_exit_last_first_before_locals);
    RUN_TEST(test_deferred_statements_know_how_their_scope_is_left);
    RUN_TEST(test_a_defer_not_yet_registered_does_not_run);
    RUN_TEST(test_break_and_continue_leave_the_scopes_of_the_loop_body);
    RUN_TEST(test_for_declares_its_variable_each_iteration);
    RUN_TEST(test_short_circuit_and_code_after_return);
    RUN_TEST(test_lambda_is_skipped_or_run_in_place);
    RUN_TEST(test_func_exit_is_told_once);
    RUN_TEST(test_definite_assignment_agrees_with_e0314);
    RUN_TEST(test_loop_state_is_the_fixed_point_and_reported_once);
    RUN_TEST(test_break_state_joins_the_loop_exit);
    RUN_TEST(test_continue_state_joins_the_loop_head);
    RUN_TEST(test_return_inside_nested_loops_and_inline_lambda);
    RUN_TEST(test_match_arms_bind_join_and_may_diverge);
    RUN_TEST(test_places);
    RUN_TEST(test_a_join_that_never_settles_is_an_error_not_a_hang);
    RUN_TEST(test_a_finite_loop_can_need_more_than_the_default_pass_limit);
    RUN_TEST(test_deeply_nested_loops_terminate);
    RUN_TEST(test_cancel_flag_stops_the_engine);
    RUN_TEST(test_full_expressions_end_after_their_statement);
    RUN_TEST(test_liveness_straight_line);
    RUN_TEST(test_liveness_across_loop_iterations_and_branches);
    RUN_TEST(test_liveness_drop_defer_and_closures);
    RUN_TEST(test_liveness_return_break_and_match_free_paths);
    RUN_TEST(test_loop_exit_is_the_condition_edge_alone);
    return UNITY_END();
}
