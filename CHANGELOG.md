# Changelog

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
