#!/usr/bin/env python3
"""hassmic Live on the PC (docs/live.md): build/hassmic-host as the Echo, tests/livelink.py's client as the bridge,
aioesphomeapi as Home Assistant beside it.  The room (HASSMIC_CAP): 6 s of quiet and 2 s of a person talking, looped,
so that the model's voice over a quiet room and a person talking over it both come at times the test knows.

Routing: Home Assistant's two wake words, Alexa and Computer (de-DE), the setting naming Computer: Alexa starts Home
Assistant's run and no session, Computer a session and no run; swapped in Home Assistant's selects, Computer still
starts Live (by its id, not its slot); "every wake word"; the action button always Home Assistant's first assistant.
A session: WAKE (session 1, origin, slot, phrase, the volume), the backlog at once from 100 ms before the wake word's
begin, then 50 frames a second; ACCEPT: the Voip stream opens only then; the core's states from STATE (the ring's
patterns), the music ducked and not paused, no call sounds; STATS once a second from the counters; the bridge's END
with its last words played out; every time after it the Echo exactly idle again.  The bridge's audio frame for frame:
in order, one missing concealed, two crossed put back in order, a late one counted, FILL silent.
The other slot's decoder firing on the same utterance while the session starts: ignored.  During a session: the Live
word ignored; the other assistant's word while the model talks over a quiet room dropped
(what the echo canceller left of the model), with a person talking over it taken: Live ends (END wake_other) and Home
Assistant's run starts; "<word>, stop" ends it here (END stop_word) with no run; a stop behind a word the model said
itself ignored; the playback hint while the model is audible.  The person talking over the model: its audio ducked by
12 dB at once (the Voip stream's gain), MIC flagged double talk, STATS DUCKING, back when the model is quiet.
Ends: the action button, "stop", the microphones muted (no frame after), no audio from the bridge for a second (END
link, the error ring), the link lost while live (the error ring) and while starting (Home Assistant gets the request),
the bridge's END while starting (the same), no ACCEPT in time (END timeout, the same), Live switched off on the page
(END shutdown, the port closed) and on again, SIGTERM (END shutdown).  START refused (not taken here).  An
announcement during a session plays and ducks the model; one that starts a conversation ends the session first (END
wake_other) and its run listens alone; a ringing timer pauses for the session and rings on after.
The settings' rows on the page and in an export (never the key, nor the two that open something)."""
import asyncio, os, re, socket, stat, sys, threading, time
import numpy as np
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import livelink as L
from live_echo import Echo, Bridge, Speaker, check, until, write_raw, db, RATE
from webclient import Browser
from aioesphomeapi import VoiceAssistantTimerEventType as Tm
from http.server import ThreadingHTTPServer
import esphome_common

BASE = 26300
LOOP = 8 * RATE                         # the room's loop
PERSON = (6 * RATE, 8 * RATE)           # a person talks in this part of it


def room(path):
    rng = np.random.default_rng(7)
    x = rng.normal(0, 32768 * 10 ** (-65 / 20), LOOP)
    t = np.arange(PERSON[1] - PERSON[0])
    x[PERSON[0]:PERSON[1]] += 32768 * 10 ** (-22 / 20) * np.sqrt(2) * np.sin(2 * np.pi * 600 * t / RATE)
    return write_raw(path, x)


async def person(e, on, margin=0.3):
    """until the room is (on) or is not (off) in the person's part, MARGIN s inside it"""
    def inside():
        p = e.sample_now() % LOOP
        return PERSON[0] + margin * RATE <= p < PERSON[1] - margin * RATE
    def outside():
        p = e.sample_now() % LOOP
        return p < PERSON[0] - margin * RATE and p >= margin * RATE
    await until(inside if on else outside, 9, 0.01)


async def quiet_start(e):
    """until the room's quiet part has just begun: 5 s of it ahead"""
    await until(lambda: 0.3 * RATE <= e.sample_now() % LOOP < 0.8 * RATE, 9, 0.01)


async def idle_after(e, b, what, mark):
    """after a session's end: the core idle, listening mode off, the Voip stream closed, the claim let go"""
    ok = await until(lambda: re.search(r"live: session \d+ ended", e.since(mark)) is not None, 3)
    await asyncio.sleep(0.3)
    t = e.since(mark)
    v0 = os.path.getsize(e.voip) if os.path.exists(e.voip) else 0
    await asyncio.sleep(0.3)
    v1 = os.path.getsize(e.voip) if os.path.exists(e.voip) else 0
    check(ok and e.state_line() == "idle", f"{what}: the core idle again ({e.state_line()})")
    check("front end: listening 0" in t or "front end: listening 1" not in t, f"{what}: listening mode off")
    check(v0 == v1, f"{what}: the Voip stream closed (it grew {v1 - v0} bytes)")
    gains = re.findall(r"audio: call gain ([\d.]+)", e.log())
    check(not gains or gains[-1] == "1.000", f"{what}: the Voip stream's gain back ({gains[-1:]})")


async def session(e, b, slot=1, kw="COMPUTER", accept=True, speak=True):
    """a session from the wake word to ACCEPT; the WAKE and the bridge's speaker"""
    m = b.mark()
    e.wake(slot, kw)
    w = await b.next(L.Wake, since=m, secs=3)
    if not w: return None, None
    sp = None
    if accept:
        await b.send(L.Accept(w.session))
        sp = Speaker(b) if speak else None
        if sp: sp.talking = False
        await until(lambda: re.search(rf"session {w.session} live", e.log()) is not None, 2)
    return w, sp


async def end_by_bridge(e, b, w, sp, reason=L.Reason.IDLE):
    mark = e.mark()
    await b.send(L.End(w.session, reason, "test"))
    if sp: await sp.stop()
    await idle_after(e, b, f"the bridge's END ({L.reason_name(reason)})", mark)


async def main():
    e = Echo(BASE, "live=on\nlive_wake_word=computer-de-DE\nlive_start_wait=1500\n", cap=None)
    e.env["HASSMIC_CAP"] = room(os.path.join(e.top, "room.raw"))
    httpd = ThreadingHTTPServer(("127.0.0.1", BASE + 9), esphome_common.Handler)
    threading.Thread(target=httpd.serve_forever, daemon=True).start()
    e.start()
    b = None
    try:
        check(e.wait_up(), "the Echo is up")
        await until(lambda: e.key() is not None and e.logged(r"live: listening on TCP"), 5)
        k = os.path.join(e.state, "live.key")
        check(e.key() is not None and len(e.key()) == 32 and stat.S_IMODE(os.stat(k).st_mode) == 0o600,
              "a key of 32 bytes made as Live came on, state/live.key, 0600")
        check(e.key().hex() not in e.log() and __import__("base64").b64encode(e.key()).decode() not in e.log(), "the key is in no log line")
        ha = await e.home_assistant()
        await e.words("alexa", "computer-de-DE")
        await asyncio.sleep(max(0.0, 4.5 - (time.monotonic() - e.t0)))   # (the ring full: 4 s of capture)
        await e.clock()
        b = await Bridge.link(e)
        h = b.link.peer
        check(h.role == L.Role.ECHO and h.version == 1 and h.accept_ms == 1500 and h.max_session_s == 1800 and h.name == "Live Echo"
              and h.software.startswith("hassmic ") and h.caps == 0,
              f"the Echo's HELLO: role, version, accept_ms (live_start_wait), max_session_s (30 min), name, software, no START, no captions (no screen): {h}")

        # ---- routing
        runs = len(ha.runs); m = b.mark()
        e.wake(0, "ALEXA")
        check(await until(lambda: len(ha.runs) > runs, 3), "Alexa (slot 1): Home Assistant's run")
        await asyncio.sleep(0.5)
        check(not b.of(L.Wake, m), "  and no session")
        check(ha.phrases[-1] == "Alexa", f"  for Alexa's assistant ({ha.phrases[-1]})")
        e.press(); await until(lambda: e.state_line() == "idle", 3)          # (the button ends the run)
        mark, runs = e.mark(), len(ha.runs)
        w, _ = await session(e, b, accept=False)
        # the other slot's decoder firing on the same utterance while the session starts: ignored (upstream ignores a
        # second detection while its run listens), not the other assistant's word ending the session
        ends = re.findall(r"live: test detection: slot 1 COMPUTER, samples \d+-(\d+)", e.log())
        m_same = b.mark(); e.wake(0, "ALEXA", at=int(ends[-1]) + 1600)          # (its end 100 ms after the word's)
        await until(lambda: e.logged("the other wake word on the same utterance"), 1)
        check(e.logged("the other wake word on the same utterance") and not b.of(L.End, m_same) and len(ha.runs) == runs,
              "the other slot's word on the same utterance while it starts: ignored (no END, no run)")
        await asyncio.sleep(0.1)
        v_before = os.path.getsize(e.voip) if os.path.exists(e.voip) else 0
        check(v_before == 0, f"the Voip stream not open before ACCEPT ({v_before})")
        await b.send(L.Accept(w.session)); sp = Speaker(b); sp.talking = False
        check(await until(lambda: os.path.exists(e.voip) and os.path.getsize(e.voip) > 0, 2), "  and open once ACCEPT came")
        check(w and w.session == 1 and w.origin == L.Origin.WAKE and w.slot == 1 and w.phrase == "computer" and 0 <= w.volume <= 100
              and w.level != L.DB_NONE, f"Computer (slot 2): WAKE, session 1, slot 2 (index 1), phrase computer, the volume, the level: {w}")
        check(len(ha.runs) == runs, "  and no run of Home Assistant's")
        # the backlog: from 100 ms before the wake word's begin (600 ms before its end), at once
        seqs = [x.seq for x in b.of(L.Mic, 0)]
        check(seqs[:5] == [0, 1, 2, 3, 4] and seqs == list(range(len(seqs))), f"MIC numbered from 0 without a gap ({len(seqs)})")
        burst = re.search(r"live: session 1: the microphone from (\d+) ms before the wake word's end, (\d+) ms at once", e.log())
        check(burst and burst.group(1) == "700" and int(burst.group(2)) >= 828, f"  from 700 ms before its end, the backlog at once ({burst.group(0) if burst else None})")
        t_mic = [t for t, x in b.msgs if isinstance(x, L.Mic)]
        check(len(t_mic) > 40 and t_mic[40] - t_mic[0] < 0.2, "  the backlog in one burst (40 frames within 200 ms)")
        check(re.search(r"state: idle -> listening", e.since(mark)) is not None and "front end: listening 1" in e.since(mark),
              "the core LISTENING, listening mode on from the wake word")
        check(e.count(r"earcon: ") - e.count(r"earcon: .*until stopped") >= 1 and "sound: drop in" not in e.log() and "call connected" not in e.since(mark),
              "the wake sound, no call sounds")

        # ---- live: states, STATS, the music ducked not paused
        open(os.path.join(e.top, "music"), "w").write("play\n")
        await until(lambda: e.logged("fake source: plays"), 2)
        sp.talking = True
        for st, name in ((L.State.THINKING, "thinking"), (L.State.SPEAKING, "speaking"), (L.State.LISTENING, "listening")):
            await b.send(L.StateMsg(st))
            check(await until(lambda: e.state_line() == name, 2), f"STATE {name}: the core {name}")
        led = open(e.led).read() if os.path.exists(e.led) else ""
        check("active-thinking" in led and "active-talking" in led, "  the ring's patterns of the assistant's states (active-thinking, active-talking)")
        check(await until(lambda: len(b.of(L.Stats)) >= 2, 3), "STATS once a second")
        st = b.of(L.Stats)
        check(st[-1].t_ms > st[-2].t_ms >= 900 and st[-1].mic_sent > st[-2].mic_sent and st[-1].spk_rx > 0 and st[-1].spk_played > 0
              and st[-1].mic_dropped == 0, f"  counters from WAKE, the clock, what played: {st[-1]}")
        v = os.path.getsize(e.voip) if os.path.exists(e.voip) else 0
        check(v > 16000, f"the bridge's audio plays on the Voip stream ({v} bytes)")
        check(not e.logged("fake source: paused"), "the music is not paused (ducked: the core's state is not idle, duck.c)")
        check(e.logged(r"live: the model's audio plays \(the wake word's playback hint on\)"), "the wake word's playback hint while the model is audible")
        sp.talking = False
        check(await until(lambda: e.logged(r"live: the model is quiet"), 2), "  and off once it is quiet")
        # the bridge's END while live: its last words play out (the jitter buffer), then the end
        await sp.stop()
        mark = e.mark()
        await b.speak(25, start=sp.seq, amp=9000)                  # (at the bridge's pace: the jitter buffer holds the last)
        await b.send(L.End(w.session, L.Reason.BYE, "goodbye"))
        await until(lambda: e.logged(r"session 1 ended"), 3)
        t = e.since(mark)
        a = re.search(r"session 1: the bridge's END \(bye\): its last words play out", t)
        check(a is not None and re.search(r"session 1 ended \(bye, the bridge: goodbye\)", t) is not None, "the bridge's END bye: its last words first, then the end")
        tail = e.voip_pcm()[-1280:]
        check(db(tail) > -30, f"  its last words played to the end (the Voip stream's last 80 ms: {db(tail):.1f} dBFS)")
        await idle_after(e, b, "END bye", mark)
        await asyncio.sleep(0.2)
        open(os.path.join(e.top, "music"), "w").write("stop\n")
        # the button while the bridge's last words play out: the drain cut, and no END back (END is never answered)
        w, sp = await session(e, b); await sp.stop()
        await b.speak(20, start=sp.seq, amp=9000, pace=False)
        m = b.mark(); mark = e.mark()
        await b.send(L.End(w.session, L.Reason.BYE, "goodbye")); await asyncio.sleep(0.05); e.press()
        await until(lambda: re.search(rf"session {w.session} ended", e.since(mark)) is not None, 3); await asyncio.sleep(0.3)
        check(not [x for x in b.of(L.End, m) if x.session == w.session], "the button during the bridge's END's drain: the session ends, no END of the Echo's after the bridge's")
        await idle_after(e, b, "the button in the drain", mark)

        # ---- the bridge's audio, frame by frame: markers in order, one missing, two crossed, one late, FILL
        await quiet_start(e)
        mark = e.mark(); w, _ = await session(e, b, speak=False)
        fill = Speaker(b); fill.talking = False                    # (SPK from ACCEPT on, as docs/live.md asks: FILL)
        await asyncio.sleep(0.6)                                   # (the wake sound over: the model is not ducked under it)
        await fill.stop(); base = fill.seq
        def marker(k): return np.full(L.SAMPLES, 6000 + 37 * (k % 300), dtype="<i2").tobytes()     # (-15..-6 dBFS: the quiet room under its echo)
        v0 = len(e.voip_pcm())
        order = list(range(0, 60)) + [61, 60] + list(range(62, 80)) + list(range(81, 100))     # 80 missing, 60/61 crossed
        t0 = time.monotonic()
        for i, k in enumerate(order):
            await b.send(L.Spk(base + k, 0, marker(k)))
            if i == 95: await b.send(L.Spk(base + 30, 0, marker(30)))          # far too late: past the jitter buffer
            if i == 97: await b.send(L.Spk(base + 88, 0, marker(88)))          # late, after its turn: within it
            await asyncio.sleep(max(0, t0 + (i + 1) * 0.02 - time.monotonic()))
        for k in range(100, 125): await b.send(L.Spk(base + k, L.SPK_FILL, bytes(L.PCM_BYTES))); await asyncio.sleep(0.02)
        await asyncio.sleep(0.3)
        pcm = e.voip_pcm()[v0:]
        frames = pcm[:len(pcm) // L.SAMPLES * L.SAMPLES].reshape(-1, L.SAMPLES)
        flat = [int(f[0]) for f in frames if (f == f[0]).all() and f[0] >= 6000 and (f[0] - 6000) % 37 == 0]
        ks = [(v - 6000) // 37 for v in flat]
        check(ks == [k for k in range(100) if k != 80], f"every marker played once, in order, 80 left out ({len(ks)} frames; first {ks[:3]}, around 80: {[k for k in ks if 77 <= k <= 83]}; missing {sorted(set(range(100)) - {80} - set(ks))}, twice {sorted(k for k in set(ks) if ks.count(k) > 1)})")
        i80 = next((i for i, f in enumerate(frames) if (f == f[0]).all() and f[0] == 6000 + 37 * 79), None)
        conceal = frames[i80 + 1] if i80 is not None and i80 + 1 < len(frames) else None
        check(conceal is not None and 0 < abs(int(conceal[-1])) < 6000 + 37 * 79 and not (conceal == conceal[0]).all(),
              "  80's place: the 79th again, fading (call.c's PCM concealment)")
        check(db(frames[-10:].ravel()) < -80, "  FILL plays silence")
        stx = await b.next(L.Stats, lambda s: s.spk_rx >= 100, secs=2)
        check(stx and stx.spk_late >= 1 and stx.spk_lost >= 1 and stx.jb_depth <= 12, f"  STATS: the late one counted, the lost one, the jitter buffer's depth: {stx}")
        await end_by_bridge(e, b, w, None)

        # ---- wake words during a session
        await quiet_start(e)
        mark = e.mark(); w, sp = await session(e, b)
        e.wake(1, "COMPUTER")
        check(await until(lambda: "the wake word that started it, during the session: ignored" in e.since(mark), 2), "the Live word during its session: ignored")
        sp.talking = True; await asyncio.sleep(0.8)
        n = e.count(r"nobody over it .*: ignored"); m = b.mark()
        e.wake(0, "ALEXA")
        check(await until(lambda: e.count(r"nobody over it .*: ignored") > n, 2), "Alexa while the model talks over a quiet room: dropped (the canceller's leftover of the model)")
        await asyncio.sleep(0.3)
        check(not b.of(L.End, m) and e.state_line() != "idle", "  the session goes on")
        e.wake(1, "COMPUTER"); await asyncio.sleep(0.4)
        n = e.count(r"stop after a wake word of the model's own")
        e.wake(1, "STOP")
        check(await until(lambda: e.count(r"stop after a wake word of the model's own") > n, 2), "  its own \"Computer, stop\": the stop dropped too")
        check(not b.of(L.End, m), "  still live")
        # a person over it: taken (the word's 600 ms inside the person's part)
        await person(e, True, 0.9)
        runs = len(ha.runs); mark = e.mark()
        e.wake(0, "ALEXA")
        end = await b.next(L.End, since=m, secs=3)
        check(end and end.session == w.session and end.reason == L.Reason.WAKE_OTHER, f"a person says Alexa over the model: END wake_other ({end})")
        check(await until(lambda: len(ha.runs) > runs, 3) and ha.phrases[-1] == "Alexa", "  and Home Assistant's run for Alexa")
        await sp.stop()
        await until(lambda: len(ha.runs[-1]) > esphome_common.LEAD_IN + 8000, 3)
        check(not any(ha.runs[-1][:esphome_common.LEAD_IN]) and len(ha.runs[-1]) > esphome_common.LEAD_IN, "  its audio: the lead-in, then the replay from the word")
        e.press(); await until(lambda: e.state_line() == "idle", 3)
        # "<word>, stop": here, at once, no run
        await quiet_start(e)
        w, sp = await session(e, b); m = b.mark(); runs = len(ha.runs)
        e.wake(1, "COMPUTER"); await asyncio.sleep(0.3); mark = e.mark(); e.wake(1, "STOP")
        end = await b.next(L.End, since=m, secs=3)
        check(end and end.reason == L.Reason.STOP_WORD, f"\"Computer, stop\" during the session: END stop_word ({end})")
        await sp.stop()
        await asyncio.sleep(0.8)
        check(len(ha.runs) == runs, "  no run of Home Assistant's")
        await idle_after(e, b, "stop word", mark)

        # ---- the person talks over the model: ducked at once, flagged, back when the model is quiet
        await person(e, False, 0.3)
        w, sp = await session(e, b); sp.talking = True
        await person(e, True, 0.05)
        t_in = time.monotonic(); mark = e.mark()
        check(await until(lambda: "audio: call gain 0.251" in e.since(mark), 1.0), f"the person over the model: its audio ducked by 12 dB ({time.monotonic() - t_in:.2f} s)")
        await asyncio.sleep(0.5)
        m = b.mark(); await asyncio.sleep(0.4)
        check(any(x.flags & L.MIC_DOUBLE_TALK for x in b.of(L.Mic, m)), "  MIC flagged double talk")
        stx = await b.next(L.Stats, since=m, secs=1.5)
        check(stx and stx.flags & L.STATS_DUCKING, f"  STATS DUCKING ({stx.flags if stx else None})")
        mark = e.mark(); sp.talking = False
        check(await until(lambda: "audio: call gain 1.000" in e.since(mark), 1.0), "  the model quiet: back to its level")
        await sp.stop()
        mark = e.mark()
        e.press()
        end = await b.next(L.End, since=m, secs=2)
        check(end and end.reason == L.Reason.BUTTON, f"the action button: END button ({end})")
        await idle_after(e, b, "the button", mark)

        # ---- other ends
        await person(e, False, 0.5)
        w, sp = await session(e, b); m = b.mark(); mark = e.mark()
        e.proc.send_signal(__import__("signal").SIGHUP)            # "<wake word>, stop" as the PC plays it
        end = await b.next(L.End, since=m, secs=2)
        check(end and end.reason == L.Reason.STOP_WORD, f"\"stop\": END stop_word ({end})"); await sp.stop()
        await idle_after(e, b, "stop", mark)
        # muted: END muted, and no frame of the microphone after it
        w, sp = await session(e, b); m = b.mark(); mark = e.mark()
        ha.cli.switch_command(ha.by["mute"].key, True)
        end = await b.next(L.End, since=m, secs=2)
        i_end = next((i for i, (_, x) in enumerate(b.msgs) if x is end), None)
        await asyncio.sleep(0.5)
        check(end and end.reason == L.Reason.MUTED, f"the microphones muted: END muted ({end})")
        check(i_end is not None and not b.of(L.Mic, i_end + 1), "  no microphone frame after it")
        await sp.stop()
        await idle_after(e, b, "muted", mark)
        m = b.mark(); e.wake(1, "COMPUTER"); await asyncio.sleep(1.0)
        check(not b.of(L.Wake, m), "muted: the wake word starts no session")
        ha.cli.switch_command(ha.by["mute"].key, False); await asyncio.sleep(0.5)
        # no audio from the bridge for LOSS_MS (5 s; a stall under it is ridden out: tests/fake_live_e2e.py stalls):
        # END link, its detail the time, the error ring
        w, sp = await session(e, b); m = b.mark(); mark = e.mark(); t_stop = time.monotonic()
        await sp.stop()
        end = await b.next(L.End, since=m, secs=8)
        took = time.monotonic() - t_stop
        check(end and end.reason == L.Reason.LINK and re.fullmatch(r"no audio from the bridge for 5\.\d s", end.detail) and 4.8 <= took <= 6.5,
              f"no SPK for LOSS_MS: END link after {took:.1f} s ({end})")
        check(await until(lambda: "anim_start_error_short" in open(e.led).read()[len(led):], 2), "  the error ring")
        led = open(e.led).read()
        await idle_after(e, b, "a stall", mark)
        # the link lost while live: the error ring; while starting: Home Assistant gets the request
        w, sp = await session(e, b); mark = e.mark()
        await sp.stop(); await b.close()
        check(await until(lambda: re.search(r"session \d+ ended \(link, the link", e.since(mark)) is not None, 3), "the link lost while live: the session ends")
        check(await until(lambda: "anim_start_error_short" in open(e.led).read()[len(led):], 2), "  the error ring")
        led = open(e.led).read()
        await idle_after(e, b, "the link lost", mark)
        b = await Bridge.link(e)
        m = b.mark(); runs = len(ha.runs); mark = e.mark()
        e.wake(1, "COMPUTER"); w = await b.next(L.Wake, since=m)
        check(w and w.session == 1, f"a new link: its sessions from 1 again ({w})")
        await b.close()
        check(await until(lambda: len(ha.runs) > runs, 3) and ha.phrases[-1] == "Computer", "the link lost while starting: Home Assistant's run for Computer")
        e.press(); await until(lambda: e.state_line() == "idle", 3)
        b = await Bridge.link(e)
        # the bridge's END while starting (it cannot start), and no ACCEPT in time: Home Assistant gets it
        m = b.mark(); runs = len(ha.runs)
        e.wake(1, "COMPUTER"); w = await b.next(L.Wake, since=m)
        await b.send(L.End(w.session, L.Reason.FALLBACK, "no key for the model"))
        check(await until(lambda: len(ha.runs) > runs, 3), "the bridge's END fallback while starting: Home Assistant's run")
        e.press(); await until(lambda: e.state_line() == "idle", 3)
        m = b.mark(); runs = len(ha.runs); t0 = time.monotonic(); mark = e.mark()
        e.wake(1, "COMPUTER"); w = await b.next(L.Wake, since=m)
        end = await b.next(L.End, since=m, secs=3)
        dt = time.monotonic() - t0
        check(end and end.reason == L.Reason.TIMEOUT and 1.4 < dt < 2.2, f"no ACCEPT within live_start_wait (1.5 s): END timeout ({end}, {dt:.2f} s)")
        check(await until(lambda: len(ha.runs) > runs, 2), "  and Home Assistant's run")
        await b.send(L.Accept(w.session))                       # crossed the END: ignored
        await asyncio.sleep(0.4)
        check(re.search(rf"session {w.session} live", e.since(mark)) is None, "  an ACCEPT after it is ignored")
        e.press(); await until(lambda: e.state_line() == "idle", 3)
        # START: not taken here (live_start_by_bridge off)
        m = b.mark(); await b.send(L.Start())
        end = await b.next(L.End, since=m, secs=2)
        check(end and end.session == 0 and end.reason == L.Reason.ERROR, f"START with live_start_by_bridge off: END 0 error ({end})")

        # ---- an announcement during a session: it plays, the model ducked meanwhile, the session goes on.  Not at the
        # session's start: a sound of ours that sounds at ACCEPT is taken for the wake sound's end and passes unducked
        # for up to LA_OWN_PASS (1 s, live.c own_accept), so an announcement begun in it was ducked or not by whether
        # the wake sound ended first (the check failed on every CI run since that rule, 2026-11-28); in the room's quiet
        # part, 5 s of it ahead: the person's part would duck the model as well
        await quiet_start(e)
        w, sp = await session(e, b); sp.talking = True
        await b.send(L.StateMsg(L.State.SPEAKING)); await until(lambda: e.state_line() == "speaking", 2)
        await asyncio.sleep(1.1)                                    # (past LA_OWN_PASS from ACCEPT)
        mark = e.mark(); p0 = os.path.getsize(e.play) if os.path.exists(e.play) else 0; m = b.mark()
        res = await ha.cli.send_voice_assistant_announcement_await_response(f"http://127.0.0.1:{BASE + 9}/a.wav", 15, "hello")
        t = e.since(mark)
        check(res.success and os.path.getsize(e.play) - p0 >= 2 * 48000 * 0.4, f"an announcement during the session plays ({os.path.getsize(e.play) - p0} bytes)")
        check("audio: call gain 0.251" in t, "  the model ducked by 12 dB while it plays")
        check(await until(lambda: "audio: call gain 1.000" in e.since(mark) and e.state_line() == "speaking", 2), f"  then the model's level again, and the session's state ({e.state_line()})")
        check(not b.of(L.End, m), "  the session goes on")
        await end_by_bridge(e, b, w, sp)
        # Home Assistant's own run (an announcement's start_conversation): the session ends first (END wake_other),
        # then the run listens alone; the two assistants never listen at once
        w, sp = await session(e, b); sp.talking = True
        mark = e.mark(); runs = len(ha.runs); m = b.mark()
        res = await ha.cli.send_voice_assistant_announcement_await_response(f"http://127.0.0.1:{BASE + 9}/a.wav", 15, "hello", start_conversation=True)
        ok = await until(lambda: len(ha.runs) > runs, 4)
        end = await b.next(L.End, lambda x: x.session == w.session, since=m, secs=2)
        check(ok and end and end.reason == L.Reason.WAKE_OTHER, f"an announcement that starts a conversation during a session: END wake_other ({end}), then Home Assistant's run")
        i_end = next((i for i, (_, x) in enumerate(b.msgs) if x is end), None)
        check(i_end is not None and not b.of(L.Mic, i_end + 1), "  no MIC after that END")
        t = e.since(mark)
        check(t.rfind("front end: listening 1") > t.find("live: session"), "  listening mode on for the run after the session's end")
        await sp.stop()
        e.press(); await until(lambda: e.state_line() == "idle", 3)
        # a ringing timer: paused for the session, ringing again after
        mark = e.mark()
        ha.cli.send_voice_assistant_timer_event(Tm.VOICE_ASSISTANT_TIMER_FINISHED, "t1", "tea", 60, 0, False)
        beep = r"earcon: 5760 samples @ 48000 Hz, peak 9850"           # (the PC has no stock timer tone: main.c's blip)
        check(await until(lambda: re.search(beep, e.since(mark)) is not None, 3), "a timer rings")
        w, sp = await session(e, b)
        await asyncio.sleep(1.2); mark = e.mark(); await asyncio.sleep(1.5)
        check(w is not None and re.search(beep, e.since(mark)) is None, "  a session pauses it: silent while it runs")
        await end_by_bridge(e, b, w, sp)
        mark = e.mark()
        check(await until(lambda: re.search(beep, e.since(mark)) is not None, 3), "  and rings again after it")
        e.proc.send_signal(__import__("signal").SIGHUP); await asyncio.sleep(0.5)       # "stop": the ring ends

        # ---- swapped selects, every wake word, the button
        await e.words("computer-de-DE"); await e.words("computer-de-DE", "alexa"); await asyncio.sleep(0.3)   # (the first stays first: main.c)
        m = b.mark(); runs = len(ha.runs)
        e.wake(0, "COMPUTER"); w = await b.next(L.Wake, since=m)
        check(w and w.slot == 0, f"Computer in Home Assistant's first select: still Live, by its id ({w})")
        await b.send(L.End(w.session, L.Reason.ERROR, "test")); await until(lambda: len(ha.runs) > runs, 3)
        e.press(); await until(lambda: e.state_line() == "idle", 3)
        m = b.mark(); runs = len(ha.runs)
        e.wake(1, "ALEXA")
        check(await until(lambda: len(ha.runs) > runs, 3) and not b.of(L.Wake, m), "  and Alexa in the second: Home Assistant's")
        e.press(); await until(lambda: e.state_line() == "idle", 3)
        await e.words("alexa"); await e.words("alexa", "computer-de-DE")
        # a detection whose begin is far before its end (3 s here; a detector that gives none says 0): the session's
        # audio still begins at most 2 s before the word's end (WORD_MAX_MS), never 3 s of what came before the word
        mark = e.mark(); m = b.mark(); e.wake(1, "COMPUTER", ms=3000)
        w = await b.next(L.Wake, since=m, secs=4)
        far = re.search(r"the microphone from (\d+) ms before the wake word's end", e.since(mark))
        check(w and far and int(far.group(1)) == 2000, f"a wake word's begin 3 s back: the microphone from 2 s before its end, no further ({far.group(0) if far else None})")
        if w: await b.send(L.End(w.session, L.Reason.ERROR, "test")); await asyncio.sleep(0.3)
        e.press(); await until(lambda: e.state_line() == "idle", 3)
        e.page = Browser(e.web)
        check(e.page.login_with_button(e.proc), "the settings page logged in")
        r = e.page.set(live_wake_word="any")
        check(r.get("applied") == 1 and e.config().get("live_wake_word") == "any", f"live_wake_word=any on the page ({r})")
        m = b.mark(); e.wake(0, "ALEXA"); w = await b.next(L.Wake, since=m)
        check(w and w.phrase == "alexa", f"  every wake word starts Live: Alexa too ({w})")
        await b.send(L.Accept(w.session)); await asyncio.sleep(0.2)
        m = b.mark(); e.press(); end = await b.next(L.End, since=m)
        check(end and end.reason == L.Reason.BUTTON, "  the button ends it")
        await asyncio.sleep(0.5)
        m = b.mark(); runs = len(ha.runs); e.press()
        check(await until(lambda: len(ha.runs) > runs, 3) and not b.of(L.Wake, m), "the button outside a session: Home Assistant's first assistant, never Live")
        e.press(); await until(lambda: e.state_line() == "idle", 3)
        names = {x["name"]: x for x in e.page.state()["settings"]}
        check(all(n in names for n in ("live", "live_wake_word", "live_microphone", "live_max_minutes", "live_start_wait", "live_start_by_bridge")),
              "the settings page lists Live's rows")
        ch = names.get("live_wake_word", {}).get("choices") or names.get("live_wake_word", {}).get("options") or []
        check(not ch or ("none" in ch and "any" in ch and "computer-de-DE" in ch), f"  live_wake_word's choices: none, any, the wake words ({ch})")
        st_, _, exp = e.page.call("GET", "/api/export"); exp = exp.decode()
        check(st_ == 200 and "live_wake_word=any" in exp and "live_microphone=assistant" in exp and "live_max_minutes=30" in exp
              and "\nlive=" not in exp and "live_start_by_bridge" not in exp and __import__("base64").b64encode(e.key()).decode() not in exp,
              "the export: Live's settings, not \"live\" nor \"live_start_by_bridge\" (they open something), never the key")
        r = e.page.set(live_wake_word="computer-de-DE")
        # live_start_by_bridge: what the owner set counts at once, not what the link's HELLO said when it came
        r = e.page.set(live_start_by_bridge="on"); await b.close(); b = await Bridge.link(e)
        check(b.link.peer.caps & L.CAP_START, "live_start_by_bridge on: a new link's HELLO says LIVE_CAP_START")
        r = e.page.set(live_start_by_bridge="off")
        m = b.mark(); await b.send(L.Start()); end = await b.next(L.End, since=m, secs=2)
        check(end and end.session == 0 and end.reason == L.Reason.ERROR and not b.of(L.Wake, m),
              f"  switched off on the page: START refused on that same link, no WAKE ({end})")
        # switched off: END shutdown, the port closed; on: listening again, the bridge back
        w, sp = await session(e, b); m = b.mark()
        r = e.page.set(live="off")
        end = await b.next(L.End, since=m, secs=2)
        check(end and end.reason == L.Reason.SHUTDOWN, f"Live switched off on the page: END shutdown ({end})")
        await sp.stop()
        check(await until(lambda: b.closed, 2) and await until(lambda: not port_open(e.live), 2), "  the link closed, the port too")
        m = len(ha.runs); e.wake(1, "COMPUTER")
        check(await until(lambda: len(ha.runs) > m, 3) and ha.phrases[-1] == "Computer", "  off: Computer is Home Assistant's second assistant, as upstream")
        e.press(); await until(lambda: e.state_line() == "idle", 3)
        r = e.page.set(live="on")
        check(await until(lambda: port_open(e.live), 3), "on again: listening")
        b = await Bridge.link(e)
        w, sp = await session(e, b); m = b.mark()
        e.proc.send_signal(__import__("signal").SIGTERM)
        end = await b.next(L.End, since=m, secs=2)
        check(end and end.reason == L.Reason.SHUTDOWN and end.session == w.session, f"SIGTERM: END shutdown ({end})")
        await sp.stop()
    finally:
        if b: await b.close()
        e.close(); httpd.shutdown()
    if check.failed: print("     the Echo's log, last lines:\n" + e.tail(80))
    print("FAILED" if check.failed else "all good")
    sys.exit(1 if check.failed else 0)


def port_open(p):
    try: socket.create_connection(("127.0.0.1", p), 0.2).close(); return True
    except OSError: return False


if __name__ == "__main__":
    asyncio.run(main())
