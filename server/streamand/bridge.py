# SPDX-License-Identifier: GPL-3.0-or-later
"""streamand bridge: the WebSocket front door for use away from home.

The phone connects to wss://<host>/streamand through a tunnel (Tailscale
Funnel, a Cloudflare Tunnel...), which only carries HTTP/WebSocket. The
bridge checks the bearer token and then pipes the WebSocket's binary messages
to and from the hub's plain TCP port, so the hub sees an ordinary client
(which still has to pass AUTH). Downlink chunks of the TCP stream go out as
binary messages; uplink messages are written to TCP as they come.

Listens on 127.0.0.1 only (the tunnel connects locally). Token: the first
line of remote_token in the data directory, created on first start (rotate:
delete it and restart).
"""
import asyncio
import hmac
import secrets
import socket
import time

from aiohttp import WSMsgType, web

from .config import BRIDGE_PORT, LOCAL_PORT, REMOTE_TOKEN, log, private_file


FAIL_LIMIT, FAIL_WINDOW = 5, 60  # refusals per peer IP before returning 429
_fails = {}


def note_failure(addr):
    _fails.setdefault(addr, []).append(time.monotonic())


def too_many_failures(addr):
    now = time.monotonic()
    for a in list(_fails):
        _fails[a] = [t for t in _fails[a] if t > now - FAIL_WINDOW]
        if not _fails[a]:
            del _fails[a]
    return len(_fails.get(addr, ())) >= FAIL_LIMIT


def load_token():
    try:
        with open(REMOTE_TOKEN) as f:
            tok = f.readline().strip()
        if len(tok) >= 16:
            return tok
    except FileNotFoundError:
        pass
    tok = secrets.token_urlsafe(24)
    private_file(REMOTE_TOKEN, tok + '\n')
    log('new token written to', REMOTE_TOKEN)
    return tok


def make_app(token, hub_port):
    # Every WebSocket gets its own hub connection. (One session for the whole
    # bridge, replaced by each new one, allowed a single remote phone; a phone
    # reconnecting is now replaced by the Android service, as on the LAN.)

    async def handle(request):
        peer = request.headers.get('CF-Connecting-IP') or request.remote or '?'
        if too_many_failures(peer):
            log('blocked', peer)
            return web.Response(status=429, text='too many requests\n')
        auth = request.headers.get('Authorization', '').encode()
        if not hmac.compare_digest(auth, b'Bearer ' + token):
            note_failure(peer)
            log('rejected', peer)
            await asyncio.sleep(1)  # slows down guessing
            return web.Response(status=401, text='unauthorized\n')

        ws = web.WebSocketResponse(max_msg_size=1 << 20, compress=False)
        await ws.prepare(request)
        try:
            reader, writer = await asyncio.open_connection('127.0.0.1', hub_port)
        except OSError as e:
            log('hub unreachable:', e)
            await ws.close()
            return ws
        writer.get_extra_info('socket').setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        log('client', peer, 'connected')
        up_bytes = down_bytes = 0

        async def up():  # phone -> hub
            nonlocal up_bytes
            async for msg in ws:
                if msg.type == WSMsgType.BINARY:
                    writer.write(msg.data)
                    await writer.drain()  # backpressure: don't queue without limit
                    up_bytes += len(msg.data)
                elif msg.type in (WSMsgType.CLOSE, WSMsgType.ERROR):
                    break

        async def down():  # hub -> phone
            nonlocal down_bytes
            while True:
                data = await reader.read(1 << 16)
                if not data:
                    break
                await ws.send_bytes(data)
                down_bytes += len(data)

        t0 = time.monotonic()
        tasks = [asyncio.ensure_future(up()), asyncio.ensure_future(down())]
        try:
            await asyncio.wait(tasks, return_when=asyncio.FIRST_COMPLETED)
        finally:
            for t in tasks:
                t.cancel()
            writer.close()
            await ws.close()
        secs = max(time.monotonic() - t0, 0.001)
        log('client %s gone after %.0f s, down %.1f MB (%.0f kbit/s), up %.0f KB'
            % (peer, secs, down_bytes / 1e6, down_bytes * 8 / 1000 / secs, up_bytes / 1000))
        return ws

    app = web.Application()
    app.router.add_get('/streamand', handle)
    app.router.add_get('/s3ds', handle)  # the path used before the rename
    return app


def main(port=BRIDGE_PORT, hub_port=LOCAL_PORT):
    app = make_app(load_token().encode(), hub_port)
    log('streamand bridge on 127.0.0.1:%d -> hub %d' % (port, hub_port))
    web.run_app(app, host='127.0.0.1', port=port, print=None, access_log=None)
