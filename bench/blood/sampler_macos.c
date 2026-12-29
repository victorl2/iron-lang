/* sampler_macos.c: runs one command and prints what it cost, as one line of
 * JSON. macOS has no perf_event; the kernel keeps the same counts per process
 * and proc_pid_rusage reads them after the process has ended and before it is
 * reaped. They cover user and kernel mode together.
 *
 * usage: sampler_macos COMMAND [ARGUMENT...]
 *        sampler_macos --host-busy     processor time spent by the whole
 *                                      machine since it started, in ns
 *
 * Standard output goes to a pipe that is read to its end and hashed after the
 * clock has stopped. Standard error is passed through.
 */
#include <CommonCrypto/CommonDigest.h>
#include <errno.h>
#include <libproc.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

static void die(const char *what) {
    fprintf(stderr, "sampler_macos: %s: %s\n", what, strerror(errno));
    exit(2);
}

static int host_busy(void) {
    host_cpu_load_info_data_t load;
    mach_msg_type_number_t count = HOST_CPU_LOAD_INFO_COUNT;
    if (host_statistics(mach_host_self(), HOST_CPU_LOAD_INFO, (host_info_t)&load, &count) != KERN_SUCCESS) die("host_statistics");
    unsigned long long ticks = (unsigned long long)load.cpu_ticks[CPU_STATE_USER] + load.cpu_ticks[CPU_STATE_SYSTEM] + load.cpu_ticks[CPU_STATE_NICE];
    printf("%llu\n", ticks * (1000000000ull / (unsigned long long)sysconf(_SC_CLK_TCK)));
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--host-busy")) return host_busy();
    if (argc < 2) {
        fprintf(stderr, "usage: sampler_macos COMMAND [ARGUMENT...]\n");
        return 2;
    }
    int fds[2];
    if (pipe(fds)) die("pipe");
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addopen(&actions, 0, "/dev/null", 0, 0);
    posix_spawn_file_actions_adddup2(&actions, fds[1], 1);
    posix_spawn_file_actions_addclose(&actions, fds[0]);
    posix_spawn_file_actions_addclose(&actions, fds[1]);

    size_t cap = 1u << 24, len = 0;
    char *out = malloc(cap);
    if (!out) die("malloc");
    memset(out, 0, cap); /* no page fault of the reader while the clock runs */

    pid_t pid;
    uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    int failed = posix_spawn(&pid, argv[1], &actions, NULL, argv + 1, environ);
    if (failed) { errno = failed; die(argv[1]); }
    close(fds[1]);
    for (;;) {
        if (len == cap) {
            cap *= 2;
            if (!(out = realloc(out, cap))) die("realloc");
        }
        ssize_t n = read(fds[0], out + len, cap - len);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) die("read");
        if (n == 0) break;
        len += (size_t)n;
    }
    siginfo_t info;
    while (waitid(P_PID, (id_t)pid, &info, WEXITED | WNOWAIT))
        if (errno != EINTR) die("waitid");
    uint64_t wall = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start;

    struct rusage_info_v6 use;
    if (proc_pid_rusage(pid, RUSAGE_INFO_V6, (rusage_info_t *)&use)) die("proc_pid_rusage");
    int status;
    struct rusage ru;
    if (wait4(pid, &status, 0, &ru) != pid) die("wait4");

    unsigned char sum[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_CTX hash;
    CC_SHA256_Init(&hash);
    for (size_t at = 0; at < len; at += 1u << 30)
        CC_SHA256_Update(&hash, out + at, (CC_LONG)(len - at < 1u << 30 ? len - at : 1u << 30));
    CC_SHA256_Final(sum, &hash);

    printf("{\"wall_ns\": %llu, \"user_ns\": %lld, \"sys_ns\": %lld, \"peak_rss_bytes\": %ld, \"instructions\": %llu, \"cycles\": %llu, "
           "\"performance_core_cycles\": %llu, \"exit_code\": %d, \"stdout_bytes\": %zu, \"stdout_sha256\": \"",
           (unsigned long long)wall, ru.ru_utime.tv_sec * 1000000000ll + ru.ru_utime.tv_usec * 1000ll,
           ru.ru_stime.tv_sec * 1000000000ll + ru.ru_stime.tv_usec * 1000ll, ru.ru_maxrss, (unsigned long long)use.ri_instructions,
           (unsigned long long)use.ri_cycles, (unsigned long long)use.ri_pcycles,
           WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status), len);
    for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; i++) printf("%02x", sum[i]);
    printf("\"}\n");
    return 0;
}
