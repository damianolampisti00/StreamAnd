# SPDX-License-Identifier: GPL-3.0-or-later
"""Files between the phone and the device, on a fake adb()."""
import json
import os
import struct
import subprocess
import sys
import threading

from streamand import files, proto


class FakeAdb:
    """records the commands; push copies into a dict"""

    def __init__(self):
        self.calls = []
        self.pushed = {}
        self.listing = ''
        self.done = threading.Event()

    def __call__(self, *a, timeout=30):
        self.calls.append(a)
        if a[0] == 'push':
            with open(a[1], 'rb') as f:
                self.pushed[a[2]] = f.read()
            return subprocess.CompletedProcess(a, 0, '', '')
        if a[0] == 'shell' and a[1].startswith('ls '):
            return subprocess.CompletedProcess(a, 0, 'photo.jpg\n', '')
        if a[0] == 'shell' and a[1].startswith('stat '):
            return subprocess.CompletedProcess(a, 0, self.listing, '')
        if a[0] == 'shell' and 'MEDIA_SCANNER' in a[1]:
            self.done.set()
        return subprocess.CompletedProcess(a, 0, '', '')


def make():
    sent = []
    adb = FakeAdb()
    f = files.Files(adb, lambda: [sys.executable, '-c', 'import sys; sys.stdout.buffer.write(b"x" * 70000)', '--'],
                    lambda typ, payload: sent.append((typ, payload)) or True)
    return f, adb, sent


def test_safe_name():
    assert files.safe_name('../../etc/passwd') == 'passwd'
    assert files.safe_name('C:\\x\\a;b`c$.jpg') == 'a_b_c_.jpg'
    assert files.safe_name('  .. ') == 'file'
    long = files.safe_name('a' * 300 + '.jpeg')
    assert len(long) <= 120 and long.endswith('.jpeg')


def test_human():
    assert files.human(10) == '10 B'
    assert files.human(1536) == '1.5 KB'
    assert files.human(3 * 1024 * 1024) == '3.0 MB'


def test_unique_name():
    assert files.unique_name('a.jpg', {'b.jpg'}) == 'a.jpg'
    assert files.unique_name('a.jpg', {'a.jpg', 'a (2).jpg'}) == 'a (3).jpg'


def test_upload_goes_to_the_device():
    f, adb, sent = make()
    data = os.urandom(50000)
    f.begin(json.dumps({'id': 7, 'name': 'photo.jpg', 'size': len(data)}).encode())
    for i in range(0, len(data), proto.FILE_CHUNK):
        f.data(struct.pack('<I', 7) + data[i:i + proto.FILE_CHUNK])
    f.end(struct.pack('<IB', 7, 0))
    assert adb.done.wait(5)
    for _ in range(50):  # the result goes right after the scan
        if sent:
            break
        threading.Event().wait(0.05)
    assert adb.pushed == {files.UPLOAD_DIR + '/photo (2).jpg': data}  # photo.jpg was there
    typ, payload = sent[-1]
    msg = json.loads(payload)
    assert typ == proto.FILE_RESULT and msg['id'] == 7 and msg['ok'] is True
    assert os.listdir(files.UPLOAD_TMP) == []  # the temporary copy is gone


def test_incomplete_upload_is_dropped():
    f, adb, sent = make()
    f.begin(json.dumps({'id': 1, 'name': 'a.pdf', 'size': 100}).encode())
    f.data(struct.pack('<I', 1) + b'x' * 40)
    f.end(struct.pack('<IB', 1, 0))
    assert not adb.pushed
    assert json.loads(sent[-1][1])['ok'] is False


def test_too_big_or_too_much():
    f, adb, sent = make()
    f.begin(json.dumps({'id': 2, 'name': 'big.iso', 'size': files.MAX_FILE + 1}).encode())
    assert json.loads(sent[-1][1])['ok'] is False
    f.data(struct.pack('<I', 2) + b'x')  # ignored
    f.begin(json.dumps({'id': 3, 'name': 'a.txt', 'size': 4}).encode())
    f.data(struct.pack('<I', 3) + b'12345')  # more than announced
    f.end(struct.pack('<IB', 3, 0))
    assert not adb.pushed


def test_abort_drops_uploads():
    f, adb, sent = make()
    f.begin(json.dumps({'id': 4, 'name': 'a.txt', 'size': 4}).encode())
    f.abort()
    f.data(struct.pack('<I', 4) + b'1234')
    f.end(struct.pack('<IB', 4, 0))
    assert not adb.pushed


def test_parse_listing():
    out = ("regular file|10|100|/sdcard/Download/a.pdf\n"
           "directory|3488|5|/sdcard/Download/StreamAnd\n"
           "regular empty file|0|7|/sdcard/Download/e.txt\n")
    assert files.parse_listing(out) == {'a.pdf': (10, 100), 'e.txt': (0, 7)}


def test_offers_only_new_steady_files():
    f, adb, sent = make()
    adb.listing = 'regular file|10|100|/sdcard/Download/old.pdf\n'
    f.start()
    grow = {'old.pdf': (10, 100), 'new.pdf': (5, 200)}
    assert f.check(grow) == []  # first seen: maybe still being written
    grown = {'old.pdf': (10, 100), 'new.pdf': (9, 201)}
    assert f.check(grown) == []  # it grew
    assert f.check(dict(grown, **{'.pending-1-x.pdf': (3, 3), 'y.part': (4, 4)})) == [('new.pdf', 9, 201)]
    f.offer(('new.pdf', 9, 201))
    typ, payload = sent[-1]
    msg = json.loads(payload)
    assert typ == proto.FILE_OFFER and msg['name'] == 'new.pdf' and msg['size'] == 9 and msg['mime'] == 'application/pdf'
    assert f.check(grown) == []  # offered once


def test_accepted_offer_is_streamed():
    f, adb, sent = make()
    key = ('a.bin', 70000, 5)
    f.offer(key)
    fid = json.loads(sent[-1][1])['id']
    got, done = [], threading.Event()

    def send_to(typ, payload):
        got.append((typ, payload))
        if typ == proto.FILE_END:
            done.set()
        return True
    f.accept(struct.pack('<IB', fid, 1), send_to)
    assert done.wait(10)
    body = b''.join(p[4:] for t, p in got if t == proto.FILE_DATA)
    assert body == b'x' * 70000
    assert max(len(p) - 4 for t, p in got if t == proto.FILE_DATA) <= proto.FILE_CHUNK
    assert got[-1] == (proto.FILE_END, struct.pack('<IB', fid, 0))


def test_refused_offer_is_not_sent():
    f, adb, sent = make()
    f.offer(('a.bin', 3, 5))
    fid = json.loads(sent[-1][1])['id']
    got = []
    f.accept(struct.pack('<IB', fid, 0), lambda t, p: got.append(t) or True)
    threading.Event().wait(0.2)
    assert got == []
