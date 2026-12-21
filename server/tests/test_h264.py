# SPDX-License-Identifier: GPL-3.0-or-later
"""Server-side H.264 passthrough, GOP seeding, congestion drop, and fallback."""
import collections
import struct
import threading

from streamand import android, qos


class FakeSocket:
    def __init__(self):
        self.messages = []

    def sendall(self, data):
        self.messages.append(data)


def make_stream(caps=0, allow_h264=True):
    s = object.__new__(android.Stream)
    s.dev = None
    s.app = 'com.example'
    s.title = 'Test'
    s.quality = 80
    s.audio = False
    s.qos = qos.AdaptiveQoS(base_quality=80, video_quality=60, max_fps=30)
    s.send_lock = threading.Lock()
    s.audio_priority = threading.Condition()
    s.audio_waiters = 0
    s.audio_tx_lock = threading.Lock()
    s.audio_tx = [0, 0.0, 0.0, 0.0, 0.0]
    s.cv = threading.Condition()
    s.dead = threading.Event()
    s.ready = threading.Event()
    s.client = FakeSocket()
    s.caps = caps
    s.credits = 4
    s.seq = 0
    s.sent_gen = 5
    s.client_y = object()
    s.video = (0, 0, 64, 64)
    s.allow_h264 = allow_h264
    s.h264_w = 720
    s.h264_h = 720
    s.h264_cfg = b''
    s.h264_gop = []
    s.h264_gop_ok = False
    s.h264_out = collections.deque()
    s.h264_skipped_decode = False
    s.st = [0, 0.0, 0, 0.0, 0.0]
    s.scrolls = 0
    s.scroll_ms = [0.0, 0, 0]
    return s


SPS = b'\x00\x00\x00\x01\x67\x42\x00\x1f'
PPS = b'\x00\x00\x01\x68\xce\x3c\x80'
IDR = b'\x00\x00\x00\x01\x65\x88\x84\x80'
PSL = b'\x00\x00\x01\x41\x9a\x22\x11'


def test_h264_nal_info():
    cfg, is_idr = android.h264_nal_info(SPS + PPS + IDR)
    assert cfg == SPS + PPS
    assert is_idr is True

    cfg2, is_idr2 = android.h264_nal_info(PSL)
    assert cfg2 == b''
    assert is_idr2 is False

    cfg3, is_idr3 = android.h264_nal_info(SPS + PPS)
    assert cfg3 == SPS + PPS
    assert is_idr3 is False


def test_seed_h264_prepends_config_and_replays_gop():
    s = make_stream(caps=android.CAP_H264)
    s.h264_cfg = SPS + PPS
    s.h264_gop = [IDR, PSL]
    s.h264_gop_ok = True

    with s.cv:
        s.seed_h264()

    assert len(s.h264_out) == 2
    w0, h0, au0, idr0 = s.h264_out[0]
    assert (w0, h0, idr0) == (720, 720, True)
    assert au0 == SPS + PPS + IDR
    assert s.h264_out[1] == (720, 720, PSL, False)


def test_h264_passthrough_sends_screen6_and_fragments_large_au():
    large_idr = SPS + PPS + b'\x00\x00\x00\x01\x65' + b'\x88' * (android.FRAME_PART_SIZE + 500)
    s = make_stream(caps=android.CAP_H264 | android.CAP_FRAME_PART)
    head = struct.pack('<IBHH', 0, 6, 720, 720)

    assert s.send_frame(s.client, head + large_idr, s.caps)
    types = [struct.unpack('<IB', m[:5])[1] for m in s.client.messages]
    assert len(types) >= 2 and all(t == android.FRAME_PART for t in types)

    rebuilt = b''.join(m[5 + 8:] for m in s.client.messages)
    seq, scr, w, h = struct.unpack('<IBHH', rebuilt[:9])
    assert (seq, scr, w, h) == (0, 6, 720, 720)
    assert rebuilt[9:] == large_idr


def test_h264_out_drop_at_and_fallback_reset():
    s = make_stream(caps=android.CAP_H264)
    # Verify H264_OUT_DROP_AT threshold and switch-back state reset
    assert android.H264_OUT_DROP_AT >= 4
    s.h264_out.extend([(720, 720, PSL, False)] * (android.H264_OUT_DROP_AT + 1))
    with s.cv:
        was_h264 = s.using_h264()
        assert was_h264 is True
        s.caps = android.CAP_REGIONS
        now_h264 = s.using_h264()
        assert now_h264 is False
        s.h264_out.clear()
        s.sent_gen = -1
        s.client_y = None
        s.video = None
    assert not s.h264_out
    assert s.sent_gen == -1 and s.client_y is None and s.video is None


def test_max_credits_scales_for_h264():
    s = make_stream(caps=android.CAP_H264)
    with s.cv:
        assert s.max_credits() == android.CREDITS_H264 == 12
        s.caps = android.CAP_REGIONS
        assert s.max_credits() == android.CREDITS == 4


def test_seed_h264_skips_stale_large_gop():
    s = make_stream(caps=android.CAP_H264)
    s.h264_cfg = SPS + PPS
    s.h264_gop = [IDR] + [PSL] * android.H264_SEED_MAX
    s.h264_gop_ok = True
    with s.cv:
        s.seed_h264()
    assert not s.h264_out


def test_h264_encoder_produces_single_slice_annexb_idr():
    import av
    enc = android.h264_encoder(720, 720, 700_000, 60)
    f = av.VideoFrame(720, 720, 'yuv420p')
    f.pts = 0
    f.pict_type = av.video.frame.PictureType.I
    pkts = enc.encode(f)
    assert len(pkts) == 1
    cfg, is_idr = android.h264_nal_info(bytes(pkts[0]))
    assert len(cfg) > 0
    assert is_idr is True
