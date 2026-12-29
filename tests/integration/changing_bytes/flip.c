/* Changes one byte under a running reader, at every moment (#3610).
 *
 * The bytes behind a view of a mapped file can be changed by another process
 * between any two reads. A second thread that writes them would hit the gap
 * between two reads once in many runs; this does it at each instruction in
 * turn. flipRound() forks a process for k = 0, 1, 2, ... and returns in each
 * of them. There flipArm() turns on the processor's single step: a SIGTRAP
 * after every instruction, and the handler writes the new byte after the k-th.
 * The parent stays in flipRound() until a reader ended before its k-th
 * instruction, then says what happened and exits.
 *
 * A round may end in two ways: flipEnd(right) with a result that some value
 * of the bytes explains, or a panic. A wrong result, or a signal, is what the
 * test is for. x86-64 Linux. */
#define _GNU_SOURCE
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>

enum { RIGHT = 40, WRONG = 41, PAST_THE_END = 42 };

static volatile uint8_t *g_byte;
static uint8_t g_to;
static int64_t g_left;
static volatile sig_atomic_t g_changed;

static void on_step(int sig, siginfo_t *info, void *context) {
    (void)sig;
    (void)info;
    if (g_left-- > 0) return;
    *g_byte = g_to;
    g_changed = 1;
    ((ucontext_t *)context)->uc_mcontext.gregs[REG_EFL] &= ~(greg_t)0x100;
}

void flipRound(int64_t step) {
    int64_t right = 0, stopped = 0;
    fflush(NULL);
    for (int64_t k = 0;; k += step) {
        pid_t child = fork();
        if (child < 0) { perror("fork"); _exit(2); }
        if (child == 0) {
            g_left = k;
            if (!freopen("/dev/null", "w", stderr)) _exit(2);
            return;
        }
        int status = 0;
        if (waitpid(child, &status, 0) != child) { perror("waitpid"); _exit(2); }
        int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        if (code == PAST_THE_END) {
            printf("changed at %lld moments: %s\n", (long long)(k / step),
                   right && right + stopped == k / step ? "right or stopped every time" : "nothing read");
            fflush(stdout);
            _exit(right ? 0 : 1);
        }
        if (code == RIGHT) right++;
        else if (code == 1 || (WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT)) stopped++;
        else {
            printf("WRONG: the byte changed after instruction %lld: %s %d\n", (long long)k,
                   code == WRONG ? "a result no bytes explain" : WIFSIGNALED(status) ? "signal" : "exit",
                   WIFSIGNALED(status) ? WTERMSIG(status) : code);
            fflush(stdout);
            _exit(1);
        }
    }
}

void flipArm(uint8_t *byte, int64_t to) {
    struct sigaction sa = {0};
    sa.sa_sigaction = on_step;
    sa.sa_flags = SA_SIGINFO;
    if (sigaction(SIGTRAP, &sa, NULL) != 0) _exit(2);
    g_byte = byte;
    g_to = (uint8_t)to;
    __asm__ volatile("pushfq\n\torq $0x100, (%%rsp)\n\tpopfq" ::: "cc", "memory");
}

void flipDisarm(void) {
    __asm__ volatile("pushfq\n\tandq $~0x100, (%%rsp)\n\tpopfq" ::: "cc", "memory");
}

void flipEnd(bool right) {
    _exit(!right ? WRONG : g_changed ? RIGHT : PAST_THE_END);
}
