"""The net module (manual 9.11, networking.md "TCP", "UDP", "DNS and
addresses"): loopback TCP servers and clients in one program, UDP pairs,
and IPv4 / IPv6 parsing and formatting.

TCP: a server task accepts connections and echoes length-prefixed frames
(10 ASCII digits, then the payload) until a zero-length frame; clients send
messages of random sizes (0 bytes to 300 KB of binary data with zero
bytes), written whole or in random fragments and read back in random read
sizes, sequentially or from up to 12 concurrent client tasks. Single writes
of up to 2 MB must be written whole within the deadline. Edge cases: a
port nobody listens on (Refused), reads and accepts that time out
(TimedOut, with the budget of the call and 0 bytes written), end of stream
(Ok(null), again on the next read), a peer that resets with unread data
(Reset, 0 bytes written), invalid sizes and ports (InvalidArgument with
the parameter's name; a max_bytes of 0 is Ok("")), hosts holding a zero
byte (InvalidArgument("host")), reading from and writing to a socket value
that holds no socket (Closed).

UDP: datagrams of 0 .. 65507 bytes to a bound receiver, received with
limits above and below their size (a packet with `truncated` set, not an
error), timeouts (TimedOut), invalid limits (InvalidArgument("max_bytes")),
a datagram too large to send (MessageTooLarge with its length), invalid
ports (InvalidArgument("port")) and octets outside 0..255 (BadAddress with
the octets as given); the same over the IPv6 loopback (Net.udp_sendto_v6)
where there is one, with address values whose bytes are not 16 long
(BadAddress) and zones that name no interface (InvalidArgument("zone")).

DNS: Net.lookup_host on address literals, which need no resolver (one
address, the literal), on the empty name (Resolve) and on names holding a
zero byte (InvalidArgument("name")).

Addresses: IPv4Addr / IPv6Addr parse against the platform inet_pton
(socket.inet_pton in Python), zone identifiers (with the %25 URL form), and
format against inet_ntop; a zero byte, an empty zone or a zone over 63
bytes is BadAddress with the text as given. `format` of a value that is no
address (an octet outside 0..255, bytes not 16 long) stops the program, so
no program calls it: those values are covered through the sends above.

Every operation returns a Result; the programs print "ok" or the error
through `ne`, which gives the variant and the fields that are the same on
every platform (not error numbers, endpoints or system messages).
"""
import socket
import sys

from stdfz_common import StdGen, Probe, lit, qtext, b2s
from pf_iofs import blob, digest

HELPERS = '''func digest(s: String) -> Int {
    var h = 7
    var i = 0
    while i < s.byte_len() {
        h = (h * 31 + s.byte_at(i)) % 1000000007
        i += 1
    }
    return h
}

func blob(n: Int, seed: Int) -> String {
    -- a 997-byte pseudo-random chunk repeated (an append per byte would
    -- be quadratic, #597)
    var x = seed
    var chunk = ""
    for i in range(min(n, 997)) {
        x = (x * 1103515245 + 12345) % 2147483648
        chunk += String.from_byte(x / 65536 % 256)
    }
    if n <= 997 {
        return chunk
    }
    return chunk.repeat(n / 997) + chunk.byte_slice(0, n % 997)
}

-- A NetError as a tag that is the same on every platform: the variant
-- and the fields a model can predict (not error numbers, endpoints with
-- ephemeral ports or system messages).
func ne(e: NetError) -> String {
    match e {
        NetError.InvalidArgument(a) -> { return "InvalidArgument(" + a + ")" }
        NetError.BadAddress(t) -> { return "BadAddress(" + q(t) + ")" }
        NetError.Resolve(h, c, m) -> { return "Resolve(" + q(h) + ")" }
        NetError.Refused(ep, n) -> { return "Refused" }
        NetError.Unreachable(ep, n) -> { return "Unreachable" }
        NetError.AddressInUse(ep, n) -> { return "AddressInUse" }
        NetError.AddressNotAvailable(ep, n) -> { return "AddressNotAvailable" }
        NetError.PermissionDenied(ep, n) -> { return "PermissionDenied" }
        NetError.Reset(ep, n, w) -> { return "Reset({w})" }
        NetError.TimedOut(ep, t, w) -> { return "TimedOut({t},{w})" }
        NetError.Cancelled(ep, w) -> { return "Cancelled({w})" }
        NetError.MessageTooLarge(ep, n) -> { return "MessageTooLarge({n})" }
        NetError.OutOfMemory -> { return "OutOfMemory" }
        NetError.Closed -> { return "Closed" }
        NetError.Other(ep, n, m) -> { return "Other" }
    }
    return "?"
}

-- Each *_of takes a Result apart into the value and "ok" or the error's
-- tag; on an error the value is a placeholder nothing reads.
func sock_of(r: Result[TcpSocket, NetError]) -> (TcpSocket, String) {
    match r {
        Result.Ok(s) -> { return (s, "ok") }
        Result.Err(e) -> { return (TcpSocket(-1, 0), ne(e)) }
    }
    return (TcpSocket(-1, 0), "?")
}

func lis_of(r: Result[TcpListener, NetError]) -> (TcpListener, String) {
    match r {
        Result.Ok(l) -> { return (l, "ok") }
        Result.Err(e) -> { return (TcpListener(-1, 0), ne(e)) }
    }
    return (TcpListener(-1, 0), "?")
}

func udp_of(r: Result[UdpSocket, NetError]) -> (UdpSocket, String) {
    match r {
        Result.Ok(u) -> { return (u, "ok") }
        Result.Err(e) -> { return (UdpSocket(-1, 0), ne(e)) }
    }
    return (UdpSocket(-1, 0), "?")
}

-- "ok" with the data, "eof" at the end of the stream, or the error's tag.
func read_of(r: Result[String?, NetError]) -> (String, String) {
    match r {
        Result.Ok(d) -> {
            if d != null {
                return (d, "ok")
            }
            return ("", "eof")
        }
        Result.Err(e) -> { return ("", ne(e)) }
    }
    return ("", "?")
}

func void_of(r: Result[Void, NetError]) -> String {
    match r {
        Result.Ok(_) -> { return "ok" }
        Result.Err(e) -> { return ne(e) }
    }
    return "?"
}

func pkt_of(r: Result[UdpPacket, NetError]) -> (UdpPacket, String) {
    match r {
        Result.Ok(p) -> { return (p, "ok") }
        Result.Err(e) -> { return (UdpPacket("", "", 0, false), ne(e)) }
    }
    return (UdpPacket("", "", 0, false), "?")
}

func v4_of(r: Result[IPv4Addr, NetError]) -> (IPv4Addr, String) {
    match r {
        Result.Ok(a) -> { return (a, "ok") }
        Result.Err(e) -> { return (IPv4Addr(0, 0, 0, 0), ne(e)) }
    }
    return (IPv4Addr(0, 0, 0, 0), "?")
}

func v6_of(r: Result[IPv6Addr, NetError]) -> (IPv6Addr, String) {
    match r {
        Result.Ok(a) -> { return (a, "ok") }
        Result.Err(e) -> { return (IPv6Addr("", ""), ne(e)) }
    }
    return (IPv6Addr("", ""), "?")
}

func addrs_text(addrs: [Address]) -> String {
    var t = ""
    for a in addrs {
        match a {
            Address.V4(v) -> { t += " v4=" + IPv4Addr.format(v) }
            Address.V6(v) -> { t += " v6=" + IPv6Addr.format(v) }
        }
    }
    return t
}

-- "ok", the number of addresses and their text, or the error's tag.
func lookup_text(r: Result[[Address], NetError]) -> String {
    match r {
        Result.Ok(addrs) -> { return "ok {addrs.len()}" + addrs_text(addrs) }
        Result.Err(e) -> { return ne(e) }
    }
    return "?"
}

func listen_any() -> (TcpListener, Int) {
    var p = 20000 + (Time.now_ns() / 1000) % 40000
    var tries = 0
    while tries < 300 {
        val (l, e) = lis_of(Net.tcp_listen("127.0.0.1", p))
        if e == "ok" {
            return (l, p)
        }
        p = 20000 + (p - 20000 + 7919) % 40000
        tries += 1
    }
    return (TcpListener(-1, 0), -1)
}

func udp_any() -> (UdpSocket, Int) {
    var p = 20000 + (Time.now_ns() / 1000 + 17) % 40000
    var tries = 0
    while tries < 300 {
        val (u, e) = udp_of(Net.udp_bind("127.0.0.1", p))
        if e == "ok" {
            return (u, p)
        }
        p = 20000 + (p - 20000 + 7919) % 40000
        tries += 1
    }
    return (UdpSocket(-1, 0), -1)
}

func udp6_any() -> (UdpSocket, Int) {
    var p = 20000 + (Time.now_ns() / 1000 + 29) % 40000
    var tries = 0
    while tries < 300 {
        val (u, e) = udp_of(Net.udp_bind("::1", p))
        if e == "ok" {
            return (u, p)
        }
        p = 20000 + (p - 20000 + 7919) % 40000
        tries += 1
    }
    return (UdpSocket(-1, 0), -1)
}

-- "ok", or the tag of the write that failed.
func write_all(s: TcpSocket, data: String, chunk: Int) -> String {
    var off = 0
    val n = data.byte_len()
    while off < n {
        var end = n
        if chunk > 0 and off + chunk < n {
            end = off + chunk
        }
        val w = void_of(TcpSocket.write(s, data.byte_slice(off, end), 10000))
        if w != "ok" {
            return w
        }
        off = end
    }
    return "ok"
}

-- The bytes read and "ok", "eof" when the stream ended first, or the tag
-- of the read that failed.
func read_exact(s: TcpSocket, n: Int, maxr: Int) -> (String, String) {
    var out = ""
    while out.byte_len() < n {
        val (d, e) = read_of(TcpSocket.read(s, min(maxr, n - out.byte_len()), 10000))
        if e != "ok" {
            return (out, e)
        }
        out += d
    }
    return (out, "ok")
}

func frame(n: Int) -> String {
    return "{n}".pad_left(10, "0")
}

func echo_conn(s: TcpSocket) -> Int {
    var served = 0
    var going = true
    while going {
        val (h, e) = read_exact(s, 10, 10)
        if e != "ok" {
            going = false
            served = -100 - served
        } else {
            val n = h.to_int_or(0)
            if n == 0 {
                going = false
            } else {
                val (body, e2) = read_exact(s, n, 65536)
                if e2 != "ok" {
                    going = false
                    served = -100 - served
                } else {
                    if write_all(s, h + body, 0) != "ok" {
                        going = false
                    }
                    served += 1
                }
            }
        }
    }
    TcpSocket.close(s)
    return served
}

func serve(l: TcpListener, conns: Int) -> Int {
    var total = 0
    for i in range(conns) {
        val (c, e) = sock_of(TcpListener.accept(l, 20000))
        if e != "ok" {
            return -1000
        }
        total += echo_conn(c)
    }
    TcpListener.close(l)
    return total
}

func drain(l: TcpListener, n: Int) -> Int {
    val (c, e) = sock_of(TcpListener.accept(l, 20000))
    if e != "ok" {
        return -1
    }
    val (d, e2) = read_exact(c, n, 1048576)
    TcpSocket.close(c)
    TcpListener.close(l)
    return digest(d)
}'''


MAX_DATAGRAM = 9216 if sys.platform == 'darwin' else 65507


def _have_v6():
    try:
        with socket.socket(socket.AF_INET6, socket.SOCK_DGRAM) as s:
            s.bind(('::1', 0))
        return True
    except OSError:
        return False


HAVE_V6 = _have_v6()


def frame(n):
    return b'%010d' % n


class NetGen(StdGen):
    NPROBES = (3, 7)

    def __init__(self, rng):
        super().__init__(rng)
        for m in ('net', 'time'):
            self.need_import(m)
        self.need('net', HELPERS)

    def msg(self):
        r = self.r
        n = r.choice([0, 1, 2, 9, 10, 100, 1460, 4096, 65535, 65536, 65537, 100000, 300000])
        if n == 0:
            return None
        seed = r.randint(1, 10**6)
        return n, seed

    def p_echo(self):
        r = self.r
        code, out = [], []
        nclients = r.choice([1, 1, 2, 3])
        conc = nclients > 1 and r.random() < 0.5
        code += ['val (l, port) = listen_any()',
                 f'val srv = spawn("srv") {{', f'    return serve(l, {nclients})', '}']
        total = 0
        summaries = []
        for k in range(nclients):
            msgs = [m for m in (self.msg() for _ in range(r.randint(0, 4))) if m]
            if conc:
                msgs = [m for m in msgs if m[0] <= 60000]   # all fit the socket buffers
            body = [f'val (c, e) = sock_of(Net.tcp_dial("127.0.0.1", port, 5000))', 'var res = e']
            exp = 'ok'
            for (n, seed) in msgs:
                chunk = r.choice([0, 0, 1, 7, 1000, 4096])
                if n > 20000 and chunk in (1, 7):
                    chunk = 999
                rd = r.choice([1, 3, 10, 512, 65536, 1000000])
                if n + 10 > 20000 and rd < 512:
                    rd = 512
                body += ['{', f'    val m = blob({n}, {seed})',
                         f'    val werr = write_all(c, frame({n}) + m, {chunk})',
                         f'    val (back, rerr) = read_exact(c, {n + 10}, {rd})',
                         '    res += " {werr} {rerr} {back.byte_len()} {digest(back)}"', '}']
                b = frame(n) + blob(n, seed)
                exp += f' ok ok {n + 10} {digest(b)}'
            body += ['res += " {write_all(c, frame(0), 0)}"', 'TcpSocket.close(c)']
            exp += ' ok'
            total += len(msgs)
            summaries.append((body, exp))
        for k, (body, exp) in enumerate(summaries):
            if conc:
                code += [f'val cl{k} = spawn("c{k}") {{'] + ['    ' + x for x in body] + ['    return res', '}']
            else:
                tag = self.fresh('t')
                code += ['{'] + ['    ' + x for x in body] + [f'    println("{tag} " + res)', '}']
                out.append(f'{tag} {exp}')
        if conc:
            for k, (body, exp) in enumerate(summaries):
                tag = self.fresh('t')
                code.append(f'println("{tag} " + await cl{k})')
                out.append(f'{tag} {exp}')
        self.raw(code, out, ['await srv'], [total])
        return Probe(code, out)

    def p_bigwrite(self):
        r = self.r
        code, out = [], []
        n = r.choice([100000, 1000000, 2000000])
        seed = r.randint(1, 10**6)
        code += ['val (l, port) = listen_any()', f'val dr = spawn("drain") {{',
                 f'    return drain(l, {n})', '}',
                 'val (c, e) = sock_of(Net.tcp_dial("127.0.0.1", port, 5000))',
                 f'val big = blob({n}, {seed})', 'val we = void_of(TcpSocket.write(c, big, 20000))',
                 'TcpSocket.close(c)']
        self.raw(code, out, ['e', 'we', 'await dr'], ['ok', 'ok', digest(blob(n, seed))])
        return Probe(code, out)

    def p_many(self):
        r = self.r
        code, out = [], []
        n = r.choice([4, 8, 12])
        code += ['val (l, port) = listen_any()', f'val srv = spawn("srv") {{', f'    return serve(l, {n})', '}']
        exps = []
        for k in range(n):
            sz = r.choice([1, 10, 500, 3000])
            seed = r.randint(1, 10**6)
            code += [f'val m{k} = spawn("m{k}") {{', '    val (c, e) = sock_of(Net.tcp_dial("127.0.0.1", port, 10000))',
                     f'    val werr = write_all(c, frame({sz}) + blob({sz}, {seed}) + frame(0), 0)',
                     f'    val (back, rerr) = read_exact(c, {sz + 10}, 4096)',
                     '    TcpSocket.close(c)',
                     '    return "{e} {werr} {rerr} {digest(back)}"', '}']
            exps.append(f'ok ok ok {digest(frame(sz) + blob(sz, seed))}')
        for k in range(n):
            tag = self.fresh('t')
            code.append(f'println("{tag} " + await m{k})')
            out.append(f'{tag} {exps[k]}')
        self.raw(code, out, ['await srv'], [n])
        return Probe(code, out)

    def p_edges(self):
        r = self.r
        code, out = [], []
        k = r.choice(['refused', 'read_timeout', 'accept_timeout', 'eof', 'reset', 'badargs',
                      'badfd', 'badhost'])
        DIAL = 'val (c, e) = sock_of(Net.tcp_dial("127.0.0.1", port, 2000))'
        ACCEPT = 'val (sc, ae) = sock_of(TcpListener.accept(l, 2000))'
        if k == 'refused':
            code += ['val (l, port) = listen_any()', 'TcpListener.close(l)', DIAL]
            self.raw(code, out, ['e'], ['Refused'])
        elif k == 'read_timeout':
            to = r.choice([0, 1, 30])
            code += ['val (l, port) = listen_any()', DIAL, ACCEPT,
                     f'val (d, re) = read_of(TcpSocket.read(c, 100, {to}))',
                     f'val (d2, re2) = read_of(TcpSocket.read(sc, 100, {to}))',
                     'TcpSocket.close(c)', 'TcpSocket.close(sc)', 'TcpListener.close(l)']
            self.raw(code, out, ['e', 'ae', 're', 'd.byte_len()', 're2'],
                     ['ok', 'ok', f'TimedOut({to},0)', 0, f'TimedOut({to},0)'])
        elif k == 'accept_timeout':
            to = r.choice([0, 1, 25])
            code += ['val (l, port) = listen_any()', f'val (c, e) = sock_of(TcpListener.accept(l, {to}))',
                     'TcpListener.close(l)']
            self.raw(code, out, ['e'], [f'TimedOut({to},0)'])
        elif k == 'eof':
            # the end of the stream is Ok(null) ("eof"), and stays so
            code += ['val (l, port) = listen_any()', DIAL, ACCEPT,
                     'val we = void_of(TcpSocket.write(sc, "bye", 1000))', 'TcpSocket.close(sc)',
                     'val (d, re) = read_exact(c, 3, 100)',
                     'val (d2, re2) = read_of(TcpSocket.read(c, 100, 2000))',
                     'val (d3, re3) = read_of(TcpSocket.read(c, 100, 2000))',
                     'TcpSocket.close(c)', 'TcpListener.close(l)']
            self.raw(code, out, ['we', 'd', 're', 'd2.byte_len()', 're2', 're3'],
                     ['ok', 'bye', 'ok', 0, 'eof', 'eof'])
        elif k == 'reset':
            # (the write that fails wrote nothing: Reset(0))
            code += ['val (l, port) = listen_any()', DIAL, ACCEPT,
                     'val we = void_of(TcpSocket.write(c, "unread data", 1000))', 'Time.sleep(20)',
                     'TcpSocket.close(sc)', 'Time.sleep(20)',
                     'val (d, re) = read_of(TcpSocket.read(c, 100, 2000))',
                     'var werr = "ok"', 'for i in range(50) {', '    if werr == "ok" {',
                     '        werr = void_of(TcpSocket.write(c, "more", 500))',
                     '    }', '}', 'TcpSocket.close(c)', 'TcpListener.close(l)']
            self.raw(code, out, ['we', 're', 'd.byte_len()', 'werr'], ['ok', 'Reset(0)', 0, 'Reset(0)'])
        elif k == 'badargs':
            mx = r.choice([-1, -100, -9223372036854775807])
            port = r.choice([-1, 65536, 70000, 9223372036854775807])
            code += ['val (l, lport) = listen_any()',
                     'val (c, e) = sock_of(Net.tcp_dial("127.0.0.1", lport, 2000))', ACCEPT,
                     f'val (d, re) = read_of(TcpSocket.read(c, {mx}, 100))',
                     'val (d0, re0) = read_of(TcpSocket.read(c, 0, 100))',
                     'val we0 = void_of(TcpSocket.write(c, "", 100))',
                     f'val (c2, de) = sock_of(Net.tcp_dial("127.0.0.1", {port}, 500))',
                     f'val (l2, le) = lis_of(Net.tcp_listen("127.0.0.1", {port}))',
                     'val (big, be) = read_of(TcpSocket.read(sc, 9223372036854775806, 10))',
                     'TcpSocket.close(c)', 'TcpSocket.close(sc)', 'TcpListener.close(l)']
            # (a max_bytes of 0 is Ok(""), which is not the end of the stream)
            self.raw(code, out, ['re', 'd.byte_len()', 're0', 'd0.byte_len()', 'we0', 'de', 'le', 'be'],
                     ['InvalidArgument(max_bytes)', 0, 'ok', 0, 'ok', 'InvalidArgument(port)',
                      'InvalidArgument(port)', 'TimedOut(10,0)'])
        elif k == 'badfd':
            code += ['val s = TcpSocket(-1, 0)', 'val (d, re) = read_of(TcpSocket.read(s, 10, 10))',
                     'val we = void_of(TcpSocket.write(s, "x", 10))', 'TcpSocket.close(s)']
            self.raw(code, out, ['re', 'we'], ['Closed', 'Closed'])
        else:
            h = r.choice(['127.0.0.1' + '\x00' + 'evil', '\x00'])
            code += ['val (l, port) = listen_any()',
                     f'val (c, e) = sock_of(Net.tcp_dial({lit(h)}, port, 500))',
                     f'val (l2, le) = lis_of(Net.tcp_listen({lit(h)}, 0))', 'TcpListener.close(l)']
            self.raw(code, out, ['e', 'le'], ['InvalidArgument(host)', 'InvalidArgument(host)'])
        return Probe(code, out)

    def p_udp(self):
        r = self.r
        code, out = [], []
        code += ['val (rx, rport) = udp_any()', 'val (tx, te) = udp_of(Net.udp_bind("127.0.0.1", 0))',
                 'val (lo, pe) = v4_of(IPv4Addr.parse("127.0.0.1"))']
        for _ in range(r.randint(1, 4)):
            k = r.random()
            pk = self.fresh('pk')
            if k < 0.6:
                # (macOS sends at most net.inet.udp.maxdgram = 9216 bytes
                # by default: larger datagrams are MessageTooLarge there)
                n = r.choice([0, 1, 100, 1472, 8192, MAX_DATAGRAM])
                seed = r.randint(1, 10**6)
                mx = max(1, r.choice([n, n + 1, 65536, 1000000, n - 1, 1]))
                d = blob(n, seed)
                got = d[:mx]
                trunc = len(d) > mx
                code += [f'val se{pk} = void_of(Net.udp_sendto_v4(tx, blob({n}, {seed}), lo, rport, 1000))',
                         f'val ({pk}, re{pk}) = pkt_of(UdpSocket.recvfrom(rx, {mx}, 2000))']
                # a datagram longer than the limit is a packet, truncated
                self.raw(code, out, [f'se{pk}', f're{pk}', f'{pk}.truncated',
                                     f'{pk}.data.byte_len()', f'digest({pk}.data)', f'{pk}.address'],
                         ['ok', 'ok', b2s(trunc), len(got), digest(got), '127.0.0.1'])
            elif k < 0.7:
                to = r.choice([0, 1, 20])
                code.append(f'val ({pk}, re{pk}) = pkt_of(UdpSocket.recvfrom(rx, 100, {to}))')
                self.raw(code, out, [f're{pk}'], [f'TimedOut({to},0)'])
            elif k < 0.8:
                code.append(f'val ({pk}, re{pk}) = pkt_of(UdpSocket.recvfrom(rx, {r.choice([0, -1, 2147483648])}, 10))')
                self.raw(code, out, [f're{pk}'], ['InvalidArgument(max_bytes)'])
            elif k < 0.88:
                code.append(f'val se{pk} = void_of(Net.udp_sendto_v4(tx, blob(65508, 1), lo, rport, 1000))')
                self.raw(code, out, [f'se{pk}'], ['MessageTooLarge(65508)'])
            elif k < 0.95:
                port = r.choice([-1, 65536, 70000])
                code.append(f'val se{pk} = void_of(Net.udp_sendto_v4(tx, "x", lo, {port}, 100))')
                code.append(f'val (ub{pk}, ue{pk}) = udp_of(Net.udp_bind("127.0.0.1", {port}))')
                self.raw(code, out, [f'se{pk}', f'ue{pk}'], ['InvalidArgument(port)', 'InvalidArgument(port)'])
            else:
                # an octet outside 0..255 (IPv4Addr.format of such a value
                # stops the program, so it is not generated)
                o = r.choice([256, -1, 1000])
                code.append(f'val se{pk} = void_of(Net.udp_sendto_v4(tx, "x", IPv4Addr(127, 0, 0, {o}), rport, 100))')
                self.raw(code, out, [f'se{pk}'], [f'BadAddress(127.0.0.{o})'])
        code += ['UdpSocket.close(tx)', 'UdpSocket.close(rx)']
        return Probe(code, out)

    def p_udp6(self):
        """UDP over the IPv6 loopback (where the machine generating the
        program has one)."""
        r = self.r
        code, out = [], []
        code += ['val (rx, re) = udp_of(Net.udp_bind("::1", 0))', 'val (tx, te) = udp_of(Net.udp_bind("::1", 0))',
                 'val (lo, pe) = v6_of(IPv6Addr.parse("::1"))']
        if not HAVE_V6:
            code += ['UdpSocket.close(tx)', 'UdpSocket.close(rx)']
            self.raw(code, out, ['pe', 'q(IPv6Addr.format(lo))'], ['ok', '::1'])
            return Probe(code, out)
        # the receiver's port: found by sending to candidate ports is not
        # possible, so bind the receiver on a searched port instead
        code[0] = 'val (rx, rport) = udp6_any()'
        for _ in range(r.randint(1, 3)):
            k = r.random()
            pk = self.fresh('pk')
            if k < 0.7:
                n = r.choice([0, 1, 100, 1452, 8192])
                seed = r.randint(1, 10**6)
                mx = max(1, r.choice([n, n + 1, 65536, n - 1, 1]))
                d = blob(n, seed)
                got = d[:mx]
                trunc = len(d) > mx
                code += [f'val se{pk} = void_of(Net.udp_sendto_v6(tx, blob({n}, {seed}), lo, rport, 1000))',
                         f'val ({pk}, re{pk}) = pkt_of(UdpSocket.recvfrom(rx, {mx}, 2000))']
                self.raw(code, out, [f'se{pk}', f're{pk}', f'{pk}.truncated',
                                     f'{pk}.data.byte_len()', f'digest({pk}.data)', f'{pk}.address'],
                         ['ok', 'ok', b2s(trunc), len(got), digest(got), '::1'])
            elif k < 0.85:
                port = r.choice([-1, 65536, 70000])
                code.append(f'val se{pk} = void_of(Net.udp_sendto_v6(tx, "x", lo, {port}, 100))')
                code.append(f'val (ub{pk}, ue{pk}) = udp_of(Net.udp_bind("::1", {port}))')
                self.raw(code, out, [f'se{pk}', f'ue{pk}'], ['InvalidArgument(port)', 'InvalidArgument(port)'])
            elif k < 0.93:
                # a zone that names no interface (a name nothing has, the
                # number 0, a name longer than any interface's)
                z = r.choice(['nosuchif7', 'x y', '0', 'z' * 20])
                code.append(f'val se{pk} = void_of(Net.udp_sendto_v6(tx, "x", IPv6Addr(lo.bytes, "{z}"), rport, 100))')
                self.raw(code, out, [f'se{pk}'], ['InvalidArgument(zone)'])
            else:
                # 16 raw bytes make an address; any other length does not
                n = r.choice([0, 4, 15, 17])
                code.append(f'val se{pk} = void_of(Net.udp_sendto_v6(tx, "x", IPv6Addr("a".repeat({n}), ""), rport, 100))')
                self.raw(code, out, [f'se{pk}'], [f'BadAddress(an IPv6 address of {n} bytes)'])
        code += ['UdpSocket.close(tx)', 'UdpSocket.close(rx)']
        return Probe(code, out)

    # ------------------------------------------------------------------ DNS
    def p_lookup(self):
        """Net.lookup_host on names that need no resolver: address
        literals (one address, the literal), the empty name and names
        holding a zero byte (InvalidArgument("name"))."""
        r = self.r
        code, out = [], []
        for _ in range(r.randint(1, 4)):
            k = r.random()
            a = self.fresh('la')
            if k < 0.35:
                s = '.'.join(str(r.choice([0, 1, 10, 127, 192, 255])) for _ in range(4))
                want = 'ok 1 v4=' + s
            elif k < 0.6:
                s = r.choice(['::1', '::', '2001:db8::7', '1:2:3:4:5:6:7:8', '::ffff:1.2.3.4',
                              '2001:0db8:0000:0000:0000:0000:0000:0007', 'FE80::ABCD'])
                want = 'ok 1 v6=' + socket.inet_ntop(socket.AF_INET6, socket.inet_pton(socket.AF_INET6, s))
            elif k < 0.7:
                s = ''
                want = 'Resolve()'
            else:
                s = r.choice(['127.0.0.1\x00evil', '\x00', '::1\x00', 'localhost\x00.example',
                              '10.0.0.1\x00', 'a\x00b'])
                want = 'InvalidArgument(name)'
            code.append(f'val {a} = lookup_text(Net.lookup_host({lit(s)}, 5000))')
            self.raw(code, out, [a], [want])
        return Probe(code, out)

    # ------------------------------------------------------------ addresses
    V4 = ['127.0.0.1', '0.0.0.0', '255.255.255.255', '256.1.1.1', '1.2.3', '1.2.3.4.5', '01.2.3.4',
          '1.2.3.04', ' 1.2.3.4', '1.2.3.4 ', '1..2.3', '', '1.2.3.4\x00', '\x00', '192.168.1.255',
          '1.2.3.-1', '0x1.2.3.4', '1.2.3.4/24', '999.999.999.999', '000.000.000.000', '10.0.0.1',
          '1.2.3.4\x00junk']
    V6 = ['::1', '::', 'fe80::1', '2001:db8::7', '2001:0db8:0000:0000:0000:0000:0000:0007',
          '::ffff:1.2.3.4', '1:2:3:4:5:6:7:8', '1:2:3:4:5:6:7:8:9', ':::', '1::2::3', 'fe80::1%eth0',
          'fe80::1%25eth0', 'fe80::1%', 'fe80::1%25', '::1%lo', 'gggg::1', '::1\x00', '', '1:2:3:4:5:6:7::',
          'FE80::ABCD', '::ffff:256.1.1.1', '[::1]', 'fe80::1%' + 'z' * 63, 'fe80::1%' + 'z' * 64,
          '0:0:0:0:0:0:0:1', '1:0:0:2:0:0:0:3', 'fe80::1%a%b', 'fe80::1%\x00x']

    @staticmethod
    def v4_model(s):
        if not s or len(s.encode()) >= 16 or '\x00' in s:
            return None
        try:
            return socket.inet_pton(socket.AF_INET, s)
        except OSError:
            return None

    @staticmethod
    def v6_model(s):
        b = s.encode()
        if not b or len(b) >= 46 + 64 or b'\x00' in b:
            return None
        pct = b.find(b'%')
        addr = b if pct < 0 else b[:pct]
        zone = None if pct < 0 else b[pct + 1:]
        if zone is not None and zone.startswith(b'25') and len(zone) >= 2:
            zone = zone[2:]
        if not addr or len(addr) >= 46 or (zone is not None and (len(zone) > 63 or len(zone) == 0)):
            return None
        try:
            raw = socket.inet_pton(socket.AF_INET6, addr.decode('latin-1'))
        except (OSError, UnicodeError, ValueError):
            return None
        return raw, zone or b''

    def p_addr(self):
        r = self.r
        code, out = [], []
        for _ in range(r.randint(2, 6)):
            if r.random() < 0.5:
                s = r.choice(self.V4)
                if r.random() < 0.2:
                    s = '.'.join(str(r.choice([0, 1, 9, 10, 99, 100, 199, 200, 249, 250, 255, 256]))
                                 for _ in range(4))
                v = self.v4_model(s)
                a, e = self.fresh('a'), self.fresh('e')
                code.append(f'val ({a}, {e}) = v4_of(IPv4Addr.parse({lit(s)}))')
                if v is None:
                    # the error carries the text as it was given
                    self.raw(code, out, [e], [f'BadAddress({qtext(s)})'])
                else:
                    self.raw(code, out, [e, f'{a}.a', f'{a}.b', f'{a}.c', f'{a}.d',
                                         f'IPv4Addr.format({a})'],
                             ['ok', v[0], v[1], v[2], v[3], socket.inet_ntop(socket.AF_INET, v)])
            else:
                s = r.choice(self.V6)
                v = self.v6_model(s)
                a, e = self.fresh('a'), self.fresh('e')
                code.append(f'val ({a}, {e}) = v6_of(IPv6Addr.parse({lit(s)}))')
                if v is None:
                    self.raw(code, out, [e], [f'BadAddress({qtext(s)})'])
                else:
                    raw, zone = v
                    txt = socket.inet_ntop(socket.AF_INET6, raw)
                    if zone:
                        txt += '%' + zone.decode('latin-1')
                    self.raw(code, out, [e, f'q({a}.bytes)', f'q({a}.zone)', f'q(IPv6Addr.format({a}))'],
                             ['ok', qtext(raw), qtext(zone), qtext(txt.encode('latin-1'))])
        return Probe(code, out)

    def probe_kinds(self):
        return [(5, self.p_echo), (1, self.p_bigwrite), (1, self.p_many), (4, self.p_edges),
                (3, self.p_udp), (4, self.p_addr), (1, self.p_udp6), (2, self.p_lookup)]


def generate(rng):
    g = NetGen(rng)
    g.program()
    return g
