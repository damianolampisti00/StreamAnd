# SPDX-License-Identifier: GPL-3.0-or-later
"""Session settings and their restore, on a fake device behind adb()."""
import os
import subprocess

import pytest

from streamand import android


class FakeDevice:
    """what adb shell settings / wm / media volume would see"""

    def __init__(self):
        self.settings = {('system', 'font_scale'): '1.15', ('secure', 'show_ime_with_hard_keyboard'): '1',
                         ('global', 'window_animation_scale'): '1.0'}
        self.wm = {'size': None, 'density': '280'}  # the user's own density override
        self.physical = {'size': '1200x2000', 'density': '320'}
        self.volume = 7
        self.online = True
        self.calls = []

    def _run_one(self, parts):
        if parts[:1] == ['settings']:
            op, key = parts[1], (parts[2], parts[3])
            if op == 'get':
                return (self.settings.get(key) or 'null') + '\n'
            if op == 'put':
                self.settings[key] = parts[4]
            elif op == 'delete':
                self.settings.pop(key, None)
            return ''
        if parts[:1] == ['wm']:
            what = parts[1]
            if len(parts) == 2:
                out = 'Physical %s: %s\n' % (what, self.physical[what])
                if self.wm[what]:
                    out += 'Override %s: %s\n' % (what, self.wm[what])
                return out
            self.wm[what] = None if parts[2] == 'reset' else parts[2]
            return ''
        if parts[:2] == ['media', 'volume']:
            if '--get' in parts:
                return '[v] volume is %d in range [0..15]\n' % self.volume
            self.volume = int(parts[-1])
        return ''

    def __call__(self, *a, timeout=30):
        def ok(out=''):
            return subprocess.CompletedProcess(a, 0, out, '')
        self.calls.append(a)
        if not self.online:
            return subprocess.CompletedProcess(a, -1, '', 'adb failed')
        a = list(a)
        if a == ['devices']:
            return ok('List of devices attached\nSER1\tdevice\n')
        if len(a) == 2 and a[0] == 'shell' and '\n' in a[1]:
            out = []
            for line in a[1].splitlines():
                line = line.strip()
                if not line:
                    continue
                if line.startswith('echo "S:') and '$(settings get ' in line:
                    inner = line[len('echo "S:'):-1]
                    k, cmd = inner.split('=$(', 1)
                    parts = cmd[:-1].split()
                    out.append('S:%s=%s\n' % (k, self._run_one(parts).strip()))
                elif line.startswith('echo "W:'):
                    out.append(line[len('echo "'):-1] + '\n')
                else:
                    out.append(self._run_one(line.split()))
            return ok(''.join(out))
        if a[:1] == ['shell']:
            return ok(self._run_one(a[1:]))
        return ok()


@pytest.fixture
def dev(monkeypatch):
    d = FakeDevice()
    monkeypatch.setattr(android, 'adb', d)
    for path in (android.STATE, android.VOLUME_STATE):
        if os.path.exists(path):
            os.unlink(path)
    return d


def session(dev):
    before = (dict(dev.settings), dict(dev.wm))
    android.Device(720, 200, 30, 8000000, 1.3, True).setup_display()
    assert dev.wm == {'size': '720x720', 'density': '200'}
    assert dev.settings[('system', 'font_scale')] == '1.3'
    return before


def test_restore_puts_back_values_and_user_override(dev):
    settings, wm = session(dev)
    assert android.restore_display()
    assert dev.settings == settings  # unset ones deleted again, not left at "0"
    assert dev.wm == wm              # density 280 back, not "reset" to 320
    assert not os.path.exists(android.STATE)


def test_device_away_keeps_state_until_it_is_back(dev):
    settings, wm = session(dev)
    dev.online = False  # USB pulled
    assert not android.restore_display()
    assert os.path.exists(android.STATE)
    dev.online = True
    assert android.restore_display()
    assert (dev.settings, dev.wm) == (settings, wm)


def test_unrestored_state_blocks_a_new_session(dev):
    session(dev)
    dev.online = False
    with pytest.raises(RuntimeError):
        android.Device(720, 200, 30, 8000000, 1.3, True).setup_display()


def test_app_switch_keeps_the_display_and_the_originals(dev):
    settings, wm = dev.settings.copy(), dict(dev.wm)
    first = android.Device(720, 200, 30, 8000000, 1.3, True)
    first.setup_display()
    assert first.stop(restore=False)
    assert dev.wm == {'size': '720x720', 'density': '200'}  # not back to the device's own size
    android.Device(720, 240, 30, 8000000, 1.0, True, kept=True).setup_display()
    assert dev.wm == {'size': '720x720', 'density': '240'}
    assert android.restore_display()
    assert (dev.settings, dev.wm) == (settings, wm)  # the originals, not the first app's


def test_volume(dev):
    android.save_state(android.VOLUME_STATE, {'volume': 7, 'serial': None})
    dev.volume = 0
    dev.online = False
    assert not android.restore_volume()
    dev.online = True
    assert android.restore_volume() and dev.volume == 7
    assert not os.path.exists(android.VOLUME_STATE)


def test_old_volume_file(dev):
    os.makedirs(os.path.dirname(android.VOLUME_STATE), exist_ok=True)
    with open(android.VOLUME_STATE, 'w') as f:
        f.write('5')
    assert android.restore_volume() and dev.volume == 5


def test_pick_device(dev):
    assert android.pick_device() == 'SER1'
    with pytest.raises(RuntimeError):
        android.pick_device('OTHER')


def test_setup_display_batches_adb_calls(dev):
    android.Device(720, 272, 60, 2000000, 1.15, True).setup_display()
    assert len(dev.calls) == 2  # 1 batched read + 1 batched write
    dev.calls.clear()
    android.Device(720, 272, 60, 2000000, 1.15, True, kept=True).setup_display()
    assert len(dev.calls) == 1  # 1 batched write only


def test_service_ensure_hot_switches_without_restarting_device(dev):
    import argparse
    import threading

    class FakeDev:
        def __init__(self):
            self.dpi = 272
            self.font_scale = 1.15
            self.started = []
            self.stopped = 0

        def start_app(self, pkg, restart=False):
            self.started.append((pkg, restart))

        def stop(self, restore=True):
            self.stopped += 1
            return False

    class FakeStream:
        def __init__(self):
            self.app = 'com.app.a'
            self.title = 'App A'
            self.audio = True
            self.dead = threading.Event()
            self.cv = threading.Condition()

    args = argparse.Namespace(apps='', app=None, serial=None, size=720, dpi=272, fps=60,
                              bitrate=2000000, quality=80, font_scale=1.15,
                              no_immersive=False, no_h264=False, no_hw_keyboard=False,
                              keep_screen_on=False, idle=300)
    profiles = {
        'a': {'app': 'com.app.a', 'title': 'App A', 'dpi': 272, 'font_scale': 1.15,
              'restart': False, 'keep_app': False, 'audio': True, 'notify': False},
        'b': {'app': 'com.app.b', 'title': 'App B', 'dpi': 272, 'font_scale': 1.15,
              'restart': False, 'keep_app': False, 'audio': True, 'notify': False},
    }
    svc = android.Service(args, profiles, 'a')
    svc.dev = FakeDev()
    svc.stream = FakeStream()
    svc.audio = object()
    svc.prof = 'a'
    svc.prof_p = profiles['a']

    got = svc.ensure('b')
    assert got is svc.stream
    assert svc.dev.stopped == 0
    assert svc.dev.started == [('com.app.b', False)]
    assert svc.stream.app == 'com.app.b'
    assert svc.stream.title == 'App B'
    assert svc.prof == 'b'
    svc.stream.dead.set()
