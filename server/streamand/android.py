# SPDX-License-Identifier: GPL-3.0-or-later
"""streamand android: streams an Android app from a real device to the
BlackBerry 10 client.

Runs as its own service (streamand-android.service): the phone app connects
to the hub and sends ROUTE "android", and the hub hands its socket over with
SCM_RIGHTS. The device
session starts when a phone arrives and stops after --idle seconds without
one, restoring the device's settings. It drives scrcpy-server 4.1 through adb
(forward tunnel): H.264 from the video socket is decoded with PyAV and sent to
the phone as JPEG FRAMEs (screen 2) only when the picture changes; touch and
keys from the phone become Android touch, key and text events on the control
socket.

The main display is captured, not a new virtual one: on Android 10 only the
main display capture is "secure", and apps with FLAG_SECURE (banking apps) are
black on a virtual display. During the session the display is set to
SIZExSIZE with `wm size` / `wm density` (restored on exit) and the device's
own panel is switched off.

Apps are profiles in profiles.json (package, title, density, text size, restart,
audio...). ROUTE "android" gets --default, "android:<profile>" that profile.
One device, one session: a phone asking for another app ends the running
session first. Profiles with audio start sndcpy on the device (Android 10
AudioPlaybackCapture, consent pre-approved with appops) and forward its
48 kHz PCM as AUDIO messages, except while it is digital silence.

Protocol: docs/protocol.md.
Test without the hub: --listen 3980 (plain TCP on 127.0.0.1, no AUTH).
"""
import argparse
import collections
from fractions import Fraction
import functools
import io
import json
import os
import random
import re
import shutil
import signal
import socket
import struct
import subprocess
import threading
import time

import av
from PIL import Image, ImageChops, ImageStat

from . import apps, files, notify, proto, qos
from .config import ANDROID_SOCK, DEPS, DEVICE_STATE, PROFILES, VOLUME_STATE, log, text

# scrcpy-server must be exactly this version: its protocol is internal and
# changes between releases (deps.py pins it by SHA-256)
SCRCPY_VERSION = '4.1'
ADB = os.environ.get('STREAMAND_ADB') or shutil.which('adb') or 'adb'
SCRCPY_SERVER = os.environ.get('STREAMAND_SCRCPY_SERVER') or os.path.join(DEPS, 'scrcpy-server-v' + SCRCPY_VERSION)
DEVICE_JAR = '/data/local/tmp/streamand-scrcpy-server.jar'

CREDITS = 4  # FRAMEs in flight without ACK
CREDITS_H264 = 12  # H.264 AUs in flight without ACK (60 fps x 200 ms jitter tolerance)
PHONE_SILENCE = 10  # s without any message: the phone is gone (keepalive every 2 s)

# per-profile keys and their defaults (the command line fills in the rest)
PROFILE_KEYS = ('app', 'title', 'dpi', 'font_scale', 'restart', 'keep_app', 'audio', 'notify')

SNDCPY = 'com.rom1v.sndcpy'  # github.com/rom1v/sndcpy v1.1 (installed by the service when missing)
SNDCPY_APK = os.environ.get('STREAMAND_SNDCPY_APK') or os.path.join(DEPS, 'sndcpy.apk')
AUDIO_RATE = 48000
AUDIO_CHUNK = 960 * 4  # 20 ms of s16 stereo
SILENCE_GATE = 0.5     # s of digital silence after which AUDIO stops (the Wi-Fi rests)
# capture happens before the volume: the device's own speaker is muted for
# the session; its volume waits in VOLUME_STATE until restored


# device settings changed for the session; their old values are kept in
# STATE until restored, so a crashed run is undone by the next one
STATE = DEVICE_STATE
SETTINGS = (('system', 'font_scale'), ('global', 'policy_control'), ('secure', 'show_ime_with_hard_keyboard'),
            ('global', 'window_animation_scale'), ('global', 'transition_animation_scale'),
            ('global', 'animator_duration_scale'))
ANIMATIONS = SETTINGS[3:]  # set to 0 for the session: every animation frame is a full JPEG

# After every real change the encoder sends 100-300 ms of refinement frames
# (luma moves by 3-54 levels, no pixel by more than 64; measured on a banking
# app: 45% of the frames that differed). Each was a full JPEG. Such a
# "minor" frame now waits instead, newer ones replace it, and only the last
# (sharpest) one goes out once the picture has been still for SETTLE s.
# With nothing else moving, that app also got ~0.2 minor frames/s of codec
# churn (58 KB each): away from a real change a minor frame only goes out if
# some 16x16 block moved by more than VISIBLE on average (a highlight, a
# toggle), not for noise scattered along the edges.
MINOR = 64
SETTLE = 0.25
VISIBLE = 8.0

# a plain boot keyboard: with a "physical" keyboard attached Android hides
# its on-screen one (text still arrives as injected key events)
HID_KEYBOARD = bytes.fromhex(
    '05010906a101050719e029e71500250175019508810295017508810195057501'
    '050819012905910295017503910195067508150025650507190029658100c0')

# BB10 key symbols (sys/keycodes.h) -> Android key codes
KEYMAP = {0xF008: 67, 0xF00D: 66, 0xF0FF: 112, 0xF009: 61,  # DEL ENTER FORWARD_DEL TAB
          0xF051: 21, 0xF052: 19, 0xF053: 22, 0xF054: 20, 0xF01B: 111}  # arrows, ESCAPE
NAV_BACK, NAV_HOME, NAV_APP = 1, 2, 3
# ROUTE "android:-": the lobby on purpose (the phone app starts there and
# offers the list), no app started
LOBBY = '-'

# Android's landscape requests (setRequestedOrientation): LANDSCAPE,
# SENSOR_LANDSCAPE, REVERSE_LANDSCAPE, USER_LANDSCAPE. See follow_orientation.
LANDSCAPE = (0, 6, 8, 11)

PINCH_FINGERS = (0x5A00, 0x5A01)  # scrcpy pointer ids of the two pinch fingers (the phone's is -2)
QUIT = 18  # client -> server: the app was closed, end the device session
CLIPBOARD = 19  # client <-> server: clipboard text (UTF-8)
CLIPBOARD_MAX = 4000
DEVICE_MSG_CLIPBOARD, DEVICE_MSG_ACK_CLIPBOARD, DEVICE_MSG_UHID_OUTPUT = 0, 1, 2
DEVICE_MSG_MAX_CLIPBOARD = 1 << 18
CAPS = 21       # client -> server: u32 flags
REFRESH = 22    # client -> server: a partial frame did not apply, send a whole one
CAP_REGIONS = 1  # FRAME screen 3 (a region pasted on the picture) is understood
CAP_HALF = 2     # FRAME screen 4 (a region at half size, scaled up by the phone) too
CAP_COMPOSITE = 4  # FRAME screen 5 (a row move plus several regions) too
CAP_ODD_MOVE = 8   # ... with an odd dy (before: even only)
CAP_OPUS = 16      # AUDIO_OPUS instead of PCM AUDIO
CAP_FRAME_PART = 64  # interleave audio between chunks of large FRAME messages
CAP_H264 = 128       # FRAME screen 6: one H.264 Annex-B access unit
FRAME_PART = 24
FRAME_PART_SIZE = 4096  # ~22 ms at 1.5 Mbit/s, so audio need not queue behind a full JPEG
H264_GOP_MAX = 150
H264_OUT_DROP_AT = 24
H264_SEED_MAX = 45
AUDIO_OPUS = 23    # server -> client: u32 seq, one Opus packet (20 ms, 48 kHz stereo)
# PCM is 1.5 Mbit/s; Opus at these rates ~150 / ~120 kbit/s, <0.5 ms to
# encode a packet on the server. Through the tunnel (mobile data) less.
OPUS_RATE_LAN, OPUS_RATE_REMOTE = 128000, 96000

# Scrolling: when much of the picture changed, look for a vertical move of
# what the phone shows (rows of it, shifted by dy, match the new picture);
# the phone then moves those rows itself and gets only what is still
# different (the strip that came into view). Used when it saves at least
# SCROLL_GAIN of the area to send.
SCROLL_TRY = 0.3    # share of the picture changed before looking for a scroll
SCROLL_ROW_DIFF = 3  # mean luma difference of a row that still counts as matching
SCROLL_MIN_BAND = 64  # rows
SCROLL_GAIN = 0.6
CANDIDATES = 5  # shifts proposed by the small copy, checked at full size

# Regions: a FRAME covers only the box of 16x16 blocks that changed since
# what the phone shows (mean luma difference over REGION_DIFF: a per-pixel
# test caught the codec's noise along text edges and gave 320x656 boxes for
# a text cursor); past REGION_MAX of the picture a whole frame is cheaper.
REGION_DIFF = 3.0
REGION_MAX = 0.7

# Video: VIDEO_MIN_SENDS regions within VIDEO_WINDOW s, all in one rectangle
# of at most VIDEO_MAX_AREA, make that rectangle a video. Changes inside it
# then go at half size (FRAME screen 4, the phone scales it up), quality
# VIDEO_QUALITY, at most VIDEO_FPS; after VIDEO_EXIT s without changes it
# goes once more at full size and quality. A browser with a video in the
# page: 2-8 Mbit/s with plain regions.
VIDEO_MIN_SENDS = 8
VIDEO_WINDOW = 1.0
VIDEO_MAX_AREA = 0.6
VIDEO_FPS = 20  # 12 looked jerky
VIDEO_FPS_SAVING = 15  # the phone in Battery Saving Mode (POWER): ~25% fewer bytes and decodes
VIDEO_QUALITY = 60
VIDEO_EXIT = 1.5


SERIAL = None  # the device in use (adb -s), chosen by pick_device()


def adb_argv():
    """the command line that reaches the device in use"""
    return [ADB] + (['-s', SERIAL] if SERIAL else [])


def adb(*a, timeout=30):
    """adb on the device in use. A hung or missing adb is a failed command
    (returncode -1), not an exception: an exception used to kill the calling
    thread (the idle loop, which then never stopped a session again)."""
    cmd = adb_argv() + list(a)
    try:
        return subprocess.run(cmd, stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=timeout)
    except subprocess.TimeoutExpired:
        log('adb timed out after %d s:' % timeout, ' '.join(a[:4]))
    except OSError as e:
        log('adb:', e)
    return subprocess.CompletedProcess(cmd, -1, '', 'adb failed')


def adb_any(*a, timeout=30):
    """adb for background work (notifications): picks the device first if
    no session did yet, and fails quietly while there is none"""
    if SERIAL is None:
        try:
            pick_device(WANTED_SERIAL)
        except RuntimeError:
            return subprocess.CompletedProcess(a, -1, '', 'no device')
    return adb(*a, timeout=timeout)


def close_app(pkg):
    """end the app's process, not with force-stop: that leaves it "stopped",
    and a stopped app gets no push messages (FCM) until it is opened again,
    so its notifications would never come. am kill only kills an app in the
    background: send it there first, and force-stop if it holds on."""
    adb('shell', 'input', 'keyevent', '3')  # KEYCODE_HOME
    for _ in range(5):
        time.sleep(0.5)
        adb('shell', 'am', 'kill', pkg)
        if adb('shell', 'pidof', pkg).returncode:  # no process left
            return
    log('%s still running after am kill: force-stop' % pkg)
    adb('shell', 'am', 'force-stop', pkg)


WANTED_SERIAL = None  # --serial


def pick_device(wanted=None):
    """the device adb talks to: the one asked for, or the only one ready"""
    global SERIAL
    r = adb('devices')
    ready = [line.split('\t')[0] for line in r.stdout.splitlines()[1:] if line.endswith('\tdevice')]
    if wanted:
        if wanted not in ready:
            raise RuntimeError('device %s is not ready (adb devices)' % wanted)
        SERIAL = wanted
    elif len(ready) == 1:
        SERIAL = ready[0]
    elif not ready:
        raise RuntimeError('no Android device ready (adb devices)')
    else:
        raise RuntimeError('%d devices attached: choose one with --serial' % len(ready))
    return SERIAL


def load_state(path):
    try:
        with open(path) as f:
            return json.load(f)
    except FileNotFoundError:
        return None
    except (OSError, ValueError) as e:
        log('ignoring', path, e)
        return None


def save_state(path, state):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path + '.tmp', 'w') as f:
        json.dump(state, f)
    os.replace(path + '.tmp', path)


def read_wm(what):
    """the override set with 'wm size' / 'wm density' ('720x720', '200'), or None"""
    r = adb('shell', 'wm', what)
    if r.returncode:
        raise RuntimeError('wm %s: the device does not answer' % what)
    for line in r.stdout.splitlines():
        if line.startswith('Override'):
            return line.split(':', 1)[1].strip()
    return None


def restore_display():
    """puts back what STATE holds; True when nothing is left to restore.

    The file goes only once every value reads back as saved: with the USB
    cable pulled at the wrong moment the device used to stay at 720x720 with
    the original values lost. Now the idle loop (or the next session) tries
    again once the device is back."""
    state = load_state(STATE)
    if state is None:
        return True
    settings = state['settings'] if 'settings' in state else state  # older files: settings only
    wm = state.get('wm') or {}
    ok = True
    for k, v in settings.items():
        ns, key = k.split()
        if v in ('', 'null'):
            adb('shell', 'settings', 'delete', ns, key)
        else:
            adb('shell', 'settings', 'put', ns, key, v)
        now = adb('shell', 'settings', 'get', ns, key)
        ok &= not now.returncode and now.stdout.strip() == (v if v not in ('', 'null') else 'null')
    for what in ('size', 'density'):  # the user's own override, or none
        adb('shell', 'wm', what, wm.get(what) or 'reset')
        try:
            ok &= read_wm(what) == wm.get(what)
        except RuntimeError:
            ok = False
    if ok:
        os.unlink(STATE)
        log('device settings restored')
    else:
        log('device settings not restored yet (device away?): trying again later')
    return ok


def restore_volume():
    """the media volume saved before muting the device; True when done"""
    state = load_state(VOLUME_STATE)
    if state is None:
        return True
    v = state['volume'] if isinstance(state, dict) else int(state)  # older files: a bare number
    adb('shell', 'media', 'volume', '--stream', '3', '--set', str(v))
    r = adb('shell', 'media', 'volume', '--stream', '3', '--get')
    if 'volume is %d ' % v in r.stdout:
        os.unlink(VOLUME_STATE)
        return True
    log('volume not restored yet: trying again later')
    return False


def read_exact(s, n):
    b = bytearray()
    while len(b) < n:
        c = s.recv(n - len(b))
        if not c:
            raise EOFError
        b += c
    return bytes(b)


class Device:
    """scrcpy-server on the device: video in, control out"""

    def __init__(self, size, dpi, fps, bitrate, font_scale, immersive, kept=False):
        self.size, self.dpi, self.fps, self.bitrate = size, dpi, fps, bitrate
        self.font_scale, self.immersive = font_scale, immersive
        self.kept = kept  # an app switch: the display still has the last app's settings
        self.proc = self.video = self.ctrl = None
        self.port = None
        self.ctrl_lock = threading.Lock()
        self.pinch_lock = threading.Lock()  # one pinch at a time
        self.wm_lock = threading.Lock()  # follow_orientation vs restoring the display
        self.w = self.h = 0
        self.changed = False
        self.on_clipboard = None

    def setup_display(self):
        """square size, density, text size, no status bar (Android 10 still
        has policy_control); the old settings go to STATE first. On an app
        switch STATE already holds them and the display is not restored in
        between: the device would go back to its own size and the next app
        would lay out twice"""
        if not (self.kept and os.path.exists(STATE)):
            if os.path.exists(STATE):  # an earlier run did not restore: finish that first
                log('restoring after an unclean exit')
                if not restore_display():  # else its session values would be saved as the originals
                    raise RuntimeError('the device still has an earlier session\'s settings')
            read_cmds = ['echo "S:%s %s=$(settings get %s %s)"' % (ns, key, ns, key)
                         for ns, key in SETTINGS]
            read_cmds += ['echo "W:size"', 'wm size', 'echo "W:density"', 'wm density']
            r = adb('shell', '\n'.join(read_cmds))
            if r.returncode:
                raise RuntimeError('settings get: the device does not answer')
            orig, wm, section = {}, {'size': None, 'density': None}, None
            for line in r.stdout.splitlines():
                if line.startswith('S:') and '=' in line:
                    k, v = line[2:].split('=', 1)
                    orig[k] = v.strip()
                elif line == 'W:size':
                    section = 'size'
                elif line == 'W:density':
                    section = 'density'
                elif section and line.startswith('Override'):
                    wm[section] = line.split(':', 1)[1].strip()
            if len(orig) != len(SETTINGS):
                raise RuntimeError('settings get: incomplete response')
            save_state(STATE, {'serial': SERIAL, 'settings': orig, 'wm': wm})
        self.changed = True
        write_cmds = []
        if not self.kept:
            write_cmds.append('am kill-all')
        write_cmds += [
            'wm size %dx%d' % (self.size, self.size),
            'wm density %d' % self.dpi,
            'settings put system font_scale %s' % self.font_scale,
            'settings put secure show_ime_with_hard_keyboard 0',
        ]
        for ns, key in ANIMATIONS:
            write_cmds.append('settings put %s %s 0' % (ns, key))
        if self.immersive:
            write_cmds.append('settings put global policy_control immersive.full=*')
        adb('shell', '\n'.join(write_cmds))

    def start(self):
        self.setup_display()
        r = adb('push', SCRCPY_SERVER, DEVICE_JAR)
        if r.returncode:
            raise RuntimeError('push: ' + r.stderr.strip())
        scid = random.randrange(1, 0x7fffffff)
        with socket.socket() as t:  # a free local port for the forward tunnel
            t.bind(('127.0.0.1', 0))
            self.port = t.getsockname()[1]
        adb('forward', 'tcp:%d' % self.port, 'localabstract:scrcpy_%08x' % scid)
        self.proc = subprocess.Popen(
            [ADB] + (['-s', SERIAL] if SERIAL else []) + ['shell', 'CLASSPATH=' + DEVICE_JAR, 'app_process', '/', 'com.genymobile.scrcpy.Server',
             SCRCPY_VERSION, 'scid=%08x' % scid, 'log_level=info', 'audio=false', 'tunnel_forward=true',
             'control=true', 'video_codec=h264', 'video_codec_options=i-frame-interval=2,priority=0',
             'max_fps=%d' % self.fps, 'video_bit_rate=%d' % self.bitrate,
             'stay_awake=true', 'power_on=true', 'cleanup=true', 'clipboard_autosync=true'],
            stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        threading.Thread(target=self._pipe_log, daemon=True).start()

        # forward tunnel: adb accepts at once even before the server listens;
        # the server's dummy byte on the first socket says it is really there
        end = time.time() + 15
        while True:
            s = socket.create_connection(('127.0.0.1', self.port))
            try:
                s.settimeout(2)
                if s.recv(1) == b'\x00':
                    break
            except OSError:
                pass
            s.close()
            if time.time() > end or self.proc.poll() is not None:
                raise RuntimeError('scrcpy-server did not start')
            time.sleep(0.05)
        s.settimeout(None)
        self.video = s
        self.ctrl = socket.create_connection(('127.0.0.1', self.port))
        self.ctrl.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        name = read_exact(self.video, 64).split(b'\0', 1)[0].decode('utf-8', 'replace')
        codec = read_exact(self.video, 4)
        if codec != b'h264':
            raise RuntimeError('unexpected codec %r' % codec)
        log('device', name)
        threading.Thread(target=self._read_ctrl, daemon=True).start()

    def _pipe_log(self):
        for line in self.proc.stdout:
            line = line.rstrip()
            if line:
                log('[scrcpy]', line)

    def _read_ctrl(self):
        # device messages: clipboard sync, clipboard acks, uhid output
        try:
            while True:
                msg = read_device_message(lambda n: read_exact(self.ctrl, n))
                if msg[0] == 'clipboard' and self.on_clipboard:
                    self.on_clipboard(msg[1])
        except ValueError as e:
            log('device message:', e)
            try:
                while self.ctrl.recv(4096):
                    pass
            except OSError:
                pass
        except (EOFError, OSError):
            pass

    def packets(self):
        """yields ('size', w, h) and ('data', bytes) until the stream ends"""
        config = b''
        while True:
            hdr = read_exact(self.video, 12)
            if hdr[0] & 0x80:  # session packet: new capture size
                self.w, self.h = struct.unpack('>II', hdr[4:])
                yield ('size', self.w, self.h)
                continue
            pts_flags, n = struct.unpack('>QI', hdr)
            data = read_exact(self.video, n)
            if pts_flags & 1 << 62:  # config (SPS/PPS): goes with the next packet
                config += data
                continue
            yield ('data', config + data)
            config = b''

    # --- control messages (big-endian, scrcpy ControlMessageReader)
    def send(self, msg):
        with self.ctrl_lock:
            try:
                self.ctrl.sendall(msg)
            except OSError as e:
                log('control send:', e)

    def touch(self, action, x, y, pointer=-2):
        # pointer -2 = generic finger; pressure u16 fixed point (0xffff = 1.0)
        self.send(struct.pack('>BBqiiHHHii', 2, action, pointer, x, y, self.w, self.h,
                              0 if action == 1 else 0xffff, 0, 0))

    def pinch(self, zoom_in):
        """two fingers around the centre, apart (zoom in) or together (out):
        the phone has one finger only. scrcpy makes the second finger's
        down/up ACTION_POINTER_DOWN/UP."""
        cx, cy = self.w // 2, self.h // 2
        far, near, steps = self.w * 32 // 100, self.w * 12 // 100, 10
        a, b = (near, far) if zoom_in else (far, near)
        with self.pinch_lock:
            self.touch(0, cx - a, cy, PINCH_FINGERS[0])
            self.touch(0, cx + a, cy, PINCH_FINGERS[1])
            for i in range(1, steps + 1):
                time.sleep(0.02)
                d = a + (b - a) * i // steps
                self.touch(2, cx - d, cy, PINCH_FINGERS[0])
                self.touch(2, cx + d, cy, PINCH_FINGERS[1])
            time.sleep(0.05)  # held still: no fling at the end
            self.touch(1, cx + b, cy, PINCH_FINGERS[1])
            self.touch(1, cx - b, cy, PINCH_FINGERS[0])

    def key(self, keycode):
        for action in (0, 1):
            self.send(struct.pack('>BBiii', 0, action, keycode, 0, 0))

    def text(self, s):
        b = s.encode('utf-8')
        if s.isascii():
            self.send(struct.pack('>BI', 1, len(b)) + b)
        else:  # injecting non-ASCII characters fails on many keyboards: paste
            self.send(struct.pack('>BqBI', 9, 0, 1, len(b)) + b)

    def set_clipboard(self, s):
        """SET_CLIPBOARD without paste: the user pastes where he wants"""
        b = s.encode('utf-8')
        self.send(struct.pack('>BqBI', 9, 0, 0, len(b)) + b)

    def start_app(self, pkg, restart=False):
        # '+': force-stop first, so the app lays out again for the new size
        b = (('+' if restart else '') + pkg).encode()
        self.send(struct.pack('>BB', 16, len(b)) + b)

    def display_power(self, on):
        self.send(struct.pack('>BB', 10, 1 if on else 0))

    def hw_keyboard(self):
        """UHID_CREATE: id, vendor, product, name (u8 length), descriptor (u16 length)"""
        name = b'StreamAnd keyboard'
        self.send(struct.pack('>BHHHB', 12, 1, 0, 0, len(name)) + name +
                  struct.pack('>H', len(HID_KEYBOARD)) + HID_KEYBOARD)

    def follow_orientation(self, dead):
        """A square display is portrait to Android, so an app asking for
        landscape waits for a configuration that never comes: YouTube's
        full screen button did nothing (2026-10-28, setRequestedOrientation
        6 on the 720x720 display). While the focused app asks for landscape
        the display is made 2 px shorter than it is wide, then square again;
        the phone gets a 720x718 picture meanwhile. Checked once a second
        (dumpsys takes ~60 ms) until `dead` is set."""
        while not dead.wait(1):
            out = adb('shell', 'dumpsys', 'window', 'displays', timeout=10).stdout
            focus = re.search(r'mFocusedApp=AppWindowToken\{(\w+)', out)
            cur = re.search(r' cur=(\d+)x(\d+)', out)
            base = re.search(r' base=(\d+)x(\d+)', out)
            if not (focus and cur and base):
                continue
            at = out.find('Activity #', focus.end())
            at = out.find('AppWindowToken{%s' % focus.group(1), at)
            orient = re.compile(r'mOrientation=(-?\d+)').search(out, at) if at >= 0 else None
            if not orient:
                continue
            want = int(orient.group(1)) in LANDSCAPE
            cw, ch = int(cur.group(1)), int(cur.group(2))
            bw, bh = int(base.group(1)), int(base.group(2))
            if want == (cw > ch):
                continue
            if not want:
                size = (self.size, self.size)
            elif bw == bh:
                size = (self.size - 2, self.size)  # (natural orientation) and if that is
            else:                                  # portrait as rotated, the other way round
                size = (bh, bw)
            with self.wm_lock:
                if dead.is_set():
                    break
                log('display %dx%d for %s' % (size + ('landscape' if want else 'portrait',)))
                adb('shell', 'wm', 'size', '%dx%d' % size)

    def stop(self, restore=True):
        """restore=False (an app switch) leaves the display's settings for
        the next session; True is returned then"""
        for s in (self.video, self.ctrl):
            if s:
                try:
                    s.close()
                except OSError:
                    pass
        if self.proc and self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(5)
            except subprocess.TimeoutExpired:
                self.proc.kill()
        if self.port:
            adb('forward', '--remove', 'tcp:%d' % self.port)
        # cleanup=true on the device restores power and stay-awake by itself
        kept = self.changed and not restore
        if self.changed and restore:
            with self.wm_lock:
                restore_display()  # if it fails, STATE stays and the idle loop retries
        self.changed = False
        return kept


class AudioCapture:
    """sndcpy on the device: what the apps play (not their opt-outs), as raw
    48 kHz s16 stereo on a local socket. It serves one client per start, so
    the socket stays open for the whole session."""

    def __init__(self):
        self.sock = self.port = None
        self.first = b''
        self.lock = threading.Lock()

    def start(self, quick=False):
        # Serialize startup with stop(): audio setup can now run in the
        # background while video reaches the phone.
        with self.lock:
            return self._start(quick=quick)

    def restart(self):
        return self.start(quick=True)

    def _start(self, quick=False):
        if not quick:
            restore_volume()  # left over by a crashed run
            if SNDCPY not in adb('shell', 'pm', 'path', SNDCPY).stdout:
                if not os.path.exists(SNDCPY_APK):
                    raise RuntimeError('sndcpy is not installed and %s is missing' % SNDCPY_APK)
                r = adb('install', '-g', SNDCPY_APK, timeout=120)
                log('installing sndcpy:', (r.stdout + r.stderr).strip().splitlines()[-1:])
            r = adb('shell', 'media', 'volume', '--stream', '3', '--get')
            vol = r.stdout.rsplit('volume is ', 1)[-1].split(' ', 1)[0]
            if vol.isdigit():
                save_state(VOLUME_STATE, {'volume': int(vol), 'serial': SERIAL})
                adb('shell', 'media', 'volume', '--stream', '3', '--set', '0')
            adb('shell', 'appops', 'set', SNDCPY, 'PROJECT_MEDIA', 'allow')  # no consent dialog
            adb('shell', 'dumpsys', 'deviceidle', 'whitelist', '+' + SNDCPY)  # avoid Doze/EMUI kills
        with socket.socket() as t:
            t.bind(('127.0.0.1', 0))
            self.port = t.getsockname()[1]
        adb('forward', 'tcp:%d' % self.port, 'localabstract:sndcpy', timeout=10)
        adb('shell', 'am', 'start', SNDCPY + '/.MainActivity', timeout=10)
        end = time.time() + 10
        while True:  # adb accepts at once; data says sndcpy is really there
            s = socket.create_connection(('127.0.0.1', self.port))
            try:
                s.settimeout(2)
                self.first = s.recv(AUDIO_CHUNK)
                if self.first:
                    break
            except OSError:
                pass
            s.close()
            if time.time() > end:
                raise RuntimeError('sndcpy did not start')
            time.sleep(0.3)
        s.settimeout(None)
        self.sock = s

    def chunks(self):
        buf = self.first
        while True:
            if len(buf) < AUDIO_CHUNK:
                buf += read_exact(self.sock, AUDIO_CHUNK - len(buf))
            yield buf[:AUDIO_CHUNK]
            buf = buf[AUDIO_CHUNK:]

    def stop(self, restore_vol=True):
        with self.lock:
            if self.sock:
                try:
                    self.sock.close()
                except OSError:
                    pass
                self.sock = None
            if self.port:
                adb('forward', '--remove', 'tcp:%d' % self.port)
                self.port = None
            adb('shell', 'am', 'force-stop', SNDCPY, timeout=30 if restore_vol else 5)
            if restore_vol:
                # The app may stay open: pause audio before restoring speaker volume.
                adb('shell', 'input', 'keyevent', '127')  # KEYCODE_MEDIA_PAUSE
                restore_volume()


class Stream:
    def __init__(self, dev, app, title, quality, audio=False, max_fps=30, allow_h264=True):
        self.dev, self.app, self.title, self.quality = dev, app, title, quality
        self.audio = audio
        self.allow_h264 = allow_h264
        self.h264_w = self.h264_h = 0
        self.h264_cfg = b''
        self.h264_gop = []
        self.h264_gop_ok = False
        self.h264_out = collections.deque()
        self.h264_skipped_decode = False
        self.h264_drops = 0
        self.credit_stalls = 0
        self.max_fps = max_fps
        self.h264_enc_s = 0.0
        self.qos = qos.AdaptiveQoS(base_quality=quality, video_quality=VIDEO_QUALITY, max_fps=max_fps)
        self.send_lock = threading.Lock()  # FRAMEs and AUDIO share the phone's socket
        self.audio_priority = threading.Condition()
        self.audio_waiters = 0
        self.audio_tx_lock = threading.Lock()
        self.audio_tx = [0, 0.0, 0.0, 0.0, 0.0]  # packets, wait total/max, send total/max
        self.cv = threading.Condition()
        self.frame = None        # latest published av.VideoFrame
        self.gen = 0             # bumps when the picture changes
        self.frame_y = None      # its luma, what minor changes are measured against
        self.pending = None      # (frame, luma, time) of a minor change not published yet
        self.refined = True      # the last real change already got its refinement
        self.client = None
        self.sent_gen = -1
        self.credits = 0
        self.seq = 0
        self.ready = threading.Event()
        self.dead = threading.Event()
        self.idle_since = time.monotonic()  # no phone attached since (None: attached)
        self.on_quit = None
        self.on_command = None   # LIST_APPS / ADD_APP / REMOVE_APP from the phone
        self.st = [0, 0.0, 0, time.monotonic(), 0.0]  # frames, encode s, bytes, since, area
        self.caps = 0            # CAPS of the attached phone
        self.saving = False      # the attached phone is in Battery Saving Mode (POWER)
        self.remote = False      # it came through the tunnel (the bridge on this host)
        self.client_y = None     # luma of what the phone shows (regions are measured against it)
        self.video = None        # box of a playing video (sent at half size), or None
        self.video_last = 0.0    # last change inside it
        self.force_box = None    # a box to send once more at full size (the video stopped)
        self.next_send = 0.0     # video: no send before this
        self.hist = []           # (time, box) of the recent sends, to spot a video
        self.scrolls = 0         # moves sent since the last [stats] line
        self.last_dy = 0         # the last scroll's dy, where the next search starts
        self.scroll_logs = 0     # [scroll] lines written (capped)
        self.finger_y = None     # the finger's y while it touches the phone
        self.finger_y_sent = None  # ... when the phone's picture was last sent
        self.scroll_ms = [0.0, 0, 0]  # find_scroll: total ms, calls, whole searches (for [stats])
        self.files = files.Files(adb, adb_argv, self.send_phone)  # uploads, the device's downloads
        self.clip_lock = threading.Lock()
        self.last_clipboard = None

    def using_h264(self):
        """under self.cv: True when sending raw H.264 access units to the phone"""
        return self.allow_h264 and self.client is not None and bool(self.caps & CAP_H264)

    def max_credits(self):
        """under self.cv: in-flight FRAME limit for the active codec"""
        return CREDITS_H264 if self.using_h264() else CREDITS

    def seed_h264(self):
        """under self.cv: queue SPS/PPS + current GOP so a new/refreshed H.264 client starts immediately"""
        self.h264_out.clear()
        if (self.h264_gop_ok and self.h264_gop and len(self.h264_gop) <= H264_SEED_MAX
                and self.h264_w and self.h264_h):
            first = self.h264_gop[0]
            if self.h264_cfg and not h264_nal_info(first)[0]:
                first = self.h264_cfg + first
            self.h264_out.append((self.h264_w, self.h264_h, first, True))
            for p in self.h264_gop[1:]:
                self.h264_out.append((self.h264_w, self.h264_h, p, False))
            self.cv.notify_all()

    # --- device -> frames
    def decode_loop(self):
        ctx, last = None, None
        abr_enc, abr_spec, abr_pts, abr_idx, abr_need_idr = None, None, 0, 0, False
        ds = [0, 0, 0, 0, 0.0, time.monotonic()]  # decoded, differing, minor, noise dropped, its worst block, since
        try:
            for kind, *v in self.dev.packets():
                if kind == 'size':
                    log('capture %dx%d' % tuple(v))
                    with self.cv:
                        self.h264_w, self.h264_h = v[0], v[1]
                        self.h264_gop = []
                        self.h264_gop_ok = False
                        self.h264_out.clear()
                    ctx = av.CodecContext.create('h264', 'r')
                    ctx.thread_count = 1  # frame threads would add a frame of delay
                    abr_enc = abr_spec = None
                    continue
                pkt = v[0]
                cfg, is_idr = h264_nal_info(pkt)
                with self.cv:
                    if cfg:
                        self.h264_cfg = cfg
                    if is_idr:
                        self.h264_gop = [pkt]
                        self.h264_gop_ok = bool(self.h264_cfg)
                    elif self.h264_gop_ok:
                        if len(self.h264_gop) < H264_GOP_MAX:
                            self.h264_gop.append(pkt)
                        else:
                            self.h264_gop_ok = False
                    using_h264 = self.using_h264()
                    target_br = self.qos.h264_target_bitrate() if using_h264 else None
                    fps_div = (2 if self.saving else self.qos.h264_fps_div) if using_h264 else 1
                    want_abr = using_h264 and (target_br is not None or fps_div > 1)
                    if using_h264 and not want_abr and (abr_enc is None or is_idr):
                        abr_enc = abr_spec = None
                        au = (self.h264_cfg + pkt) if (is_idr and not cfg and self.h264_cfg) else pkt
                        if is_idr and len(self.h264_out) > H264_OUT_DROP_AT:
                            self.h264_drops = getattr(self, 'h264_drops', 0) + len(self.h264_out)
                            self.h264_out.clear()
                        self.h264_out.append((self.h264_w, self.h264_h, au, is_idr))
                        self.h264_enc_s = 0.0
                        self.h264_skipped_decode = True
                        self.cv.notify_all()
                        passthrough = True
                        replay = None
                        replay_cfg = b''
                    elif using_h264 and self.h264_skipped_decode and not is_idr:
                        # Avoid synchronous GOP replay freeze: stay in passthrough until the next IDR.
                        self.h264_out.append((self.h264_w, self.h264_h, pkt, False))
                        self.h264_enc_s = 0.0
                        self.cv.notify_all()
                        passthrough = True
                        replay = None
                        replay_cfg = b''
                        decode_pkt = pkt
                    else:
                        passthrough = False
                        replay = (list(self.h264_gop[:-1])
                                  if (not using_h264 and self.h264_skipped_decode and self.h264_gop_ok)
                                  else None)
                        replay_cfg = self.h264_cfg if replay is not None else b''
                        decode_pkt = ((self.h264_cfg + pkt)
                                      if (using_h264 and is_idr and not cfg and self.h264_cfg)
                                      else pkt)
                        self.h264_skipped_decode = False
                if passthrough:
                    self.ready.set()
                    continue
                if replay is not None and ctx is not None:
                    for i, rp in enumerate(replay):
                        try:
                            data = (replay_cfg + rp) if (i == 0 and replay_cfg and not h264_nal_info(rp)[0]) else rp
                            ctx.decode(av.Packet(data))
                        except av.error.FFmpegError:
                            pass
                try:
                    frames = ctx.decode(av.Packet(decode_pkt))
                except av.error.FFmpegError as e:
                    log('decode:', e)
                    continue
                if using_h264:
                    for f in frames:
                        abr_idx += 1
                        if fps_div > 1 and abr_enc is not None and (abr_idx % fps_div) != 0:
                            continue
                        if f.format.name != 'yuv420p':
                            f = f.reformat(format='yuv420p')
                        enc_br = target_br or 1200_000
                        eff_fps = max(1, getattr(self, 'max_fps', 60) // fps_div)
                        spec = (f.width, f.height, enc_br, eff_fps)
                        if abr_enc is None or abr_spec != spec:
                            abr_enc = h264_encoder(f.width, f.height, enc_br, eff_fps)
                            abr_spec = spec
                            abr_need_idr = True
                        f.pts = abr_pts
                        abr_pts += 1
                        f.pict_type = (av.video.frame.PictureType.I if abr_need_idr
                                       else av.video.frame.PictureType.NONE)
                        t0 = time.monotonic()
                        pkts = abr_enc.encode(f)
                        enc_dt = time.monotonic() - t0
                        if pkts:
                            abr_need_idr = False
                        with self.cv:
                            self.h264_enc_s = enc_dt
                            for p in pkts:
                                au = bytes(p)
                                p_idr = bool(p.is_keyframe)
                                if p_idr and len(self.h264_out) > H264_OUT_DROP_AT:
                                    self.h264_drops = getattr(self, 'h264_drops', 0) + len(self.h264_out)
                                    self.h264_out.clear()
                                self.h264_out.append((f.width, f.height, au, p_idr))
                            self.cv.notify_all()
                    self.ready.set()
                    continue
                abr_enc = abr_spec = None
                for f in frames:
                    ds[0] += 1
                    # the encoder repeats the last frame when nothing moves:
                    # a plain compare of the planes' bytes (memcmp, ~0.05 ms;
                    # a BLAKE2b hash took 0.65 ms, at
                    # up to 30 frames a second even on a still picture)
                    raw = bytes(f.planes[0])
                    if raw == last:
                        continue
                    last = raw
                    ds[1] += 1
                    y = luma(f, raw)
                    with self.cv:
                        ref, refined = self.frame_y, self.refined
                    if ref is not None and y.size == ref.size:
                        d = ImageChops.difference(y, ref)
                        if d.getextrema()[1] <= MINOR:
                            ds[2] += 1
                            if refined:
                                block = d.reduce(16).getextrema()[1]
                                if block <= VISIBLE:
                                    ds[3] += 1
                                    ds[4] = max(ds[4], block)
                                    continue
                            with self.cv:
                                self.pending = (f, y, time.monotonic())
                                self.cv.notify_all()
                            continue
                    with self.cv:
                        self.publish(f, y)
                        self.refined = False
                    self.ready.set()
                now = time.monotonic()
                if now - ds[5] >= 30 and ds[0]:
                    log('[decode] %d frames in %.0f s, %d differ, %d minor, %d dropped as noise (worst block %.1f)' % (
                        ds[0], now - ds[5], ds[1], ds[2], ds[3], ds[4]))
                    ds[:] = [0, 0, 0, 0, 0.0, now]
        except (EOFError, OSError) as e:
            log('video stream ended:', type(e).__name__, e)
        self.dead.set()
        with self.cv:
            c = self.client
            self.cv.notify_all()
        if c:  # the phone reconnects and gets a fresh session
            self.drop(c)

    def publish(self, f, y):
        """under self.cv: f becomes the picture to send"""
        self.frame, self.frame_y, self.pending = f, y, None
        self.gen += 1
        self.cv.notify_all()

    # --- frames -> phone
    def send_loop(self):
        while not self.dead.is_set():
            stalled_counted = False
            with self.cv:
                while not self.dead.is_set():
                    now = time.monotonic()
                    if self.video and now - self.video_last > VIDEO_EXIT:
                        # the video stopped or paused: its box once more, sharp
                        log('[video] ended: %dx%d at %d,%d' % box_desc(self.video))
                        self.force_box, self.video = self.video, None
                    h264_mode = self.using_h264()
                    if self.client:
                        if h264_mode and self.qos.check_stall_h264(now):
                            log('[qos] stall: %s' % self.qos.h264_summary())
                        elif not h264_mode and self.qos.check_stall(now):
                            log('[qos] stall: %s' % self.qos.summary())
                    h264_ready = h264_mode and bool(self.h264_out)
                    jpeg_ready = (not h264_mode) and self.frame is not None and (
                        self.gen != self.sent_gen or self.force_box)
                    wait = 1
                    if self.client and self.credits > 0 and (h264_ready or jpeg_ready):
                        if h264_ready or now >= self.next_send:
                            break
                        wait = min(wait, self.next_send - now)
                    elif self.client and h264_ready and self.credits == 0 and not stalled_counted:
                        self.credit_stalls = getattr(self, 'credit_stalls', 0) + 1
                        stalled_counted = True
                    if self.client and self.qos.in_flight:
                        wait = min(wait, 0.5)
                    if self.pending:  # the last minor change goes out once things are still
                        if self.pending[2] + SETTLE <= now:
                            self.publish(*self.pending[:2])
                            self.refined = True
                            continue
                        wait = min(wait, self.pending[2] + SETTLE - now)
                    if self.video:
                        wait = min(wait, self.video_last + VIDEO_EXIT - now)
                    self.cv.wait(max(wait, 0.005))
                if self.dead.is_set():
                    return
                if self.using_h264() and self.h264_out:
                    hw, hh, au, _ = self.h264_out.popleft()
                    c, caps = self.client, self.caps
                    self.credits -= 1
                    seq = self.seq
                    self.seq += 1
                    h264_send = (hw, hh, au, c, caps, seq)
                else:
                    h264_send = None
                    c, f, y, gen = self.client, self.frame, self.frame_y, self.gen
                    ref = self.client_y if (self.caps & CAP_REGIONS and self.sent_gen != -1) else None
                    force, self.force_box = self.force_box, None
                    video, caps = self.video, self.caps
                    fy, fy_sent = self.finger_y, self.finger_y_sent
                    self.finger_y_sent = fy
                    self.credits -= 1
                    seq = self.seq
                    self.seq += 1
            if h264_send is not None:
                hw, hh, au, c, caps, seq = h264_send
                head = struct.pack('<IBHH', seq, 6, hw, hh)
                with self.cv:
                    self.qos.on_send(seq, time.monotonic())
                if not self.send_frame(c, head + au, caps):
                    with self.cv:
                        self.qos.cancel_send(seq)
                self.stats(getattr(self, 'h264_enc_s', 0.0), len(au), 1.0)
                continue
            t0 = time.monotonic()
            W, H = f.width, f.height
            boxes = dirty_boxes(y, ref) if ref is not None and ref.size == y.size else 'full'
            move = None
            if ref is not None and caps & CAP_COMPOSITE and not force and boxes and (
                    boxes == 'full' or sum(area(b) for b in boxes) > SCROLL_TRY * W * H):
                # where to look first: during a drag the page follows the
                # finger (its move since the phone's picture was sent); in a
                # fling it keeps about the last frame's speed
                hint = self.last_dy
                if fy is not None and fy_sent is not None and fy != fy_sent:
                    hint = fy - fy_sent
                ts = time.monotonic()
                scroll_debug.clear()
                m = find_scroll(y, ref, hint, bool(caps & CAP_ODD_MOVE))
                self.scroll_ms[0] += (time.monotonic() - ts) * 1000
                self.scroll_ms[1] += 1
                self.scroll_ms[2] += scroll_debug.get('whole', 0)
                self.last_dy = m[2] if m else 0
                if not m and self.scroll_logs < 40:
                    self.scroll_logs += 1
                    log('[scroll] none found (%s changed): %s, cost still %.1f, best %.1f at dy %d' % (
                        'all' if boxes == 'full' else '%d%%' % (sum(area(b) for b in boxes) * 100 // (W * H)),
                        scroll_debug.get('why'), scroll_debug.get('still', 0), scroll_debug.get('best', 0),
                        scroll_debug.get('dy', 0)))
                if m:
                    model = apply_move(ref, m)
                    after = dirty_boxes(y, model)
                    before = W * H if boxes == 'full' else sum(area(b) for b in boxes)
                    left = W * H if after == 'full' else sum(area(b) for b in after or [])
                    if self.scroll_logs < 40:  # first lines of a session only
                        self.scroll_logs += 1
                        log('[scroll] dy %d, band %d-%d: %d%% to send before the move, %d%% after%s' % (
                            m[2], m[0], m[1], before * 100 // (W * H), left * 100 // (W * H),
                            '' if left < SCROLL_GAIN * before else ' (not used)'))
                    if after != 'full' and left < SCROLL_GAIN * before:
                        move, boxes = m, after or []
            if move or (caps & CAP_COMPOSITE and not video and not force and boxes != 'full' and
                        boxes and len(boxes) > 1):
                self.send_composite(c, f, y, gen, seq, ref, move, boxes, t0, caps)
                continue
            box = boxes if boxes in (None, 'full') else functools.reduce(union, boxes)
            if force and box != 'full':
                box = union(force, box) if box else force
            if box is None:  # nothing the phone does not show already
                with self.cv:
                    self.sent_gen = gen
                    self.credits += 1
                continue
            scale, quality = 1, self.quality
            if video and not force:
                if box == 'full':  # scrolled or changed page
                    log('[video] ended by a whole-picture change')
                    with self.cv:
                        self.video = video = None
                else:
                    if overlaps(box, video):
                        with self.cv:
                            self.video_last = t0
                        grown = align32(union(box, video), f.width, f.height)
                        if not inside(box, video) and area(grown) <= VIDEO_MAX_AREA * f.width * f.height:
                            # player controls, subtitles: real YouTube changes spill
                            # over the first box and went out at full size (~30 KB)
                            with self.cv:
                                self.video = video = grown
                    if inside(box, video):
                        box, scale, quality = video, 2, VIDEO_QUALITY
            with self.cv:
                quality = self.qos.frame_quality(is_video=(scale == 2), force_sharp=bool(force))
            img = f.to_image()
            if box == 'full':
                head = struct.pack('<IBHH', seq, 2, f.width, f.height)
            else:
                img = img.crop(box)
                if scale == 2:  # the phone scales it back up
                    img = img.reduce(2)
                head = struct.pack('<IBHHHH', seq, 4 if scale == 2 else 3, f.width, f.height, box[0], box[1])
            out = io.BytesIO()
            img.save(out, 'JPEG', quality=quality)  # Pillow: 4:2:0 baseline
            jpg = out.getvalue()
            t1 = time.monotonic()
            with self.cv:
                self.qos.on_send(seq, t1)
            if self.send_frame(c, head + jpg, caps):
                with self.cv:
                    if self.client is c:
                        self.sent_gen = gen
                        if box == 'full':
                            self.client_y = y
                        else:  # only the region changed on the phone
                            self.client_y = ref.copy()
                            self.client_y.paste(y.crop(box), box[:2])
                        interval = self.qos.next_interval(self.video_fps() if self.video else None)
                        self.next_send = t0 + interval if interval else 0.0
                        self.watch_video(t0, box, f.width, f.height)
            else:
                with self.cv:
                    self.qos.cancel_send(seq)
            self.stats(t1 - t0, len(jpg), img.size[0] * img.size[1] / (f.width * f.height))

    def send_frame(self, c, payload, caps):
        """Send short chunks so audio packets can pass large JPEGs on TCP."""
        if not caps & CAP_FRAME_PART or len(payload) <= FRAME_PART_SIZE:
            return self.send_to(c, 2, payload)
        total = len(payload)
        for offset in range(0, total, FRAME_PART_SIZE):
            with self.audio_priority:
                while self.audio_waiters:
                    self.audio_priority.wait()
            chunk = payload[offset:offset + FRAME_PART_SIZE]
            if not self.send_to(c, FRAME_PART, struct.pack('<II', offset, total) + chunk):
                return False
        return True

    def send_composite(self, c, f, y, gen, seq, ref, move, boxes, t0, caps):
        """FRAME screen 5: an optional row move (a scroll) and several regions,
        applied by the phone in one go"""
        W, H = f.width, f.height
        if move and self.video:
            log('[video] ended by a scroll')
            with self.cv:
                self.video = None
        with self.cv:
            quality = self.qos.frame_quality(is_video=False, force_sharp=False)
        img = f.to_image()
        parts, size = [], 0
        for b in boxes:
            out = io.BytesIO()
            img.crop(b).save(out, 'JPEG', quality=quality)
            j = out.getvalue()
            parts.append(struct.pack('<HHBI', b[0], b[1], 1, len(j)) + j)
            size += len(j)
        d0, d1, dy = move or (0, 0, 0)
        # move: source rows d0 - dy .. d1 - dy go dy rows down (up if negative)
        head = struct.pack('<IBHHhHHB', seq, 5, W, H, dy, d0 - dy, d1 - dy, len(parts))
        t1 = time.monotonic()
        with self.cv:
            self.qos.on_send(seq, t1)
        if self.send_frame(c, head + b''.join(parts), caps):
            with self.cv:
                if self.client is c:
                    self.sent_gen = gen
                    model = apply_move(ref, move) if move else ref.copy()
                    for b in boxes:
                        model.paste(y.crop(b), b[:2])
                    self.client_y = model
                    interval = self.qos.next_interval(self.video_fps() if self.video else None)
                    self.next_send = t0 + interval if interval else 0.0
                    self.watch_video(t0, 'full' if move else functools.reduce(union, boxes), W, H)
        else:
            with self.cv:
                self.qos.cancel_send(seq)
        if move:
            self.scrolls += 1
        self.stats(t1 - t0, size, sum(area(b) for b in boxes) / (W * H))

    def watch_video(self, t, box, w, h):
        """under self.cv: after a send, spot a video (many regions in one
        place within VIDEO_WINDOW)"""
        hist = self.hist
        hist.append((t, box))
        while hist and hist[0][0] < t - VIDEO_WINDOW:
            hist.pop(0)
        if self.video or not self.caps & CAP_HALF or len(hist) < VIDEO_MIN_SENDS or \
                any(b == 'full' for _, b in hist):
            return
        u = hist[0][1]
        for _, b in hist[1:]:
            u = union(u, b)
        ua = area(u)
        if ua > VIDEO_MAX_AREA * w * h or sum(area(b) for _, b in hist) / len(hist) < 0.5 * ua:
            return  # changes all over the picture, not one moving rectangle
        self.video = align32(u, w, h)
        self.video_last = t
        log('[video] %dx%d at %d,%d: half size, %d fps, quality %d' % (
            box_desc(self.video) + (self.video_fps(), VIDEO_QUALITY)))

    def video_fps(self):
        return VIDEO_FPS_SAVING if self.saving else VIDEO_FPS

    def stats(self, enc, size, area):
        s = self.st
        s[0] += 1
        s[1] += enc
        s[2] += size
        s[4] += area
        now = time.monotonic()
        if now - s[3] >= 10:
            sm = self.scroll_ms
            if hasattr(self, 'qos'):
                qinfo = ', ' + (self.qos.h264_summary() if self.using_h264() else self.qos.summary())
            else:
                qinfo = ''
            stalls = getattr(self, 'credit_stalls', 0)
            drops = getattr(self, 'h264_drops', 0)
            self.credit_stalls = 0
            self.h264_drops = 0
            hinfo = ', stalls %d, drops %d' % (stalls, drops) if (stalls or drops) else ''
            log('[stats] sent %.1f/s, encode %.1f ms, %.1f KB/frame, %.0f%% of the picture, %.0f kbit/s, %d scrolls'
                '%s%s%s' % (s[0] / (now - s[3]), s[1] / s[0] * 1000, s[2] / s[0] / 1024, s[4] / s[0] * 100,
                            s[2] * 8 / 1000 / (now - s[3]), self.scrolls,
                            ' (search %.1f ms, %d of %d whole)' % (sm[0] / sm[1], sm[2], sm[1]) if sm[1] else '',
                            qinfo, hinfo))
            self.st = [0, 0.0, 0, now, 0.0]
            self.scrolls = 0
            self.scroll_ms = [0.0, 0, 0]

    def audio_loop(self, cap, on_restarted=None):
        """device audio -> AUDIO (PCM) or AUDIO_OPUS messages while a phone
        is attached; restarts sndcpy automatically if it drops mid-session."""
        seq, silent_since, enc, enc_rate = 0, None, None, 0
        stats_at = time.monotonic() + 10
        started_at, backoff, fails = time.monotonic(), 0.5, 0
        last_chunk, rx_gap_max, rx_over40 = None, 0.0, 0
        while not self.dead.is_set():
            try:
                for chunk in cap.chunks():
                    if self.dead.is_set():
                        return
                    chunk_now = time.monotonic()
                    if last_chunk is not None:
                        gap = chunk_now - last_chunk
                        if gap <= 0.25:
                            if gap > rx_gap_max:
                                rx_gap_max = gap
                            if gap > 0.04:
                                rx_over40 += 1
                    last_chunk = chunk_now
                    if not chunk.strip(b'\0'):  # digital silence: nothing playing
                        now = chunk_now
                        silent_since = silent_since or now
                        if now - silent_since > SILENCE_GATE:
                            continue
                    else:
                        silent_since = None
                    with self.cv:
                        c, caps, remote = self.client, self.caps, self.remote
                    if not c:
                        continue
                    if caps & CAP_OPUS:
                        rate = OPUS_RATE_REMOTE if remote else OPUS_RATE_LAN
                        if not enc or enc_rate != rate:
                            enc, enc_rate = opus_encoder(rate), rate
                        frame = av.AudioFrame(format='s16', layout='stereo', samples=len(chunk) // 4)
                        frame.sample_rate, frame.pts = AUDIO_RATE, seq * (len(chunk) // 4)
                        frame.planes[0].update(chunk)
                        for pkt in enc.encode(frame):
                            self.send_to(c, AUDIO_OPUS, struct.pack('<I', seq) + bytes(pkt))
                    else:
                        self.send_to(c, 3, struct.pack('<IH', seq, len(chunk) // 4) + chunk)
                    seq += 1
                    now = time.monotonic()
                    if now >= stats_at:
                        with self.audio_tx_lock:
                            n, wait, wait_max, tx, tx_max = self.audio_tx
                            self.audio_tx = [0, 0.0, 0.0, 0.0, 0.0]
                        if n:
                            log('[audio tx] %d packets, lock wait %.2f/%.1f ms avg/max, send %.2f/%.1f ms avg/max, '
                                'rx_gap max %.1f ms >40 %d' % (
                                    n, wait * 1000 / n, wait_max * 1000, tx * 1000 / n, tx_max * 1000,
                                    rx_gap_max * 1000, rx_over40))
                        rx_gap_max, rx_over40 = 0.0, 0
                        stats_at = now + 10
                return
            except (EOFError, OSError) as e:
                if self.dead.is_set():
                    return
                if time.monotonic() - started_at > 15.0:
                    fails, backoff = 0, 0.5
                fails += 1
                if fails > 5:
                    log('audio ended: giving up after %d restarts' % (fails - 1))
                    return
                log('audio ended (%s: %s); restarting sndcpy in %.1f s' % (type(e).__name__, e, backoff))
                cap.stop(restore_vol=False)
                if self.dead.wait(backoff):
                    return
                backoff = min(backoff * 2.0, 8.0)
                try:
                    if fails == 1:
                        getattr(cap, 'restart', cap.start)()
                    else:
                        cap.start()
                except Exception as err:
                    log('audio restart failed:', err)
                    continue
                if self.dead.is_set():
                    cap.stop(restore_vol=False)
                    return
                if on_restarted:
                    on_restarted()
                started_at = time.monotonic()
                silent_since = None

    def send_to(self, c, typ, payload):
        waiting = time.monotonic()
        audio = typ in (3, AUDIO_OPUS)
        if audio:
            with self.audio_priority:
                self.audio_waiters += 1
        try:
            with self.send_lock:
                locked = time.monotonic()
                c.sendall(struct.pack('<IB', len(payload) + 1, typ) + payload)
            sent = time.monotonic()
            if audio:
                with self.audio_tx_lock:
                    self.audio_tx[0] += 1
                    self.audio_tx[1] += locked - waiting
                    self.audio_tx[2] = max(self.audio_tx[2], locked - waiting)
                    self.audio_tx[3] += sent - locked
                    self.audio_tx[4] = max(self.audio_tx[4], sent - locked)
            return True
        except OSError as e:
            log('[net] send:', e)
            self.drop(c)
            return False
        finally:
            if audio:
                with self.audio_priority:
                    self.audio_waiters -= 1
                    self.audio_priority.notify_all()

    def on_device_clipboard(self, text):
        data = utf8_truncate(text.encode('utf-8'), CLIPBOARD_MAX)
        if not data:
            return
        with self.clip_lock:
            if data == self.last_clipboard:
                return
            self.last_clipboard = data
        if self.send_phone(CLIPBOARD, data):
            log('clipboard to the phone: %d bytes' % len(data))

    def send_phone(self, typ, payload):
        """to the phone attached now, if any"""
        c = self.client
        return c is not None and self.send_to(c, typ, payload)

    def wants_files(self):
        """a phone that takes the device's downloads is attached"""
        return self.client is not None and bool(self.caps & proto.CAP_FILES)

    # --- phone
    def attach(self, c, early=b'', remote=None):
        c.setblocking(True)  # a socket from the hub may carry O_NONBLOCK
        # the app sends at least a keepalive every 2 s: silence means the
        # phone vanished (Wi-Fi gone), and the idle timer must start
        c.settimeout(PHONE_SILENCE)
        try:
            c.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        except OSError:
            pass
        with self.cv:
            old, self.client = self.client, c
            self.idle_since = None
            self.credits = CREDITS
            self.sent_gen = -1  # a fresh connection always gets a whole frame
            self.caps, self.client_y, self.saving = 0, None, False
            if remote is not None:  # the hub says whether it came through the bridge
                self.remote = remote
            else:  # older hand-overs: the bridge connects to the hub from this host
                try:
                    peer = c.getpeername()
                    self.remote = isinstance(peer, tuple) and peer[0] in ('127.0.0.1', '::1', '::ffff:127.0.0.1')
                except OSError:
                    self.remote = False
            self.video = self.force_box = None
            self.h264_out.clear()
            self.next_send = 0.0
            self.qos.reset()
            self.hist = []
        if old:
            self.drop(old)
        log('[net] phone attached' + (' through the bridge' if self.remote else ''))
        rate = AUDIO_RATE if self.audio else 0  # 0: the client opens no audio device
        hello = struct.pack('<HIH', proto.VERSION, rate, 3000) + self.title.encode()
        self.send_to(c, proto.HELLO, hello)
        self.send_to(c, proto.MODE, b'\x01')  # MODE 1: keys as text
        threading.Thread(target=self.read_loop, args=(c, early), daemon=True).start()
        with self.cv:
            self.cv.notify_all()

    def drop(self, c):
        with self.cv:
            if self.client is c:
                self.client = None
                self.idle_since = time.monotonic()
                log('[net] phone gone')
                self.files.abort()  # its unfinished uploads
        try:
            c.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass

    def read_loop(self, c, buf):
        down, last = [False, False], [(0, 0), (0, 0)]  # finger 0, finger 1 (a pinch)
        try:
            while True:
                while len(buf) >= 5:
                    ln, typ = struct.unpack('<IB', buf[:5])
                    if ln < 1 or ln > (proto.FILE_CHUNK + 16 if typ == proto.FILE_DATA else 4096):
                        raise EOFError
                    if len(buf) < 4 + ln:
                        break
                    body, buf = buf[5:4 + ln], buf[4 + ln:]
                    if typ == 11:  # ACK
                        ack_seq = struct.unpack('<I', body[:4])[0] if len(body) >= 4 else None
                        changed = False
                        summary = None
                        with self.cv:
                            if self.client is c:
                                self.credits = min(self.max_credits(), self.credits + 1)
                                if ack_seq is not None:
                                    if self.using_h264():
                                        changed = self.qos.on_ack_h264(ack_seq, time.monotonic())
                                        if changed:
                                            summary = self.qos.h264_summary()
                                    else:
                                        changed = self.qos.on_ack(ack_seq, time.monotonic())
                                        if changed:
                                            summary = self.qos.summary()
                                self.cv.notify_all()
                        if changed:
                            log('[qos] %s' % summary)
                    elif typ == 10 and len(body) >= 11:  # INPUT: touch snapshot
                        _, _, tx, ty, t = struct.unpack('<IHHHB', body[:11])
                        fingers = [(t, tx, ty)]
                        if len(body) >= 16:  # a second finger
                            tx2, ty2, t2 = struct.unpack('<HHB', body[11:16])
                            fingers.append((t2, tx2, ty2))
                        for i, (t, tx, ty) in enumerate(fingers):
                            pointer = -2 if i == 0 else 1
                            if t and not down[i]:
                                self.dev.touch(0, tx, ty, pointer)
                                down[i], last[i] = True, (tx, ty)
                            elif t and (tx, ty) != last[i]:
                                self.dev.touch(2, tx, ty, pointer)
                                last[i] = (tx, ty)
                            elif not t and down[i]:
                                self.dev.touch(1, *last[i], pointer)
                                down[i] = False
                        # a drag moves the page with it; a pinch does not
                        self.finger_y = last[0][1] if down[0] and not down[1] else None
                    elif typ == 15 and len(body) >= 8:  # KEY
                        sym, mods = struct.unpack('<II', body[:8])
                        if sym in KEYMAP:
                            self.dev.key(KEYMAP[sym])
                        elif 0x20 <= sym < 0xF000 or 0xF900 <= sym < 0x110000:
                            self.dev.text(chr(sym))
                    elif typ == REFRESH:  # the phone could not apply a partial frame (or needs an IDR)
                        log('[net] phone asked for a refresh')
                        with self.cv:
                            if self.client is c:
                                if self.using_h264():
                                    self.seed_h264()
                                else:
                                    self.sent_gen, self.client_y, self.video = -1, None, None
                                    self.cv.notify_all()
                    elif typ == CAPS and len(body) >= 4:
                        with self.cv:
                            if self.client is c:
                                was_h264 = self.using_h264()
                                self.caps = struct.unpack('<I', body[:4])[0]
                                now_h264 = self.using_h264()
                                if now_h264 and not was_h264:
                                    self.credits = max(self.credits, CREDITS_H264)
                                    self.seed_h264()
                                elif was_h264 and not now_h264:
                                    self.credits = min(self.credits, CREDITS)
                                    self.h264_out.clear()
                                    self.sent_gen = -1
                                    self.client_y = None
                                    self.video = None
                                    self.cv.notify_all()
                        log('[net] phone caps 0x%x' % self.caps)
                    elif typ == proto.POWER and body:
                        with self.cv:
                            if self.client is c:
                                self.saving = body[0] == 1
                        log('[net] phone battery saving %s' % ('on' if body[0] == 1 else 'off'))
                    elif typ == CLIPBOARD and body:
                        with self.clip_lock:
                            self.last_clipboard = body
                        self.dev.set_clipboard(body.decode('utf-8', 'replace'))
                        log('clipboard from the phone: %d bytes' % len(body))
                    elif typ == QUIT:
                        log('the app was closed: stopping the session')
                        if self.on_quit:
                            self.on_quit()
                        raise EOFError
                    elif typ == proto.FILE_DATA:
                        self.files.data(body)
                    elif typ == proto.FILE_BEGIN:
                        self.files.begin(body)
                    elif typ == proto.FILE_END:
                        self.files.end(body)
                    elif typ == proto.FILE_ACCEPT:
                        self.files.accept(body, functools.partial(self.send_to, c))
                    elif typ == proto.FILE_SAVED:  # adb rm: off this thread
                        threading.Thread(target=self.files.saved, args=(body,), daemon=True).start()
                    elif typ in (proto.LIST_APPS, proto.ADD_APP, proto.REMOVE_APP):
                        if self.on_command:  # listing the device's apps takes seconds
                            threading.Thread(target=self.on_command, args=(c, typ, body), daemon=True).start()
                    elif typ == 16 and body:  # NAV
                        if body[0] == NAV_BACK:
                            self.dev.key(4)
                        elif body[0] == NAV_HOME:
                            self.dev.key(3)
                        elif body[0] == NAV_APP:
                            self.dev.start_app(self.app)
                        elif body[0] in (proto.NAV_ZOOM_OUT, proto.NAV_ZOOM_IN):  # it takes ~0.3 s
                            threading.Thread(target=self.dev.pinch, args=(body[0] == proto.NAV_ZOOM_IN,),
                                             daemon=True).start()
                d = c.recv(4096)
                if not d:
                    raise EOFError
                buf += d
        except socket.timeout:
            log('[net] nothing from the phone for %d s' % PHONE_SILENCE)
        except (EOFError, OSError):
            pass
        for i in (0, 1):
            if down[i]:
                self.dev.touch(1, *last[i], -2 if i == 0 else 1)
        self.drop(c)


class Service:
    """One device session at a time, started when a phone arrives and
    stopped (device settings restored) after --idle seconds without one."""

    def __init__(self, a, profiles, default):
        self.a, self.profiles, self.default = a, profiles, default
        self.lock = threading.Lock()
        self.dev = self.stream = self.audio = None
        self.prof = self.prof_p = None  # profile of the running session (name, settings)
        self.mtime = self.profiles_mtime()
        self.notifier = None

    def profiles_mtime(self):
        try:
            return os.path.getmtime(self.a.apps)
        except OSError:
            return None

    def reload_if_changed(self):
        """profiles.json changed (an app added from a phone, `streamand apps`): reload it"""
        mt = self.profiles_mtime()
        if self.a.app or mt == self.mtime:
            return
        try:
            profiles, default = load_profiles(self.a)
        except (SystemExit, ValueError, OSError) as e:
            log('profiles not reloaded:', e)
            return
        self.mtime, self.profiles, self.default = mt, profiles, default
        if self.notifier:
            self.notifier.set_profiles(profiles)
        log('profiles:', ', '.join(profiles) or 'none', '| default', default)

    def apps_message(self, current, manage, added=None):
        return json.dumps({'current': current or '', 'default': self.default or '', 'manage': manage,
                           'added': added or '',
                           'apps': [{'name': n, 'title': q['title']} for n, q in self.profiles.items()]},
                          ensure_ascii=False).encode()

    def command(self, typ, body, manage, current, send):
        """LIST_APPS / ADD_APP / REMOVE_APP from a phone; send(type, payload) answers"""
        if not manage:
            log('apps: this phone may not change the list (a key for some profiles only)')
            return
        try:
            if typ == proto.LIST_APPS:
                have = {p['app'] for p in self.profiles.values()}
                found = [dict(x, added=x['package'] in have) for x in apps.installed(adb_any)]
                send(proto.INSTALLED, json.dumps({'apps': found}, ensure_ascii=False).encode())
                log('apps: %d on the device sent' % len(found))
                return
            arg = body.decode('utf-8', 'replace').strip()
            added = None
            if typ == proto.ADD_APP:
                title = next((x['title'] for x in apps.installed(adb_any) if x['package'] == arg), '')
                if not title:
                    raise RuntimeError('%s is not on the device' % arg)
                added = apps.add(arg, title)
            elif apps.remove(arg):
                with self.lock:
                    if self.prof == arg:
                        self._stop()
            self.reload_if_changed()
            send(proto.APPS, self.apps_message(current, manage, added))
        except Exception as e:
            log('apps:', type(e).__name__, e)

    def running(self):
        return self.stream is not None and not self.stream.dead.is_set()

    def _start_audio_async(self, dev, stream):
        audio = AudioCapture()
        self.audio = audio  # _stop() will wait for an in-flight start()

        def start_audio():
            try:
                audio.start()
            except Exception as e:
                log('no audio:', e)
                audio.stop()
                with self.lock:
                    if not stream.dead.is_set() and self.audio is audio:
                        self.audio = None
                        dev.start_app(stream.app)
                return

            def bring_front():
                with self.lock:
                    if not stream.dead.is_set() and self.dev is dev:
                        dev.start_app(stream.app)

            # Serialize the foreground handoff with session stop/switch:
            # otherwise a late sndcpy startup could reopen an old app.
            with self.lock:
                if stream.dead.is_set() or self.audio is not audio:
                    audio.stop()
                    return
                # sndcpy briefly takes the foreground on Android.
                dev.start_app(stream.app)
                threading.Thread(target=stream.audio_loop, args=(audio, bring_front), daemon=True).start()

        threading.Thread(target=start_audio, daemon=True).start()
        return audio

    def ensure(self, name, remote=False):
        with self.lock:
            if self.running() and self.prof == name:
                return self.stream
            a, p = self.a, self.profiles[name]
            if self.running():
                old_p = self.prof_p or {}
                old_app = old_p.get('app')
                old_keep = old_p.get('keep_app', False)
                upd = []
                if p['dpi'] != old_p.get('dpi'):
                    upd.append('wm density %d' % p['dpi'])
                    self.dev.dpi = p['dpi']
                if p['font_scale'] != old_p.get('font_scale'):
                    upd.append('settings put system font_scale %s' % p['font_scale'])
                    self.dev.font_scale = p['font_scale']
                if upd:
                    adb('shell', '\n'.join(upd), timeout=5)
                self.stream.app = p['app']
                self.stream.title = p['title']
                self.stream.audio = bool(p['audio'])
                self.prof, self.prof_p = name, p
                self.dev.start_app(p['app'], restart=p['restart'])
                if p['audio'] and self.audio is None:
                    self._start_audio_async(self.dev, self.stream)
                elif not p['audio'] and self.audio is not None:
                    old_audio, self.audio = self.audio, None
                    threading.Thread(target=old_audio.stop, daemon=True).start()
                new_app = p['app']

                def cleanup_old():
                    time.sleep(0.5)
                    cmds = []
                    if old_app and old_app != new_app and not old_keep and re.fullmatch(r'[A-Za-z0-9_.]+', old_app):
                        cmds.append('am kill ' + old_app)
                    cmds.append('am kill-all')
                    adb('shell', '\n'.join(cmds), timeout=5)

                threading.Thread(target=cleanup_old, daemon=True).start()
                log('switching to', p['app'], 'as', p['title'], 'with audio' if p['audio'] else '')
                return self.stream
            kept = self._stop(restore=False)  # dead session, if any
            pick_device(self.a.serial)
            self.prof_p = p
            bitrate = a.bitrate
            dev = Device(a.size, p['dpi'], a.fps, bitrate, p['font_scale'], not a.no_immersive, kept)
            stream = Stream(dev, p['app'], p['title'], a.quality, p['audio'],
                            max_fps=a.fps, allow_h264=not a.no_h264)
            dev.on_clipboard = stream.on_device_clipboard
            audio = None
            try:
                dev.start()
                threading.Thread(target=stream.decode_loop, daemon=True).start()
                threading.Thread(target=stream.send_loop, daemon=True).start()
                threading.Thread(target=stream.files.watch, args=(stream.dead, stream.wants_files),
                                 daemon=True).start()
                if not a.no_hw_keyboard:
                    dev.hw_keyboard()
                # Launch the app before sndcpy setup. Audio startup can take
                # seconds (first install / Android media projection); keep it
                # off the time-to-first-picture path.
                dev.start_app(p['app'], restart=p['restart'])
                if p['audio']:
                    audio = self._start_audio_async(dev, stream)
                threading.Thread(target=dev.follow_orientation, args=(stream.dead,), daemon=True).start()
                if not a.keep_screen_on:
                    dev.display_power(False)
                if not stream.ready.wait(15):
                    raise RuntimeError('no picture from the device')
            except Exception:
                stream.dead.set()
                if audio:
                    audio.stop()
                dev.stop()
                raise
            self.dev, self.stream, self.audio, self.prof = dev, stream, audio, name
            log('streaming', p['app'], 'as', p['title'], 'with audio' if audio else '')
            return stream

    def _stop(self, restore=True):
        """restore=False: the device's display keeps the session's settings
        (an app switch); returns True when it did"""
        kept = False
        if self.stream:
            self.stream.dead.set()
            with self.stream.cv:
                self.stream.cv.notify_all()
        if self.audio:
            self.audio.stop()
        if self.dev:
            kept = self.dev.stop(restore)
            p = self.prof_p or {}  # (it may have been removed from the profiles meanwhile)
            if p and not p['keep_app']:
                # nobody is watching any more: don't leave e.g. a bank app
                # unlocked on the device; the next session asks for its PIN
                close_app(p['app'])
            log('session stopped')
        self.dev = self.stream = self.audio = self.prof = self.prof_p = None
        return kept

    def stop(self):
        with self.lock:
            self._stop()

    def phone(self, c, early=b'', name=None, remote=None, manage=False):
        # the app's first message after ROUTE: QUIT when it was closed (then
        # the device session ends now), else INPUT at once (no real delay)
        self.reload_if_changed()
        if name == LOBBY:
            return self.lobby(c, early, None, manage)
        name = name or self.default
        p = self.profiles.get(name) if name else None
        if not p:
            return self.lobby(c, early, name, manage)
        if not early:
            c.settimeout(0.3)
            try:
                early = c.recv(4096)
            except OSError:
                pass
            c.settimeout(None)
        if early[4:5] == bytes([QUIT]):
            with self.lock:
                if self.prof == name:  # not another app's session
                    log('the app was closed: stopping the session')
                    self._stop()
            c.close()
            return
        if not (self.running() and self.prof == name):
            proto.notice(c, p['title'], [text('starting', p['title'])])
        try:
            stream = self.ensure(name, remote=bool(remote))
        except Exception as e:
            log('start failed:', e)
            proto.notice(c, p['title'], text('no_device'))
            proto.close_gently(c, 5)  # long enough to read it; the phone retries after
            return
        stream.on_quit = lambda: threading.Thread(target=self.stop, daemon=True).start()
        stream.on_command = lambda c2, typ, body: self.command(
            typ, body, manage, name, lambda t, pl: stream.send_to(c2, t, pl))
        stream.attach(c, early, remote)
        # the profiles, so the phone can offer them (older clients ignore it)
        stream.send_to(c, proto.APPS, self.apps_message(name, manage))

    def lobby(self, c, early, name, manage):
        """no app to show (none yet, this one is gone, or name None: the
        phone asked for the lobby): a message and the list, and the phone's
        commands, until it switches app or goes away. The phone keeps the
        connection (keepalives), so it does not retry every few seconds."""
        log('no apps yet' if not self.profiles else 'unknown profile %r' % name if name else 'lobby')
        lock = threading.Lock()

        def send(typ, payload):
            with lock:
                c.sendall(proto.pack(typ, payload))
        try:
            c.setblocking(True)
            with lock:
                c.sendall(proto.notice_bytes('StreamAnd', text('no_apps') if not self.profiles
                                             else text('no_profile', name) if name else text('choose')))
            send(proto.APPS, self.apps_message('', manage))
            c.settimeout(PHONE_SILENCE)
            buf = early
            while True:
                while len(buf) >= 5:
                    ln, typ = struct.unpack('<IB', buf[:5])
                    if ln < 1 or ln > 4096:
                        raise EOFError
                    if len(buf) < 4 + ln:
                        break
                    body, buf = buf[5:4 + ln], buf[4 + ln:]
                    if typ in (proto.LIST_APPS, proto.ADD_APP, proto.REMOVE_APP):
                        threading.Thread(target=self.command, args=(typ, body, manage, '', send), daemon=True).start()
                    elif typ == QUIT:
                        raise EOFError
                d = c.recv(4096)
                if not d:
                    break
                buf += d
        except (OSError, EOFError):
            pass
        c.close()

    def idle_loop(self):
        retry_at = 0
        while True:
            time.sleep(5)
            self.reload_if_changed()
            # a session that is starting holds the lock for up to ~30 s:
            # skip this round instead of waiting behind it
            if not self.lock.acquire(blocking=False):
                continue
            try:
                s = self.stream
                if (self.a.idle and s and s.idle_since is not None
                        and time.monotonic() - s.idle_since > self.a.idle):
                    log('no phone for %d s' % self.a.idle)
                    self._stop()
                elif (not self.running() and time.monotonic() > retry_at
                      and (os.path.exists(STATE) or os.path.exists(VOLUME_STATE))):
                    # settings left on the device (it was away): restore them
                    # once it is back
                    retry_at = time.monotonic() + 30
                    try:
                        pick_device(self.a.serial)
                    except RuntimeError:
                        continue
                    restore_display()
                    restore_volume()
            except Exception as e:  # never let this thread die
                log('idle loop:', type(e).__name__, e)
            finally:
                self.lock.release()


def area(b):
    return (b[2] - b[0]) * (b[3] - b[1])


def union(a, b):
    return min(a[0], b[0]), min(a[1], b[1]), max(a[2], b[2]), max(a[3], b[3])


def inside(b, v):
    return b[0] >= v[0] and b[1] >= v[1] and b[2] <= v[2] and b[3] <= v[3]


def overlaps(b, v):
    return b[0] < v[2] and v[0] < b[2] and b[1] < v[3] and v[1] < b[3]


def align32(b, w, h):
    """a video box: its half on the phone must stay 16-aligned"""
    return b[0] // 32 * 32, b[1] // 32 * 32, min(w, -(-b[2] // 32) * 32), min(h, -(-b[3] // 32) * 32)


def box_desc(b):
    """(width, height, x, y) for the log"""
    return b[2] - b[0], b[3] - b[1], b[0], b[1]


def utf8_truncate(data, limit):
    """truncate UTF-8 bytes to at most limit without splitting a character"""
    if len(data) <= limit:
        return data
    end = limit
    while end > 0 and (data[end] & 0xC0) == 0x80:
        end -= 1
    return data[:end]


def h264_encoder(w, h, bitrate, fps):
    """Low-latency single-slice Annex-B H.264 encoder for congestion ABR."""
    ctx = av.CodecContext.create('libx264', 'w')
    ctx.width, ctx.height = w, h
    ctx.pix_fmt = 'yuv420p'
    ctx.time_base = Fraction(1, max(1, fps))
    ctx.bit_rate = bitrate
    ctx.thread_count = 1
    kbps = max(200, bitrate // 1000)
    buf_kb = max(150, kbps // 2)
    ctx.options = {
        'preset': 'ultrafast',
        'tune': 'zerolatency',
        'x264-params': 'sliced-threads=0:slices=1:repeat-headers=1:keyint=%d:'
                       'vbv-maxrate=%d:vbv-bufsize=%d:rc-lookahead=0:bframes=0:sync-lookahead=0'
                       % (max(30, fps * 2), kbps, buf_kb),
    }
    ctx.open()
    return ctx


def h264_nal_info(pkt):
    """Return (sps_pps_bytes, is_idr) for an Annex-B H.264 packet."""
    n = len(pkt)
    starts = []
    i = 0
    while i + 3 < n:
        if pkt[i] == 0 and pkt[i + 1] == 0 and pkt[i + 2] == 1:
            nal_start = i - 1 if (i > 0 and pkt[i - 1] == 0) else i
            starts.append((nal_start, pkt[i + 3] & 31))
            i += 3
        else:
            i += 1
    cfg = bytearray()
    is_idr = False
    for idx, (s, t) in enumerate(starts):
        e = starts[idx + 1][0] if idx + 1 < len(starts) else n
        if t in (7, 8):
            cfg.extend(pkt[s:e])
        elif t == 5:
            is_idr = True
    return bytes(cfg), is_idr


def read_device_message(read_fn):
    """parse one scrcpy DeviceMessage (big-endian)"""
    typ = read_fn(1)[0]
    if typ == DEVICE_MSG_CLIPBOARD:
        ln, = struct.unpack('>I', read_fn(4))
        if ln > DEVICE_MSG_MAX_CLIPBOARD:
            raise ValueError('clipboard too large: %d' % ln)
        return ('clipboard', read_fn(ln).decode('utf-8', 'replace'))
    if typ == DEVICE_MSG_ACK_CLIPBOARD:
        seq, = struct.unpack('>Q', read_fn(8))
        return ('ack_clipboard', seq)
    if typ == DEVICE_MSG_UHID_OUTPUT:
        uid, dlen = struct.unpack('>HH', read_fn(4))
        return ('uhid', uid, read_fn(dlen))
    raise ValueError('unknown device message %d' % typ)


def opus_encoder(rate):
    ctx = av.CodecContext.create('libopus', 'w')
    ctx.sample_rate, ctx.layout, ctx.format, ctx.bit_rate = AUDIO_RATE, 'stereo', 's16', rate
    ctx.options = {'application': 'lowdelay', 'frame_duration': '20'}
    return ctx


def dirty_boxes(y, ref, max_boxes=4):
    """16-aligned (x0, y0, x1, y1) boxes around the changes from ref to y:
    one per band of changed block rows (at most max_boxes, the closest bands
    merged), so a header and the strip at the bottom do not make one box
    over the whole page. None: nothing changed; 'full': most of it did."""
    w, h = y.size
    if w % 16 or h % 16:  # the phone pastes whole 16x16 blocks only
        return 'full'
    blocks = ImageChops.difference(y, ref).reduce(16).point(lambda p: 255 if p > REGION_DIFF else 0)
    if not blocks.getbbox():
        return None
    bw, bh = blocks.size
    bands = []  # [row0, row1, x0, x1] in blocks
    for r in range(bh):
        b = blocks.crop((0, r, bw, r + 1)).getbbox()
        if not b:
            continue
        if bands and bands[-1][1] == r:
            last = bands[-1]
            last[1], last[2], last[3] = r + 1, min(last[2], b[0]), max(last[3], b[2])
        else:
            bands.append([r, r + 1, b[0], b[2]])
    while len(bands) > max_boxes:  # merge the two bands with the smallest gap
        i = min(range(len(bands) - 1), key=lambda i: bands[i + 1][0] - bands[i][1])
        a, b = bands[i], bands.pop(i + 1)
        a[1], a[2], a[3] = b[1], min(a[2], b[2]), max(a[3], b[3])
    boxes = [(x0 * 16, r0 * 16, x1 * 16, r1 * 16) for r0, r1, x0, x1 in bands]
    if sum(area(b) for b in boxes) > REGION_MAX * w * h:
        return 'full'
    return boxes


scroll_debug = {}  # why the last find_scroll() found nothing (for the [scroll] log)


def find_scroll(y, ref, hint=0, odd=True):
    """(d0, d1, dy): the phone's rows d0-dy..d1-dy, moved by dy, match the
    new picture's rows d0..d1; or None. Shifts up to a third of the height
    either way. d0 and d1 are even; dy may be odd (browsers scroll by 17 px
    too: with even shifts only, every second scroll left all the text edges
    1 px off). The phone moves the chroma rows by dy / 2 rounded. odd=False:
    even shifts only (a phone without CAP_ODD_MOVE).

    The middle third of the new picture is compared with the old one at
    each shift, always over the same pixels (a mean over the whole overlap
    favoured large shifts, whose small overlap is mostly blank page).
    hint, the previous frame's dy (a scroll keeps a similar speed), is tried
    first at full size. Otherwise a small copy (1/8 wide, 1/4 high)
    proposes CANDIDATES shifts and the full size picks: shrunk, lines of
    text all look alike and the best small shift was often a wrong one."""
    w, h = y.size
    a = h // 3
    strip = y.crop((0, a, w, 2 * a))

    def fcost(d):  # full size, |d| <= a
        return ImageStat.Stat(ImageChops.difference(strip, ref.crop((0, a - d, w, 2 * a - d)))).mean[0]

    still = fcost(0)
    if still < 1:  # the middle did not change: not a scroll (or a blank one)
        scroll_debug.update(still=still, best=0, dy=0, why='middle unchanged')
        return None
    step = 1 if odd else 2
    h0 = hint if odd else hint - hint % 2
    best = min(((fcost(d), d) for d in range(h0 - 4, h0 + 5, step) if d and abs(d) <= a),
               default=None) if hint else None
    if not best or best[0] > 0.3 * still:
        scroll_debug['whole'] = 1  # counted in [stats]: the slow path
        sw, sh = w // 8, h // 4
        sy, sr = y.resize((sw, sh), Image.BOX), ref.resize((sw, sh), Image.BOX)
        sa = sh // 3
        sstrip = sy.crop((0, sa, sw, 2 * sa))
        coarse = sorted((ImageStat.Stat(ImageChops.difference(
            sstrip, sr.crop((0, sa - d, sw, 2 * sa - d)))).mean[0], d) for d in range(-sa, sa + 1) if d)
        fine = [4 * d + e for _, d in coarse[:CANDIDATES] for e in range(-2, 3, step)]
        best = min((fcost(d), d) for d in fine if d and abs(d) <= a)
    if best[0] > 0.5 * still:
        scroll_debug.update(still=still, best=best[0], dy=best[1], why='no shift fits')
        return None
    dy = best[1]
    # rows that match once moved: the band (a fixed header or footer does not)
    if dy >= 0:
        rows = ImageChops.difference(y.crop((0, dy, w, h)), ref.crop((0, 0, w, h - dy)))
    else:
        rows = ImageChops.difference(y.crop((0, 0, w, h + dy)), ref.crop((0, -dy, w, h)))
    means = list(rows.reduce((w, 1)).tobytes())  # one mean per row ('L')
    match = [m <= SCROLL_ROW_DIFF for m in means]
    # From the first to the last matching row: a fixed header or footer only
    # trims the ends. Rows that do not match inside (a picture resampled at
    # a fractional scroll position) go out as regions afterwards; a
    # contiguous run only often stopped at ~130 rows.
    if True not in match:
        scroll_debug.update(still=still, best=best[0], dy=dy, why='no row matches')
        return None
    first, last = match.index(True), len(match) - match[::-1].index(True)
    off = max(dy, 0)  # destination rows of the band
    d0, d1 = first + off, last + off
    d0, d1 = d0 + d0 % 2, d1 - d1 % 2
    if d1 - d0 < SCROLL_MIN_BAND or sum(match[first:last]) < 0.5 * (last - first):
        scroll_debug.update(still=still, best=best[0], dy=dy, why='band %d-%d, %d rows match' % (
            d0, d1, sum(match[first:last])))
        return None
    return d0, d1, dy


def apply_move(ref, move):
    """ref with the rows of move shifted, as the phone will do"""
    d0, d1, dy = move
    out = ref.copy()
    out.paste(ref.crop((0, d0 - dy, ref.size[0], d1 - dy)), (0, d0))
    return out


def luma(f, raw=None):
    """the frame's Y plane as a Pillow 'L' image (the plane may be padded);
    raw: its bytes, when already copied"""
    p = f.planes[0]
    img = Image.frombuffer('L', (p.line_size, f.height), raw or bytes(p), 'raw', 'L', 0, 1)
    return img if p.line_size == f.width else img.crop((0, 0, f.width, f.height))


def load_profiles(a):
    """profiles.json ({name: {app, title, dpi, ...}}), or one profile from the command line"""
    base = {'app': a.app, 'title': a.title, 'dpi': a.dpi, 'font_scale': a.font_scale,
            'restart': not a.no_restart, 'keep_app': a.keep_app, 'audio': False, 'notify': False}
    if a.app:
        return {'default': base}, 'default'
    if not os.path.exists(a.apps):
        return {}, None  # none yet: phones add them (swipe down, "Add an app")
    with open(a.apps) as f:
        found = json.load(f)
    profiles = {}
    for name, p in found.items():
        unknown = set(p) - set(PROFILE_KEYS)
        if unknown:
            raise SystemExit('%s: unknown keys %s in %r' % (a.apps, sorted(unknown), name))
        profiles[name] = dict(base, title=name)
        profiles[name].update(p)
    default = a.default if a.default in profiles else next(iter(profiles), None)
    return profiles, default


def serve_control(svc, path):
    """hand-overs from the hub, with the phone's fd: 1 + early bytes,
    2 + u8 n + profile name + early bytes, or 3 + u8 flags (bit 0: through
    the bridge, bit 1: the notification channel) + u8 n + profile name +
    early bytes. Without an fd, 0x10 + a command: "stop" ends every session
    and connection (streamand stop-all)."""
    try:
        os.unlink(path)
    except FileNotFoundError:
        pass
    os.makedirs(os.path.dirname(path), exist_ok=True)
    ls = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    ls.bind(path)
    ls.listen(4)
    log('hand-overs on', path)
    while True:
        conn, _ = ls.accept()
        try:
            msg, fds, _, _ = socket.recv_fds(conn, 65536, 1)
        except OSError as e:
            log('hand-over:', e)
            conn.close()
            continue
        conn.close()
        if not fds and msg == b'\x10stop':
            log('stop-all: ending every session and connection')
            svc.stop()
            svc.notifier.close_all()
            continue
        if fds and msg[:1] == b'\x03' and len(msg) >= 3 and msg[1] & 2:
            c = socket.socket(fileno=fds[0])
            svc.notifier.attach(c, msg[3 + msg[2]:])
            continue
        if fds and msg[:1] in (b'\x01', b'\x02', b'\x03'):
            name, remote, manage, early = None, None, False, msg[1:]
            if msg[:1] == b'\x02':
                n = msg[1]
                name, early = msg[2:2 + n].decode('utf-8', 'replace'), msg[2 + n:]
            elif msg[:1] == b'\x03':
                remote, manage, n = bool(msg[1] & 1), bool(msg[1] & 4), msg[2]
                name, early = msg[3:3 + n].decode('utf-8', 'replace'), msg[3 + n:]
            c = socket.socket(fileno=fds[0])
            c.setblocking(True)
            threading.Thread(target=svc.phone, args=(c, early, name or None, remote, manage), daemon=True).start()
        else:
            for fd in fds:
                os.close(fd)


def serve_tcp(svc, port):
    ls = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    ls.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    ls.bind(('127.0.0.1', port))  # no AUTH here: never on the network
    ls.listen(2)
    log('test listener on port', port)
    while True:
        c, a = ls.accept()
        log('[net] test client', a[0])
        threading.Thread(target=svc.phone, args=(c,), daemon=True).start()


def main(argv=None):
    ap = argparse.ArgumentParser(prog='streamand android')
    ap.add_argument('--control', default=ANDROID_SOCK, help='unix socket for hand-overs from the hub')
    ap.add_argument('--listen', type=int, help='test: also a plain TCP port on 127.0.0.1, without AUTH')
    ap.add_argument('--apps', default=PROFILES, help='profiles file (default %(default)s)')
    ap.add_argument('--default', help='profile for ROUTE "android" (default: the first one)')
    ap.add_argument('--serial', help='the Android device to use (adb devices); needed with more than one')
    ap.add_argument('--idle', type=int, default=300, help='stop the session after this long without a phone (0: never)')
    ap.add_argument('--app', help='a single app (package name) instead of the profiles file')
    ap.add_argument('--title', default='Android')
    ap.add_argument('--size', type=int, default=720)
    ap.add_argument('--dpi', type=int, default=272)
    ap.add_argument('--fps', type=int, default=60)
    ap.add_argument('--bitrate', type=int, default=2000000)
    ap.add_argument('--no-h264', action='store_true', help='disable raw H.264 passthrough (always transcode to JPEG)')
    ap.add_argument('--quality', type=int, default=80)
    ap.add_argument('--font-scale', type=float, default=1.15)
    ap.add_argument('--no-immersive', action='store_true', help='keep the status bar')
    ap.add_argument('--no-hw-keyboard', action='store_true', help="keep Android's on-screen keyboard")
    ap.add_argument('--no-restart', action='store_true', help='do not force-stop the app on start')
    ap.add_argument('--keep-app', action='store_true', help='leave the app running when the session ends')
    ap.add_argument('--keep-screen-on', action='store_true', help="leave the device's own panel on")
    a = ap.parse_args(argv)

    global WANTED_SERIAL
    WANTED_SERIAL = a.serial
    profiles, default = load_profiles(a)
    svc = Service(a, profiles, default)
    svc.notifier = notify.Notifier(adb_any, profiles)
    done = threading.Event()

    def on_term(*_):
        done.set()
    signal.signal(signal.SIGTERM, on_term)
    signal.signal(signal.SIGINT, on_term)

    if os.path.exists(STATE) or os.path.exists(VOLUME_STATE):
        log('restoring the device after an unclean exit')  # or later, in the idle loop
        try:
            pick_device(a.serial or (load_state(STATE) or {}).get('serial'))
            restore_display()
            restore_volume()
        except (RuntimeError, AttributeError) as e:
            log('not now:', e)
    threading.Thread(target=svc.idle_loop, daemon=True).start()
    svc.notifier.start()
    threading.Thread(target=serve_control, args=(svc, a.control), daemon=True).start()
    if a.listen:
        threading.Thread(target=serve_tcp, args=(svc, a.listen), daemon=True).start()
    log('streamand android ready:', ', '.join('%s (%s%s)' % (n, p['app'], ', audio' if p['audio'] else '')
                                         for n, p in profiles.items()), '| default', default)
    try:
        done.wait()
    finally:
        try:
            os.unlink(a.control)
        except FileNotFoundError:
            pass
        svc.stop()
        svc.notifier.close_all()
        log('stopped')

