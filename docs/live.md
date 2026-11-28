# hassmic Live

A full-duplex voice conversation between an Echo running hassmic and a realtime voice model, next to Home Assistant's
Assist, never instead of it. The Echo runs a session as a call (call.c's claim, the Voip stream) and exchanges 20 ms
frames of 16 kHz PCM with a **bridge** over an encrypted TCP link; the bridge, a separate program that is not part of
this tree, talks to the model. Off by default: with Live off, or on with no bridge linked, hassmic behaves as upstream.

This file is what a reader of the C code needs: what the Echo does, the link at the byte level, the settings.

| File | What |
|---|---|
| `src/hassmic/live.c`, `live.h` | the link's server and thread, the session, the hooks' far ends, the settings rows |
| `src/hassmic/live_proto.c`, `live_proto.h` | the link's codec and framing (Noise, frames, messages), no I/O |
| `src/hassmic/live_audio.c`, `live_audio.h` | a session's audio: the ring, MIC frames, the echo suppressor, the playout's guard |
| `src/hassmic/live_web.c`, `live_diag*.c`, `web/live.js` | the settings page's Live page, its API and the audio test |
| `src/hassmic/wake_fw.c`, `wake_fw.h` | the firmware's other wake word model sets |
| `live/live.mk` | the make rules, one `include` line in the Makefile |
| `tests/livelink.py`, `tests/live_vectors/` | the protocol's Python reference (both ends, a stand-in Echo) and its test vectors |

Every line Live adds to a file upstream also has carries the comment tag `live-hook` (main.c, settings.c, web.c,
call.c, audio_android.c, audio_file.c, lockdown.sh, web/index.html, tests/run.py, the Makefile).

## What it does on the Echo

- **Starting.** The wake word routed to Live (`live_wake_word`, one of Home Assistant's two picked words, or "any")
  starts a session from idle instead of Home Assistant's run, once the Echo won its arbitration round. The other word
  and the action button keep their meaning.
- **During a session** the ring shows listening, thinking and speaking as the bridge says (STATE); the person can talk
  over the model (its audio ducked 12 dB at once, DOUBLE_TALK); music is ducked, a ringing timer waits; captions show
  on a screen with "Speech on screen" on. Drop In and a plugin's call are refused busy.
- **Ending.** The bridge (goodbye, idle, its limits), the action button, "‹word›, stop", "hang up", a mute, the other
  assistant's wake word (Live ends, Home Assistant's run takes the request), Home Assistant starting a run of its own,
  `live_max_minutes`.
- **Falling back.** A session from a wake word that does not get to LIVE (no bridge, no ACCEPT within
  `live_start_wait`, the bridge's END, the link lost) hands the request to Home Assistant exactly as upstream's run
  would have had it: the same replay from the wake word's end, the same gain (`tests/fake_live_fallback.py`).
- **What leaves the Echo.** Microphone audio only during a session, from 100 ms before the wake word's begin (2 s
  before its end at most) until its END; nothing while muted.
- **The port.** TCP 28934, listened on only while Live is on and has a key. Root's firewall (`lockdown.sh`
  `LIVE_JUMP`, third in INPUT) admits it from the private and link-local ranges only, and `live.c` checks the source
  again.

## Link protocol

Version 1. `live_proto.c` (C) and `tests/livelink.py` (Python) are held to the same bytes by `tests/live_vectors/`.

```
TCP 28934, the Echo listens, one bridge.  Noise_NNpsk0_25519_ChaChaPoly_SHA256, prologue "hassmic-live-link",
PSK = the Echo's 32-byte key.  Bridge = initiator.
Frame = u16 big-endian length + body.  Handshake bodies: exactly 48 bytes each way; a refusal is the empty frame 00 00.
After it: body = ciphertext + 16-byte tag, 17..4096 bytes, one message per frame.
Message = u8 type + fields, little-endian; texts = u8 (CAPTION: u16) length + UTF-8; PCM = 640 bytes s16le.
0x01 HELLO  both  first message each way: versions, role, caps, accept_ms, max_session_s, name, model, software
0x02 PING   both  u32 token          0x03 PONG  both  u32 token (PING's)
0x04 END    both  u32 session, u8 reason, text detail        (session 0: START refused)
0x10 WAKE   E->B  u32 session, u8 origin, slot, whispered, volume, i16 score, level (1/100 dB), text phrase
0x11 MIC    E->B  u32 seq, u8 flags (FAR, DOUBLE_TALK), 640 bytes PCM      0x12 STATS E->B  once a second while live
0x20 START  B->E  (no fields)  0x21 ACCEPT B->E u32 session  0x22 SPK B->E u32 seq, u8 flags (FILL), 640 bytes PCM
0x23 STATE  B->E  u8 listening/thinking/speaking            0x24 CAPTION B->E u8 role, u8 flags (FINAL), u16+text
Unknown types are skipped, bytes after known fields ignored; malformed known messages close the link.
```

### Transport

IPv4, `LIVE_PORT` 28934 on every address. At most one established link (handshake done, the bridge's HELLO read)
and `PEND_MAX` 4 connections in their handshake, `PEND_ADDR` 2 per source address. A connection whose message 1
authenticated is **keyed** and never loses its place to a newcomer; a newcomer takes a free place or that of the
oldest unkeyed connection, else it is closed without a byte. A message 1 whose ephemeral key was seen before (the
last 64) is a replay and refused. Handshake and HELLO must be done within `HANDSHAKE_MS`. A new link's
authenticated HELLO replaces the established one (never the handshake alone: a replayed message 1 passes it).
Both ends set `TCP_NODELAY` and write each frame in one write.

### Frames and handshake

Every frame is a u16 big-endian length and the body: message 1 (bridge) and message 2 (Echo) 48 bytes each, the
Echo's HELLO as a second frame in the same write; after that one sealed message per frame, 17 to `LIVE_FRAME_MAX`
4096 bytes (`LIVE_PLAIN_MAX` 4080 of plaintext); anything outside closes the link unread. Noise NNpsk0 on
`noise.c`'s responder: PSK at position 0, empty payloads, the prologue `hassmic-live-link` (not ESPHome's, so a key
reused opens nothing else), each direction's nonce from 0, no associated data, no rekeying (a nonce at 2^64 - 1
closes). A message 1 not of 48 bytes, of another key, or while the key is all zero is answered `00 00` and closed.

**The key**: 32 bytes from /dev/urandom in `state/live.key` (0600), made when Live is first on, shown and renewed
only on the settings page (base64, 44 characters); never logged, exported or sent to Home Assistant. A new key lets
the linked bridge go.

### Messages: common rules

A message is a u8 type and its fields in order, no padding. Integers little-endian; levels, scores and estimates
i16 in 1/100 dB with -32768 (`LIVE_DB_NONE`) "not known"; a u8 0xff (`LIVE_U8_NONE`) "not known" where the field
says so. Too short for its fields, a text past the end or over its limit, or a text that breaks the rule below:
malformed, and the link closes. Bytes after the known fields are a later version's and ignored; types the receiver
does not know, or meant for the other side, are decrypted and skipped. Enum values and flags are not checked by the
codec. A known message that does not fit the state (an ACCEPT after the session ended, SPK after END) is ignored.

#### Texts

Strict UTF-8 without C0 and C1 controls, U+007F, U+2028/U+2029, the Bidi controls, the zero-width characters, the
tag characters and the noncharacters: every text may reach a log line or the screen. Senders clean their texts
(`live_text_clean`, `livelink.clean_text`); receivers refuse the rest (`live_text_ok`).

### Messages

#### HELLO

`version`, `min_version` (u8, both 1), `role` (1 Echo, 2 bridge), `caps` (u32: Echo bit 0 `LIVE_CAP_START`, bit 1
`LIVE_CAP_CAPTION`), `accept_ms` (u16, the Echo's ACCEPT deadline, 500-3000 on hassmic; bridge 0),
`max_session_s` (u16, 0 none), `name` (≤ 64), `model` (≤ 32), `software` (≤ 64). First message each way, once;
the ranges must meet and the link speaks the lower `version`.

#### END

`session` (u32; 0: the answer to a START), `reason` (u8, `LIVE_END_*`: none, idle, bye, button, stop_word, muted, cap,
link, fallback, error, wake_other, timeout, busy, provider, shutdown; unknown counts as none), `detail` (≤ 128). Never
answered. The Echo ends every session it opened with a WAKE that the bridge did not end, before its next WAKE.

#### WAKE

`session` (1 for a link's first, one more each after), `origin` (1 wake word, 2 button, 3 the bridge's START),
`slot`, `whispered`, `volume`, `score`, `level`, `phrase` (≤ 64). Sent only from READY; it starts the session.

#### MIC and SPK

`seq` (u32), `flags` (u8), 640 bytes of PCM. MIC `seq` 0 is 100 ms before the wake word's begin; the backlog (at
most `BACKLOG_MAX` 150 frames) goes at once, then one frame per 20 ms of capture; a missing number is a frame the
Echo dropped because the link backed up (it never waits on the link). `FAR`: the model's audio is audible in this
frame; `DOUBLE_TALK`: the echo suppressor passed it as the person talking over it. SPK `seq` 0 is the first after
ACCEPT, 50 a second until END whether the model talks or not; `FILL`: nothing audible, played as silence. The Echo
plays SPK through call.c's jitter buffer by number.

STATS (once a second while LIVE): `t_ms` since WAKE, the levels of MIC and of what played, the echo estimate, the
jitter buffer's depth, the longest SPK gap, `DUCKING`, and counters since WAKE (MIC sent and dropped, SPK received,
played, lost, late). START: no fields, only with `LIVE_CAP_START`; answered by WAKE origin 3 or END 0 (busy, muted,
error). ACCEPT: `session`. STATE: 1 listening, 2 thinking, 3 speaking. CAPTION: `role` (1 user, 2 assistant), `flags`
(`FINAL`), the whole utterance so far (≤ 960, its last bytes when longer).

### Sessions

```
   READY ── WAKE(n) ──▶ STARTING(n) ── ACCEPT(n) ──▶ LIVE(n)
     ▲                     │                           │
     │      END(n) either way, the ACCEPT deadline,    │  END(n) either way, the link lost,
     └──────────── the link lost ◀─────────────────────┘  LOSS_MS without SPK, max_session_s
```

The Echo's deadline is `accept_ms` from sending WAKE, on its own clock; the bridge decides by it less 300 ms and
sends END(n, fallback) when it cannot start. Neither side sends anything of session n after it began n + 1. An END
from the bridge in LIVE lets the Echo play out what it holds (600 ms at most); the Echo's own ends stop at once.

### Audio

16 kHz mono s16le both ways, no codec, nothing resampled: 664 bytes on the wire per 20 ms each way. The bridge paces
SPK on its clock, at most `SPK_LEAD` 5 frames ahead. The Echo never lets call.c's buffer skip ahead (`la_guard`:
no frame more than 11 numbers past the playout; up to 320 held), and holds the depth it settled at in the first 3 s
against the two clocks' drift by leaving out or repeating FILL frames only (`la_slip`).

### Timing

| Name | Value | |
|---|---|---|
| `HANDSHAKE_MS` | 5000 | accept() to the bridge's HELLO |
| `KEEPALIVE_MS` | 5000 | nothing sent this long: PING |
| `DEAD_MS` | 15000 | nothing received this long: the link closes |
| `ACCEPT_MS` | 3000 | WAKE to ACCEPT, the Echo's default (setting `live_start_wait`) |
| `STALL_MS` | 1000 | no SPK (Echo) / MIC (bridge) this long while LIVE: a stall, ridden out and counted |
| `LOSS_MS` | 5000 | the same this long: END(n, link), the time measured in its detail |
| `TAKE_MS` | 6000 | what waits for the peer did not move this long: the link is aborted |
| `STATS_MS` | 1000 | STATS while LIVE |

#### Stalls

Home Wi-Fi stops for a second or more and TCP then delivers everything at once. A session rides that out: nothing
is dropped or skipped, the playout conceals and waits at its next number, and plays the burst whole and in order;
the FILL frames after the model's words take the delay back out. Only `LOSS_MS` of silence ends it.

### Test vectors

`tests/live_vectors/messages.txt` (every message: `ok`, `ext`, `unknown`, `bad`) and `handshake.txt` (a whole link
with fixed keys), made by `tests/live_vectors/gen.py` from `tests/livelink.py` (`--check` makes them again).

## Design

| Thread | Live's work |
|---|---|
| live.c's link thread | the listener, the handshakes, the link, messages in and the queue out, every deadline; never waits on a peer |
| main.c's capture thread | `live_capture`: the 4 s ring, WAKE and its backlog, MIC frames, ducking, a mute's END |
| main.c's `on_wake` | `live_wake`: a detection that is the model's own voice dropped |
| under `core_lock` | `live_trigger`, `live_button`, `live_hangup`, `live_run` |
| call.c's playout | SPK onto the Voip stream at the assistant's volume times `live_downlink_gain` |

Locks in order: call.c's `tx_mu`, `core_lock`, live.c's `kmu` (the key file), `lv`, call.c's `ml`/`sl`; the queue's
`qmu` is a leaf. `teardown_locked` is the one way a session ends. Bounded everywhere: 16 frames of output per
connection, a queue of 256 messages of which MIC may fill all but 16. Off, Live costs no socket and no thread.

### The call microphone

`live_microphone` = call: from the first frame after ACCEPT the session takes Amazon's call pipeline (micHfp on the
Dots, a VOICE_COMMUNICATION recorder on the Android models), numbered on; the assistant's microphone fills in while
it stalls, and stays where it cannot be had. On the Android models the assistant's capture is held on HOTWORD while
Live is on with this setting (`live_hot_hold`), since switching it at ACCEPT stood the one capture still for seconds.
After 300 ms without a MIC frame from either path the Echo sends silence in its place, numbered on.

## Settings

| Name | Page label | Type | Default | Exported |
|---|---|---|---|---|
| `live` | Live (experimental) | on/off | off | no |
| `live_wake_word` | Wake word that starts Live | none, any, a wake word id | none | yes |
| `live_microphone` | Live's microphone | assistant, call | assistant | yes |
| `live_max_minutes` | Longest Live session | 0-240 min (0: none) | 30 | yes |
| `live_start_wait` | Wait for the bridge before Home Assistant | 500-3000 ms | 3000 | yes |
| `live_start_by_bridge` | The bridge may start a session | on/off | off | no |

Settings page only (no Home Assistant entity), kept in `state/config`. The key is no setting.

### The settings page's API

Signed requests of an approved browser only (`live_web.c`): `GET /api/live` (`live_status_json`: on, key, port,
the chosen word and its slot, the link, the session, the last end, counts; the audio test's result), `POST
/api/live/key` "show" | "new" (the key, sealed for the browser), `POST /api/live/test` "start" | "stop" (below). The
page itself is `web/live.js`, which adds its rows to app.js's tables when it loads.

### The audio test

Before a session costs anything: does Live's audio work on this Echo? With Live's claim taken (Drop In and START
refused busy meanwhile), for each microphone path (the assistant's, then the call microphone where the Echo has one)
`live_diag.c` starts call.c's media as at ACCEPT, plays 1 s of silence, 3 s of a test sound (speech-shaped noise at
-20 dBFS in 100 ms slots on a maximal-length sequence) and 1 s of silence on the Voip stream at the assistant's
volume, and records what the path delivers as a session's MIC would get it. `live_diag_an.c` measures the room, the
echo's level and delay (by correlation with the sequence), lost frames, and gives each path a verdict (`live_diag.h`'s
provisional thresholds) and a recommendation for `live_microphone`. Nothing leaves the Echo; the result is kept in
memory until hassmic restarts.

## Firmware wake word models

Some firmwares hold more wake word sets beside the board's `wake_manifest` (`<root>/<locale>/<WORD>/pryon.manifest`).
`wake_fw.c` lists those of the language spoken here (one locale), plus any set `state/wake_word` names, never twice,
at most 8 and never past `MAX_WAKE_WORDS`; ids are `<word>-<locale>` (`computer-de-DE`), the same as a downloaded
set's, so names, the keyword filter, the aligner and arbitration treat them alike. Made at start; one line in
`main.c` `wake_words_scan`.

## Tests

| | |
|---|---|
| `make unit-live` | live_audio.c: the ring, the backlog/live seam, the suppressor, ducking, the two clocks, the guard |
| `make unit-live_proto` | the codec and framing against the vectors and the Python reference, ASan, UBSan, TSan |
| `make unit-live_diag`, `unit-web_live` | the audio test's measurement; the page's words |
| `make unit-wake_fw`, `unit-live_lockdown` | the firmware's sets; the firewall rule |
| `make unit-livefuzz` | libFuzzer over decode, encode, texts, the link with and without the key, wake_fw (not in `make unit`) |
| `tests/run.py live*`, `fw-words` | the Echo's side on the PC against `tests/livelink.py`'s stand-in bridge: sessions, the server, audio, the call microphone, fallbacks, Drop In, captions, drift, stress, the page, the audio test |
