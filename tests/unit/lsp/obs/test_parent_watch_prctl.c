/* Phase 7 Plan 07-01 Task 02 (HARD-20, D-08) -- Unity test for the
 * Linux parent-death watcher.
 *
 * Only compiled on Linux (see tests/unit/CMakeLists.txt guard).
 *
 * Scenario: fork a helper child that calls ilsp_parent_watch_init() and
 * then sleeps. The parent of the test process exits; the child should
 * receive SIGTERM within ~5s and exit cleanly. We fork a test-parent
 * (A), which forks test-child (B) that installs the watcher and pauses.
 * A waits until B confirms PR_SET_PDEATHSIG is installed, then exits
 * (orphaning B); B should be SIGTERM'd by the kernel. The install
 * handshake is essential: if A exits before B's first getppid(), Linux
 * cannot distinguish that orphan from a process legitimately launched
 * by a live container PID 1. A final layer (the actual Unity test
 * process) observes B's result through a pipe.
 *
 * Unity layout:
 *   - Test 1: prctl install succeeds + marks installed()
 *   - Test 2: end-to-end signal delivery (fork dance)
 */

#include "unity.h"
#include "lsp/obs/parent_watch.h"

#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

void setUp(void)    {}
void tearDown(void) {}

static void test_install_reports_installed(void) {
    /* In the main test process, installing the watcher should succeed
     * and the introspection bit should flip. (CAVEAT: the real main
     * test-runner's own parent is the user's shell / ctest; if the
     * shell is alive this install is a no-op beyond setting the bit.) */
    int rc = ilsp_parent_watch_init();
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, rc,
                                  "prctl install returns 0");
    TEST_ASSERT_TRUE(ilsp_parent_watch_installed());

    /* Idempotent: second call is a no-op. */
    rc = ilsp_parent_watch_init();
    TEST_ASSERT_EQUAL_INT(0, rc);
    TEST_ASSERT_TRUE(ilsp_parent_watch_installed());
}

/* A tiny signal flag updated by SIGTERM handler for the e2e dance. */
static volatile sig_atomic_t s_got_sigterm = 0;
static void sigterm_flag(int signo) { (void)signo; s_got_sigterm = 1; }

static void test_e2e_parent_death_delivers_sigterm(void) {
    /* Design: this Unity process forks a "parent" (P1). P1 forks a
     * "child" (C). C installs sigaction(SIGTERM) + parent_watch_init,
     * then pauses up to 5s. P1 then exits. Kernel should deliver SIGTERM
     * to C. C records that and exits 0; if no SIGTERM arrived, C exits 1.
     * Unity waits for P1, then observes C's signal flag through the status
     * pipe. P1 deliberately cannot wait for C because P1's exit is the
     * parent-death event under test. */
    int status_pipe[2];
    int ready_pipe[2];
    TEST_ASSERT_EQUAL_INT(0, pipe(status_pipe));
    TEST_ASSERT_EQUAL_INT(0, pipe(ready_pipe));

    pid_t p1 = fork();
    TEST_ASSERT_MESSAGE(p1 >= 0, "fork p1");
    if (p1 == 0) {
        /* P1 */
        close(status_pipe[0]);
        pid_t c = fork();
        if (c < 0) {
            close(ready_pipe[0]);
            close(ready_pipe[1]);
            close(status_pipe[1]);
            _exit(2);
        }
        if (c == 0) {
            /* C: install watcher + sigterm trap + pause. Reset the
             * install latch because fork() inherited the Unity
             * process's already-installed state (prctl disposition
             * does NOT inherit across fork on Linux, though). */
            close(ready_pipe[0]);
            ilsp_parent_watch_reset_for_testing();
            struct sigaction sa;
            memset(&sa, 0, sizeof(sa));
            sa.sa_handler = sigterm_flag;
            sigaction(SIGTERM, &sa, NULL);
            ilsp_parent_watch_init();

            /* Do not let P1 exit until the watcher is installed. Without
             * this handshake, a scheduler can orphan C before its first
             * getppid(), making the test's intended parent unknowable. */
            const unsigned char ready = 1;
            ssize_t ready_written = write(ready_pipe[1], &ready, 1);
            (void)ready_written;
            close(ready_pipe[1]);

            /* Poll for the flag; sleep(1) in a loop to let the SIGTERM
             * interrupt it. The two minutes only end a hang. */
            for (int i = 0; i < 120 && !s_got_sigterm; i++) {
                sleep(1);
            }
            unsigned char ok = s_got_sigterm ? 1 : 0;
            ssize_t ignored = write(status_pipe[1], &ok, 1);
            (void)ignored;
            close(status_pipe[1]);
            _exit(s_got_sigterm ? 0 : 1);
        }
        /* P1: wait until C confirms the watcher is armed, then exit so C
         * becomes orphaned. Do NOT waitpid(c): our exit is the event under
         * test. Close the status write-side so C is the only writer. */
        close(status_pipe[1]);
        close(ready_pipe[1]);
        unsigned char ready = 0;
        ssize_t ready_read = read(ready_pipe[0], &ready, 1);
        close(ready_pipe[0]);
        _exit(ready_read == 1 && ready == 1 ? 0 : 2);
    }
    /* Unity: wait for P1 to exit. */
    close(ready_pipe[0]);
    close(ready_pipe[1]);
    close(status_pipe[1]);
    int s = 0;
    waitpid(p1, &s, 0);
    TEST_ASSERT_TRUE_MESSAGE(WIFEXITED(s), "test parent exited normally");
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, WEXITSTATUS(s),
                                  "child watcher install handshake completed");

    /* Read the status byte (or EOF) from the pipe within three minutes (a hang guard). Use a
     * simple polling read with a deadline. */
    unsigned char flag = 0xff;
    time_t deadline = time(NULL) + 180;
    while (time(NULL) < deadline) {
        ssize_t r = read(status_pipe[0], &flag, 1);
        if (r == 1) break;
        if (r == 0) break;   /* EOF; C closed or died */
        usleep(100 * 1000);
    }
    close(status_pipe[0]);

    /* Kill any lingering grandchild so we don't leave zombies. */
    /* (We can't easily know C's pid from here; C waits at most two
     *  minutes and we gave three, so it is gone by now.) */

    TEST_ASSERT_EQUAL_MESSAGE(1, flag,
        "orphaned child received SIGTERM after parent death");
}

int main(void) {
    UNITY_BEGIN();
    RUN_TEST(test_install_reports_installed);
    RUN_TEST(test_e2e_parent_death_delivers_sigterm);
    return UNITY_END();
}
