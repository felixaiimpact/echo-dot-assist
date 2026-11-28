#!/usr/bin/env python3
"""hassmic Live under stress on the PC: hundreds of sessions, each started and ended a way picked at random, with random
gaps and races (docs/live.md "Design": the session's automaton, its locks and threads).

Each cycle's way: the bridge's END while live, the action button, "stop", no ACCEPT in time (Home Assistant's run),
the bridge's END while starting (Home Assistant's run), the other assistant's word while live (END wake_other, then
its run), muted, the link lost while live and while starting (a new link), START from the bridge, a stall, the Live
word twice while starting, and races: ACCEPT with END at once, the button with the bridge's END at once, ACCEPT right
at the end of live_start_wait; Home Assistant's own run (an announcement that starts a conversation: END wake_other);
connections from three other hosts that say nothing, a replayed message 1 and floods of STATE and START while live
(the link thread's places in the handshake against the session); another bridge's link replacing this one while
live.  After each: the Echo idle again within the watchdog's time (the core idle, no session
open, Home Assistant's run, if one came, ended by the button), else the test stops there with the log.  On the wire,
every session the Echo opened was closed before its next WAKE: by the Echo's END, the bridge's, or the link's end
(docs/live.md: the Echo never relies on a WAKE ending the one before).  At the end: the daemon alive, idle, every
session ended once, nothing a sanitizer reported.

    tests/fake_live_stress.py [--cycles N] [--seed S] [--build plain|tsan|asan]
The sanitizers' builds: make build/hassmic-host-tsan, build/hassmic-host-asan (live/live.mk)."""
import argparse, asyncio, os, random, re, signal, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import livelink as L
from live_echo import Echo, Bridge, Speaker, check, until, write_raw, tone, RATE, ROOT
import numpy as np

BASE = 26600
WAYS = {"bridge_end": 3, "button": 2, "stop": 2, "timeout": 2, "end_starting": 2, "other_word": 2, "mute": 1,
        "drop_live": 1, "drop_starting": 1, "start": 1, "stall": 1, "double_wake": 1, "race_accept_end": 2,
        "race_button_end": 1, "race_accept_late": 1, "ha_run": 1, "flood": 1, "replace": 1}


class Run:
    def __init__(self, e, ha, rng, scale):
        self.e, self.ha, self.rng, self.scale = e, ha, rng, scale
        self.b = None; self.links = []          # (bridge, the session ids the bridge ended)
        self.ways = {k: 0 for k in WAYS}; self.odd = []

    async def link(self):
        if self.b: await self.b.close()
        self.b = await Bridge.link(self.e, timeout=5 * self.scale)
        self.links.append((self.b, set()))

    async def end(self, sid, reason=L.Reason.IDLE, detail="stress"):
        self.links[-1][1].add(sid)
        await self.b.send(L.End(sid, reason, detail))

    def sessions(self):
        log = self.e.log()
        return len(re.findall(r"live: session \d+, (?:the wake word|asked for by the bridge)", log)), len(re.findall(r"live: session \d+ ended", log))

    async def wake(self, slot=1, kw="COMPUTER"):
        m = self.b.mark(); self.e.wake(slot, kw)
        return await self.b.next(L.Wake, since=m, secs=3 * self.scale)

    async def live(self, w, talk=None):
        await self.b.send(L.Accept(w.session)); sp = Speaker(self.b)
        sp.talking = self.rng.random() < 0.5 if talk is None else talk
        await until(lambda: re.search(rf"session {w.session} live", self.e.log()) is not None, 2 * self.scale)
        return sp

    async def gap(self, hi=0.3): await asyncio.sleep(self.rng.random() * hi)

    async def expect_end(self, m, reason, what):
        end = await self.b.next(L.End, since=m, secs=3 * self.scale)
        if not end or end.reason != reason: self.odd.append(f"{what}: {end}")

    async def settle(self, runs0):
        """the Echo idle again: no session open, Home Assistant's run (if one came) ended by the button, the core idle
        for 0.3 s (a fallback's run starts right after its session's end)"""
        t_end = time.monotonic() + 15 * self.scale; idle_since = None
        while time.monotonic() < t_end:
            st, en = self.sessions(); state = self.e.state_line()
            if st == en and state != "idle" and len(self.ha.runs) > runs0:
                self.e.press(); runs0 = len(self.ha.runs); idle_since = None; await asyncio.sleep(0.2); continue
            if st == en and state == "idle":
                idle_since = idle_since or time.monotonic()
                if time.monotonic() - idle_since >= 0.3: return True
            else: idle_since = None
            await asyncio.sleep(0.05)
        return False

    async def cycle(self, way):
        e, b, rng = self.e, self.b, self.rng
        self.ways[way] += 1
        if way == "bridge_end":
            w = await self.wake(); sp = await self.live(w); await self.gap(1.0)
            await self.end(w.session, rng.choice([L.Reason.IDLE, L.Reason.BYE, L.Reason.PROVIDER])); await sp.stop()
        elif way == "button":
            w = await self.wake(); sp = await self.live(w); await self.gap(0.8); m = self.b.mark()
            e.press(); await self.expect_end(m, L.Reason.BUTTON, way); await sp.stop()
        elif way == "stop":
            w = await self.wake(); sp = await self.live(w); await self.gap(0.8); m = self.b.mark()
            e.proc.send_signal(signal.SIGHUP); await self.expect_end(m, L.Reason.STOP_WORD, way); await sp.stop()
        elif way == "timeout":
            m = self.b.mark(); w = await self.wake(); await self.expect_end(m, L.Reason.TIMEOUT, way)
        elif way == "end_starting":
            w = await self.wake(); await self.gap(0.3); await self.end(w.session, L.Reason.FALLBACK, "no model")
        elif way == "other_word":
            w = await self.wake(); sp = await self.live(w, talk=False); await self.gap(0.6); m = self.b.mark()
            # (the model quiet: over its voice and nobody's, the word would be its own, dropped)
            e.wake(0, "ALEXA"); await self.expect_end(m, L.Reason.WAKE_OTHER, way); await sp.stop()
        elif way == "mute":
            w = await self.wake(); sp = await self.live(w); await self.gap(0.5); m = self.b.mark()
            self.ha.cli.switch_command(self.ha.by["mute"].key, True); await self.expect_end(m, L.Reason.MUTED, way)
            await sp.stop(); await asyncio.sleep(0.2); self.ha.cli.switch_command(self.ha.by["mute"].key, False)
            await asyncio.sleep(0.5)
        elif way in ("drop_live", "drop_starting"):
            w = await self.wake(); sp = await self.live(w) if way == "drop_live" else None; await self.gap(0.4)
            if sp: await sp.stop()
            await self.b.close()
            await until(lambda: self.sessions()[0] == self.sessions()[1], 3 * self.scale)
            await self.link()
        elif way == "start":
            m = self.b.mark(); await self.b.send(L.Start()); w = await self.b.next(L.Wake, since=m, secs=3 * self.scale)
            if w and w.origin == L.Origin.BRIDGE:
                sp = await self.live(w); await self.gap(0.6); await self.end(w.session); await sp.stop()
            else: self.odd.append(f"start: {w}")
        elif way == "stall":
            w = await self.wake(); sp = await self.live(w); await self.gap(0.4); m = self.b.mark()
            await sp.stop(); await self.expect_end(m, L.Reason.LINK, way)
        elif way == "double_wake":
            w = await self.wake(); await asyncio.sleep(0.05); e.wake(1, "COMPUTER"); await self.gap(0.2)
            sp = await self.live(w); await self.gap(0.4); await self.end(w.session); await sp.stop()
        elif way == "race_accept_end":
            w = await self.wake(); await self.gap(0.2)
            await asyncio.gather(self.b.send(L.Accept(w.session)), self.end(w.session, L.Reason.FALLBACK, "changed its mind"))
        elif way == "race_button_end":
            w = await self.wake(); sp = await self.live(w); await self.gap(0.5)
            e.press(); await self.end(w.session); await sp.stop()
        elif way == "ha_run":
            w = await self.wake(); sp = await self.live(w); await self.gap(0.5); m = self.b.mark()
            await self.ha.cli.send_voice_assistant_announcement_await_response(self.url, 15 * self.scale, "hi", start_conversation=True)
            await self.expect_end(m, L.Reason.WAKE_OTHER, way); await sp.stop()
        elif way == "flood":
            import threading
            from fake_live_link import connect_raw
            w = await self.wake(); sp = await self.live(w); stop = threading.Event(); first = L.Channel(e.key(), True).first()
            def flood(src):
                held = []
                while not stop.is_set():
                    try:
                        x = connect_raw(e.live, src, 0.5)
                        if src.endswith(".8"): x.sendall(first)            # (a replay after its first time)
                        held.append(x)
                    except OSError: time.sleep(0.005)
                    if len(held) > 6: held.pop(0).close()
                for x in held: x.close()
            th = [threading.Thread(target=flood, args=(f"127.0.0.{n}",), daemon=True) for n in (6, 7, 8)]
            for t in th: t.start()
            for k in range(200): await self.b.send(L.StateMsg((L.State.SPEAKING, L.State.LISTENING)[k % 2]))
            for _ in range(10): await self.b.send(L.Start())
            await self.gap(0.8); stop.set()
            for t in th: await asyncio.get_running_loop().run_in_executor(None, t.join, 3)
            await self.end(w.session); await sp.stop()
        elif way == "replace":
            w = await self.wake(); sp = await self.live(w); await self.gap(0.4)
            old = self.b; await self.link()                                  # (a second bridge: the first one let go)
            await until(lambda: old.closed, 3 * self.scale)
            if not old.closed: self.odd.append("replace: the old link stays")
            await sp.stop()
        elif way == "race_accept_late":
            m = self.b.mark(); w = await self.wake()
            await asyncio.sleep(max(0.0, 0.5 - 0.03 + rng.random() * 0.06 - 0.05))     # (the WAKE took ~50 ms to come)
            await self.b.send(L.Accept(w.session)); sp = Speaker(self.b); sp.talking = False
            await asyncio.sleep(0.4)
            if re.search(rf"session {w.session} live", e.log()): await self.end(w.session)
            await sp.stop()

    def wire_ok(self):
        """every session the Echo opened on a link closed before its next WAKE there: an END either way, or the link's end"""
        bad = []
        for b, ended in self.links:
            opened = []
            for _, x in b.msgs:
                if isinstance(x, L.End) and x.session: ended.add(x.session)
                if isinstance(x, L.Wake):
                    bad += [f"WAKE {x.session} with {s} open" for s in opened if s not in ended]
                    opened.append(x.session)
        return bad


def stacks(e):
    """every thread's stack of a daemon that did not come back (gdb, where there is one), into the test's output"""
    import shutil, subprocess
    if not shutil.which("gdb") or e.proc.poll() is not None: return
    try:
        out = subprocess.run(["gdb", "-p", str(e.proc.pid), "-batch", "-ex", "thread apply all bt 12"], capture_output=True, text=True, timeout=60).stdout
        print("     the daemon's threads:\n" + "\n".join("       " + l for l in out.splitlines() if l.startswith(("Thread", "#"))))
    except (OSError, subprocess.SubprocessError) as x:
        print(f"     no stacks ({x})")


async def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--cycles", type=int, default=150)
    ap.add_argument("--seed", type=int, default=int(time.time()) % 100000)
    ap.add_argument("--build", choices=("plain", "tsan", "asan"), default="plain")
    a = ap.parse_args()
    binary = {"plain": "hassmic-host", "tsan": "hassmic-host-tsan", "asan": "hassmic-host-asan"}[a.build]
    if not os.path.exists(os.path.join(ROOT, "build", binary)):
        print(f"skip: build/{binary} not built (make build/{binary})"); return
    scale = 1 if a.build == "plain" else 3
    rng = random.Random(a.seed)
    print(f"seed {a.seed}, {a.cycles} cycles, build/{binary}")
    env = {"TSAN_OPTIONS": "halt_on_error=0 second_deadlock_stack=1", "ASAN_OPTIONS": "detect_leaks=1:abort_on_error=0",
           "UBSAN_OPTIONS": "print_stacktrace=1",
           "HASSMIC_LIVE_TIMES": "5000:5000:15000:1000"}     # (the loss after 1 s, as before LOSS_MS: "stall" stays quick)
    e = Echo(BASE, "live=on\nlive_wake_word=computer-de-DE\nlive_start_wait=500\nlive_start_by_bridge=on\n", env=env, binary=binary)
    e.env["HASSMIC_CAP"] = write_raw(os.path.join(e.top, "room.raw"), tone(8, amp=300) + np.random.default_rng(1).normal(0, 30, 8 * RATE))
    from http.server import ThreadingHTTPServer
    import esphome_common, threading
    httpd = ThreadingHTTPServer(("127.0.0.1", BASE + 9), esphome_common.Handler)
    threading.Thread(target=httpd.serve_forever, daemon=True).start()
    e.start()
    r = None
    try:
        check(e.wait_up(30), "the Echo is up")
        await until(lambda: e.key() is not None and e.logged(r"live: listening on TCP"), 10 * scale)
        ha = await e.home_assistant(); await e.words("alexa", "computer-de-DE")
        await asyncio.sleep(max(0.0, 4.5 - (time.monotonic() - e.t0)))
        r = Run(e, ha, rng, scale); r.url = f"http://127.0.0.1:{BASE + 9}/a.wav"; await r.link()
        ways, weights = list(WAYS), list(WAYS.values())
        t0 = time.monotonic(); stuck = None
        for i in range(a.cycles):
            way = rng.choices(ways, weights)[0]; runs0 = len(ha.runs)
            try:
                await asyncio.wait_for(r.cycle(way), 20 * scale)
            except asyncio.TimeoutError:
                r.odd.append(f"cycle {i} ({way}): its steps took too long")
            if not await r.settle(runs0):
                stuck = f"cycle {i} ({way}): not idle again within {15 * scale} s (state {e.state_line()}, sessions {r.sessions()})"
                stacks(e)
                import live_echo
                print(f"     speakers still sending: {[(id(x), x.seq, x.stop_, x.where) for x in live_echo.Speaker.all if not x.task.done()]}")
                break
            if e.proc.poll() is not None: stuck = f"cycle {i} ({way}): the daemon exited ({e.proc.returncode})"; break
            await r.gap(0.3)
        dt = time.monotonic() - t0
        check(stuck is None, f"{a.cycles} cycles, each idle again within the watchdog's time ({dt:.0f} s){'' if stuck is None else ': ' + stuck}")
        print("     ways: " + ", ".join(f"{k} {v}" for k, v in r.ways.items()))
        check(len(r.odd) <= max(2, a.cycles // 50), f"the expected END almost every time ({len(r.odd)} not: {r.odd[:6]})")
        bad = r.wire_ok()
        check(not bad, f"every session closed on the wire before the next WAKE ({len(bad)} not: {bad[:4]})")
        st, en = r.sessions()
        check(st == en and st >= a.cycles * 0.8, f"every session ended once ({st} began, {en} ended)")
        check(e.state_line() == "idle" and e.proc.poll() is None, "the daemon alive and idle")
        fb = len(re.findall(r"Home Assistant gets the request", e.log()))
        check(fb + r.ways["other_word"] + r.ways["ha_run"] == len(ha.runs), f"a run of Home Assistant's for each fallback, each other assistant's word and each of its own ({fb} fallbacks, {r.ways['other_word']} words, {r.ways['ha_run']} own, {len(ha.runs)} runs)")
        await r.b.close()
    finally:
        e.close(); httpd.shutdown()
    log = e.log()
    # each report whole: TSan's, ASan's and LSan's up to their SUMMARY line, UBSan's one line
    reports = re.findall(r"(?:WARNING: ThreadSanitizer|ERROR: AddressSanitizer|ERROR: LeakSanitizer).*?SUMMARY: [^\n]*", log, re.S)
    reports += re.findall(r"[^\n]*runtime error: [^\n]*", log)
    # Live's: a report whose racing or faulting access is in Live's code (its frame #0); the others are upstream's
    ours = [x for x in reports if re.search(r"#0 \S+ src/hassmic/live(_audio|_proto)?\.c|src/hassmic/live(_audio|_proto)?\.c:\d+:\d+: runtime error", x)]
    check(not ours, f"no sanitizer report in Live's code ({len(ours)} of {len(reports)} reports)")
    for x in sorted({re.findall(r"SUMMARY: [^\n]*|runtime error: [^\n]*", x)[-1] for x in reports})[:12]: print("     report: " + x)
    for x in ours[:3]: print("     ours:\n" + x[:4000])
    if check.failed: print("     the Echo's log, last lines:\n" + e.tail(60))
    print("FAILED" if check.failed else "all good")
    sys.exit(1 if check.failed else 0)


if __name__ == "__main__":
    asyncio.run(main())
