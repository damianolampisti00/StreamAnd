# StreamAnd

*[English](README.md)*

Usa un'app Android moderna su un telefono BlackBerry 10. L'app gira su un
telefono o tablet Android vero, a casa, collegato via USB a un computer
Linux; StreamAnd ne trasmette schermo e audio a un client BB10 nativo e
rimanda indietro tocchi e tasti. Le notifiche dell'app arrivano nell'Hub del
BlackBerry, e toccandone una si apre quell'app.

```
Telefono BlackBerry 10 ── Wi-Fi / tunnel ──> Server Linux ── USB (adb) ──> Dispositivo Android
   client StreamAnd                          streamand hub                 l'app vera e propria
   (tocco, tastiera, appunti)                streamand android             (scrcpy-server,
                                             streamand bridge (opz.)        sndcpy)
```

> **Stato: alpha (0.2).** L'autore lo usa ogni giorno. I telefoni si
> associano con un codice monouso e parlano col server in TLS; manca ancora
> un installer, vedi [la roadmap](#roadmap).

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

Installa `adb` della distribuzione (Arch: `android-tools android-udev`,
Debian/Ubuntu/Raspberry Pi OS: `adb`). Collega il dispositivo Android,
accetta la richiesta di debug USB con "Consenti sempre", poi:

```sh
git clone https://github.com/damianolampisti00/StreamAnd.git
cd StreamAnd
sh install.sh                # --port N, --lang it, --bridge; --uninstall [--purge]
```

Non serve root: crea un ambiente Python in `~/.local/share/streamand`,
scarica scrcpy-server e sndcpy (verificati con SHA-256), scrive le
impostazioni in `~/.config/streamand` (`env`: porta, lingua, adb, opzioni
come `--serial <id>` con più dispositivi) e avvia i servizi utente di
systemd. `streamand doctor` controlla tutto e dice cosa sistemare;
`streamand diag` raccoglie log e impostazioni, senza segreti, per una
segnalazione.

Descrivi le app in `~/.config/streamand/profiles.json` (parti da
`server/profiles.example.json`):

```json
{
  "miaapp": {"app": "com.example.app", "title": "La mia app",
             "dpi": 272, "font_scale": 1.15, "restart": false, "keep_app": true,
             "audio": false, "notify": true}
}
```

| chiave | significato |
|---|---|
| `app` | il nome del pacchetto Android (`adb shell pm list packages`) |
| `title` | mostrato sul telefono durante l'avvio |
| `dpi`, `font_scale` | densità e dimensione del testo dell'immagine 720×720 |
| `restart` | forza la chiusura all'avvio di una nuova sessione; di norma lascia `false` per riprendere l'app già aperta |
| `keep_app` | lascia aperta l'app quando scade la sessione inattiva (default per le app aggiunte); `false` la chiude per non lasciarla sbloccata |
| `audio` | trasmette il suo audio (durante la sessione l'altoparlante del dispositivo è muto) |
| `notify` | manda le sue notifiche all'Hub del telefono |

poi `systemctl --user restart streamand-android`. Una disconnessione breve riusa la sessione corrente; dopo 300 secondi senza telefono (valore `--idle`, configurabile in `~/.config/streamand/env`) il server ferma lo streaming. Con `keep_app: true`, alla riconnessione riapre lo stream sull'app rimasta attiva senza forzarne il riavvio. Un timeout più lungo tiene scrcpy pronto più a lungo, consumando risorse sul dispositivo. Apri la porta TCP 3970 alla rete di casa nel firewall. Il primo profilo è
quello predefinito. Altri comandi:

| comando | |
|---|---|
| `streamand pair [--profile X]...` | un codice monouso per associare un telefono (10 minuti) |
| `streamand devices` | i telefoni associati |
| `streamand revoke <id>` | toglie un telefono e chiude subito le sue connessioni |
| `streamand stop-all` | chiude subito ogni sessione e connessione |
| `streamand cert` | l'impronta del certificato del server |
| `streamand remote wss://...` | l'indirizzo del tunnel dato ai telefoni all'associazione |

Chi si è collegato, quando e a cosa è registrato in
`~/.local/share/streamand/audit.log`.
Con `STREAMAND_LANG=it` nell'ambiente dei servizi i messaggi mostrati sul
telefono sono in italiano.

## Client

Compilalo (`bash client/build.sh`, risultato in `client/out/`) oppure
scarica il `.bar` dalle release. I server di firma di BlackBerry non
esistono più, quindi è un pacchetto in modalità sviluppo:

- **Senza root:** installalo con DBBT via USB, con la Modalità sviluppo attiva.
- **Con root** (AutoRoot): `PHONE_IP=… SSH_KEY=… bash client/build.sh --install`.

**Associazione.** Sul server lancia `streamand pair`: stampa l'indirizzo del
server e un codice come `ABCD-EFGH-JKM`. Apri StreamAnd sul telefono: te li
chiede (scrivi `indirizzo codice`; aggiungi `:porta` se non è la 3970). Poi
mostra l'impronta del server, che deve coincidere con quella stampata da
`streamand pair`. Il codice vale una volta, per 10 minuti.

Tasti sul telefono: la tastiera scrive nell'app; **Alt+Backspace** =
Indietro di Android, **Alt+Spazio** = riporta l'app in primo piano,
**Alt+0** / **Alt+$** = rimpicciolisci / ingrandisci (un pizzico a due dita
sul dispositivo). Chiudendo l'app dal suo Active Frame la sessione sul dispositivo finisce
subito.

**Notifiche.** L'app installa un piccolo servizio in background che parte
con il telefono, tiene una connessione silenziosa con il server (un ping
ogni 4,5 minuti in casa, ogni 50 s attraverso un tunnel) e mette nell'Hub le
notifiche dei profili con `"notify": true`, con il suono del tuo profilo di
notifica. Toccandone una si apre StreamAnd su quell'app. Quello che arriva
mentre il telefono è irraggiungibile arriva quando torna.

## Fuori casa (facoltativo)

`streamand bridge` (unità `streamand-bridge`, `install.sh --bridge`) ascolta su 127.0.0.1:3971 e
accetta connessioni WebSocket con un token (creato in
`~/.local/share/streamand/remote_token`). Pubblicalo con un tunnel che ti
dia HTTPS, ad esempio Tailscale Funnel o un Cloudflare Tunnel con un tuo
dominio, poi comunica al server il suo indirizzo prima di associare:

```sh
streamand remote wss://<host del tuo tunnel>/streamand
```

I telefoni associati da quel momento ricevono indirizzo e token. Provano
prima il server di casa e usano il tunnel quando non lo raggiungono;
attraverso il tunnel si autenticano comunque con la propria chiave, legata
al certificato del server.

## Sicurezza

Leggi [SECURITY.md](SECURITY.md) prima di usarlo con qualcosa di delicato.
In breve: chi ha un telefono associato può vedere e usare l'app sul tuo
dispositivo Android, quindi revoca subito un telefono perso; le notifiche
nell'Hub possono mostrare testo privato sulla schermata di blocco (decidono
le impostazioni di notifica del BlackBerry); `adb` non deve mai essere
raggiungibile dalla rete.

## Fluidità e audio

L'avvio dell'app non aspetta più che sndcpy abbia finito l'inizializzazione:
video e prima immagine partono mentre l'audio si prepara in background. Quando
sndcpy apre la propria schermata, StreamAnd riporta l'app selezionata in primo
piano. In caso di scatti, i log del client mostrano ogni 10 secondi `rx/shown`
e fotogrammi sostituiti (pressione video), tempo di decode, intervallo di
arrivo dei pacchetti audio, riempimento audio (`ring`), `gaps` (buffer audio
svuotato) e `trims` (audio scartato per recuperare ritardo). Media, massimo e
conteggio oltre 40 ms aiutano a distinguere raffiche di rete da underrun in
riproduzione. Il server aggiunge `[audio tx]` con l'attesa per il lock condiviso
video/audio e il tempo di scrittura del socket: valori alti aiutano a capire se
i frame video stanno ritardando i pacchetti audio in uscita. I client aggiornati
ricevono i frame grandi in blocchi da 4 KB e il server dà precedenza ai pacchetti
audio in attesa tra un blocco e l'altro. Se aumentano `gaps`, provare prima una
rete più stabile o ridurre `--bitrate`/`--fps`; se cresce `ring` insieme a
`trims`, il collegamento è in ritardo e va ridotta la qualità video o migliorata
la rete. Il buffer si adatta già al jitter e corregge gradualmente la velocità
audio. Il target cresce di due frammenti QSA dopo un underrun (fino a 10 in
LAN o 16 attraverso il tunnel) e cala di un frammento per ogni minuto senza
interruzioni; il log mostra il target quando il client deve riempire di nuovo
il buffer.

## Da leggere

- StreamAnd **non è affiliato** a Google, BlackBerry o ai produttori delle
  app che usi.
- Usalo solo con dispositivi e account **tuoi**. Le condizioni di alcune app
  limitano come possono essere usate: è una questione tra te e loro.
- **Non installare mai programmi di controllo remoto perché qualcuno te lo
  chiede al telefono.** È una truffa comune.

## Roadmap

1. ~~Robustezza: più dispositivi Android, ripristino più sicuro, test.~~
2. ~~Associazione, TLS con certificato fissato, chiavi revocabili per
   telefono, notifiche nell'Hub.~~
3. Altri schermi BB10 e scrittura sui modelli solo touch (tastiera virtuale).
4. ~~Script di installazione~~; pacchetti (AUR, Debian).

## Licenza

GPL-3.0-or-later (`LICENSE`). Componenti di terze parti:
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md). Protocollo:
[docs/protocol.md](docs/protocol.md).
