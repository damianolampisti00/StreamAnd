# SPDX-License-Identifier: GPL-3.0-or-later
"""Large video messages can be split so audio writes can interleave."""
import struct
import threading
import time

from streamand.android import AUDIO_OPUS, CAP_FRAME_PART, FRAME_PART, FRAME_PART_SIZE, Stream


class Socket:
    def __init__(self):
        self.messages = []
        self.first_part = threading.Event()

    def sendall(self, data):
        self.messages.append(data)
        _, typ = struct.unpack('<IB', data[:5])
        if typ == FRAME_PART and not self.first_part.is_set():
            self.first_part.set()
            time.sleep(0.02)


def stream():
    s = object.__new__(Stream)
    s.send_lock = threading.Lock()
    s.audio_priority = threading.Condition()
    s.audio_waiters = 0
    s.audio_tx_lock = threading.Lock()
    s.audio_tx = [0, 0.0, 0.0, 0.0, 0.0]
    return s


def decode(message):
    size, typ = struct.unpack('<IB', message[:5])
    assert size == len(message) - 4
    return typ, message[5:]


def test_large_frame_parts_reconstruct_in_order():
    assert CAP_FRAME_PART == 64  # bit 32 is already CAP_FILES
    payload = bytes(range(256)) * 41
    c = Socket()

    assert stream().send_frame(c, payload, CAP_FRAME_PART)
    assert len(c.messages) == (len(payload) + FRAME_PART_SIZE - 1) // FRAME_PART_SIZE

    rebuilt = bytearray()
    for i, message in enumerate(c.messages):
        typ, body = decode(message)
        assert typ == FRAME_PART
        offset, total = struct.unpack('<II', body[:8])
        assert offset == len(rebuilt)
        assert total == len(payload)
        assert len(body) <= FRAME_PART_SIZE + 8
        rebuilt.extend(body[8:])
    assert rebuilt == payload


def test_old_client_gets_a_single_frame_message():
    payload = b'frame' * 2000
    c = Socket()

    assert stream().send_frame(c, payload, 0)
    assert len(c.messages) == 1
    assert decode(c.messages[0]) == (2, payload)


def test_small_frame_does_not_pay_fragment_overhead():
    payload = b'frame'
    c = Socket()

    assert stream().send_frame(c, payload, CAP_FRAME_PART)
    assert len(c.messages) == 1
    assert decode(c.messages[0]) == (2, payload)


def test_waiting_audio_is_sent_between_video_parts():
    s, c = stream(), Socket()
    payload = bytes(range(256)) * 41

    def send_audio():
        assert c.first_part.wait(1)
        assert s.send_to(c, AUDIO_OPUS, b'audio')

    worker = threading.Thread(target=send_audio)
    worker.start()
    assert s.send_frame(c, payload, CAP_FRAME_PART)
    worker.join(1)
    assert not worker.is_alive()
    types = [decode(message)[0] for message in c.messages]
    assert types[0] == FRAME_PART and types[1] == AUDIO_OPUS and types[2] == FRAME_PART
