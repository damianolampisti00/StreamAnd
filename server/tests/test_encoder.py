# SPDX-License-Identifier: GPL-3.0-or-later
"""The picture logic: changed regions, scroll search, the phone's row move."""
import random

import av
from PIL import Image, ImageChops

from streamand.android import AUDIO_RATE, apply_move, dirty_boxes, find_scroll, opus_encoder

W = H = 320


def noise(w, h, seed):
    rnd = random.Random(seed)
    return Image.frombytes('L', (w, h), bytes(rnd.randrange(256) for _ in range(w * h)))


def test_nothing_changed():
    a = noise(W, H, 1)
    assert dirty_boxes(a, a.copy()) is None


def test_one_block():
    ref = noise(W, H, 1)
    y = ref.copy()
    y.paste(noise(16, 16, 2), (32, 48))
    assert dirty_boxes(y, ref) == [(32, 48, 48, 64)]


def test_two_bands_stay_apart():
    ref = noise(W, H, 1)
    y = ref.copy()
    y.paste(noise(64, 16, 2), (0, 0))      # a header
    y.paste(noise(64, 16, 3), (0, H - 16))  # a footer
    assert dirty_boxes(y, ref) == [(0, 0, 64, 16), (0, H - 16, 64, H)]


def test_whole_picture():
    assert dirty_boxes(noise(W, H, 1), noise(W, H, 2)) == 'full'


def scrolled(ref, dy, seed=9):
    """the page moved up by -dy rows (dy < 0), new rows at the bottom"""
    y = Image.new('L', ref.size)
    y.paste(ref.crop((0, -dy, W, H)), (0, 0))
    y.paste(noise(W, -dy, seed), (0, H + dy))
    return y


def test_scroll_found_and_applied():
    ref = noise(W, H, 1)
    y = scrolled(ref, -37)
    m = find_scroll(y, ref)
    assert m is not None and m[2] == -37
    model = apply_move(ref, m)
    d0, d1, _ = m
    band = ImageChops.difference(y.crop((0, d0, W, d1)), model.crop((0, d0, W, d1)))
    assert band.getbbox() is None  # the moved rows are exactly the new picture


def test_even_only_without_odd_moves():
    ref = noise(W, H, 1)
    m = find_scroll(scrolled(ref, -38), ref, odd=False)
    assert m is not None and m[2] == -38


def test_no_scroll_when_middle_unchanged():
    ref = noise(W, H, 1)
    y = ref.copy()
    y.paste(noise(W, 16, 2), (0, 0))
    assert find_scroll(y, ref) is None


def test_opus_encoder_lowdelay():
    ctx = opus_encoder(128000)
    assert ctx.options['application'] == 'lowdelay'
    frame = av.AudioFrame(format='s16', layout='stereo', samples=960)
    frame.sample_rate = AUDIO_RATE
    frame.pts = 0
    frame.planes[0].update(bytes(960 * 4))
    packets = ctx.encode(frame)
    assert packets and all(bytes(p) for p in packets)
