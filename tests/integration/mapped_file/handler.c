#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static void own(int signo) {
    (void)signo;
    static const char text[] = "the handler of the C code\n";
    ssize_t put = write(2, text, sizeof text - 1);
    (void)put;
    _exit(7);
}

void handlerInstall(void) { signal(SIGBUS, own); }

/* A fault in a mapping that is not the library's. */
void faultElsewhere(void) {
    char name[] = "elsewhere-XXXXXX";
    int fd = mkstemp(name);
    if (fd < 0 || ftruncate(fd, 65536) != 0) _exit(3);
    unlink(name);
    volatile char *bytes = mmap(NULL, 65536, PROT_READ, MAP_PRIVATE, fd, 0);
    if (bytes == MAP_FAILED || ftruncate(fd, 0) != 0) _exit(3);
    (void)bytes[40000];
}

void faultSent(void) { kill(getpid(), SIGBUS); }
