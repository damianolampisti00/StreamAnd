# Changelog

## Unreleased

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
