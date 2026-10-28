# SPDX-License-Identifier: GPL-3.0-or-later
"""Where StreamAnd keeps its files, and the few user-facing texts.

Directories (XDG, each overridable from the environment):
  STREAMAND_DATA    secrets and state     ~/.local/share/streamand
  STREAMAND_CONFIG  profiles and routes   ~/.config/streamand
  XDG_RUNTIME_DIR   hand-over sockets     /run/user/<uid>

Settings (port, language, adb...) come from the environment, and from
CONFIG/env for what the environment does not set: the services get that
file from systemd, the commands (streamand pair, doctor...) read it here.
"""
import os
import time

HOME = os.path.expanduser('~')
CONFIG = os.environ.get('STREAMAND_CONFIG') or os.path.join(
    os.environ.get('XDG_CONFIG_HOME') or os.path.join(HOME, '.config'), 'streamand')
try:
    with open(os.path.join(CONFIG, 'env')) as _f:
        for _line in _f:
            _k, _sep, _v = _line.strip().partition('=')
            if _sep and _k.startswith('STREAMAND_') and not _k.startswith('#'):
                os.environ.setdefault(_k, _v)
except OSError:
    pass
DATA = os.environ.get('STREAMAND_DATA') or os.path.join(
    os.environ.get('XDG_DATA_HOME') or os.path.join(HOME, '.local', 'share'), 'streamand')
RUNTIME = os.environ.get('XDG_RUNTIME_DIR') or '/tmp'

KEYS_FILE = os.path.join(DATA, 'hub_keys')          # one line per phone app
SERVER_KEY = os.path.join(DATA, 'server.key')       # TLS key and self-signed certificate
SERVER_CERT = os.path.join(DATA, 'server.crt')
PAIRING = os.path.join(DATA, 'pairing.json')        # the open one-time pairing code
AUDIT_LOG = os.path.join(DATA, 'audit.log')         # who connected, when, to what
REMOTE_URL = os.path.join(DATA, 'remote_url')       # wss://... given to phones at pairing
REMOTE_TOKEN = os.path.join(DATA, 'remote_token')   # the bridge's bearer token
DEVICE_STATE = os.path.join(DATA, 'device_state.json')  # settings to restore
VOLUME_STATE = os.path.join(DATA, 'volume_state')
DEPS = os.path.join(DATA, 'deps')                    # scrcpy-server, sndcpy.apk
PROFILES = os.path.join(CONFIG, 'profiles.json')
ROUTES = os.path.join(CONFIG, 'routes.json')
ANDROID_SOCK = os.path.join(RUNTIME, 'streamand-android.sock')

HUB_PORT = int(os.environ.get('STREAMAND_PORT', '3970'))          # TLS, the phones
BRIDGE_PORT = int(os.environ.get('STREAMAND_BRIDGE_PORT', '3971'))  # WebSocket, the tunnel
LOCAL_PORT = int(os.environ.get('STREAMAND_LOCAL_PORT', '3973'))    # plain, 127.0.0.1: the bridge
LEGACY_PORT = int(os.environ.get('STREAMAND_LEGACY_PORT', '0'))     # protocol v1 clients (0: off)
LANG = os.environ.get('STREAMAND_LANG', 'en')[:2]

TEXTS = {
    'en': {
        'denied': 'Access denied',
        'denied_why': ['Missing or wrong key', '(hubkey= in data/streamand.conf).'],
        'no_service': 'Service "{0}" is not running.',
        'no_profile': ['App "{0}" is not on the server.', 'Swipe down from the top', 'to choose another one.'],
        'starting': 'Starting {0}…',
        'no_device': ['The Android device does not answer.', 'Is it connected and switched on?'],
        'error': 'Error',
        'paired': ['Paired as "{0}".'],
        'no_apps': ['No apps yet.', 'Swipe down from the top', 'and choose "Add an app".'],
        'choose': ['Choose an app.', 'Swipe down from the top', 'for the list.'],
        'file_offer': 'Save "{0}" ({1}) on the phone?',
        'file_save': 'Save',
        'file_skip': 'Not now',
        'file_saved': 'Saved in Downloads: {0}',
        'file_failed': 'The transfer of "{0}" failed.',
        'upload_ok': '"{0}" is on the device: pick it under Recent.',
        'upload_failed': 'Could not copy "{0}" to the device.',
        'upload_big': '"{0}" is too big (at most {1}).',
    },
    'it': {
        'denied': 'Accesso negato',
        'denied_why': ['Chiave mancante o errata', '(hubkey= in data/streamand.conf).'],
        'no_service': 'Servizio "{0}" non attivo.',
        'no_profile': ['L\'app "{0}" non è sul server.', "Scorri dall'alto", 'per sceglierne un\'altra.'],
        'starting': 'Avvio di {0}…',
        'no_device': ['Il dispositivo Android non risponde.', 'È collegato e acceso?'],
        'error': 'Errore',
        'paired': ['Associato come "{0}".'],
        'no_apps': ['Nessuna app per ora.', "Scorri dall'alto", 'e scegli "Add an app".'],
        'choose': ["Scegli un'app.", "Scorri dall'alto", "per l'elenco."],
        'file_offer': 'Salvare "{0}" ({1}) sul telefono?',
        'file_save': 'Salva',
        'file_skip': 'Non ora',
        'file_saved': 'Salvato in Download: {0}',
        'file_failed': 'Trasferimento di "{0}" non riuscito.',
        'upload_ok': '"{0}" è sul dispositivo: sceglilo tra i Recenti.',
        'upload_failed': 'Impossibile copiare "{0}" sul dispositivo.',
        'upload_big': '"{0}" è troppo grande (al massimo {1}).',
    },
}


def text(key, *args):
    t = TEXTS.get(LANG, TEXTS['en']).get(key) or TEXTS['en'][key]
    if isinstance(t, list):
        return [line.format(*args) for line in t]
    return t.format(*args)


def log(*a):
    print(time.strftime('%H:%M:%S'), *a, flush=True)


def audit(*a):
    """one line per security event, kept apart from the debug log"""
    os.makedirs(DATA, exist_ok=True)
    with open(AUDIT_LOG, 'a') as f:
        f.write(time.strftime('%Y-%m-%d %H:%M:%S ') + ' '.join(str(x) for x in a) + '\n')


def private_file(path, content):
    """write a file only the owner can read (secrets)"""
    os.makedirs(os.path.dirname(path), exist_ok=True)
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, 'w') as f:
        f.write(content)
