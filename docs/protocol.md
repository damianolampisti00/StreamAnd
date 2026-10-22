# StreamAnd protocol, version 1

One TCP connection per phone (hub port 3970), or the same byte stream inside
a WebSocket through the bridge. All numbers are little-endian.

Every message: `u32 len` (bytes that follow, the type included) · `u8 type` ·
payload.

## Connection

1. The phone connects and sends **AUTH** (type 20) within 3 s.
2. Right after it, **ROUTE** (type 17): `android` (the server's default app
   profile) or `android:<profile>`.
3. The hub checks the key and that it may open that route, then hands the
   socket (with any bytes it already read after ROUTE) to the Android
   service with `SCM_RIGHTS`. From there the phone talks to the service.
4. The phone then sends **CAPS** (type 21) and, optionally, **CLIPBOARD**
   (type 19).

On a refusal the hub waits 2 s, sends HELLO and one FRAME with a message,
stops writing and closes after about 5 s. After 5 refusals within 60 s an
address is ignored (connections closed at once) until that window has
passed; the bridge's address never is.

### AUTH (type 20, client → hub)

`u8 version` (1) · `u8 n` · key id (n ASCII bytes) · `u64 unix time` ·
16-byte nonce · HMAC-SHA256(secret, `"s3ds-auth1"` + all the fields before).

The magic string is version 1's historical name and is kept for
compatibility. The hub refuses an unknown id, a wrong HMAC, a clock more than
10 minutes off and a nonce it has already seen. The secret itself never
travels.

Keys live in `hub_keys` on the server: one line per app,
`<id> <secret> <scope>[,<scope>]`. The scope `route:android` opens ROUTE
`android`; `route:android:<profile>` opens that profile.

### Hand-over (hub → service, Unix socket)

`0x03` · `u8 flags` (bit 0: the phone came through the bridge) · `u8 n` ·
profile name (empty: the default profile) · early bytes. The phone's socket
travels as the ancillary file descriptor. The service still accepts the
older forms `0x01` + early bytes and `0x02` · `u8 n` · profile · early bytes.

Connections from 127.0.0.1/::1, or from the addresses in
`STREAMAND_BRIDGE_PEERS`, count as coming through the bridge (lower audio
bitrate, larger buffers).

## Server → client

| type | name | payload |
|---|---|---|
| 1 | HELLO | `u16 version` (1) · `u32 audio_rate` (0 = no audio, else 48000) · `u16 fps_x100` · title (UTF-8, rest of the message) |
| 2 | FRAME | `u32 seq` · `u8 screen` · `u16 W` · `u16 H` · then by screen, see below |
| 3 | AUDIO | `u32 seq` · `u16 frames` · PCM s16 stereo interleaved |
| 4 | MODE | `u8 mode`: 1 = an Android app (the keyboard types text) |
| 23 | AUDIO_OPUS | `u32 seq` · one Opus packet (20 ms, 48 kHz stereo) |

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

A client that cannot apply a partial frame sends **REFRESH** and gets a whole
one.

### Flow control

At most 4 FRAMEs in flight without ACK; without credit the server keeps only
the newest picture. Identical pictures are not sent. After a connection the
first FRAME is always whole.

## Client → server

| type | name | payload |
|---|---|---|
| 10 | INPUT | `u32 seq` · `u16 buttons` (0) · `u16 tx` · `u16 ty` (pixels of the picture) · `u8 touch` (1 = pressed) |
| 11 | ACK | `u32 seq` of the FRAME received |
| 15 | KEY | `u32 sym` (BB10 KEY_SYM, Shift/Alt applied) · `u32 modifiers` |
| 16 | NAV | `u8`: 1 = Back, 2 = Home, 3 = bring the app to the front |
| 17 | ROUTE | route name, UTF-8 |
| 18 | QUIT | none: the app was closed, end the device session now |
| 19 | CLIPBOARD | the phone's clipboard, UTF-8, at most 4000 bytes |
| 20 | AUTH | see above |
| 21 | CAPS | `u32 flags`: 1 `CAP_REGIONS`, 2 `CAP_HALF`, 4 `CAP_COMPOSITE`, 8 `CAP_ODD_MOVE`, 16 `CAP_OPUS` |
| 22 | REFRESH | none: send a whole picture |

Types 12–14 are reserved.

- INPUT goes out when the touch changes, 10 times a second for 3 s after the
  last touch or key, and otherwise every 2 s as a keepalive. The service
  drops a phone that sends nothing for 10 s.
- KEY: Backspace, Enter, Delete, Tab, the arrows and Escape become Android
  keys; printable characters become text (non-ASCII ones are pasted).
- On the phone: Alt+Backspace = NAV 1, Alt+Space = NAV 3.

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

The original values are saved first (`device_state.json`, `volume_state`)
and restored at the end, or at the next start after a crash. At the end the
app is force-stopped unless the profile says `keep_app`, so it does not stay
unlocked on the device.

## Bridge (away from home)

`GET /streamand` with `Authorization: Bearer <token>` and a WebSocket
upgrade, on 127.0.0.1:3971 behind a tunnel. Downlink: binary messages of any
size, read as one stream with the same format as TCP. Uplink: one masked
binary message per protocol message. The connection then goes through AUTH
like any other.
