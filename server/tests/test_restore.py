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

    def __call__(self, *a, timeout=30):
        def ok(out=''):
            return subprocess.CompletedProcess(a, 0, out, '')
        if not self.online:
            return subprocess.CompletedProcess(a, -1, '', 'adb failed')
        a = list(a)
        if a == ['devices']:
            return ok('List of devices attached\nSER1\tdevice\n')
        if a[:2] == ['shell', 'settings']:
            op, key = a[2], (a[3], a[4])
            if op == 'get':
                return ok((self.settings.get(key) or 'null') + '\n')
            if op == 'put':
                self.settings[key] = a[5]
            elif op == 'delete':
                self.settings.pop(key, None)
            return ok()
        if a[:2] == ['shell', 'wm']:
            what = a[2]
            if len(a) == 3:
                out = 'Physical %s: %s\n' % (what, self.physical[what])
                if self.wm[what]:
                    out += 'Override %s: %s\n' % (what, self.wm[what])
                return ok(out)
            self.wm[what] = None if a[3] == 'reset' else a[3]
            return ok()
        if a[:3] == ['shell', 'media', 'volume']:
            if '--get' in a:
                return ok('[v] volume is %d in range [0..15]\n' % self.volume)
            self.volume = int(a[-1])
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
