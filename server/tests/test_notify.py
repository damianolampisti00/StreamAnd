# SPDX-License-Identifier: GPL-3.0-or-later
"""Reading the device's notifications and forwarding them."""
import json
import socket
import struct
import subprocess
import time

from streamand import notify, proto


def record(pkg, nid, title, text, flags=0, updated=1000):
    return '''    NotificationRecord(0x0abc: pkg=%s user=UserHandle{0} id=%d tag=null importance=3
      uid=10100 userId=0
      flags=0x%x
      key=0|%s|%d|null|10100
      extras={
          android.title=String (%s)
          android.text=String (%s)
          android.subText=null
      }
      mUpdateTimeMs=%d
''' % (pkg, nid, flags, pkg, nid, title, text, updated)


def dump(*records):
    return ('Current Notification Manager state:\n  Notification List:\n' + ''.join(records)
            + '\n  Lights List:\n    (none)\n')


def test_parse():
    d = dump(record('com.bank', 1, 'Payment (card)', 'You paid 12,00 € (Shop)'),
             record('com.player', 2, 'Song', 'Artist', flags=0x2))
    got = notify.parse(d)
    assert [n['pkg'] for n in got] == ['com.bank', 'com.player']
    assert got[0]['title'] == 'Payment (card)'  # parentheses inside the value survive
    assert got[0]['text'] == 'You paid 12,00 € (Shop)'
    assert got[0]['key'] == '0|com.bank|1|null|10100' and got[1]['flags'] == 2


class FakeAdb:
    def __init__(self):
        self.out = dump()

    def __call__(self, *a, timeout=30):
        return subprocess.CompletedProcess(a, 0, self.out, '')


def make():
    adb = FakeAdb()
    n = notify.Notifier(adb, {'bank': {'app': 'com.bank', 'title': 'Bank', 'notify': True},
                              'web': {'app': 'com.web', 'title': 'Web', 'notify': False}})
    return adb, n


def test_new_changed_removed_and_filters():
    adb, n = make()
    adb.out = dump(record('com.bank', 1, 'Old', 'already there'))
    n.poll()                       # the first read is the baseline: nothing sent
    assert n.seq == 0
    adb.out = dump(record('com.bank', 1, 'Old', 'already there'), record('com.bank', 2, 'New', 'payment'),
                   record('com.web', 3, 'Web', 'not watched'), record('com.bank', 4, 'Ongoing', 'x', flags=0x2))
    n.poll()
    assert n.seq == 1
    ev = json.loads(n.events[-1][1][4:])
    assert (ev['profile'], ev['app'], ev['title'], ev['removed']) == ('bank', 'Bank', 'New', False)
    adb.out = dump(record('com.bank', 1, 'Old', 'already there'), record('com.bank', 2, 'New', 'payment, updated'))
    n.poll()
    assert n.seq == 2
    adb.out = dump(record('com.bank', 2, 'New', 'payment, updated'))
    n.poll()
    ev = json.loads(n.events[-1][1][4:])
    assert n.seq == 3 and ev['removed'] and ev['profile'] == 'bank'


def read_msgs(s, count, timeout=3):
    s.settimeout(timeout)
    buf, out = b'', []
    while len(out) < count:
        buf += s.recv(4096)
        while len(buf) >= 5:
            ln, typ = struct.unpack('<IB', buf[:5])
            if len(buf) < 4 + ln:
                break
            out.append((typ, buf[5:4 + ln]))
            buf = buf[4 + ln:]
    return out


def test_channel_gets_what_it_missed_then_live():
    adb, n = make()
    n.poll()
    adb.out = dump(record('com.bank', 1, 'A', 'one'))
    n.poll()
    adb.out = dump(record('com.bank', 1, 'A', 'one'), record('com.bank', 2, 'B', 'two'))
    n.poll()
    phone, server = socket.socketpair()
    n.attach(server, proto.pack(proto.NOTIFY_ACK, struct.pack('<I', 1)))  # it has seen event 1
    got = read_msgs(phone, 1)
    assert got[0][0] == proto.NOTIFY and struct.unpack('<I', got[0][1][:4])[0] == 2
    phone.sendall(proto.pack(proto.PING))
    assert read_msgs(phone, 1)[0][0] == proto.PONG
    adb.out = dump(record('com.bank', 1, 'A', 'one'), record('com.bank', 2, 'B', 'two'),
                   record('com.bank', 3, 'C', 'three'))
    n.poll()
    got = read_msgs(phone, 1)
    assert json.loads(got[0][1][4:])['title'] == 'C'
    phone.close()
    time.sleep(0.2)
    assert not n.channels
