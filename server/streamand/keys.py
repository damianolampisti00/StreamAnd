# SPDX-License-Identifier: GPL-3.0-or-later
"""The hub's keys: one line per phone app in hub_keys (mode 0600),
"<id> <secret> <scope>[,<scope>...]". Scopes: "route:<name>" lets the app
send ROUTE <name> ("route:android" for the default profile,
"route:android:<profile>" for one profile). The file is read again at every
AUTH, so edits need no restart."""
import os
import secrets

from .config import KEYS_FILE, log, private_file

DEFAULT_KEYS = (('android', 'route:android'),)


def load():
    """{id: (secret bytes, set of scopes)}; creates the default key when the file is missing"""
    if not os.path.exists(KEYS_FILE):
        private_file(KEYS_FILE, ''.join('%s %s %s\n' % (kid, secrets.token_urlsafe(32), scope)
                                        for kid, scope in DEFAULT_KEYS))
        log('new keys written to', KEYS_FILE)
    keys = {}
    with open(KEYS_FILE) as f:
        for line in f:
            parts = line.split()
            if len(parts) == 3 and not parts[0].startswith('#'):
                keys[parts[0]] = (parts[1].encode(), set(parts[2].split(',')))
    return keys


def _write(keys):
    private_file(KEYS_FILE, ''.join('%s %s %s\n' % (kid, sec.decode(), ','.join(sorted(sc)))
                                    for kid, (sec, sc) in keys.items()))


def add(kid, scopes):
    """a new key (or a new secret for an existing id); returns the secret"""
    if not kid.isascii() or not kid.replace('-', '').replace('_', '').isalnum() or len(kid) > 32:
        raise ValueError('key id: up to 32 letters, digits, - or _')
    keys = load()
    secret = secrets.token_urlsafe(32)
    keys[kid] = (secret.encode(), set(scopes))
    _write(keys)
    return secret


def remove(kid):
    keys = load()
    if keys.pop(kid, None) is None:
        return False
    _write(keys)
    return True
