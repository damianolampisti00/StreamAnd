#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Generate Annex-B H.264 test streams for client/tools/h264probe.c."""
from fractions import Fraction
import os
import sys

import av
from PIL import Image, ImageDraw


def draw_frame(w, h, idx):
    img = Image.new('RGB', (w, h), (18, 22, 32))
    d = ImageDraw.Draw(img)
    # High-contrast moving vertical bar and checker strips so de-tiling errors pop out.
    bar_w = 72
    x = (idx * 17) % (w - bar_w)
    colors = [(235, 64, 52), (52, 199, 89), (0, 122, 255), (255, 204, 0)]
    d.rectangle((x, 0, x + bar_w, h), fill=colors[(idx // 10) % len(colors)])
    for gy in range(0, h, 64):
        d.line((0, gy, w, gy), fill=(80, 90, 110), width=1)
    for gx in range(0, w, 64):
        d.line((gx, 0, gx, h), fill=(80, 90, 110), width=1)
    d.rectangle((4, 4, w - 5, h - 5), outline=(255, 255, 255), width=3)
    y = (idx * 11) % max(1, h - 48)
    d.rectangle((w // 2 - 48, y, w // 2 + 48, y + 48), fill=(255, 255, 255))
    return img


def encode_segment(w, h, count, profile, start_idx=0, fps=30, bitrate=2000000):
    ctx = av.CodecContext.create('libx264', 'w')
    ctx.width = w
    ctx.height = h
    ctx.pix_fmt = 'yuv420p'
    ctx.time_base = Fraction(1, fps)
    ctx.bit_rate = bitrate
    ctx.gop_size = 30
    ctx.max_b_frames = 0
    ctx.options = {
        'profile': profile,
        'tune': 'zerolatency',
        'bf': '0',
        'x264-params': 'repeat-headers=1:annexb=1:sliced-threads=0:slices=1',
    }
    ctx.open()
    out = bytearray()
    for i in range(count):
        frame = av.VideoFrame.from_image(draw_frame(w, h, start_idx + i))
        frame = frame.reformat(format='yuv420p')
        frame.pts = i
        for pkt in ctx.encode(frame):
            out.extend(bytes(pkt))
    for pkt in ctx.encode(None):
        out.extend(bytes(pkt))
    return bytes(out)


def count_aus(data):
    n = len(data)
    i = 0
    have = False
    started = False
    aus = 0
    while i + 3 < n:
        if data[i] == 0 and data[i + 1] == 0 and data[i + 2] == 1:
            t = data[i + 3] & 31
            if not started:
                started = True
            elif have and t in (1, 5, 6, 7, 8, 9):
                aus += 1
                have = False
            if t in (1, 5):
                have = True
            i += 3
        else:
            i += 1
    if started:
        aus += 1
    return aus


def write_stream(out_dir, name, data):
    path = os.path.join(out_dir, name)
    with open(path, 'wb') as f:
        f.write(data)
    assert data[:4] == b'\x00\x00\x00\x01' or data[:3] == b'\x00\x00\x01', f'{name} is not Annex-B'
    print(f'{name}: {len(data)} bytes, {count_aus(data)} AUs -> {path}')


def main():
    out_dir = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
        os.path.dirname(os.path.abspath(__file__)), '..', 'out', 'probe'
    )
    os.makedirs(out_dir, exist_ok=True)
    write_stream(out_dir, 'probe_720_baseline.h264', encode_segment(720, 720, 90, 'baseline'))
    write_stream(out_dir, 'probe_720_high.h264', encode_segment(720, 720, 90, 'high'))
    reconfig = (
        encode_segment(720, 720, 30, 'baseline', start_idx=0)
        + encode_segment(720, 718, 30, 'baseline', start_idx=30)
        + encode_segment(720, 720, 30, 'baseline', start_idx=60)
    )
    write_stream(out_dir, 'probe_720_reconfig.h264', reconfig)


if __name__ == '__main__':
    main()
