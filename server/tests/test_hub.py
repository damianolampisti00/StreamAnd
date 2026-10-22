# SPDX-License-Identifier: GPL-3.0-or-later
"""AUTH checks and the per-address refusal limit."""
import hashlib
import hmac
import os
import struct
import time

from streamand import hub, keys, proto


def auth_body(kid, secret, ts=None, nonce=None):
    body = bytes([1, len(kid)]) + kid.encode() + struct.pack('<Q', int(ts or time.time())) + (nonce or os.urandom(16))
    return body + hmac.new(secret.encode(), proto.AUTH_MAGIC + body, hashlib.sha256).digest()


def test_good_key_then_replay():
    secret = keys.add('t', ['route:android'])
    body = auth_body('t', secret)
    assert hub.check_auth(body, 'test') == {'route:android'}
    assert hub.check_auth(body, 'test') is None  # the same nonce again


def test_wrong_secret_unknown_key_skew_malformed():
    secret = keys.add('t2', ['route:android:x'])
    assert hub.check_auth(auth_body('t2', 'not-the-secret'), 'test') is None
    assert hub.check_auth(auth_body('nobody', secret), 'test') is None
    assert hub.check_auth(auth_body('t2', secret, ts=time.time() - 3600), 'test') is None
    assert hub.check_auth(b'\x01\x05ab', 'test') is None


def test_refusal_limit():
    addr = '192.0.2.7'
    for _ in range(hub.FAIL_LIMIT - 1):
        hub.note_failure(addr)
    assert not hub.too_many_failures(addr)
    hub.note_failure(addr)
    assert hub.too_many_failures(addr)
    for _ in range(hub.FAIL_LIMIT):
        hub.note_failure('127.0.0.1')
    assert not hub.too_many_failures('127.0.0.1')  # the bridge is never shut out
