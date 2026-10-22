# SPDX-License-Identifier: GPL-3.0-or-later
"""streamand hub: the entry point phones connect to.

Listeners:
  TLS, port 3970 (all interfaces)  phones at home: AUTH v2 or PAIR
  plain, 127.0.0.1:3973            the bridge (its connections come from a
                                   tunnel, already TLS): AUTH v2
  plain, STREAMAND_LEGACY_PORT     protocol v1 clients (AUTH v1), off by default

After authentication the phone sends ROUTE <name>; the hub checks that its
key may open that route and connects it to the service behind it: a Unix
socket pair, one end handed to the service with SCM_RIGHTS (as before), the
other relayed to the phone. A TLS connection can't be handed to another
process, so the hub relays every connection (a copy per chunk: negligible
next to the encoding). Routes: "android", "android:<profile>" and "notify"
-> the Android service; more in routes.json:
{"routes": {"<name>": "<unix socket>"}, "default": "<name>"}.
"""
import asyncio
import hashlib
import hmac
import json
import os
import secrets
import socket
import struct
import threading
import time

from . import keys, proto, security
from .config import (ANDROID_SOCK, HUB_PORT, LEGACY_PORT, LOCAL_PORT, REMOTE_TOKEN, REMOTE_URL, ROUTES, audit,
                     log, text)

AUTH_SKEW = 600          # s of clock difference accepted (AUTH v1)
AUTH_WAIT = 3            # s for the first message
ROUTE_WAIT = 0.5         # s for ROUTE after authentication
MAX_CONNECTIONS = 32     # open at once (streams, notification channels, phones being checked)
FAIL_LIMIT, FAIL_WINDOW = 5, 60  # refusals per address before it is ignored for a while
# the bridge's own connections (never rate-limited: its bearer token comes first)
BRIDGE_PEERS = {'127.0.0.1', '::1', '::ffff:127.0.0.1'} | {
    a.strip() for a in os.environ.get('STREAMAND_BRIDGE_PEERS', '').split(',') if a.strip()}
FLAG_REMOTE, FLAG_NOTIFY, FLAG_MANAGE = 1, 2, 4  # hand-over flags
_seen_nonces, _nonce_lock = {}, threading.Lock()
_fails = {}
_open = [0]


def note_failure(addr):
    _fails.setdefault(addr, []).append(time.monotonic())


def too_many_failures(addr):
    """an address refused FAIL_LIMIT times within FAIL_WINDOW s"""
    if addr in BRIDGE_PEERS:
        return False
    now = time.monotonic()
    for a in list(_fails):
        _fails[a] = [t for t in _fails[a] if t > now - FAIL_WINDOW]
        if not _fails[a]:
            del _fails[a]
    return len(_fails.get(addr, ())) >= FAIL_LIMIT


def load_routes():
    routes, default = {'android': ANDROID_SOCK, 'notify': ANDROID_SOCK}, None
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


def allowed(name, scopes):
    """a key opens a route it names, and "route:android:*" every profile"""
    return 'route:' + name in scopes or (name.startswith('android:') and 'route:android:*' in scopes)


def check_auth(body, addr):
    """AUTH v1 (legacy port only): u8 version (1) · u8 n · key id · u64 unix
    time · 16-byte nonce · HMAC-SHA256(secret, 's3ds-auth1' + all before).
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


def hand_over_sync(path, flags, profile, sock):
    """3 · u8 flags · u8 n · profile, with the socket's fd"""
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    try:
        s.connect(path)
        p = profile.encode()
        socket.send_fds(s, [b'\x03' + bytes([flags, len(p)]) + p], [sock.fileno()])
    finally:
        s.close()


class Session:
    def __init__(self, reader, writer, kind):
        self.r, self.w, self.kind = reader, writer, kind  # kind: 'tls', 'local', 'legacy'
        peer = writer.get_extra_info('peername')
        self.addr = peer[0] if peer else '?'
        self.kid = None

    async def read_msg(self, timeout):
        """(type, body), or None at the timeout"""
        try:
            hdr = await asyncio.wait_for(self.r.readexactly(5), timeout)
        except asyncio.TimeoutError:
            return None
        ln, typ = struct.unpack('<IB', hdr)
        if ln < 1 or ln > 8192:
            raise EOFError('bad length')
        return typ, await asyncio.wait_for(self.r.readexactly(ln - 1), 10)

    async def send(self, data):
        self.w.write(data)
        await self.w.drain()

    async def close_gently(self, secs):
        """after a notice: let the phone read it (closing with unread bytes
        sends a reset, and the phone may lose the notice)"""
        try:
            await asyncio.wait_for(self.r.read(), secs)
        except (asyncio.TimeoutError, OSError, ConnectionError):
            pass

    async def deny(self, why):
        log(self.addr, 'denied:', why)
        audit('refused', self.addr, self.kid or '-', why)
        note_failure(self.addr)
        await asyncio.sleep(2)  # slows down guessing
        await self.send(proto.notice_bytes(text('denied'), text('denied_why')))
        await self.close_gently(5)  # long enough to read it; the phone retries after

    async def run(self):
        msg = await self.read_msg(AUTH_WAIT)
        if not msg:
            return await self.deny('nothing sent')
        typ, body = msg
        if typ == proto.PAIR:
            return await self.pair(body)
        if typ == proto.AUTH2:
            scopes = await self.auth2(body)
        elif typ == proto.AUTH and self.kind == 'legacy':
            scopes = check_auth(body, self.addr)
            if scopes is not None:
                self.kid = body[2:2 + body[1]].decode('ascii', 'replace')
        else:
            return await self.deny('no AUTH')
        if scopes is None:
            return await self.deny('bad AUTH')
        routes, default = load_routes()
        msg = await self.read_msg(ROUTE_WAIT)
        first = b''
        if msg and msg[0] == proto.ROUTE:
            name = msg[1].decode('utf-8', 'replace')
        elif default:
            name = default
            if msg:  # not a ROUTE: it belongs to the service
                first = proto.pack(*msg)
        else:
            return await self.deny('no ROUTE')
        if not allowed(name, scopes):
            return await self.deny('route %r not allowed' % name)
        await self.connect(name, routes, first, scopes)

    async def auth2(self, body):
        """u8 version (2) · u8 n · key id; then CHALLENGE and PROOF"""
        if len(body) < 3 or body[0] != 2 or len(body) != 2 + body[1]:
            return None
        self.kid = body[2:].decode('ascii', 'replace')
        challenge = secrets.token_bytes(32)
        await self.send(proto.pack(proto.CHALLENGE, challenge))
        msg = await self.read_msg(10)
        if not msg or msg[0] != proto.PROOF:
            return None
        scopes = security.check_proof(self.kid, challenge, msg[1], security.spki_hash())
        log(self.addr, 'auth ok:' if scopes is not None else 'auth refused:', self.kid)
        return scopes

    async def pair(self, body):
        """PAIR: u8 version (1) · 16-byte nonce · 32-byte proof · phone name (UTF-8)"""
        if self.kind != 'tls':
            return await self.deny('pairing only at home')
        if len(body) < 1 + 16 + 32 + 1 or body[0] != 1:
            return await self.deny('bad PAIR')
        nonce, mac, name = body[1:17], body[17:49], body[49:].decode('utf-8', 'replace')
        spki = security.spki_hash()
        got = security.pair(mac, nonce, name, spki)
        if not got:
            await self.send(proto.pack(proto.PAIRED, b'\x01'))
            return await self.deny('pairing refused (%s)' % name)
        kid, secret = got
        remote = token = ''
        try:
            with open(REMOTE_URL) as f:
                remote = f.readline().strip()
            with open(REMOTE_TOKEN) as f:
                token = f.readline().strip()
        except OSError:
            pass
        info = {'keyid': kid, 'hubkey': secret, 'pin': spki.hex(), 'port': HUB_PORT,
                'remote': remote, 'token': token if remote else ''}
        await self.send(proto.pack(proto.PAIRED, b'\x00' + json.dumps(info).encode()))
        log(self.addr, 'paired as', kid)
        audit('paired', self.addr, kid, name)
        await self.close_gently(2)

    async def connect(self, name, routes, first, scopes):
        service = name.partition(':')[0]
        path = routes.get(name) or routes.get(service)
        flags = (FLAG_REMOTE if self.kind == 'local' or self.addr in BRIDGE_PEERS else 0) | (
            FLAG_NOTIFY if name == 'notify' else 0) | (
            FLAG_MANAGE if 'route:android:*' in scopes else 0)  # may add and remove apps
        mine, theirs = socket.socketpair()
        try:
            if not path:
                raise OSError('unknown route')
            await asyncio.get_running_loop().run_in_executor(
                None, hand_over_sync, path, flags, name.partition(':')[2], theirs)
        except OSError as e:
            mine.close()
            log(self.addr, 'route', name, 'failed:', e)
            await self.send(proto.notice_bytes(text('error'), [text('no_service', service)]))
            return await self.close_gently(5)
        finally:
            theirs.close()  # the service holds its own copy
        log(self.addr, 'routed to', name, 'as', self.kid)
        audit('connected', self.addr, self.kid, name, 'bridge' if flags & FLAG_REMOTE else 'lan')
        t0 = time.monotonic()
        sr, sw = await asyncio.open_connection(sock=mine)
        if first:
            sw.write(first)
        await asyncio.gather(pipe(self.r, sw), pipe(sr, self.w))
        audit('disconnected', self.addr, self.kid, name, '%.0f s' % (time.monotonic() - t0))


async def pipe(r, w):
    """copy until either side ends, then close the other"""
    try:
        while True:
            data = await r.read(1 << 16)
            if not data:
                break
            w.write(data)
            await w.drain()
    except (ConnectionError, OSError, asyncio.IncompleteReadError):
        pass
    finally:
        try:
            w.close()
        except (ConnectionError, OSError, RuntimeError):
            pass


def handler(kind):
    async def handle(reader, writer):
        peer = writer.get_extra_info('peername')
        addr = peer[0] if peer else '?'
        if too_many_failures(addr) or _open[0] >= MAX_CONNECTIONS:
            log(addr, 'ignored:', 'refused too often' if _open[0] < MAX_CONNECTIONS else 'too many connections')
            writer.close()
            return
        sock = writer.get_extra_info('socket')
        if sock is not None:
            try:
                sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            except OSError:
                pass
        _open[0] += 1
        log('phone connected', addr, '(%s)' % kind)
        try:
            await Session(reader, writer, kind).run()
        except (EOFError, OSError, ConnectionError, asyncio.IncompleteReadError, asyncio.TimeoutError) as e:
            log(addr, 'left:', type(e).__name__, e)
        finally:
            _open[0] -= 1
            try:
                writer.close()
            except (ConnectionError, OSError, RuntimeError):
                pass
    return handle


async def serve(port=HUB_PORT, local_port=LOCAL_PORT, legacy_port=LEGACY_PORT):
    servers = [await asyncio.start_server(handler('tls'), None, port, ssl=security.server_context(),
                                          ssl_handshake_timeout=10),
               await asyncio.start_server(handler('local'), '127.0.0.1', local_port)]
    if legacy_port:
        servers.append(await asyncio.start_server(handler('legacy'), None, legacy_port))
    routes, default = load_routes()
    log('streamand hub: TLS on %d, bridge on 127.0.0.1:%d%s | keys %s | routes %s | default %s | certificate %s' % (
        port, local_port, ', legacy v1 on %d' % legacy_port if legacy_port else '',
        ', '.join(sorted(keys.load())), ', '.join(sorted(routes)), default, security.fingerprint()))
    await asyncio.gather(*(s.serve_forever() for s in servers))


def main():
    asyncio.run(serve())
