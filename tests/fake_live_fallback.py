#!/usr/bin/env python3
"""hassmic Live's fallback to Home Assistant on the PC, byte for byte against upstream (docs/live.md "Design": the
fallback).

Four Echos hear the same wake word ("computer-de-DE", the Live word, with its aligner) at the same capture sample of the
same capture: R0 with Live off (upstream's run), R1 with Live on and no bridge (upstream's, all of it), R2 with a
bridge that never accepts (END timeout after live_start_wait, then Home Assistant's run), R3 with a bridge that ends
the session itself before ACCEPT (END error).  Each run Home Assistant gets must be R0's:
  speech (testdata/alexa_espeak.raw, the wake sound off: upstream's own gain hold over the sound's span is timed by the
  sound's thread): the lead-in and every whole piece of R0's replay, the same bytes (beyond them each run's blocks are
  cut where its replay caught up, and the gain goes by frames within each piece: upstream's own runs differ there);
  stationary noise (-62 dBFS, the wake sound on): the whole stream, as far as every run has it: the same gain from the
  wake word's level (main.c send_mic: within 3 s of the word, which a fallback after 3 s must still be), from the
  same sample on (the aligner's answer from its own window, at its own time, also while the session waited)."""
import asyncio, os, re, sys, time
import numpy as np
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import livelink as L
from live_echo import Echo, Bridge, check, until, write_raw, RATE, LEAD_IN, ROOT

BASE = 26500
SPEECH = os.path.join(ROOT, "testdata", "alexa_espeak.raw")
LOOP = 134407                                   # samples in that file; the capture loops it
AT_SPEECH = LOOP + 400 + 33300                  # the second loop's "Alexa" ends about here (2.08 s into it)
AT_NOISE = 8 * RATE
RUNS = ("R0 Live off", "R1 Live on, no bridge", "R2 Live on, never accepted", "R3 Live on, the bridge's END")


def first_diff(a, b):
    n = min(len(a), len(b))
    x, y = np.frombuffer(bytes(a[:n]), np.uint8), np.frombuffer(bytes(b[:n]), np.uint8)
    d = np.nonzero(x != y)[0]
    return int(d[0]) if len(d) else None


async def one(i, k, cap, at, extra, need, env):
    """Echo K of case I: started, Home Assistant and (R2, R3) a bridge linked, the wake word at sample AT; its first
    run once NEED bytes came (or 20 s)"""
    config = "" if k == 0 else "live=on\nlive_wake_word=computer-de-DE\n"
    e = Echo(BASE + 10 * (4 * i + k), config + extra, cap=cap, env=env)
    e.start()
    r = {"e": e, "b": None}
    if not await asyncio.get_running_loop().run_in_executor(None, e.wait_up):
        r["err"] = "not up"; return r
    if k: await until(lambda: e.key() and e.logged("live: listening"), 5)
    ha = await e.home_assistant(); await e.words("alexa", "computer-de-DE"); r["ha"] = ha
    if k >= 2:
        b = await Bridge.link(e); r["b"] = b
        if k == 3:
            async def ender():
                w = await b.next(L.Wake, secs=30)
                if w:
                    await asyncio.sleep(1.0)
                    await b.send(L.End(w.session, L.Reason.ERROR, "no model to talk to"))
            r["task"] = asyncio.get_running_loop().create_task(ender())
    now = await e.clock()
    r["early"] = at - now
    e.wake(1, "COMPUTER", at=at)
    await until(lambda: ha.runs and len(ha.runs[0]) >= need, 20, 0.05)
    await asyncio.sleep(0.3)
    return r


def replay_pieces(chunks):
    """the lead-in's messages, then how many whole 2048-byte pieces of the replay follow them"""
    n, got = 0, 0
    while n < len(chunks) and got < LEAD_IN: got += chunks[n]; n += 1
    k = 0
    while n + k < len(chunks) and chunks[n + k] == 2048: k += 1
    return got == LEAD_IN, k


async def case(i, name, cap, at, extra, need, whole, env):
    print(f"---- {name}")
    rs = await asyncio.gather(*(one(i, k, cap, at, extra, need, env) for k in range(4)))
    try:
        for k, r in enumerate(rs):
            check("err" not in r and r.get("early", 0) > RATE // 2, f"{RUNS[k]}: set up before the wake word ({r.get('early', 0) / RATE:.1f} s ahead)")
        ref = rs[0]["ha"]
        check(len(ref.runs) == 1 and len(ref.runs[0]) >= need, f"R0: one run, {len(ref.runs[0]) if ref.runs else 0} bytes")
        lead_ok, k0 = replay_pieces(ref.chunks[0]) if ref.chunks else (False, 0)
        check(lead_ok and k0 >= 1, f"R0: the lead-in, then {k0} whole pieces of the replay")
        how = re.findall(r"wake: (the word ends [^\n]*|\d+ ms of the word's tail left out[^\n]*)", rs[0]["e"].log())
        print(f"     (R0: {how[-1] if how else 'no word end logged'})")
        for k in range(1, 4):
            e, ha = rs[k]["e"], rs[k]["ha"]
            run = ha.runs[0] if ha.runs else b""
            check(len(ha.runs) == 1 and ha.phrases == ref.phrases, f"{RUNS[k]}: one run, the wake word's ({ha.phrases} / {ref.phrases})")
            lk, kk = replay_pieces(ha.chunks[0]) if ha.chunks else (False, 0)
            if whole:
                n = min(len(run), len(ref.runs[0]))
                d = first_diff(run, ref.runs[0])
                check(n >= need and d is None, f"  the whole stream R0's, byte for byte ({n} bytes: {(n - LEAD_IN) / 2 / RATE:.2f} s after the lead-in; {kk} pieces of replay at once){'' if d is None else f': first difference at byte {d}'}")
            else:
                n = LEAD_IN + 2048 * k0
                d = first_diff(run[:n], ref.runs[0][:n])
                check(len(run) >= n and kk >= k0 and d is None, f"  the lead-in and R0's {k0} whole replay pieces, byte for byte ({n} bytes; its replay {kk} pieces at once){'' if d is None else f': first difference at byte {d}'}")
            if k == 1:
                check(not e.logged(r"live: session"), "  no session: upstream's path")
            if k >= 2:
                why = r"timeout, here: no ACCEPT in time" if k == 2 else r"error, the bridge: no model to talk to"
                m = re.search(rf"live: session \d+ ended \({why}\) after (\d+) ms: Home Assistant gets the request", e.log())
                check(m is not None, f"  the session ended ({why}) and Home Assistant got the request{f' after {m.group(1)} ms' if m else ''}")
                if k == 2: check(m and 2900 <= int(m.group(1)) <= 3700, "  after live_start_wait (3 s) from WAKE")
        if check.failed:
            for k, r in enumerate(rs):
                print(f"     {RUNS[k]}: chunks {r['ha'].chunks[0][:40] if r.get('ha') and r['ha'].chunks else None}")
    finally:
        for r in rs:
            if r.get("task"): r["task"].cancel()
            if r.get("b"): await r["b"].close()
            r["e"].close()
    if check.failed:
        for k, r in enumerate(rs): print(f"     {RUNS[k]}'s log, last lines:\n" + r["e"].tail(25))


async def main():
    import tempfile; top = tempfile.gettempdir()
    rng = np.random.default_rng(7)
    noise = write_raw(os.path.join(top, f"live-fallback-noise-{os.getpid()}.raw"), rng.normal(0, 32768 * 10 ** (-62 / 20), 40 * RATE))
    try:
        aligner = {"HASSMIC_WAKEALIGN": os.path.join(ROOT, "wakealign")}
        only = [int(x) for x in sys.argv[1:]]              # (the cases by number, for a look at one)
        if not only or 0 in only: await case(0, "speech, the word's end by its aligner (the wake sound off)", SPEECH, AT_SPEECH, "wake_sound=off\n", LEAD_IN + 3 * 2 * RATE, False, aligner)
        if not only or 1 in only: await case(1, "speech, the word's end by its level: no aligner (the wake sound off)", SPEECH, AT_SPEECH, "wake_sound=off\n", LEAD_IN + 3 * 2 * RATE, False, {})
        if not only or 2 in only: await case(2, "stationary noise, the aligner (the wake sound on)", noise, AT_NOISE, "", LEAD_IN + 5 * 2 * RATE, True, aligner)
    finally:
        os.unlink(noise)
    print("FAILED" if check.failed else "all good")
    sys.exit(1 if check.failed else 0)


if __name__ == "__main__":
    asyncio.run(main())
