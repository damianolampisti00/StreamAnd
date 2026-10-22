# Security

StreamAnd gives whoever connects with a valid key **full control of an app
on your Android device**: they see its screen and can tap and type. Treat a
key like the device's unlock code.

## Current model (0.2)

- Phones pair with a one-time code (`streamand pair`, ~54 bits, 10 minutes,
  one use, 3 tries). The code's proof is bound to the server's certificate,
  so a man in the middle can't relay it; the phone's key is made only after
  a valid proof.
- At home the connection is TLS 1.2+ with the server's key pinned on the
  phone (no certificate authority involved).
- Every connection authenticates with the phone's own key: an HMAC over a
  random challenge from the server and the server's pinned key (the secret
  never travels, a recorded login is useless). A key only opens the routes
  (app profiles, notifications) it was made for. An address refused 5 times
  within 60 s is ignored for a while.
- `streamand revoke <id>` removes a phone and ends its connections;
  `streamand stop-all` ends everything; `audit.log` records pairings,
  connections and refusals.
- The protocol carries no shell or `adb` commands: a client can only touch,
  type, paste, go Back/Home and bring the configured app to the front.
- At the end of a session the app is force-stopped (unless the profile says
  `keep_app`), so it does not stay unlocked on the device.
- The bridge listens on 127.0.0.1 only and needs a bearer token before the
  hub's own authentication.

## Known limits

- Notifications in the Hub may show their text on the lock screen: set the
  BlackBerry's notification settings for StreamAnd as you want them.
- The optional legacy port (protocol v1, `STREAMAND_LEGACY_PORT`) is
  unencrypted: leave it off unless you need an old client.
- Through a tunnel, the connection is TLS to the tunnel's edge. With
  Cloudflare Tunnel, Cloudflare can see the traffic; with Tailscale Funnel,
  TLS ends on your own machine.
- The bridge token and the phones' keys do not expire; revoke a lost phone
  (`streamand revoke <id>`) and rotate the bridge token (delete
  `remote_token` and restart the bridge).
- The key sits in a plain file on the phone (inside the app's sandbox).
- Only one session per device; a new phone takes over the session.

## Must never happen

- `adb` reachable from the network (no `adb tcpip`, no wireless debugging):
  it gives a full shell on the device.
- Port 3970 forwarded to the internet: use the bridge and a tunnel instead.

## Reporting a vulnerability

Please open a GitHub security advisory on this repository
("Security" → "Report a vulnerability") rather than a public issue.
