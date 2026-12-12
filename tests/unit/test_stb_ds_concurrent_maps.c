/* Concurrent creation of independent stb_ds hash maps (#1481).
 *
 * Every new hash map takes its seed from one process-wide generator in
 * src/vendor/stb_ds.h and advances it. Maps owned by different threads
 * share nothing else, so creating them concurrently must be race free:
 * the language server's analysis workers and the compiler's parallel
 * passes do exactly that (one scope, one interface table per document).
 *
 * The threads here own their maps outright. They start together, each
 * creates many string-keyed and integer-keyed maps, and each checks its
 * own contents. Under ThreadSanitizer (-DIRON_ENABLE_SANITIZERS=ON
 * -DIRON_SANITIZER=thread) an unsynchronised seed generator is reported
 * as a data race; in an ordinary build the test confirms that maps created under
 * contention behave like any other map, and that a growing map keeps
 * finding its keys.
 */

#include "unity.h"
#include "vendor/stb_ds.h"

#include "support/posix_test.h"
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>

void setUp(void)    {}
void tearDown(void) {}

#define WORKERS      8
#define ROUNDS       400
#define KEYS_PER_MAP 40   /* enough to grow the index several times */

typedef struct { char *key; int value; } str_entry_t;
typedef struct { int64_t key; int value; } int_entry_t;

static atomic_int s_go;

typedef struct {
    int id;
    int failures;
} worker_t;

static void *worker_run(void *arg) {
    worker_t *w = (worker_t *)arg;
    while (!atomic_load(&s_go)) { /* start together */ }

    for (int r = 0; r < ROUNDS; r++) {
        str_entry_t *sm = NULL;
        int_entry_t *im = NULL;
        sh_new_arena(sm);                 /* creates the index at once */
        shdefault(sm, -1);
        hmdefault(im, -1);                /* index is created on first put */

        char key[32];
        for (int k = 0; k < KEYS_PER_MAP; k++) {
            snprintf(key, sizeof key, "w%d_r%d_k%d", w->id, r, k);
            shput(sm, key, k);
            hmput(im, (int64_t)w->id * 1000003 + k, k);
        }
        if (shlen(sm) != KEYS_PER_MAP) w->failures++;
        if (hmlen(im) != KEYS_PER_MAP) w->failures++;
        for (int k = 0; k < KEYS_PER_MAP; k++) {
            snprintf(key, sizeof key, "w%d_r%d_k%d", w->id, r, k);
            if (shget(sm, key) != k) w->failures++;
            if (hmget(im, (int64_t)w->id * 1000003 + k) != k) w->failures++;
        }
        if (shget(sm, "absent") != -1) w->failures++;
        if (hmget(im, (int64_t)-7) != -1) w->failures++;

        shfree(sm);
        hmfree(im);
    }
    return NULL;
}

void test_threads_create_independent_maps_concurrently(void) {
    pthread_t ts[WORKERS];
    worker_t  ws[WORKERS];
    atomic_store(&s_go, 0);
    for (int i = 0; i < WORKERS; i++) {
        ws[i].id = i;
        ws[i].failures = 0;
        TEST_ASSERT_EQUAL_INT(0, pthread_create(&ts[i], NULL, worker_run, &ws[i]));
    }
    atomic_store(&s_go, 1);
    for (int i = 0; i < WORKERS; i++) {
        pthread_join(ts[i], NULL);
    }
    for (int i = 0; i < WORKERS; i++) {
        TEST_ASSERT_EQUAL_INT(0, ws[i].failures);
    }
}

/* Reseeding while other threads create maps is the same generator seen
 * from its other entry point. */
static void *reseed_run(void *arg) {
    (void)arg;
    while (!atomic_load(&s_go)) { }
    for (size_t i = 0; i < 2000; i++) {
        stbds_rand_seed((size_t)0x9e3779b9u + i);
    }
    return NULL;
}

void test_reseed_during_concurrent_creation(void) {
    pthread_t seeder;
    pthread_t ts[2];
    worker_t  ws[2];
    atomic_store(&s_go, 0);
    TEST_ASSERT_EQUAL_INT(0, pthread_create(&seeder, NULL, reseed_run, NULL));
    for (int i = 0; i < 2; i++) {
        ws[i].id = i;
        ws[i].failures = 0;
        TEST_ASSERT_EQUAL_INT(0, pthread_create(&ts[i], NULL, worker_run, &ws[i]));
    }
    atomic_store(&s_go, 1);
    pthread_join(seeder, NULL);
    for (int i = 0; i < 2; i++) {
        pthread_join(ts[i], NULL);
        TEST_ASSERT_EQUAL_INT(0, ws[i].failures);
    }
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_threads_create_independent_maps_concurrently);
    RUN_TEST(test_reseed_during_concurrent_creation);
    return UNITY_END();
}
