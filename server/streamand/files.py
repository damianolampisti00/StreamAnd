# SPDX-License-Identifier: GPL-3.0-or-later
"""Files between the phone and the Android device (docs/protocol.md, Files).

Uploads: the phone sends a file (FILE_BEGIN, FILE_DATA..., FILE_END); it goes
to Download/StreamAnd on the device, and Android's file picker lists it first
under Recent, so a web page's "attach" finds it at once.

Downloads: during a session the device's Download folder is looked at every
few seconds; a new file (its size steady for one look) is offered to the
phone (FILE_OFFER), and streamed to it on FILE_ACCEPT."""
import json
import mimetypes
import os
import re
import shlex
import struct
import subprocess
import tempfile
import threading
import urllib.parse

from . import proto
from .config import DATA, log, text

MAX_FILE = 100 * 1024 * 1024
DEVICE_DIR = '/sdcard/Download'
UPLOAD_DIR = DEVICE_DIR + '/StreamAnd'
POLL = 3.0               # s between looks at the device's Download folder
KEEP_UPLOADS_MIN = 24 * 60  # uploads older than this go away from the device
PARTIAL = ('.part', '.crdownload', '.tmp', '.download', '.pending')
UPLOAD_TMP = os.path.join(DATA, 'uploads')


def safe_name(name):
    """a plain file name: no folders, nothing a shell or a file system minds"""
    name = name.replace('\\', '/').rsplit('/', 1)[-1]
    name = re.sub(r'[\x00-\x1f\x7f"$`\'*?<>|:;&]', '_', name).strip(' .')
    if len(name) > 120:
        stem, ext = os.path.splitext(name)
        name = stem[:120 - len(ext[:12])] + ext[:12]
    return name or 'file'


def human(n):
    """1536 -> '1.5 KB'"""
    for unit in ('B', 'KB', 'MB'):
        if n < 1024:
            return '%d %s' % (n, unit) if unit == 'B' else '%.1f %s' % (n, unit)
        n /= 1024
    return '%.1f GB' % n


def parse_listing(out):
    """`stat -c '%F|%s|%Y|%n'` lines -> {name: (size, mtime)} of the regular files"""
    files = {}
    for line in out.splitlines():
        parts = line.split('|', 3)
        if len(parts) == 4 and parts[0].startswith('regular'):
            try:
                files[parts[3].rsplit('/', 1)[-1]] = (int(parts[1]), int(parts[2]))
            except ValueError:
                pass
    return files


def unique_name(name, taken):
    """name, or "stem (2).ext" and so on when the folder has it already"""
    stem, ext = os.path.splitext(name)
    n = 2
    while name in taken:
        name = '%s (%d)%s' % (stem, n, ext)
        n += 1
    return name


class Files:
    """one session's transfers. adb(*args, timeout=) -> CompletedProcess (text);
    argv() -> the adb command line, for binary output; send(typ, payload) -> bool
    sends to the phone attached now."""

    def __init__(self, adb, argv, send):
        self.adb, self.argv, self.send = adb, argv, send
        self.lock = threading.Lock()
        self.uploads = {}      # id -> [name, size, received, open temp file] (None: refused)
        self.offers = {}       # id -> (name, size, mtime)
        self.offered = set()   # (name, size, mtime) already offered
        self.seen = {}         # the folder when the session began: never offered
        self.prev = {}         # the last look, to see a file's size settle
        self.next_id = 1

    # --- phone -> device
    def begin(self, body):
        try:
            info = json.loads(body.decode('utf-8'))
            fid, size = int(info['id']), int(info['size'])
            name = safe_name(str(info['name']))
        except (ValueError, KeyError, TypeError, UnicodeDecodeError):
            log('[files] bad FILE_BEGIN')
            return
        if not 0 < size <= MAX_FILE:
            self.uploads[fid] = None  # its DATA is dropped
            self.result(fid, False, text('upload_big', name, human(MAX_FILE)))
            return
        os.makedirs(UPLOAD_TMP, mode=0o700, exist_ok=True)
        tmp = tempfile.NamedTemporaryFile(dir=UPLOAD_TMP, delete=False)
        with self.lock:
            old = self.uploads.pop(fid, None)
            self.uploads[fid] = [name, size, 0, tmp]
        if old:
            self._discard(old)
        log('[files] receiving %s (%s)' % (name, human(size)))

    def data(self, body):
        if len(body) < 4:
            return
        fid = struct.unpack('<I', body[:4])[0]
        with self.lock:
            up = self.uploads.get(fid)
            if not up:
                return
            up[2] += len(body) - 4
            if up[2] > up[1]:  # more than announced
                self.uploads[fid] = None
                self._discard(up)
                log('[files] %s: more data than announced' % up[0])
                return
            up[3].write(body[4:])

    def end(self, body):
        if len(body) < 5:
            return
        fid, status = struct.unpack('<IB', body[:5])
        with self.lock:
            up = self.uploads.pop(fid, None)
        if not up:
            return
        up[3].close()
        if status != 0 or up[2] != up[1]:
            os.unlink(up[3].name)
            log('[files] %s: cancelled or incomplete (%d of %d bytes)' % (up[0], up[2], up[1]))
            if status == 0:
                self.result(fid, False, text('upload_failed', up[0]))
            return
        threading.Thread(target=self._push, args=(fid, up[0], up[3].name), daemon=True).start()

    def abort(self):
        """the phone went away: its unfinished uploads are dropped"""
        with self.lock:
            ups, self.uploads = list(self.uploads.values()), {}
        for up in ups:
            if up:
                self._discard(up)

    def _discard(self, up):
        try:
            up[3].close()
            os.unlink(up[3].name)
        except OSError:
            pass

    def _push(self, fid, name, path):
        try:
            self.adb('shell', 'mkdir -p ' + UPLOAD_DIR, timeout=10)
            self._clean_old()
            r = self.adb('shell', 'ls ' + UPLOAD_DIR, timeout=10)
            dest = UPLOAD_DIR + '/' + unique_name(name, set(r.stdout.splitlines()))
            r = self.adb('push', path, dest, timeout=600)
            if r.returncode != 0:
                log('[files] push failed:', (r.stderr or r.stdout).strip()[:200])
                self.result(fid, False, text('upload_failed', name))
                return
            self._scan(dest)  # now the file picker lists it under Recent
            log('[files] on the device:', dest)
            self.result(fid, True, text('upload_ok', dest.rsplit('/', 1)[-1]))
        finally:
            try:
                os.unlink(path)
            except OSError:
                pass

    def _scan(self, path):
        self.adb('shell', 'am broadcast -a android.intent.action.MEDIA_SCANNER_SCAN_FILE -d '
                 + shlex.quote('file://' + urllib.parse.quote(path)), timeout=15)

    def _clean_old(self):
        """what the phone sent more than a day ago leaves the device"""
        r = self.adb('shell', 'find %s -type f -mmin +%d' % (UPLOAD_DIR, KEEP_UPLOADS_MIN), timeout=15)
        for path in r.stdout.splitlines():
            if path.startswith(UPLOAD_DIR + '/'):
                self.adb('shell', 'rm -f ' + shlex.quote(path), timeout=10)
                self._scan(path)  # the picker forgets it too

    def result(self, fid, ok, msg):
        self.send(proto.FILE_RESULT, json.dumps({'id': fid, 'ok': ok, 'text': msg},
                                                ensure_ascii=False).encode())

    # --- device -> phone
    def listing(self):
        """the device's Download folder, or None when adb failed"""
        r = self.adb('shell', "stat -c '%F|%s|%Y|%n' " + DEVICE_DIR + '/* 2>/dev/null', timeout=10)
        if r.returncode not in (0, 1):
            return None
        return parse_listing(r.stdout)

    def start(self):
        """at the session's start: what is there now is not new"""
        self.seen = self.listing() or {}
        self.prev = dict(self.seen)

    def check(self, cur):
        """one look at the folder: the files to offer now, [(name, size, mtime)]"""
        new = []
        for name, (size, mtime) in sorted(cur.items()):
            key = (name, size, mtime)
            if (name.startswith('.') or name.lower().endswith(PARTIAL) or not size
                    or self.seen.get(name) == (size, mtime) or key in self.offered):
                continue
            if self.prev.get(name) != (size, mtime):
                continue  # still being written: one more look
            if size > MAX_FILE:
                log('[files] %s is too big to offer (%s)' % (name, human(size)))
                self.offered.add(key)
                continue
            new.append(key)
        self.prev = cur
        return new

    def offer(self, key):
        name, size, mtime = key
        with self.lock:
            fid = self.next_id
            self.next_id += 1
        msg = {'id': fid, 'name': name, 'size': size,
               'mime': mimetypes.guess_type(name)[0] or 'application/octet-stream',
               'ask': text('file_offer', name, human(size)), 'yes': text('file_save'),
               'no': text('file_skip'), 'saved': text('file_saved', name),
               'failed': text('file_failed', name)}
        if self.send(proto.FILE_OFFER, json.dumps(msg, ensure_ascii=False).encode()):
            with self.lock:
                self.offers[fid] = key
            self.offered.add(key)
            log('[files] offered %s (%s)' % (name, human(size)))

    def watch(self, dead, wanted):
        """the session's thread: dead is set when it ends; wanted() says
        whether a phone that takes files is attached now"""
        self.start()
        while not dead.wait(POLL):
            if not wanted():
                continue
            cur = self.listing()
            if cur is None:
                continue
            for key in self.check(cur):
                self.offer(key)

    def accept(self, body, send_to):
        """FILE_ACCEPT: send_to(typ, payload) -> bool writes to the
        connection it came on"""
        if len(body) < 5:
            return
        fid, yes = struct.unpack('<IB', body[:5])
        with self.lock:
            key = self.offers.pop(fid, None)
        if key and yes:
            threading.Thread(target=self._send_file, args=(fid, key, send_to), daemon=True).start()
        elif key:
            log('[files] %s: not wanted' % key[0])

    def _send_file(self, fid, key, send_to):
        name, size, _ = key
        sent, gone = 0, False
        try:
            p = subprocess.Popen(self.argv() + ['exec-out', 'cat ' + shlex.quote(DEVICE_DIR + '/' + name)],
                                 stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
        except OSError as e:
            log('[files] adb:', e)
            send_to(proto.FILE_END, struct.pack('<IB', fid, 1))
            return
        try:
            while sent <= size:
                chunk = p.stdout.read(proto.FILE_CHUNK)
                if not chunk:
                    break
                if not send_to(proto.FILE_DATA, struct.pack('<I', fid) + chunk):
                    gone = True
                    break
                sent += len(chunk)
        finally:
            p.kill()
            p.wait()
        ok = sent == size
        if not gone:
            send_to(proto.FILE_END, struct.pack('<IB', fid, 0 if ok else 1))
        if not ok:  # offered again when a phone is back
            self.offered.discard(key)
        log('[files] %s: %s (%s)' % (name, 'sent' if ok else 'not sent', human(sent)))
