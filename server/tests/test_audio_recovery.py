# SPDX-License-Identifier: GPL-3.0-or-later
"""sndcpy auto-restart inside Stream.audio_loop."""
import threading

from streamand import android


class FakeCap:
    def __init__(self, stream):
        self.stream = stream
        self.stops = []
        self.starts = 0
        self.calls = 0

    def start(self):
        self.starts += 1

    def stop(self, restore_vol=True):
        self.stops.append(restore_vol)

    def chunks(self):
        self.calls += 1
        pcm = b'\x01\x00' * (android.AUDIO_CHUNK // 2)
        if self.calls == 1:
            yield pcm
            raise EOFError('sndcpy died')
        yield pcm
        self.stream.dead.set()


def test_audio_loop_restarts_sndcpy_without_restoring_volume(monkeypatch):
    sent = []
    restarted = []
    s = object.__new__(android.Stream)
    s.cv = threading.Condition()
    s.dead = threading.Event()
    s.client = object()
    s.caps = 0
    s.remote = False
    s.audio_tx_lock = threading.Lock()
    s.audio_tx = [0, 0.0, 0.0, 0.0, 0.0]
    s.send_to = lambda c, typ, payload: (sent.append((typ, len(payload))), True)[1]

    cap = FakeCap(s)
    orig_wait = s.dead.wait
    monkeypatch.setattr(s.dead, 'wait', lambda _timeout: s.dead.is_set())
    try:
        s.audio_loop(cap, on_restarted=lambda: restarted.append(True))
    finally:
        s.dead.wait = orig_wait

    assert cap.stops == [False]
    assert cap.starts == 1
    assert restarted == [True]
    assert len(sent) == 2


def test_audio_loop_uses_quick_restart_first(monkeypatch):
    calls = []

    class QuickCap(FakeCap):
        def start(self, quick=False):
            calls.append(('start', quick))

        def restart(self):
            calls.append(('restart', True))

    s = object.__new__(android.Stream)
    s.cv = threading.Condition()
    s.dead = threading.Event()
    s.client = object()
    s.caps = 0
    s.remote = False
    s.audio_tx_lock = threading.Lock()
    s.audio_tx = [0, 0.0, 0.0, 0.0, 0.0]
    s.send_to = lambda c, typ, payload: True

    cap = QuickCap(s)
    orig_wait = s.dead.wait
    monkeypatch.setattr(s.dead, 'wait', lambda _timeout: s.dead.is_set())
    try:
        s.audio_loop(cap)
    finally:
        s.dead.wait = orig_wait

    assert calls == [('restart', True)]
