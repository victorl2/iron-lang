/* Required borrow-analysis storage follows the compiler's fatal OOM convention. */
#include "unity.h"
#include "analyzer/borrow.h"
#include "analyzer/borrow_loans.h"
#include "analyzer/borrow_flow.h"
#include "hir/stdlib_origin.h"

#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

void setUp(void) {}
void tearDown(void) {}

static void expect_oom(void (*operation)(void)) {
    pid_t pid = fork();
    TEST_ASSERT_TRUE(pid >= 0);
    if (pid == 0) {
        operation();
        _exit(0);
    }
    int status;
    TEST_ASSERT_EQUAL_INT(pid, waitpid(pid, &status, 0));
    TEST_ASSERT_TRUE(WIFSIGNALED(status));
    TEST_ASSERT_EQUAL_INT(SIGABRT, WTERMSIG(status));
}

static void oversized_matrix(void) {
    /* The matrix alone fits; the two dangling-row masks cross SIZE_MAX. */
    iron_loan_state_bytes(SIZE_MAX / sizeof(uint64_t), 1, 1);
}

static void matrix_over_4g(void) {
    size_t bytes = iron_loan_state_bytes(262144, 4096, 4096);
    TEST_ASSERT_EQUAL_UINT64(UINT64_C(8590000128), bytes);
}

static void test_loan_matrix_size(void) {
    TEST_ASSERT_EQUAL_UINT(56, iron_loan_state_bytes(5, 1, 1));
    expect_oom(oversized_matrix);
    if (SIZE_MAX == UINT32_MAX) expect_oom(matrix_over_4g);
    else matrix_over_4g();
}

static void empty_result_arena(void) {
    Iron_Arena empty = {0};
    iron_borrow_check(NULL, &empty, NULL, NULL);
}

static void empty_summary_arena(void) {
    Iron_Arena empty = {0};
    Iron_FuncDecl fn = { .kind = IRON_NODE_FUNC_DECL };
    iron_borrow_summary_default((Iron_Node *)&fn, &empty);
}

static void empty_bindings_arena(void) {
    Iron_Arena empty = {0};
    Iron_FuncDecl fn = { .kind = IRON_NODE_FUNC_DECL };
    iron_flow_bindings((Iron_Node *)&fn, &empty);
}

static void test_required_result_and_summary(void) {
    expect_oom(empty_bindings_arena);
    expect_oom(empty_result_arena);
    expect_oom(empty_summary_arena);
}

static void exhausted_stub_units(void) {
    Iron_ObjectDecl object = { .kind = IRON_NODE_OBJECT_DECL, .name = "Resource" };
    object.span.filename = "resource.iron-stub";
    iron_stub_borrow_version_set(object.span.filename, 1);
    Iron_FuncDecl fn = { .kind = IRON_NODE_FUNC_DECL };
    Iron_Node *decls[] = { (Iron_Node *)&object, (Iron_Node *)&fn };
    Iron_Program program = { .decls = decls, .decl_count = 2 };
    Iron_BorrowFunc unit = { .decl = (Iron_Node *)&fn };
    Iron_BorrowResult result = { .funcs = &unit, .count = 1 };
    Iron_Arena empty = {0};
    iron_borrow_reach(&program, &result, &empty, NULL, NULL);
}

static void test_required_library_block_units(void) {
    expect_oom(exhausted_stub_units);
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_loan_matrix_size);
    RUN_TEST(test_required_result_and_summary);
    RUN_TEST(test_required_library_block_units);
    return UNITY_END();
}
