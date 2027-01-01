#ifndef IRON_TEST_NODELAY_H
#define IRON_TEST_NODELAY_H

/* Whether a TCP connection sends at once what is written to it (#1948). */

#include <stdint.h>
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#endif

static inline int socket_sends_at_once(int64_t fd) {
#ifdef _WIN32
    BOOL on = FALSE;
    int size = (int)sizeof(on);
    return getsockopt((SOCKET)fd, IPPROTO_TCP, TCP_NODELAY, (char *)&on, &size) == 0 && on;
#else
    int on = 0;
    socklen_t size = sizeof(on);
    return getsockopt((int)fd, IPPROTO_TCP, TCP_NODELAY, &on, &size) == 0 && on != 0;
#endif
}

#endif
