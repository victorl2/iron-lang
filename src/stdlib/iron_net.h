#ifndef IRON_NET_H
#define IRON_NET_H

/* iron_net.h: the C side of the `net` module.
 *
 * Included by iron_net.c, by the modules of the library built on it
 * (http, websocket, mysql, tls) and by the unit tests. Generated C does
 * not include it: the compiler declares the functions net.iron names.
 *
 * Two layers:
 *
 *   - The engines (`Iron_Net_*_result`, `Iron_TcpSocket_*_result`, ...)
 *     answer with a value and an Iron_NetError code of iron_errors.h.
 *     They are what the other C modules and the unit tests call.
 *   - The Iron side (`Iron_net__tcp_dial` for `Net._tcp_dial`, and so on)
 *     answers with the value alone and leaves the cause of a failure in
 *     the thread's last error, read through `Iron_net__error_*`. net.iron
 *     wraps each in the public operation that returns
 *     Result[T, NetError] (#1879). The public operations are Iron
 *     functions, so no C function may be named as one would be
 *     (`Iron_net_tcp_dial`, `Iron_tcpsocket_read`, ...).
 *
 * All blocking operations take an Int millisecond timeout, one budget for
 * the whole call.
 */

#include <stdint.h>
#include <stdbool.h>
#include "runtime/iron_runtime.h"
#include "runtime/iron_errors.h"

/* ── Object types. Iron_TcpSocket and Iron_TcpListener must stay
 * layout-compatible with the Iron-side
 * `object TcpSocket { val fd: Int  val stamp: Int }`,
 * `object TcpListener { val fd: Int  val stamp: Int }`
 * declared in src/stdlib/net.iron. Iron_NetError here is the code an
 * engine answers with (0: success); it is not the Iron enum NetError,
 * which only generated code defines.
 *
 * `stamp` says which socket the value owns: the registration iron_net.c
 * made when it opened the descriptor. An operation acts on `fd` only
 * while it is registered under that stamp, so a value whose socket was
 * closed (through any copy) reaches no descriptor. Stamp 0 with fd >= 0
 * is a value that owns nothing and names a descriptor its maker manages. */
typedef struct Iron_NetError    { int64_t code; } Iron_NetError;
typedef struct Iron_TcpSocket   { int64_t fd; int64_t stamp; } Iron_TcpSocket;
typedef struct Iron_TcpListener { int64_t fd; int64_t stamp; } Iron_TcpListener;

/* ── What an engine answers with: the value and the code. */
typedef struct {
    Iron_TcpSocket v0;
    Iron_NetError  v1;
} Iron_Tuple_TcpSocket_NetError;

typedef struct {
    Iron_TcpListener v0;
    Iron_NetError    v1;
} Iron_Tuple_TcpListener_NetError;

typedef struct {
    int64_t       v0;
    Iron_NetError v1;
} Iron_Tuple_Int_NetError;

typedef struct {
    Iron_String   v0;
    Iron_NetError v1;
} Iron_Tuple_String_NetError;

/* Convenience aliases for the test file and impl. */
typedef Iron_Tuple_TcpSocket_NetError   Iron_Result_TcpSocket_Error;
typedef Iron_Tuple_TcpListener_NetError Iron_Result_TcpListener_Error;
typedef Iron_Tuple_Int_NetError         Iron_Result_Int_Error;
typedef Iron_Tuple_String_NetError      Iron_Result_String_NetError;

/* ── TCP engines ───────────────────────────────────────────────────────── */

Iron_Result_TcpSocket_Error   Iron_Net_tcp_dial_result(Iron_String host, int64_t port, int64_t timeout);
Iron_Result_TcpListener_Error Iron_Net_tcp_listen_result(Iron_String host, int64_t port);

Iron_Result_TcpSocket_Error Iron_TcpListener_accept_result(Iron_TcpListener l, int64_t timeout);

/* dial and listen for a module of the library that manages the descriptor
 * itself (http, websocket, mysql): the result owns nothing (stamp 0), the
 * module keeps the number and operates and closes through values built
 * from it. accept on such a listener returns such a socket. */
Iron_Result_TcpSocket_Error   iron_net_tcp_dial_raw(Iron_String host, int64_t port, int64_t timeout);
Iron_Result_TcpListener_Error iron_net_tcp_listen_raw(Iron_String host, int64_t port);

/* The same dial for a module whose Iron side reports a failed connect as
 * a NetError (websocket: `WebSocketError.Connect`): the thread's last
 * error is left as `Net._tcp_dial` leaves it, for `Net._error` to read. */
Iron_Result_TcpSocket_Error   iron_net_tcp_dial_raw_reported(Iron_String host, int64_t port, int64_t timeout);

/* One read of up to max_bytes as a String ("" with code 0 at end of
 * stream), and a write of the whole buffer (the count is what was
 * written, also on a failure). */
Iron_Result_String_NetError Iron_TcpSocket_read_string_result(Iron_TcpSocket s, int64_t max_bytes,
                                                               int64_t timeout);
Iron_Result_Int_Error Iron_TcpSocket_write_string_result(Iron_TcpSocket s, Iron_String buf,
                                                          int64_t timeout);

/* The same on byte buffers: one recv, one send. */
Iron_Result_Int_Error Iron_net_tcp_recv_bytes(Iron_TcpSocket s,
                                                uint8_t *buf,
                                                int64_t cap,
                                                int64_t timeout);
Iron_Result_Int_Error Iron_net_tcp_send_bytes(Iron_TcpSocket s,
                                                const uint8_t *buf,
                                                int64_t len,
                                                int64_t timeout);

/* `TcpSocket.close` and `TcpListener.close` of net.iron. */
void Iron_tcpsocket_close(Iron_TcpSocket s);
void Iron_tcplistener_close(Iron_TcpListener l);

static inline Iron_Result_Int_Error
Iron_TcpSocket_read_result(Iron_TcpSocket s, uint8_t *buf, int64_t cap, int64_t timeout) {
    return Iron_net_tcp_recv_bytes(s, buf, cap, timeout);
}
static inline Iron_Result_Int_Error
Iron_TcpSocket_write_result(Iron_TcpSocket s, const uint8_t *buf, int64_t len, int64_t timeout) {
    return Iron_net_tcp_send_bytes(s, buf, len, timeout);
}
static inline void Iron_TcpSocket_close(Iron_TcpSocket s) {
    Iron_tcpsocket_close(s);
}
static inline void Iron_TcpListener_close(Iron_TcpListener l) {
    Iron_tcplistener_close(l);
}

/* ── Phase 59 P03: UDP + IP address types ─────────────────────────────── */

/* UDP socket handle — layout-compatible with Iron
 * `object UdpSocket { val fd: Int  val stamp: Int }` (stamp: see TcpSocket) */
typedef struct Iron_UdpSocket { int64_t fd; int64_t stamp; } Iron_UdpSocket;

/* IPv4 address — LAYOUT-COMPATIBLE with compiler-emitted
 * `struct Iron_IPv4Addr { int64_t a, b, c, d; }`.
 *
 * Rationale: the Iron-side `object IPv4Addr { val a, b, c, d: Int }` is
 * the canonical layout because it flows through Iron functions by value. The C side must match
 * byte-for-byte — same struct, same order, same int64_t fields. The C
 * wrappers (inet_pton/inet_ntop helpers) convert between the 4 int64
 * octet-in-low-byte representation and the contiguous uint8_t[4] that
 * libc expects. */
typedef struct Iron_IPv4Addr {
    int64_t a;
    int64_t b;
    int64_t c;
    int64_t d;
} Iron_IPv4Addr;

/* IPv6 address — LAYOUT-COMPATIBLE with compiler-emitted
 * `struct Iron_IPv6Addr { Iron_String bytes; Iron_String zone; }`.
 *
 * `bytes` is ALWAYS a 16-byte Iron_String payload containing the raw
 * octets (not a hex/canonical string — real bytes). `zone` is the
 * optional zone identifier (empty Iron_String when absent). The C
 * wrappers call iron_string_cstr(&bytes) to get a pointer into the
 * 16-byte payload for inet_ntop. */
typedef struct Iron_IPv6Addr {
    Iron_String bytes;
    Iron_String zone;
} Iron_IPv6Addr;

/* ── Result tuples for UDP and IP wrappers ────────────────────────────── */
typedef struct {
    Iron_UdpSocket v0;
    Iron_NetError  v1;
} Iron_Tuple_UdpSocket_NetError;

typedef struct {
    Iron_IPv4Addr v0;
    Iron_NetError v1;
} Iron_Tuple_IPv4Addr_NetError;

typedef struct {
    Iron_IPv6Addr v0;
    Iron_NetError v1;
} Iron_Tuple_IPv6Addr_NetError;

typedef Iron_Tuple_UdpSocket_NetError Iron_Result_UdpSocket_NetError;
typedef Iron_Tuple_IPv4Addr_NetError  Iron_Result_IPv4Addr_NetError;
typedef Iron_Tuple_IPv6Addr_NetError  Iron_Result_IPv6Addr_NetError;
typedef Iron_Tuple_Int_NetError       Iron_Result_Int_NetError;  /* shared with TCP */

/* ── UDP engines ───────────────────────────────────────────────────────── */
Iron_Result_UdpSocket_NetError Iron_Net_udp_bind_result(Iron_String host, int64_t port);

Iron_Result_Int_NetError Iron_Net_udp_sendto_v4_result(Iron_UdpSocket s,
                                                        Iron_String    buf,
                                                        Iron_IPv4Addr  addr,
                                                        int64_t        port,
                                                        int64_t        timeout);

Iron_Result_Int_NetError Iron_Net_udp_sendto_v6_result(Iron_UdpSocket s,
                                                        Iron_String    buf,
                                                        Iron_IPv6Addr  addr,
                                                        int64_t        port,
                                                        int64_t        timeout);

/* The byte-buffer receive: the allocation-free engine beneath the
 * UdpPacket form. */
typedef struct {
    int64_t       nbytes;
    int64_t       addr_family;  /* 4 = AF_INET, 6 = AF_INET6, 0 on error */
    Iron_String   addr_bytes;   /* 4 or 16 raw octets */
    Iron_String   addr_zone;    /* v6 zone or "" */
    int64_t       port;
    Iron_NetError err;
} Iron_UdpRecvResult;

Iron_UdpRecvResult Iron_net_udp_recvfrom_bytes(Iron_UdpSocket s,
                                                uint8_t       *buf,
                                                int64_t        cap,
                                                int64_t        timeout);

/* Layout-compatible with object UdpPacket in stdlib/net.iron. */
typedef struct Iron_UdpPacket {
    Iron_String   data;
    Iron_String   address;
    int64_t       port;
    bool          truncated;
} Iron_UdpPacket;

/* One datagram as a UdpPacket; *code is the error, 0 for a datagram. A
 * datagram longer than max_bytes is a datagram: `truncated` is set. */
Iron_UdpPacket Iron_UdpSocket_recvfrom_packet_result(Iron_UdpSocket s, int64_t max_bytes,
                                                     int64_t timeout, int64_t *code);

/* `UdpSocket.close` of net.iron. */
void Iron_udpsocket_close(Iron_UdpSocket s);

/* ── IP address parse/format ───────────────────────────────────────────── */
Iron_Result_IPv4Addr_NetError Iron_Net_ipv4addr_parse_result(Iron_String s);
Iron_Result_IPv6Addr_NetError Iron_Net_ipv6addr_parse_result(Iron_String s);
/* "" for a value that names no address (an octet outside 0..255, bytes
 * that are not 16 long). */
Iron_String Iron_Net_ipv4addr_format(Iron_IPv4Addr a);
Iron_String Iron_Net_ipv6addr_format(Iron_IPv6Addr a);

/* ── Phase 59 P04: DNS lookup_host ────────────────────────────────────────
 *
 * Iron-side signature of the private function:
 *   func Net._lookup_host(name: String, timeout: Int) -> [Address]
 *
 * The `Address` type is an Iron ADT: `enum Address { V4(IPv4Addr), V6(IPv6Addr) }`.
 * The compiler emits:
 *   typedef enum { Iron_Address_TAG_V4 = 0, Iron_Address_TAG_V6 = 1 } Iron_Address_Tag;
 *   struct Iron_Address { Iron_Address_Tag tag; Iron_Address_data_t data; };
 *
 * Forward-declared here with the IRON_ADDRESS_STRUCT_DEFINED guard. The
 * Unity tests include this header alongside iron_runtime.h and never see
 * the compiler-emitted version, so the forward decl + a minimal
 * tag-payload mirror is sufficient for the tests to inspect .tag. */
#ifndef IRON_ADDRESS_STRUCT_DEFINED
#define IRON_ADDRESS_STRUCT_DEFINED
typedef enum {
    Iron_Address_TAG_V4 = 0,
    Iron_Address_TAG_V6 = 1
} Iron_Address_Tag;

typedef struct { Iron_IPv4Addr _0; } Iron_Address_V4_data;
typedef struct { Iron_IPv6Addr _0; } Iron_Address_V6_data;

typedef union {
    char                  _dummy;
    Iron_Address_V4_data  V4;
    Iron_Address_V6_data  V6;
} Iron_Address_data_t;

typedef struct Iron_Address {
    Iron_Address_Tag    tag;
    Iron_Address_data_t data;
} Iron_Address;
#endif /* IRON_ADDRESS_STRUCT_DEFINED */

/* Iron's [Address] lowers to Iron_List_Iron_Address in C. This type is
 * layout-compatible with the compiler-emitted IRON_LIST_DECL expansion
 * (items/count/capacity). The Unity tests construct lists through the
 * C wrapper and free items via plain `free()` — they never touch the
 * compiler-emitted list helpers. */
#ifndef IRON_LIST_IRON_ADDRESS_STRUCT_DEFINED
#define IRON_LIST_IRON_ADDRESS_STRUCT_DEFINED
typedef struct Iron_List_Iron_Address {
    Iron_Address *items;
    int64_t       count;
    int64_t       capacity;
    uint16_t storage_align;
} Iron_List_Iron_Address;
#endif

typedef struct {
    Iron_List_Iron_Address v0;
    Iron_NetError          v1;
} Iron_Result_AddressList_NetError;

/* Resolves a name on the I/O pool within the budget; the list is empty on
 * a failure. */
Iron_Result_AddressList_NetError Iron_Net_lookup_host_result(Iron_String name, int64_t timeout_ms);

/* Test hook: `hook` is called with the wait of each lookup after its job
 * is submitted and before its deadline is first looked at; NULL removes
 * it. A test holds the caller there until the worker has finished. */
void iron_net_test_before_dns_deadline(void (*hook)(Iron_PoolWait *));

static inline Iron_UdpRecvResult
Iron_UdpSocket_recvfrom_result(Iron_UdpSocket s, uint8_t *buf,
                                 int64_t cap, int64_t timeout) {
    return Iron_net_udp_recvfrom_bytes(s, buf, cap, timeout);
}
static inline void Iron_UdpSocket_close(Iron_UdpSocket s) {
    Iron_udpsocket_close(s);
}

/* ── The Iron side (#1879): the private functions of net.iron ────────────
 *
 * Each answers with the value alone (a socket with fd -1, "", an empty
 * list on a failure) and leaves the cause in the thread's last error. */
Iron_TcpSocket   Iron_net__tcp_dial(Iron_String host, int64_t port, int64_t timeout);
Iron_TcpListener Iron_net__tcp_listen(Iron_String host, int64_t port);
int64_t          Iron_tcplistener__port(Iron_TcpListener l);
int64_t          Iron_udpsocket__port(Iron_UdpSocket s);
Iron_TcpSocket   Iron_tcplistener__accept(Iron_TcpListener l, int64_t timeout);
Iron_String      Iron_tcpsocket__read(Iron_TcpSocket s, int64_t max_bytes, int64_t timeout);
int64_t          Iron_tcpsocket__write(Iron_TcpSocket s, Iron_String buf, int64_t timeout);
Iron_UdpSocket   Iron_net__udp_bind(Iron_String host, int64_t port);
int64_t          Iron_net__udp_sendto_v4(Iron_UdpSocket s, Iron_String buf, Iron_IPv4Addr addr,
                                         int64_t port, int64_t timeout);
int64_t          Iron_net__udp_sendto_v6(Iron_UdpSocket s, Iron_String buf, Iron_IPv6Addr addr,
                                         int64_t port, int64_t timeout);
Iron_UdpPacket   Iron_udpsocket__recvfrom(Iron_UdpSocket s, int64_t max_bytes, int64_t timeout);
Iron_IPv4Addr    Iron_ipv4addr__parse(Iron_String s);
Iron_IPv6Addr    Iron_ipv6addr__parse(Iron_String s);
/* `IPv4Addr.format`, `IPv6Addr.format`: stop the program on a value that
 * names no address. */
Iron_String      Iron_ipv4addr_format(Iron_IPv4Addr a);
Iron_String      Iron_ipv6addr_format(Iron_IPv6Addr a);
Iron_List_Iron_Address Iron_net__lookup_host(Iron_String name, int64_t timeout);

/* NetPoller (#3609). A handle is a heap object in an int64, owned by
 * NetPollerCore of net.iron, whose drop calls free. A socket is given by
 * the fields of its value; `interest` is 1 (read), 2 (write), both or 0. */
int64_t           Iron_netpollernative_open(void);
int64_t           Iron_netpollernative_add(int64_t h, int64_t fd, int64_t stamp, int64_t token,
                                           int64_t interest);
int64_t           Iron_netpollernative_change(int64_t h, int64_t fd, int64_t stamp,
                                              int64_t interest);
void              Iron_netpollernative_remove(int64_t h, int64_t fd, int64_t stamp);
/* Token and readiness of each ready socket, one after the other. */
Iron_List_int64_t Iron_netpollernative_wait(int64_t h, int64_t timeout);
void              Iron_netpollernative_wake(int64_t h);
void              Iron_netpollernative_close(int64_t h);
void              Iron_netpollernative_free(int64_t h);
int64_t           Iron_netpollernative_count(int64_t h);

/* The last error of this thread. `kind` is the NetError variant (see
 * Iron_net__error_kind in iron_net.c), 0 for none, -1 for the end of the
 * stream on a read. `errno` is the system's error number or, for a name
 * that did not resolve, the getaddrinfo code. */
int64_t     Iron_net__error_kind(void);
int64_t     Iron_net__error_errno(void);
int64_t     Iron_net__error_count(void);
Iron_String Iron_net__error_argument(void);
Iron_String Iron_net__error_endpoint(void);
Iron_String Iron_net__error_message(void);

/* What the engines of this thread knew when one failed, for a module of
 * the library that reports its own error enum (http): clear the record
 * before the engine call, read it after a failure. */
void        iron_net_last_begin(void);
int64_t     iron_net_last_sys(void);
bool        iron_net_last_resolve(int64_t *eai);
int64_t     iron_net_last_dial_code(void);
const char *iron_net_last_argument(void);
int64_t     iron_net_code_of_sys(int64_t e);
const char *iron_net_resolve_text(int64_t eai);

/* ── For the modules of the library whose values own a socket through a
 * registration of this module (http: HttpServer, HttpConnection; the
 * server side of a WebSocket made from an HttpConnection). See "Which
 * socket value owns an open descriptor" in iron_net.c. ── */

/* Registers a descriptor the caller just opened or accepted: its stamp,
 * or 0 when there is no memory for the entry (the caller closes the
 * descriptor). `peer`: a connection, whose endpoint is the other side. */
int64_t iron_net_adopt(int64_t fd, bool peer);

/* Sends what is written to a TCP connection at once (TCP_NODELAY). Every
 * connection of http and websocket has it: a message in more than one
 * write otherwise waits for the peer's delayed acknowledgement of the
 * first, about 40 ms (#1948). A connection whose peer is already gone may
 * refuse the option; the next read or write says so. */
void iron_net_set_nodelay(int64_t fd);

/* Starts an operation on the socket a value owns. 0, with *hold to give
 * to iron_net_release: the descriptor stays open, and stays this
 * registration's, until then. Otherwise IRON_ERR_NET_CLOSED (the socket
 * was closed, or the value owns nothing: stamp 0) or IRON_ERR_NET_BAD_FD,
 * and nothing may be done with `fd`. */
int  iron_net_hold(int64_t fd, int64_t stamp, void **hold);
void iron_net_release(void *hold);
/* Whether a close was asked for while the hold is kept: what the socket
 * reports from then on (an end of stream, a reset) is that close. */
bool iron_net_hold_closing(const void *hold);

/* Closes a connection a value owns without resetting it while the peer
 * is still sending (see iron_net.c). Only the first close of the
 * registration does anything. `only_if_input`: linger only when input is
 * waiting, close at once otherwise. A value that owns nothing (stamp 0)
 * closes nothing. */
void iron_net_close_lingering(int64_t fd, int64_t stamp, bool only_if_input);

/* Whether the hold's registration is still named by `stamp` and no close
 * was asked for: false once the socket was closed or given to a new owner
 * (iron_net_restamp) while the hold is kept. */
bool iron_net_hold_names(const void *hold, int64_t stamp);

/* Gives the socket of a value to a new owner: the registration gets a new
 * stamp (returned; 0 when the value does not own an open socket, or a
 * close was asked for), and every copy of the old value from then on
 * names a closed socket. Operations in progress keep their hold. */
int64_t iron_net_restamp(int64_t fd, int64_t stamp);

#endif /* IRON_NET_H */
