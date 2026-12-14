/* The method index (#1158, #1165): lists in declaration order, appended
 * declarations picked up by sync, and a shorter list indexed again. The
 * object index (#1172): the first object of a name, patches left out. */
#include "unity.h"
#include "analyzer/method_index.h"

#include <string.h>

static Iron_MethodDecl methods[8];
static Iron_ObjectDecl objects[6];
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

static void test_object_index_first_object_not_patch(void) {
    Iron_Node *ds[6];
    ds[0] = (Iron_Node *)object(2, "B", "B", true, NULL, 0);   /* a patch of B first */
    ds[1] = (Iron_Node *)method(0, "B", "f", false);
    ds[2] = NULL;
    ds[3] = (Iron_Node *)object(3, "B", NULL, false, NULL, 0);
    ds[4] = (Iron_Node *)object(4, "B", NULL, false, NULL, 0);  /* a second B */
    ds[5] = (Iron_Node *)object(5, "C", NULL, false, NULL, 0);

    Iron_ObjectIndex *ix = iron_object_index_new(ds, 3);
    TEST_ASSERT_NULL(iron_object_index_find(ix, "B"));
    iron_object_index_sync(ix, ds, 5);
    TEST_ASSERT_EQUAL_PTR(&objects[3], iron_object_index_find(ix, "B"));
    TEST_ASSERT_NULL(iron_object_index_find(ix, "C"));
    iron_object_index_sync(ix, ds, 6);
    TEST_ASSERT_EQUAL_PTR(&objects[3], iron_object_index_find(ix, "B"));
    TEST_ASSERT_EQUAL_PTR(&objects[5], iron_object_index_find(ix, "C"));
    TEST_ASSERT_NULL(iron_object_index_find(ix, "f"));
    TEST_ASSERT_NULL(iron_object_index_find(ix, NULL));

    /* A shorter list is indexed again. */
    iron_object_index_sync(ix, ds + 4, 2);
    TEST_ASSERT_EQUAL_PTR(&objects[4], iron_object_index_find(ix, "B"));
    iron_object_index_free(ix);
}

/* An interface method with no tier may change its receiver when some
 * implementation is neither `readonly` nor `pure`, or when there is none
 * (#1829). A patch implements for its target. */
static void test_iface_may_mutate_reads_every_implementation(void) {
    static const char *shape[] = { "Shape" };
    Iron_Node *ds[6];
    ds[0] = (Iron_Node *)object(2, "Sq", NULL, false, shape, 1);
    ds[1] = (Iron_Node *)method(0, "Sq", "area", false);
    ds[2] = (Iron_Node *)object(3, "DotShape", "Dot", true, shape, 1);
    ds[3] = (Iron_Node *)method(1, "Dot", "area", false);
    ds[4] = (Iron_Node *)method(2, "Dot", "grow", false);
    methods[0].is_readonly = true;
    methods[1].is_pure = true;
    Iron_MethodIndex *ix = iron_method_index_new(ds, 5);
    TEST_ASSERT_FALSE(iron_method_index_iface_may_mutate(ix, "Shape", "area"));
    /* one implementation with no tier */
    TEST_ASSERT_TRUE(iron_method_index_iface_may_mutate(ix, "Shape", "grow"));
    /* no implementation of the method, and no implementor at all */
    TEST_ASSERT_TRUE(iron_method_index_iface_may_mutate(ix, "Shape", "missing"));
    TEST_ASSERT_TRUE(iron_method_index_iface_may_mutate(ix, "Other", "area"));
    methods[1].is_pure = false;
    TEST_ASSERT_TRUE(iron_method_index_iface_may_mutate(ix, "Shape", "area"));
    iron_method_index_free(ix);
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_lists_keep_declaration_order);
    RUN_TEST(test_sync_adds_appended_and_reindexes_shorter);
    RUN_TEST(test_object_index_first_object_not_patch);
    RUN_TEST(test_iface_may_mutate_reads_every_implementation);
    return UNITY_END();
}
