/* The method index (#1158, #1165): lists in declaration order, appended
 * declarations picked up by sync, and a shorter list indexed again. */
#include "unity.h"
#include "analyzer/method_index.h"

#include <string.h>

static Iron_MethodDecl methods[8];
static Iron_ObjectDecl objects[4];
static Iron_Node *decls[12];

static Iron_MethodDecl *method(int i, const char *type_name, const char *name, bool is_init) {
    Iron_MethodDecl *md = &methods[i];
    memset(md, 0, sizeof(*md));
    md->kind = IRON_NODE_METHOD_DECL;
    md->type_name = type_name;
    md->method_name = name;
    md->is_init = is_init;
    return md;
}

static Iron_ObjectDecl *object(int i, const char *name, const char *target, bool is_patch,
                               const char **impls, int impl_count) {
    Iron_ObjectDecl *od = &objects[i];
    memset(od, 0, sizeof(*od));
    od->kind = IRON_NODE_OBJECT_DECL;
    od->name = name;
    od->target_type_name = target;
    od->is_patch = is_patch;
    od->implements_names = impls;
    od->implements_count = impl_count;
    return od;
}

static const char *shape_twice[] = { "Shape", "Shape" };

void setUp(void) {
    decls[0] = (Iron_Node *)object(0, "A", NULL, false, shape_twice, 2);
    decls[1] = (Iron_Node *)method(0, "A", "f", false);
    decls[2] = (Iron_Node *)method(1, "B", "f", false);
    decls[3] = (Iron_Node *)method(2, "A", "g", false);
    decls[4] = (Iron_Node *)method(3, "A", "f", false);
    decls[5] = NULL;
    decls[6] = (Iron_Node *)method(4, "A", "init", true);
    decls[7] = (Iron_Node *)object(1, "A", "A", true, NULL, 0);
    decls[8] = (Iron_Node *)method(5, NULL, "h", false);
    decls[9] = (Iron_Node *)method(6, "A", "h", false);
}

void tearDown(void) {}

static void test_lists_keep_declaration_order(void) {
    Iron_MethodIndex *ix = iron_method_index_new(decls, 9);
    int n = 0;
    Iron_MethodDecl **fs = iron_method_index_methods(ix, "A", "f", &n);
    TEST_ASSERT_EQUAL_INT(2, n);
    TEST_ASSERT_EQUAL_PTR(&methods[0], fs[0]);
    TEST_ASSERT_EQUAL_PTR(&methods[3], fs[1]);
    TEST_ASSERT_EQUAL_PTR(&methods[0], iron_method_index_find(ix, "A", "f", &n));
    TEST_ASSERT_EQUAL_INT(2, n);
    TEST_ASSERT_NULL(iron_method_index_find(ix, "A", "missing", &n));
    TEST_ASSERT_EQUAL_INT(0, n);

    Iron_MethodDecl **as = iron_method_index_type_methods(ix, "A", &n);
    TEST_ASSERT_EQUAL_INT(4, n);
    TEST_ASSERT_EQUAL_PTR(&methods[0], as[0]);
    TEST_ASSERT_EQUAL_PTR(&methods[2], as[1]);
    TEST_ASSERT_EQUAL_PTR(&methods[3], as[2]);
    TEST_ASSERT_EQUAL_PTR(&methods[4], as[3]);

    Iron_MethodDecl **inits = iron_method_index_inits(ix, "A", &n);
    TEST_ASSERT_EQUAL_INT(1, n);
    TEST_ASSERT_EQUAL_PTR(&methods[4], inits[0]);

    Iron_ObjectDecl **ps = iron_method_index_patches(ix, "A", &n);
    TEST_ASSERT_EQUAL_INT(1, n);
    TEST_ASSERT_EQUAL_PTR(&objects[1], ps[0]);

    /* An impl list that names the interface twice lists the object once. */
    Iron_ObjectDecl **is = iron_method_index_implementors(ix, "Shape", &n);
    TEST_ASSERT_EQUAL_INT(1, n);
    TEST_ASSERT_EQUAL_PTR(&objects[0], is[0]);

    TEST_ASSERT_NULL(iron_method_index_methods(ix, NULL, "f", &n));
    TEST_ASSERT_EQUAL_INT(0, n);
    iron_method_index_free(ix);
}

static void test_sync_adds_appended_and_reindexes_shorter(void) {
    Iron_MethodIndex *ix = iron_method_index_new(decls, 9);
    int n = 0;
    TEST_ASSERT_NULL(iron_method_index_find(ix, "A", "h", &n));
    iron_method_index_sync(ix, decls, 10);
    TEST_ASSERT_EQUAL_PTR(&methods[6], iron_method_index_find(ix, "A", "h", &n));
    TEST_ASSERT_EQUAL_INT(1, n);
    iron_method_index_type_methods(ix, "A", &n);
    TEST_ASSERT_EQUAL_INT(5, n);

    iron_method_index_sync(ix, decls, 3);
    iron_method_index_find(ix, "A", "f", &n);
    TEST_ASSERT_EQUAL_INT(1, n);
    TEST_ASSERT_NULL(iron_method_index_find(ix, "A", "h", NULL));
    TEST_ASSERT_NULL(iron_method_index_patches(ix, "A", &n));
    iron_method_index_free(ix);
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_lists_keep_declaration_order);
    RUN_TEST(test_sync_adds_appended_and_reindexes_shorter);
    return UNITY_END();
}
