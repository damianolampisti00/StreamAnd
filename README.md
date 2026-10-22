# StreamAnd

*[Italiano](README.it.md)*

Use a modern Android app on a BlackBerry 10 phone. The app runs on a real
Android phone or tablet at home, connected by USB to a Linux computer;
StreamAnd streams its screen and sound to a native BB10 client and sends
your touches and keys back. The app's notifications reach the BlackBerry
Hub, and tapping one opens that app.

```
BlackBerry 10 phone ── Wi-Fi / tunnel ──> Linux server ── USB (adb) ──> Android device
   StreamAnd client                        streamand hub                 the app itself
   (touch, keys, clipboard)                streamand android             (scrcpy-server,
                                           streamand bridge (optional)    sndcpy)
```

> **Status: alpha (0.2).** It works daily for its author. Phones pair with a
> one-time code and talk TLS to the server; an installer is still to come,
> see [the roadmap](#roadmap).

## What you need

- A **BlackBerry 10** phone (10.3.x). Developed on Q5/Q10 (720×720); other
  screens show the picture scaled, and touch-only models can't type yet.
- An **Android device** you own, with USB debugging enabled. Android 10 or
  11 is recommended: from Android 12, apps that protect their screen
  (`FLAG_SECURE`, e.g. banking apps) show up black. Audio needs Android 10+.
- A **Linux computer** that stays on (x86_64 or a 64-bit Raspberry Pi), with
  Python 3.10+, `adb` and `curl`.
- To build the client: the **BlackBerry 10 Native SDK 10.3.1** (Windows or
  Linux).

## Server setup

```sh
git clone https://github.com/damianolampisti00/StreamAnd.git
cd StreamAnd
python3 -m venv ~/.local/share/streamand/venv
~/.local/share/streamand/venv/bin/pip install ./server
sh server/scripts/fetch-deps.sh           # scrcpy-server 4.1 + sndcpy, checked by SHA-256
```

`adb` from your distribution (Arch: `android-tools`, Debian/Ubuntu: `adb`).
Plug in the Android device, accept the USB debugging prompt with "Always
allow", and check that `adb devices` lists it as `device`. With more than
one device attached, add `--serial <id>` to `streamand android` in the
unit.

Describe the apps you want in `~/.config/streamand/profiles.json` (start
from `server/profiles.example.json`):

```json
{
  "myapp": {"app": "com.example.app", "title": "My app",
            "dpi": 200, "font_scale": 1.3, "restart": true, "keep_app": false,
            "audio": false, "notify": true}
}
```

| key | meaning |
|---|---|
| `app` | the Android package name (`adb shell pm list packages`) |
| `title` | shown on the phone while starting |
| `dpi`, `font_scale` | density and text size of the 720×720 picture |
| `restart` | force-stop the app at the start, so it lays out for the new size |
| `keep_app` | leave it running at the end (otherwise it is force-stopped, so it does not stay unlocked) |
| `audio` | stream its sound (mutes the device's own speaker during the session) |
| `notify` | send its notifications to the phone's Hub |

Start the services (systemd user units):

```sh
cp server/systemd/*.service ~/.config/systemd/user/
systemctl --user daemon-reload
systemctl --user enable --now streamand-hub streamand-android
loginctl enable-linger "$USER"            # keep them running when you log out
```

Allow TCP port 3970 from your home network in your firewall. The first
profile is the default one. Other commands:

| command | |
|---|---|
| `streamand pair [--profile X]...` | a one-time code to pair a phone (10 minutes) |
| `streamand devices` | the paired phones |
| `streamand revoke <id>` | remove a phone and end its connections now |
| `streamand stop-all` | end every session and connection now |
| `streamand cert` | the server's certificate fingerprint |
| `streamand remote wss://...` | the tunnel address given to phones when they pair |

Who connected, when and to what is logged in
`~/.local/share/streamand/audit.log`.

## Client

Build it (`bash client/build.sh`, output in `client/out/`) or download the
`.bar` from the releases. BlackBerry's signing servers are gone, so it is a
development-mode package:

- **Without root:** install it with DBBT over USB, with Development Mode on.
- **With root** (AutoRoot): `PHONE_IP=… SSH_KEY=… bash client/build.sh --install`.

**Pairing.** On the server run `streamand pair`: it prints the server's
address and a code like `ABCD-EFGH-JKM`. Open StreamAnd on the phone: it asks
for them (type `address code`; add `:port` if it is not 3970). It then shows
the server's fingerprint, which must match the one `streamand pair` printed.
The code works once, for 10 minutes.

Keys on the phone: the keyboard types into the app; **Alt+Backspace** =
Android Back, **Alt+Space** = bring the app back to the front. Closing the
app from its Active Frame ends the session on the device at once.

**Notifications.** The app installs a small background service that starts
with the phone, keeps one quiet connection to the server (a ping every 4.5
minutes at home, 50 s through a tunnel) and puts the notifications of the
profiles with `"notify": true` in the Hub, with your notification profile's
sound. Tapping one opens StreamAnd on that app. What arrives while the phone
is away comes when it is back.

## Away from home (optional)

`streamand bridge` (unit `streamand-bridge`) listens on 127.0.0.1:3971 and
accepts WebSocket connections with a bearer token (created in
`~/.local/share/streamand/remote_token`). Publish it through a tunnel that
gives you HTTPS, for example Tailscale Funnel or a Cloudflare Tunnel with
your own domain, then tell the server its address before pairing:

```sh
streamand remote wss://<your tunnel's host>/streamand
```

Phones paired from then on get the address and the token. They try the
home server first and the tunnel when it is not reachable; through the
tunnel they still authenticate with their own key, bound to the server's
certificate.

## Security

Read [SECURITY.md](SECURITY.md) before using it with anything sensitive. In
short: whoever has a paired phone can see and use the app on your Android
device, so revoke a lost phone at once; notifications in the Hub can show
private text on the lock screen (BlackBerry's notification settings decide);
`adb` must never be reachable from the network.

## Please read

- StreamAnd is **not affiliated** with Google, BlackBerry or the makers of
  any app you use with it.
- Use it only with **your own** devices and accounts. Some apps' terms
  limit how they may be used; that is between you and them.
- **Never install remote-control software because someone asked you to on
  the phone.** It is a common scam.

## Roadmap

1. ~~Robustness: several Android devices, safer settings restore, tests.~~
2. ~~Pairing, TLS with a pinned certificate, revocable per-phone keys,
   notifications in the Hub.~~
3. Other BB10 screens and touch-only typing (virtual keyboard).
4. Installer script and packages (AUR, Debian, Raspberry Pi OS).

## License

GPL-3.0-or-later (`LICENSE`). Third-party components:
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md). Protocol:
[docs/protocol.md](docs/protocol.md).
