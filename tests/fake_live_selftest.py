#!/usr/bin/env python3
"""hassmic Live's audio test on the PC (docs/live-page.md "The audio test"; src/hassmic/live_diag.c, live_diag_an.c), as
the settings page runs it (POST /api/live/test, GET /api/live).  The PC has no room between its speaker and its
microphone: HASSMIC_LIVE_DIAG_ECHO puts the test sound back into what each path delivers at a known delay and level
(the assistant's 150 ms and 30 dB under, the call microphone's 80 ms and 40 dB under), over rooms of known noise
(HASSMIC_CAP at -60 dBFS, HASSMIC_CALL_CAP at -50, which call.c's gate turns down 12 dB).

Three Echos:
  - the kitchen (both microphones): refused while muted, with do not disturb on, with Live off, while a Live session
    has the Echo (a wake word's, STARTING), while a test runs; a whole run: the Voip stream played the sound at the
    assistant's volume, each path's room, echo, how far over the room, how much under what was sent, its delay,
    Live's own chain, the verdicts (usable, good) and the call microphone recommended, the log's one line; the claim
    let go after it (a Live session starts); ended early by Home Assistant's wake word (its run goes on), the action
    button (no run), a "stop", a mute, the page's Stop, Live switched off, each said, the Voip stream closed at once, and nothing held:
    the next test starts;
    The call microphone's start (HASSMIC_CALL_CAP_START: 1 s, the assistant's capture going on): its first frame after
    about a second, the assistant's capture never still meanwhile;
  - the hall (a call microphone that delivers nothing, HASSMIC_CALL_CAP_STALL; its opening holds the assistant's
    capture 0.8 s, athena's one recorder): said, the assistant's kept, the stand-still measured;
  - the bedroom (no call microphone): one part, a loud echo: poor, the assistant's the only one."""
import asyncio, json, os, re, signal, sys, time
import numpy as np
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import livelink as L
from live_echo import Echo, Bridge, check, until, write_raw, RATE
from webclient import Browser, wait_port
from aioesphomeapi import VoiceAssistantEventType as Ev

BASE = 26850


def noise(path, dbfs, secs=10, seed=1):
    return write_raw(path, np.random.default_rng(seed).normal(0, 10 ** (dbfs / 20) * 32768, RATE * secs))


def live(b):
    st, _, data = b.call("GET", "/api/live")
    return json.loads(data) if st == 200 else {}


def test(b): return live(b).get("test", {})


def start(b, secs=6.0):
    """POST start, asked again while a sound of the Echo's own still plays (the login's chime): (status, answer)"""
    end = time.monotonic() + secs
    while True:
        st, _, data = b.call("POST", "/api/live/test", b"start")
        j = json.loads(data)
        if st == 200 or "plays something" not in j.get("error", "") or time.monotonic() > end: return st, j
        time.sleep(0.3)


async def finished(b, secs=30):
    await until(lambda: test(b).get("state") != "running", secs, 0.25)
    return test(b)


def path(t, name): return next((p for p in t.get("paths", []) if p["path"] == name), None)


def near(x, want, tol): return x is not None and abs(x - want) <= tol


def voip_growing(e, secs=0.4):
    a = os.path.getsize(e.voip) if os.path.exists(e.voip) else 0
    time.sleep(secs)
    return (os.path.getsize(e.voip) if os.path.exists(e.voip) else 0) > a


async def end_session(bridge, w):
    """a session the bridge took (ACCEPT) and ended (END idle): no fallback, no run of Home Assistant's after it"""
    if not w: return
    await bridge.send(L.Accept(w.session)); await asyncio.sleep(0.3)
    await bridge.send(L.End(w.session, L.Reason.IDLE, "test"))


async def main():
    k = Echo(BASE, "live=on\nlive_wake_word=computer-de-DE\nlive_start_wait=3000\n", name="Kitchen Echo",
             env={"HASSMIC_LOGIN_MS": "20000:500", "HASSMIC_LIVE_DIAG_ECHO": "150:-30,80:-40"})
    h = Echo(BASE + 10, "live=on\n", name="Hall Echo", env={"HASSMIC_LOGIN_MS": "20000:500", "HASSMIC_LIVE_DIAG_ECHO": "120:-30",
             "HASSMIC_LIVE_DIAG_TIMES": "300:2000:500"})
    r = Echo(BASE + 20, "live=on\n", name="Bedroom Echo", env={"HASSMIC_LOGIN_MS": "20000:500", "HASSMIC_LIVE_DIAG_ECHO": "200:-15"})
    k.env["HASSMIC_CAP"] = noise(os.path.join(k.top, "room.raw"), -60)
    k.env["HASSMIC_CALL_CAP"] = noise(os.path.join(k.top, "call.raw"), -50, seed=2)
    h.env["HASSMIC_CAP"] = noise(os.path.join(h.top, "room.raw"), -60, seed=3)
    h.env["HASSMIC_CALL_CAP"] = noise(os.path.join(h.top, "call.raw"), -50, seed=4)
    h.env["HASSMIC_CALL_CAP_STALL"] = os.path.join(h.top, "stall"); open(h.env["HASSMIC_CALL_CAP_STALL"], "w").close()
    k.env["HASSMIC_CALL_CAP_START"] = "1000"
    h.env["HASSMIC_CALL_CAP_START"] = "800:one"
    r.env["HASSMIC_CAP"] = noise(os.path.join(r.top, "room.raw"), -60, seed=5)
    for e in (k, h, r): e.start()
    bridge = None
    try:
        check(all(e.wait_up() for e in (k, h, r)), "three Echos up")
        for e in (k, h, r): wait_port(e.web)
        bk, bh, br = Browser(k.web), Browser(h.web), Browser(r.web)
        check(all(b.login_with_button(e.proc) for b, e in ((bk, k), (bh, h), (br, r))), "a browser approved on each")
        check(live(bk).get("callmic") is True and live(br).get("callmic") is False, "the kitchen has a call microphone, the bedroom none")

        # ---- the hall and the bedroom run theirs meanwhile
        sth, _ = start(bh); str_, _ = start(br)
        check(sth == 200 and str_ == 200, f"the hall's and the bedroom's tests start ({sth}, {str_})")

        # ---- refusals (the kitchen)
        ha = await k.home_assistant()
        await k.words("alexa-en-US", "computer-de-DE")
        for setting, word in (("mute", "the microphones are off"), ("do_not_disturb", "do not disturb is on"), ("live", "Live is off")):
            bk.set(**{setting: "on" if setting != "live" else "off"})
            st, j = start(bk)
            check(st == 409 and word in j.get("error", ""), f"refused: {word} ({st} {j})")
            bk.set(**{setting: "off" if setting != "live" else "on"})
        await until(lambda: k.logged("live: listening"), 3)
        bridge = await Bridge.link(k)
        m = bridge.mark()
        k.wake(1, "COMPUTER")
        w = await bridge.next(L.Wake, since=m, secs=3)
        st, j = start(bk, 1)
        check(w is not None and st == 409 and "Live session" in j.get("error", ""), f"refused while a Live session starts ({st} {j})")
        await end_session(bridge, w)
        check(await until(lambda: live(bk)["status"]["session"]["state"] == "ready" and k.state_line() == "idle", 5), "  the session over")
        await asyncio.sleep(1.0)

        # ---- a whole run
        voip0 = os.path.getsize(k.voip) if os.path.exists(k.voip) else 0
        st, j = start(bk)
        check(st == 200 and j == {"test": "started"}, f"the kitchen's test starts ({st} {j})")
        st2, j2 = start(bk, 0)
        check(st2 == 409 and "a test runs" in j2.get("error", ""), f"  a second one refused while it runs ({j2})")
        t = test(bk)
        check(t.get("state") == "running" and t.get("parts") == 2 and t.get("part") == "assistant", f"  running: two parts, the assistant's first ({t.get('state')}, {t.get('parts')}, {t.get('part')})")
        await until(lambda: test(bk).get("part") == "call", 12, 0.25)
        check(test(bk).get("part") == "call", "  then the call microphone's")
        t = await finished(bk)
        check(t.get("state") == "done" and t.get("why") == "", f"done ({t.get('state')} {t.get('why')})")
        a, c = path(t, "assistant"), path(t, "call")
        check(a and a["ran"] and a["voip"] is True and near(a["sent_db"], -20, 0.5), f"assistant's: the Voip stream played the sound at -20 dBFS ({a and (a['voip'], a['sent_db'])})")
        A = a["path_stage"]
        check(near(A["floor_db"], -60, 1.5) and near(A["removed_db"], 30, 2) and near(A["left_db"], 10.4, 2), f"  its room -60, 30 dB under what was sent, 10.4 over the room ({A})")
        check(a["delay_ok"] and near(a["delay_ms"], 150, 15), f"  its delay 150 ms ({a['delay_ms']}, r {a['delay_r']})")
        check(a["verdict"] == "usable" and not a["noisy"], f"  usable ({a['verdict']})")
        check(a["frames"] >= a["expected"] - 5 and a["gaps"] == 0 and a["spk"]["lost"] == 0, f"  every frame ({a['frames']} of {a['expected']}, gaps {a['gaps']}, lost {a['spk']})")
        check(a["bridge_stage"] and a["bridge_stage"]["left_db"] < A["left_db"] - 5, f"  Live's own chain leaves less of it ({a['bridge_stage']})")
        C = c["path_stage"] if c else {}
        check(c and c["ran"] and c["voip"] is True and near(C["floor_db"], -62, 1.5) and near(C["removed_db"], 40, 2.5), f"call microphone's: its room (-50 under call.c's 12 dB), 40 dB under ({C})")
        check(c and c["delay_ok"] and near(c["delay_ms"], 80, 15) and c["verdict"] == "good", f"  its delay 80 ms, good ({c and (c['delay_ms'], c['verdict'])})")
        check(t.get("recommend") == "call", f"the call microphone recommended ({t.get('recommend')})")
        check(c and 1000 <= c["first_ms"] < 1500 and c["capture_still_ms"] < 300, f"  its first frame after the stand-in's second ({c and c['first_ms']} ms), the assistant's capture going on ({c and c['capture_still_ms']} ms still at most)")
        check(a and 0 <= a["first_ms"] < 300 and a["capture_still_ms"] < 300, f"  the assistant's at once ({a and (a['first_ms'], a['capture_still_ms'])})")
        line = re.findall(r"live: audio test done at volume \d+;.*", k.log())
        check(line and "assistant: sent -20.0 dBFS" in line[-1] and "call: sent" in line[-1] and "recommends the call microphone" in line[-1]
              and re.search(r"call: first frame after 1\d\d\d ms, the assistant's microphone stood still \d+ ms at most meanwhile", line[-1]), f"one line in the log ({line[-1][:160] if line else None})")
        pcm = np.fromfile(k.voip, dtype="<i2")[voip0 // 2:].astype(float)
        fr = pcm[: len(pcm) // 320 * 320].reshape(-1, 320)
        lv = 10 * np.log10((fr ** 2).mean(axis=1) / 32768 ** 2 + 1e-12)
        on = lv[lv > -40]
        check(len(on) >= 2 * 60 and near(float(np.median(on)), -20, 1.5), f"the Voip stream got the sound at the assistant's volume: {len(on)} loud frames, median {np.median(on) if len(on) else None:.1f} dBFS")
        check(not voip_growing(k), "  and nothing after the test")
        # the claim let go: a Live session starts again
        m = bridge.mark(); k.wake(1, "COMPUTER")
        w = await bridge.next(L.Wake, since=m, secs=3)
        check(w is not None, "after the test a Live session starts (the claim was let go)")
        await end_session(bridge, w)
        await until(lambda: live(bk)["status"]["session"]["state"] == "ready" and k.state_line() == "idle", 5)
        await asyncio.sleep(1.0)

        # ---- ended early, each way: said, the Voip stream closed, the claim let go
        async def early(how, why, act):
            st, j = start(bk)
            if not check(st == 200, f"{how}: the test starts ({st} {j})"): return
            await until(lambda: test(bk).get("elapsed_ms", 0) > 1500, 5, 0.1)
            runs = len(ha.runs)
            act()
            t = await finished(bk, 5)
            check(t.get("state") == "stopped" and t.get("why") == why, f"{how}: stopped, \"{why}\" ({t.get('state')}, {t.get('why')})")
            check(not voip_growing(k), f"  {how}: the Voip stream closed")
            check(f"live: audio test stopped: {why}" in k.log(), f"  {how}: said in the log")
            return runs
        runs = await early("Home Assistant's wake word", "a wake word", lambda: k.wake(0, "ALEXA"))
        check(await until(lambda: len(ha.runs) > runs, 3), "  the wake word goes on: Home Assistant's run")
        ha.cli.send_voice_assistant_event(Ev.VOICE_ASSISTANT_RUN_END, None)
        check(await until(lambda: k.state_line() == "idle", 5), "  (its run ended by Home Assistant)"); await asyncio.sleep(1.5)
        runs = await early("the action button", "the action button", k.press)
        await asyncio.sleep(1.0)
        check(len(ha.runs) == runs, "  the press started no run")
        await asyncio.sleep(1.0)
        await early("a stop", "a stop", lambda: k.proc.send_signal(signal.SIGHUP))
        await asyncio.sleep(1.0)
        await early("the page's Stop", "stopped on the settings page", lambda: bk.call("POST", "/api/live/test", b"stop"))
        await asyncio.sleep(1.0)
        await early("a mute", "the microphones were muted", lambda: bk.set(mute="on"))
        bk.set(mute="off"); await asyncio.sleep(1.0)
        st, j = start(bk)
        check(st == 200, f"nothing held after all that: a test starts ({st} {j})")
        bk.call("POST", "/api/live/test", b"stop")
        await finished(bk, 5)
        await asyncio.sleep(1.0)
        await early("Live switched off", "Live was switched off", lambda: bk.set(live="off"))     # (at once, under core_lock)
        bk.set(live="on"); await asyncio.sleep(1.0)

        # ---- the hall: a call microphone that delivers nothing
        t = await finished(bh, 30)
        a, c = path(t, "assistant"), path(t, "call")
        check(t.get("state") == "done" and a and a["ran"] and near(a["delay_ms"], 120, 15), f"the hall: the assistant's measured ({t.get('state')}, {a and a['delay_ms']})")
        check(c and not c["ran"] and "delivered nothing" in c["note"] and c["voip"] is None, f"  the call microphone delivered nothing: said ({c})")
        check(c and c["first_ms"] == -1 and 700 <= c["capture_still_ms"] < 1300, f"  no first frame, the assistant's capture still for the stand-in's 0.8 s ({c and (c['first_ms'], c['capture_still_ms'])})")
        check(t.get("recommend") == "assistant", f"  the assistant's kept ({t.get('recommend')})")
        # ---- the bedroom: no call microphone, a loud echo
        t = await finished(br, 30)
        a = path(t, "assistant")
        check(t.get("state") == "done" and t.get("parts") == 1 and len(t.get("paths", [])) == 1, f"the bedroom: one part ({t.get('parts')})")
        check(a and a["verdict"] == "poor" and near(a["path_stage"]["left_db"], 25, 2) and near(a["delay_ms"], 200, 15), f"  a loud echo: poor, 25 dB over the room, 200 ms ({a and (a['verdict'], a['path_stage']['left_db'], a['delay_ms'])})")
        check(t.get("recommend") == "assistant", f"  the assistant's the only one ({t.get('recommend')})")
        check(all(e.proc.poll() is None for e in (k, h, r)), "every hassmic still runs")
    finally:
        if bridge: await bridge.close()
        for e in (k, h, r): e.close()
    if check.failed:
        for e in (k, h, r): print(f"     {e.name}'s log, last lines:\n" + e.tail(30))
    print("FAILED" if check.failed else "all good")
    sys.exit(1 if check.failed else 0)


if __name__ == "__main__":
    asyncio.run(main())
