# StreamAnd protocol, version 2

Phones connect to the hub over TLS (port 3970), or through the bridge: a
WebSocket over the tunnel's TLS carrying the same byte stream. All numbers
are little-endian.

Every message: `u32 len` (bytes that follow, the type included) · `u8 type` ·
payload.

## Hub listeners

| where | transport | accepts |
|---|---|---|
| all interfaces, 3970 | TLS 1.2+ (self-signed ECDSA P-256; ChaCha20-Poly1305 preferred) | AUTH2, PAIR |
| 127.0.0.1, 3973 | plain TCP, for the bridge | AUTH2 |
| `STREAMAND_LEGACY_PORT` (off by default) | plain TCP | AUTH (v1), AUTH2 |

Phones do not trust a certificate authority for the hub: they pin the
SHA-256 of the certificate's SubjectPublicKeyInfo (the "pin", shown as a
fingerprint by `streamand cert`), saved at pairing.

## Pairing

`streamand pair` opens a one-time code (11 characters from
`23456789ABCDEFGHJKMNPQRSTUVWXYZ`, shown as `XXXX-XXXX-XXX`) for 10 minutes.

1. The phone connects with TLS, accepting any certificate, and computes the
   pin of the one it got.
2. It sends **PAIR** (27): `u8 version` (1) · 16-byte nonce · 32-byte proof ·
   phone name (UTF-8), where proof = HMAC-SHA256(code without dashes,
   uppercase; `"streamand-pair1"` · pin · nonce · name).
3. The hub checks the proof against its own pin. A man in the middle shows
   another certificate, so its proof fails at the real hub.
4. On success: **PAIRED** (28) `0x00` · JSON `{"keyid", "hubkey", "pin",
   "port", "remote", "token"}`; the phone checks that `pin` is what it saw
   and saves everything. On failure: PAIRED `0x01`, then a notice.

The code works once; 3 wrong proofs close it. The key is created only after a
valid proof. Pairing is refused on the bridge's port. Keys made by pairing
open every profile (`route:android`, `route:android:*`) and `route:notify`,
or only the profiles given to `streamand pair --profile`.

## Authentication (AUTH v2)

1. Phone → hub **AUTH2** (24): `u8 version` (2) · `u8 n` · key id.
2. Hub → phone **CHALLENGE** (25): 32 random bytes.
3. Phone → hub **PROOF** (26): HMAC-SHA256(secret, `"streamand-auth2"` ·
   challenge · pin · key id).

The challenge makes replays useless; the pin binds the proof to our server,
also through the tunnel (where the phone sees the tunnel's certificate, not
the hub's). Then the phone sends **ROUTE** (17): `android` (the default
profile), `android:<profile>`, or `notify` (the notification channel). The
hub checks the key's scopes: `route:<name>`, and `route:android:*` for every
profile.

A refusal: after 2 s the hub sends HELLO and one FRAME with a message, stops
writing and closes after about 5 s. After 5 refusals within 60 s an address
is ignored (connections closed at once) until that window has passed; the
bridge's address never is.

AUTH v1 (20) exists only on the legacy port: `u8 version` (1) · `u8 n` · key
id · `u64 unix time` · 16-byte nonce · HMAC-SHA256(secret, `"s3ds-auth1"` ·
all the fields before).

## Hand-over (hub → service, Unix socket)

The hub relays every connection (a TLS session can't be passed to another
process): it makes a socket pair and hands one end to the service with
`SCM_RIGHTS`, with `0x03` · `u8 flags` · `u8 n` · profile name (empty: the
default profile). Flags: bit 0 the phone came through the bridge (lower
audio bitrate, larger buffers), bit 1 the notification channel. The service
still accepts the older forms `0x01` + early bytes and `0x02` · `u8 n` ·
profile · early bytes. Without a file descriptor, `0x10stop` ends every
session and connection (`streamand stop-all`, `streamand revoke`).

## Server → client

| type | name | payload |
|---|---|---|
| 1 | HELLO | `u16 version` (1) · `u32 audio_rate` (0 = no audio, else 48000) · `u16 fps_x100` · title (UTF-8, rest of the message) |
| 2 | FRAME | `u32 seq` · `u8 screen` · `u16 W` · `u16 H` · then by screen, see below |
| 3 | AUDIO | `u32 seq` · `u16 frames` · PCM s16 stereo interleaved |
| 4 | MODE | `u8 mode`: 1 = an Android app (the keyboard types text) |
| 19 | CLIPBOARD | the Android device's clipboard, UTF-8, at most 4000 bytes |
| 23 | AUDIO_OPUS | `u32 seq` · one Opus packet (20 ms, 48 kHz stereo) |
| 24 | FRAME_PART | `u32 offset` · `u32 total` · bytes of one FRAME body |
| 25 | CHALLENGE | see above |
| 28 | PAIRED | see above |
| 29 | NOTIFY | `u32 seq` · JSON, see below |
| 32 | PONG | none |
| 33 | APPS | JSON `{"current", "default", "apps": [{"name", "title"}...]}`: the profiles, sent after HELLO; the phone switches with ROUTE `android:<name>` |
| 39, 40 | FILE_DATA, FILE_END | a download, see Files below |
| 41 | FILE_OFFER | JSON, see Files below |
| 43 | FILE_RESULT | JSON `{"id", "ok", "text"}`: how an upload went; `text` is for the user |

### FRAME screens

All pictures are baseline JPEG, 4:2:0.

- **2**: the whole picture, W×H.
- **3** (`CAP_REGIONS`): `u16 x` · `u16 y` · JPEG of one region (x, y and its
  sides multiples of 16), pasted on the last picture.
- **4** (`CAP_HALF`): like 3, but the JPEG is half size; the client scales it
  2× (bilinear) into `x, y, 2w, 2h`. Used for video.
- **5** (`CAP_COMPOSITE`): `i16 dy` · `u16 y0` · `u16 y1` · `u8 n`, then n ×
  (`u16 x` · `u16 y` · `u8 scale` (1 or 2) · `u32 length` · JPEG). The client
  moves rows `y0..y1` of the picture by `dy` (down if positive), pastes the
  regions and shows the result once. With `CAP_ODD_MOVE`, `dy` may be odd
  (destination rows stay even; chroma moves by `dy / 2` rounded).
- **6** (`CAP_H264`): one H.264 Annex-B access unit (`u32 seq` · `u8 6` ·
  `u16 W` · `u16 H` · Annex-B bytes). SPS/PPS precedes each IDR; the server
  forwards packets from `scrcpy-server` without transcoding. Large AUs use
  `FRAME_PART` when `CAP_FRAME_PART` is also advertised.

A client that advertises `CAP_FRAME_PART` receives FRAME bodies larger than
4096 bytes as ordered `FRAME_PART` messages. Audio and other messages may
appear between parts; the client reassembles the body and ACKs once the whole
FRAME is ready. The final part can be shorter. A client without this capability
receives the original single FRAME message. A client that cannot apply a
partial frame sends **REFRESH** and gets a whole one.

### Flow control

At most 4 FRAMEs in flight without ACK; without credit the server keeps only
the newest picture. Identical pictures are not sent. After a connection the
first FRAME is always whole.

## Client → server

| type | name | payload |
|---|---|---|
| 10 | INPUT | `u32 seq` · `u16 buttons` (0) · `u16 tx` · `u16 ty` (pixels of the picture) · `u8 touch` (1 = pressed); optionally a second finger (a pinch): `u16 tx2` · `u16 ty2` · `u8 touch2` |
| 11 | ACK | `u32 seq` of the FRAME received |
| 15 | KEY | `u32 sym` (BB10 KEY_SYM, Shift/Alt applied) · `u32 modifiers` |
| 16 | NAV | `u8`: 1 = Back, 2 = Home, 3 = bring the app to the front, 4 = zoom out, 5 = zoom in (a two-finger pinch around the centre) |
| 17 | ROUTE | route name, UTF-8 |
| 18 | QUIT | none: the app was closed, end the device session now |
| 19 | CLIPBOARD | the phone's clipboard, UTF-8, at most 4000 bytes |
| 21 | CAPS | `u32 flags`: 1 `CAP_REGIONS`, 2 `CAP_HALF`, 4 `CAP_COMPOSITE`, 8 `CAP_ODD_MOVE`, 16 `CAP_OPUS`, 32 `CAP_FILES`, 64 `CAP_FRAME_PART`, 128 `CAP_H264` |
| 22 | REFRESH | none: send a whole picture |
| 24, 26, 27 | AUTH2, PROOF, PAIR | see above |
| 30 | NOTIFY_ACK | `u32 seq`: the last notification the phone has |
| 31 | PING | none |
| 38 | FILE_BEGIN | JSON `{"id", "name", "size", "mime"}`: an upload starts, see Files below |
| 39, 40 | FILE_DATA, FILE_END | an upload, see Files below |
| 42 | FILE_ACCEPT | `u32 id` · `u8 yes`: the answer to a FILE_OFFER |
| 44 | FILE_SAVED | `u32 id` · `u8 ok`: a download is saved on the phone; the server deletes the device's copy |

Types 12–14 are reserved.

- INPUT goes out when the touch changes, 10 times a second for 3 s after the
  last touch or key, and otherwise every 2 s as a keepalive. The service
  drops a phone that sends nothing for 10 s.
- KEY: Backspace, Enter, Delete, Tab, the arrows and Escape become Android
  keys; printable characters become text (non-ASCII ones are pasted).
- On the phone: Alt+Backspace = NAV 1, Alt+Space = NAV 3, Alt+0 = NAV 4,
  Alt+$ = NAV 5.

## Files

Both ways during a device session, at most 100 MB a file.

- **Upload** (phone → device): FILE_BEGIN, then FILE_DATA (`u32 id` · at
  most 32768 bytes) until `size` bytes, then FILE_END (`u32 id` · `u8
  status`, 0 complete, 1 cancelled). The server copies the file to
  `Download/StreamAnd` on the device (a name it has gets " (2)") and has the
  media scanner index it, so Android's file picker shows it first under
  Recent; then FILE_RESULT. Uploads older than a day are removed from the
  device; an upload the phone left unfinished (it went away) is dropped.
- **Download** (device → phone), only to a phone that sent `CAP_FILES`: the
  server looks at Android's media index (`content query` of
  `content://media/external/file`, every 3 s), which has every file any app
  saves in shared storage (a browser's `Download`, Reddit's
  `Pictures/Reddit`...). A file added after the session began, complete
  (`is_pending` 0), not hidden or partial (`.part`, `.crdownload`...), not
  in an app's own `Android/` folder nor one the phone sent, and with the
  same size and time at two looks running, is offered once: FILE_OFFER `{"id", "name", "size", "mime", "ask", "yes",
  "no", "saved", "failed"}` (the last five are texts for the user in the
  server's language). FILE_ACCEPT with `yes` 1 makes the server send
  FILE_DATA (`u32 id` · up to 32768 bytes) and FILE_END (`u32 id` · `u8
  status`); a transfer cut short is offered again later. Once the file is
  whole in its place, the phone sends FILE_SAVED (`u32 id` · `u8 ok`) and
  the server deletes the device's copy (and its media index entry), so
  downloads do not pile up on the device. A file the phone declined stays.

## Notifications (ROUTE `notify`)

The service reads the Android device's notifications (`dumpsys notification
--noredact` over adb, every 4 s) for the profiles with `"notify": true`.
Ongoing ones, foreground services and group summaries are skipped; what was
there when the service started is not sent.

- The phone's first message is **NOTIFY_ACK** with the last sequence number
  it has; the server resends the newer events it still holds (the last 200),
  then sends new ones as they come. A number higher than the server's (the
  server restarted) counts as 0.
- **NOTIFY**: `u32 seq` · `{"id", "profile", "app", "title", "text", "time",
  "removed"}`. `id` is stable for one Android notification (an update has the
  same id); `removed` true: it went away on the device.
- The phone pings (**PING** → **PONG**); the server drops a channel silent for
  15 minutes. The BB10 service pings every 4.5 minutes at home and every 50 s
  through a tunnel.

## Device session

The service starts a session when a phone arrives and stops it after
`--idle` seconds (default 120) without one, or at once on QUIT. One device,
one session: a phone asking for another profile ends the running one.

During a session the service:
- captures the **main display** (on Android 10 and 11 the only one where
  `FLAG_SECURE` windows are visible) at 720×720 with the profile's density
  and font scale;
- turns off animations, the status and navigation bars and the device's own
  panel;
- adds a virtual HID keyboard, so Android hides its on-screen keyboard;
- for profiles with audio, mutes the device's speaker and captures what apps
  play with sndcpy.

The original values (and the user's own `wm size` / `wm density`) are saved
first (`device_state.json`, `volume_state`) and restored at the end; the state
is deleted only once every value reads back as saved, so a device that went
away is restored when it is back. At the end the app is force-stopped unless
the profile says `keep_app`, so it does not stay unlocked on the device.

## Bridge (away from home)

`GET /streamand` with `Authorization: Bearer <token>` and a WebSocket
upgrade, on 127.0.0.1:3971 behind a tunnel; the bridge connects to the hub's
local port. Downlink: binary messages of any size, read as one stream with
the same format as TCP. Uplink: one masked binary message per protocol
message. The connection then goes through AUTH v2 like any other (pairing is
not possible this way).
