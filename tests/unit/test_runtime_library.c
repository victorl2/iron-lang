/* The runtime helper for a library loaded at run time (#1455): binding a
 * table of exports, the call guard and close, against a fake loader. This
 * executable supplies iron_os.c in place of its archive member, with the
 * three OS hooks replaced (IRON_LIBRARY_TEST_LOADER). The real Windows
 * loader is exercised by the stand-in broker under Wine
 * (tests/windows/broker). Ordering between threads uses atomics and joins
 * only: no sleeps and no clocks. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#define IRON_LIBRARY_TEST_LOADER 1
#include "../../src/runtime/iron_os.c"

#include <pthread.h>
#include <sched.h>

/* ── The fake loader ── */
static atomic_int fake_mapped;           /* the fake library is loaded */
static atomic_int fake_loads, fake_unloads;
static atomic_long fake_calls_unmapped;  /* calls that ran while not loaded: must stay 0 */
static atomic_long fake_calls_ok;
static int fake_fail_load;               /* LoadLibraryW fails with this code */
static int fake_bad_path;
static int fake_fail_unload;
static const char *fake_missing[4];      /* names the fake does not export */

static int fake_module_token;

static int fake_call(int x) {
    if (!atomic_load(&fake_mapped)) atomic_fetch_add(&fake_calls_unmapped, 1);
    else atomic_fetch_add(&fake_calls_ok, 1);
    return x + 1;
}
static int fake_other(int x) { return fake_call(x) * 2; }

static void *library_os_load(const char *utf8_path, int *status, unsigned long *code) {
    (void)utf8_path;
    if (fake_bad_path) { *code = 1113; *status = IRON_LIBRARY_BAD_PATH; return NULL; }
    if (fake_fail_load) { *code = (unsigned long)fake_fail_load; *status = IRON_LIBRARY_NOT_LOADED; return NULL; }
    if (atomic_load(&fake_mapped)) { fprintf(stderr, "fake: loaded twice\n"); abort(); }
    atomic_store(&fake_mapped, 1);
    atomic_fetch_add(&fake_loads, 1);
    return &fake_module_token;
}
static void *library_os_symbol(void *module, const char *name, unsigned long *code) {
    if (module != &fake_module_token || !atomic_load(&fake_mapped)) abort();
    for (int i = 0; i < 4; i++) {
        const char *m = fake_missing[i];
        if (!m) continue;
        size_t n = strlen(m);
        bool hit = n && m[n - 1] == '*' ? strncmp(m, name, n - 1) == 0 : strcmp(m, name) == 0;
        if (hit) { *code = 127; return NULL; }
    }
    if (strcmp(name, "Other") == 0) return (void *)fake_other;
    return (void *)fake_call;
}
static bool library_os_unload(void *module, unsigned long *code) {
    if (module != &fake_module_token || !atomic_load(&fake_mapped)) abort();
    atomic_store(&fake_mapped, 0);
    atomic_fetch_add(&fake_unloads, 1);
    if (fake_fail_unload) { *code = 5; return false; }
    return true;
}

/* ── The adapter's side ── */
typedef int (*CallFn)(int);
static CallFn g_call, g_other, g_third;
static const Iron_LibraryExport g_exports[] = {
    IRON_LIBRARY_EXPORT("Call", g_call),
    IRON_LIBRARY_EXPORT("Other", g_other),
    IRON_LIBRARY_EXPORT("Third", g_third),
};
#define NEXPORTS (sizeof g_exports / sizeof g_exports[0])

static Iron_Library g_lib;

static int failures;
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)
#define CHECK_TEXT(want) do { const char *got_ = iron_library_error(&g_lib); \
    if (strcmp(got_, (want)) != 0) { fprintf(stderr, "%s:%d: text\n  got:  %s\n  want: %s\n", __FILE__, __LINE__, got_, (want)); failures++; } } while (0)

static void reset_fake(void) {
    fake_fail_load = fake_bad_path = fake_fail_unload = 0;
    memset(fake_missing, 0, sizeof fake_missing);
}
static bool slots_null(void) { return !g_call && !g_other && !g_third; }
static int open_lib(void) { return iron_library_open(&g_lib, "fake.dll", g_exports, NEXPORTS); }

static void test_never_opened(void) {
    CHECK(!iron_library_enter(&g_lib));
    CHECK(iron_library_close(&g_lib) == IRON_LIBRARY_NOT_OPEN);
    CHECK(strcmp(iron_library_error(&g_lib), "") == 0);
}

static void test_load_fails(void) {
    reset_fake();
    fake_fail_load = 126;
    CHECK(open_lib() == IRON_LIBRARY_NOT_LOADED);
    CHECK_TEXT("cannot load fake.dll (Windows error 126)");
    CHECK(slots_null());
    CHECK(!iron_library_enter(&g_lib));
    CHECK(iron_library_close(&g_lib) == IRON_LIBRARY_NOT_OPEN);
    fake_fail_load = 0;
    fake_bad_path = 1;
    CHECK(open_lib() == IRON_LIBRARY_BAD_PATH);
    CHECK_TEXT("the library path is not valid UTF-8");
    reset_fake();
    CHECK(open_lib() == IRON_LIBRARY_OK);
    CHECK_TEXT("");
    CHECK(g_call && g_other && g_third && g_other(1) == 4);
    CHECK(iron_library_close(&g_lib) == IRON_LIBRARY_OK);
    CHECK(slots_null());
}

static void test_missing_exports(void) {
    reset_fake();
    int unloads = atomic_load(&fake_unloads);
    fake_missing[0] = "Other";
    CHECK(open_lib() == IRON_LIBRARY_NO_EXPORT);
    CHECK_TEXT("the library has no export Other (Windows error 127)");
    CHECK(slots_null());          /* Call and Third resolved, and are still null */
    CHECK(!atomic_load(&fake_mapped));
    CHECK(atomic_load(&fake_unloads) == unloads + 1);
    CHECK(!iron_library_enter(&g_lib));

    fake_missing[1] = "Third";
    fake_missing[0] = "Call";
    CHECK(open_lib() == IRON_LIBRARY_NO_EXPORT);
    CHECK_TEXT("the library has no exports Call, Third (Windows error 127)");
    CHECK(slots_null());
    CHECK(!atomic_load(&fake_mapped));

    /* A long table that does not fit the text ends with a count. */
    enum { MANY = 40 };
    static char names[MANY][24];
    static CallFn slots[MANY];
    static Iron_LibraryExport many[MANY];
    for (int i = 0; i < MANY; i++) {
        snprintf(names[i], sizeof names[i], "MissingExportNumber%02d", i);
        many[i].name = names[i];
        many[i].slot = &slots[i];
    }
    many[0].name = "Call";
    reset_fake();
    fake_missing[0] = "Missing*";             /* every name with this prefix is absent */
    static Iron_Library big;
    int rc = iron_library_open(&big, "fake.dll", many, MANY);
    fake_missing[0] = NULL;
    CHECK(rc == IRON_LIBRARY_NO_EXPORT);
    const char *t = iron_library_error(&big);
    static const char want[] = "the library has no exports MissingExportNumber01, MissingExportNumber02, ";
    CHECK(strncmp(t, want, sizeof want - 1) == 0);
    CHECK(strstr(t, " more (Windows error 127)") != NULL);
    CHECK(strlen(t) < 240);
    for (int i = 0; i < MANY; i++) CHECK(slots[i] == NULL);
    CHECK(!atomic_load(&fake_mapped));

    /* A first missing name too long for the text is shown cut short, and
     * the others are counted. */
    static char longname[300];
    memset(longname, 'L', sizeof longname - 1);
    memcpy(longname, "Missing", 7);
    static CallFn a, b;
    static Iron_LibraryExport two[2];
    two[0].name = longname; two[0].slot = &a;
    two[1].name = "MissingToo"; two[1].slot = &b;
    static Iron_Library lib2;
    fake_missing[0] = "Missing*";
    CHECK(iron_library_open(&lib2, "fake.dll", two, 2) == IRON_LIBRARY_NO_EXPORT);
    fake_missing[0] = NULL;
    t = iron_library_error(&lib2);
    CHECK(strncmp(t, "the library has no exports MissingLLL", 37) == 0);
    CHECK(strstr(t, "... and 1 more (Windows error 127)") != NULL);
    CHECK(strlen(t) < 240);

    /* A table entry without a name is missing, not a crash. */
    static Iron_LibraryExport unnamed[1];
    unnamed[0].name = NULL; unnamed[0].slot = &a;
    CHECK(iron_library_open(&lib2, "fake.dll", unnamed, 1) == IRON_LIBRARY_NO_EXPORT);
    CHECK(strcmp(iron_library_error(&lib2), "the library has no export (null) (Windows error 0)") == 0);
    CHECK(!atomic_load(&fake_mapped));
}

static void test_open_twice(void) {
    reset_fake();
    fake_fail_load = 2;
    CHECK(open_lib() == IRON_LIBRARY_NOT_LOADED);
    reset_fake();
    CHECK(open_lib() == IRON_LIBRARY_OK);
    CHECK(open_lib() == IRON_LIBRARY_ALREADY_OPEN);
    CHECK_TEXT("");               /* the second open did not write the text */
    CHECK(g_call != NULL);
    CHECK(atomic_load(&fake_mapped));
    CHECK(iron_library_close(&g_lib) == IRON_LIBRARY_OK);
    CHECK(iron_library_close(&g_lib) == IRON_LIBRARY_NOT_OPEN);
}

static void test_close_inside_call(void) {
    reset_fake();
    CHECK(open_lib() == IRON_LIBRARY_OK);
    CHECK(!iron_library_in_call());
    CHECK(iron_library_enter(&g_lib));
    CHECK(iron_library_in_call());
    CHECK(iron_library_enter(&g_lib));            /* nests */
    CHECK(iron_library_close(&g_lib) == IRON_LIBRARY_IN_CALL);
    CHECK(g_call(1) == 2);                        /* still open */
    iron_library_leave(&g_lib);
    CHECK(iron_library_close(&g_lib) == IRON_LIBRARY_IN_CALL);
    iron_library_leave(&g_lib);
    CHECK(!iron_library_in_call());
    CHECK(iron_library_enter(&g_lib));
    iron_library_leave(&g_lib);
    CHECK(iron_library_close(&g_lib) == IRON_LIBRARY_OK);
}

/* ── Close against a call in flight ── */
static atomic_int a_entered, a_release, a_nested_result, b_closing, b_closed;
static void *caller_in_flight(void *arg) {
    (void)arg;
    if (!iron_library_enter(&g_lib)) { atomic_store(&a_entered, -1); return NULL; }
    atomic_store(&a_entered, 1);
    while (!atomic_load(&b_closing)) sched_yield();
    /* The close has begun: wait until it is refusing new calls. */
    while (atomic_load(&LIBRARY(&g_lib)->state) != LIBRARY_CLOSING) sched_yield();
    /* A nested enter, as a callback inside this call would make, is refused
     * and does not deadlock. */
    atomic_store(&a_nested_result, iron_library_enter(&g_lib) ? 1 : 0);
    while (!atomic_load(&a_release)) sched_yield();
    /* The close must not have finished while this call is in flight. */
    CHECK(!atomic_load(&b_closed));
    CHECK(atomic_load(&fake_mapped));
    CHECK(g_call(1) == 2);
    iron_library_leave(&g_lib);
    return NULL;
}
static void *closer(void *arg) {
    int *rc = arg;
    atomic_store(&b_closing, 1);
    *rc = iron_library_close(&g_lib);
    atomic_store(&b_closed, 1);
    return NULL;
}
static void test_close_waits_for_call(void) {
    reset_fake();
    atomic_store(&a_entered, 0); atomic_store(&a_release, 0); atomic_store(&a_nested_result, -1);
    atomic_store(&b_closing, 0); atomic_store(&b_closed, 0);
    CHECK(open_lib() == IRON_LIBRARY_OK);
    pthread_t a, b;
    int rc = -1;
    pthread_create(&a, NULL, caller_in_flight, NULL);
    while (!atomic_load(&a_entered)) sched_yield();
    CHECK(atomic_load(&a_entered) == 1);
    pthread_create(&b, NULL, closer, &rc);
    while (atomic_load(&a_nested_result) < 0) sched_yield();
    CHECK(atomic_load(&a_nested_result) == 0);
    CHECK(!iron_library_enter(&g_lib));           /* this thread is refused too */
    CHECK(!atomic_load(&b_closed));
    atomic_store(&a_release, 1);
    pthread_join(a, NULL);
    pthread_join(b, NULL);
    CHECK(rc == IRON_LIBRARY_OK);
    CHECK(slots_null());
    CHECK(!atomic_load(&fake_mapped));
    CHECK(!iron_library_enter(&g_lib));
    CHECK(atomic_load(&LIBRARY(&g_lib)->calls) == 0);
}

/* ── Two closes at once ── */
static atomic_int race_go;
static void *racing_closer(void *arg) {
    int *rc = arg;
    while (!atomic_load(&race_go)) sched_yield();
    *rc = iron_library_close(&g_lib);
    return NULL;
}
static void test_two_closes(void) {
    reset_fake();
    for (int round = 0; round < 200; round++) {
        CHECK(open_lib() == IRON_LIBRARY_OK);
        atomic_store(&race_go, 0);
        int r1 = -1, r2 = -1;
        pthread_t t1, t2;
        pthread_create(&t1, NULL, racing_closer, &r1);
        pthread_create(&t2, NULL, racing_closer, &r2);
        atomic_store(&race_go, 1);
        pthread_join(t1, NULL);
        pthread_join(t2, NULL);
        CHECK((r1 == IRON_LIBRARY_OK) + (r2 == IRON_LIBRARY_OK) == 1);
        CHECK((r1 == IRON_LIBRARY_NOT_OPEN) + (r2 == IRON_LIBRARY_NOT_OPEN) == 1);
        CHECK(!atomic_load(&fake_mapped));
    }
}

static void test_unload_fails(void) {
    reset_fake();
    CHECK(open_lib() == IRON_LIBRARY_OK);
    fake_fail_unload = 1;
    CHECK(iron_library_close(&g_lib) == IRON_LIBRARY_UNLOAD_FAILED);
    CHECK_TEXT("the library could not be unloaded (Windows error 5)");
    CHECK(slots_null());
    CHECK(!iron_library_enter(&g_lib));
    CHECK(iron_library_close(&g_lib) == IRON_LIBRARY_NOT_OPEN);
    fake_fail_unload = 0;
    CHECK(open_lib() == IRON_LIBRARY_OK);
    CHECK_TEXT("");
    CHECK(iron_library_close(&g_lib) == IRON_LIBRARY_OK);
}

/* ── Stress: callers with nested enters against open and close loops ── */
enum { CALLERS = 4, CYCLERS = 2, CYCLES = 4000, CALLS_PER_CYCLE = 8 };
static atomic_int stress_done;
static atomic_long stress_ok_calls;
static void *stress_caller(void *arg) {
    (void)arg;
    while (!atomic_load(&stress_done)) {
        if (!iron_library_enter(&g_lib)) { sched_yield(); continue; }
        CallFn f = g_call;
        CHECK(f != NULL);
        if (f) f(1);
        if (iron_library_enter(&g_lib)) {     /* nested, as a callback would */
            CallFn o = g_other;
            if (o) o(2);
            iron_library_leave(&g_lib);
        }
        iron_library_leave(&g_lib);
        atomic_fetch_add(&stress_ok_calls, 1);
    }
    return NULL;
}
static void *stress_cycler(void *arg) {
    long *closed = arg;
    while (*closed < CYCLES / CYCLERS) {
        int rc = open_lib();
        if (rc == IRON_LIBRARY_ALREADY_OPEN) { sched_yield(); continue; }
        if (rc != IRON_LIBRARY_OK) { CHECK(rc == IRON_LIBRARY_OK); break; }
        /* Hold it open until the callers made calls through it, so they are
         * not almost all refused. */
        long start = atomic_load(&stress_ok_calls);
        while (atomic_load(&stress_ok_calls) < start + CALLS_PER_CYCLE) sched_yield();
        rc = iron_library_close(&g_lib);
        CHECK(rc == IRON_LIBRARY_OK || rc == IRON_LIBRARY_NOT_OPEN);
        if (rc == IRON_LIBRARY_OK) (*closed)++;
    }
    return NULL;
}
static void test_stress(void) {
    reset_fake();
    atomic_store(&stress_done, 0);
    atomic_store(&stress_ok_calls, 0);
    long ok_before = atomic_load(&fake_calls_ok);
    pthread_t callers[CALLERS], cyclers[CYCLERS];
    long closed[CYCLERS] = {0};
    for (int i = 0; i < CALLERS; i++) pthread_create(&callers[i], NULL, stress_caller, NULL);
    for (int i = 0; i < CYCLERS; i++) pthread_create(&cyclers[i], NULL, stress_cycler, &closed[i]);
    for (int i = 0; i < CYCLERS; i++) pthread_join(cyclers[i], NULL);
    atomic_store(&stress_done, 1);
    for (int i = 0; i < CALLERS; i++) pthread_join(callers[i], NULL);
    iron_library_close(&g_lib);
    long total_closed = 0;
    for (int i = 0; i < CYCLERS; i++) total_closed += closed[i];
    CHECK(total_closed >= CYCLES);
    CHECK(atomic_load(&fake_calls_unmapped) == 0);
    CHECK(atomic_load(&fake_calls_ok) - ok_before >= (long)CYCLES * CALLS_PER_CYCLE);
    CHECK(atomic_load(&LIBRARY(&g_lib)->calls) == 0);
    CHECK(!atomic_load(&fake_mapped));
    CHECK(atomic_load(&fake_loads) == atomic_load(&fake_unloads));
    printf("stress: %ld closes, %ld guarded calls\n", total_closed,
           (long)atomic_load(&stress_ok_calls));
}

int main(void) {
    test_never_opened();
    test_load_fails();
    test_missing_exports();
    test_open_twice();
    test_close_inside_call();
    test_close_waits_for_call();
    test_two_closes();
    test_unload_fails();
    test_stress();
    CHECK(atomic_load(&fake_calls_unmapped) == 0);
    if (failures) { fprintf(stderr, "%d failures\n", failures); return 1; }
    printf("ok\n");
    return 0;
}
