#!/usr/bin/env python3
"""hassmic Live and calls on the PC: a session is a call to call.c (its claim, CALL_CODEC_PCM), so Drop In is busy
against it both ways (docs/live.md "Design": Live and the Echo's calls).

Two Echos of one arbitration network, each under its own Home Assistant (the keyed link): the kitchen with Live and a
bridge, the hall without.  A Drop In between them works; while the kitchen's session runs (live, and before ACCEPT)
the hall's Drop In to it is refused busy and the session goes on untouched, and the kitchen's own Drop In (Home
Assistant's action) is refused too; while a Drop In runs on the kitchen the Live word starts no session (the call is
left as it was) and the bridge's START is answered END busy; after the call the Live word starts sessions again."""
import asyncio, base64, os, re, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import livelink as L
from live_echo import Echo, Bridge, Speaker, check, until, write_raw, tone, RATE

BASE, ARB = 26700, 26790


def dropin(ha):
    return ha.states.get(ha.by["drop_in"].key) if "drop_in" in ha.by else None


async def call(ha, target):
    svc = next(s for s in ha.services if s.name == "drop_in")
    await ha.cli.execute_service(svc, {"target": target})


def results(ha): return [t for o, t in ha.events if o == "drop_in_result"]


async def main():
    net = f"{int.from_bytes(os.urandom(8), 'little') | 1:016x} " + base64.b64encode(os.urandom(32)).decode()
    k = Echo(BASE, "live=on\nlive_wake_word=computer-de-DE\nlive_start_by_bridge=on\ndrop_in=on\n", name="Kitchen Echo", net=net, arb=ARB)
    h = Echo(BASE + 10, "drop_in=on\n", name="Hall Echo", net=net, arb=ARB)
    for e in (k, h): e.env["HASSMIC_CAP"] = write_raw(os.path.join(e.top, "room.raw"), tone(4, amp=300))
    for e in (k, h): e.start()
    b = None
    try:
        check(k.wait_up() and h.wait_up(), "two Echos up")
        await until(lambda: k.key() and k.logged("live: listening"), 5)
        hk, hh = await k.home_assistant(), await h.home_assistant()
        await k.words("alexa", "computer-de-DE")
        await asyncio.sleep(max(0.0, 4.5 - (time.monotonic() - k.t0)))
        b = await Bridge.link(k)

        # ---- a Drop In between the two, as without Live
        ok = False
        for _ in range(10):                             # (until the two have heard each other's beacons)
            await call(hh, k.name)
            if await until(lambda: dropin(hh) == "connected" and dropin(hk) == "connected", 2): ok = True; break
            await until(lambda: dropin(hh) == "idle", 3); await asyncio.sleep(0.5)
        check(ok, f"the hall drops in on the kitchen: both connected ({dropin(hh)}, {dropin(hk)})")
        m = b.mark(); e0 = k.mark(); runs = len(hk.runs)
        k.wake(1, "COMPUTER"); await asyncio.sleep(1.0)
        check(not b.of(L.Wake, m) and "a call has the Echo, no session" in k.since(e0), "the Live word during a Drop In: no session (a call has the Echo)")
        check(len(hk.runs) == runs + 1, "  the word goes on as upstream's: Home Assistant's run")
        check(dropin(hk) == "connected" and dropin(hh) == "connected", f"  and the call goes on ({dropin(hk)}, {dropin(hh)})")
        m = b.mark(); await b.send(L.Start())
        end = await b.next(L.End, since=m, secs=2)
        check(end and end.session == 0 and end.reason == L.Reason.BUSY and "call" in end.detail, f"the bridge's START during it: END 0 busy ({end})")
        hk.cli.button_command(hk.by["end_drop_in"].key)
        check(await until(lambda: dropin(hk) == "idle" and dropin(hh) == "idle", 5), "the Drop In ends")
        await asyncio.sleep(0.3); k.press()                 # (Home Assistant's run of that word: the button ends it)
        await until(lambda: k.state_line() == "idle", 3); await asyncio.sleep(0.5)

        # ---- Drop In against a live session: busy, both ways
        m = b.mark(); k.wake(1, "COMPUTER"); w = await b.next(L.Wake, since=m, secs=3)
        check(w is not None, f"after the call the Live word starts a session again ({w})")
        await b.send(L.Accept(w.session)); sp = Speaker(b); sp.talking = False
        await until(lambda: k.logged(rf"session {w.session} live"), 2)
        n = len(results(hh)); m = b.mark()
        await call(hh, k.name)
        check(await until(lambda: len(results(hh)) > n, 6) and results(hh)[-1] == "busy",
              f"the hall drops in during the kitchen's session: busy ({results(hh)[n:]})")
        check(dropin(hk) == "idle" and not b.of(L.End, m) and k.state_line() == "listening", f"  the session goes on untouched (Drop In {dropin(hk)}, no END, the core {k.state_line()})")
        n = len(results(hk))
        await call(hk, h.name)
        check(await until(lambda: len(results(hk)) > n, 6) and results(hk)[-1] == "busy_here", f"the kitchen's own Drop In during its session: refused busy_here ({results(hk)[n:]})")
        check(not b.of(L.End, m) and dropin(hh) == "idle", f"  the session goes on, the hall never rang ({dropin(hh)})")
        await b.send(L.End(w.session, L.Reason.IDLE, "test")); await sp.stop()
        await until(lambda: k.logged(rf"session {w.session} ended"), 3); await asyncio.sleep(0.5)

        # ---- before ACCEPT too: the claim is the session's from WAKE on
        m = b.mark(); k.wake(1, "COMPUTER"); w = await b.next(L.Wake, since=m, secs=3)
        n = len(results(hh))
        await call(hh, k.name)
        check(await until(lambda: len(results(hh)) > n, 6) and results(hh)[-1] == "busy", f"the hall drops in while the session starts: busy ({results(hh)[n:]})")
        await b.send(L.Accept(w.session)); sp = Speaker(b); sp.talking = False
        check(await until(lambda: k.logged(rf"session {w.session} live"), 2), "  and the session goes live after it")
        await b.send(L.End(w.session, L.Reason.IDLE, "test")); await sp.stop()
        await until(lambda: k.logged(rf"session {w.session} ended"), 3); await asyncio.sleep(0.5)

        # ---- and a Drop In after the session: as before
        ok = False
        for _ in range(3):
            await call(hh, k.name)
            if await until(lambda: dropin(hh) == "connected" and dropin(hk) == "connected", 3): ok = True; break
            await until(lambda: dropin(hh) == "idle", 3)
        check(ok, f"after the session a Drop In connects again ({dropin(hh)}, {dropin(hk)})")
        hk.cli.button_command(hk.by["end_drop_in"].key)
        await until(lambda: dropin(hk) == "idle", 5)
    finally:
        if b: await b.close()
        k.close(); h.close()
    if check.failed:
        print("     the kitchen's log, last lines:\n" + k.tail(40) + "\n     the hall's:\n" + h.tail(25))
    print("FAILED" if check.failed else "all good")
    sys.exit(1 if check.failed else 0)


if __name__ == "__main__":
    asyncio.run(main())
