# Third-party components

StreamAnd is licensed under the GNU General Public License v3.0 or later
(`LICENSE`). It ships or uses the following components, all under
GPL-3.0-compatible licenses.

## In this repository (BlackBerry 10 client)

| Component | Where | Used for | License |
|---|---|---|---|
| [mbed TLS](https://github.com/Mbed-TLS/mbedtls) 2.28.9 | `client/third_party/mbedtls` (headers + prebuilt armv7 library) | TLS 1.2 for the connection through a tunnel (`wss://`) | Apache-2.0 (`client/third_party/mbedtls/LICENSE`) |
| [libjpeg-turbo](https://libjpeg-turbo.org/) 2.0.6 | `client/third_party/libjpeg-turbo` (headers + armv7 library, built by `build_libjpeg_turbo.sh`) | Fast NEON JPEG decoding of the frames | IJG + Modified BSD + zlib (`client/third_party/libjpeg-turbo/LICENSE.md`) |
| [libopus](https://opus-codec.org/) 1.5.2 | `client/third_party/opus` (headers + armv7 library, built by `build_opus.sh`) | Decoding the device's sound | BSD-3-Clause (`client/third_party/opus/COPYING`) |
| Mozilla CA certificate bundle, via [curl](https://curl.se/docs/caextract.html) | `client/assets/cacert.pem` | Verifying the tunnel's certificate | MPL-2.0 |
| BlackBerry 10 Native SDK | build toolchain; system libraries on the phone (BPS, Screen, EGL/GLES2, QSA, clipboard) | Platform APIs | BlackBerry SDK license; linked as system libraries, not shipped |

The icon and the Active Frame cover (`client/bar/`) were made for StreamAnd
and are part of it (GPL-3.0-or-later).

## Downloaded at install time (server)

Not part of this repository; `server/scripts/fetch-deps.sh` downloads them
and checks pinned SHA-256 sums.

| Component | Used for | License |
|---|---|---|
| [scrcpy](https://github.com/Genymobile/scrcpy) server 4.1 (`scrcpy-server-v4.1`) | Runs on the Android device: screen capture (H.264) and input injection | Apache-2.0 |
| [sndcpy](https://github.com/rom1v/sndcpy) 1.1 (`sndcpy.apk`) | Runs on the Android device: audio capture on Android 10+ | MIT |

## Python dependencies (server, installed by pip)

| Component | Used for | License |
|---|---|---|
| [PyAV](https://github.com/PyAV-Org/PyAV) | H.264 decoding, Opus encoding | BSD-3-Clause; its PyPI wheels bundle FFmpeg built with GPL components ([pyav-ffmpeg](https://github.com/PyAV-Org/pyav-ffmpeg)) |
| [Pillow](https://python-pillow.org/) | JPEG encoding, image comparison | MIT-CMU (HPND) |
| [aiohttp](https://github.com/aio-libs/aiohttp) | The WebSocket bridge | Apache-2.0 |

`adb` comes from your distribution (Android SDK Platform-Tools, Apache-2.0).

## Trademarks

Android is a trademark of Google LLC. BlackBerry is a trademark of
BlackBerry Limited. App names that appear in the documentation as examples
belong to their owners. StreamAnd is not affiliated with or endorsed by any
of them.
