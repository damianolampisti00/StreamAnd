# SPDX-License-Identifier: GPL-3.0-or-later
"""streamand doctor: checks an installation and says what to fix.
streamand diag: a bundle of logs and settings, without secrets, for a bug
report."""
import getpass
import io
import json
import os
import platform
import shutil
import socket
import subprocess
import sys
import tarfile
import time

from . import __version__, config, deps, keys

OK, WARN, BAD = 'ok', 'warning', 'PROBLEM'
UNITS = ('streamand-hub', 'streamand-android', 'streamand-bridge')


def run(*cmd, timeout=15):
    try:
        return subprocess.run(cmd, stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=timeout)
    except (OSError, subprocess.TimeoutExpired) as e:
        return subprocess.CompletedProcess(cmd, -1, '', str(e))


def checks():
    """yields (level, what, hint)"""
    adb = os.environ.get('STREAMAND_ADB') or shutil.which('adb')
    yield (OK if sys.version_info >= (3, 10) else BAD, 'Python %s' % platform.python_version(),
           'Python 3.10 or newer is needed')

    # adb and the device
    if not adb:
        yield BAD, 'adb not found', 'install it: Arch "android-tools", Debian/Ubuntu/Raspberry Pi OS "adb"'
        return
    yield OK, 'adb: %s' % adb, ''
    r = run(adb, 'devices')
    lines = [l.split('\t') for l in r.stdout.splitlines()[1:] if '\t' in l]
    ready = [s for s, state in lines if state == 'device']
    for serial, state in lines:
        if state == 'no permissions' or 'permissions' in state:
            yield BAD, 'device %s: no permission' % serial, (
                'install the udev rules (Arch "android-udev", Debian "android-sdk-platform-tools-common") '
                'and add yourself to their group (adbusers / plugdev), then log in again')
        elif state == 'unauthorized':
            yield BAD, 'device %s: not authorized' % serial, 'unlock it and accept "Allow USB debugging" (Always allow)'
        elif state != 'device':
            yield WARN, 'device %s: %s' % (serial, state), ''
    if not lines:
        yield BAD, 'no Android device on USB', 'connect it and enable USB debugging in its developer options'
    elif len(ready) > 1 and '--serial' not in os.environ.get('STREAMAND_ANDROID_ARGS', ''):
        yield WARN, '%d devices ready' % len(ready), 'choose one: STREAMAND_ANDROID_ARGS=--serial <id> in the env file'
    serial = ready[0] if ready else None
    if serial:
        def shell(*a):
            return run(adb, '-s', serial, 'shell', *a).stdout.strip()
        release = shell('getprop', 'ro.build.version.release')
        model = shell('getprop', 'ro.product.model')
        try:
            major = int(release.split('.')[0])
        except ValueError:
            major = 0
        level = OK if 10 <= major <= 11 else WARN
        hint = ('' if level == OK else 'Android 12+: apps that protect their screen (banking) show black'
                if major >= 12 else 'Android 10 or newer is needed for audio')
        yield level, 'device %s: %s, Android %s' % (serial, model, release), hint

    # dependencies
    name, _, digest = deps.SCRCPY
    yield (OK if deps.present(name, digest) else BAD, name,
           'run: streamand fetch-deps' if not deps.present(name, digest) else '')
    name, digest = deps.SNDCPY
    yield (OK if deps.present(name, digest) else WARN, name,
           'run: streamand fetch-deps (needed for sound)' if not deps.present(name, digest) else '')

    # profiles
    try:
        with open(config.PROFILES) as f:
            profiles = json.load(f)
        yield (OK if profiles else WARN, '%d apps in %s' % (len(profiles), config.PROFILES),
               '' if profiles else 'add them from the phone (swipe down, "Add an app") or: streamand apps add <package>')
        if serial:
            for pname, p in profiles.items():
                if 'package:' not in run(adb, '-s', serial, 'shell', 'pm', 'path', p.get('app', '?')).stdout:
                    yield WARN, 'profile %s: %s is not installed on the device' % (pname, p.get('app')), ''
    except FileNotFoundError:
        yield WARN, 'no apps yet', 'add them from the phone (swipe down, "Add an app") or: streamand apps add <package>'
    except (OSError, ValueError, AttributeError) as e:
        yield BAD, '%s: %s' % (config.PROFILES, e), 'fix the JSON'

    # server side
    if os.path.exists(config.SERVER_CERT):
        from . import security
        yield OK, 'certificate %s' % security.fingerprint(), ''
    else:
        yield WARN, 'no certificate yet', 'made when the hub starts'
    for port, what in ((config.HUB_PORT, 'hub (TLS)'), (config.LOCAL_PORT, 'hub (bridge port)')):
        try:
            socket.create_connection(('127.0.0.1', port), timeout=2).close()
            yield OK, '%s listening on %d' % (what, port), ''
        except OSError:
            yield BAD, '%s not listening on %d' % (what, port), 'systemctl --user start streamand-hub'
    yield (OK if os.path.exists(config.ANDROID_SOCK) else BAD, 'Android service socket',
           '' if os.path.exists(config.ANDROID_SOCK) else 'systemctl --user start streamand-android')
    for unit in UNITS:
        state = run('systemctl', '--user', 'is-active', unit).stdout.strip() or 'unknown'
        enabled = run('systemctl', '--user', 'is-enabled', unit).stdout.strip() or 'unknown'
        level = OK if state == 'active' else (WARN if unit == 'streamand-bridge' else BAD)
        yield level, 'unit %s: %s, %s' % (unit, state, enabled), (
            '' if level == OK else 'only needed away from home' if unit == 'streamand-bridge'
            else 'systemctl --user enable --now %s' % unit)
    linger = run('loginctl', 'show-user', getpass.getuser(), '-p', 'Linger').stdout.strip()
    yield (OK if linger.endswith('yes') else WARN, 'lingering: %s' % (linger or 'unknown'),
           '' if linger.endswith('yes') else 'loginctl enable-linger %s  (services keep running after logout)'
           % getpass.getuser())
    phones = keys.load()
    yield (OK if phones else WARN, '%d paired phones' % len(phones), '' if phones else 'run: streamand pair')
    if os.path.exists(config.DEVICE_STATE) or os.path.exists(config.VOLUME_STATE):
        yield WARN, 'device settings not restored yet', 'they are put back once the device answers'


def doctor():
    problems = 0
    print('StreamAnd %s doctor' % __version__)
    for level, what, hint in checks():
        problems += level == BAD
        print('  %-8s %s%s' % (level, what, ('\n           -> ' + hint) if hint and level != OK else ''))
    print('%d problem%s.' % (problems, '' if problems == 1 else 's'))
    return 1 if problems else 0


def diag(path=None):
    """a tar.gz with the doctor's output, recent logs and settings, without
    secrets (keys, tokens, the TLS key, the pairing code). Logs may show
    addresses and app names: read it before you share it."""
    path = path or 'streamand-diag-%s.tar.gz' % time.strftime('%Y%m%d-%H%M%S')
    items = {}
    lines = ['StreamAnd %s, Python %s, %s' % (__version__, platform.python_version(), platform.platform())]
    lines += ['%-8s %s%s' % (l, w, ' -> ' + h if h and l != OK else '') for l, w, h in checks()]
    items['doctor.txt'] = '\n'.join(lines) + '\n'
    for unit in UNITS:
        items['%s.log' % unit] = run('journalctl', '--user', '-u', unit, '-n', '3000', '--no-pager', '-o',
                                     'short-iso', timeout=30).stdout
    for src, name in ((config.PROFILES, 'profiles.json'), (os.path.join(config.CONFIG, 'env'), 'env'),
                      (config.ROUTES, 'routes.json'), (config.AUDIT_LOG, 'audit.log')):
        try:
            with open(src) as f:
                items[name] = f.read()[-200000:]
        except OSError:
            pass
    items['phones.txt'] = ''.join('%s %s\n' % (k, ','.join(sorted(s))) for k, (_, s) in keys.load().items())
    with tarfile.open(path, 'w:gz') as t:
        for name, text in items.items():
            data = text.encode()
            info = tarfile.TarInfo('streamand-diag/' + name)
            info.size, info.mtime = len(data), int(time.time())
            t.addfile(info, io.BytesIO(data))
    print('Written %s. It holds no keys or tokens, but logs show addresses and app names: '
          'read it before you share it.' % path)
