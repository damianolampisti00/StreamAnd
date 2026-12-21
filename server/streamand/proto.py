# SPDX-License-Identifier: GPL-3.0-or-later
"""Wire protocol v1 (docs/protocol.md): one TCP stream, little-endian
messages `u32 len · u8 type · payload` (len counts the type byte too)."""
import io
import os
import socket
import struct
import time

from PIL import Image, ImageDraw, ImageFont

VERSION = 1

# server -> client
HELLO, FRAME, AUDIO, MODE = 1, 2, 3, 4
AUDIO_OPUS = 23
# client -> server
INPUT, ACK = 10, 11
KEY, NAV, ROUTE, QUIT, CLIPBOARD, AUTH, CAPS, REFRESH = 15, 16, 17, 18, 19, 20, 21, 22
# version 2 (TLS port): challenge authentication and pairing
AUTH2, CHALLENGE, PROOF = 24, 25, 26   # client -> hub, hub -> client, client -> hub
PAIR, PAIRED = 27, 28                  # client -> hub, hub -> client
# the notification channel (ROUTE "notify")
NOTIFY, NOTIFY_ACK, PING, PONG = 29, 30, 31, 32
# server -> client, after HELLO: the app profiles the phone can switch to
APPS = 33
# managing the profiles from a phone (keys that open every profile)
LIST_APPS, INSTALLED, ADD_APP, REMOVE_APP = 34, 35, 36, 37  # c->s, s->c, c->s, c->s
# files (docs/protocol.md, Files): the phone sends one to the device
# (BEGIN, DATA..., END), the server offers the device's downloads (OFFER;
# ACCEPT, then DATA..., END the other way)
FILE_BEGIN, FILE_DATA, FILE_END = 38, 39, 40       # c->s; DATA and END also s->c
FILE_OFFER, FILE_ACCEPT, FILE_RESULT = 41, 42, 43  # s->c, c->s, s->c
FILE_SAVED = 44  # c->s: a download is whole on the phone, the device may delete it
POWER = 45  # c->s: u8, 1 = the phone is in Battery Saving Mode
FILE_CHUNK = 32768  # at most this many bytes of a file in one FILE_DATA
# 12-14 (SCREEN, SPEED, RESUME) are reserved: used by other clients of the
# same protocol, never by the Android client

# CAPS flags
CAP_REGIONS = 1    # FRAME screen 3 (a region pasted on the picture)
CAP_HALF = 2       # FRAME screen 4 (a region at half size, scaled up by the phone)
CAP_COMPOSITE = 4  # FRAME screen 5 (a row move plus several regions)
CAP_ODD_MOVE = 8   # ... with an odd dy
CAP_OPUS = 16      # AUDIO_OPUS instead of PCM AUDIO
CAP_FILES = 32     # the phone takes FILE_OFFER (the device's downloads)
CAP_FRAME_PART = 64  # interleave audio between chunks of large FRAME messages
CAP_H264 = 128     # FRAME screen 6: one H.264 Annex-B access unit

# NAV
NAV_BACK, NAV_HOME, NAV_APP = 1, 2, 3
NAV_ZOOM_OUT, NAV_ZOOM_IN = 4, 5  # a two-finger pinch on the device

AUTH_MAGIC = b's3ds-auth1'  # protocol v1's name for it; kept for compatibility
AUTH2_MAGIC = b'streamand-auth2'
PAIR_MAGIC = b'streamand-pair1'


def pack(typ, payload=b''):
    return struct.pack('<IB', len(payload) + 1, typ) + payload


def hello(audio_rate=0, fps_x100=3000, title=''):
    return pack(HELLO, struct.pack('<HIH', VERSION, audio_rate, fps_x100) + title.encode())


# ------------------------------------------------------------------ notices

FONTS = ('/usr/share/fonts/noto/NotoSans-Regular.ttf',           # Arch
         '/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf',  # Debian, Ubuntu
         '/usr/share/fonts/TTF/DejaVuSans.ttf',
         '/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf')


def font(size):
    for path in [os.environ.get('STREAMAND_FONT', '')] + list(FONTS):
        if path and os.path.exists(path):
            return ImageFont.truetype(path, size)
    try:
        return ImageFont.load_default(size)
    except TypeError:  # Pillow < 10.1
        return ImageFont.load_default()


def close_gently(c, secs):
    """after a notice: stop writing and read until the phone goes or secs
    pass. Closing with unread bytes (ROUTE, CAPS...) sends a reset, and the
    phone may lose the notice."""
    try:
        c.shutdown(socket.SHUT_WR)
        end = time.monotonic() + secs
        while time.monotonic() < end:
            c.settimeout(max(end - time.monotonic(), 0.01))
            if not c.recv(4096):
                break
    except OSError:
        pass
    c.close()


def notice_bytes(title, lines, size=720):
    """HELLO and one frame with a message (no MODE: nothing to type)"""
    img = Image.new('RGB', (size, size), (18, 20, 27))
    d = ImageDraw.Draw(img)
    f = font(size // 20)
    step = size * 56 // 720
    y = size * 330 // 720 - step // 2 * len(lines)
    for line in lines:
        d.text((size // 2, y), line, font=f, fill=(236, 238, 242), anchor='mt')
        y += step
    out = io.BytesIO()
    img.save(out, 'JPEG', quality=85)
    return hello(0, 3000, title) + pack(FRAME, struct.pack('<IBHH', 0, 2, size, size) + out.getvalue())


def notice(c, title, lines, size=720):
    try:
        c.sendall(notice_bytes(title, lines, size))
    except OSError:
        pass
