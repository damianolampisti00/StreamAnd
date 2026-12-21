# SPDX-License-Identifier: GPL-3.0-or-later
"""scrcpy device message parsing, UTF-8 truncation, and clipboard echo suppression."""
import io
import struct
import threading

import pytest

from streamand.android import (
    CLIPBOARD,
    DEVICE_MSG_ACK_CLIPBOARD,
    DEVICE_MSG_CLIPBOARD,
    DEVICE_MSG_MAX_CLIPBOARD,
    DEVICE_MSG_UHID_OUTPUT,
    Stream,
    read_device_message,
    utf8_truncate,
)


def reader_for(data):
    buf = io.BytesIO(data)

    def read_fn(n):
        out = buf.read(n)
        if len(out) != n:
            raise EOFError
        return out

    return read_fn


def test_read_device_messages():
    text = 'ciao €'.encode('utf-8')
    raw = struct.pack('>BI', DEVICE_MSG_CLIPBOARD, len(text)) + text
    assert read_device_message(reader_for(raw)) == ('clipboard', 'ciao €')

    ack = struct.pack('>BQ', DEVICE_MSG_ACK_CLIPBOARD, 42)
    assert read_device_message(reader_for(ack)) == ('ack_clipboard', 42)

    uhid = struct.pack('>BHH', DEVICE_MSG_UHID_OUTPUT, 7, 3) + b'\x01\x02\x03'
    assert read_device_message(reader_for(uhid)) == ('uhid', 7, b'\x01\x02\x03')

    with pytest.raises(ValueError):
        read_device_message(reader_for(struct.pack('>B', 99)))

    with pytest.raises(ValueError):
        read_device_message(reader_for(struct.pack('>BI', DEVICE_MSG_CLIPBOARD, DEVICE_MSG_MAX_CLIPBOARD + 1)))


def test_utf8_truncate_keeps_whole_characters():
    data = 'ab€cd'.encode('utf-8')  # b'ab\xe2\x82\xaccd'
    assert utf8_truncate(data, 10) == data
    assert utf8_truncate(data, 5) == 'ab€'.encode('utf-8')
    assert utf8_truncate(data, 4) == b'ab'
    assert utf8_truncate(data, 3) == b'ab'
    assert utf8_truncate(data, 2) == b'ab'


def test_on_device_clipboard_forwards_and_suppresses_echo():
    sent = []
    s = object.__new__(Stream)
    s.clip_lock = threading.Lock()
    s.last_clipboard = None
    s.send_phone = lambda typ, payload: (sent.append((typ, payload)), True)[1]

    s.on_device_clipboard('123456')
    s.on_device_clipboard('123456')  # echo / duplicate suppressed
    s.on_device_clipboard('')
    assert sent == [(CLIPBOARD, b'123456')]

    # simulate phone -> device update; echo back must be suppressed
    s.last_clipboard = b'from-phone'
    s.on_device_clipboard('from-phone')
    assert sent == [(CLIPBOARD, b'123456')]
    s.on_device_clipboard('new-from-android')
    assert sent == [(CLIPBOARD, b'123456'), (CLIPBOARD, b'new-from-android')]
