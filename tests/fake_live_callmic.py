#!/usr/bin/env python3
"""hassmic Live's call microphone when it is slow to start (live_microphone=call; the first real sessions on athena,
2026-11-28: the call microphone's first frame 3.3 s after ACCEPT, the bridge's END after 1 s without MIC).

The PC's stand-in (HASSMIC_CALL_CAP_START, live_audio.c): callmic_open takes 3 s.
 - Echo A, the assistant's capture going on meanwhile (as with HOTWORD held, live_hot_hold): its frames go to the
   bridge until micHfp's first, then micHfp's; numbered on, never 400 ms without a MIC frame, the session up.
 - Echo B, the assistant's capture standing still too (":one": athena's one recorder changing its source): silence in
   its place from MIC_FILL_MS on, a frame per 20 ms (as many frames as the time it stood still), numbered on; the
   assistant's again after it, then micHfp's; the session up all the while.
Both: the bridge's rule (docs/live.md STALL: 1 s without MIC ends the session) never comes near."""
import asyncio, os, re, sys, time
import numpy as np
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import livelink as L
from live_echo import Echo, Bridge, Speaker, check, until, write_raw, tone, mic_pcm, RATE

BASE = 26520
HOLD = 6.0                                      # seconds after ACCEPT the test watches


def pitch(frames):
    """each 20 ms frame's frequency by its zero crossings, None for a frame without sound"""
    out = []
    for f in np.asarray(frames, dtype=float):
        out.append(None if (f ** 2).mean() < 1e4 else np.count_nonzero(np.diff(np.signbit(f))) * RATE / 2 / len(f))
    return out


def near(ps, hz):
    """the share of frames at about HZ (zero crossings in 20 ms: steps of 25 Hz)"""
    return sum(v is not None and abs(v - hz) < 40 for v in ps) / max(1, len(ps))


async def session(e, b, one):
    at = await e.clock() + RATE // 2
    e.wake(1, "COMPUTER", at=at)
    w = await b.next(L.Wake, secs=3)
    check(w is not None, f"{e.name}: a session ({w})")
    await asyncio.sleep(0.6)
    m = b.mark(); t_acc = time.monotonic()
    await b.send(L.Accept(w.session)); sp = Speaker(b); sp.talking = False      # (FILL: the Echo's own stall rule)
    await asyncio.sleep(HOLD)
    ends = [x for x in b.of(L.End, m)]
    check(not ends, f"{e.name}: the session still up {HOLD:.0f} s after ACCEPT (no END: {ends})")
    ts = [t for t, x in b.msgs[m:] if isinstance(x, L.Mic)]
    gaps = np.diff([t_acc] + ts) if ts else [HOLD]
    check(max(gaps) < 0.4, f"{e.name}: never 400 ms without a MIC frame after ACCEPT (longest {max(gaps) * 1000:.0f} ms; the bridge's STALL is 1 s)")
    seqs, _, pcm = mic_pcm(b.msgs)
    check(seqs == list(range(len(seqs))), f"{e.name}: numbered without a gap or a repeat ({len(seqs)} frames)")
    after = [x for x in b.of(L.Mic, m)]
    # the frames since ACCEPT as many as its time (a fill counts its silence at 20 ms a frame), within the burst a
    # held capture may bring and the test's own timing
    want = HOLD / 0.02
    check(abs(len(after) - want) < 0.1 * want, f"{e.name}: {len(after)} frames for {HOLD:.0f} s (want {want:.0f})")
    k = re.search(r"the call microphone \(micHfp\) from frame (\d+) on", e.log())
    check(k is not None, f"{e.name}: micHfp's frames after its start")
    started = re.search(r"audio: the call microphone opens in (\d+) ms", e.log())
    check(started is not None, f"{e.name}: the stand-in's 3 s start")
    if k:
        k = int(k.group(1)); n0 = seqs.index(after[0].seq) if after else 0
        frames = pcm.reshape(-1, L.SAMPLES)
        p = pitch(frames[n0:k]); ph = pitch(frames[k + 1:])
        # (the stand-ins' files loop: a block of nothing, a frame cut in two, now and then)
        check(near(ph, 700) > 0.95, f"{e.name}: the call pipeline's (700 Hz) from frame {k} on ({near(ph, 700):.0%} of its frames)")
        check(k - n0 > 120, f"{e.name}: micHfp from about 3 s after ACCEPT ({(k - n0) * 20} ms of frames before it)")
        if not one:
            check(near(p, 437) > 0.95, f"{e.name}: the assistant's (437 Hz) until then ({near(p, 437):.0%} of its frames)")
        else:
            silent = sum(v is None for v in p)
            check(silent >= 100, f"{e.name}: silence while both microphones stood still ({silent} frames of {len(p)})")
            check(e.logged(r"live: session \d+: no microphone audio for \d+ ms \(the capture stands still\)"), f"{e.name}: the stand-still said")
            check(e.logged(r"live: session \d+: the microphone back after \d+ ms, \d+ frames of silence sent meanwhile"), f"{e.name}: and its end")
    await sp.stop(); await b.send(L.End(w.session, L.Reason.IDLE)); await asyncio.sleep(0.4)


async def main():
    conf = "live=on\nlive_wake_word=computer-de-DE\nlive_microphone=call\n"
    a = Echo(BASE, conf); b = Echo(BASE + 10, conf)
    for e, start in ((a, "3000"), (b, "3000:one")):
        e.env["HASSMIC_CAP"] = write_raw(os.path.join(e.top, "tone.raw"), tone(6))
        e.env["HASSMIC_CALL_CAP"] = write_raw(os.path.join(e.top, "call.raw"), tone(2, hz=700, amp=4000))
        e.env["HASSMIC_CALL_CAP_START"] = start
    a.name, b.name = "A (assistant's goes on)", "B (one recorder)"
    a.start(); b.start()
    try:
        check(a.wait_up() and b.wait_up(), "two Echos up")
        await until(lambda: a.key() and b.key() and a.logged("live: listening") and b.logged("live: listening"), 5)
        for e in (a, b):
            await e.home_assistant(); await e.words("alexa", "computer-de-DE")
        await asyncio.sleep(max(0.0, 4.5 - (time.monotonic() - a.t0)))
        ba, bb = await Bridge.link(a), await Bridge.link(b)
        await asyncio.gather(session(a, ba, False), session(b, bb, True))
        await ba.close(); await bb.close()
    finally:
        a.close(); b.close()
    if check.failed:
        print("     the Echos' logs, last lines:\n" + a.tail(40) + "\n" + b.tail(40))
    print("FAILED" if check.failed else "all good")
    sys.exit(1 if check.failed else 0)


if __name__ == "__main__":
    asyncio.run(main())
