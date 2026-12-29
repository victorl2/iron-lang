"""The websocket module (networking.md "WebSocket and secure WebSocket",
src/stdlib/websocket.iron) against a scripted Python peer that sends
malformed input.

The peer runs in the process that runs the programs (it starts when this
module is imported and publishes its ports in IRONFZ_WS_PORT and
IRONFZ_WS_CTL). A program either connects to it as a client (the URL path
carries the peer's script) or serves a connection it asks the peer to open
(`SERVE port script nonce` on the control port). The script fixes the
handshake (valid, a wrong or repeated accept key, a 200 status, a status
line that is not HTTP/1.1, a missing Upgrade or Connection, a malformed
header line, a body, an extension or unsolicited protocol, a head that ends
early or never ends, the response split byte by byte or sent together with
the first frames; on the server side a wrong version, a bad, missing or
repeated key, another method or HTTP version, a body, a subprotocol offer)
and the frames: text (valid and invalid UTF-8) and binary
messages of 0 bytes to 200 KB, fragmented with pings and pongs between the
fragments, close frames with valid and invalid codes and reasons, and every
framing error (RSV bits, reserved opcodes, fragmented or oversized control
frames, a continuation with nothing to continue, a new message inside a
fragmented one, the wrong mask bit, non-minimal lengths, a 64-bit length
with the top bit set, messages over max_message_bytes, a stream cut in the
middle of a frame, between two frames or between the fragments of a
message, a peer that stops sending there without closing). The bytes go
out in random chunks.

The model follows RFC 6455 and what websocket.iron documents, and predicts
the WebSocketError of every failure with its payload (#1882): each receive
returns the next message or control frame, a ping is answered with a pong,
a close is answered with a close; a framing error is Protocol(what, 1002)
with the first violation in the order the frame is read (and a close
1002), too large MessageTooLarge(limit, announced) (close 1009), invalid
UTF-8 InvalidUtf8 (close 1007), a cut stream Transport(0, "end of stream",
inside), a peer that stopped sending TimedOut(usable). After a failed
receive the connection is failed: later receives and sends give Failed
(the stream would be out of step); after the peer's close frame they give
ClosedByPeer(code, reason); all calls after close / abort give Closed (the
handle is stale: #607). Arguments, URLs and both sides of the opening
handshake are checked in the documented order. Of Connect only the
variant is compared.
The peer reports the frames the program sent it (pongs, closes and their
codes, data, pings, and whether every frame was masked as the role
requires), and the program prints that report.
"""
import base64
import copy
import hashlib
import json
import os
import random
import socket
import struct
import threading
import time
import zlib

from stdfz_common import StdGen, Probe, lit, b2s, qtext
from pf_net import HELPERS as NET_HELPERS  # noqa: F401  (digest / blob, sock_of / read_of / void_of)
from pf_iofs import blob, digest

GUID = b'258EAFA5-E914-47DA-95CA-C5AB0DC85B11'

# The client handshakes the peer answers wrongly, with the status and the
# first failing check WebSocketError.Handshake names.
CLIENT_HS_FAIL = {
    'status200': (200, 'status'), 'garbage': (0, 'status'), 'http10': (101, 'status'),
    'badhdr': (101, 'headers'), 'noupgrade': (101, 'upgrade'), 'noconn': (101, 'connection'),
    'badkey': (101, 'accept'), 'twoaccept': (101, 'accept'), 'ext': (101, 'extensions'),
    'proto': (101, 'protocol'), 'body': (101, 'body'), 'toolarge': (0, 'head too large'),
    'closed': (0, 'closed'),
}
# The upgrade requests the peer gets wrong, with what Handshake(0, ...) names.
SERVER_HS_FAIL = {
    'post': 'method', 'http10': 'http version', 'body': 'body', 'noupgrade': 'upgrade',
    'noconn': 'connection', 'version': 'version', 'badkey': 'key', 'nokey': 'key', 'twokeys': 'key',
}


def accept_key(key):
    return base64.b64encode(hashlib.sha1(key + GUID).digest())


def enc_script(obj):
    return base64.urlsafe_b64encode(zlib.compress(json.dumps(obj, separators=(',', ':')).encode(), 9)).decode().rstrip('=')


def dec_script(s):
    s += '=' * (-len(s) % 4)
    return json.loads(zlib.decompress(base64.urlsafe_b64decode(s)))


def payload_of(p):
    """A payload spec: ['b', n, seed] binary blob, ['t', text] utf-8 text,
    ['x', hex] raw bytes."""
    if p[0] == 'b':
        return blob(p[1], p[2])
    if p[0] == 't':
        return p[1].encode('utf-8')
    if p[0] == 's':
        return payload_of(p[1])[p[2]:p[3]]
    return bytes.fromhex(p[1])


def frame_bytes(f, mask_it, rng):
    """Serialize a frame spec {fin, rsv, op, p, mask?, len126?, len127?}."""
    data = payload_of(f['p'])
    fin = f.get('fin', 1)
    b0 = (0x80 if fin else 0) | (f.get('rsv', 0) << 4) | f['op']
    masked = f.get('mask', mask_it)
    n = len(data)
    if f.get('enc') == 126 or (126 <= n <= 0xffff and f.get('enc') != 127):
        hdr = bytes([b0, (0x80 if masked else 0) | 126]) + struct.pack('>H', n)
    elif f.get('enc') == 127 or n > 0xffff:
        ln = n | (1 << 63) if f.get('top') else n
        hdr = bytes([b0, (0x80 if masked else 0) | 127]) + struct.pack('>Q', ln)
    else:
        hdr = bytes([b0, (0x80 if masked else 0) | n])
    if masked:
        key = bytes(rng.randint(0, 255) for _ in range(4))
        data = bytes(b ^ key[i & 3] for i, b in enumerate(data)) if n < 300000 else data
        hdr += key
    if f.get('cut') is not None:
        return (hdr + data)[:f['cut']]
    return hdr + data


# ------------------------------------------------------------------- peer

class Peer:
    def __init__(self):
        self.reports = {}
        self.cv = threading.Condition()
        self.ws = socket.socket()
        self.ws.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.ws.bind(('127.0.0.1', 0))
        self.ws.listen(256)
        self.ctl = socket.socket()
        self.ctl.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.ctl.bind(('127.0.0.1', 0))
        self.ctl.listen(256)
        for target in (self.ws_loop, self.ctl_loop):
            threading.Thread(target=target, daemon=True).start()

    def report(self, nonce, text):
        with self.cv:
            self.reports[nonce] = text
            self.cv.notify_all()

    def ws_loop(self):
        while True:
            c, _ = self.ws.accept()
            threading.Thread(target=self.client_session, args=(c,), daemon=True).start()

    def ctl_loop(self):
        while True:
            c, _ = self.ctl.accept()
            threading.Thread(target=self.ctl_session, args=(c,), daemon=True).start()

    @staticmethod
    def read_line(c):
        buf = b''
        while not buf.endswith(b'\n'):
            ch = c.recv(1)
            if not ch:
                break
            buf += ch
        return buf.decode().strip()

    def ctl_session(self, c):
        c.settimeout(30)
        try:
            line = self.read_line(c)
            parts = line.split(' ')
            if parts[0] == 'REPORT':
                nonce = parts[1]
                deadline = time.time() + 20
                with self.cv:
                    while nonce not in self.reports and time.time() < deadline:
                        self.cv.wait(0.2)
                    text = self.reports.pop(nonce, 'NOREPORT')
                c.sendall((text + '\n').encode())
            elif parts[0] == 'SERVE':
                port, script, nonce = int(parts[1]), dec_script(parts[2]), parts[3]
                c.sendall(b'ok\n')
                threading.Thread(target=self.server_session, args=(port, script, nonce),
                                 daemon=True).start()
        except OSError:
            pass
        finally:
            c.close()

    def run_frames(self, c, script, mask_it, record, rng):
        """Send the frames (in random chunks) while a reader records what
        the program sends; returns when the program closed or went away."""
        out = b''.join(frame_bytes(f, mask_it, rng) for f in script['frames'])
        if script.get('prefix'):
            out = script['prefix_bytes'] + out
        cut = any(f.get('cut') is not None and not f.get('stall') for f in script['frames'])
        done = threading.Event()
        state = {'peer_closed': any(f['op'] == 8 for f in script['frames'])}
        wlock = threading.Lock()

        def reader():
            buf = b''
            try:
                while True:
                    while len(buf) < 2:
                        d = c.recv(65536)
                        if not d:
                            return
                        buf += d
                    b0, b1 = buf[0], buf[1]
                    n = b1 & 0x7f
                    pos = 2
                    if n == 126:
                        while len(buf) < 4:
                            d = c.recv(65536)
                            if not d:
                                return
                            buf += d
                        n = struct.unpack('>H', buf[2:4])[0]
                        pos = 4
                    elif n == 127:
                        while len(buf) < 10:
                            d = c.recv(65536)
                            if not d:
                                return
                            buf += d
                        n = struct.unpack('>Q', buf[2:10])[0]
                        pos = 10
                    masked = b1 & 0x80
                    if masked:
                        pos += 4
                    while len(buf) < pos + n:
                        d = c.recv(65536)
                        if not d:
                            return
                        buf += d
                    data = buf[pos:pos + n]
                    if masked:
                        key = buf[pos - 4:pos]
                        data = bytes(b ^ key[i & 3] for i, b in enumerate(data))
                    buf = buf[pos + n:]
                    op = b0 & 0x0f
                    tag = ''
                    if bool(masked) != (not mask_it):
                        tag = '!'
                    if not b0 & 0x80 or b0 & 0x70:
                        tag += '?'
                    if op == 8:
                        code = struct.unpack('>H', data[:2])[0] if len(data) >= 2 else 1005
                        record.append(f'C{code}{tag}')
                        with wlock:
                            if not state['peer_closed'] and not cut:
                                state['peer_closed'] = True
                                try:
                                    c.sendall(frame_bytes({'op': 8, 'p': ['x', data[:2].hex()]}, mask_it, rng))
                                except OSError:
                                    pass
                        return
                    if op == 10:
                        record.append(f'P{n}{tag}')
                    elif op == 9:
                        record.append(f'I{n}{tag}')
                    elif op == 1:
                        record.append(f'T{n}:{digest(data)}{tag}')
                    elif op == 2:
                        record.append(f'B{n}:{digest(data)}{tag}')
                    else:
                        record.append(f'O{op}{tag}')
            except OSError:
                pass
            finally:
                done.set()

        t = threading.Thread(target=reader, daemon=True)
        t.start()
        try:
            i = 0
            while i < len(out):
                k = rng.choice([1, 7, 100, 1500, 65536, len(out)])
                with wlock:
                    c.sendall(out[i:i + k])
                i += k
                if rng.random() < 0.05:
                    time.sleep(0.002)
            if cut:
                c.shutdown(socket.SHUT_WR)
        except OSError:
            pass
        done.wait(25)
        t.join(1)

    def client_session(self, c):
        """The program connected as a client: path /<script>/<nonce>."""
        rng = random.Random()
        record = []
        nonce = None
        c.settimeout(30)
        try:
            head = b''
            while b'\r\n\r\n' not in head:
                d = c.recv(4096)
                if not d:
                    return
                head += d
            line = head.split(b'\r\n')[0].decode()
            path = line.split(' ')[1]
            _, s, nonce = path.split('/')
            script = dec_script(s)
            key = b''
            for h in head.split(b'\r\n')[1:]:
                if h.lower().startswith(b'sec-websocket-key:'):
                    key = h.split(b':', 1)[1].strip()
            hs = script.get('hs', 'ok')
            acc = accept_key(key)
            if hs == 'badkey':
                acc = accept_key(key + b'x')
            status = {'status200': 'HTTP/1.1 200 OK', 'garbage': 'HELLO',
                      'http10': 'HTTP/1.0 101 Switching Protocols'}.get(hs, 'HTTP/1.1 101 Switching Protocols')
            lines = [status]
            if hs == 'badhdr':
                lines.append('no colon here')
            if hs != 'noupgrade':
                lines.append('Upgrade: websocket')
            if hs != 'noconn':
                lines.append('Connection: Upgrade')
            lines.append('Sec-WebSocket-Accept: ' + acc.decode())
            if hs == 'twoaccept':
                lines.append('Sec-WebSocket-Accept: ' + acc.decode())
            if hs == 'ext':
                lines.append('Sec-WebSocket-Extensions: permessage-deflate')
            if hs in ('proto', 'protook'):
                lines.append('Sec-WebSocket-Protocol: chat')
            if hs == 'body':
                lines.append('Content-Length: 0')
            if hs == 'toolarge':
                lines += ['X-Pad: ' + 'p' * 990] * 17
            resp = ('\r\n'.join(lines) + '\r\n\r\n').encode()
            if hs in ('closed', 'toolarge'):
                resp = resp[:-2]               # the head never ends
            if hs == 'closed':
                c.sendall(resp)
                return
            if hs == 'slow':
                for b in resp:
                    c.sendall(bytes([b]))
            elif hs == 'glued':
                script['prefix'] = True
                script['prefix_bytes'] = resp
            else:
                c.sendall(resp)
            if hs in CLIENT_HS_FAIL:
                try:
                    c.recv(1)
                except OSError:
                    pass
                return
            self.run_frames(c, script, False, record, rng)
        except (OSError, ValueError):
            pass
        finally:
            try:
                c.close()
            except OSError:
                pass
            if nonce:
                self.report(nonce, ' '.join(record) or '-')

    def server_session(self, port, script, nonce):
        """The program serves on port: connect, upgrade, run the frames."""
        rng = random.Random()
        record = []
        c = None
        try:
            c = socket.create_connection(('127.0.0.1', port), timeout=30)
            key = base64.b64encode(os.urandom(16))
            hs = script.get('hs', 'ok')
            hdrs = [{'post': 'POST /x HTTP/1.1', 'http10': 'GET /x HTTP/1.0'}.get(hs, 'GET /x HTTP/1.1'),
                    'Host: 127.0.0.1']
            if hs != 'noupgrade':
                hdrs.append('Upgrade: websocket')
            if hs != 'noconn':
                hdrs.append('Connection: Upgrade')
            if hs == 'badkey':
                hdrs.append('Sec-WebSocket-Key: c2hvcnQ=')
            elif hs != 'nokey':
                hdrs.append('Sec-WebSocket-Key: ' + key.decode())
            if hs == 'twokeys':
                hdrs.append('Sec-WebSocket-Key: ' + key.decode())
            hdrs.append('Sec-WebSocket-Version: ' + ('12' if hs == 'version' else '13'))
            if script.get('offer'):
                hdrs.append('Sec-WebSocket-Protocol: ' + script['offer'])
            if hs == 'body':
                hdrs.append('Content-Length: 3')
            c.sendall(('\r\n'.join(hdrs) + '\r\n\r\n').encode() + (b'abc' if hs == 'body' else b''))
            head = b''
            while b'\r\n\r\n' not in head:
                d = c.recv(1)
                if not d:
                    break
                head += d
            ok = head.startswith(b'HTTP/1.1 101') and accept_key(key) in head
            record.append('H101' if ok else 'H-')
            if ok:
                self.run_frames(c, script, True, record, rng)
        except OSError:
            record.append('E')
        finally:
            if c:
                try:
                    c.close()
                except OSError:
                    pass
            self.report(nonce, ' '.join(record))


PEER = None
if os.environ.get('IRONFZ_WS_NOPEER') != '1':
    PEER = Peer()
    os.environ['IRONFZ_WS_PORT'] = str(PEER.ws.getsockname()[1])
    os.environ['IRONFZ_WS_CTL'] = str(PEER.ctl.getsockname()[1])


# ------------------------------------------------------------------ model

def utf8_ok(b):
    try:
        b.decode('utf-8')
        return True
    except UnicodeDecodeError:
        return False


VALID_CLOSE = set(range(3000, 5000)) | {1000, 1001, 1002, 1003, 1007, 1008, 1009, 1010, 1011,
                                         1012, 1013, 1014}

KINDS = {1: 'Text', 2: 'Binary', 9: 'Ping', 10: 'Pong'}


def message_text(kind, code, data):
    """What show() prints for a message."""
    return f'{kind} {code} {len(data)} {digest(data)}'


def bad_url_at(url):
    """The byte where url (bytes) stops being a ws:// or wss:// URL, None
    when it is one (parse_ws_url of iron_websocket.c)."""
    n = len(url)
    if n == 0:
        return 0
    if n > 8192:
        return 8192
    if 0 in url:
        return url.index(0)
    low = url.lower()
    if low.startswith(b'ws://'):
        pos = 5
    elif low.startswith(b'wss://'):
        pos = 6
    else:
        best = 0
        for scheme in (b'ws://', b'wss://'):
            k = 0
            while k < n and k < len(scheme) and low[k] == scheme[k]:
                k += 1
            best = max(best, k)
        return best
    end = pos
    while end < n and url[end] not in b'/?#':
        end += 1
    if end == pos:
        return pos
    if end < n and url[end] == 35:
        return end
    host_start, host_end, port_start = pos, end, None
    if url[pos] == 91:                      # [
        host_start = host_end = pos + 1
        while host_end < end and url[host_end] != 93:
            host_end += 1
        if host_end == end or host_end == host_start:
            return host_end
        if host_end + 1 < end:
            if url[host_end + 1] != 58:
                return host_end + 1
            port_start = host_end + 2
    else:
        colon = False
        for i in range(pos, end):
            if url[i] == 64 or url[i] <= 32:
                return i
            if url[i] == 58:
                if colon:
                    return i
                colon, host_end, port_start = True, i, i + 1
    if host_end == host_start:
        return host_start
    if host_end - host_start > 1024:
        return host_start + 1024
    if port_start is not None:
        if port_start >= end:
            return port_start
        port = 0
        for i in range(port_start, end):
            if not 48 <= url[i] <= 57:
                return i
            port = port * 10 + url[i] - 48
            if port > 65535:
                return i
        if port == 0:
            return port_start
    frag = url.find(b'#', end)
    return frag if frag >= 0 else None


def token_ok(t):
    return len(t) > 0 and all(c.isalnum() and c.isascii() or c in "!#$%&'*+-.^_`|~" for c in t)


class WsModel:
    """Iron's side of one connection (is_client: the program is the
    client, so frames it receives must not be masked). Results are the
    texts the programs print: `ok`, a message (message_text) or the
    WebSocketError as ws_err() writes it."""

    def __init__(self, is_client, max_message):
        self.is_client = is_client
        self.max = max_message
        self.frames = []
        self.pos = 0
        self.frag_op = 0
        self.frag = b''
        self.failed = False
        self.close_sent = False
        self.peer_close = None  # (code, reason) of the peer's close frame
        self.alive = True       # the handle (close / abort end it)
        self.sent = []          # what the peer records

    def fail(self, err, code=None):
        if code is not None and not self.close_sent:
            self.close_sent = True
            self.sent.append(f'C{code}')
        self.failed = True
        return err

    def protocol(self, what):
        return self.fail(f'Protocol({what},1002)', 1002)

    def closed_by_peer(self):
        code, reason = self.peer_close
        return f'ClosedByPeer({code},{qtext(reason)})'

    def no_more(self, f, used):
        """The stream gives no further byte where one is read: it ended
        (a frame with `cut`), or the peer stopped sending (`stall`) and
        the deadline passes. used: bytes of the frame were read."""
        inside = used or self.frag_op != 0
        if f is None or f.get('stall'):
            if not inside:
                return 'TimedOut(true)'             # and the socket is as it was
            return self.fail('TimedOut(false)')
        return self.fail(f'Transport(0,end of stream,{b2s(inside)})')

    def receive(self, timeout=10000):
        if not self.alive:
            return 'Closed'
        if timeout < 0:
            return 'InvalidArgument(timeout)'
        if self.failed:
            return 'Failed'
        if self.peer_close:
            return self.closed_by_peer()
        while True:
            if self.pos >= len(self.frames):
                # after the last frame the stream ends if the script cut
                # it, and nothing more comes otherwise
                ended = [f for f in self.frames if f.get('cut') is not None and not f.get('stall')]
                return self.no_more(ended[0] if ended else None, False)
            f = self.frames[self.pos]
            data = payload_of(f['p'])
            fin, op, n = f.get('fin', 1), f['op'], len(data)
            masked = f.get('mask', not self.is_client)
            control = op & 8
            # the length form frame_bytes writes, and the bytes that arrive
            form = 126 if f.get('enc') == 126 or (126 <= n <= 0xffff and f.get('enc') != 127) else \
                127 if f.get('enc') == 127 or n > 0xffff else 7
            total = 2 + {7: 0, 126: 2, 127: 8}[form] + (4 if masked else 0) + n
            avail = total if f.get('cut') is None else min(f['cut'], total)
            if avail == 0 and f.get('stall') and self.frag_op == 0:
                return self.no_more(f, False)       # the frame stays where it is
            self.pos += 1
            if avail < 2:
                return self.no_more(f, avail > 0)
            # the checks, in the order ws_receive_frames makes them
            if f.get('rsv', 0):
                return self.protocol('reserved bits')
            if masked != (not self.is_client):
                return self.protocol('masking')
            if op not in (0, 1, 2, 8, 9, 10):
                return self.protocol('opcode')
            if control and not fin:
                return self.protocol('control frame fragmented')
            if control and form != 7:
                return self.protocol('control frame too long')
            if op == 0 and self.frag_op == 0:
                return self.protocol('unexpected continuation')
            if op in (1, 2) and self.frag_op != 0:
                return self.protocol('message inside message')
            if form == 126:
                if avail < 4:
                    return self.no_more(f, True)
                if n < 126:
                    return self.protocol('length encoding')
            elif form == 127:
                if avail < 10:
                    return self.no_more(f, True)
                if f.get('top') or n <= 0xffff:
                    return self.protocol('length encoding')
            if not control and (n > self.max or n > self.max - len(self.frag)):
                return self.fail(f'MessageTooLarge({self.max},{n + len(self.frag)})', 1009)
            if avail < total:
                return self.no_more(f, True)
            if control:
                if op == 8:
                    if n == 1:
                        return self.protocol('close payload')
                    code, reason = 1005, data
                    if n >= 2:
                        code = struct.unpack('>H', data[:2])[0]
                        reason = data[2:]
                        if code not in VALID_CLOSE:
                            return self.protocol('close code')
                    if not utf8_ok(reason):
                        return self.fail('InvalidUtf8', 1007)
                    self.peer_close = (code, reason)
                    if not self.close_sent:
                        self.close_sent = True
                        self.sent.append(f'C{code}')
                    return message_text('Close', code, reason)
                if op == 9 and not self.close_sent:
                    self.sent.append(f'P{n}')
                return message_text(KINDS[op], 0, data)
            if op in (1, 2) and fin:
                if op == 1 and not utf8_ok(data):
                    return self.fail('InvalidUtf8', 1007)
                return message_text(KINDS[op], 0, data)
            if op in (1, 2):
                self.frag_op = op
            self.frag += data
            if not fin:
                continue
            msg, kind = self.frag, self.frag_op
            self.frag, self.frag_op = b'', 0
            if kind == 1 and not utf8_ok(msg):
                return self.fail('InvalidUtf8', 1007)
            return message_text(KINDS[kind], 0, msg)

    def send(self, kind, data, timeout=5000):
        """WebSocket.send_text (kind 1), send_bytes (2), ping (9)."""
        if not self.alive:
            return 'Closed'
        if timeout < 0:
            return 'InvalidArgument(timeout)'
        if kind == 9 and len(data) > 125:
            return 'InvalidArgument(data)'
        if kind == 1 and not utf8_ok(data):
            return 'InvalidUtf8'
        if kind != 9 and len(data) > self.max:
            return f'MessageTooLarge({self.max},{len(data)})'
        if self.failed:
            return 'Failed'
        if self.peer_close:
            return self.closed_by_peer()
        if self.close_sent:
            return 'Closed'
        self.sent.append({1: 'T', 2: 'B', 9: 'I'}[kind] + (f'{len(data)}:{digest(data)}' if kind != 9
                                                            else str(len(data))))
        return 'ok'

    def close(self, code=1000, reason=b'bye', timeout=5000):
        if not self.alive:
            return 'Closed'
        self.alive = False      # whatever the result says
        # an argument that cannot be used: no close frame goes out
        if timeout < 0:
            return 'InvalidArgument(timeout)'
        if code not in VALID_CLOSE:
            return 'InvalidArgument(code)'
        if len(reason) > 123:
            return 'InvalidArgument(reason)'
        if not utf8_ok(reason):
            return 'InvalidUtf8'
        # a failed receive still allows the close frame
        if not self.close_sent:
            self.close_sent = True
            self.sent.append(f'C{code}')
        if self.peer_close or timeout == 0:
            return 'ok'
        if self.failed:
            return 'Failed'     # the wait for the peer's close cannot read
        # the peer answers the close: nothing else is on its way
        assert all(f.get('stall') and f.get('cut') == 0 for f in self.frames[self.pos:])
        return 'ok'

    def is_open(self):
        return self.alive and not self.failed and not self.peer_close


# --------------------------------------------------------------- generator

HELPERS = r"""func ws_report(nonce: String) -> String {
    val (c, e) = sock_of(Net.tcp_dial("127.0.0.1", OS.env_or("IRONFZ_WS_CTL", "1").to_int_or(0), 5000))
    if e != "ok" {
        return "noctl " + e
    }
    val w = void_of(TcpSocket.write(c, "REPORT " + nonce + "\n", 5000))
    var line = ""
    var going = true
    while going {
        val (d, re) = read_of(TcpSocket.read(c, 4096, 30000))
        if re != "ok" {
            going = false
        } else {
            line += d
            if line.ends_with("\n") {
                going = false
            }
        }
    }
    TcpSocket.close(c)
    return line.trim()
}

func ws_serve(port: Int, script: String, nonce: String) -> Int {
    val (c, e) = sock_of(Net.tcp_dial("127.0.0.1", OS.env_or("IRONFZ_WS_CTL", "1").to_int_or(0), 5000))
    if e != "ok" {
        return 1
    }
    val w = void_of(TcpSocket.write(c, "SERVE {port} " + script + " " + nonce + "\n", 5000))
    val (d, re) = read_of(TcpSocket.read(c, 16, 5000))
    TcpSocket.close(c)
    -- 0 when the control server answered
    if re == "ok" {
        return 0
    }
    return 1
}

-- The error with everything it carries. (Of Connect and Tls the variant
-- alone: the system's words for a refused connection are not the test's.)
func ws_err(e: WebSocketError) -> String {
    match e {
        WebSocketError.InvalidArgument(name) -> { return "InvalidArgument({name})" }
        WebSocketError.BadUrl(url, at) -> { return "BadUrl({digest(url)},{at})" }
        WebSocketError.Connect(cause) -> { return "Connect" }
        WebSocketError.Tls(cause) -> { return "Tls" }
        WebSocketError.Handshake(status, what) -> { return "Handshake({status},{what})" }
        WebSocketError.Protocol(what, code) -> { return "Protocol({what},{code})" }
        WebSocketError.MessageTooLarge(limit, announced) -> { return "MessageTooLarge({limit},{announced})" }
        WebSocketError.InvalidUtf8 -> { return "InvalidUtf8" }
        WebSocketError.ClosedByPeer(code, reason) -> { return "ClosedByPeer({code},{q(reason)})" }
        WebSocketError.Closed -> { return "Closed" }
        WebSocketError.Transport(number, text, inside) -> { return "Transport({number},{q(text)},{inside})" }
        WebSocketError.TimedOut(usable) -> { return "TimedOut({usable})" }
        WebSocketError.Cancelled(usable) -> { return "Cancelled({usable})" }
        WebSocketError.Failed -> { return "Failed" }
        WebSocketError.OutOfMemory -> { return "OutOfMemory" }
    }
    return "?"
}

func show(r: Result[WebSocketMessage, WebSocketError]) -> String {
    match r {
        Result.Ok(m) -> {
            match m {
                WebSocketMessage.Text(data) -> { return "Text 0 {data.byte_len()} {digest(data)}" }
                WebSocketMessage.Binary(data) -> { return "Binary 0 {data.byte_len()} {digest(data)}" }
                WebSocketMessage.Ping(data) -> { return "Ping 0 {data.byte_len()} {digest(data)}" }
                WebSocketMessage.Pong(data) -> { return "Pong 0 {data.byte_len()} {digest(data)}" }
                WebSocketMessage.Close(code, reason) -> { return "Close {code} {reason.byte_len()} {digest(reason)}" }
            }
        }
        Result.Err(e) -> { return ws_err(e) }
    }
    return "?"
}

func done(r: Result[Void, WebSocketError]) -> String {
    match r {
        Result.Ok(_) -> { return "ok" }
        Result.Err(e) -> { return ws_err(e) }
    }
    return "?"
}

func opened(r: Result[WebSocket, WebSocketError]) -> String {
    match r {
        Result.Ok(s) -> { return "ok" }
        Result.Err(e) -> { return ws_err(e) }
    }
    return "?"
}

-- The socket of a connect or an upgrade, a handle that names none when
-- it failed.
func socket_of(r: Result[WebSocket, WebSocketError]) -> WebSocket {
    match r {
        Result.Ok(s) -> { return s }
        Result.Err(e) -> { return WebSocket(0) }
    }
    return WebSocket(0)
}"""

TEXTS = ['', 'hello', 'café', '日本語', '\U0001F600', 'a' * 125, 'x' * 126]
BAD_UTF8 = ['ff', 'c0af', 'eda080', 'f4908080', 'e282', 'c3', '80', 'f8888080', 'efbfbd' + 'c328']

# A deadline that is expected to pass, in milliseconds: everything the peer
# sends before it stops has long arrived.
WAIT = 1000


class WsGen(StdGen):
    NPROBES = (2, 5)

    def __init__(self, rng):
        super().__init__(rng)
        for m in ('websocket', 'net', 'os', 'time', 'http'):
            self.need_import(m)
        self.need('net', NET_HELPERS)
        self.need('ws', HELPERS)

    def rpayload(self, op, maxm):
        r = self.r
        if op == 1:
            if r.random() < 0.12:
                return ['x', r.choice(BAD_UTF8)]
            if r.random() < 0.2:
                n = r.choice([126, 1000, 65536, 70000])
                return ['t', ('é' * (n // 2 + 1))[:n // 2] + 'z']
            return ['t', r.choice(TEXTS)]
        n = r.choice([0, 1, 125, 126, 1000, 65535, 65536, 70000, 200000, maxm, maxm + 1])
        return ['b', min(n, 250000), r.randint(1, 10**6)]

    def rframes(self, maxm):
        """A frame script, a fragment at a time, with occasional errors."""
        r = self.r
        frames = []
        for _ in range(r.randint(0, 6)):
            k = r.random()
            if k < 0.45:
                op = r.choice([1, 2])
                p = self.rpayload(op, maxm)
                if r.random() < 0.3:
                    # fragmented, controls in between
                    data = payload_of(p)
                    pieces = r.randint(2, 4)
                    cuts = sorted(r.randint(0, len(data)) for _ in range(pieces - 1))
                    bounds = list(zip([0] + cuts, cuts + [len(data)]))
                    for i, (a, b) in enumerate(bounds):
                        frames.append({'fin': int(i == len(bounds) - 1), 'op': op if i == 0 else 0,
                                       'p': ['s', p, a, b]})
                        if i < len(bounds) - 1 and r.random() < 0.3:
                            frames.append({'op': r.choice([9, 10]), 'p': ['t', 'ctl']})
                else:
                    frames.append({'op': op, 'p': p})
            elif k < 0.6:
                frames.append({'op': r.choice([9, 10]), 'p': r.choice([['t', ''], ['t', 'ping'], ['b', 125, 3]])})
            elif k < 0.75:
                bad = r.choice(['rsv', 'opcode', 'ctl_frag', 'ctl_big', 'cont', 'newmsg', 'mask',
                                'enc126', 'enc127', 'top', 'cut', 'big', 'cut', 'stall', 'bigfrag'])
                if bad == 'rsv':
                    frames.append({'op': 1, 'rsv': r.choice([1, 2, 4, 7]), 'p': ['t', 'x']})
                elif bad == 'opcode':
                    frames.append({'op': r.choice([3, 4, 5, 6, 7, 11, 12, 13, 14, 15]), 'p': ['t', '']})
                elif bad == 'ctl_frag':
                    frames.append({'op': 9, 'fin': 0, 'p': ['t', 'x']})
                elif bad == 'ctl_big':
                    frames.append({'op': r.choice([8, 9, 10]), 'p': ['b', 126, 1]})
                elif bad == 'cont':
                    frames.append({'op': 0, 'p': ['t', 'orphan']})
                elif bad == 'newmsg':
                    frames.append({'op': 1, 'fin': 0, 'p': ['t', 'a']})
                    frames.append({'op': 2, 'p': ['t', 'b']})
                elif bad == 'mask':
                    frames.append({'op': 2, 'mask': None, 'p': ['t', 'm']})   # filled in later
                elif bad == 'enc126':
                    frames.append({'op': 2, 'enc': 126, 'p': ['b', r.choice([0, 5, 125]), 2]})
                elif bad == 'enc127':
                    frames.append({'op': 2, 'enc': 127, 'p': ['b', r.choice([0, 126, 65535]), 2]})
                elif bad == 'top':
                    frames.append({'op': 2, 'enc': 127, 'top': 1, 'p': ['b', 70000, 2]})
                elif bad in ('cut', 'stall'):
                    # the stream ends (cut) or goes silent (stall): before
                    # a frame, inside one, or between two fragments
                    f = {'op': 2, 'p': ['b', r.choice([10, 1000]), 4]}
                    if r.random() < 0.3:
                        frames.append({'op': 2, 'fin': 0, 'p': ['t', 'first']})
                        f['op'] = 0
                    f['cut'] = r.choice([0, 1, 2, 3, 5])
                    if bad == 'stall':
                        f['stall'] = 1
                    frames.append(f)
                    break
                elif bad == 'bigfrag':
                    # over the limit only with what the message holds already
                    frames.append({'op': 2, 'fin': 0, 'p': ['b', r.choice([1, 100]), 6]})
                    frames.append({'op': 0, 'p': ['b', maxm, 7]})
                else:
                    frames.append({'op': 2, 'p': ['b', maxm + r.choice([1, 100]), 5]})
            elif k < 0.85:
                code = r.choice([1000, 1001, 1003, 1005, 1006, 999, 1004, 1015, 2999, 3000, 4999, 5000, 1012])
                reason = r.choice(['', 'bye', 'été', None])
                if reason is None:
                    pl = ['x', struct.pack('>H', code).hex() + r.choice(BAD_UTF8)]
                elif r.random() < 0.1:
                    pl = r.choice([['x', ''], ['x', '03']])
                else:
                    pl = ['x', struct.pack('>H', code).hex() + reason.encode().hex()]
                frames.append({'op': 8, 'p': pl})
                break
        return frames

    def build(self, is_client):
        r = self.r
        maxm = r.choice([125, 1000, 65536, 1 << 20])
        frames = self.rframes(maxm)
        for f in frames:
            if 'mask' in f and f['mask'] is None:
                f['mask'] = is_client          # the wrong bit for the role
        while is_client and len(enc_script({'hs': 'glued', 'frames': frames})) > 7000:
            frames.pop()                       # the script travels in the URL
        return maxm, frames

    def send_probe(self, code, out, sock, m):
        r = self.r
        k = r.choice([1, 2, 9, 1, 9])
        t = -1 if r.random() < 0.05 else 5000
        if k == 1:
            s = r.choice(TEXTS + [None])
            data = bytes.fromhex(r.choice(BAD_UTF8)) if s is None else s.encode()
            expr = f'WebSocket.send_text({sock}, {lit(data)}, {t})'
        elif k == 2:
            n = r.choice([0, 10, 1000, m.max, m.max + 1])
            seed = r.randint(1, 1000)
            data = blob(n, seed)
            expr = f'WebSocket.send_bytes({sock}, blob({n}, {seed}), {t})'
        else:
            data = b'p' * r.choice([0, 4, 125, 126])
            expr = f'WebSocket.ping({sock}, {lit(data)}, {t})'
        self.raw(code, out, [f'done({expr})'], [m.send(k, data, t)])

    def receive_probe(self, code, out, sock, m):
        # a short deadline where the model says the deadline is the answer
        timeout = WAIT if copy.deepcopy(m).receive().startswith('TimedOut') else 10000
        v = self.fresh('m')
        code.append(f'val {v} = WebSocket.receive({sock}, {timeout})')
        self.raw(code, out, [f'show({v})'], [m.receive(timeout)])

    def drive(self, code, out, sock, m, nrecv):
        """Receives and sends between them; then the calls after the last
        frame, the failure or the peer's close; then close or abort and
        the calls on the stale handle."""
        r = self.r
        received = 0
        while received < nrecv:
            if r.random() < 0.2:
                self.send_probe(code, out, sock, m)
                continue
            if r.random() < 0.04:
                self.raw(code, out, [f'show(WebSocket.receive({sock}, -1))'], [m.receive(-1)])
            self.receive_probe(code, out, sock, m)
            received += 1
        # Failed after a failure, ClosedByPeer after the peer's close, and
        # a deadline that leaves the socket usable when nothing comes
        for _ in range(r.randint(0, 2)):
            if r.random() < 0.5:
                self.receive_probe(code, out, sock, m)
            else:
                self.send_probe(code, out, sock, m)
        self.raw(code, out, [f'WebSocket.is_open({sock})'], [b2s(m.is_open())])
        # (abort is abrupt: after a failure the peer may still be sending,
        # and the reset can destroy the close frame it has not read; so is
        # a close that cannot use its arguments, or that does not wait)
        if m.failed or r.random() < 0.7:
            ccode, reason, timeout = 1000, b'bye', 5000
            if not m.failed and r.random() < 0.3:
                ccode, reason, timeout = r.choice([
                    (1005, b'bye', 5000), (999, b'', 5000), (70000, b'bye', 5000), (-1, b'bye', 5000),
                    (1000, b'r' * 124, 5000), (1000, b'bad \xff', 5000), (1000, b'bye', -1),
                    (-1, b'r' * 124, -1), (1006, b'\xff', 5000),
                    (1000, b'bye', 0), (3000, b'', 5000), (4999, 'é'.encode() * 61 + b'r', 5000)])
            self.raw(code, out, [f'done(WebSocket.close({sock}, {ccode}, {lit(reason)}, {timeout}))'],
                     [m.close(ccode, reason, timeout)])
        else:
            code.append(f'WebSocket.abort({sock})')
            m.alive = False
        # the handle is stale now
        self.raw(code, out, [f'WebSocket.is_open({sock})', f'done(WebSocket.send_text({sock}, "late", 100))',
                             f'show(WebSocket.receive({sock}, 100))',
                             f'done(WebSocket.close({sock}, 1000, "", 100))'],
                 ['false', m.send(1, b'late', 100), m.receive(100), m.close(1000, b'', 100)])
        code.append(f'WebSocket.abort({sock})')

    def count_receives(self, is_client, maxm, frames):
        """How many receives the frames answer (the last receive may be
        the error, or the deadline where the peer goes silent), on a
        scratch model."""
        m = WsModel(is_client, maxm)
        m.frames = frames
        n = 0
        while m.pos < len(frames) and not m.failed:
            n += 1
            if m.receive().startswith('TimedOut'):
                break
        return n

    def p_client(self):
        r = self.r
        code, out = [], []
        hs = r.choice(['ok'] * 14 + ['slow', 'glued', 'protook'] + sorted(CLIENT_HS_FAIL))
        maxm, frames = self.build(True)
        if hs in CLIENT_HS_FAIL:
            frames = []
        script = enc_script({'hs': hs, 'frames': frames})
        nonce, res, sock = self.fresh('nonce'), self.fresh('ws'), self.fresh('sk')
        url = f'"ws://127.0.0.1:" + OS.env_or("IRONFZ_WS_PORT", "1") + "/{script}/" + {nonce}'
        if hs == 'protook' or r.random() < 0.15:
            offer = r.choice([['chat'], ['v1', 'chat'], ['chat', 'v1']]) if hs == 'protook' else \
                r.choice([['v1'], ['Chat', 'chat2']])
            connect = (f'WebSocket.connect_with_protocols({url}, "", [' + ', '.join(f'"{p}"' for p in offer) +
                       f'], {maxm}, 10000)')
        else:
            connect = f'WebSocket.connect({url}, "", {maxm}, 10000)'
        code += [f'val {nonce} = "{{Time.now_ns()}}"',
                 f'val {res} = {connect}',
                 f'val {sock} = socket_of({res})']
        ok = hs not in CLIENT_HS_FAIL
        self.raw(code, out, [f'opened({res})', f'WebSocket.is_open({sock})'],
                 ['ok' if ok else 'Handshake(%d,%s)' % CLIENT_HS_FAIL[hs], b2s(ok)])
        self.line(code, out, [f'WebSocket.protocol({sock})'], ['chat' if hs == 'protook' else ''])
        m = WsModel(True, maxm)
        m.frames = frames
        if ok:
            n = self.count_receives(True, maxm, frames)
            self.drive(code, out, sock, m, n)
        self.line(code, out, [f'ws_report({nonce})'], [' '.join(m.sent) or '-'])
        return Probe(code, out)

    def p_server(self):
        r = self.r
        code, out = [], []
        hs = r.choice(['ok'] * 22 + sorted(SERVER_HS_FAIL))
        maxm, frames = self.build(False)
        # the subprotocols the peer offers and the one the program selects
        offer, select = None, None
        if r.random() < 0.25:
            offer = r.choice([None, 'chat', 'chat, v2', 'v1,v2 ,chat', 'chat,', 'a b, v2'])
            select = r.choice([None, '', 'v2', 'chat', 'v2', 'zz', 'b d', 'V2'])
        umax, utimeout = maxm, 10000
        if r.random() < 0.06:
            umax, utimeout = r.choice([(0, 10000), (-5, -1), (4294967296, 10000), (maxm, -1)])
        # the first thing wrong, in the order the upgrade looks
        if umax <= 0 or umax > 4294967295:
            expect = 'InvalidArgument(max_message_bytes)'
        elif utimeout < 0:
            expect = 'InvalidArgument(timeout)'
        elif select and not token_ok(select):
            expect = 'InvalidArgument(protocol)'
        elif hs != 'ok':
            expect = f'Handshake(0,{SERVER_HS_FAIL[hs]})'
        else:
            offered = [t.strip(' \t') for t in offer.split(',')] if offer is not None else []
            if not all(token_ok(t) for t in offered) or (select and select not in offered):
                expect = 'Handshake(0,protocol)'
            else:
                expect = 'ok'
        ok = expect == 'ok'
        if not ok:
            frames = []
        script = {'hs': hs, 'frames': frames}
        if offer is not None:
            script['offer'] = offer
        script = enc_script(script)
        nonce, ls, conn, req, up, sock = (self.fresh('nonce'), self.fresh('ls'), self.fresh('cn'),
                                          self.fresh('rq'), self.fresh('up'), self.fresh('sk'))
        if select is None:
            upgrade = f'HttpConnection.upgrade_websocket({conn}, {req}, {umax}, {utimeout})'
        else:
            upgrade = (f'HttpConnection.upgrade_websocket_protocol({conn}, {req}, "{select}", '
                       f'{umax}, {utimeout})')
        code += [f'val {nonce} = "{{Time.now_ns()}}"',
                 f'val {ls} = Http.listen("127.0.0.1", 0).expect("listen")',
                 f'val {ls}s = ws_serve(HttpServer.port({ls}).expect("port"), "{script}", {nonce})',
                 f'val {conn} = HttpServer.accept({ls}, 10000).expect("accept")',
                 f'val {req} = HttpConnection.read_request({conn}, 16384, 1024, 10000).expect("request")',
                 f'val {up} = {upgrade}',
                 f'val {sock} = socket_of({up})']
        # a listen, an accept or a request that fails stops the program
        self.raw(code, out, [f'{ls}s', f'opened({up})', f'WebSocket.is_open({sock})'],
                 [0, expect, b2s(ok)])
        self.line(code, out, [f'WebSocket.protocol({sock})'], [select if ok and select else ''])
        m = WsModel(False, maxm)
        m.frames = frames
        if ok:
            n = self.count_receives(False, maxm, frames)
            self.drive(code, out, sock, m, n)
        else:
            code.append(f'HttpConnection.close({conn})')
        code.append(f'HttpServer.close({ls})')
        rep = ('H101 ' + (' '.join(m.sent))).strip() if ok else 'H-'
        self.line(code, out, [f'ws_report({nonce})'], [rep])
        return Probe(code, out)

    def p_args(self):
        r = self.r
        code, out = [], []
        url = r.choice(['', 'http://x/', 'ws://', 'ws://h:0/', 'ws://h:65536/', 'ws://u@h/', 'ws://h#f',
                        'ws://[::1/', 'ws://h:8a/', 'ws://h h/', 'ws://' + 'h' * 1100 + '/',
                        'ws://h/' + chr(0), 'w', 'wss:/h/', 'WSS://h:1/p?q#f', 'ws://h::1/', 'ws://[]/',
                        'ws://[::1]x/', 'wss://[::1]:/', 'ws://h:/', 'ws://:80/', 'ws:///p', 'wsx://h/',
                        'ws://h:99999999999999999999/', 'ws://é\th/', 'ws://' + 'p' * 8200])
        mx = r.choice([0, -1, 4294967296, 1000])
        to = r.choice([-1, 1000])
        if mx <= 0 or mx > 4294967295:
            e = 'InvalidArgument(max_message_bytes)'
        elif to < 0:
            e = 'InvalidArgument(timeout)'
        else:
            e = f'BadUrl({digest(url.encode())},{bad_url_at(url.encode())})'
        u = self.fresh('url')
        code.append(f'val {u} = {lit(url)}')
        self.raw(code, out, [f'opened(WebSocket.connect({u}, "", {mx}, {to}))'], [e])
        hdr = r.choice(['Host: x', 'Upgrade: y', 'bad header', 'X-Ok: 1\r\nSec-WebSocket-Key: k',
                        'X: \x01'])
        self.raw(code, out, [f'opened(WebSocket.connect("ws://127.0.0.1:1/", {lit(hdr)}, 100, 100))'],
                 ['InvalidArgument(headers)'])
        # the arguments are looked at in the order of the parameters'
        # checks, the URL last
        protos = r.choice([['a', 'a'], ['b d'], [''], ['ok', 'a,b'], ['x', 'y', 'x']])
        hdr2, to2 = r.choice(['', 'X-Ok: 1', 'Connection: close']), r.choice([-1, 100, 100])
        e = 'InvalidArgument(timeout)' if to2 < 0 else 'InvalidArgument(headers)' if 'Conn' in hdr2 else \
            'InvalidArgument(protocols)'
        self.raw(code, out, ['opened(WebSocket.connect_with_protocols("ws://h h/", ' + lit(hdr2) + ', [' +
                             ', '.join(lit(p) for p in protos) + f'], 100, {to2}))'], [e])
        self.raw(code, out, ['opened(WebSocket.connect("ws://127.0.0.1:1/x", "", 100, 2000))'], ['Connect'])
        self.raw(code, out, ['WebSocket.is_open(WebSocket(0))', 'show(WebSocket.receive(WebSocket(12345), 10))',
                             'done(WebSocket.send_text(WebSocket(-7), "x", 10))',
                             'show(WebSocket.receive(WebSocket(0), -1))',
                             'done(WebSocket.ping(WebSocket(4242), "' + 'p' * 126 + '", -1))',
                             'done(WebSocket.close(WebSocket(99999), 99, "", -1))'],
                 ['false', 'Closed', 'Closed', 'Closed', 'Closed', 'Closed'])
        self.line(code, out, ['WebSocket.protocol(WebSocket(31337))'], [''])
        return Probe(code, out)

    def probe_kinds(self):
        return [(5, self.p_client), (4, self.p_server), (1, self.p_args)]


def generate(rng):
    g = WsGen(rng)
    g.program()
    return g
