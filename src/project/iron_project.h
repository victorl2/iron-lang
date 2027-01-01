#ifndef IRON_PROJECT_H
#define IRON_PROJECT_H

#include <stddef.h>

/* Shared helpers exposed from main.c for use by init.c and project_build.c */

/* Returns malloc'd path to the ironc binary (caller must free). */
char *find_ironc(void);

/* Forward the current invocation to ironc verbatim.
 * Returns ironc's exit code. */
int forward_to_ironc(int argc, char **argv);

/* Spawn an arbitrary program with the given argv (NULL-terminated).
 * prog is the path/name of the binary.
 * Returns the child exit code, or 1 on spawn failure. */
int spawn_and_wait(const char *prog, char *const argv[]);

/* The path of the running `iron`, links resolved. Returns 0, or -1. */
int iron_self_path(char *buf, size_t buf_size);

#endif /* IRON_PROJECT_H */
