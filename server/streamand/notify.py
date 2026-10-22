# SPDX-License-Identifier: GPL-3.0-or-later
"""Notifications of the Android device, forwarded to the phones.

The service reads `dumpsys notification --noredact` over adb every few
seconds (nothing is installed on the device, nothing runs on the phone for
it). Apps whose profile says "notify": true are watched. A new or changed
notification, or one that went away, becomes an event with a sequence number;
the last EVENTS events are kept, so a phone that was offline gets what it
missed when it comes back (it sends the last number it has).

Phones listen on ROUTE "notify" (the BB10 app's background service):
  server -> phone  NOTIFY      u32 seq · JSON {"id", "profile", "app", "title",
                                              "text", "time", "removed"}
  phone -> server  NOTIFY_ACK  u32 seq: the last one it has (first message: what to resend)
  either way       PING / PONG keepalive (the phone pings; silence = gone)
"""
import collections
import hashlib
import json
import re
import socket
import struct
import threading
import time

from . import proto
from .config import log

POLL = 4             # s between reads of the device's notifications
EVENTS = 200         # kept for phones that were offline
SILENCE = 15 * 60    # s without a message from a phone: it is gone
# ongoing (0x2), foreground service (0x40), group summary (0x200): not news
SKIP_FLAGS = 0x2 | 0x40 | 0x200


def parse(dump):
    """[{key, pkg, flags, title, text, time}] from dumpsys notification --noredact"""
    section = dump.split('Notification List:', 1)[-1].split('\n  Lights List:', 1)[0]
    out = []
    for block in re.split(r'\n\s+NotificationRecord\(', section)[1:]:
        def field(pattern):
            m = re.search(pattern, block, re.M)
            return m.group(1) if m else None

        def extra(name):  # android.title=String (text) / SpannableString (...) / null
            v = field(r'^\s+android\.%s=[A-Za-z]+ \((.*)\)\s*$' % re.escape(name))
            return v or ''
        pkg, key = field(r'pkg=(\S+)'), field(r'^\s+key=(\S+)')
        if not pkg or not key:
            continue
        out.append({'key': key, 'pkg': pkg, 'flags': int(field(r'^\s+flags=0x([0-9a-fA-F]+)') or '0', 16),
                    'title': extra('title.big') or extra('title'),
                    'text': extra('bigText') or extra('text'),
                    'time': int(field(r'mUpdateTimeMs=(\d+)') or 0)})
    return out


class Notifier:
    def __init__(self, adb, profiles):
        self.adb = adb
        self.watch = {p['app']: (name, p) for name, p in profiles.items() if p.get('notify')}
        self.events = collections.deque(maxlen=EVENTS)  # (seq, payload bytes)
        self.seq = 0
        self.known = None  # key -> (title, text); None until the first read
        self.channels = set()
        self.lock = threading.Lock()

    def set_profiles(self, profiles):
        """profiles.json changed: watch the apps it says now"""
        with self.lock:
            self.watch = {p['app']: (name, p) for name, p in profiles.items() if p.get('notify')}

    def start(self):
        threading.Thread(target=self.run, daemon=True).start()
        if self.watch:
            log('notifications watched for', ', '.join(n for n, _ in self.watch.values()))

    def run(self):
        while True:
            try:
                if self.watch:
                    self.poll()
            except Exception as e:  # never let this thread die
                log('notifications:', type(e).__name__, e)
            time.sleep(POLL)

    def poll(self):
        r = self.adb('shell', 'dumpsys', 'notification', '--noredact', timeout=20)
        if r.returncode:
            return  # device away: keep what we knew
        current = {}
        for n in parse(r.stdout):
            if n['pkg'] in self.watch and not n['flags'] & SKIP_FLAGS:
                current[n['key']] = n
        if self.known is None:  # what was already there at start is not news
            self.known = {k: (n['title'], n['text']) for k, n in current.items()}
            return
        for k, n in current.items():
            if self.known.get(k) != (n['title'], n['text']) and (n['title'] or n['text']):
                self.emit(n, removed=False)
        for k in set(self.known) - set(current):
            self.emit({'key': k, 'pkg': k.split('|')[1] if '|' in k else '', 'title': '', 'text': '',
                       'time': int(time.time() * 1000)}, removed=True)
        self.known = {k: (n['title'], n['text']) for k, n in current.items()}

    def emit(self, n, removed):
        name, p = self.watch.get(n['pkg'], ('', {}))
        ev = {'id': hashlib.sha1(n['key'].encode()).hexdigest()[:16], 'profile': name,
              'app': p.get('title', name), 'title': n['title'], 'text': n['text'],
              'time': n['time'], 'removed': removed}
        with self.lock:
            self.seq += 1
            payload = struct.pack('<I', self.seq) + json.dumps(ev, ensure_ascii=False).encode()
            self.events.append((self.seq, payload))
            channels = list(self.channels)
        log('notification %d: %s %s (%d chars)' % (self.seq, name, 'removed' if removed else 'posted',
                                                 len(n['title']) + len(n['text'])))
        for ch in channels:
            ch.send(proto.NOTIFY, payload)

    # --- phones
    def attach(self, c, early=b''):
        ch = Channel(self, c)
        threading.Thread(target=ch.run, args=(early,), daemon=True).start()

    def close_all(self):
        with self.lock:
            channels = list(self.channels)
        for ch in channels:
            ch.close()


class Channel:
    def __init__(self, notifier, c):
        self.n, self.c = notifier, c
        self.send_lock = threading.Lock()

    def send(self, typ, payload=b''):
        try:
            with self.send_lock:
                self.c.sendall(proto.pack(typ, payload))
        except OSError:
            self.close()

    def close(self):
        with self.n.lock:
            self.n.channels.discard(self)
        try:
            self.c.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass

    def run(self, buf):
        self.c.setblocking(True)
        self.c.settimeout(SILENCE)
        registered = False
        log('[notify] phone listening')
        try:
            while True:
                while len(buf) >= 5:
                    ln, typ = struct.unpack('<IB', buf[:5])
                    if ln < 1 or ln > 4096:
                        raise EOFError
                    if len(buf) < 4 + ln:
                        break
                    body, buf = buf[5:4 + ln], buf[4 + ln:]
                    if typ == proto.NOTIFY_ACK and len(body) >= 4 and not registered:
                        last, = struct.unpack('<I', body[:4])
                        with self.n.lock:
                            if last > self.n.seq:  # the server restarted: numbers began again
                                last = 0
                            missed = [p for s, p in self.n.events if s > last]
                            self.n.channels.add(self)
                        registered = True
                        for p in missed:
                            self.send(proto.NOTIFY, p)
                    elif typ == proto.PING:
                        self.send(proto.PONG)
                d = self.c.recv(4096)
                if not d:
                    raise EOFError
                buf += d
        except socket.timeout:
            log('[notify] phone silent for %d s' % SILENCE)
        except (EOFError, OSError):
            pass
        self.close()
        self.c.close()
        log('[notify] phone gone')
