#ifndef IRON_TEST_PEER_CLOSE_H
#define IRON_TEST_PEER_CLOSE_H

/* Waiting until a server's close has reached the client's side of a
 * connection inside a pool, which hands out no socket. POSIX only: a
 * process can go through its descriptors there. */
#ifndef _WIN32
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/socket.h>

/* Waits on the one socket of this process that is connected to `port` until
 * it can be read. The caller has read the server's answer, so what arrives
 * is the close. False: no such socket, or nothing arrived in the time. */
static bool peer_close_arrived(int64_t port, int timeout_ms) {
    for (int fd = 0; fd < 1024; fd++) {
        struct sockaddr_in peer;
        socklen_t length = sizeof(peer);
        if (getpeername(fd, (struct sockaddr *)&peer, &length) != 0 ||
            peer.sin_family != AF_INET || ntohs(peer.sin_port) != port) continue;
        struct pollfd wait = { .fd = fd, .events = POLLIN };
        return poll(&wait, 1, timeout_ms) == 1;
    }
    return false;
}
#endif

#endif
