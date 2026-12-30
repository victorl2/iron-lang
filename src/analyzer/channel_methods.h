/* channel_methods.h: the methods of Channel[T] by what they do. A send that
 * a task may give up on (`send_or_stop`, #3348) hands its value to another
 * thread like `send`. The optional receives (`recv_timeout`, `recv_or_stop`
 * and `next`) take one like `recv` when they succeed. A rule that needs
 * the value to have arrived asks for "send" or "recv" by name. `close` hands
 * nothing over. */
#ifndef IRON_CHANNEL_METHODS_H
#define IRON_CHANNEL_METHODS_H

#include <stdbool.h>
#include <string.h>

static inline bool iron_channel_sends(const char *method) {
    return strcmp(method, "send") == 0 || strcmp(method, "send_or_stop") == 0;
}

static inline bool iron_channel_receives(const char *method) {
    return strcmp(method, "recv") == 0 || strcmp(method, "recv_or_stop") == 0 ||
           strcmp(method, "next") == 0 || strcmp(method, "recv_timeout") == 0;
}

#endif /* IRON_CHANNEL_METHODS_H */
