/* Summaries of the built-in methods (#969): the table is well-formed and
 * says what the structural methods do. */
#include "unity.h"

#include "analyzer/borrow_builtins.h"
#include "analyzer/intrinsics.h"

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

void setUp(void) {}
void tearDown(void) {}

static const char *summary_of(Iron_BorrowBuiltinRecv recv, const char *method) {
    const Iron_BorrowBuiltin *b = iron_borrow_builtin(recv, method);
    return b ? b->summary : "none";
}

static void test_list_methods(void) {
    TEST_ASSERT_EQUAL_STRING("value>self, restructures(self)",
                             summary_of(IRON_BORROW_BUILTIN_LIST, "push"));
    TEST_ASSERT_EQUAL_STRING("value>self, restructures(self)",
                             summary_of(IRON_BORROW_BUILTIN_LIST, "insert"));
    TEST_ASSERT_EQUAL_STRING("self>result, restructures(self)",
                             summary_of(IRON_BORROW_BUILTIN_LIST, "pop"));
    TEST_ASSERT_EQUAL_STRING("restructures(self)", summary_of(IRON_BORROW_BUILTIN_LIST, "clear"));
    TEST_ASSERT_EQUAL_STRING("&self>result", summary_of(IRON_BORROW_BUILTIN_LIST, "view"));
    /* Writing an element in place is not a structural change. */
    TEST_ASSERT_EQUAL_STRING("value>self", summary_of(IRON_BORROW_BUILTIN_LIST, "set"));
    /* Neither is reordering, and reading keeps nothing. */
    TEST_ASSERT_EQUAL_STRING("none", summary_of(IRON_BORROW_BUILTIN_LIST, "sort"));
    TEST_ASSERT_EQUAL_STRING("none", summary_of(IRON_BORROW_BUILTIN_LIST, "reverse"));
    TEST_ASSERT_EQUAL_STRING("none", summary_of(IRON_BORROW_BUILTIN_LIST, "len"));
    TEST_ASSERT_EQUAL_STRING("none", summary_of(IRON_BORROW_BUILTIN_LIST, "contains"));
}

static void test_map_set_and_views(void) {
    TEST_ASSERT_EQUAL_STRING("key>self, value>self, restructures(self)",
                             summary_of(IRON_BORROW_BUILTIN_MAP, "put"));
    TEST_ASSERT_EQUAL_STRING("self>result, default>result",
                             summary_of(IRON_BORROW_BUILTIN_MAP, "get_or"));
    /* find hands out a copy of the value, as get does (#1874). */
    TEST_ASSERT_EQUAL_STRING("self>result", summary_of(IRON_BORROW_BUILTIN_MAP, "find"));
    TEST_ASSERT_EQUAL_STRING("none", summary_of(IRON_BORROW_BUILTIN_MAP, "has"));
    TEST_ASSERT_EQUAL_STRING("item>self, restructures(self)",
                             summary_of(IRON_BORROW_BUILTIN_SET, "add"));
    TEST_ASSERT_EQUAL_STRING("&self>result", summary_of(IRON_BORROW_BUILTIN_STRING, "bytes"));
    TEST_ASSERT_EQUAL_STRING("self>result", summary_of(IRON_BORROW_BUILTIN_VIEW, "slice"));
    TEST_ASSERT_EQUAL_STRING("src>self", summary_of(IRON_BORROW_BUILTIN_VIEW, "copy_from"));
    TEST_ASSERT_EQUAL_STRING("none", summary_of(IRON_BORROW_BUILTIN_VIEW, "len"));
    TEST_ASSERT_EQUAL_STRING("&self>result, restructures(self)",
                             summary_of(IRON_BORROW_BUILTIN_STRING_BUILDER, "spare"));
    TEST_ASSERT_EQUAL_STRING("none", summary_of(IRON_BORROW_BUILTIN_STRING_BUILDER, "commit"));
    /* The receiver matters: a list has no put(). */
    TEST_ASSERT_NULL(iron_borrow_builtin(IRON_BORROW_BUILTIN_LIST, "put"));
    TEST_ASSERT_NULL(iron_borrow_builtin(IRON_BORROW_BUILTIN_LIST, NULL));
}

/* `name` is `self`, `result` or one of the comma-separated `params`. */
static bool names_param(const char *params, const char *name, size_t len) {
    if (len == 4 && (memcmp(name, "self", 4) == 0)) return true;
    if (len == 6 && (memcmp(name, "result", 6) == 0)) return true;
    for (const char *p = params; *p;) {
        while (*p == ' ' || *p == ',') p++;
        const char *e = p;
        while (*e && *e != ',') e++;
        if ((size_t)(e - p) == len && memcmp(p, name, len) == 0) return true;
        p = e;
    }
    return false;
}

static void test_table_is_well_formed(void) {
    int count = 0;
    const Iron_BorrowBuiltin *all = iron_borrow_builtins(&count);
    TEST_ASSERT_EQUAL_INT(46, count);
    for (int i = 0; i < count; i++) {
        const Iron_BorrowBuiltin *b = &all[i];
        TEST_ASSERT_TRUE(b->recv < IRON_BORROW_BUILTIN_RECV_COUNT);
        TEST_ASSERT_NOT_NULL(b->method);
        TEST_ASSERT_NOT_NULL(b->params);
        TEST_ASSERT_TRUE_MESSAGE(b->summary && *b->summary && strcmp(b->summary, "none") != 0,
                                 b->method);
        /* One entry per (receiver, method). */
        TEST_ASSERT_EQUAL_PTR_MESSAGE(b, iron_borrow_builtin(b->recv, b->method), b->method);
        /* Every name an item mentions is self, result or a parameter. */
        for (const char *p = b->summary; *p;) {
            if ((*p >= 'a' && *p <= 'z') || *p == '_') {
                const char *e = p;
                while ((*e >= 'a' && *e <= 'z') || *e == '_' || (*e >= '0' && *e <= '9')) e++;
                size_t len = (size_t)(e - p);
                bool keyword = (len == 12 && memcmp(p, "restructures", 12) == 0);
                TEST_ASSERT_TRUE_MESSAGE(keyword || names_param(b->params, p, len), b->summary);
                p = e;
            } else {
                p++;
            }
        }
    }
}

/* Every built-in method is a read or a change of what it is called on, by
 * one table (#2323: `view_mut`, `spare`, `commit` and `free` of a list were
 * in no list, so a parallel `for` and a task wrote an outer list through
 * them; #2453: each rule had a list of its own). The names are those of the
 * summaries above and of the intrinsics; the type checker asks the table
 * itself. What each method does when it is run is in
 * tests/integration/receiver_writes_matrix.py. */
static void classified_as(Iron_BorrowBuiltinRecv recv, const char *m) {
    TEST_ASSERT_TRUE_MESSAGE(iron_builtin_method_use(recv, m) != IRON_RECEIVER_UNKNOWN, m);
}

static void classified(const char *m) { classified_as(IRON_BORROW_BUILTIN_LIST, m); }

static void test_every_method_is_classified(void) {
    int count = 0;
    const Iron_BorrowBuiltin *all = iron_borrow_builtins(&count);
    for (int i = 0; i < count; i++) {
        Iron_BorrowBuiltinRecv recv = all[i].recv;
        if (recv != IRON_BORROW_BUILTIN_LIST && recv != IRON_BORROW_BUILTIN_MAP &&
            recv != IRON_BORROW_BUILTIN_SET && recv != IRON_BORROW_BUILTIN_STRING_BUILDER)
            continue;
        classified_as(recv, all[i].method);
        /* What moves or removes elements, or stores into it, changes it. */
        if (strstr(all[i].summary, "restructures(self)") || strstr(all[i].summary, ">self"))
            TEST_ASSERT_EQUAL_INT_MESSAGE(IRON_RECEIVER_CHANGED,
                                          iron_builtin_method_use(recv, all[i].method), all[i].method);
    }
    int builders = 0;
    for (size_t i = 0; i < sizeof(iron_intrinsic_table) / sizeof(iron_intrinsic_table[0]); i++) {
        if (!(iron_intrinsic_table[i].recv & IRON_INTR_RECV_SB) ||
            (iron_intrinsic_table[i].recv & IRON_INTR_RECV_STATIC))
            continue;
        builders++;
        classified_as(IRON_BORROW_BUILTIN_STRING_BUILDER, iron_intrinsic_table[i].name);
    }
    TEST_ASSERT_EQUAL_INT(12, builders);
    /* One entry per (receiver, method). */
    int methods = 0;
    const Iron_BuiltinMethod *table = iron_builtin_methods(&methods);
    TEST_ASSERT_TRUE(methods > 50);
    for (int i = 0; i < methods; i++)
        for (int k = 0; k < i; k++)
            TEST_ASSERT_FALSE_MESSAGE(table[i].recv == table[k].recv &&
                                          strcmp(table[i].method, table[k].method) == 0,
                                      table[i].method);
    TEST_ASSERT_EQUAL_INT(IRON_RECEIVER_UNKNOWN, iron_builtin_method_use(IRON_BORROW_BUILTIN_MAP, "push"));
    TEST_ASSERT_EQUAL_INT(IRON_RECEIVER_UNKNOWN, iron_builtin_method_use(IRON_BORROW_BUILTIN_MAP, NULL));
}

static void test_list_methods_read_or_change(void) {
    int count = 0, lists = 0;
    const Iron_BorrowBuiltin *all = iron_borrow_builtins(&count);
    for (int i = 0; i < count; i++) {
        if (all[i].recv != IRON_BORROW_BUILTIN_LIST) continue;
        lists++;
        classified(all[i].method);
        /* What moves or removes elements, or stores into the list, changes it. */
        if (strstr(all[i].summary, "restructures(self)") || strstr(all[i].summary, ">self"))
            TEST_ASSERT_TRUE_MESSAGE(iron_list_method_changes(all[i].method), all[i].method);
    }
    TEST_ASSERT_EQUAL_INT(14, lists);
    int intrinsics = 0;
    for (size_t i = 0; i < sizeof(iron_intrinsic_table) / sizeof(iron_intrinsic_table[0]); i++) {
        if (!(iron_intrinsic_table[i].recv & IRON_INTR_RECV_LIST)) continue;
        intrinsics++;
        classified(iron_intrinsic_table[i].name);
    }
    TEST_ASSERT_EQUAL_INT(4, intrinsics);
    static const char *const typed[] = { "len", "push", "set", "free", "sort", "reverse",
                                         "insert", "clear", "get", "pop", "remove", "contains",
                                         "copy", "take", "get_unchecked", "set_unchecked" };
    for (size_t i = 0; i < sizeof(typed) / sizeof(typed[0]); i++) classified(typed[i]);
    static const char *const changes[] = { "push", "pop", "set", "set_unchecked", "insert",
                                           "remove", "clear", "reverse", "sort", "sort_by", "take",
                                           "view_mut", "spare", "commit", "free" };
    for (size_t i = 0; i < sizeof(changes) / sizeof(changes[0]); i++)
        TEST_ASSERT_TRUE_MESSAGE(iron_list_method_changes(changes[i]), changes[i]);
    static const char *const reads[] = { "len", "get", "get_unchecked", "contains", "copy", "view" };
    for (size_t i = 0; i < sizeof(reads) / sizeof(reads[0]); i++)
        TEST_ASSERT_FALSE_MESSAGE(iron_list_method_changes(reads[i]), reads[i]);
    static const char *const stores[] = { "push", "insert", "set", "set_unchecked" };
    for (size_t i = 0; i < sizeof(stores) / sizeof(stores[0]); i++)
        TEST_ASSERT_TRUE_MESSAGE(iron_list_method_stores(stores[i]), stores[i]);
    /* A map's put() is no method of a list. */
    static const char *const keeps_nothing[] = { "put", "get", "take", "sort", "free", "spare" };
    for (size_t i = 0; i < sizeof(keeps_nothing) / sizeof(keeps_nothing[0]); i++)
        TEST_ASSERT_FALSE_MESSAGE(iron_list_method_stores(keeps_nothing[i]), keeps_nothing[i]);
    TEST_ASSERT_FALSE(iron_list_method_stores(NULL));
    TEST_ASSERT_FALSE(iron_list_method_changes(NULL));
    TEST_ASSERT_FALSE(iron_list_method_changes("map"));
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_list_methods);
    RUN_TEST(test_map_set_and_views);
    RUN_TEST(test_table_is_well_formed);
    RUN_TEST(test_every_method_is_classified);
    RUN_TEST(test_list_methods_read_or_change);
    return UNITY_END();
}
