# SPDX-License-Identifier: GPL-3.0-or-later
"""Pairing, AUTH v2 proofs, route permissions."""
import json
import os
import time

from streamand import config, hub, keys, security

SPKI = b'\x11' * 32
OTHER_SPKI = b'\x22' * 32  # a man in the middle's certificate


def test_pairing_makes_a_key_once():
    code = security.new_pairing(['route:android', 'route:notify'])
    assert len(security.normalize(code)) == security.CODE_LENGTH
    nonce = os.urandom(16)
    got = security.pair(security.pair_proof(code.lower(), SPKI, nonce, 'Q5'), nonce, 'Q5', SPKI)
    assert got is not None
    kid, secret = got
    assert keys.load()[kid][1] == {'route:android', 'route:notify'}
    # the code is gone after one use
    assert security.pair(security.pair_proof(code, SPKI, nonce, 'Q5'), nonce, 'Q5', SPKI) is None


def test_pairing_bound_to_the_certificate_and_limited_tries():
    code = security.new_pairing(['route:notify'])
    nonce = os.urandom(16)
    relayed = security.pair_proof(code, OTHER_SPKI, nonce, 'X')  # made against another certificate
    for _ in range(security.PAIRING_TRIES):
        assert security.pair(relayed, nonce, 'X', SPKI) is None
    assert not os.path.exists(config.PAIRING)  # closed after the tries
    assert security.pair(security.pair_proof(code, SPKI, nonce, 'X'), nonce, 'X', SPKI) is None


def test_pairing_expires():
    code = security.new_pairing(['route:notify'])
    with open(config.PAIRING) as f:
        p = json.load(f)
    p['expires'] = time.time() - 1
    config.private_file(config.PAIRING, json.dumps(p))
    nonce = os.urandom(16)
    assert security.pair(security.pair_proof(code, SPKI, nonce, 'Y'), nonce, 'Y', SPKI) is None


def test_key_ids_are_unique():
    keys.add('z10', ['route:notify'])
    assert security.key_id_for('Z10') == 'z10-2'
    assert security.key_id_for('BlackBerry Q10!') == 'blackberry-q10'


def test_auth2_proof():
    secret = keys.add('p1', ['route:android'])
    challenge = os.urandom(32)
    good = security.proof(secret.encode(), challenge, SPKI, 'p1')
    assert security.check_proof('p1', challenge, good, SPKI) == {'route:android'}
    assert security.check_proof('p1', challenge, good, OTHER_SPKI) is None   # another server
    assert security.check_proof('p1', os.urandom(32), good, SPKI) is None    # another challenge
    assert security.check_proof('nobody', challenge, good, SPKI) is None


def test_route_permissions():
    assert hub.allowed('android', {'route:android'})
    assert not hub.allowed('android:bank', {'route:android'})
    assert hub.allowed('android:bank', {'route:android:*'})
    assert not hub.allowed('notify', {'route:android:*'})
    assert hub.allowed('notify', {'route:notify'})
