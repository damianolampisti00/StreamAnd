# SPDX-License-Identifier: GPL-3.0-or-later
"""Rate limiting on bridge.py by CF-Connecting-IP."""
import asyncio

from aiohttp.test_utils import TestClient, TestServer

from streamand import bridge


def test_rate_limit_window_and_expiry(monkeypatch):
    now = [100.0]
    monkeypatch.setattr(bridge.time, 'monotonic', lambda: now[0])
    bridge._fails.clear()
    addr = '203.0.113.10'
    for _ in range(bridge.FAIL_LIMIT - 1):
        bridge.note_failure(addr)
    assert not bridge.too_many_failures(addr)
    bridge.note_failure(addr)
    assert bridge.too_many_failures(addr)
    assert not bridge.too_many_failures('203.0.113.11')
    now[0] += bridge.FAIL_WINDOW + 1
    assert not bridge.too_many_failures(addr)
    bridge._fails.clear()


def test_bridge_returns_429_after_fail_limit(monkeypatch):
    async def no_sleep(_secs):
        return None

    monkeypatch.setattr(bridge.asyncio, 'sleep', no_sleep)
    bridge._fails.clear()

    async def run():
        app = bridge.make_app(b'secret-token-value', 3973)
        async with TestClient(TestServer(app)) as client:
            for _ in range(bridge.FAIL_LIMIT):
                resp = await client.get(
                    '/streamand',
                    headers={'CF-Connecting-IP': '198.51.100.1', 'Authorization': 'Bearer wrong'},
                )
                assert resp.status == 401
            resp = await client.get(
                '/streamand',
                headers={'CF-Connecting-IP': '198.51.100.1', 'Authorization': 'Bearer wrong'},
            )
            assert resp.status == 429
            other = await client.get(
                '/streamand',
                headers={'CF-Connecting-IP': '198.51.100.2', 'Authorization': 'Bearer wrong'},
            )
            assert other.status == 401

    try:
        asyncio.run(run())
    finally:
        bridge._fails.clear()
