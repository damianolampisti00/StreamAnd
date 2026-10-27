# Changelog

## 0.2.0 (unreleased)

Files between the phone and the device:

- "Send a file" in the app's menu opens the BB10 file picker; the file goes
  to `Download/StreamAnd` on the device, where Android's own file picker
  shows it first under Recent (e.g. a web page's "attach" in a browser).
- Files any app saves on the device during a session (a browser's
  downloads, a picture saved from Reddit...; found through Android's media
  index) are offered to the phone; Save puts them in its Downloads folder
  and, once saved, removes them from the device. At most 100 MB a file; uploads
  leave the device after a day.
- The app asks for the `access_shared` permission (the picker, Downloads).
- Alt+0 / Alt+$ zoom out / in (not Alt+Z / Alt+X: on the Q10 they type
  7 and 8): the server makes a two-finger pinch on the
  device (the phone sends one finger only, so a page stuck zoomed in, e.g.
  after a text field took focus, could not be zoomed out).
- Fixed: through the tunnel the app could not send a message over 125
  bytes (a longer clipboard never arrived).

Installation (phase 4):

- `install.sh`: no root needed; venv, pinned Android-side programs,
  settings in `~/.config/streamand` (`env`: port, language, adb, options),
  systemd user services, lingering; `--uninstall [--purge]`.
- `streamand fetch-deps`, `streamand doctor` (what is wrong and how to fix
  it), `streamand diag` (logs and settings without secrets, for bug reports).

Security and notifications (phase 2):

- The hub speaks TLS on 3970 (self-signed ECDSA P-256 certificate, made on
  first start; ChaCha20 preferred for BB10 CPUs). Phones pin its key.
- Pairing: `streamand pair` opens a one-time code; the app asks for the
  address and the code in a native dialog and saves its own key. A refused
  key opens the dialog again.
- AUTH v2: a server challenge, the proof bound to the pinned key.
- `streamand devices / revoke / stop-all / remote / cert`, and an audit log.
- Notifications: the server reads the Android device's notifications for
  profiles with `"notify": true`; a background service on the phone puts
  them in the Hub (tapping one opens that profile), pings every 4.5 minutes
  at home, reconnects on network changes and gets what it missed.
- The client is split into `net.c` (shared), `main.c` (the app) and
  `service.c` (the background service).
- Protocol version 2 (docs/protocol.md); v1 only on an optional legacy port.

## 0.1.1 (unreleased)

Robustness (phase 1):

- Every adb call names the device (`adb -s`): the only one ready, or
  `--serial`. Several devices or an emulator no longer break every call.
- A hung adb is a failed command instead of an exception that killed the
  service's idle loop.
- Device settings are restored and read back before the saved state is
  deleted; a device that went away keeps its state and is restored when it
  is back (the idle loop retries). The user's own `wm size` / `wm density`
  overrides come back instead of a reset.
- The idle loop no longer waits behind a session that is starting.
- Bridge: one hub connection per WebSocket (several remote phones), and
  backpressure on the uplink.
- Hub: an address refused 5 times in 60 s is ignored for a while; the hub
  tells the service whether a phone came through the bridge (hand-over form
  `0x03`).
- The Android service's own refusals ("device does not answer", unknown
  profile) close gently too, so the phone shows them.
- Client: the previous run's log is kept as `client.log.1`.
- Tests (pytest) for the picture logic, AUTH, the refusal limit and the
  settings restore, and a GitHub Actions workflow.

## 0.1.0 (unreleased)

First public code, split out of the author's private streaming setup.

- One generic BlackBerry 10 client: the app profile and key id are settings
  (`profile=`, `keyid=` in `data/streamand.conf`), no server address built in.
- Server as a Python package (`pip install ./server`) with one command,
  `streamand hub | android | bridge | keys | paths`, XDG directories and
  systemd user units.
- The hub only authenticates and routes; routes and a default route can be
  configured in `routes.json`.
- scrcpy-server 4.1 and sndcpy 1.1 downloaded and checked by SHA-256;
  sndcpy is installed on the device when missing.
- Refusals close cleanly, so the phone shows "Access denied" instead of
  losing it to a connection reset.
- The test listener (`--listen`) binds to 127.0.0.1 only.
- Messages shown on the phone in English or Italian (`STREAMAND_LANG`).
- Protocol unchanged (version 1): clients of the private setup keep working.
