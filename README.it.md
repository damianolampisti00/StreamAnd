# StreamAnd

*[English](README.md)*

Usa un'app Android moderna su un telefono BlackBerry 10. L'app gira su un
telefono o tablet Android vero, a casa, collegato via USB a un computer
Linux; StreamAnd ne trasmette schermo e audio a un client BB10 nativo e
rimanda indietro tocchi e tasti.

```
Telefono BlackBerry 10 ── Wi-Fi / tunnel ──> Server Linux ── USB (adb) ──> Dispositivo Android
   client StreamAnd                          streamand hub                 l'app vera e propria
   (tocco, tastiera, appunti)                streamand android             (scrcpy-server,
                                             streamand bridge (opz.)        sndcpy)
```

> **Stato: alpha iniziale (0.1).** L'autore lo usa ogni giorno, ma la
> configurazione è ancora manuale (SSH e un file di configurazione sul
> telefono). Associazione, TLS anche in casa e un installer sono in
> programma: vedi [la roadmap](#roadmap).

## Cosa serve

- Un telefono **BlackBerry 10** (10.3.x). Sviluppato su Q5/Q10 (720×720);
  sugli altri schermi l'immagine viene scalata, e i modelli solo touch non
  possono ancora scrivere.
- Un **dispositivo Android** tuo, con il debug USB attivo. Consigliati
  Android 10 o 11: da Android 12 le app che proteggono lo schermo
  (`FLAG_SECURE`, ad esempio quelle bancarie) appaiono nere. L'audio richiede
  Android 10+.
- Un **computer Linux** sempre acceso (x86_64 o Raspberry Pi a 64 bit), con
  Python 3.10+, `adb` e `curl`.
- Per compilare il client: il **BlackBerry 10 Native SDK 10.3.1** (Windows o
  Linux).

## Server

```sh
git clone https://github.com/damianolampisti00/StreamAnd.git
cd StreamAnd
python3 -m venv ~/.local/share/streamand/venv
~/.local/share/streamand/venv/bin/pip install ./server
sh server/scripts/fetch-deps.sh           # scrcpy-server 4.1 + sndcpy, verificati con SHA-256
```

`adb` della distribuzione (Arch: `android-tools`, Debian/Ubuntu: `adb`).
Collega il dispositivo Android, accetta la richiesta di debug USB con
"Consenti sempre" e controlla che `adb devices` lo mostri come `device`.
Con più dispositivi collegati aggiungi `--serial <id>` a `streamand android`
nell'unità.

Descrivi le app in `~/.config/streamand/profiles.json` (parti da
`server/profiles.example.json`):

```json
{
  "miaapp": {"app": "com.example.app", "title": "La mia app",
             "dpi": 200, "font_scale": 1.3, "restart": true, "keep_app": false, "audio": false}
}
```

| chiave | significato |
|---|---|
| `app` | il nome del pacchetto Android (`adb shell pm list packages`) |
| `title` | mostrato sul telefono durante l'avvio |
| `dpi`, `font_scale` | densità e dimensione del testo dell'immagine 720×720 |
| `restart` | chiude l'app all'avvio, così si reimpagina per la nuova dimensione |
| `keep_app` | la lascia aperta alla fine (altrimenti viene chiusa, così non resta sbloccata) |
| `audio` | trasmette il suo audio (durante la sessione l'altoparlante del dispositivo è muto) |

Avvia i servizi (unità systemd utente):

```sh
cp server/systemd/*.service ~/.config/systemd/user/
systemctl --user daemon-reload
systemctl --user enable --now streamand-hub streamand-android
loginctl enable-linger "$USER"            # restano attivi anche dopo il logout
```

Poi crea una chiave per l'app del telefono. Il primo profilo è quello
predefinito; una chiave può essere limitata a un solo profilo:

```sh
~/.local/share/streamand/venv/bin/streamand keys add telefono
~/.local/share/streamand/venv/bin/streamand keys add telefono2 --profile miaapp
```

Il comando stampa le righe da mettere nella configurazione del telefono
(sotto). Apri la porta TCP 3970 alla rete di casa nel firewall.
Con `STREAMAND_LANG=it` nell'ambiente dei servizi i messaggi mostrati sul
telefono sono in italiano.

## Client

Compilalo (`bash client/build.sh`, risultato in `client/out/`) oppure
scarica il `.bar` dalle release. I server di firma di BlackBerry non
esistono più, quindi è un pacchetto in modalità sviluppo:

- **Senza root:** installalo con DBBT via USB, con la Modalità sviluppo attiva.
- **Con root** (AutoRoot): `PHONE_IP=… SSH_KEY=… bash client/build.sh --install`.

Apri StreamAnd una volta: crea `data/streamand.conf` nella sua sandbox
(`/accounts/1000/appdata/io.github.damianolampisti00.streamand.*/data/`).
Compilalo (per ora via SSH su un telefono con root):

```
host=<indirizzo del server nella rete di casa>
port=3970
keyid=telefono
hubkey=<il segreto stampato da "streamand keys add">
profile=
remote=
token=
```

Tasti sul telefono: la tastiera scrive nell'app; **Alt+Backspace** =
Indietro di Android, **Alt+Spazio** = riporta l'app in primo piano.
Chiudendo l'app dal suo Active Frame la sessione sul dispositivo finisce
subito.

## Fuori casa (facoltativo)

`streamand bridge` (unità `streamand-bridge`) ascolta su 127.0.0.1:3971 e
accetta connessioni WebSocket con un token (creato in
`~/.local/share/streamand/remote_token`). Pubblicalo con un tunnel che ti
dia HTTPS, ad esempio Tailscale Funnel o un Cloudflare Tunnel con un tuo
dominio, poi sul telefono:

```
remote=wss://<host del tuo tunnel>/streamand
token=<il contenuto di remote_token>
```

Il telefono prova prima il server di casa e usa il tunnel quando non lo
raggiunge. Anche attraverso il tunnel serve un `hubkey` valido.

## Sicurezza

Leggi [SECURITY.md](SECURITY.md) prima di usarlo con qualcosa di delicato.
In breve: chi ha una chiave può vedere e usare l'app sul tuo dispositivo
Android; nella rete di casa il flusso **non è ancora cifrato**; `adb` non
deve mai essere raggiungibile dalla rete.

## Da leggere

- StreamAnd **non è affiliato** a Google, BlackBerry o ai produttori delle
  app che usi.
- Usalo solo con dispositivi e account **tuoi**. Le condizioni di alcune app
  limitano come possono essere usate: è una questione tra te e loro.
- **Non installare mai programmi di controllo remoto perché qualcuno te lo
  chiede al telefono.** È una truffa comune.

## Roadmap

1. Robustezza: più dispositivi Android (`adb -s`), ripristino delle
   impostazioni più sicuro, test.
2. Associazione con un codice monouso invece del file di configurazione;
   TLS anche in casa con certificato fissato; chiavi per telefono revocabili.
3. Altri schermi BB10 e scrittura sui modelli solo touch (tastiera virtuale).
4. Script di installazione e pacchetti (AUR, Debian, Raspberry Pi OS).

## Licenza

GPL-3.0-or-later (`LICENSE`). Componenti di terze parti:
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md). Protocollo:
[docs/protocol.md](docs/protocol.md).
