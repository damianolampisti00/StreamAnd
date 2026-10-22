# SPDX-License-Identifier: GPL-3.0-or-later
"""The two programs StreamAnd pushes to the Android device, pinned by SHA-256:
scrcpy-server (Apache-2.0, github.com/Genymobile/scrcpy), which must be
exactly the version the service speaks, and sndcpy (MIT,
github.com/rom1v/sndcpy), audio capture on Android 10+."""
import hashlib
import io
import os
import urllib.request
import zipfile

from .config import DEPS

SCRCPY = ('scrcpy-server-v4.1',
          'https://github.com/Genymobile/scrcpy/releases/download/v4.1/scrcpy-server-v4.1',
          'deacb991ed2509715160ffdc7907e47b4160eb30d1566217e9047fd5b8850cae')
SNDCPY_ZIP = ('https://github.com/rom1v/sndcpy/releases/download/v1.1/sndcpy-v1.1.zip',
              'b045320ddddbc5a237d6d95213c664f03b2f46ef8bbfcef91c2d95644ed42bbc')
SNDCPY = ('sndcpy.apk', '4216b69b647aeec7cbe9ab7d991f406eb27ebc7f76e0d1fadd4c291d23eff03c')


def sha256(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for chunk in iter(lambda: f.read(1 << 16), b''):
            h.update(chunk)
    return h.hexdigest()


def present(name, digest):
    path = os.path.join(DEPS, name)
    return os.path.exists(path) and sha256(path) == digest


def download(url, digest):
    with urllib.request.urlopen(url, timeout=60) as r:
        data = r.read()
    if hashlib.sha256(data).hexdigest() != digest:
        raise RuntimeError('%s: checksum mismatch' % url)
    return data


def save(name, data):
    os.makedirs(DEPS, exist_ok=True)
    path = os.path.join(DEPS, name)
    with open(path + '.part', 'wb') as f:
        f.write(data)
    os.replace(path + '.part', path)


def fetch():
    """downloads what is missing or wrong; returns a list of lines for the user"""
    out = []
    name, url, digest = SCRCPY
    if present(name, digest):
        out.append('%s: present' % name)
    else:
        save(name, download(url, digest))
        out.append('%s: downloaded' % name)
    name, digest = SNDCPY
    if present(name, digest):
        out.append('%s: present' % name)
    else:
        with zipfile.ZipFile(io.BytesIO(download(*SNDCPY_ZIP))) as z:
            apk = z.read('sndcpy.apk')
        if hashlib.sha256(apk).hexdigest() != digest:
            raise RuntimeError('sndcpy.apk: checksum mismatch')
        save(name, apk)
        out.append('%s: downloaded' % name)
    out.append('in %s' % DEPS)
    return out
