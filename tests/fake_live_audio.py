#!/usr/bin/env python3
"""hassmic Live's microphone on the PC, sample by sample (docs/live.md "Design": the audio paths).

The assistant's microphone (live_microphone=assistant, the default): the capture (HASSMIC_CAP) is a tone whose frames
never repeat; a wake word at a capture sample the test chooses; every MIC frame of the session, the backlog's and the
live ones, before ACCEPT and after it, is the capture's samples at exactly their place (seq 0 at 100 ms before the
wake word's begin), at one gain: no gap, no repeat, no step where the burst ends or where ACCEPT comes.  The call
microphone is never opened on this path (no "micHfp" in the log) although the PC has one.
FAR (docs/live.md MIC): never while nothing of the model's plays (FILL only); set once its audio plays here; cleared
again within the echo's hang (what played held, falling 20 dB/s, call.c's) after it goes quiet, never stuck.
The call microphone (live_microphone=call, HASSMIC_CALL_CAP a 700 Hz tone): the assistant's frames until ACCEPT, then
the call pipeline's from one frame on, numbered on without a gap; while it stalls (HASSMIC_CALL_CAP_STALL) the
assistant's fill in, numbered on; back when it delivers again."""
import asyncio, os, re, sys, time
import numpy as np
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import livelink as L
from live_echo import Echo, Bridge, Speaker, check, until, write_raw, tone, RATE

BASE = 26450
N = 6 * RATE                                    # the tone file: 120 blocks of 800, looped by the capture
P = N + 800                                     # audio_file.c reads a block of nothing at the file's end, then rewinds


def pitch(frames):
    """the frequency of each 20 ms frame with sound in it by its zero crossings (the capture's block of nothing at
    each loop of its file left out)"""
    x = np.asarray(frames, dtype=float)
    if not len(x):
        return []
    e = (x ** 2).mean(1)
    whole = e > 0.7 * np.median(e[e > 1e4]) if (e > 1e4).any() else e > 1e4     # (a frame the block cut in two: out)
    return [np.count_nonzero(np.diff(np.signbit(f))) * RATE / 2 / len(f) for f, w in zip(x, whole) if w]


async def main():
    capf = None
    a = Echo(BASE, "live=on\nlive_wake_word=computer-de-DE\n", env={})
    capf = write_raw(os.path.join(a.top, "tone.raw"), tone(N / RATE))
    ref = np.concatenate([np.fromfile(capf, dtype="<i2").astype(float), np.zeros(P - N)])     # as the capture loops it
    a.env["HASSMIC_CAP"] = capf
    a.env["HASSMIC_CALL_CAP"] = write_raw(os.path.join(a.top, "call.raw"), tone(2, hz=700, amp=4000))
    c = Echo(BASE + 10, "live=on\nlive_wake_word=computer-de-DE\nlive_microphone=call\n")
    c.env["HASSMIC_CAP"] = capf
    c.env["HASSMIC_CALL_CAP"] = write_raw(os.path.join(c.top, "call.raw"), tone(2, hz=700, amp=4000))
    stall = os.path.join(c.top, "stall"); c.env["HASSMIC_CALL_CAP_STALL"] = stall
    a.start(); c.start()
    try:
        check(a.wait_up() and c.wait_up(), "two Echos up")
        await until(lambda: a.key() and c.key() and a.logged("live: listening") and c.logged("live: listening"), 5)
        for e in (a, c):
            await e.home_assistant(); await e.words("alexa", "computer-de-DE")
        await asyncio.sleep(max(0.0, 4.5 - (time.monotonic() - a.t0)))
        ba, bc = await Bridge.link(a), await Bridge.link(c)

        # ---- the assistant's microphone: every sample in its place
        at = await a.clock() + RATE // 2                 # the wake word ends half a second from now
        a.wake(1, "COMPUTER", at=at)
        w = await ba.next(L.Wake, secs=3)
        check(w is not None, f"a session ({w})")
        await asyncio.sleep(0.8)
        await ba.send(L.Accept(w.session)); sp = Speaker(ba); sp.talking = False      # (FILL: nothing plays)
        await asyncio.sleep(2.2)
        seqs, flags, pcm = __import__("live_echo").mic_pcm(ba.msgs)
        start = at - 9600 - 1600                         # 600 ms of the word, 100 ms before it
        n = len(seqs)
        check(seqs == list(range(n)) and n > 120, f"{n} frames numbered from 0 without a gap")
        x = pcm.astype(float)
        idx = (start + np.arange(len(x))) % P
        exp = ref[idx]
        big = np.abs(exp) > 1000
        g = np.median(x[big] / exp[big])
        err = np.abs(x - g * exp)
        err1 = np.abs(x - g * ref[(idx + 1) % P]); errm = np.abs(x - g * ref[(idx - 1) % P])
        check(err.max() <= 3 and min(err1.max(), errm.max()) > 50,
              f"every sample the capture's at its place (largest error {err.max():.1f}; a sample off: {min(err1.max(), errm.max()):.0f}), gain {20 * np.log10(g):+.2f} dB")
        bad = np.nonzero(err > 3)[0]
        if len(bad): print(f"     (first bad sample {bad[0]} = frame {bad[0] // L.SAMPLES}, {len(bad)} bad; frames bad: {sorted(set((bad // L.SAMPLES).tolist()))[:20]})")
        ef = (exp.reshape(-1, L.SAMPLES) ** 2).mean(1)
        full = ef > 1e5                                  # (the frames where the capture had the tone: not its block of zeros)
        fr = (x.reshape(-1, L.SAMPLES) ** 2).mean(1)[full] / ef[full]
        steps = np.abs(10 * np.log10(fr[1:] / fr[:-1]))
        burst = int(re.search(r"(\d+) ms at once", a.log()).group(1)) // 20
        check(steps.max() < 0.05, f"one gain from the first frame to the last: the largest step between frames {steps.max():.3f} dB (the burst's {burst} frames, ACCEPT, the live ones)")
        check(not any(f & L.MIC_FAR for f in flags), "no FAR while nothing of the model's plays (FILL only)")
        check("micHfp" not in a.log(), "the assistant's path: the call microphone never opened (though the PC has one)")

        # ---- FAR: set while the model's audio plays here, cleared within the hang after it, never stuck
        m = ba.mark(); t_on = time.monotonic(); sp.talking = True
        await asyncio.sleep(1.5)
        t_off = time.monotonic(); sp.talking = False
        await asyncio.sleep(3.5)
        ts = [(t, x) for t, x in ba.msgs[m:] if isinstance(x, L.Mic)]
        first_far = next((t for t, x in ts if x.flags & L.MIC_FAR), None)
        last_far = max((t for t, x in ts if x.flags & L.MIC_FAR), default=None)
        check(first_far is not None and first_far - t_on < 0.4, f"FAR from the model's first audible frames ({(first_far - t_on) if first_far else None} s after its audio began)")
        on = [x for t, x in ts if t_on + 0.5 < t < t_off]
        check(on and all(x.flags & L.MIC_FAR for x in on), "  on all the while it plays")
        check(last_far is not None and 1.0 < last_far - t_off < 3.2, f"  cleared {last_far - t_off if last_far else None:.2f} s after it went quiet (the echo's hang: a -15 dBFS model held, falling 20 dB/s)")
        check(not any(x.flags & L.MIC_FAR for t, x in ts if t > t_off + 3.2), "  and stays off")
        await sp.stop(); await ba.send(L.End(w.session, L.Reason.IDLE)); await asyncio.sleep(0.4)

        # ---- the call microphone: the assistant's until ACCEPT, then micHfp, numbered on
        at = await c.clock() + RATE // 2
        c.wake(1, "COMPUTER", at=at)
        w = await bc.next(L.Wake, secs=3)
        await asyncio.sleep(0.6)
        m_acc = bc.mark()
        await bc.send(L.Accept(w.session)); spc = Speaker(bc); spc.talking = False
        check(await until(lambda: c.logged(r"live: the call microphone \(micHfp\) from frame \d+ on"), 4), "the call microphone: micHfp's frames after ACCEPT")
        await asyncio.sleep(1.0)
        seqs, flags, pcm = __import__("live_echo").mic_pcm(bc.msgs)
        frames = pcm.reshape(-1, L.SAMPLES).astype(float)
        p = pitch(frames)
        k = int(re.search(r"the call microphone \(micHfp\) from frame (\d+) on", c.log()).group(1))
        check(seqs == list(range(len(seqs))), f"numbered without a gap across the switch ({len(seqs)} frames)")
        pk = pitch(frames[:k]); pk1 = pitch(frames[k + 1:])
        check(all(abs(v - 437) < 40 for v in pk) and all(abs(v - 700) < 40 for v in pk1),
              f"the assistant's (437 Hz) up to frame {k}, the call pipeline's (700 Hz) from then on")
        open(stall, "w").close(); m = bc.mark()
        check(await until(lambda: c.logged("call: micHfp stalls"), 3), "micHfp stalls")
        await asyncio.sleep(1.0)
        mid = [x for x in bc.of(L.Mic, m)]
        pm = pitch(np.frombuffer(b"".join(x.pcm for x in mid[-20:]), "<i2").reshape(-1, L.SAMPLES))
        check(len(mid) > 30 and all(abs(v - 437) < 40 for v in pm), f"  the assistant's fills in meanwhile ({len(mid)} frames)")
        os.unlink(stall); m = bc.mark()
        check(await until(lambda: c.logged("call: micHfp is back"), 4), "  micHfp back")
        await asyncio.sleep(0.8)
        pb = pitch(np.frombuffer(b"".join(x.pcm for x in bc.of(L.Mic, m)[-15:]), "<i2").reshape(-1, L.SAMPLES))
        check(all(abs(v - 700) < 40 for v in pb), "  and its frames again")
        seqs, _, _ = __import__("live_echo").mic_pcm(bc.msgs)
        check(seqs == list(range(len(seqs))), f"numbered on through it all without a gap or a repeat ({len(seqs)})")
        await spc.stop(); await bc.send(L.End(w.session, L.Reason.IDLE)); await asyncio.sleep(0.4)
        await ba.close(); await bc.close()
    finally:
        a.close(); c.close()
    if check.failed:
        print("     the Echos' logs, last lines:\n" + a.tail(30) + "\n" + c.tail(40))
    print("FAILED" if check.failed else "all good")
    sys.exit(1 if check.failed else 0)


if __name__ == "__main__":
    asyncio.run(main())
