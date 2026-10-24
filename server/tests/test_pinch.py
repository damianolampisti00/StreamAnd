# SPDX-License-Identifier: GPL-3.0-or-later
"""Alt+Z / Alt+X: the two-finger pinch sent to scrcpy."""
import struct

from streamand import android


def pinch(zoom_in):
    dev = android.Device(720, 200, 30, 4000000, 1.3, True)
    dev.w = dev.h = 720
    sent = []
    dev.send = sent.append
    dev.pinch(zoom_in)
    # INJECT_TOUCH_EVENT: type, action, pointer, x, y, w, h, pressure, buttons
    return [struct.unpack('>BBqiiHHHii', m)[1:5] for m in sent]


def spread(events, step):
    xs = {p: x for a, p, x, y in events[:step]}
    return abs(xs[android.PINCH_FINGERS[1]] - xs[android.PINCH_FINGERS[0]])


def test_zoom_in_moves_the_fingers_apart():
    ev = pinch(True)
    assert [a for a, *_ in ev[:2]] == [0, 0] and [a for a, *_ in ev[-2:]] == [1, 1]
    assert {p for _, p, _, _ in ev} == set(android.PINCH_FINGERS)
    assert spread(ev, 2) < spread(ev, len(ev))
    assert all(y == 360 for *_, y in ev)


def test_zoom_out_moves_them_together():
    ev = pinch(False)
    assert spread(ev, 2) > spread(ev, len(ev))
    assert all(0 <= x < 720 for _, _, x, _ in ev)
