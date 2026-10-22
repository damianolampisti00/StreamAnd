# Security

StreamAnd gives whoever connects with a valid key **full control of an app
on your Android device**: they see its screen and can tap and type. Treat a
key like the device's unlock code.

## Current model (0.1)

- Every connection must authenticate with a per-app key (HMAC-SHA256 over a
  timestamp and a random nonce; the secret never travels). The hub refuses
  wrong keys, replays and clocks more than 10 minutes off, and a key only
  opens the routes (app profiles) it was made for. An address refused 5
  times within 60 s is ignored for a while.
- The protocol carries no shell or `adb` commands: a client can only touch,
  type, paste, go Back/Home and bring the configured app to the front.
- At the end of a session the app is force-stopped (unless the profile says
  `keep_app`), so it does not stay unlocked on the device.
- The bridge listens on 127.0.0.1 only and needs a bearer token before the
  hub's own authentication.

## Known limits

- **No encryption on the home network.** Frames, keys and clipboard travel
  in clear over TCP 3970. Anyone on the same network can watch, and an
  attacker who can intercept traffic could alter a session. Use it only on a
  network you trust; restrict port 3970 to your phone's address. TLS with a
  pinned certificate is planned.
- Through a tunnel, the connection is TLS to the tunnel's edge. With
  Cloudflare Tunnel, Cloudflare can see the traffic; with Tailscale Funnel,
  TLS ends on your own machine.
- The bridge token and the hub keys do not expire; rotate them if a phone is
  lost (delete `remote_token` and restart the bridge; `streamand keys
  remove <id>`).
- The keys sit in a plain file on the phone (inside the app's sandbox).
- Only one session per device; a new phone takes over the session.

## Must never happen

- `adb` reachable from the network (no `adb tcpip`, no wireless debugging):
  it gives a full shell on the device.
- Port 3970 forwarded to the internet: use the bridge and a tunnel instead.

## Reporting a vulnerability

Please open a GitHub security advisory on this repository
("Security" → "Report a vulnerability") rather than a public issue.
