# SPDX-License-Identifier: GPL-3.0-or-later
"""Files between the phone and the Android device (docs/protocol.md, Files).

Uploads: the phone sends a file (FILE_BEGIN, FILE_DATA..., FILE_END); it goes
to Download/StreamAnd on the device, and Android's file picker lists it first
under Recent, so a web page's "attach" finds it at once.

Downloads: during a session Android's media index (MediaStore, which has
every file an app saves in shared storage: a browser's Download, Reddit's
Pictures/Reddit...) is looked at every few seconds; a new file (its size
steady for one look) is offered to the phone (FILE_OFFER), and streamed to
it on FILE_ACCEPT."""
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
SHARED = '/storage/emulated/0/'  # MediaStore's name for /sdcard
POLL = 3.0               # s between looks at the media index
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


# `content query` of the media index, _data last (a path may hold ", ")
QUERY = ('content query --uri content://media/external/file '
         '--projection _id:_size:date_modified:owner_package_name:_data '
         '--where "_id>%d AND is_pending=0 AND mime_type IS NOT NULL" --sort _id')
ROW = re.compile(r'^Row: \d+ _id=(\d+), _size=(\d+|NULL), date_modified=(\d+|NULL), '
                 r'owner_package_name=(\S*), _data=(.*)$')


def parse_rows(out):
    """`content query` rows -> {id: (path, size, mtime, app)} of the files
    the phone may want: in shared storage, not an app's own folder, not
    hidden or partial, not what the phone itself sent"""
    files = {}
    for line in out.splitlines():
        m = ROW.match(line.rstrip('\r'))
        if not m or m.group(2) == 'NULL':
            continue
        path = m.group(5)
        name = path.rsplit('/', 1)[-1]
        if (not path.startswith(SHARED) or path.startswith(SHARED + 'Android/')
                or path.startswith(SHARED + UPLOAD_DIR[len('/sdcard/'):] + '/')
                or name.startswith('.') or name.lower().endswith(PARTIAL)):
            continue
        files[int(m.group(1))] = (path, int(m.group(2)), int(m.group(3)) if m.group(3) != 'NULL' else 0,
                                  '' if m.group(4) == 'NULL' else m.group(4))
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
        self.offers = {}       # id -> (media id, path, size, mtime, app)
        self.offered = set()   # (media id, size, mtime) already offered
        self.delivered = {}    # id -> entry sent whole, until the phone says it saved it
        self.base = None       # the newest media id when the session began: older ones are not new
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
        """the files added to the media index since the session began, or
        None (adb failed, or the start is not known yet)"""
        if self.base is None:
            return None
        r = self.adb('shell', QUERY % self.base, timeout=10)
        if r.returncode != 0:
            return None
        return parse_rows(r.stdout)

    def start(self):
        """at the session's start: what is in the index now is not new"""
        r = self.adb('shell', 'content query --uri content://media/external/file --projection _id '
                     '--sort "_id DESC LIMIT 1"', timeout=10)
        m = re.search(r'_id=(\d+)', r.stdout) if r.returncode == 0 else None
        if m:
            self.base = int(m.group(1))
        elif r.returncode == 0 and 'No result' in r.stdout:
            self.base = 0  # an empty index
        self.prev = {}

    def check(self, cur):
        """one look at the index: the files to offer now, [(media id, path, size, mtime, app)]"""
        new = []
        for mid, (path, size, mtime, app) in sorted(cur.items()):
            if not size or (mid, size, mtime) in self.offered:
                continue
            if self.prev.get(mid) != cur[mid]:
                continue  # still being written: one more look
            if size > MAX_FILE:
                log('[files] %s is too big to offer (%s)' % (path, human(size)))
                self.offered.add((mid, size, mtime))
                continue
            new.append((mid, path, size, mtime, app))
        self.prev = cur
        return new

    def offer(self, entry):
        _, path, size, _, app = entry
        name = path.rsplit('/', 1)[-1]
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
                self.offers[fid] = entry
            self.offered.add((entry[0], size, entry[3]))
            log('[files] offered %s (%s, from %s)' % (path, human(size), app or '?'))

    def watch(self, dead, wanted):
        """the session's thread: dead is set when it ends; wanted() says
        whether a phone that takes files is attached now"""
        wait = POLL
        self.start()
        while not dead.wait(wait):
            if self.base is None:  # adb was not ready at the start
                self.start()
                wait = min(wait * 2, 30.0) if self.base is None else POLL
                continue
            if not wanted():
                wait = POLL
                continue
            cur = self.listing()
            if cur is None:
                wait = min(wait * 2, 30.0)
                continue
            wait = POLL
            for entry in self.check(cur):
                self.offer(entry)

    def accept(self, body, send_to):
        """FILE_ACCEPT: send_to(typ, payload) -> bool writes to the
        connection it came on"""
        if len(body) < 5:
            return
        fid, yes = struct.unpack('<IB', body[:5])
        with self.lock:
            entry = self.offers.pop(fid, None)
        if entry and yes:
            threading.Thread(target=self._send_file, args=(fid, entry, send_to), daemon=True).start()
        elif entry:
            log('[files] %s: not wanted' % entry[1])

    def _send_file(self, fid, entry, send_to):
        mid, path, size, mtime, _ = entry
        name = path.rsplit('/', 1)[-1]
        sent, gone = 0, False
        try:
            p = subprocess.Popen(self.argv() + ['exec-out', 'cat ' + shlex.quote(path)],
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
        if ok:  # FILE_SAVED from the phone then removes it from the device
            with self.lock:
                self.delivered[fid] = entry
        if not gone:
            send_to(proto.FILE_END, struct.pack('<IB', fid, 0 if ok else 1))
        if not ok:  # offered again when a phone is back
            self.offered.discard((mid, size, mtime))
        log('[files] %s: %s (%s)' % (name, 'sent' if ok else 'not sent', human(sent)))

    def saved(self, body):
        """FILE_SAVED: the phone has the file whole, so the device need not
        keep it (and its media index forgets it too)"""
        if len(body) < 5:
            return
        fid, ok = struct.unpack('<IB', body[:5])
        with self.lock:
            entry = self.delivered.pop(fid, None)
        if not entry or not ok:
            return
        path = entry[1]
        r = self.adb('shell', 'rm -f ' + shlex.quote(path), timeout=10)
        if r.returncode != 0:
            log('[files] could not remove %s from the device: %s' % (path, (r.stderr or r.stdout).strip()[:200]))
            return
        self._scan(path)
        log('[files] saved on the phone, removed from the device:', path)
