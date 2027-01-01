/* A connection given back to an HttpClient wakes one of the tasks that wait
 * for it, and a wake-up is never lost (#3701): one that reaches a task whose
 * time is up at that moment goes on to the next.
 *
 * The program stands in for `pthread_cond_timedwait`, which is what a task
 * waits in, to count the wake-ups and to make a time limit end exactly when
 * the wake-up comes. POSIX only for that reason. */
#include "unity.h"
#include "support/posix_test.h"
#include "support/test_timeouts.h"
#include "runtime/iron_runtime.h"
#include "runtime/iron_errors.h"
#include "stdlib/iron_http.h"

#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

enum { PLAIN = 1, TIME_ENDS_WITH_THE_WAKE = 2 };
static _Thread_local int t_waiter;      /* this thread asks for a connection */
static atomic_int g_waiting;            /* such threads that wait now */
static atomic_int g_woken;              /* their waits that a wake-up ended */

int pthread_cond_timedwait(pthread_cond_t *restrict cond, pthread_mutex_t *restrict mutex,
                           const struct timespec *restrict until) {
    typedef int (*Wait)(pthread_cond_t *, pthread_mutex_t *, const struct timespec *);
    static _Atomic(Wait) real;
    Wait wait = atomic_load(&real);
    if (!wait) {
        *(void **)&wait = dlsym(RTLD_NEXT, "pthread_cond_timedwait");
        atomic_store(&real, wait);
    }
    if (!t_waiter) return wait(cond, mutex, until);
    atomic_fetch_add(&g_waiting, 1);
    int result = wait(cond, mutex, until);
    atomic_fetch_sub(&g_waiting, 1);
    if (result == 0) atomic_fetch_add(&g_woken, 1);
    return result == 0 && t_waiter == TIME_ENDS_WITH_THE_WAKE ? ETIMEDOUT : result;
}

void setUp(void) {
    atomic_store(&g_waiting, 0);
    atomic_store(&g_woken, 0);
    iron_runtime_init(0, NULL);
}
void tearDown(void) { iron_runtime_shutdown(); }

static Iron_String istr(const char *text) {
    return iron_string_from_literal(text, strlen(text));
}

static bool until_waiting(int count) {
    uint64_t start = Iron_monotonic_now_ms();
    while (atomic_load(&g_waiting) != count) {
        if (Iron_monotonic_now_ms() - start > TEST_IO_TIMEOUT_MS) return false;
        struct timespec pace = { 0, 1000 * 1000 };
        nanosleep(&pace, NULL);
    }
    return true;
}

/* Serves one connection. The answer to request i goes out when waiting[i]
 * tasks wait for that connection; -1: at once. */
typedef struct Server {
    Iron_HttpServer server;
    const int *waiting;
    int requests;
    atomic_int arrived;
    int64_t error;
} Server;

static void *serve(void *pointer) {
    Server *test = (Server *)pointer;
    Iron_HttpConnection accepted = Iron_httpserver__accept(test->server, TEST_IO_TIMEOUT_MS);
    test->error = iron_http_last_code();
    for (int i = 0; i < test->requests && !test->error; i++) {
        Iron_HttpRequest request = Iron_httpconnection__read_request(
            accepted, 4096, 4096, TEST_IO_TIMEOUT_MS);
        test->error = iron_http_last_code();
        Iron_httprequest_dispose(request);
        if (test->error) break;
        atomic_fetch_add(&test->arrived, 1);
        if (test->waiting[i] >= 0 && !until_waiting(test->waiting[i])) test->error = -1;
        Iron_HttpResponse response = Iron_http__text_response(200, istr("ok"));
        int64_t sent = Iron_httpconnection__send(accepted, response, true, TEST_IO_TIMEOUT_MS);
        if (!test->error) test->error = sent;
        Iron_httpresponse_dispose(response);
    }
    Iron_httpconnection_close(accepted);
    return NULL;
}

typedef struct Task {
    Iron_HttpClient client;
    int waiter;
    int64_t error;
} Task;

static void *ask(void *pointer) {
    Task *task = (Task *)pointer;
    t_waiter = task->waiter;
    Iron_HttpResponse response = Iron_httpclient__request(
        task->client, istr("GET"), istr("/"), istr(""), istr(""), 1024, TEST_IO_TIMEOUT_MS);
    task->error = iron_http_last_code();
    Iron_httpresponse_dispose(response);
    return NULL;
}

/* One task has the only connection; the others, whose kinds are given, wait
 * for it. Returns when all of them are done. */
static void share_one_connection(const int *kinds, Task *tasks, int count, Server *server) {
    server->server = Iron_http__listen(istr("127.0.0.1"), 0);
    TEST_ASSERT_EQUAL_INT64(0, iron_http_last_code());
    char origin[64];
    snprintf(origin, sizeof(origin), "http://127.0.0.1:%lld",
             (long long)Iron_httpserver__port(server->server));
    Iron_HttpClient client = Iron_httpclient__open(istr(origin), istr(""), false, 1, 0x7fffffff);
    TEST_ASSERT_EQUAL_INT64(0, iron_http_last_code());
    pthread_t serving, threads[16];
    TEST_ASSERT_EQUAL_INT(0, pthread_create(&serving, NULL, serve, server));
    for (int i = 0; i < count; i++) {
        tasks[i] = (Task){ client, kinds[i], 0 };
        TEST_ASSERT_EQUAL_INT(0, pthread_create(&threads[i], NULL, ask, &tasks[i]));
        /* The first has the connection before the second asks. */
        while (i == 0 && atomic_load(&server->arrived) == 0) {
            struct timespec pace = { 0, 1000 * 1000 };
            nanosleep(&pace, NULL);
        }
    }
    for (int i = 0; i < count; i++) pthread_join(threads[i], NULL);
    Iron_httpclient_close(client);
    pthread_join(serving, NULL);
    Iron_httpserver_close(server->server);
}

void test_a_connection_given_back_wakes_one_task(void) {
    static const int kinds[] = { PLAIN, PLAIN, PLAIN, PLAIN, PLAIN, PLAIN, PLAIN, PLAIN, PLAIN };
    static const int waiting[] = { 8, 7, 6, 5, 4, 3, 2, 1, 0 };
    Task tasks[9];
    Server server = { .waiting = waiting, .requests = 9 };
    share_one_connection(kinds, tasks, 9, &server);
    TEST_ASSERT_EQUAL_INT64(0, server.error);
    for (int i = 0; i < 9; i++) TEST_ASSERT_EQUAL_INT64(0, tasks[i].error);
    /* Eight connections given to a task that waited. Waking all of them each
     * time is 36; a system may wake a thread for nothing now and then. */
    TEST_ASSERT_LESS_OR_EQUAL_INT(16, atomic_load(&g_woken));
}

void test_a_task_whose_time_ends_hands_the_wake_up_on(void) {
    enum { LATE = TIME_ENDS_WITH_THE_WAKE };
    static const int kinds[] = { PLAIN, LATE, LATE, LATE, LATE, PLAIN };
    /* Whichever of the four late ones the wake-up reaches first, it must
     * come through all it reaches to the last one, which has time. */
    static const int waiting[] = { 5, -1 };
    Task tasks[6];
    Server server = { .waiting = waiting, .requests = 2 };
    share_one_connection(kinds, tasks, 6, &server);
    TEST_ASSERT_EQUAL_INT64(0, tasks[0].error);
    TEST_ASSERT_EQUAL_INT64_MESSAGE(0, tasks[5].error, "the connection was free and nobody was told");
    TEST_ASSERT_EQUAL_INT64(0, server.error);
    for (int i = 1; i < 5; i++) TEST_ASSERT_EQUAL_INT64(IRON_ERR_NET_TIMEOUT, tasks[i].error);
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_a_connection_given_back_wakes_one_task);
    RUN_TEST(test_a_task_whose_time_ends_hands_the_wake_up_on);
    return UNITY_END();
}
