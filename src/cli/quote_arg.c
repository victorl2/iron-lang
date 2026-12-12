/* quote_arg.c: an argument of a Windows command line (toolchain.h). Kept
 * apart from toolchain.c so that it is tested on every host. */
#include "cli/toolchain.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

/* One argument as the Windows C runtime reads it back from a command
 * line: unchanged when it has no space, tab or quote and is not empty;
 * otherwise in double quotes, with a backslash before each quote and the
 * backslashes that come before a quote, or before the end, doubled. */
char *iron_toolchain_quote_arg(const char *arg) {
    size_t len = strlen(arg);
    bool plain = len > 0 && strpbrk(arg, " \t\"") == NULL;
    char *out = (char *)malloc(plain ? len + 1 : 2 * len + 3);
    if (!out) return NULL;
    if (plain) {
        memcpy(out, arg, len + 1);
        return out;
    }
    size_t o = 0, slashes = 0;
    out[o++] = '"';
    for (size_t i = 0; i < len; i++) {
        if (arg[i] == '\\') {
            slashes++;
        } else {
            if (arg[i] == '"') {
                for (size_t k = 0; k <= slashes; k++) out[o++] = '\\';
            }
            slashes = 0;
        }
        out[o++] = arg[i];
    }
    for (size_t k = 0; k < slashes; k++) out[o++] = '\\';
    out[o++] = '"';
    out[o] = '\0';
    return out;
}
