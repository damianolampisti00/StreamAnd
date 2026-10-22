# SPDX-License-Identifier: GPL-3.0-or-later
"""streamand hub: the always-on entry point (TCP port 3970).

Every connection must open with AUTH (an HMAC with one of the keys in
hub_keys) and then send ROUTE <name>; the hub checks that the key may use
that route and hands the phone's socket, with SCM_RIGHTS, to the service
behind it (the Android service for "android" and "android:<profile>").
From then on the phone talks to that service directly.

Routes: "android" -> $XDG_RUNTIME_DIR/streamand-android.sock, plus any in
routes.json: {"routes": {"<name>": "<unix socket>"}, "default": "<name>"}.
"default" (optional) takes clients that send no ROUTE, if their key has the
scope "route:<default>". The bridge's connections go through the same checks:
its bearer token only opens the tunnel.
"""
import hashlib
import hmac
import json
import os
import socket
import struct
import threading
import time

from . import keys, proto
from .config import ANDROID_SOCK, HUB_PORT, ROUTES, log, text

AUTH_SKEW = 600          # s of clock difference accepted
AUTH_WAIT = 3            # s for the first message
ROUTE_WAIT = 0.5         # s for ROUTE after AUTH
MAX_CONNECTIONS = 16     # phones being checked or refused at the same time
FAIL_LIMIT, FAIL_WINDOW = 5, 60  # refusals per address before it is ignored for a while
# connections from these addresses came through the bridge (away from home);
# the bridge itself is never rate-limited: its bearer token is checked first
BRIDGE_PEERS = {'127.0.0.1', '::1', '::ffff:127.0.0.1'} | {
    a.strip() for a in os.environ.get('STREAMAND_BRIDGE_PEERS', '').split(',') if a.strip()}
_seen_nonces, _nonce_lock = {}, threading.Lock()
_slots = threading.BoundedSemaphore(MAX_CONNECTIONS)
_fails, _fails_lock = {}, threading.Lock()


def note_failure(addr):
    with _fails_lock:
        _fails.setdefault(addr, []).append(time.monotonic())


def too_many_failures(addr):
    """an address refused FAIL_LIMIT times within FAIL_WINDOW s"""
    if addr in BRIDGE_PEERS:
        return False
    with _fails_lock:
        now = time.monotonic()
        for a in list(_fails):
            _fails[a] = [t for t in _fails[a] if t > now - FAIL_WINDOW]
            if not _fails[a]:
                del _fails[a]
        return len(_fails.get(addr, ())) >= FAIL_LIMIT


def load_routes():
    routes, default = {'android': ANDROID_SOCK}, None
    try:
        with open(ROUTES) as f:
            cfg = json.load(f)
        routes.update(cfg.get('routes', {}))
        default = cfg.get('default')
    except FileNotFoundError:
        pass
    except (OSError, ValueError, AttributeError) as e:
        log('routes.json ignored:', e)
    return routes, default


def check_auth(body, addr):
    """AUTH payload: u8 version (1) · u8 n · key id (n bytes) · u64 unix time ·
    16-byte nonce · HMAC-SHA256(secret, 's3ds-auth1' + everything before it).
    Returns the key's scopes, or None."""
    try:
        if body[0] != 1 or len(body) != 2 + body[1] + 8 + 16 + 32:
            raise ValueError('malformed')
        n = body[1]
        kid = body[2:2 + n].decode('ascii')
        ts, = struct.unpack('<Q', body[2 + n:10 + n])
        nonce, mac = body[10 + n:26 + n], body[26 + n:]
        key = keys.load().get(kid)
        if not key:
            raise ValueError('unknown key %r' % kid)
        want = hmac.new(key[0], proto.AUTH_MAGIC + body[:-32], hashlib.sha256).digest()
        if not hmac.compare_digest(mac, want):
            raise ValueError('bad mac for %r' % kid)
        skew = time.time() - ts
        if abs(skew) > AUTH_SKEW:
            raise ValueError('clock off by %.0f s (%r)' % (skew, kid))
        with _nonce_lock:
            now = time.monotonic()
            for k in [k for k, t in _seen_nonces.items() if t < now]:
                del _seen_nonces[k]
            if nonce in _seen_nonces:
                raise ValueError('replayed (%r)' % kid)
            _seen_nonces[nonce] = now + 2 * AUTH_SKEW
    except (ValueError, IndexError, UnicodeDecodeError, struct.error, OSError) as e:
        log(addr, 'auth refused:', e)
        return None
    log(addr, 'auth ok:', kid)
    return key[1]


class Conn:
    def __init__(self, c, addr):
        self.c, self.addr, self.buf = c, addr, b''

    def next_msg(self, deadline):
        """(type, body) of the next message, or None at the deadline; after
        it, self.buf holds what came next (handed over with the socket)"""
        while True:
            if len(self.buf) >= 5:
                ln, typ = struct.unpack('<IB', self.buf[:5])
                if ln < 1 or ln > 8192:
                    raise EOFError('bad length')
                if len(self.buf) >= 4 + ln:
                    body, self.buf = self.buf[5:4 + ln], self.buf[4 + ln:]
                    return typ, body
            left = deadline - time.monotonic()
            if left <= 0:
                return None
            self.c.settimeout(left)
            try:
                data = self.c.recv(4096)
            except socket.timeout:
                return None
            if not data:
                raise EOFError('closed')
            self.buf += data

    def hand_over(self, name, path):
        """3 · u8 flags (bit 0: came through the bridge) · u8 n · profile ·
        early bytes"""
        profile = name.partition(':')[2].encode()
        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        try:
            s.connect(path)
            head = b'\x03' + bytes([1 if self.addr in BRIDGE_PEERS else 0, len(profile)]) + profile
            socket.send_fds(s, [head + self.buf], [self.c.fileno()])
        finally:
            s.close()

    def deny(self, why):
        log(self.addr, 'denied:', why)
        note_failure(self.addr)
        time.sleep(2)  # slows down guessing
        proto.notice(self.c, text('denied'), text('denied_why'))
        proto.close_gently(self.c, 5)  # long enough to read it; the phone retries after

    def run(self):
        msg = self.next_msg(time.monotonic() + AUTH_WAIT)
        if not msg or msg[0] != proto.AUTH:
            return self.deny('no AUTH')
        scope = check_auth(msg[1], self.addr)
        if scope is None:
            return self.deny('bad AUTH')
        routes, default = load_routes()
        msg = self.next_msg(time.monotonic() + ROUTE_WAIT)
        if msg and msg[0] == proto.ROUTE:
            name = msg[1].decode('utf-8', 'replace')
        elif default:
            name = default
            if msg:  # not a ROUTE: it belongs to the service
                self.buf = proto.pack(*msg) + self.buf
        else:
            return self.deny('no ROUTE')
        if 'route:' + name not in scope:
            return self.deny('route %r not allowed' % name)
        service = name.partition(':')[0]
        path = routes.get(name) or routes.get(service)
        try:
            if not path:
                raise OSError('unknown route')
            self.hand_over(name, path)
        except OSError as e:
            log(self.addr, 'route', name, 'failed:', e)
            proto.notice(self.c, text('error'), [text('no_service', service)])
            proto.close_gently(self.c, 5)
            return
        log(self.addr, 'routed to', name)


def serve(c, addr):
    try:
        Conn(c, addr).run()
    except (EOFError, OSError) as e:
        log(addr, 'left:', e)
    finally:
        c.close()  # after a hand-over the service holds its own copy
        _slots.release()


def main(port=HUB_PORT, host='::'):
    ls = socket.socket(socket.AF_INET6, socket.SOCK_STREAM)
    ls.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    ls.setsockopt(socket.IPPROTO_IPV6, socket.IPV6_V6ONLY, 0)
    ls.bind((host, port))
    ls.listen(8)
    routes, default = load_routes()
    log('streamand hub on port', port, '| keys', ', '.join(sorted(keys.load())),
        '| routes', ', '.join(sorted(routes)), '| default', default)
    while True:
        c, addr = ls.accept()
        if too_many_failures(addr[0]):
            log(addr[0], 'ignored: refused too often')
            c.close()
            continue
        if not _slots.acquire(blocking=False):
            log(addr[0], 'refused: too many connections')
            c.close()
            continue
        c.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        log('phone connected', addr[0])
        threading.Thread(target=serve, args=(c, addr[0]), daemon=True).start()
