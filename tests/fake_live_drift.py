#!/usr/bin/env python3
"""hassmic Live's two clocks on the PC (docs/live.md "Audio", live_audio.h la_slip): the bridge stand-in paces SPK by
its own clock, 6000 ppm fast in one session and 6000 ppm slow in the next, 3 frames ahead of it (SPK_LEAD allows 5),
the model talking for 1 s and silent (FILL) for 1.5 s in turns; the Echo's Voip stream plays by the PC's clock
(audio_file.c).  45 s of each is 13 frames of drift, past what call.c's jitter buffer holds (MAXBUF 12: the bridge
faster ends in a skip ahead, slower in waits for a late frame).  The Echo holds its buffer's depth by leaving out or
doubling FILL frames only: no skip, no more waits than a session's end has, slips said in the log, and each of them
on a FILL frame (the model's words played whole: every tone frame in the Voip stream, none twice).  The real clocks are
100 ppm apart at most; tests/unit/live_test.c has an hour of those through the same buffer."""
import asyncio, os, re, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import livelink as L
from live_echo import Echo, Bridge, check, until, write_raw, RATE
import numpy as np

BASE = 26700
PPM = 6000
SECS = 45
HZ = 437.31                                     # (440 Hz repeats every 5 frames: no frame would be its own)


async def speak(b, ppm, secs, lead=3):
    """SPK at the bridge's clock, PPM off ours: tone frames (numbered in their samples) while talking, FILL else"""
    t0 = time.monotonic(); seq = 0; talking = []
    step = 0.02 / (1 + ppm * 1e-6)
    while seq * step < secs:
        talk = (seq % 125) < 50                              # 1 s of words, 1.5 s of silence
        pcm = L.tone(seq, 8000, HZ) if talk else bytes(L.PCM_BYTES)
        await b.send(L.Spk(seq, 0 if talk else L.SPK_FILL, pcm))
        if talk: talking.append(seq)
        seq += 1
        await asyncio.sleep(max(0.0, t0 + (seq - lead) * step - time.monotonic()))
    return talking


def words_whole(e, v0, n):
    """the Voip stream from byte V0 on: of the session's N frames' tone frames, how many played, and those played twice"""
    pcm = np.fromfile(e.voip, dtype="<i2")[v0 // 2:] if os.path.exists(e.voip) else np.zeros(0, "<i2")
    seen = {}
    for i in range(len(pcm) // L.SAMPLES):
        f = pcm[i * L.SAMPLES:(i + 1) * L.SAMPLES]
        if np.abs(f).max() > 1000: seen[f.tobytes()] = seen.get(f.tobytes(), 0) + 1
    tones = [s for s in range(n) if (s % 125) < 50]
    counts = [seen.get(L.tone(s, 8000, HZ), 0) for s in tones]
    return sum(1 for c in counts if c), len(tones), [s for s, c in zip(tones, counts) if c > 1]


async def session(e, b, ppm, what):
    m, mark = b.mark(), e.mark()
    v0 = os.path.getsize(e.voip) if os.path.exists(e.voip) else 0
    e.wake(0, "ALEXA")
    w = await b.next(L.Wake, since=m)
    check(w is not None, f"{what}: WAKE")
    await b.send(L.Accept(w.session))
    await until(lambda: e.logged(rf"session {w.session} live"), 2)
    talking = await speak(b, ppm, SECS)
    await b.send(L.End(w.session, L.Reason.IDLE))
    await until(lambda: re.search(rf"live: session {w.session} ended", e.since(mark)) is not None, 3)
    await asyncio.sleep(0.5)
    t = e.since(mark)
    skips = re.findall(r"call: playout skipped ahead (\d+) times .*, waited (\d+) times", t)
    skipped, waited = (int(skips[-1][0]), int(skips[-1][1])) if skips else (0, 0)
    # (said once a second at most, counted: "FILL frames left out N, played twice M")
    slips = [(int(a), int(b)) for a, b in re.findall(r"FILL frames left out (\d+), played twice (\d+)", t)]
    out = sum(a for a, _ in slips); twice = sum(b for _, b in slips)
    heard, sent, again = words_whole(e, v0, talking[-1] + 1 if talking else 0)
    check(heard >= 0.95 * sent and not again, f"  {what}: the model's words played whole, {heard} of {sent} tone frames, none twice ({again[:5]})")
    return skipped, waited, out, twice


async def main():
    e = Echo(BASE, "live=on\nlive_wake_word=any\nlive_max_minutes=0\nvolume=100\n",
             env={"HASSMIC_LIVE_TIMES": "5000:5000:15000:2000"})
    e.env["HASSMIC_CAP"] = write_raw(os.path.join(e.top, "room.raw"), np.random.default_rng(5).normal(0, 20, 8 * RATE))
    e.start()
    try:
        check(e.wait_up(), "the Echo is up")
        await until(lambda: e.key() is not None and e.logged("live: listening on TCP"), 5)
        await asyncio.sleep(max(0.0, 4.5 - (time.monotonic() - e.t0)))
        b = await Bridge.link(e)
        skipped, waited, out, twice = await session(e, b, PPM, f"the bridge {PPM} ppm fast")
        check(skipped == 0, f"the bridge {PPM} ppm fast for {SECS} s: no skip ahead ({skipped})")
        # (the other way at most twice: a burst of this test's own, held up on a loaded PC, is taken out at once)
        check(out >= 8 and twice <= 2, f"  FILL frames left out ({out}), hardly one doubled ({twice})")
        skipped, waited2, out2, twice2 = await session(e, b, -PPM, f"the bridge {PPM} ppm slow")
        check(skipped == 0 and waited2 <= 5, f"the bridge {PPM} ppm slow for {SECS} s: no skip, no waits but the end's ({skipped}, {waited2})")
        check(twice2 >= 8 and out2 <= 2, f"  FILL frames doubled ({twice2}), hardly one left out ({out2})")
        await b.close()
    finally:
        e.close()
    if check.failed:
        print("     the Echo's log, last lines:\n" + e.tail(60))
    print("FAILED" if check.failed else "all good")
    sys.exit(1 if check.failed else 0)


if __name__ == "__main__":
    asyncio.run(main())
