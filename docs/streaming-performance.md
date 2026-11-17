# Streaming performance notes

## Current path

Android video is captured by scrcpy, decoded by PyAV on the server, encoded as
JPEG, then decoded and displayed by the BB10 client. Audio is captured as
48 kHz stereo PCM by sndcpy, encoded as Opus for clients that advertise it,
and played through QSA. Video and audio share one ordered TCP connection.

App profiles now default to `restart: false` and `keep_app: true`. A short
disconnect on the same profile reuses the existing stream. Once the idle timer
expires, scrcpy stops but the app remains open; the next connection starts a
new capture and brings that app forward without force-stopping it. Audio setup
runs alongside video startup, so sndcpy initialization does not hold up the
first picture.

## Evidence from the Q10

The 10 November 2026 logs show:

- The server sent roughly 500 audio packets per 10 seconds (about 50/s) during
  active output. Average time waiting for the shared socket lock stayed below
  0.1 ms; socket writes averaged about 0.01 ms. This does not point to server
  video encoding or lock contention as the main source of audio gaps.
- The older client reported between 0 and 9 audio gaps per 10-second interval
  in a bursty session, sometimes with ring levels from empty to about 52 KB.
  At 48 kHz stereo PCM, 52 KB represents roughly 270 ms of queued audio.
- In the same session, video decode generally took 5–13 ms and the server
  encoded JPEGs in about 3–10 ms. The client showed about 15–20 frames/s while
  video was active. Those samples do not prove that CPU is never a bottleneck,
  but they make audio scheduling and network jitter the stronger first targets.

These are observational logs, not a controlled A/B test. Some sampled periods
were silent app content, so packet rate alone cannot establish audible quality.

## Changes aimed at the measured path

Large JPEG frames are sent in 4 KB `FRAME_PART` chunks to compatible clients.
The server yields the shared socket to waiting audio between chunks, limiting
the added queue from one video write to about 16–22 ms at the observed bitrates.
This cannot remove TCP head-of-line delay when the network retransmits a lost
segment, but it avoids queueing a whole large JPEG ahead of audio.

The QSA playback buffer now adapts to underruns. It starts at 4 fragments on
LAN or 8 through the tunnel, grows by 2 after a gap (maximum 10/16), and falls
by 1 after each clean minute. After an underrun it waits for 75% of the current
target before resuming. At the Q10's observed 4096-byte, 48 kHz stereo setup,
one fragment is about 21 ms. The largest remote target is therefore about
341 ms, in addition to QSA's device-side queue. This favors uninterrupted
audio over tight lip sync only after the link demonstrates that it needs more
buffering.

## Next measurement and transport option

The client now also records inter-arrival intervals for consecutive audio
packets (average, maximum, and count above 40 ms). The next useful comparison
is the same 60-second audio/video clip over the same tunnel, recording those
intervals, `gaps`, `trims`, `ring`, the adaptive target, server `[audio tx]`,
and whether a stutter was audible. Repeat once with the previous client and
once with the adaptive client. Also measure cold start and a warm reconnect
separately; the existing logs combine app startup, tunnel setup, and first-frame
time.

If gaps continue after the buffer grows while server socket waits remain low,
the next architectural experiment should carry audio over a separate
transport stream so video retransmission cannot block it. Opus in-band FEC is
designed to recover a missing packet from a later packet and requires receiver
jitter-buffer support; with the current reliable, ordered TCP stream it is not
the first fix to try. See [RFC 7587, section 3.3](https://www.rfc-editor.org/rfc/rfc7587#section-3.3).
