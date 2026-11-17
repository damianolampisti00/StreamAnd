# SPDX-License-Identifier: GPL-3.0-or-later
"""The apps on the Android device and the profiles made from them.

The list (with the names users see) comes from scrcpy-server's list_apps,
which asks Android's package manager on the device: about 3 s. Profiles live
in profiles.json; the Android service reloads it when it changes, so adding
an app from a phone or with `streamand apps add` needs no restart.
"""
import json
import os
import re
import threading
import time

from .config import DEPS, PROFILES, log

LIST_JAR = '/data/local/tmp/streamand-list.jar'
# Keep the app's process and task between sessions so reconnects do not
# relaunch it. Users can opt into a clean restart or closing it in profiles.json.
NEW_PROFILE = {'dpi': 272, 'font_scale': 1.15, 'restart': False, 'keep_app': True, 'audio': True, 'notify': True}
_cache = {'at': 0.0, 'apps': None}
_lock = threading.Lock()


def installed(adb, max_age=60):
    """[{"package", "title", "system"}] of the apps with a launcher icon, user
    apps first; cached for max_age s"""
    from .android import SCRCPY_SERVER, SCRCPY_VERSION
    with _lock:
        if _cache['apps'] is not None and time.monotonic() - _cache['at'] < max_age:
            return _cache['apps']
        r = adb('push', SCRCPY_SERVER, LIST_JAR, timeout=60)
        if r.returncode:
            raise RuntimeError('push: ' + (r.stderr or r.stdout).strip())
        r = adb('shell', 'CLASSPATH=' + LIST_JAR, 'app_process', '/', 'com.genymobile.scrcpy.Server',
                SCRCPY_VERSION, 'list_apps=true', 'log_level=info', timeout=60)
        apps = parse(r.stdout)
        if not apps:
            raise RuntimeError('no apps listed: ' + (r.stdout + r.stderr).strip()[-200:])
        _cache.update(at=time.monotonic(), apps=apps)
        return apps


def parse(out):
    """scrcpy-server's list: " * Label   package" (system) / " - Label   package" (user)"""
    apps = []
    for line in out.splitlines():
        m = re.match(r'^ ([*-]) (.+?)\s{2,}(\S+)\s*$', line)
        if m:
            apps.append({'package': m.group(3), 'title': m.group(2).strip(), 'system': m.group(1) == '*'})
    apps.sort(key=lambda a: (a['system'], a['title'].lower()))
    return apps


def load():
    try:
        with open(PROFILES) as f:
            return json.load(f)
    except FileNotFoundError:
        return {}


def save(profiles):
    os.makedirs(os.path.dirname(PROFILES), exist_ok=True)
    with open(PROFILES + '.tmp', 'w') as f:
        json.dump(profiles, f, indent=2, ensure_ascii=False)
        f.write('\n')
    os.replace(PROFILES + '.tmp', PROFILES)


def slug(title, taken):
    base = re.sub(r'[^a-z0-9]+', '-', title.lower()).strip('-')[:24] or 'app'
    name, n = base, 1
    while name in taken:
        n += 1
        name = '%s-%d' % (base, n)
    return name


def add(package, title, **options):
    """a profile for package; returns its name (the existing one if there is one)"""
    profiles = load()
    for name, p in profiles.items():
        if p.get('app') == package:
            return name
    name = slug(title or package.rsplit('.', 1)[-1], profiles)
    profiles[name] = dict({'app': package, 'title': title or name}, **NEW_PROFILE)
    profiles[name].update(options)
    save(profiles)
    log('profile added:', name, package)
    return name


def remove(name):
    profiles = load()
    if profiles.pop(name, None) is None:
        return False
    save(profiles)
    log('profile removed:', name)
    return True
