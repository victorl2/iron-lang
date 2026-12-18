/* test_unseen_code.c — every kind of node has a class in the one list of
 * places where code runs that the code around them cannot see into
 * (src/analyzer/unseen_code.c, #2219).
 *
 * The narrowing of a field path (#2080) and of a `var` parameter (#2219)
 * both end at those places. A kind of node added to the language without
 * a line in the list fails here: the checker treats it as running code
 * until it has one. The classes that run code are pinned below, so moving
 * a kind out of them is a change made on purpose, in two files;
 * tests/integration/unseen_code_places.py holds a program for each. */

#include "unity.h"
#include "analyzer/unseen_code.h"
#include "analyzer/types.h"
#include "parser/ast.h"

#include <stdio.h>
#include <string.h>

void setUp(void) {}
void tearDown(void) {}

static void test_every_kind_is_classified(void) {
    for (int k = 0; k < (int)IRON_NODE_COUNT; k++) {
        char msg[96];
        snprintf(msg, sizeof(msg), "node kind %d has no class in unseen_code.c", k);
        TEST_ASSERT_TRUE_MESSAGE(iron_unseen_code_of((Iron_NodeKind)k) != IRON_UNSEEN_UNCLASSIFIED,
                                 msg);
        TEST_ASSERT_NOT_NULL(iron_unseen_code_name((Iron_NodeKind)k));
    }
    /* Out of range: unclassified, which the checker takes for code. */
    TEST_ASSERT_EQUAL_INT(IRON_UNSEEN_UNCLASSIFIED, iron_unseen_code_of(IRON_NODE_COUNT));
    TEST_ASSERT_EQUAL_INT(IRON_UNSEEN_UNCLASSIFIED, iron_unseen_code_of((Iron_NodeKind)-1));
}

/* The kinds that run code, and how. */
static const struct { Iron_NodeKind kind; Iron_UnseenCode cls; } runs[] = {
    { IRON_NODE_CALL,           IRON_UNSEEN_ALWAYS },
    { IRON_NODE_METHOD_CALL,    IRON_UNSEEN_ALWAYS },
    { IRON_NODE_AWAIT,          IRON_UNSEEN_ALWAYS },
    { IRON_NODE_SLICE,          IRON_UNSEEN_ALWAYS },
    { IRON_NODE_HEAP,           IRON_UNSEEN_ALWAYS },
    { IRON_NODE_RC,             IRON_UNSEEN_ALWAYS },
    { IRON_NODE_WEAK_RC_NULL,   IRON_UNSEEN_ALWAYS },
    { IRON_NODE_COMPTIME,       IRON_UNSEEN_ALWAYS },
    { IRON_NODE_CONSTRUCT,      IRON_UNSEEN_ALWAYS },
    { IRON_NODE_ENUM_CONSTRUCT, IRON_UNSEEN_ALWAYS },
    { IRON_NODE_ARRAY_LIT,      IRON_UNSEEN_ALWAYS },
    { IRON_NODE_MATCH_EXPR,     IRON_UNSEEN_ALWAYS },
    { IRON_NODE_FREE,           IRON_UNSEEN_ALWAYS },
    { IRON_NODE_VAL_DECL,       IRON_UNSEEN_BY_VALUE },
    { IRON_NODE_VAR_DECL,       IRON_UNSEEN_BY_VALUE },
    { IRON_NODE_ASSIGN,         IRON_UNSEEN_BY_VALUE },
    { IRON_NODE_MATCH,          IRON_UNSEEN_BY_VALUE },
    { IRON_NODE_INTERP_STRING,  IRON_UNSEEN_BY_VALUE },
    { IRON_NODE_BINARY,         IRON_UNSEEN_BY_VALUE },
    { IRON_NODE_INDEX,          IRON_UNSEEN_BY_VALUE },
    { IRON_NODE_LAMBDA,         IRON_UNSEEN_LATER },
    { IRON_NODE_DEFER,          IRON_UNSEEN_LATER },
    { IRON_NODE_SPAWN,          IRON_UNSEEN_LATER },
    { IRON_NODE_WHILE,          IRON_UNSEEN_AGAIN },
    { IRON_NODE_FOR,            IRON_UNSEEN_AGAIN },
};

static void test_kinds_that_run_code(void) {
    int n = (int)(sizeof(runs) / sizeof(runs[0]));
    for (int i = 0; i < n; i++)
        TEST_ASSERT_EQUAL_INT(runs[i].cls, iron_unseen_code_of(runs[i].kind));
    /* And no other kind does. */
    int running = 0;
    for (int k = 0; k < (int)IRON_NODE_COUNT; k++) {
        Iron_UnseenCode c = iron_unseen_code_of((Iron_NodeKind)k);
        if (c != IRON_UNSEEN_NOT_CODE && c != IRON_UNSEEN_NOTHING) running++;
    }
    TEST_ASSERT_EQUAL_INT(n, running);
}

static void test_names(void) {
    TEST_ASSERT_EQUAL_STRING("this call", iron_unseen_code_name(IRON_NODE_CALL));
    TEST_ASSERT_EQUAL_STRING("this call", iron_unseen_code_name(IRON_NODE_METHOD_CALL));
    TEST_ASSERT_EQUAL_STRING("this assignment", iron_unseen_code_name(IRON_NODE_ASSIGN));
    TEST_ASSERT_EQUAL_STRING("this loop", iron_unseen_code_name(IRON_NODE_WHILE));
    TEST_ASSERT_EQUAL_STRING("this match", iron_unseen_code_name(IRON_NODE_MATCH));
    TEST_ASSERT_EQUAL_STRING("this statement", iron_unseen_code_name(IRON_NODE_FREE));
    TEST_ASSERT_EQUAL_STRING("this expression", iron_unseen_code_name(IRON_NODE_CONSTRUCT));
}

/* A kind of type is taken to have blocks unless it is listed as having
 * none: every kind that is not a number, Bool, String, null, Void or a
 * lane vector, or made of those, runs code. */
static void test_types(void) {
    for (int k = 0; k <= (int)IRON_TYPE_ERROR; k++) {
        Iron_Type t;
        memset(&t, 0, sizeof(t));
        t.kind = (Iron_TypeKind)k;
        bool plain = k <= (int)IRON_TYPE_STRING || k == (int)IRON_TYPE_NULL ||
                     k == (int)IRON_TYPE_VOID || k == (int)IRON_TYPE_SIMD ||
                     k == (int)IRON_TYPE_ERROR ||
                     k == (int)IRON_TYPE_TUPLE;   /* of no elements */
        TEST_ASSERT_EQUAL_INT(plain, iron_type_runs_no_user_code(&t));
    }
    TEST_ASSERT_FALSE(iron_type_runs_no_user_code(NULL));
    /* An optional and a list are what they hold. */
    Iron_Type num, obj, opt, list;
    memset(&num, 0, sizeof(num));
    memset(&obj, 0, sizeof(obj));
    memset(&opt, 0, sizeof(opt));
    memset(&list, 0, sizeof(list));
    num.kind = IRON_TYPE_INT;
    obj.kind = IRON_TYPE_OBJECT;
    opt.kind = IRON_TYPE_NULLABLE;
    list.kind = IRON_TYPE_ARRAY;
    opt.nullable.inner = &num;
    list.array.elem = &opt;
    TEST_ASSERT_TRUE(iron_type_runs_no_user_code(&opt));
    TEST_ASSERT_TRUE(iron_type_runs_no_user_code(&list));
    opt.nullable.inner = &obj;
    TEST_ASSERT_FALSE(iron_type_runs_no_user_code(&opt));
    TEST_ASSERT_FALSE(iron_type_runs_no_user_code(&list));
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_every_kind_is_classified);
    RUN_TEST(test_kinds_that_run_code);
    RUN_TEST(test_names);
    RUN_TEST(test_types);
    return UNITY_END();
}
