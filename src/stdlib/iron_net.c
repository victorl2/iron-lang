/* iron_net.c — Phase 59 P02 TCP stdlib implementation.
 *
 * Cross-platform non-blocking TCP wrappers using a single-budget Iron_Deadline
 * (P01a) to thread timeouts through connect/accept/read/write. Errors are
 * translated to IRON_ERR_NET_* (P01a) via static-literal messages — no heap,
 * no snprintf, no thread-local buffers on the error path.
 *
 * Per the 2026-04-10 CONTEXT.md revision and the 59-01d tuple-codegen fix,
 * Iron-side APIs take `timeout: Int` (milliseconds) and return tuples of the
 * form (Handle, NetError). The C-side wrapper names must match the
 * compiler's method-call lowering:
 *     Net.tcp_dial         → Iron_net_tcp_dial
 *     Net.tcp_listen       → Iron_net_tcp_listen
 *     TcpListener.accept   → Iron_tcplistener_accept
 *     TcpListener.close    → Iron_tcplistener_close
 *     TcpSocket.read       → Iron_tcpsocket_read
 *     TcpSocket.write      → Iron_tcpsocket_write
 *     TcpSocket.close      → Iron_tcpsocket_close
 *
 * Platform notes:
 *   - POSIX uses poll(), recv/send, fcntl(O_NONBLOCK), errno translation.
 *   - Windows uses WSAPoll(), recv/send, ioctlsocket(FIONBIO),
 *     WSAGetLastError() translation. SIGPIPE does not apply on Windows.
 */

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE     /* accept4 */
#endif
#include "runtime/iron_sched.h"
#include "iron_net.h"
#include "runtime/iron_spin.h"
#include <limits.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>

#ifdef _WIN32
  #include <winsock2.h>
  #include <ws2tcpip.h>
  #ifndef POLLIN
    #define POLLIN  0x0100
  #endif
  #ifndef POLLOUT
    #define POLLOUT 0x0010
  #endif
  typedef SOCKET iron_sock_t;
  #define IRON_INVALID_SOCK INVALID_SOCKET
  #define IRON_NET_LAST_ERR()   WSAGetLastError()
  #define IRON_NET_EWOULDBLOCK  WSAEWOULDBLOCK
  #define IRON_NET_EINPROGRESS  WSAEWOULDBLOCK
  #define IRON_NET_EAGAIN       WSAEWOULDBLOCK
  #define IRON_NET_EINTR        WSAEINTR
  #define IRON_NET_CLOSE(fd)    closesocket((SOCKET)(fd))
#else
  #include <sys/types.h>
  #include <sys/socket.h>
  #include <sys/uio.h>
  #include <netinet/in.h>
  #include <netinet/tcp.h>
  #include <arpa/inet.h>
  #include <netdb.h>
  #include <net/if.h>   /* if_nametoindex / if_indextoname for IPv6 zones */
  #include <unistd.h>
  #include <fcntl.h>
  #include <poll.h>
  #include <errno.h>
  #include <stdio.h>    /* snprintf for P03 udp_bind port_buf */
  typedef int iron_sock_t;
  #define IRON_INVALID_SOCK (-1)
  #define IRON_NET_LAST_ERR()  errno
  #define IRON_NET_EWOULDBLOCK EWOULDBLOCK
  #define IRON_NET_EINPROGRESS EINPROGRESS
  #define IRON_NET_EAGAIN      EAGAIN
  #define IRON_NET_EINTR       EINTR
  #define IRON_NET_CLOSE(fd)   close((int)(fd))
#endif

/* ── Error translation ──────────────────────────────────────────────────
 *
 * Every platform error code maps to one of the IRON_ERR_NET_* constants
 * from iron_errors.h. Messages are static string literals so the hot
 * path never allocates. */

#ifdef _WIN32
static int iron_net_translate_wsa(int e) {
    switch (e) {
        case WSAECONNREFUSED:  return IRON_ERR_NET_CONN_REFUSED;
        case WSAECONNRESET:    return IRON_ERR_NET_CONN_RESET;
        case WSAECONNABORTED:  return IRON_ERR_NET_CONN_ABORTED;
        case WSAETIMEDOUT:     return IRON_ERR_NET_TIMEOUT;
        case WSAEHOSTUNREACH:
        case WSAENETUNREACH:   return IRON_ERR_NET_UNREACHABLE;
        case WSAEADDRINUSE:    return IRON_ERR_NET_ADDR_IN_USE;
        case WSAEADDRNOTAVAIL: return IRON_ERR_NET_ADDR_NOT_AVAIL;
        case WSAESHUTDOWN:     return IRON_ERR_NET_CLOSED;
        case WSAEWOULDBLOCK:   return IRON_ERR_NET_WOULD_BLOCK;
        case WSAEBADF:
        case WSAENOTSOCK:      return IRON_ERR_NET_BAD_FD;
        case WSAEACCES:        return IRON_ERR_NET_PERMISSION;
        case WSAEINTR:         return IRON_ERR_NET_UNKNOWN;
        case WSAENOTCONN:      return IRON_ERR_NET_NOT_CONNECTED;
        case WSAEINPROGRESS:
        case WSAEALREADY:      return IRON_ERR_NET_IN_PROGRESS;
        case WSAEMSGSIZE:      return IRON_ERR_NET_MSG_TOO_LARGE;
        case 0:                return 0;
        default:               return IRON_ERR_NET_UNKNOWN;
    }
}
#else
static int iron_net_translate_errno(int e) {
    switch (e) {
        case ECONNREFUSED: return IRON_ERR_NET_CONN_REFUSED;
        case ECONNRESET:   return IRON_ERR_NET_CONN_RESET;
        case ECONNABORTED: return IRON_ERR_NET_CONN_ABORTED;
        case ETIMEDOUT:    return IRON_ERR_NET_TIMEOUT;
        case EHOSTUNREACH:
        case ENETUNREACH:  return IRON_ERR_NET_UNREACHABLE;
        case EADDRINUSE:   return IRON_ERR_NET_ADDR_IN_USE;
        case EADDRNOTAVAIL: return IRON_ERR_NET_ADDR_NOT_AVAIL;
        case EPIPE:        return IRON_ERR_NET_CONN_RESET;
        case ESHUTDOWN:    return IRON_ERR_NET_CLOSED;
        case EWOULDBLOCK:
#if EAGAIN != EWOULDBLOCK
        case EAGAIN:
#endif
                           return IRON_ERR_NET_WOULD_BLOCK;
        case EBADF:
        case ENOTSOCK:     return IRON_ERR_NET_BAD_FD;
        case EACCES:
        case EPERM:        return IRON_ERR_NET_PERMISSION;
        case EINTR:        return IRON_ERR_NET_UNKNOWN;
        case ENOTCONN:     return IRON_ERR_NET_NOT_CONNECTED;
        case EINPROGRESS:
        case EALREADY:     return IRON_ERR_NET_IN_PROGRESS;
        case EMSGSIZE:     return IRON_ERR_NET_MSG_TOO_LARGE;
        case 0:            return 0;
        default:           return IRON_ERR_NET_UNKNOWN;
    }
}
#endif

/* ── What the last failed operation of this thread knew (#1879) ─────────
 *
 * An engine below answers with a code of iron_errors.h, which is all the
 * other modules of the library (http, websocket, mysql) use. The Iron
 * side of `net` reports a NetError enum that keeps the cause: the
 * system's error number, the getaddrinfo code, the address, the bytes
 * written. The engines leave those here as they fail, the functions the
 * Iron wrappers call (Iron_net__*, further down) clear the record before
 * the operation and set its code after it, and the wrapper in net.iron
 * reads it at once, as `io` does with the thread's last file error. */

#define IRON_NET_ENDPOINT_CAP 128
#define IRON_NET_LAST_END     (-1)   /* read: the peer closed the stream */

typedef struct IronNetLast {
    int64_t     code;       /* IRON_ERR_NET_*, 0, or IRON_NET_LAST_END */
    int64_t     sys;        /* errno or WSA error of the failure, 0: none */
    int64_t     eai;        /* getaddrinfo code when `resolve` */
    bool        resolve;    /* the failure is one of name resolution */
    int64_t     count;      /* bytes written before it; datagram length */
    const char *argument;   /* the parameter an invalid argument names */
    int64_t     iron_code;  /* the code the Iron side goes by when it is not
                             * the engine's answer (tcp_dial), 0: the same */
    char        endpoint[IRON_NET_ENDPOINT_CAP]; /* numeric address, "": not known */
} IronNetLast;

#ifdef IRON_TASKS_VIRTUAL
static IronTaskSlot net_last_slot;
#define net_last (*(IronNetLast *)iron_task_slot(&net_last_slot, sizeof(IronNetLast)))
#else
static _Thread_local IronNetLast net_last;
#endif

static void net_last_begin(void) {
    net_last.code = 0;
    net_last.sys = 0;
    net_last.eai = 0;
    net_last.resolve = false;
    net_last.count = 0;
    net_last.argument = "";
    net_last.iron_code = 0;
    net_last.endpoint[0] = '\0';
}

static int iron_net_translate_sys(int e) {
#ifdef _WIN32
    return iron_net_translate_wsa(e);
#else
    return iron_net_translate_errno(e);
#endif
}

static Iron_NetError iron_net_err_code(int code) {
    Iron_NetError e;
    e.code = code;
    return e;
}

/* The error for a system error number read earlier with
 * IRON_NET_LAST_ERR; the number is kept for the Iron side. */
static Iron_NetError iron_net_err_of(int e) {
    net_last.sys = e;
    return iron_net_err_code(iron_net_translate_sys(e));
}

static Iron_NetError iron_net_err_from_last(void) {
    return iron_net_err_of(IRON_NET_LAST_ERR());
}

/* An argument the call cannot use: `name` is the parameter. */
static Iron_NetError iron_net_err_argument(const char *name) {
    net_last.argument = name;
    return iron_net_err_code(IRON_ERR_NET_INVALID_ARGUMENT);
}

/* getaddrinfo failed with `eai`; `code` is what the engine answers. */
static Iron_NetError iron_net_err_resolve(int eai, int code) {
    net_last.resolve = true;
    net_last.eai = eai;
    return iron_net_err_code(code);
}

static void iron_net_format_sockaddr(const struct sockaddr *sa, char *out, size_t cap) {
    char text[INET6_ADDRSTRLEN];
    out[0] = '\0';
    if (!sa) return;
    if (sa->sa_family == AF_INET) {
        const struct sockaddr_in *sin = (const struct sockaddr_in *)sa;
        if (!inet_ntop(AF_INET, (const void *)&sin->sin_addr, text, sizeof(text))) return;
        snprintf(out, cap, "%s:%u", text, (unsigned)ntohs(sin->sin_port));
    } else if (sa->sa_family == AF_INET6) {
        const struct sockaddr_in6 *sin6 = (const struct sockaddr_in6 *)sa;
        if (!inet_ntop(AF_INET6, (const void *)&sin6->sin6_addr, text, sizeof(text))) return;
        if (sin6->sin6_scope_id != 0) {
            snprintf(out, cap, "[%s%%%u]:%u", text, (unsigned)sin6->sin6_scope_id,
                     (unsigned)ntohs(sin6->sin6_port));
        } else {
            snprintf(out, cap, "[%s]:%u", text, (unsigned)ntohs(sin6->sin6_port));
        }
    }
}

/* The address of one end of a socket; family 0: not known. */
typedef union {
    struct sockaddr     any;
    struct sockaddr_in  v4;
    struct sockaddr_in6 v6;
} IronNetAddress;

/* The address a descriptor is connected to (`peer`) or bound to. */
static void iron_net_address_of_fd(int64_t fd, bool peer, IronNetAddress *out) {
    socklen_t len = sizeof(*out);
    memset(out, 0, sizeof(*out));
    if (fd < 0) return;
    int rc = peer ? getpeername((iron_sock_t)fd, &out->any, &len)
                  : getsockname((iron_sock_t)fd, &out->any, &len);
    if (rc != 0) memset(out, 0, sizeof(*out));
}

static Iron_NetError iron_net_err_none(void) {
    return iron_net_err_code(0);
}

static Iron_NetError iron_net_err_timeout(void) {
    return iron_net_err_code(IRON_ERR_NET_TIMEOUT);
}

/* The task was asked to stop (#3348). */
static Iron_NetError iron_net_err_cancelled(void) {
    return iron_net_err_code(IRON_ERR_NET_CANCELLED);
}

/* ── Non-blocking mode toggle ───────────────────────────────────────── */

static int iron_net_set_nonblocking(int64_t fd) {
    if (fd < 0) return -1;
#ifdef _WIN32
    u_long mode = 1;
    return (ioctlsocket((SOCKET)fd, FIONBIO, &mode) == 0) ? 0 : -1;
#else
    int flags = fcntl((int)fd, F_GETFL, 0);
    if (flags < 0) return -1;
    if (fcntl((int)fd, F_SETFL, flags | O_NONBLOCK) < 0) return -1;
    return 0;
#endif
}

/* The options of a socket that is about to be bound, and its switch to
 * non-blocking mode after: each is part of what the caller was promised
 * (a server that restarts gets its port, "::" serves IPv4 too, a time
 * limit is kept), so a system that refuses one makes the address fail,
 * with its error (#1907). 0, or the system's error number. */
static int iron_net_set_flag(iron_sock_t s, int level, int option, int value) {
    return setsockopt(s, level, option, (const char *)&value, sizeof(value)) == 0
        ? 0 : IRON_NET_LAST_ERR();
}

/* ── Cross-platform poll wrapper ────────────────────────────────────────
 *
 * Returns >0 on ready, 0 on timeout, -1 on error (caller inspects
 * IRON_NET_LAST_ERR()). POSIX retries on EINTR; Windows WSAPoll returns
 * directly. A timeout_ms of 0 is "poll once / return immediately". */

static int iron_net_poll(int64_t fd, short events, int timeout_ms) {
    if (fd < 0) return -1;
    if (timeout_ms != 0) iron_sched_refuse("a socket");
#ifdef IRON_TASKS_VIRTUAL
    /* The task waits, not its OS thread. What woke it may be an old report,
     * so poll has the last word. */
    if (timeout_ms > 0) {
        Iron_Deadline dl = Iron_deadline_from_timeout_ms(timeout_ms);
        for (int left = timeout_ms; left > 0; left = Iron_deadline_remaining_ms(dl)) {
            int how = iron_task_wait_fd((int)fd, events, left, NULL, NULL);
            if (how == IRON_FD_SYSTEM) break;
            if (how == IRON_FD_READY) return 1;
            timeout_ms = 0;
            struct pollfd now = { .fd = (int)fd, .events = events };
            int rc = poll(&now, 1, 0);
            if (rc > 0) return rc;
            if (how != IRON_FD_LOOK || rc != 0) break;
        }
    }
#endif
#ifdef _WIN32
    WSAPOLLFD pfd;
    pfd.fd      = (SOCKET)fd;
    pfd.events  = events;
    pfd.revents = 0;
    int rc = WSAPoll(&pfd, 1, timeout_ms);
    return rc;
#else
    struct pollfd pfd;
    pfd.fd      = (int)fd;
    pfd.events  = events;
    pfd.revents = 0;
    for (;;) {
        int rc = poll(&pfd, 1, timeout_ms);
        if (rc < 0 && errno == EINTR) continue;
        return rc;
    }
#endif
}

/* ── Which socket value owns an open descriptor (#1905) ─────────────────
 *
 * A TcpSocket, TcpListener or UdpSocket is a small record that a program
 * copies freely: into a task, a list, a second variable. The record used
 * to be the descriptor number alone, so a close through one copy left
 * every other copy naming a number the system hands out again at the next
 * open, and a second close, a read or a write through such a copy acted
 * on a file or socket of another part of the program.
 *
 * So every socket this module opens is registered, and the value carries
 * the stamp of its registration next to the number. An operation acts on
 * the descriptor only while it is registered under that stamp:
 *
 *   - close ends the registration; a later close, read, write, accept,
 *     send or receive through any copy does nothing to any descriptor and
 *     reports IRON_ERR_NET_CLOSED;
 *   - an operation in progress pins the registration, and the descriptor
 *     is closed only when the last pin is released, so the number cannot
 *     be handed out again while another thread is inside recv or poll on
 *     it. The close shuts the socket down and the waits below run in
 *     slices, so a task blocked on a socket another task closed returns
 *     within one slice with IRON_ERR_NET_CLOSED.
 *
 * A stamp is (generation << 24) | (slot + 1): the slot finds the entry,
 * the generation makes every registration differ from all earlier ones of
 * that slot. Entries are never freed, only reused, so a pin stays valid
 * without the lock.
 *
 * A value with stamp 0 and a descriptor >= 0 was not made by this module:
 * it names a descriptor it does not own (the TLS side of http, the client
 * side of websocket and mysql manage theirs themselves and call the
 * engines below this way). Operations on it act on that number, as they
 * always did. An HttpServer, an HttpConnection and the WebSocket made
 * from one own their socket through a registration here (#1970), by the
 * entry points at "For http and websocket" below. */

#define IRON_NET_SLOT_BITS   24
#define IRON_NET_SLOT_MASK   (((int64_t)1 << IRON_NET_SLOT_BITS) - 1)
#define IRON_NET_WAIT_CLOSED (-2)
#define IRON_NET_WAIT_CANCELLED (-3)
#define IRON_NET_WAIT_SLICE_MS 100

typedef struct IronNetPoller IronNetPoller;

typedef struct IronNetOwned {
    /* Everything here is under it. Operations on two sockets take two
     * locks, so tasks with sockets of their own never wait for each other
     * (#3634). With a poller's lock or the table's it is taken first. */
    iron_spin_t lock;
    int64_t    fd;
    int64_t    stamp;     /* 0: the slot is free */
    int64_t    users;     /* operations in progress */
    atomic_int closing;   /* close was called; the descriptor closes when users is 0 */
    int64_t    next_free; /* slot index, -1: none (under the table's lock) */
    /* The peer of a connection, the bound address of a listener or a UDP
     * socket: what an error of an operation on it names. */
    IronNetAddress address;
    /* The poller that watches the socket, NULL: none (see "Waiting for many
     * sockets"). The links and, for a poll in progress, `interest` are also
     * under the poller's lock. */
    IronNetPoller       *poller;
    struct IronNetOwned *prev_watched, *next_watched;
    int64_t              token;     /* the program's */
    int                  interest;  /* IRON_NET_WATCH_* the program asked for */
    int                  armed;     /* what the system was asked to report */
    int64_t              round;     /* the last wait that found it ready, */
    int64_t              found_at;  /* and its place in what that one gives */
} IronNetOwned;

/* The table: pages of entries that are never moved or freed, so an entry is
 * found without a lock. The lock is for taking a slot and giving it back. */
#define IRON_NET_PAGE_BITS  6
#define IRON_NET_PAGE_SLOTS ((int64_t)1 << IRON_NET_PAGE_BITS)
#define IRON_NET_PAGES      ((int64_t)1 << (IRON_NET_SLOT_BITS - IRON_NET_PAGE_BITS))

static iron_spin_t             g_net_table_lock = IRON_SPIN_INIT;
static _Atomic(IronNetOwned *) g_net_pages[IRON_NET_PAGES];
static int64_t                 g_net_slot_count;
static int64_t                 g_net_free = -1;
static int64_t                 g_net_generation;

/* The entry of a slot, NULL when the table has no such slot yet. */
static IronNetOwned *net_slot(int64_t slot) {
    if (slot < 0 || slot >= IRON_NET_SLOT_MASK) return NULL;
    IronNetOwned *page = atomic_load_explicit(&g_net_pages[slot >> IRON_NET_PAGE_BITS],
                                              memory_order_acquire);
    return page ? &page[slot & (IRON_NET_PAGE_SLOTS - 1)] : NULL;
}

static void net_unlock(IronNetOwned *e) {
    iron_spin_unlock(&e->lock);
}

/* The next stamp of a slot. Call with the table's lock held. */
static int64_t net_next_stamp(int64_t slot) {
    g_net_generation++;
    return (g_net_generation << IRON_NET_SLOT_BITS) | (slot + 1);
}

/* Registers a descriptor this module just opened: its stamp, or 0 when
 * there is no memory for the entry (the caller closes the descriptor).
 * `address`: the other side of a connection, the bound address of any
 * other socket. */
static int64_t iron_net_own(int64_t fd, const IronNetAddress *address) {
    if (fd < 0) return 0;
    int64_t stamp = 0;
    iron_spin_lock(&g_net_table_lock);
    int64_t slot = g_net_free;
    if (slot >= 0) {
        g_net_free = net_slot(slot)->next_free;
    } else if (g_net_slot_count < IRON_NET_SLOT_MASK) {
        if (!net_slot(g_net_slot_count)) {
            IronNetOwned *page = (IronNetOwned *)calloc((size_t)IRON_NET_PAGE_SLOTS, sizeof(*page));
            if (page) {
                atomic_store_explicit(&g_net_pages[g_net_slot_count >> IRON_NET_PAGE_BITS], page,
                                      memory_order_release);
            }
        }
        if (net_slot(g_net_slot_count)) slot = g_net_slot_count++;
    }
    if (slot >= 0) stamp = net_next_stamp(slot);
    iron_spin_unlock(&g_net_table_lock);
    if (stamp == 0) return 0;
    IronNetOwned *e = net_slot(slot);
    iron_spin_lock(&e->lock);
    e->fd = fd;
    e->stamp = stamp;
    e->users = 0;
    e->address = *address;
    atomic_store_explicit(&e->closing, 0, memory_order_release);
    net_unlock(e);
    return stamp;
}

/* The same for a socket whose address the caller does not have. */
static int64_t iron_net_own_fd(int64_t fd, bool peer) {
    IronNetAddress address;
    iron_net_address_of_fd(fd, peer, &address);
    return iron_net_own(fd, &address);
}

/* The entry `stamp` names, locked, while the value still owns `fd`, else
 * NULL. */
static IronNetOwned *net_lock_value(int64_t fd, int64_t stamp) {
    if (stamp <= 0) return NULL;
    IronNetOwned *e = net_slot((stamp & IRON_NET_SLOT_MASK) - 1);
    if (!e) return NULL;
    iron_spin_lock(&e->lock);
    if (e->stamp == stamp && e->fd == fd) return e;
    net_unlock(e);
    return NULL;
}

/* The same for an operation that a close ends: NULL once it was called. */
static IronNetOwned *net_lock_open(int64_t fd, int64_t stamp) {
    IronNetOwned *e = net_lock_value(fd, stamp);
    if (!e || !atomic_load_explicit(&e->closing, memory_order_acquire)) return e;
    net_unlock(e);
    return NULL;
}

/* ── Waiting for many sockets: NetPoller of net.iron (#3609) ────────────
 *
 * A poller watches sockets of this module: epoll on Linux, kqueue on macOS
 * and the BSDs, poll (WSAPoll) elsewhere. It owns none of them. What it
 * watches a socket for lives in the socket's registration above, and the
 * system is asked to report the stamp of that registration, so:
 *
 *   - a close, through any copy of the value, ends the watch while the
 *     descriptor is still open. An epoll set keeps reporting a socket whose
 *     descriptor another process inherited, and could not be told to stop
 *     once the number is gone;
 *   - an event read just before the close names a stamp that no longer
 *     holds and is dropped. It cannot reach a socket that got the number
 *     since.
 *
 * The system is told of a change under the lock of the socket, and a poller
 * has a lock for its list and its wake-up. The wait itself runs without a
 * lock, and what it found is looked up socket by socket.
 *
 * The wake descriptor is watched like a socket, level-triggered. `wake`
 * writes one byte that the wait it ends reads back; `close` leaves its byte
 * there, so it ends every wait. */

#if defined(IRON_NET_POLLER_USE_POLL)
  /* The backend of the systems with neither, for its tests on the others. */
  #define IRON_NET_POLLER_POLL 1
#elif defined(__linux__)
  #define IRON_NET_POLLER_EPOLL 1
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
  #define IRON_NET_POLLER_KQUEUE 1
#else
  #define IRON_NET_POLLER_POLL 1
#endif

#ifdef IRON_NET_POLLER_EPOLL
  #include <sys/epoll.h>
  #include <sys/eventfd.h>
#endif
#ifdef IRON_NET_POLLER_KQUEUE
  #include <sys/event.h>
  #include <sys/time.h>
#endif

#define IRON_NET_WATCH_READ  1
#define IRON_NET_WATCH_WRITE 2
/* One wait gives at most this many sockets; the next gives the others. */
#define IRON_NET_POLLER_BATCH 1024
/* poll looks at the set it was called with: a wait calls it again at least
 * this often, for a change that another waiting task was told of. */
#define IRON_NET_POLLER_SLICE_MS 100

struct IronNetPoller {
    iron_spin_t   lock;         /* for all but the descriptors, which stay */
#ifndef IRON_NET_POLLER_POLL
    int           set;          /* the epoll or kqueue descriptor */
#endif
    int64_t       wake_read, wake_write;    /* the same one for an eventfd */
    bool          signalled;    /* a byte is waiting in wake_read */
    bool          woken;        /* wake was called and no wait took it yet */
    bool          closed;
    int64_t       waiters;
    int64_t       count;
    int64_t       round;        /* waits that looked at events so far */
    IronNetOwned *first;        /* the watched sockets */
};

/* Makes the wake descriptor readable. Call with the poller's lock held. */
static void net_poller_signal_locked(IronNetPoller *p) {
    if (p->signalled) return;
#if defined(IRON_NET_POLLER_EPOLL)
    uint64_t one = 1;
    p->signalled = write((int)p->wake_write, &one, sizeof(one)) == (ssize_t)sizeof(one);
#elif defined(IRON_NET_POLLER_KQUEUE)
    p->signalled = write((int)p->wake_write, "w", 1) == 1;
#else
    p->signalled = send((iron_sock_t)p->wake_write, "w", 1, 0) == 1;
#endif
}

static void net_poller_unsignal_locked(IronNetPoller *p) {
    if (!p->signalled) return;
#if defined(IRON_NET_POLLER_EPOLL)
    uint64_t count;
    if (read((int)p->wake_read, &count, sizeof(count)) > 0) p->signalled = false;
#elif defined(IRON_NET_POLLER_KQUEUE)
    char byte;
    if (read((int)p->wake_read, &byte, 1) == 1) p->signalled = false;
#else
    char byte;
    if (recv((iron_sock_t)p->wake_read, &byte, 1, 0) == 1) p->signalled = false;
#endif
}

/* Has the system report `want` for the socket of `e` instead of what it
 * reports now. 0, or the system's error number. Call with the lock of `e`
 * held; poll is told by net_poller_changed_locked. */
static int net_poller_arm_locked(IronNetPoller *p, IronNetOwned *e, int want) {
    if (want == e->armed) return 0;
#if defined(IRON_NET_POLLER_EPOLL)
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = ((want & IRON_NET_WATCH_READ) ? (uint32_t)EPOLLIN : 0u) |
                ((want & IRON_NET_WATCH_WRITE) ? (uint32_t)EPOLLOUT : 0u);
    ev.data.u64 = (uint64_t)e->stamp;
    /* With nothing asked for, epoll would still report a peer that is
     * gone, over and over. Such a socket is taken out of the set. */
    int op = want == 0 ? EPOLL_CTL_DEL : e->armed == 0 ? EPOLL_CTL_ADD : EPOLL_CTL_MOD;
    if (epoll_ctl(p->set, op, (int)e->fd, &ev) != 0 && op != EPOLL_CTL_DEL) return errno;
#elif defined(IRON_NET_POLLER_KQUEUE)
    int before = e->armed;
    static const struct { int watch; short filter; } filters[2] = {
        { IRON_NET_WATCH_READ, EVFILT_READ }, { IRON_NET_WATCH_WRITE, EVFILT_WRITE } };
    /* What is added first: a refusal leaves what was watched before. */
    for (int adding = 1; adding >= 0; adding--) {
        for (int i = 0; i < 2; i++) {
            int bit = filters[i].watch;
            if ((want & bit) == (e->armed & bit) || ((want & bit) != 0) != adding) continue;
            struct kevent ev;
            EV_SET(&ev, (uintptr_t)e->fd, filters[i].filter, adding ? EV_ADD : EV_DELETE,
                   0, 0, (void *)(intptr_t)e->stamp);
            if (kevent(p->set, &ev, 1, NULL, 0, NULL) != 0 && adding) {
                int refused = errno;
                (void)net_poller_arm_locked(p, e, before);   /* only takes away */
                return refused;
            }
            e->armed = adding ? e->armed | bit : e->armed & ~bit;
        }
    }
#else
    (void)p;
#endif
    e->armed = want;
    return 0;
}

/* The set or what it asks for has changed: a poll in progress looks at the
 * old one. Call with the poller's lock held. */
static void net_poller_changed_locked(IronNetPoller *p) {
#ifdef IRON_NET_POLLER_POLL
    if (p->waiters > 0) net_poller_signal_locked(p);
#else
    (void)p;
#endif
}

/* Ends the watch of a socket, if there is one. Call with its lock held,
 * while the descriptor is open. */
static void net_unwatch_locked(IronNetOwned *e) {
    IronNetPoller *p = e->poller;
    if (!p) return;
    (void)net_poller_arm_locked(p, e, 0);
    iron_spin_lock(&p->lock);
    if (e->prev_watched) e->prev_watched->next_watched = e->next_watched;
    else p->first = e->next_watched;
    if (e->next_watched) e->next_watched->prev_watched = e->prev_watched;
    e->poller = NULL;
    e->prev_watched = e->next_watched = NULL;
    p->count--;
    net_poller_changed_locked(p);
    iron_spin_unlock(&p->lock);
}

/* Ends every watch of a poller that takes no new ones. */
static void net_poller_let_go(IronNetPoller *p) {
    for (;;) {
        iron_spin_lock(&p->lock);
        IronNetOwned *e = p->first;
        iron_spin_unlock(&p->lock);
        if (!e) return;
        /* The socket's lock comes first, so it may have been closed or
         * removed since; its entry is still there. */
        iron_spin_lock(&e->lock);
        if (e->poller == p) net_unwatch_locked(e);
        net_unlock(e);
    }
}

/* Ends the registration. Call with its lock held and no user left; the
 * caller closes the descriptor after unlocking. */
static void net_release_locked(IronNetOwned *e) {
    int64_t slot = (e->stamp & IRON_NET_SLOT_MASK) - 1;
    e->stamp = 0;
    iron_spin_lock(&g_net_table_lock);
    e->next_free = g_net_free;
    g_net_free = slot;
    iron_spin_unlock(&g_net_table_lock);
}

/* Starts an operation on a socket value. Returns 0 when the operation may
 * act on `fd`: *own is the pinned registration (release it with
 * iron_net_unpin), or NULL for a value that owns nothing (stamp 0).
 * Otherwise the error code of the operation: the value never held a
 * socket, or the socket it held was closed. */
static int iron_net_pin(int64_t fd, int64_t stamp, IronNetOwned **own) {
    *own = NULL;
    if (fd < 0) return IRON_ERR_NET_BAD_FD;
    if (stamp == 0) return 0;
    IronNetOwned *e = net_lock_open(fd, stamp);
    if (!e) return IRON_ERR_NET_CLOSED;
    e->users++;
    *own = e;
    net_unlock(e);
    return 0;
}

static void iron_net_unpin(IronNetOwned *own) {
    if (!own) return;
    int64_t to_close = -1;
    iron_spin_lock(&own->lock);
    own->users--;
    if (own->users == 0 && atomic_load_explicit(&own->closing, memory_order_acquire)) {
        to_close = own->fd;
        net_release_locked(own);
    }
    net_unlock(own);
    if (to_close >= 0) IRON_NET_CLOSE(to_close);
}

/* Leaves the endpoint of a socket value in the thread's last error: the
 * one its registration keeps, or, for a value that owns nothing, what the
 * system says of the descriptor. */
static void iron_net_last_endpoint_of(int64_t fd, int64_t stamp, bool peer) {
    /* A loop over a poller ends each round of accepts with a TimedOut that
     * names its listener, so the last text is kept. A stamp is never given
     * twice and its address never changes. */
#ifdef IRON_TASKS_VIRTUAL
    typedef struct { int64_t stamp; char text[IRON_NET_ENDPOINT_CAP]; } Known;
    static IronTaskSlot known_slot;
#define known (*(Known *)iron_task_slot(&known_slot, sizeof(Known)))
#else
    static _Thread_local struct {
        int64_t stamp;
        char    text[IRON_NET_ENDPOINT_CAP];
    } known;
#endif
    if (fd < 0) return;
    IronNetAddress address;
    if (stamp == 0) {
        iron_net_address_of_fd(fd, peer, &address);
    } else {
        IronNetOwned *e = net_lock_value(fd, stamp);
        if (!e) return;
        address = e->address;
        net_unlock(e);
        if (known.stamp == stamp) {
            memcpy(net_last.endpoint, known.text, sizeof(known.text));
            return;
        }
    }
    iron_net_format_sockaddr(&address.any, net_last.endpoint, sizeof(net_last.endpoint));
    if (stamp != 0) {
        memcpy(known.text, net_last.endpoint, sizeof(known.text));
        known.stamp = stamp;
    }
#undef known
}

static bool iron_net_closing(const IronNetOwned *own) {
    return own && atomic_load_explicit(&((IronNetOwned *)own)->closing,
                                       memory_order_acquire) != 0;
}

/* Closes the socket of a value. Only the first close of a registration
 * does anything; `wake` shuts the socket down first even when no
 * operation is in progress (a listener, see Iron_tcplistener_close). */
static void iron_net_close_value(int64_t fd, int64_t stamp, bool wake) {
    if (fd < 0) return;
    if (stamp == 0) {
        /* Not a socket of this module: the caller names the descriptor. */
        if (wake) {
#ifdef _WIN32
            shutdown((SOCKET)fd, SD_BOTH);
#else
            shutdown((int)fd, SHUT_RDWR);
#endif
        }
        IRON_NET_CLOSE(fd);
        return;
    }
    bool close_now = false;
    IronNetOwned *e = net_lock_open(fd, stamp);
    if (!e) return;
    net_unwatch_locked(e);
    atomic_store_explicit(&e->closing, 1, memory_order_release);
    /* Under the lock the descriptor is still this registration's: an
     * unpin closes it only after it saw `closing` under the same lock. */
    if (wake || e->users > 0) {
#ifdef _WIN32
        shutdown((SOCKET)fd, SD_BOTH);
#else
        shutdown((int)fd, SHUT_RDWR);
#endif
#ifdef IRON_TASKS_VIRTUAL
        iron_task_fd_wake((int)fd);
#endif
    }
    if (e->users == 0) {
        net_release_locked(e);
        close_now = true;
    }
    net_unlock(e);
    if (close_now) IRON_NET_CLOSE(fd);
}

#ifdef IRON_TASKS_VIRTUAL
static bool net_closing_now(const void *own) { return iron_net_closing((const IronNetOwned *)own); }
#endif

/* iron_net_poll for an operation on a pinned socket: waits in slices and
 * returns IRON_NET_WAIT_CLOSED once another holder of the value closed
 * it, and IRON_NET_WAIT_CANCELLED once the task was asked to stop
 * (#3348). Closing a descriptor does not wake a poll on it, and the shutdown
 * does not wake every kind of socket on every system. */
static int iron_net_wait(int64_t fd, short events, int timeout_ms,
                         const IronNetOwned *own) {
    for (;;) {
        if (iron_net_closing(own)) return IRON_NET_WAIT_CLOSED;
        if (iron_task_cancelled()) return IRON_NET_WAIT_CANCELLED;
#ifdef IRON_TASKS_VIRTUAL
        /* A close and a cancelled group wake the task, so it waits in one
         * piece. Whoever has an entry tries again and may find the socket not
         * ready after all; a connect cannot, and is served by the poll below. */
        if (own) {
            iron_sched_refuse("a socket");
            int how = iron_task_wait_fd((int)fd, events, timeout_ms, net_closing_now, own);
            if (how != IRON_FD_SYSTEM) {
                if (iron_net_closing(own)) return IRON_NET_WAIT_CLOSED;
                if (iron_task_cancelled()) return IRON_NET_WAIT_CANCELLED;
                return how == IRON_FD_LATE ? 0 : 1;
            }
        }
#endif
        int slice = own && timeout_ms > IRON_NET_WAIT_SLICE_MS ? IRON_NET_WAIT_SLICE_MS : timeout_ms;
        slice = iron_task_wait_slice(slice);
        int rc = iron_net_poll(fd, events, slice);
        if (iron_net_closing(own)) return IRON_NET_WAIT_CLOSED;
        if (rc != 0) return rc;
        timeout_ms -= slice;
        if (timeout_ms <= 0) return 0;
    }
}

/* The error of an iron_net_wait that did not find the socket ready. */
static Iron_NetError iron_net_wait_error(int rc) {
    if (rc == 0) return iron_net_err_timeout();
    if (rc == IRON_NET_WAIT_CLOSED) return iron_net_err_code(IRON_ERR_NET_CLOSED);
    if (rc == IRON_NET_WAIT_CANCELLED) return iron_net_err_cancelled();
    return iron_net_err_from_last();
}

/* ── Iron_Net_tcp_listen_result equivalent ───────────────────────────── */

#ifdef IRON_TASKS_VIRTUAL
/* A lookup may ask a server and wait for it, without a descriptor to watch. */
static int net_getaddrinfo(const char *host, const char *service, const struct addrinfo *hints, struct addrinfo **out) {
    IRON_MAY_BLOCK
    return getaddrinfo(host, service, hints, out);
}
#define getaddrinfo net_getaddrinfo
#endif

/* Build a service string from an integer port so getaddrinfo(AI_NUMERICSERV)
 * can resolve it without DNS. */
static void port_to_service(int64_t port, char *out, size_t cap) {
    if (port < 0) port = 0;
    if (port > 65535) port = 65535;
    /* No snprintf on the hot path: do a manual unsigned-int→string. */
    char buf[8];
    int len = 0;
    if (port == 0) {
        buf[len++] = '0';
    } else {
        uint32_t v = (uint32_t)port;
        while (v > 0 && len < 8) {
            buf[len++] = (char)('0' + (v % 10));
            v /= 10;
        }
    }
    size_t w = 0;
    while (len > 0 && w + 1 < cap) {
        out[w++] = buf[--len];
    }
    out[w] = '\0';
}

/* A port outside 0..65535 is an error, not clamped or wrapped into a
 * different port (#602). */
static bool iron_net_port_ok(int64_t port) {
    return port >= 0 && port <= 65535;
}

/* A host name holding a zero byte would be looked up as its prefix. */
static bool iron_net_host_ok(const Iron_String *host) {
    size_t n = iron_string_byte_len(host);
    return n == 0 || memchr(iron_string_cstr(host), '\0', n) == NULL;
}

Iron_Result_TcpListener_Error iron_net_tcp_listen_raw(Iron_String host, int64_t port) {
    Iron_Result_TcpListener_Error out;
    out.v0.fd = -1;
    out.v0.stamp = 0;
    out.v1    = iron_net_err_none();

    if (!iron_net_port_ok(port)) {
        out.v1 = iron_net_err_argument("port");
        return out;
    }
    if (!iron_net_host_ok(&host)) {
        net_last.argument = "host";
        out.v1 = iron_net_err_code(IRON_ERR_NET_ADDR_NOT_AVAIL);
        return out;
    }
    const char *host_c = iron_string_cstr(&host);
    if (!host_c) host_c = "";

    char service[8];
    port_to_service(port, service, sizeof(service));

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family   = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags    = AI_PASSIVE | AI_NUMERICSERV;

    struct addrinfo *res = NULL;
    int gai = getaddrinfo(host_c[0] ? host_c : NULL, service, &hints, &res);
    if (gai != 0 || !res) {
        if (res) freeaddrinfo(res);
        out.v1 = iron_net_err_resolve(gai, IRON_ERR_NET_ADDR_NOT_AVAIL);
        return out;
    }

    iron_sock_t listen_fd = IRON_INVALID_SOCK;
    int last_err = 0;
    for (struct addrinfo *ai = res; ai != NULL; ai = ai->ai_next) {
        /* The address this candidate names: what a failure reports. */
        iron_net_format_sockaddr(ai->ai_addr, net_last.endpoint, sizeof(net_last.endpoint));
        iron_sock_t s = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (s == IRON_INVALID_SOCK) { last_err = IRON_NET_LAST_ERR(); continue; }

        /* INFRA-08: when the user asked for "::" explicitly, put the
         * listener in dual-stack mode. The setsockopt is a no-op on
         * AF_INET sockets so the check on ai_family is the gate. */
        if (ai->ai_family == AF_INET6) {
            int refused = iron_net_set_flag(s, IPPROTO_IPV6, IPV6_V6ONLY, 0);
            if (refused) {
                last_err = refused;
                IRON_NET_CLOSE((int64_t)s);
                continue;
            }
        }

        /* On POSIX SO_REUSEADDR lets a listener take a port whose earlier
         * connections are still in TIME_WAIT (a server that restarts); a
         * port that has a listener is still refused with EADDRINUSE.
         *
         * On Windows the option means something else: the bind succeeds on
         * a port that already has a listener, and which of the two then
         * gets a connection is not defined. A listen on a port in use
         * returned a listener there instead of NetError.AddressInUse
         * (#2025). Windows needs no option to bind a port right after its
         * listener closed, so none is set. */
#ifndef _WIN32
        int refused = iron_net_set_flag(s, SOL_SOCKET, SO_REUSEADDR, 1);
        if (refused) {
            last_err = refused;
            IRON_NET_CLOSE((int64_t)s);
            continue;
        }
#endif

        if (bind(s, ai->ai_addr, (socklen_t)ai->ai_addrlen) != 0) {
            last_err = IRON_NET_LAST_ERR();
            IRON_NET_CLOSE((int64_t)s);
            continue;
        }
        if (listen(s, SOMAXCONN) != 0) {
            last_err = IRON_NET_LAST_ERR();
            IRON_NET_CLOSE((int64_t)s);
            continue;
        }
        /* Make the listener non-blocking so accept-with-timeout works. */
        if (iron_net_set_nonblocking((int64_t)s) != 0) {
            last_err = IRON_NET_LAST_ERR();
            IRON_NET_CLOSE((int64_t)s);
            continue;
        }

        listen_fd = s;
        break;
    }
    freeaddrinfo(res);

    if (listen_fd == IRON_INVALID_SOCK) {
        out.v1 = last_err == 0 ? iron_net_err_code(IRON_ERR_NET_UNKNOWN)
                               : iron_net_err_of(last_err);
        return out;
    }

    out.v0.fd = (int64_t)listen_fd;
    out.v1    = iron_net_err_none();
    return out;
}

Iron_Result_TcpListener_Error Iron_Net_tcp_listen_result(Iron_String host, int64_t port) {
    Iron_Result_TcpListener_Error out = iron_net_tcp_listen_raw(host, port);
    if (out.v0.fd < 0) return out;
    out.v0.stamp = iron_net_own_fd(out.v0.fd, false);
    if (out.v0.stamp == 0) {
        IRON_NET_CLOSE(out.v0.fd);
        out.v0.fd = -1;
        out.v1 = iron_net_err_code(IRON_ERR_NET_NO_MEMORY);
    }
    return out;
}

/* Looks a name up without waiting past the deadline ("Name lookup with a
 * deadline", below). `service` is a port in digits, or "". True when the
 * system answered: *eai is its code, and *found the addresses (to free with
 * freeaddrinfo) when that is 0. False when the caller stopped waiting, for
 * the reason in *stopped. */
static bool net_resolve(const Iron_String *name, const char *service, Iron_Deadline dl,
                        struct addrinfo **found, int *eai, Iron_NetError *stopped);

/* ── Iron_Net_tcp_dial — non-blocking connect with deadline ──────────── */

Iron_Result_TcpSocket_Error iron_net_tcp_dial_raw(Iron_String host, int64_t port, int64_t timeout) {
    Iron_Result_TcpSocket_Error out;
    out.v0.fd = -1;
    out.v0.stamp = 0;
    out.v1    = iron_net_err_none();

    if (!iron_net_port_ok(port)) {
        out.v1 = iron_net_err_argument("port");
        return out;
    }
    if (!iron_net_host_ok(&host)) {
        net_last.argument = "host";
        out.v1 = iron_net_err_code(IRON_ERR_NET_ADDR_NOT_AVAIL);
        return out;
    }

    char service[8];
    port_to_service(port, service, sizeof(service));

    /* One budget for the lookup and every address it gives (#1906). */
    Iron_Deadline dl = Iron_deadline_from_timeout_ms(timeout);

    struct addrinfo *res = NULL;
    int gai = 0;
    if (!net_resolve(&host, service, dl, &res, &gai, &out.v1)) return out;
    if (gai != 0 || !res) {
        if (res) freeaddrinfo(res);
        out.v1 = iron_net_err_resolve(gai, IRON_ERR_NET_ADDR_NOT_AVAIL);
        return out;
    }

    /* Every address is tried in turn. When none connects, the failure
     * reported is that of the last one tried, with its address: a system
     * error number, or the end of the budget (`fail_sys` 0). The code the
     * other modules see keeps its old precedence: a timeout only when no
     * address failed for another reason, "refused" when nothing was
     * recorded. */
    int  last_translated = 0;
    bool any_timeout     = false;
    int  fail_sys        = 0;
    bool fail_timeout    = false;

    const struct addrinfo *tried = res;

    for (struct addrinfo *ai = res; ai != NULL; ai = ai->ai_next) {
        tried = ai;
        fail_sys = 0;
        fail_timeout = false;
#ifdef __linux__
        iron_sock_t s = socket(ai->ai_family, ai->ai_socktype | SOCK_NONBLOCK, ai->ai_protocol);
#else
        iron_sock_t s = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
#endif
        if (s == IRON_INVALID_SOCK) {
            fail_sys = IRON_NET_LAST_ERR();
            last_translated = iron_net_translate_sys(fail_sys);
            continue;
        }
#ifndef __linux__
        if (iron_net_set_nonblocking((int64_t)s) != 0) {
            fail_sys = IRON_NET_LAST_ERR();
            last_translated = iron_net_translate_sys(fail_sys);
            IRON_NET_CLOSE((int64_t)s);
            continue;
        }
#endif

        int rc = connect(s, ai->ai_addr, (socklen_t)ai->ai_addrlen);
        if (rc == 0) {
            out.v0.fd = (int64_t)s;
            out.v1    = iron_net_err_none();
            freeaddrinfo(res);
            return out;
        }
        int cerr = IRON_NET_LAST_ERR();
        if (cerr != IRON_NET_EINPROGRESS && cerr != IRON_NET_EWOULDBLOCK) {
            fail_sys = cerr;
            last_translated = iron_net_translate_sys(cerr);
            IRON_NET_CLOSE((int64_t)s);
            continue;
        }

        /* In-progress — wait for POLLOUT up to the remaining budget. */
        int rem = Iron_deadline_remaining_ms(dl);
        if (rem <= 0) {
            IRON_NET_CLOSE((int64_t)s);
            any_timeout = true;
            fail_timeout = true;
            continue;
        }
        int pr = iron_net_wait((int64_t)s, POLLOUT, rem, NULL);
        if (pr == IRON_NET_WAIT_CANCELLED) {
            IRON_NET_CLOSE((int64_t)s);
            freeaddrinfo(res);
            out.v1 = iron_net_err_cancelled();
            return out;
        }
        if (pr == 0) {
            IRON_NET_CLOSE((int64_t)s);
            any_timeout = true;
            fail_timeout = true;
            continue;
        }
        if (pr < 0) {
            fail_sys = IRON_NET_LAST_ERR();
            last_translated = iron_net_translate_sys(fail_sys);
            IRON_NET_CLOSE((int64_t)s);
            continue;
        }

        /* Pitfall 1: check SO_ERROR to distinguish real success from
         * async failure. */
        int so_err = 0;
        socklen_t so_len = sizeof(so_err);
        if (getsockopt(s, SOL_SOCKET, SO_ERROR, (char*)&so_err, &so_len) != 0) {
            fail_sys = IRON_NET_LAST_ERR();
            last_translated = iron_net_translate_sys(fail_sys);
            IRON_NET_CLOSE((int64_t)s);
            continue;
        }
        if (so_err != 0) {
            fail_sys = so_err;
            last_translated = iron_net_translate_sys(so_err);
            IRON_NET_CLOSE((int64_t)s);
            continue;
        }

        /* Connected. */
        out.v0.fd = (int64_t)s;
        out.v1    = iron_net_err_none();
        freeaddrinfo(res);
        return out;
    }

    iron_net_format_sockaddr(tried->ai_addr, net_last.endpoint, sizeof(net_last.endpoint));
    freeaddrinfo(res);

    if (any_timeout && last_translated == 0) {
        out.v1 = iron_net_err_timeout();
    } else if (last_translated != 0) {
        out.v1 = iron_net_err_code(last_translated);
    } else {
        out.v1 = iron_net_err_code(IRON_ERR_NET_CONN_REFUSED);
    }
    /* What the Iron side reports: the last address tried. */
    net_last.sys = fail_sys;
    net_last.iron_code = fail_timeout ? IRON_ERR_NET_TIMEOUT
                       : fail_sys != 0 ? iron_net_translate_sys(fail_sys)
                       : IRON_ERR_NET_UNKNOWN;
    return out;
}

/* A connection this module opened becomes a TcpSocket that owns it. */
static Iron_Result_TcpSocket_Error iron_net_own_socket(Iron_Result_TcpSocket_Error out,
                                                       const IronNetAddress *peer) {
    if (out.v0.fd < 0) return out;
    out.v0.stamp = peer ? iron_net_own(out.v0.fd, peer) : iron_net_own_fd(out.v0.fd, true);
    if (out.v0.stamp == 0) {
        IRON_NET_CLOSE(out.v0.fd);
        out.v0.fd = -1;
        out.v1 = iron_net_err_code(IRON_ERR_NET_NO_MEMORY);
    }
    return out;
}

Iron_Result_TcpSocket_Error Iron_Net_tcp_dial_result(Iron_String host, int64_t port, int64_t timeout) {
    return iron_net_own_socket(iron_net_tcp_dial_raw(host, port, timeout), NULL);
}

/* ── accept with deadline ────────────────────────────────────────────── */

static Iron_Result_TcpSocket_Error iron_net_accept_engine(int64_t lfd,
                                                          const IronNetOwned *own,
                                                          int64_t timeout,
                                                          IronNetAddress *peer) {
    Iron_Result_TcpSocket_Error out;
    out.v0.fd = -1;
    out.v0.stamp = 0;
    out.v1    = iron_net_err_none();

    Iron_Deadline dl = Iron_deadline_from_timeout_ms(timeout);

    for (;;) {
        memset(peer, 0, sizeof(*peer));
        socklen_t peer_len = sizeof(*peer);
#ifdef __linux__
        iron_sock_t cfd = accept4((iron_sock_t)lfd, &peer->any, &peer_len, SOCK_NONBLOCK);
#else
        iron_sock_t cfd = accept((iron_sock_t)lfd, &peer->any, &peer_len);
#endif
        if (cfd != IRON_INVALID_SOCK) {
#ifndef __linux__
            if (iron_net_set_nonblocking((int64_t)cfd) != 0) {
                int refused = IRON_NET_LAST_ERR();
                IRON_NET_CLOSE((int64_t)cfd);
                out.v1 = iron_net_err_of(refused);
                return out;
            }
#endif
            out.v0.fd = (int64_t)cfd;
            out.v1    = iron_net_err_none();
            return out;
        }
        int e = IRON_NET_LAST_ERR();
        if (iron_net_closing(own)) {
            out.v1 = iron_net_err_code(IRON_ERR_NET_CLOSED);
            return out;
        }
        if (e != IRON_NET_EWOULDBLOCK
#ifndef _WIN32
            && e != EAGAIN && e != EINTR
#endif
            ) {
            out.v1 = iron_net_err_of(e);
            return out;
        }
        int rem = Iron_deadline_remaining_ms(dl);
        if (rem <= 0) {
            out.v1 = iron_net_err_timeout();
            return out;
        }
        /* Wait in slices: a listener closed by another task (the shutdown
         * pattern of the guide) is noticed within one slice even where
         * closing it does not wake the poll (macOS). */
#ifdef IRON_TASKS_VIRTUAL
        int rc = iron_net_wait(lfd, POLLIN, rem, own);  /* (the close wakes it) */
#else
        int rc = iron_net_wait(lfd, POLLIN, rem > 100 ? 100 : rem, own);
#endif
        if (rc == 0) continue;
        if (rc < 0) {
            out.v1 = iron_net_wait_error(rc);
            return out;
        }
        /* Ready — loop to retry accept. */
    }
}

Iron_Result_TcpSocket_Error Iron_TcpListener_accept_result(Iron_TcpListener l, int64_t timeout) {
    IronNetOwned *own;
    int refused = iron_net_pin(l.fd, l.stamp, &own);
    if (refused) {
        Iron_Result_TcpSocket_Error out;
        out.v0.fd = -1;
        out.v0.stamp = 0;
        out.v1 = iron_net_err_code(refused);
        return out;
    }
    IronNetAddress peer;
    Iron_Result_TcpSocket_Error out = iron_net_accept_engine(l.fd, own, timeout, &peer);
    iron_net_unpin(own);
    /* A listener that owns nothing accepts for a module that manages the
     * descriptors itself: the connection is not registered either. */
    return l.stamp != 0 ? iron_net_own_socket(out, &peer) : out;
}

/* ── Raw recv/send work engines ──────────────────────────────────────── */

static Iron_Result_Int_Error iron_net_recv_engine(int64_t fd, const IronNetOwned *own,
                                                  uint8_t *buf, int64_t cap,
                                                  int64_t timeout);
static Iron_Result_Int_Error iron_net_send_engine(int64_t fd, const IronNetOwned *own,
                                                  const uint8_t *buf, int64_t len,
                                                  int64_t timeout);

Iron_Result_Int_Error Iron_net_tcp_recv_bytes(Iron_TcpSocket s,
                                                uint8_t *buf,
                                                int64_t cap,
                                                int64_t timeout) {
    Iron_Result_Int_Error out;
    out.v0 = 0;
    out.v1 = iron_net_err_none();

    if (!buf || cap <= 0) return out;

    IronNetOwned *own;
    int refused = iron_net_pin(s.fd, s.stamp, &own);
    if (refused) {
        out.v1 = iron_net_err_code(refused);
        return out;
    }
    out = iron_net_recv_engine(s.fd, own, buf, cap, timeout);
    iron_net_unpin(own);
    return out;
}

static Iron_Result_Int_Error iron_net_recv_engine(int64_t fd,
                                                  const IronNetOwned *own,
                                                  uint8_t *buf,
                                                  int64_t cap,
                                                  int64_t timeout) {
    Iron_Result_Int_Error out;
    out.v0 = 0;
    out.v1 = iron_net_err_none();

    /* Most calls find the socket ready and need no clock: the budget starts
     * with the first try that would have to wait. */
    Iron_Deadline dl;
    bool timed = false;

    for (;;) {
#ifdef _WIN32
        int n = recv((SOCKET)fd, (char*)buf, (int)cap, 0);
#else
        ssize_t n = recv((int)fd, (char*)buf, (size_t)cap, 0);
#endif
        int e = n < 0 ? IRON_NET_LAST_ERR() : 0;
        /* What the socket reports once another holder closed it (an end
         * of stream, a reset) is that close, not something the peer did. */
        if (n <= 0 && iron_net_closing(own)) {
            out.v1 = iron_net_err_code(IRON_ERR_NET_CLOSED);
            return out;
        }
        if (n >= 0) {
            out.v0 = (int64_t)n;
            out.v1 = iron_net_err_none();
            return out;
        }
#ifndef _WIN32
        if (e == EINTR) continue;
#endif
        if (e != IRON_NET_EWOULDBLOCK
#ifndef _WIN32
            && e != EAGAIN
#endif
            ) {
            out.v1 = iron_net_err_of(e);
            return out;
        }
        if (!timed) {
            dl = Iron_deadline_from_timeout_ms(timeout);
            timed = true;
        }
        int rem = Iron_deadline_remaining_ms(dl);
        if (rem <= 0) {
            out.v1 = iron_net_err_timeout();
            return out;
        }
        int rc = iron_net_wait(fd, POLLIN, rem, own);
        if (rc <= 0) {
            out.v1 = iron_net_wait_error(rc);
            return out;
        }
    }
}

Iron_Result_Int_Error Iron_net_tcp_send_bytes(Iron_TcpSocket s,
                                                const uint8_t *buf,
                                                int64_t len,
                                                int64_t timeout) {
    Iron_Result_Int_Error out;
    out.v0 = 0;
    out.v1 = iron_net_err_none();

    if (!buf || len <= 0) return out;

    IronNetOwned *own;
    int refused = iron_net_pin(s.fd, s.stamp, &own);
    if (refused) {
        out.v1 = iron_net_err_code(refused);
        return out;
    }
    out = iron_net_send_engine(s.fd, own, buf, len, timeout);
    iron_net_unpin(own);
    return out;
}

#ifdef _WIN32
#define IRON_NET_WIN_SEND_MAX (64 * 1024)
#endif

static Iron_Result_Int_Error iron_net_send_engine(int64_t fd,
                                                  const IronNetOwned *own,
                                                  const uint8_t *buf,
                                                  int64_t len,
                                                  int64_t timeout) {
    Iron_Result_Int_Error out;
    out.v0 = 0;
    out.v1 = iron_net_err_none();

    Iron_Deadline dl;       /* started by the first try, as in a read */
    bool timed = false;

    for (;;) {
#ifdef _WIN32
        /* One send takes at most IRON_NET_WIN_SEND_MAX bytes. Windows
         * accepts the whole buffer of a send on a non-blocking socket as
         * soon as the socket's send buffer has any room, whatever the size:
         * a write of 64 MiB to a peer that reads nothing returned at once
         * with all of it held by the system, where POSIX takes what fits
         * and the write then waits and ends with its time limit (#2025).
         * In pieces of the send buffer's default size, the system holds at
         * most that buffer and one piece, the next send waits for room, and
         * the limit of a write means the same on every system. The callers
         * already continue after a partial send. It also keeps the length
         * within the int that send takes. */
        int piece = len > IRON_NET_WIN_SEND_MAX ? IRON_NET_WIN_SEND_MAX : (int)len;
        int n = send((SOCKET)fd, (const char*)buf, piece, 0);
#else
        ssize_t n = send((int)fd, (const char*)buf, (size_t)len, 0);
#endif
        int e = n < 0 ? IRON_NET_LAST_ERR() : 0;
        if (n < 0 && iron_net_closing(own)) {
            out.v1 = iron_net_err_code(IRON_ERR_NET_CLOSED);
            return out;
        }
        if (n >= 0) {
            out.v0 = (int64_t)n;
            out.v1 = iron_net_err_none();
            return out;
        }
#ifndef _WIN32
        if (e == EINTR) continue;
#endif
        if (e != IRON_NET_EWOULDBLOCK
#ifndef _WIN32
            && e != EAGAIN
#endif
            ) {
            out.v1 = iron_net_err_of(e);
            return out;
        }
        if (!timed) {
            dl = Iron_deadline_from_timeout_ms(timeout);
            timed = true;
        }
        int rem = Iron_deadline_remaining_ms(dl);
        if (rem <= 0) {
            out.v1 = iron_net_err_timeout();
            return out;
        }
        int rc = iron_net_wait(fd, POLLOUT, rem, own);
        if (rc <= 0) {
            out.v1 = iron_net_wait_error(rc);
            return out;
        }
    }
}

/* ── read/write on Iron_String buffers ───────────────────────────────── */

/* One read of up to `max_bytes`. *ended is set when the peer closed the
 * stream (which is not what an empty result for max_bytes 0 means). */
static Iron_Result_String_NetError iron_net_read_string(Iron_TcpSocket s, int64_t max_bytes,
                                                        int64_t timeout, bool *ended) {
    Iron_Result_String_NetError out;
    out.v0 = iron_string_from_cstr("", 0);
    out.v1 = iron_net_err_none();
    *ended = false;
    if (max_bytes < 0 || (uint64_t)max_bytes > (uint64_t)(SIZE_MAX - 1)) {
        out.v1 = iron_net_err_argument("max_bytes");
        return out;
    }
    if (max_bytes == 0) return out;

    /* A read returns what one recv gives, never more than 1 MiB: the
     * buffer is not sized from a large max_bytes (#602). */
    int64_t cap = max_bytes < (int64_t)(1 << 20) ? max_bytes : (int64_t)(1 << 20);
    uint8_t on_stack[4096];
    uint8_t *buffer = cap <= (int64_t)sizeof(on_stack) ? on_stack : (uint8_t *)malloc((size_t)cap);
    if (!buffer) {
        out.v1 = iron_net_err_code(IRON_ERR_NET_NO_MEMORY);
        return out;
    }
    Iron_Result_Int_Error received = Iron_net_tcp_recv_bytes(
        s, buffer, cap, timeout);
    if (received.v1.code == 0 && received.v0 > 0) {
        out.v0 = iron_string_from_cstr((const char *)buffer, (size_t)received.v0);
    }
    if (received.v1.code == 0 && received.v0 == 0) *ended = true;
    out.v1 = received.v1;
    if (buffer != on_stack) free(buffer);
    return out;
}

Iron_Result_String_NetError Iron_TcpSocket_read_string_result(Iron_TcpSocket s,
                                                               int64_t max_bytes,
                                                               int64_t timeout) {
    bool ended;
    return iron_net_read_string(s, max_bytes, timeout, &ended);
}

/* Writes the whole buffer within one deadline (the sockets are
 * non-blocking, so one send may take only part of it): the result is the
 * byte count, equal to the length on success; on an error or timeout it
 * is what was written before it (#602). */
Iron_Result_Int_Error Iron_TcpSocket_write_string_result(Iron_TcpSocket s, Iron_String buf,
                                                          int64_t timeout) {
    const uint8_t *base = (const uint8_t *)iron_string_cstr(&buf);
    int64_t        len  = (int64_t)iron_string_byte_len(&buf);
    Iron_Result_Int_Error out;
    out.v0 = 0;
    out.v1 = iron_net_err_none();
    if (len > 0 && timeout > 0) {
        /* What fits at once, which is mostly all of it, needs no clock. */
        Iron_Result_Int_Error all = Iron_net_tcp_send_bytes(s, base, len, 0);
        if (all.v1.code != 0 && all.v1.code != IRON_ERR_NET_TIMEOUT) {
            out.v1 = all.v1;
            return out;
        }
        out.v0 = all.v0;
        if (out.v0 == len) return out;
    }
    Iron_Deadline  dl   = Iron_deadline_from_timeout_ms(timeout);
    while (out.v0 < len) {
        int64_t budget = timeout <= 0 ? 0 : (int64_t)Iron_deadline_remaining_ms(dl);
        if (timeout > 0 && budget <= 0) {
            out.v1 = iron_net_err_timeout();
            return out;
        }
        Iron_Result_Int_Error part = Iron_net_tcp_send_bytes(
            s, base + out.v0, len - out.v0, timeout <= 0 ? 0 : budget);
        if (part.v1.code != 0) {
            out.v1 = part.v1;
            return out;
        }
        if (part.v0 <= 0) {
            out.v1 = iron_net_err_timeout();
            return out;
        }
        out.v0 += part.v0;
    }
    return out;
}

/* ── close: the first close of a socket closes it, a later one through
 * any copy of the value does nothing (iron_net_close_value) ─────────── */

void Iron_tcpsocket_close(Iron_TcpSocket s) {
    iron_net_close_value(s.fd, s.stamp, false);
}

/* Close a connection the peer may still be writing to (a server that
 * answers a request it rejected, an oversized header or body, without
 * reading all of it). Closing a socket with unread input resets the
 * connection, and the reset can destroy the response before the peer has
 * read it. So the write side is shut down first and what the peer still
 * sends is read and dropped, bounded in time (a 50 ms gap ends it, 1 s at
 * most) and size (1 MiB). The descriptor is the caller's alone: its
 * registration has ended and nothing else can reach it. */
static void iron_net_linger_and_close(int64_t fd) {
#ifdef _WIN32
    shutdown((SOCKET)fd, SD_SEND);
#else
    shutdown((int)fd, SHUT_WR);
#endif
    char buf[4096];
    size_t total = 0;
    Iron_Deadline dl = Iron_deadline_from_timeout_ms(1000);
    for (;;) {
        int rem = Iron_deadline_remaining_ms(dl);
        if (rem <= 0 || total > ((size_t)1 << 20)) break;
        int rc = iron_net_poll(fd, POLLIN, rem < 50 ? rem : 50);
        if (rc <= 0) break;
#ifdef _WIN32
        int n = recv((SOCKET)fd, buf, (int)sizeof(buf), 0);
#else
        ssize_t n = recv((int)fd, buf, sizeof(buf), 0);
#endif
        if (n <= 0) break;
        total += (size_t)n;
    }
    IRON_NET_CLOSE(fd);
}

void iron_net_close_lingering(int64_t fd, int64_t stamp, bool only_if_input) {
    if (fd < 0 || stamp == 0) return;
    IronNetOwned *e = net_lock_open(fd, stamp);
    if (!e) return;
    net_unwatch_locked(e);
    atomic_store_explicit(&e->closing, 1, memory_order_release);
    if (e->users > 0) {
        /* Another task is reading or writing: wake it; the descriptor is
         * closed when it leaves (iron_net_unpin). */
#ifdef _WIN32
        shutdown((SOCKET)fd, SD_BOTH);
#else
        shutdown((int)fd, SHUT_RDWR);
#endif
        net_unlock(e);
        return;
    }
    /* The registration ends here, so no value names the descriptor any
     * more; it stays open, and so its number stays taken, until the close
     * below. */
    net_release_locked(e);
    net_unlock(e);
    if (only_if_input) {
#ifdef _WIN32
        u_long avail = 0;
        bool waiting = ioctlsocket((SOCKET)fd, FIONREAD, &avail) == 0 && avail > 0;
#else
        char b;
        bool waiting = recv((int)fd, &b, 1, MSG_PEEK | MSG_DONTWAIT) > 0;
#endif
        if (!waiting) {
            IRON_NET_CLOSE(fd);
            return;
        }
    }
    iron_net_linger_and_close(fd);
}

/* ── For http and websocket (iron_net.h) ─────────────────────────────── */

int64_t iron_net_adopt(int64_t fd, bool peer) {
    return iron_net_own_fd(fd, peer);
}

void iron_net_set_nodelay(int64_t fd) {
#ifdef _WIN32
    BOOL one = TRUE;
    (void)setsockopt((SOCKET)fd, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof(one));
#else
    int one = 1;
    (void)setsockopt((int)fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#endif
}

int iron_net_hold(int64_t fd, int64_t stamp, void **hold) {
    IronNetOwned *own = NULL;
    *hold = NULL;
    if (fd < 0) return IRON_ERR_NET_BAD_FD;
    /* A value of those modules that owns nothing holds no socket. */
    if (stamp == 0) return IRON_ERR_NET_CLOSED;
    int code = iron_net_pin(fd, stamp, &own);
    *hold = own;
    return code;
}

void iron_net_release(void *hold) {
    iron_net_unpin((IronNetOwned *)hold);
}

bool iron_net_hold_closing(const void *hold) {
    return iron_net_closing((const IronNetOwned *)hold);
}

int64_t iron_net_restamp(int64_t fd, int64_t stamp) {
    int64_t fresh = 0;
    if (fd < 0 || stamp == 0) return 0;
    IronNetOwned *e = net_lock_open(fd, stamp);
    if (e) {
        /* The entry stays where it is, so an operation in progress keeps
         * its pin; only the name changes. */
        net_unwatch_locked(e);
        iron_spin_lock(&g_net_table_lock);
        fresh = net_next_stamp((stamp & IRON_NET_SLOT_MASK) - 1);
        iron_spin_unlock(&g_net_table_lock);
        e->stamp = fresh;
        net_unlock(e);
    }
    return fresh;
}

bool iron_net_hold_names(const void *hold, int64_t stamp) {
    IronNetOwned *own = (IronNetOwned *)hold;
    if (!own) return false;
    iron_spin_lock(&own->lock);
    bool names = own->stamp == stamp &&
        !atomic_load_explicit(&own->closing, memory_order_acquire);
    net_unlock(own);
    return names;
}

void Iron_tcplistener_close(Iron_TcpListener l) {
    /* Wake a task blocked in accept on this listener (the guide's
     * shutdown pattern: close the server to wake the accept loop). close
     * alone leaves a poll() in another thread waiting for its timeout on
     * Linux; shutdown makes the socket readable and accept fail. */
    iron_net_close_value(l.fd, l.stamp, true);
}

/* ═══════════════════════════════════════════════════════════════════════════
 * Phase 59 P03: UDP + IP address wrappers
 * ═══════════════════════════════════════════════════════════════════════════ */

/* ── IPv4 parse/format ─────────────────────────────────────────────────── */

/* Iron_IPv4Addr is layout-compatible with the compiler-emitted
 * `struct Iron_IPv4Addr { int64_t a, b, c, d; }`. The low byte of each
 * int64 field holds the actual octet; the upper 7 bytes are zeros.
 * inet_pton/inet_ntop operate on a contiguous uint8_t[4], so we
 * marshal in/out explicitly. */

static void ipv4_octets_from_bytes(Iron_IPv4Addr *a, const uint8_t octets[4]) {
    a->a = (int64_t)octets[0];
    a->b = (int64_t)octets[1];
    a->c = (int64_t)octets[2];
    a->d = (int64_t)octets[3];
}

static void ipv4_octets_to_bytes(Iron_IPv4Addr a, uint8_t octets[4]) {
    octets[0] = (uint8_t)(a.a & 0xff);
    octets[1] = (uint8_t)(a.b & 0xff);
    octets[2] = (uint8_t)(a.c & 0xff);
    octets[3] = (uint8_t)(a.d & 0xff);
}

Iron_Result_IPv4Addr_NetError Iron_Net_ipv4addr_parse_result(Iron_String s) {
    Iron_Result_IPv4Addr_NetError out;
    out.v0.a = 0;
    out.v0.b = 0;
    out.v0.c = 0;
    out.v0.d = 0;

    size_t len = iron_string_byte_len(&s);
    if (len == 0 || len >= INET_ADDRSTRLEN ||
        memchr(iron_string_cstr(&s), '\0', len) != NULL) {
        out.v1 = iron_net_err_code(IRON_ERR_NET_BAD_IP);
        return out;
    }
    char tmp[INET_ADDRSTRLEN];
    memcpy(tmp, iron_string_cstr(&s), len);
    tmp[len] = '\0';

    uint8_t octets[4];
    int rc = inet_pton(AF_INET, tmp, octets);
    if (rc != 1) {
        out.v1 = iron_net_err_code(IRON_ERR_NET_BAD_IP);
        return out;
    }
    ipv4_octets_from_bytes(&out.v0, octets);
    out.v1 = iron_net_err_none();
    return out;
}

Iron_String Iron_Net_ipv4addr_format(Iron_IPv4Addr a) {
    /* An octet outside 0..255 has no text form (it was masked to its
     * low byte, naming a different address). */
    if (a.a < 0 || a.a > 255 || a.b < 0 || a.b > 255 || a.c < 0 || a.c > 255 ||
        a.d < 0 || a.d > 255) {
        return iron_string_from_literal("", 0);
    }
    uint8_t octets[4];
    ipv4_octets_to_bytes(a, octets);
    char buf[INET_ADDRSTRLEN];
    if (!inet_ntop(AF_INET, octets, buf, sizeof(buf))) {
        return iron_string_from_literal("", 0);
    }
    return iron_string_from_cstr(buf, strlen(buf));
}

/* ── IPv6 parse/format with zone-identifier support ────────────────────── */

/* RFC 4007 / 6874: addresses may carry a zone identifier after '%'.
 * URL-embedded forms use '%25' (percent-encoded '%') followed by the zone.
 * Both `fe80::1%eth0` and `fe80::1%25eth0` must parse to the same zone.
 *
 * The Iron-side `object IPv6Addr { val bytes: String; val zone: String }`
 * stores the 16 raw octets as an Iron_String payload — the C side
 * creates a fresh Iron_String from the inet_pton output. */
Iron_Result_IPv6Addr_NetError Iron_Net_ipv6addr_parse_result(Iron_String s) {
    Iron_Result_IPv6Addr_NetError out;
    out.v0.bytes = iron_string_from_literal("", 0);
    out.v0.zone  = iron_string_from_literal("", 0);

    size_t len = iron_string_byte_len(&s);
    if (len == 0 || len >= INET6_ADDRSTRLEN + 64 ||
        memchr(iron_string_cstr(&s), '\0', len) != NULL) {
        out.v1 = iron_net_err_code(IRON_ERR_NET_BAD_IP);
        return out;
    }
    const char *cs = iron_string_cstr(&s);

    /* Find the optional zone separator. */
    const char *percent = (const char *)memchr(cs, '%', len);
    size_t addr_len = percent ? (size_t)(percent - cs) : len;
    const char *zone_start = NULL;
    size_t      zone_len   = 0;
    if (percent) {
        zone_start = percent + 1;
        zone_len   = len - addr_len - 1;
        /* URL-encoded '%' prefix stripping: if zone begins with "25", the
         * intent was `%25<zone>` in an originally-URL-encoded string. */
        if (zone_len >= 2 && zone_start[0] == '2' && zone_start[1] == '5') {
            zone_start += 2;
            zone_len   -= 2;
        }
    }

    /* A '%' must be followed by a zone (fe80::1% names none). */
    if (addr_len == 0 || addr_len >= INET6_ADDRSTRLEN || zone_len > 63 ||
        (percent && zone_len == 0)) {
        out.v1 = iron_net_err_code(IRON_ERR_NET_BAD_IP);
        return out;
    }

    char tmp[INET6_ADDRSTRLEN];
    memcpy(tmp, cs, addr_len);
    tmp[addr_len] = '\0';

    uint8_t raw_octets[16];
    int rc = inet_pton(AF_INET6, tmp, raw_octets);
    if (rc != 1) {
        out.v1 = iron_net_err_code(IRON_ERR_NET_BAD_IP);
        return out;
    }

    out.v0.bytes = iron_string_from_cstr((const char *)raw_octets, 16);
    if (zone_len > 0) {
        out.v0.zone = iron_string_from_cstr(zone_start, zone_len);
    }
    out.v1 = iron_net_err_none();
    return out;
}

Iron_String Iron_Net_ipv6addr_format(Iron_IPv6Addr a) {
    size_t blen = iron_string_byte_len(&a.bytes);
    if (blen != 16) {
        return iron_string_from_literal("", 0);
    }
    const uint8_t *octets = (const uint8_t *)iron_string_cstr(&a.bytes);

    /* buf must accommodate the longest canonical form + '%' + zone. */
    char buf[INET6_ADDRSTRLEN + 1 + 64];
    if (!inet_ntop(AF_INET6, octets, buf, INET6_ADDRSTRLEN)) {
        return iron_string_from_literal("", 0);
    }
    size_t alen = strlen(buf);
    size_t zlen = iron_string_byte_len(&a.zone);
    if (zlen > 0 && zlen < 64 && alen + 1 + zlen + 1 <= sizeof(buf)) {
        buf[alen] = '%';
        memcpy(buf + alen + 1, iron_string_cstr(&a.zone), zlen);
        size_t total = alen + 1 + zlen;
        buf[total] = '\0';
        return iron_string_from_cstr(buf, total);
    }
    return iron_string_from_cstr(buf, alen);
}

/* ── UDP bind ─────────────────────────────────────────────────────────── */

Iron_Result_UdpSocket_NetError Iron_Net_udp_bind_result(Iron_String host, int64_t port) {
    Iron_Result_UdpSocket_NetError out;
    out.v0.fd = -1;
    out.v0.stamp = 0;
    out.v1    = iron_net_err_none();

    /* A host that cannot be used is reported as tcp_listen reports it. */
    if (!iron_net_port_ok(port)) {
        out.v1 = iron_net_err_argument("port");
        return out;
    }
    if (!iron_net_host_ok(&host)) {
        net_last.argument = "host";
        out.v1 = iron_net_err_code(IRON_ERR_NET_ADDR_NOT_AVAIL);
        return out;
    }

    const char *host_c = iron_string_cstr(&host);
    if (!host_c) host_c = "";

    char service[8];
    port_to_service(port, service, sizeof(service));

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family   = AF_UNSPEC;
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_flags    = AI_PASSIVE | AI_NUMERICSERV;

    struct addrinfo *res = NULL;
    int gai = getaddrinfo(host_c[0] ? host_c : NULL, service, &hints, &res);
    if (gai != 0 || !res) {
        if (res) freeaddrinfo(res);
        out.v1 = iron_net_err_resolve(gai, IRON_ERR_NET_ADDR_NOT_AVAIL);
        return out;
    }

    iron_sock_t bound_fd = IRON_INVALID_SOCK;
    int last_err = 0;
    for (struct addrinfo *ai = res; ai != NULL; ai = ai->ai_next) {
        iron_net_format_sockaddr(ai->ai_addr, net_last.endpoint, sizeof(net_last.endpoint));
        iron_sock_t s = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (s == IRON_INVALID_SOCK) {
            last_err = IRON_NET_LAST_ERR();
            continue;
        }

        /* UDP dual-stack: when the family is v6, drop V6ONLY so the socket
         * can receive IPv4 datagrams via v4-mapped addresses. Same policy
         * as the TCP listener above (INFRA-08). */
        if (ai->ai_family == AF_INET6) {
            int refused = iron_net_set_flag(s, IPPROTO_IPV6, IPV6_V6ONLY, 0);
            if (refused) {
                last_err = refused;
                IRON_NET_CLOSE((int64_t)s);
                continue;
            }
        }

        /* No SO_REUSEADDR: on a UDP socket it lets a second socket bind
         * an address and port that are in use, and the datagrams then
         * reach only one of the two. A bind of a port in use fails. */

        if (bind(s, ai->ai_addr, (socklen_t)ai->ai_addrlen) != 0) {
            last_err = IRON_NET_LAST_ERR();
            IRON_NET_CLOSE((int64_t)s);
            continue;
        }
        /* Non-blocking so recvfrom with timeout works. */
        if (iron_net_set_nonblocking((int64_t)s) != 0) {
            last_err = IRON_NET_LAST_ERR();
            IRON_NET_CLOSE((int64_t)s);
            continue;
        }

        bound_fd = s;
        break;
    }
    freeaddrinfo(res);

    if (bound_fd == IRON_INVALID_SOCK) {
        out.v1 = last_err == 0 ? iron_net_err_code(IRON_ERR_NET_UNKNOWN)
                               : iron_net_err_of(last_err);
        return out;
    }

    out.v0.stamp = iron_net_own_fd((int64_t)bound_fd, false);
    if (out.v0.stamp == 0) {
        IRON_NET_CLOSE((int64_t)bound_fd);
        out.v1 = iron_net_err_code(IRON_ERR_NET_NO_MEMORY);
        return out;
    }
    out.v0.fd = (int64_t)bound_fd;
    out.v1    = iron_net_err_none();
    return out;
}

void Iron_udpsocket_close(Iron_UdpSocket s) {
    iron_net_close_value(s.fd, s.stamp, false);
}

/* ── UDP sendto: flat impl shared between v4 and v6 helpers ────────────── */

static Iron_Result_Int_NetError iron_udp_sendto_flat(Iron_UdpSocket s,
                                                       Iron_String    buf,
                                                       int            family,
                                                       const uint8_t *addr_bytes,
                                                       size_t         addr_len,
                                                       Iron_String    addr_zone,
                                                       int64_t        port,
                                                       int64_t        timeout_ms) {
    Iron_Result_Int_NetError out;
    out.v0 = 0;
    out.v1 = iron_net_err_none();

    if (!iron_net_port_ok(port)) {
        out.v1 = iron_net_err_argument("port");
        return out;
    }

    Iron_Deadline dl = Iron_deadline_from_timeout_ms(timeout_ms);

    struct sockaddr_storage dst;
    memset(&dst, 0, sizeof(dst));
    socklen_t dst_len = 0;

    if (family == 4) {
        if (addr_len != 4) {
            out.v1 = iron_net_err_code(IRON_ERR_NET_BAD_IP);
            return out;
        }
        struct sockaddr_in *sin = (struct sockaddr_in *)&dst;
        sin->sin_family = AF_INET;
        sin->sin_port   = htons((uint16_t)port);
        memcpy(&sin->sin_addr, addr_bytes, 4);
        dst_len = sizeof(*sin);
    } else if (family == 6) {
        if (addr_len != 16) {
            out.v1 = iron_net_err_code(IRON_ERR_NET_BAD_IP);
            return out;
        }
        struct sockaddr_in6 *sin6 = (struct sockaddr_in6 *)&dst;
        sin6->sin6_family = AF_INET6;
        sin6->sin6_port   = htons((uint16_t)port);
        memcpy(&sin6->sin6_addr, addr_bytes, 16);
        /* The zone is an interface: its number, or (not on Windows) its
         * name. One that names no interface is an error; it used to be
         * sent with scope 0, to whatever the system chose. */
        size_t zlen = iron_string_byte_len(&addr_zone);
        if (zlen > 0) {
            const char *zone = iron_string_cstr(&addr_zone);
            uint32_t scope = 0;
            bool digits = zlen <= 9;
            for (size_t zi = 0; digits && zi < zlen; zi++) {
                if (zone[zi] < '0' || zone[zi] > '9') digits = false;
                else scope = scope * 10 + (uint32_t)(zone[zi] - '0');
            }
#ifndef _WIN32
            if (!digits && zlen < IF_NAMESIZE && memchr(zone, '\0', zlen) == NULL) {
                char zbuf[IF_NAMESIZE];
                memcpy(zbuf, zone, zlen);
                zbuf[zlen] = '\0';
                scope = (uint32_t)if_nametoindex(zbuf);
            }
#endif
            if (scope == 0) {
                out.v1 = iron_net_err_argument("zone");
                return out;
            }
            sin6->sin6_scope_id = scope;
        }
        dst_len = sizeof(*sin6);
    } else {
        out.v1 = iron_net_err_code(IRON_ERR_NET_AF_NOT_SUPPORTED);
        return out;
    }

    size_t      blen  = iron_string_byte_len(&buf);
    const char *bytes = iron_string_cstr(&buf);

    /* What a failure names: the destination, and the datagram's length. */
    iron_net_format_sockaddr((const struct sockaddr *)&dst, net_last.endpoint,
                             sizeof(net_last.endpoint));
    net_last.count = (int64_t)blen;

    IronNetOwned *own;
    int refused = iron_net_pin(s.fd, s.stamp, &own);
    if (refused) {
        out.v1 = iron_net_err_code(refused);
        return out;
    }

    for (;;) {
#ifdef _WIN32
        int n = sendto((SOCKET)s.fd, bytes, (int)blen, 0,
                       (struct sockaddr *)&dst, dst_len);
#else
        ssize_t n = sendto((int)s.fd, bytes, blen, 0,
                           (struct sockaddr *)&dst, dst_len);
#endif
        if (n >= 0) {
            out.v0 = (int64_t)n;
            out.v1 = iron_net_err_none();
            break;
        }
        int e = IRON_NET_LAST_ERR();
        if (iron_net_closing(own)) {
            out.v1 = iron_net_err_code(IRON_ERR_NET_CLOSED);
            break;
        }
#ifndef _WIN32
        if (e == EINTR) continue;
#endif
        if (e != IRON_NET_EWOULDBLOCK
#ifndef _WIN32
            && e != EAGAIN
#endif
            ) {
            out.v1 = iron_net_err_of(e);
            break;
        }
        int rem = Iron_deadline_remaining_ms(dl);
        if (rem <= 0) {
            out.v1 = iron_net_err_timeout();
            break;
        }
        int rc = iron_net_wait(s.fd, POLLOUT, rem, own);
        if (rc <= 0) {
            if (rc == IRON_NET_WAIT_CANCELLED) net_last.count = 0;   /* (bytes sent) */
            out.v1 = iron_net_wait_error(rc);
            break;
        }
    }
    iron_net_unpin(own);
    return out;
}

Iron_Result_Int_NetError Iron_Net_udp_sendto_v4_result(Iron_UdpSocket s,
                                                  Iron_String    buf,
                                                  Iron_IPv4Addr  addr,
                                                  int64_t        port,
                                                  int64_t        timeout) {
    if (addr.a < 0 || addr.a > 255 || addr.b < 0 || addr.b > 255 ||
        addr.c < 0 || addr.c > 255 || addr.d < 0 || addr.d > 255) {
        Iron_Result_Int_NetError err_out;
        err_out.v0 = 0;
        err_out.v1 = iron_net_err_code(IRON_ERR_NET_BAD_IP);
        return err_out;
    }
    uint8_t octets[4];
    ipv4_octets_to_bytes(addr, octets);
    Iron_String empty_zone = iron_string_from_literal("", 0);
    return iron_udp_sendto_flat(s, buf, 4, octets, 4, empty_zone,
                                 port, timeout);
}

Iron_Result_Int_NetError Iron_Net_udp_sendto_v6_result(Iron_UdpSocket s,
                                                  Iron_String    buf,
                                                  Iron_IPv6Addr  addr,
                                                  int64_t        port,
                                                  int64_t        timeout) {
    size_t blen = iron_string_byte_len(&addr.bytes);
    if (blen != 16) {
        Iron_Result_Int_NetError err_out;
        err_out.v0 = 0;
        err_out.v1 = iron_net_err_code(IRON_ERR_NET_BAD_IP);
        return err_out;
    }
    const uint8_t *raw = (const uint8_t *)iron_string_cstr(&addr.bytes);
    return iron_udp_sendto_flat(s, buf, 6, raw, 16, addr.zone,
                                 port, timeout);
}

/* ── UDP recvfrom ──────────────────────────────────────────────────────── */

static void iron_udp_recv_set_sender(Iron_UdpRecvResult *out,
                                      const struct sockaddr_storage *src) {
    if (src->ss_family == AF_INET) {
        const struct sockaddr_in *sin = (const struct sockaddr_in *)src;
        out->addr_family = 4;
        out->addr_bytes = iron_string_from_cstr(
            (const char *)&sin->sin_addr, 4);
        out->port = ntohs(sin->sin_port);
    } else if (src->ss_family == AF_INET6) {
        const struct sockaddr_in6 *sin6 = (const struct sockaddr_in6 *)src;
        out->addr_family = 6;
        out->addr_bytes = iron_string_from_cstr(
            (const char *)&sin6->sin6_addr, 16);
        out->port = ntohs(sin6->sin6_port);
#ifndef _WIN32
        if (sin6->sin6_scope_id != 0) {
            char zbuf[IF_NAMESIZE];
            if (if_indextoname(sin6->sin6_scope_id, zbuf)) {
                out->addr_zone = iron_string_from_cstr(zbuf, strlen(zbuf));
            }
        }
#endif
    }
}

static Iron_UdpRecvResult iron_net_udp_recv_engine(Iron_UdpSocket s,
                                                   const IronNetOwned *own,
                                                   uint8_t       *buf,
                                                   int64_t        cap,
                                                   int64_t        timeout);

Iron_UdpRecvResult Iron_net_udp_recvfrom_bytes(Iron_UdpSocket s,
                                                uint8_t       *buf,
                                                int64_t        cap,
                                                int64_t        timeout) {
    /* Arguments the engine refuses are refused before the socket is looked at. */
    bool valid = buf && cap > 0 && (uint64_t)cap <= (uint64_t)INT_MAX;
    IronNetOwned *own = NULL;
    int refused = valid ? iron_net_pin(s.fd, s.stamp, &own) : 0;
    if (refused) {
        Iron_UdpRecvResult out;
        out.nbytes      = 0;
        out.addr_family = 0;
        out.addr_bytes  = iron_string_from_literal("", 0);
        out.addr_zone   = iron_string_from_literal("", 0);
        out.port        = 0;
        out.err         = iron_net_err_code(refused);
        return out;
    }
    Iron_UdpRecvResult out = iron_net_udp_recv_engine(s, own, buf, cap, timeout);
    iron_net_unpin(own);
    return out;
}

static Iron_UdpRecvResult iron_net_udp_recv_engine(Iron_UdpSocket s,
                                                   const IronNetOwned *own,
                                                   uint8_t       *buf,
                                                   int64_t        cap,
                                                   int64_t        timeout) {
    Iron_UdpRecvResult out;
    out.nbytes      = 0;
    out.addr_family = 0;
    out.addr_bytes  = iron_string_from_literal("", 0);
    out.addr_zone   = iron_string_from_literal("", 0);
    out.port        = 0;
    out.err         = iron_net_err_none();

    if (!buf || cap <= 0 || (uint64_t)cap > (uint64_t)INT_MAX) {
        out.err = iron_net_err_argument("max_bytes");
        return out;
    }

    Iron_Deadline dl = Iron_deadline_from_timeout_ms(timeout);

    for (;;) {
        struct sockaddr_storage src;
        socklen_t src_len = sizeof(src);
        memset(&src, 0, sizeof(src));

#ifdef _WIN32
        int n = recvfrom((SOCKET)s.fd, (char *)buf, (int)cap, 0,
                         (struct sockaddr *)&src, &src_len);
#else
        struct iovec iov;
        iov.iov_base = buf;
        iov.iov_len = (size_t)cap;
        struct msghdr msg;
        memset(&msg, 0, sizeof(msg));
        msg.msg_name = &src;
        msg.msg_namelen = src_len;
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        ssize_t n = recvmsg((int)s.fd, &msg, 0);
#endif
        if (n >= 0) {
            bool truncated = false;
#ifndef _WIN32
            truncated = (msg.msg_flags & MSG_TRUNC) != 0;
#endif
            out.nbytes = n > cap ? cap : (int64_t)n;
            iron_udp_recv_set_sender(&out, &src);
            out.err = truncated || n > cap
                ? iron_net_err_code(IRON_ERR_NET_MSG_TOO_LARGE)
                : iron_net_err_none();
            return out;
        }

        int e = IRON_NET_LAST_ERR();
        if (iron_net_closing(own)) {
            out.err = iron_net_err_code(IRON_ERR_NET_CLOSED);
            return out;
        }
#ifdef _WIN32
        /* Winsock reports a truncated datagram as SOCKET_ERROR but still
         * fills the caller's buffer and sender address. */
        if (e == WSAEMSGSIZE) {
            out.nbytes = cap;
            iron_udp_recv_set_sender(&out, &src);
            out.err = iron_net_err_code(IRON_ERR_NET_MSG_TOO_LARGE);
            return out;
        }
#else
        (void)src_len;
#endif
#ifndef _WIN32
        if (e == EINTR) continue;
#endif
        if (e != IRON_NET_EWOULDBLOCK
#ifndef _WIN32
            && e != EAGAIN
#endif
            ) {
            out.err = iron_net_err_of(e);
            return out;
        }
        int rem = Iron_deadline_remaining_ms(dl);
        if (rem <= 0) {
            out.err = iron_net_err_timeout();
            return out;
        }
        int rc = iron_net_wait(s.fd, POLLIN, rem, own);
        if (rc <= 0) {
            out.err = iron_net_wait_error(rc);
            return out;
        }
    }
}

static Iron_String iron_udp_format_sender(const Iron_UdpRecvResult *raw) {
    char text[INET6_ADDRSTRLEN + 1 + 64];
    const char *bytes = iron_string_cstr(&raw->addr_bytes);
    size_t bytes_len = iron_string_byte_len(&raw->addr_bytes);
    int family = 0;
    if (raw->addr_family == 4 && bytes_len == 4) family = AF_INET;
    if (raw->addr_family == 6 && bytes_len == 16) family = AF_INET6;
    if (family == 0 || !inet_ntop(family, bytes, text, INET6_ADDRSTRLEN)) {
        return iron_string_from_literal("", 0);
    }

    size_t address_len = strlen(text);
    size_t zone_len = iron_string_byte_len(&raw->addr_zone);
    if (family == AF_INET6 && zone_len > 0 && zone_len <= 63 &&
        address_len + 1 + zone_len < sizeof(text)) {
        text[address_len++] = '%';
        memcpy(text + address_len, iron_string_cstr(&raw->addr_zone), zone_len);
        address_len += zone_len;
        text[address_len] = '\0';
    }
    return iron_string_from_cstr(text, address_len);
}

/* One datagram as the record of net.iron. A datagram longer than
 * `max_bytes` is a success: `data` is its first `max_bytes` bytes and
 * `truncated` is set. *code is the error, 0 for a datagram. */
Iron_UdpPacket Iron_UdpSocket_recvfrom_packet_result(Iron_UdpSocket s, int64_t max_bytes,
                                                     int64_t timeout, int64_t *code) {
    Iron_UdpPacket out;
    out.data = iron_string_from_literal("", 0);
    out.address = iron_string_from_literal("", 0);
    out.port = 0;
    out.truncated = false;

    if (max_bytes <= 0 || (uint64_t)max_bytes > (uint64_t)INT_MAX) {
        *code = iron_net_err_argument("max_bytes").code;
        return out;
    }
    /* No datagram is larger than 65535 bytes: a larger max_bytes does not
     * need a larger buffer (#602). */
    if (max_bytes > 65536) max_bytes = 65536;
    uint8_t *buffer = (uint8_t *)malloc((size_t)max_bytes);
    if (!buffer) {
        *code = IRON_ERR_NET_NO_MEMORY;
        return out;
    }

    Iron_UdpRecvResult raw = Iron_net_udp_recvfrom_bytes(
        s, buffer, max_bytes, timeout);
    if (raw.nbytes > 0) {
        out.data = iron_string_from_cstr((const char *)buffer,
                                         (size_t)raw.nbytes);
    }
    out.address = iron_udp_format_sender(&raw);
    out.port = raw.port;
    out.truncated = raw.err.code == IRON_ERR_NET_MSG_TOO_LARGE;
    *code = out.truncated ? 0 : raw.err.code;
    free(buffer);
    return out;
}

/* ── Phase 59 P04: DNS lookup_host (Iron_Net_lookup_host_result) ─────────
 *
 * Iron source: `val (addrs, err) = Net.lookup_host("example.com", 2000)`
 * Iron method call `Net.lookup_host` lowers through hir_to_lir to the C
 * symbol `Iron_net_lookup_host`. The Unity-test-facing spelling is
 * `Iron_Net_lookup_host_result` (declared as a static-inline alias in
 * iron_net.h).
 *
 * Uses the `abandoned flag` variant of Iron_PoolWait per RESEARCH.md
 * Pitfall 2 (stuck getaddrinfo) + Pitfall 6 (freeaddrinfo double-free on
 * timeout race). The caller submits a DNS job on Iron_io_pool, blocks on
 * Iron_poolwait_wait_ms, and on timeout marks the wait abandoned +
 * Iron_pool_mark_leaked for the ticket of its job. The stuck worker eventually
 * returns from getaddrinfo, runs Iron_poolwait_worker_finish which
 * detects the abandoned flag and destroys the addrinfo result without
 * touching caller memory.
 *
 * Host string lifetime (Pitfall 4): the worker may outlive the caller's
 * Iron_String on the timeout path, so the name is heap-copied into the
 * DnsJob before submit. iron_string_from_cstr handles SSO vs heap — for
 * short hostnames (<24 bytes) the copy lands in the inline SSO slot
 * with zero heap allocation; longer hostnames go through libc malloc
 * and are freed on the worker side (see dns_worker_fn comment). */

#include <stdlib.h>  /* calloc, free */

static int iron_net_translate_eai(int eai) {
#ifdef EAI_NONAME
    if (eai == EAI_NONAME) return IRON_ERR_NET_BAD_HOST;
#endif
#ifdef EAI_NODATA
    if (eai == EAI_NODATA) return IRON_ERR_NET_BAD_HOST;
#endif
#ifdef EAI_AGAIN
    if (eai == EAI_AGAIN)  return IRON_ERR_NET_DNS_TEMP_FAIL;
#endif
#ifdef EAI_FAIL
    if (eai == EAI_FAIL)   return IRON_ERR_NET_DNS_FAIL;
#endif
#ifdef EAI_MEMORY
    if (eai == EAI_MEMORY) return IRON_ERR_NET_NO_MEMORY;
#endif
#ifdef EAI_FAMILY
    if (eai == EAI_FAMILY) return IRON_ERR_NET_AF_NOT_SUPPORTED;
#endif
    if (eai == 0) return 0;
    return IRON_ERR_NET_DNS_OTHER;
}

/* ── Name lookup with a deadline ─────────────────────────────────────────
 *
 * getaddrinfo has no time limit: with a name server that does not answer it
 * takes what the system's resolver is set to, often longer than the caller's
 * whole budget. So it runs on a worker of the io pool, and the caller waits
 * for the worker until its deadline. A dial and a lookup share this.
 *
 * DnsJob ownership model:
 *
 *   - Caller heap-allocates DnsJob before submit.
 *   - Caller owns DnsJob end-to-end on the NORMAL path: after wait_ms
 *     returns 1, the caller reads job->result + job->eai_err, builds
 *     the list, freeaddrinfo()'s the result, then free()'s the job.
 *   - Worker owns DnsJob on the ABANDONED path: the worker's
 *     dns_worker_fn will see w->abandoned in worker_finish, get control
 *     back, freeaddrinfo(job->result), and free(job) itself.
 *   - The Iron_PoolWait struct is ALSO caller-owned on the normal path,
 *     and intentionally LEAKED on the timeout path (the abandoned-flag
 *     variant mandates this — RESEARCH.md section 2209-2249).
 *
 * The wait->result stash from worker_finish(w, result, dtor) is not
 * read back here because we already have a direct pointer via the job.
 * The job pointer serves as both the job arg and the readback channel. */
typedef struct {
    Iron_String      name_copy;  /* heap/SSO-owned copy; lifetime = job */
    char             service[8]; /* a port in digits, "": none */
    struct addrinfo *result;     /* worker output (NULL on error) */
    int              eai_err;    /* worker output: 0 = OK, else getaddrinfo code */
    Iron_PoolWait   *wait;       /* abandoned-flag coordination */
} DnsJob;

/* Result destructor: called from Iron_poolwait_worker_finish on the
 * abandoned branch to free the addrinfo the worker produced and to free
 * the DnsJob itself. The `result` arg here is the DnsJob pointer (not
 * the addrinfo), because we pass `job` to worker_finish's 2nd arg. */
static void dns_abandoned_destructor(void *p) {
    DnsJob *job = (DnsJob *)p;
    if (!job) return;
    if (job->result) freeaddrinfo(job->result);
    /* Free the wait struct too — caller walked away without destroying
     * it (that's the whole point of the abandoned-flag variant). */
    if (job->wait) Iron_poolwait_destroy(job->wait);
    iron_string_release(&job->name_copy);
    free(job);
}

/* Worker body. Runs on an Iron_io_pool thread. After getaddrinfo
 * returns, calls Iron_poolwait_worker_finish. In the normal path,
 * worker_finish signals the caller and returns — the caller owns job
 * and will free it. In the abandoned path, worker_finish runs the
 * destructor (dns_abandoned_destructor) which frees everything. */
static void dns_worker_fn(void *arg) {
    DnsJob *job = (DnsJob *)arg;

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family   = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    const char *service = job->service[0] ? job->service : NULL;
    if (service) hints.ai_flags = AI_NUMERICSERV;

    const char *node = iron_string_cstr(&job->name_copy);
    if (!node) node = "";

    int rc = getaddrinfo(node, service, &hints, &job->result);
    job->eai_err = rc;

    /* Pass `job` as the result so the abandoned-path destructor has
     * everything it needs to tear down. In the normal path the caller
     * reads the job fields directly and then frees it. */
    Iron_poolwait_worker_finish(job->wait, job, dns_abandoned_destructor);
    /* IMPORTANT: do NOT touch `job` below this line. In the abandoned
     * branch worker_finish already called dns_abandoned_destructor
     * which freed job. In the normal branch the caller owns job and
     * will access it from another thread. */
}

/* Test hook (iron_net_test_before_dns_deadline): called with the wait of a
 * lookup after its job is submitted and before its deadline is first
 * looked at, so that a test can hold the caller until the worker has
 * finished. NULL outside that test. */
static void (*_Atomic g_test_before_dns_deadline)(Iron_PoolWait *);

void iron_net_test_before_dns_deadline(void (*hook)(Iron_PoolWait *)) {
    atomic_store(&g_test_before_dns_deadline, hook);
}

/* The caller of a lookup stops waiting (its time is up, or the wait
 * failed). A worker that is still in getaddrinfo owns the job from here
 * and is counted as leaked so that the pool can start another. A worker
 * that finished between the caller's last wait and this call handed the
 * job to the caller and frees nothing: the job is freed here, and no
 * worker is counted as leaked, because none is stuck (#1852). */
static void dns_give_up(DnsJob *job, uint64_t ticket) {
    if (Iron_poolwait_set_abandoned(job->wait)) {
        Iron_pool_mark_leaked(Iron_io_pool, ticket);
        return;
    }
    if (job->result) freeaddrinfo(job->result);
    Iron_poolwait_destroy(job->wait);
    iron_string_release(&job->name_copy);
    free(job);
}

/* Convert a linked list of addrinfo results into an Iron_List_Iron_Address.
 * Malloc-backed: items buffer is freed by the caller (Iron runtime or
 * the Unity test's direct free(r.v0.items)). */
static Iron_List_Iron_Address build_address_list_from_addrinfo(
    struct addrinfo *ai)
{
    Iron_List_Iron_Address list = {0};
    list.items    = NULL;
    list.count    = 0;
    list.capacity = 0;

    /* First pass: count how many entries we'll keep (AF_INET + AF_INET6). */
    int64_t n = 0;
    for (struct addrinfo *p = ai; p; p = p->ai_next) {
        if (p->ai_family == AF_INET || p->ai_family == AF_INET6) n++;
    }
    if (n == 0) return list;

    /* FIX-02: replace silent empty-list fallback with iron_oom_abort — the
     * empty-list return is indistinguishable from "lookup succeeded with zero
     * matching entries" and masks OOM. The sibling Iron_net_lookup_host path
     * still surfaces NO_MEMORY via the NetError channel (designed fallible
     * path), which is a separate contract. */
    list.items = (Iron_Address *)calloc((size_t)n, sizeof(Iron_Address));
    if (!list.items) iron_oom_abort("iron_net.c:build_address_list_from_addrinfo");
    list.capacity = n;

    for (struct addrinfo *p = ai; p; p = p->ai_next) {
        Iron_Address addr;
        memset(&addr, 0, sizeof(addr));
        if (p->ai_family == AF_INET) {
            struct sockaddr_in *sin = (struct sockaddr_in *)p->ai_addr;
            addr.tag = Iron_Address_TAG_V4;
            uint8_t octets[4];
            memcpy(octets, &sin->sin_addr, 4);
            addr.data.V4._0.a = octets[0];
            addr.data.V4._0.b = octets[1];
            addr.data.V4._0.c = octets[2];
            addr.data.V4._0.d = octets[3];
            list.items[list.count++] = addr;
        } else if (p->ai_family == AF_INET6) {
            struct sockaddr_in6 *sin6 = (struct sockaddr_in6 *)p->ai_addr;
            addr.tag = Iron_Address_TAG_V6;
            addr.data.V6._0.bytes = iron_string_from_cstr(
                (const char *)&sin6->sin6_addr, 16);
            addr.data.V6._0.zone  = iron_string_from_cstr("", 0);
#ifndef _WIN32
            if (sin6->sin6_scope_id != 0) {
                char zbuf[IF_NAMESIZE];
                memset(zbuf, 0, sizeof(zbuf));
                if (if_indextoname(sin6->sin6_scope_id, zbuf)) {
                    addr.data.V6._0.zone = iron_string_from_cstr(
                        zbuf, strlen(zbuf));
                }
            }
#endif
            list.items[list.count++] = addr;
        }
    }
    return list;
}

static bool net_resolve(const Iron_String *name, const char *service, Iron_Deadline dl,
                        struct addrinfo **found, int *eai, Iron_NetError *stopped)
{
    *found = NULL;
    *eai = 0;
    const char *src = iron_string_cstr(name);
    if (!src) src = "";

    /* An address in digits asks nobody, so it needs no worker. */
    if (service[0]) {
        struct addrinfo hints;
        memset(&hints, 0, sizeof(hints));
        hints.ai_family   = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        hints.ai_flags    = AI_NUMERICHOST | AI_NUMERICSERV;
        if (getaddrinfo(src, service, &hints, found) == 0 && *found) return true;
        *found = NULL;
    }

    DnsJob *job = (DnsJob *)calloc(1, sizeof(*job));
    if (!job) {
        *stopped = iron_net_err_code(IRON_ERR_NET_NO_MEMORY);
        return false;
    }
    snprintf(job->service, sizeof(job->service), "%s", service);

    /* Heap-copy the host string (Pitfall 4). iron_string_from_cstr
     * handles SSO vs heap automatically. */
    job->name_copy = iron_string_from_cstr(src, iron_string_byte_len(name));

    job->wait = Iron_poolwait_create();
    if (!job->wait) {
        iron_string_release(&job->name_copy);
        free(job);
        *stopped = iron_net_err_code(IRON_ERR_NET_NO_MEMORY);
        return false;
    }

    /* FIX: use Iron_pool_submit (not _submit_wait) because dns_worker_fn
     * manages job->wait directly — it calls Iron_poolwait_worker_finish
     * itself (passing job + dns_abandoned_destructor so the abandoned
     * path can tear everything down).
     *
     * If we used Iron_pool_submit_wait, pool_worker_elastic would ALSO
     * call Iron_poolwait_worker_finish(item.wait, NULL, NULL) after
     * dns_worker_fn returns. That second call is a race:
     *   - Normal path: main may already have locked + read
     *     w->completed=true and freed w via Iron_poolwait_destroy by the
     *     time pool_worker_elastic runs its post-fn finish, so the
     *     second call is a heap-use-after-free on w->lock/w->abandoned
     *     (reproduced locally under Docker Ubuntu + ASan; observed in
     *     CI as test #51 SegFault under build-and-test(ubuntu-latest)).
     *   - Abandoned path: dns_abandoned_destructor runs inside the
     *     first finish call, which frees w via Iron_poolwait_destroy.
     *     The second finish call then UAF-accesses the freed w.
     * Iron_pool_submit stores item.wait=NULL, so pool_worker_elastic's
     * `if (item.wait)` branch is skipped and no second finish happens.
     */
    uint64_t ticket = Iron_pool_submit(Iron_io_pool, dns_worker_fn, job);

    void (*before_deadline)(Iron_PoolWait *) = atomic_load(&g_test_before_dns_deadline);
    if (before_deadline) before_deadline(job->wait);
    bool completed = false;
    while (!completed) {
        int rem = Iron_deadline_remaining_ms(dl);
        if (rem <= 0) {
            /* Timeout: abandon the wait + mark the worker leaked so the
             * elastic pool can spawn a replacement. Once the stuck
             * worker's getaddrinfo returns, dns_worker_fn calls
             * Iron_poolwait_worker_finish which sees w->abandoned and
             * runs dns_abandoned_destructor → freeaddrinfo(job->result),
             * Iron_poolwait_destroy(job->wait), free(job). The caller
             * never touches job/wait again. A worker that finished just
             * before this is not stuck and frees nothing: dns_give_up
             * frees its job here. The lookup is a timeout all the same,
             * its time was up. */
            dns_give_up(job, ticket);
            *stopped = iron_net_err_timeout();
            return false;
        }
        if (iron_task_cancelled()) {
            dns_give_up(job, ticket);
            *stopped = iron_net_err_cancelled();
            return false;
        }
        int wrc = Iron_poolwait_wait_ms(job->wait, iron_task_wait_slice(rem));
        if (wrc == 1) {
            completed = true;
        } else if (wrc == 0) {
            /* Spurious wake or partial timeout — recheck outer deadline. */
            continue;
        } else {
            /* Error path — treat as abandon so the worker cleans up. */
            dns_give_up(job, ticket);
            *stopped = iron_net_err_code(IRON_ERR_NET_UNKNOWN);
            return false;
        }
    }

    /* Normal path: worker completed and signalled. Caller now owns
     * job->result (addrinfo) and job->eai_err. The DnsJob struct is
     * still alive because the worker went through the non-abandoned
     * branch of worker_finish (which just signals and returns without
     * running the destructor). */
    *eai = job->eai_err;
    *found = job->result;
    Iron_poolwait_destroy(job->wait);
    /* (a name of 24 bytes or more is a heap copy: it leaked on every
     * lookup) */
    iron_string_release(&job->name_copy);
    free(job);
    return true;
}

Iron_Result_AddressList_NetError Iron_Net_lookup_host_result(Iron_String name,
                                                             int64_t timeout_ms)
{
    Iron_Result_AddressList_NetError out;
    memset(&out, 0, sizeof(out));
    out.v1 = iron_net_err_none();

    /* A name holding a zero byte is no host name: getaddrinfo would look
     * up its prefix ("127.0.0.1\0evil" resolved to 127.0.0.1). */
    if (!iron_net_host_ok(&name)) {
        net_last.argument = "name";
        out.v1 = iron_net_err_code(IRON_ERR_NET_BAD_HOST);
        return out;
    }

    struct addrinfo *ai = NULL;
    int eai = 0;
    if (!net_resolve(&name, "", Iron_deadline_from_timeout_ms(timeout_ms), &ai, &eai, &out.v1))
        return out;
    if (eai != 0 || ai == NULL) {
        int code = iron_net_translate_eai(eai);
        if (code == 0) code = IRON_ERR_NET_DNS_OTHER;
        if (ai) freeaddrinfo(ai);
        out.v1 = iron_net_err_resolve(eai, code);
        return out;
    }

    /* Build the Iron list. Takes ownership of nothing — we freeaddrinfo
     * below after the copy. */
    out.v0 = build_address_list_from_addrinfo(ai);
    freeaddrinfo(ai);
    return out;
}

/* ═══════════════════════════════════════════════════════════════════════════
 * The Iron side of the module (#1879)
 *
 * net.iron declares these as private functions (`Net._tcp_dial` is
 * Iron_net__tcp_dial, and so on) and wraps each in the public operation
 * that returns a Result. Each one runs the engine above, answers with the
 * value alone and leaves the failure in the thread's last error, which
 * the wrapper turns into a NetError at once.
 * ═══════════════════════════════════════════════════════════════════════════ */

/* Ends an operation on a socket value: the code, and on a failure the
 * endpoint the value names unless the engine already left one. */
static void net_last_end_socket(int64_t code, int64_t fd, int64_t stamp, bool peer) {
    net_last.code = code;
    if (code != 0 && net_last.endpoint[0] == '\0') {
        iron_net_last_endpoint_of(fd, stamp, peer);
    }
}

/* Begins an operation that may wait. True when the task was asked to stop
 * before it: the operation then ends as Cancelled without having touched
 * the network (#3348). One under way ends at its next wait. */
static bool net_last_begin_wait(void) {
    net_last_begin();
    if (!iron_task_cancelled()) return false;
    net_last.code = IRON_ERR_NET_CANCELLED;
    return true;
}

Iron_TcpSocket Iron_net__tcp_dial(Iron_String host, int64_t port, int64_t timeout) {
    if (net_last_begin_wait()) return (Iron_TcpSocket){ .fd = -1 };
    Iron_Result_TcpSocket_Error r = Iron_Net_tcp_dial_result(host, port, timeout);
    net_last.code = r.v1.code != 0 && net_last.iron_code != 0 ? net_last.iron_code : r.v1.code;
    return r.v0;
}

Iron_Result_TcpSocket_Error iron_net_tcp_dial_raw_reported(Iron_String host, int64_t port, int64_t timeout) {
    net_last_begin();
    Iron_Result_TcpSocket_Error r = iron_net_tcp_dial_raw(host, port, timeout);
    net_last.code = r.v1.code != 0 && net_last.iron_code != 0 ? net_last.iron_code : r.v1.code;
    return r;
}

Iron_TcpListener Iron_net__tcp_listen(Iron_String host, int64_t port) {
    net_last_begin();
    Iron_Result_TcpListener_Error r = Iron_Net_tcp_listen_result(host, port);
    net_last.code = r.v1.code;
    return r.v0;
}

/* Listen and bind both register the local address after the kernel
 * chooses a port. Read that snapshot under the same ownership check as
 * other socket operations, even if the descriptor number was reused. */
static int64_t net_bound_port(int64_t fd, int64_t stamp) {
    net_last_begin();
    IronNetOwned *e = net_lock_open(fd, stamp);
    if (!e) {
        net_last.code = IRON_ERR_NET_CLOSED;
        return 0;
    }
    IronNetAddress address = e->address;
    net_unlock(e);
    if (address.any.sa_family == AF_INET) return ntohs(address.v4.sin_port);
    if (address.any.sa_family == AF_INET6) return ntohs(address.v6.sin6_port);
    net_last.code = IRON_ERR_NET_UNKNOWN;
    return 0;
}

int64_t Iron_tcplistener__port(Iron_TcpListener l) {
    return net_bound_port(l.fd, l.stamp);
}

int64_t Iron_udpsocket__port(Iron_UdpSocket s) {
    return net_bound_port(s.fd, s.stamp);
}

Iron_TcpSocket Iron_tcplistener__accept(Iron_TcpListener l, int64_t timeout) {
    if (net_last_begin_wait()) {
        net_last_end_socket(net_last.code, l.fd, l.stamp, false);
        return (Iron_TcpSocket){ .fd = -1 };
    }
    Iron_Result_TcpSocket_Error r = Iron_TcpListener_accept_result(l, timeout);
    net_last_end_socket(r.v1.code, l.fd, l.stamp, false);
    return r.v0;
}

Iron_String Iron_tcpsocket__read(Iron_TcpSocket s, int64_t max_bytes, int64_t timeout) {
    if (net_last_begin_wait()) {
        net_last_end_socket(net_last.code, s.fd, s.stamp, true);
        return iron_string_from_literal("", 0);
    }
    bool ended = false;
    Iron_Result_String_NetError r = iron_net_read_string(s, max_bytes, timeout, &ended);
    net_last_end_socket(r.v1.code, s.fd, s.stamp, true);
    if (ended) net_last.code = IRON_NET_LAST_END;
    return r.v0;
}

/* 0 when the whole buffer was written; otherwise the count of the last
 * error is what was written before the failure. */
int64_t Iron_tcpsocket__write(Iron_TcpSocket s, Iron_String buf, int64_t timeout) {
    if (net_last_begin_wait()) {
        net_last_end_socket(net_last.code, s.fd, s.stamp, true);
        return net_last.code;
    }
    Iron_Result_Int_Error r = Iron_TcpSocket_write_string_result(s, buf, timeout);
    net_last_end_socket(r.v1.code, s.fd, s.stamp, true);
    net_last.count = r.v0;
    return r.v1.code;
}

Iron_UdpSocket Iron_net__udp_bind(Iron_String host, int64_t port) {
    net_last_begin();
    Iron_Result_UdpSocket_NetError r = Iron_Net_udp_bind_result(host, port);
    net_last.code = r.v1.code;
    return r.v0;
}

int64_t Iron_net__udp_sendto_v4(Iron_UdpSocket s, Iron_String buf, Iron_IPv4Addr addr,
                                int64_t port, int64_t timeout) {
    if (net_last_begin_wait()) {
        net_last_end_socket(net_last.code, s.fd, s.stamp, false);
        return net_last.code;
    }
    Iron_Result_Int_NetError r = Iron_Net_udp_sendto_v4_result(s, buf, addr, port, timeout);
    net_last.code = r.v1.code;
    return r.v1.code;
}

int64_t Iron_net__udp_sendto_v6(Iron_UdpSocket s, Iron_String buf, Iron_IPv6Addr addr,
                                int64_t port, int64_t timeout) {
    if (net_last_begin_wait()) {
        net_last_end_socket(net_last.code, s.fd, s.stamp, false);
        return net_last.code;
    }
    Iron_Result_Int_NetError r = Iron_Net_udp_sendto_v6_result(s, buf, addr, port, timeout);
    net_last.code = r.v1.code;
    return r.v1.code;
}

Iron_UdpPacket Iron_udpsocket__recvfrom(Iron_UdpSocket s, int64_t max_bytes, int64_t timeout) {
    if (net_last_begin_wait()) {
        net_last_end_socket(net_last.code, s.fd, s.stamp, false);
        Iron_UdpPacket none;
        memset(&none, 0, sizeof(none));
        none.data = iron_string_from_literal("", 0);
        none.address = iron_string_from_literal("", 0);
        return none;
    }
    int64_t code = 0;
    Iron_UdpPacket packet = Iron_UdpSocket_recvfrom_packet_result(s, max_bytes, timeout, &code);
    net_last_end_socket(code, s.fd, s.stamp, false);
    return packet;
}

Iron_IPv4Addr Iron_ipv4addr__parse(Iron_String s) {
    net_last_begin();
    Iron_Result_IPv4Addr_NetError r = Iron_Net_ipv4addr_parse_result(s);
    net_last.code = r.v1.code;
    return r.v0;
}

Iron_IPv6Addr Iron_ipv6addr__parse(Iron_String s) {
    net_last_begin();
    Iron_Result_IPv6Addr_NetError r = Iron_Net_ipv6addr_parse_result(s);
    net_last.code = r.v1.code;
    return r.v0;
}

/* `IPv4Addr.format` and `IPv6Addr.format` of net.iron. A value that names
 * no address broke the invariant of its type: the program stops, as it
 * does on an index out of range (it used to get ""). */
static IRON_NORETURN void iron_net_panic_address(const char *what) {
    fflush(stdout);
    fprintf(stderr, "iron: panic: %s\n", what);
    fflush(stderr);
    abort();
}

Iron_String Iron_ipv4addr_format(Iron_IPv4Addr a) {
    if (a.a < 0 || a.a > 255 || a.b < 0 || a.b > 255 || a.c < 0 || a.c > 255 ||
        a.d < 0 || a.d > 255) {
        iron_net_panic_address("IPv4Addr.format: an octet is outside 0..255");
    }
    return Iron_Net_ipv4addr_format(a);
}

Iron_String Iron_ipv6addr_format(Iron_IPv6Addr a) {
    if (iron_string_byte_len(&a.bytes) != 16) {
        iron_net_panic_address("IPv6Addr.format: bytes is not 16 bytes long");
    }
    return Iron_Net_ipv6addr_format(a);
}

Iron_List_Iron_Address Iron_net__lookup_host(Iron_String name, int64_t timeout) {
    if (net_last_begin_wait()) {
        Iron_List_Iron_Address none;
        memset(&none, 0, sizeof(none));
        return none;
    }
    Iron_Result_AddressList_NetError r = Iron_Net_lookup_host_result(name, timeout);
    net_last.code = r.v1.code;
    return r.v0;
}

/* ── The descriptors of a poller ── */

#if !defined(_WIN32) && !defined(IRON_NET_POLLER_EPOLL)
static bool net_poller_private_fd(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    return flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0 &&
           fcntl(fd, F_SETFD, FD_CLOEXEC) == 0;
}
#endif

#ifdef IRON_NET_POLLER_POLL
/* WSAPoll takes sockets only, so the wake descriptor is a pair of datagram
 * sockets on the loopback address, each connected to the other. */
static bool net_poller_wake_socket(int64_t *out) {
    iron_sock_t s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == IRON_INVALID_SOCK) return false;
    *out = (int64_t)s;
#ifdef _WIN32
    return iron_net_set_nonblocking(*out) == 0 &&
           SetHandleInformation((HANDLE)(uintptr_t)s, HANDLE_FLAG_INHERIT, 0);
#else
    return net_poller_private_fd(s);
#endif
}

static bool net_poller_wake_pair(IronNetPoller *p) {
    struct sockaddr_in addr;
    socklen_t len = sizeof(addr);
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (!net_poller_wake_socket(&p->wake_read) || !net_poller_wake_socket(&p->wake_write))
        return false;
    iron_sock_t in = (iron_sock_t)p->wake_read, out = (iron_sock_t)p->wake_write;
    return bind(in, (struct sockaddr *)&addr, sizeof(addr)) == 0 &&
           getsockname(in, (struct sockaddr *)&addr, &len) == 0 &&
           connect(out, (struct sockaddr *)&addr, len) == 0 &&
           getsockname(out, (struct sockaddr *)&addr, &len) == 0 &&
           connect(in, (struct sockaddr *)&addr, len) == 0;
}
#endif

/* Opens what the wait needs. False with the system's error set. */
static bool net_poller_open_fds(IronNetPoller *p) {
#if defined(IRON_NET_POLLER_EPOLL)
    p->set = epoll_create1(EPOLL_CLOEXEC);
    if (p->set < 0) return false;
    p->wake_read = p->wake_write = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (p->wake_read < 0) return false;
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN;        /* data 0: no registration has that stamp */
    return epoll_ctl(p->set, EPOLL_CTL_ADD, (int)p->wake_read, &ev) == 0;
#elif defined(IRON_NET_POLLER_KQUEUE)
    p->set = kqueue();
    if (p->set < 0 || fcntl(p->set, F_SETFD, FD_CLOEXEC) != 0) return false;
    int ends[2];
    if (pipe(ends) != 0) return false;
    p->wake_read = ends[0];
    p->wake_write = ends[1];
    if (!net_poller_private_fd(ends[0]) || !net_poller_private_fd(ends[1])) return false;
    struct kevent ev;
    EV_SET(&ev, (uintptr_t)ends[0], EVFILT_READ, EV_ADD, 0, 0, NULL);
    return kevent(p->set, &ev, 1, NULL, 0, NULL) == 0;
#else
    return net_poller_wake_pair(p);
#endif
}

static void net_poller_free(IronNetPoller *p) {
    if (p->wake_read >= 0) IRON_NET_CLOSE(p->wake_read);
    if (p->wake_write >= 0 && p->wake_write != p->wake_read) IRON_NET_CLOSE(p->wake_write);
#ifndef IRON_NET_POLLER_POLL
    if (p->set >= 0) close(p->set);
#endif
    free(p);
}

/* ── The operations of net.iron ── */

/* `Net.poller`: the handle, or 0 with the cause recorded. */
int64_t Iron_netpollernative_open(void) {
    net_last_begin();
    IronNetPoller *p = (IronNetPoller *)calloc(1, sizeof(*p));
    if (!p) {
        net_last.code = IRON_ERR_NET_NO_MEMORY;
        return 0;
    }
#ifndef IRON_NET_POLLER_POLL
    p->set = -1;
#endif
    p->wake_read = p->wake_write = -1;
    if (!net_poller_open_fds(p)) {
        net_last.code = iron_net_err_from_last().code;
        net_poller_free(p);
        return 0;
    }
    return (int64_t)(intptr_t)p;
}

/* The end of the last handle: no task is in a call on the poller. */
void Iron_netpollernative_free(int64_t h) {
    IronNetPoller *p = (IronNetPoller *)(intptr_t)h;
    if (!p) return;
    net_poller_let_go(p);
    net_poller_free(p);
}

/* `NetPoller.close`: the sockets stay open and are watched no more. */
void Iron_netpollernative_close(int64_t h) {
    IronNetPoller *p = (IronNetPoller *)(intptr_t)h;
    iron_spin_lock(&p->lock);
    p->closed = true;
    iron_spin_unlock(&p->lock);
    net_poller_let_go(p);
    iron_spin_lock(&p->lock);
    net_poller_signal_locked(p);
    iron_spin_unlock(&p->lock);
}

void Iron_netpollernative_wake(int64_t h) {
    IronNetPoller *p = (IronNetPoller *)(intptr_t)h;
    iron_spin_lock(&p->lock);
    p->woken = true;
    net_poller_signal_locked(p);
    iron_spin_unlock(&p->lock);
}

int64_t Iron_netpollernative_count(int64_t h) {
    IronNetPoller *p = (IronNetPoller *)(intptr_t)h;
    iron_spin_lock(&p->lock);
    int64_t count = p->count;
    iron_spin_unlock(&p->lock);
    return count;
}

/* The registration a value names, locked, for a change of its watch; on a
 * failure NULL with *code set. A value that owns nothing (stamp 0) cannot be
 * watched: nothing tells when its descriptor is closed. */
static IronNetOwned *net_poller_lock_target(IronNetPoller *p, int64_t fd, int64_t stamp,
                                            int64_t *code) {
    *code = 0;
    if (fd >= 0 && stamp == 0) {
        *code = iron_net_err_argument("socket").code;
        return NULL;
    }
    iron_spin_lock(&p->lock);
    bool closed = p->closed;
    iron_spin_unlock(&p->lock);
    IronNetOwned *e = fd < 0 || closed ? NULL : net_lock_open(fd, stamp);
    if (!e) *code = IRON_ERR_NET_CLOSED;
    return e;
}

/* `NetPoller.add`: 0, or the code with the cause recorded. */
int64_t Iron_netpollernative_add(int64_t h, int64_t fd, int64_t stamp, int64_t token,
                                 int64_t interest) {
    IronNetPoller *p = (IronNetPoller *)(intptr_t)h;
    int64_t code;
    net_last_begin();
    IronNetOwned *e = net_poller_lock_target(p, fd, stamp, &code);
    if (e && e->poller) {
        code = iron_net_err_argument("socket").code;
    } else if (e) {
        e->armed = 0;
        int refused = net_poller_arm_locked(p, e, (int)interest);
        if (refused != 0) {
            code = iron_net_err_of(refused).code;
        } else {
            e->poller = p;
            e->token = token;
            e->round = 0;
            e->prev_watched = NULL;
            iron_spin_lock(&p->lock);
            bool closed = p->closed;
            e->interest = (int)interest;
            e->next_watched = p->first;
            if (p->first) p->first->prev_watched = e;
            p->first = e;
            p->count++;
            net_poller_changed_locked(p);
            iron_spin_unlock(&p->lock);
            if (closed) {       /* since the look above */
                net_unwatch_locked(e);
                code = IRON_ERR_NET_CLOSED;
            }
        }
    }
    if (e) net_unlock(e);
    if (code != 0) net_last_end_socket(code, fd, stamp, true);
    return code;
}

/* `NetPoller.change`: 0, or the code with the cause recorded; the socket
 * is watched as before then. */
int64_t Iron_netpollernative_change(int64_t h, int64_t fd, int64_t stamp, int64_t interest) {
    IronNetPoller *p = (IronNetPoller *)(intptr_t)h;
    int64_t code;
    net_last_begin();
    IronNetOwned *e = net_poller_lock_target(p, fd, stamp, &code);
    if (e && e->poller != p) {
        code = iron_net_err_argument("socket").code;
    } else if (e) {
        int refused = net_poller_arm_locked(p, e, (int)interest);
        if (refused != 0) {
            code = iron_net_err_of(refused).code;
        } else {
            iron_spin_lock(&p->lock);
            e->interest = (int)interest;
            net_poller_changed_locked(p);
            iron_spin_unlock(&p->lock);
        }
    }
    if (e) net_unlock(e);
    if (code != 0) net_last_end_socket(code, fd, stamp, true);
    return code;
}

/* `NetPoller.remove`: nothing for a socket this poller does not watch. */
void Iron_netpollernative_remove(int64_t h, int64_t fd, int64_t stamp) {
    IronNetPoller *p = (IronNetPoller *)(intptr_t)h;
    IronNetOwned *e = net_lock_value(fd, stamp);
    if (!e) return;
    if (e->poller == p) net_unwatch_locked(e);
    net_unlock(e);
}

/* What one wait found: for each socket its token and what it is ready for
 * (IRON_NET_WATCH_*). */
typedef struct {
    int64_t n;
    int64_t round;
    int64_t pairs[2 * IRON_NET_POLLER_BATCH];
} IronNetReady;

/* The system says the socket registered under `stamp` is ready for `what`. */
static void net_poller_found(IronNetPoller *p, IronNetReady *ready, int64_t stamp, int what) {
    if (stamp <= 0) return;
    IronNetOwned *e = net_slot((stamp & IRON_NET_SLOT_MASK) - 1);
    if (!e) return;
    iron_spin_lock(&e->lock);
    /* Not when it was closed, removed or changed since the system looked. */
    if (e->stamp == stamp && e->poller == p && (what &= e->interest) != 0) {
        if (e->round == ready->round) {
            /* kqueue reports reading and writing apart. */
            ready->pairs[e->found_at + 1] |= what;
        } else if (ready->n < IRON_NET_POLLER_BATCH) {
            e->round = ready->round;
            e->found_at = 2 * ready->n;
            ready->pairs[2 * ready->n] = e->token;
            ready->pairs[2 * ready->n + 1] = what;
            ready->n++;
        }
    }
    net_unlock(e);
}

#ifdef IRON_NET_POLLER_POLL
#ifdef _WIN32
typedef WSAPOLLFD iron_pollfd_t;
#else
typedef struct pollfd iron_pollfd_t;
#endif

/* The watched sockets as poll wants them, after the wake socket, and the
 * stamp of each. Called and returns with the poller's lock held; false when
 * there is no memory. */
static bool net_poller_snapshot_locked(IronNetPoller *p, iron_pollfd_t **fds, int64_t **stamps,
                                       int64_t *cap, int64_t *n) {
    while (p->count + 1 > *cap) {
        int64_t want = p->count + p->count / 2 + 16;
        iron_spin_unlock(&p->lock);
        iron_pollfd_t *more_fds = (iron_pollfd_t *)realloc(*fds, (size_t)want * sizeof(**fds));
        if (more_fds) *fds = more_fds;
        int64_t *more_stamps = (int64_t *)realloc(*stamps, (size_t)want * sizeof(**stamps));
        if (more_stamps) *stamps = more_stamps;
        iron_spin_lock(&p->lock);
        if (!more_fds || !more_stamps) return false;
        *cap = want;
    }
    memset(&(*fds)[0], 0, sizeof(**fds));
    (*fds)[0].fd = (iron_sock_t)p->wake_read;
    (*fds)[0].events = POLLIN;
    (*stamps)[0] = 0;
    *n = 1;
    for (IronNetOwned *e = p->first; e; e = e->next_watched) {
        if (e->interest == 0) continue;
        iron_pollfd_t *f = &(*fds)[*n];
        memset(f, 0, sizeof(*f));
        f->fd = (iron_sock_t)e->fd;
        f->events = (short)(((e->interest & IRON_NET_WATCH_READ) ? POLLIN : 0) |
                            ((e->interest & IRON_NET_WATCH_WRITE) ? POLLOUT : 0));
        (*stamps)[(*n)++] = e->stamp;
    }
    return true;
}
#endif

/* `NetPoller.wait`: token and readiness of each socket that is ready, one
 * after the other; empty after `wake`, and empty with the cause recorded
 * on a failure. */
Iron_List_int64_t Iron_netpollernative_wait(int64_t h, int64_t timeout) {
    IronNetPoller *p = (IronNetPoller *)(intptr_t)h;
    Iron_List_int64_t out;
    memset(&out, 0, sizeof(out));
    net_last_begin();
    IronNetReady ready;
    ready.n = 0;
    int64_t code = 0;
    if (timeout != 0) iron_sched_refuse("a socket");
    Iron_Deadline deadline = Iron_deadline_from_timeout_ms(timeout);
    int rem = timeout > 0 ? Iron_deadline_remaining_ms(deadline) : 0;
#if defined(IRON_NET_POLLER_EPOLL)
    struct epoll_event found[IRON_NET_POLLER_BATCH];
#elif defined(IRON_NET_POLLER_KQUEUE)
    struct kevent found[IRON_NET_POLLER_BATCH];
#else
    iron_pollfd_t *found = NULL;
    int64_t *stamps = NULL, cap = 0, looked_at = 0;
#endif
    for (;;) {
#if defined(IRON_NET_POLLER_EPOLL)
#ifdef IRON_TASKS_VIRTUAL
        int n = iron_task_epoll_wait(p->set, found, IRON_NET_POLLER_BATCH, rem);
#else
        int n = epoll_wait(p->set, found, IRON_NET_POLLER_BATCH, rem);
#endif
#elif defined(IRON_NET_POLLER_KQUEUE)
        struct timespec ts = { rem / 1000, (long)(rem % 1000) * 1000000L };
        int n = kevent(p->set, NULL, 0, found, IRON_NET_POLLER_BATCH, &ts);
#else
        iron_spin_lock(&p->lock);
        if (p->closed || !net_poller_snapshot_locked(p, &found, &stamps, &cap, &looked_at)) {
            code = p->closed ? IRON_ERR_NET_CLOSED : IRON_ERR_NET_NO_MEMORY;
            iron_spin_unlock(&p->lock);
            break;
        }
        p->waiters++;
        iron_spin_unlock(&p->lock);
        int slice = rem > IRON_NET_POLLER_SLICE_MS ? IRON_NET_POLLER_SLICE_MS : rem;
#ifdef _WIN32
        int n = WSAPoll(found, (ULONG)looked_at, slice);
#else
        int n = poll(found, (nfds_t)looked_at, slice);
#endif
#endif
        int refused = n < 0 ? IRON_NET_LAST_ERR() : 0;
        iron_spin_lock(&p->lock);
#ifdef IRON_NET_POLLER_POLL
        p->waiters--;
#endif
        bool woken = false;
        if (p->closed) {
            code = IRON_ERR_NET_CLOSED;
        } else if (n > 0) {
            ready.round = ++p->round;
            woken = p->woken;
            p->woken = false;
            net_poller_unsignal_locked(p);
        }
        iron_spin_unlock(&p->lock);
        /* What is found takes the lock of each socket, not the poller's. */
        if (code == 0 && n > 0) {
#if defined(IRON_NET_POLLER_EPOLL)
            for (int i = 0; i < n; i++) {
                uint32_t events = found[i].events;
                /* An error or a peer that is gone: the read or the write
                 * that follows says which. */
                bool gone = (events & (EPOLLERR | EPOLLHUP)) != 0;
                net_poller_found(p, &ready, (int64_t)found[i].data.u64,
                    (gone || (events & EPOLLIN) ? IRON_NET_WATCH_READ : 0) |
                    (gone || (events & EPOLLOUT) ? IRON_NET_WATCH_WRITE : 0));
            }
#elif defined(IRON_NET_POLLER_KQUEUE)
            for (int i = 0; i < n; i++) {
                net_poller_found(p, &ready, (int64_t)(intptr_t)found[i].udata,
                    found[i].filter == EVFILT_WRITE ? IRON_NET_WATCH_WRITE : IRON_NET_WATCH_READ);
            }
#else
            /* With more sockets than one wait can give, each wait starts at
             * another place, or those at the front would be the only ones
             * ever given. */
            int64_t from = looked_at <= IRON_NET_POLLER_BATCH
                ? 0 : ready.round * IRON_NET_POLLER_BATCH % looked_at;
            for (int64_t k = 0; k < looked_at; k++) {
                int64_t i = from + k < looked_at ? from + k : from + k - looked_at;
                int events = found[i].revents;
                if (events == 0) continue;
                bool gone = (events & (POLLERR | POLLHUP)) != 0;
                net_poller_found(p, &ready, stamps[i],
                    (gone || (events & POLLIN) ? IRON_NET_WATCH_READ : 0) |
                    (gone || (events & POLLOUT) ? IRON_NET_WATCH_WRITE : 0));
            }
#endif
        }
        if (code != 0 || woken || ready.n > 0) break;
        if (refused != 0 && refused != IRON_NET_EINTR) {
            code = iron_net_err_of(refused).code;
            break;
        }
        rem = timeout > 0 ? Iron_deadline_remaining_ms(deadline) : 0;
        if (rem <= 0) {
            code = IRON_ERR_NET_TIMEOUT;
            break;
        }
    }
#ifdef IRON_NET_POLLER_POLL
    free(found);
    free(stamps);
#endif
    if (code == 0 && ready.n > 0) {
        size_t bytes = (size_t)(2 * ready.n) * sizeof(int64_t);
        out.items = (int64_t *)malloc(bytes);
        if (!out.items) {
            code = IRON_ERR_NET_NO_MEMORY;
        } else {
            memcpy(out.items, ready.pairs, bytes);
            out.count = out.capacity = 2 * ready.n;
        }
    }
    net_last.code = code;
    return out;
}

/* Which NetError variant the last failure is; the numbers are those
 * `Net._error` of net.iron goes by. 0: no failure, -1: end of stream. */
int64_t Iron_net__error_kind(void) {
    int64_t code = net_last.code;
    if (code == 0) return 0;
    if (code == IRON_NET_LAST_END) return -1;
    if (net_last.resolve) return 3;                   /* Resolve */
    if (net_last.argument && net_last.argument[0] != '\0') return 1; /* InvalidArgument */
    switch (code) {
        case IRON_ERR_NET_INVALID_ARGUMENT: return 1;
        case IRON_ERR_NET_BAD_IP:           return 2; /* BadAddress */
        case IRON_ERR_NET_CONN_REFUSED:     return 4; /* Refused */
        case IRON_ERR_NET_UNREACHABLE:      return 5; /* Unreachable */
        case IRON_ERR_NET_ADDR_IN_USE:      return 6; /* AddressInUse */
        case IRON_ERR_NET_ADDR_NOT_AVAIL:   return 7; /* AddressNotAvailable */
        case IRON_ERR_NET_PERMISSION:       return 8; /* PermissionDenied */
        case IRON_ERR_NET_CONN_RESET:
        case IRON_ERR_NET_CONN_ABORTED:     return 9; /* Reset */
        case IRON_ERR_NET_TIMEOUT:          return 10; /* TimedOut */
        case IRON_ERR_NET_CANCELLED:        return 15; /* Cancelled */
        case IRON_ERR_NET_MSG_TOO_LARGE:    return 11; /* MessageTooLarge */
        case IRON_ERR_NET_NO_MEMORY:        return 12; /* OutOfMemory */
        /* The program closed the socket, or the value never held one.
         * With a system error number it is the system that refused the
         * descriptor, which is reported as such. */
        case IRON_ERR_NET_CLOSED:
        case IRON_ERR_NET_BAD_FD:           return net_last.sys == 0 ? 13 : 14; /* Closed */
        default:                            return 14; /* Other */
    }
}

/* ── For the modules of the library built on the engines (http) ──────────
 *
 * An engine answers with a code; what it knew when it failed stays in the
 * thread's record. A module that reports its own error enum clears the
 * record before the engine call and reads it after a failure. */
void iron_net_last_begin(void) { net_last_begin(); }

/* The system's error number of the failure, 0 when the system gave none. */
int64_t iron_net_last_sys(void) { return net_last.sys; }

/* Whether the failure was one of name resolution; *eai is the getaddrinfo
 * code then. */
bool iron_net_last_resolve(int64_t *eai) {
    if (eai) *eai = net_last.eai;
    return net_last.resolve;
}

/* The code that goes with iron_net_last_sys after a dial: that of the last
 * address tried, which is not always the engine's answer. 0: the same. */
int64_t iron_net_last_dial_code(void) { return net_last.iron_code; }

/* The code of iron_errors.h for a system error number a module read from
 * a call of its own. */
int64_t iron_net_code_of_sys(int64_t e) { return iron_net_translate_sys((int)e); }

/* The parameter an invalid argument names, "" for none. */
const char *iron_net_last_argument(void) {
    return net_last.argument ? net_last.argument : "";
}

/* The text of a getaddrinfo code. */
const char *iron_net_resolve_text(int64_t eai) {
    return eai != 0 ? gai_strerror((int)eai) : "the name has no address";
}

/* The system's error number, or the getaddrinfo code of a Resolve. */
int64_t Iron_net__error_errno(void) {
    return net_last.resolve ? net_last.eai : net_last.sys;
}

int64_t Iron_net__error_count(void) { return net_last.count; }

Iron_String Iron_net__error_argument(void) {
    const char *a = net_last.argument ? net_last.argument : "";
    return iron_string_from_cstr(a, strlen(a));
}

Iron_String Iron_net__error_endpoint(void) {
    return iron_string_from_cstr(net_last.endpoint, strlen(net_last.endpoint));
}

/* The text of the cause: gai_strerror, the system's message for the error
 * number, or a description of a failure that has no number. */
Iron_String Iron_net__error_message(void) {
    const char *text = NULL;
#ifdef _WIN32
    char buf[256];
#endif
    if (net_last.resolve) {
        text = net_last.eai != 0 ? gai_strerror((int)net_last.eai)
                                 : "the name has no address";
    } else if (net_last.sys != 0) {
#ifdef _WIN32
        DWORD n = FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                                 NULL, (DWORD)net_last.sys, 0, buf, (DWORD)sizeof(buf), NULL);
        while (n > 0 && (buf[n - 1] == '\r' || buf[n - 1] == '\n' || buf[n - 1] == ' ')) n--;
        buf[n] = '\0';
        text = n > 0 ? buf : "unknown system error";
#else
        text = strerror((int)net_last.sys);
#endif
    } else {
        switch (net_last.code) {
            case IRON_ERR_NET_AF_NOT_SUPPORTED: text = "address family not supported"; break;
            case IRON_ERR_NET_NOT_CONNECTED:    text = "the socket is not connected"; break;
            default:                            text = "the operation failed without a system error"; break;
        }
    }
    if (!text) text = "";
    return iron_string_from_cstr(text, strlen(text));
}
