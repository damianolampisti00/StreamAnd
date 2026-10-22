# SPDX-License-Identifier: GPL-3.0-or-later
"""The server's TLS identity, challenge authentication (AUTH v2) and pairing.

TLS: a self-signed ECDSA P-256 certificate made on first start. Phones pin
the SHA-256 of its public key (SPKI) at pairing, so no CA is involved.

AUTH v2: the phone sends its key id, the hub a random 32-byte challenge, the
phone HMAC-SHA256(secret, "streamand-auth2" + challenge + SPKI hash + key id).
The challenge removes replays (no clock, no nonce cache); the SPKI hash binds
the proof to this server, so it is worthless to anyone relaying it.

Pairing: `streamand pair` opens a one-time code (11 characters, ~54 bits)
for 10 minutes. The phone proves it knows the code with
HMAC-SHA256(code, "streamand-pair1" + SPKI hash + its nonce + its name) over
TLS: a man in the middle has another certificate, so the proof fails at the
real server. The server makes the phone's key only after a valid proof, and
the code dies after use or 3 wrong tries.
"""
import datetime
import hashlib
import hmac
import json
import os
import re
import secrets
import ssl
import time

from . import keys
from .config import PAIRING, SERVER_CERT, SERVER_KEY, log, private_file

CODE_ALPHABET = '23456789ABCDEFGHJKMNPQRSTUVWXYZ'  # no 0/O, 1/I/L: typed by hand
CODE_LENGTH = 11
PAIRING_MINUTES = 10
PAIRING_TRIES = 3


def ensure_cert():
    """the server key and certificate, made on first use"""
    if os.path.exists(SERVER_KEY) and os.path.exists(SERVER_CERT):
        return
    from cryptography import x509
    from cryptography.hazmat.primitives import hashes, serialization
    from cryptography.hazmat.primitives.asymmetric import ec
    from cryptography.x509.oid import NameOID

    key = ec.generate_private_key(ec.SECP256R1())
    name = x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, 'StreamAnd server')])
    now = datetime.datetime.now(datetime.timezone.utc)
    cert = (x509.CertificateBuilder().subject_name(name).issuer_name(name)
            .public_key(key.public_key()).serial_number(x509.random_serial_number())
            .not_valid_before(now - datetime.timedelta(days=1))
            .not_valid_after(now + datetime.timedelta(days=365 * 20))
            .sign(key, hashes.SHA256()))
    private_file(SERVER_KEY, key.private_bytes(serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8,
                                               serialization.NoEncryption()).decode())
    with open(SERVER_CERT, 'w') as f:
        f.write(cert.public_bytes(serialization.Encoding.PEM).decode())
    log('new TLS certificate, fingerprint', fingerprint())


def spki_hash():
    """SHA-256 of the certificate's SubjectPublicKeyInfo (what phones pin)"""
    from cryptography import x509
    from cryptography.hazmat.primitives import serialization
    with open(SERVER_CERT, 'rb') as f:
        cert = x509.load_pem_x509_certificate(f.read())
    der = cert.public_key().public_bytes(serialization.Encoding.DER,
                                         serialization.PublicFormat.SubjectPublicKeyInfo)
    return hashlib.sha256(der).digest()


def fingerprint():
    h = spki_hash().hex().upper()
    return ':'.join(h[i:i + 4] for i in range(0, 32, 4))  # the first half is enough to compare by eye


def server_context():
    ensure_cert()
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.minimum_version = ssl.TLSVersion.TLSv1_2
    ctx.load_cert_chain(SERVER_CERT, SERVER_KEY)
    # TLS 1.2 for mbedTLS on the phone: ChaCha20 is much cheaper than AES
    # without AES instructions (Krait, Cortex-A9)
    ctx.set_ciphers('ECDHE-ECDSA-CHACHA20-POLY1305:ECDHE-ECDSA-AES128-GCM-SHA256')
    ctx.options |= ssl.OP_CIPHER_SERVER_PREFERENCE
    return ctx


# ------------------------------------------------------------------ AUTH v2

def proof(secret, challenge, spki, kid):
    return hmac.new(secret, b'streamand-auth2' + challenge + spki + kid.encode(), hashlib.sha256).digest()


def check_proof(kid, challenge, mac, spki):
    """the key's scopes, or None"""
    key = keys.load().get(kid)
    if not key or len(mac) != 32:
        return None
    if not hmac.compare_digest(mac, proof(key[0], challenge, spki, kid)):
        return None
    return key[1]


# ------------------------------------------------------------------ pairing

def normalize(code):
    return re.sub(r'[\s-]', '', code).upper()


def new_pairing(scopes, minutes=PAIRING_MINUTES):
    """opens a pairing; returns the code as shown to the user (XXXX-XXXX-XXX)"""
    code = ''.join(secrets.choice(CODE_ALPHABET) for _ in range(CODE_LENGTH))
    private_file(PAIRING, json.dumps({'code': code, 'expires': time.time() + minutes * 60,
                                      'tries': 0, 'scopes': sorted(scopes)}))
    return '-'.join((code[:4], code[4:8], code[8:]))


def pair_proof(code, spki, nonce, name):
    return hmac.new(normalize(code).encode(), b'streamand-pair1' + spki + nonce + name.encode(),
                    hashlib.sha256).digest()


def key_id_for(name):
    """a free key id made from the phone's name ("Q5" -> "q5", "q5-2"...)"""
    base = re.sub(r'[^a-z0-9_-]+', '-', name.lower()).strip('-')[:24] or 'phone'
    existing = keys.load()
    kid, n = base, 1
    while kid in existing:
        n += 1
        kid = '%s-%d' % (base, n)
    return kid


def pair(mac, nonce, name, spki):
    """(key id, secret) when the proof matches the open code, else None"""
    try:
        with open(PAIRING) as f:
            p = json.load(f)
    except (OSError, ValueError):
        return None
    if time.time() > p['expires']:
        os.unlink(PAIRING)
        return None
    if not hmac.compare_digest(mac, pair_proof(p['code'], spki, nonce, name)):
        p['tries'] += 1
        if p['tries'] >= PAIRING_TRIES:
            os.unlink(PAIRING)
            log('pairing closed after %d wrong codes' % p['tries'])
        else:
            private_file(PAIRING, json.dumps(p))
        return None
    os.unlink(PAIRING)  # one use only
    kid = key_id_for(name)
    return kid, keys.add(kid, p['scopes'])
