/* The switch between stacks of virtual tasks (runtime/iron_tasks_switch.h,
 * #3655), on every platform that has one, also where tasks are still threads:
 * two stacks that hand over to each other keep their registers, the lower
 * halves of the vector registers and their own rounding. */
#include "unity.h"
#include "runtime/iron_tasks_switch.h"

#include <fenv.h>
#include <stdlib.h>

void setUp(void) {}
void tearDown(void) {}

enum { STACK = 256 * 1024, TASKS = 5, ROUNDS = 2000 };

static void *s_main;
static struct { void *sp; char *stack; uint64_t sum; double real; int bad, rounds; } s_task[TASKS];

/* More values alive over the switch than a call may keep anywhere but in the
 * registers it has to give back and on the stack. */
static __attribute__((noinline)) uint64_t mixed(int me, uint64_t r, double *real) {
    uint64_t a = r + 1, b = r * 3, c = r ^ 5, d = r + 7, e = r * 11, f = r ^ 13, g = r + 17, h = r * 19;
    uint64_t i = r ^ 23, j = r + 29, k = r * 31;
    double p = (double)r + 0.5, q = (double)r * 2, s = (double)r - 3, t = (double)r / 4, u = (double)r + 5,
           v = (double)r * 6, w = (double)r - 7, x = (double)r + 8;
    __asm__ volatile("" : "+r"(a), "+r"(b), "+r"(c), "+r"(d), "+r"(e), "+r"(f));
    __asm__ volatile("" : "+r"(g), "+r"(h), "+r"(i), "+r"(j), "+r"(k));
    vt_switch(&s_task[me].sp, s_main);
    *real += p + q + s + t + u + v + w + x;
    return a + b + c + d + e + f + g + h + i + j + k;
}

static uint64_t want(uint64_t r) {
    return (r + 1) + r * 3 + (r ^ 5) + (r + 7) + r * 11 + (r ^ 13) + (r + 17) + r * 19 + (r ^ 23) + (r + 29) + r * 31;
}

static void body(void *arg) {
    int me = (int)(intptr_t)arg;
    /* (a stack that is not aligned stops the program here) */
    _Alignas(16) volatile char here[16] = { 0 };
    if ((uintptr_t)here % 16 != 0) s_task[me].bad++;
    fesetround(me % 2 ? FE_UPWARD : FE_TONEAREST);
    for (uint64_t r = 0; r < ROUNDS; r++) {
        s_task[me].sum += mixed(me, r + (uint64_t)me, &s_task[me].real);
        if (fegetround() != (me % 2 ? FE_UPWARD : FE_TONEAREST)) s_task[me].bad++;
        s_task[me].rounds++;
    }
    for (;;) vt_switch(&s_task[me].sp, s_main);
}

static void test_registers_and_rounding(void) {
    for (int i = 0; i < TASKS; i++) {
        s_task[i].stack = malloc(STACK);
        TEST_ASSERT_NOT_NULL(s_task[i].stack);
        uintptr_t top = ((uintptr_t)s_task[i].stack + STACK) & ~(uintptr_t)15;
        s_task[i].sp = vt_first_frame((void *)top, body, (void *)(intptr_t)i);
    }
    TEST_ASSERT_EQUAL(0, fesetround(FE_DOWNWARD));
    int wrong = 0;
    for (int r = 0; r < ROUNDS + 1; r++)
        for (int i = 0; i < TASKS; i++) {
            vt_switch(&s_main, s_task[i].sp);
            wrong += fegetround() != FE_DOWNWARD;
        }
    fesetround(FE_TONEAREST);
    TEST_ASSERT_EQUAL(0, wrong);
    for (int i = 0; i < TASKS; i++) {
        uint64_t sum = 0;
        double real = 0;
        for (uint64_t r = 0; r < ROUNDS; r++) {
            double n = (double)(r + (uint64_t)i);
            sum += want(r + (uint64_t)i);
            real += (n + 0.5) + n * 2 + (n - 3) + n / 4 + (n + 5) + n * 6 + (n - 7) + (n + 8);
        }
        TEST_ASSERT_EQUAL(ROUNDS, s_task[i].rounds);
        TEST_ASSERT_EQUAL(0, s_task[i].bad);
        TEST_ASSERT_TRUE(s_task[i].sum == sum);
        TEST_ASSERT_TRUE(s_task[i].real == real);      /* (exact: quarters below 2^53) */
        free(s_task[i].stack);
    }
}

static void test_clock_goes_on(void) {
    uint64_t from = vt_ticks();
    for (int i = 0; i < 100000; i++) vt_pause();
    TEST_ASSERT_TRUE(vt_ticks() > from);
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_registers_and_rounding);
    RUN_TEST(test_clock_goes_on);
    return UNITY_END();
}
