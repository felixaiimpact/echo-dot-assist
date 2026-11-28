#!/usr/bin/env python3
"""hassmic Live's link server on the PC (docs/live.md "Transport", "Handshake", "Errors"): build/hassmic-host as the
Echo, sockets and tests/livelink.py as every kind of peer.

Who gets in: a connection from outside the local network (198.51.100.9, put on lo by tests/run.py) closed without a
byte; another key refused with the empty frame; what is no handshake of ours (HTTP, a frame of the wrong length, 48
bytes of noise) refused alike; a client that says nothing, one that dribbles a byte at a time, one that does the
handshake and sends no HELLO: closed at the handshake's deadline; one in its handshake dropped for a newer one; the
established link replaced only by a newcomer whose HELLO authenticated (not by one in its handshake, not by another
key, not by message 1 replayed from the link's own handshake, which passes the handshake and can send nothing after
it); two bridges racing: one link, the other closed, sessions on the winner.  On the link: PING when nothing went out
for the keepalive, PONG to ours, closed when nothing came for the dead time; a session on a link replaced while it
started handed to Home Assistant; HELLO checks (versions that do not meet, the wrong role, a second HELLO), a
malformed message, a frame too short or too long, a frame that does not authenticate: closed; a type of a later
version and bytes after the known fields: no harm.  The bridge's START with live_start_by_bridge on: a session of
origin 3 with no slot and no phrase, refused while one runs, muted or in do not disturb; one that does not start is
not handed to Home Assistant.  The Echo's own cap (as HELLO's max_session_s): END cap.  A bridge that stops reading:
the microphone's frames dropped and counted (STATS mic_dropped, numbers left out), nothing waits, all well again when
it reads."""
import asyncio, os, re, socket, struct, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import livelink as L
from live_echo import Echo, Bridge, Speaker, check, until, write_raw, RATE
import numpy as np

BASE = 26400
FAR_ADDR = "198.51.100.9"                       # TEST-NET-2 on lo (tests/run.py LO_ADDRS): not a local network's


def connect_raw(port, src=None, timeout=3.0):
    s = socket.socket(); s.settimeout(timeout)
    if src: s.bind((src, 0))
    s.connect(("127.0.0.1", port))
    return s


def read_all(s, secs):
    """what the Echo sends until it closes (b"" and True), or until secs (data, False)"""
    s.settimeout(0.1); got = b""; end = time.monotonic() + secs
    while time.monotonic() < end:
        try: d = s.recv(4096)
        except socket.timeout: continue
        except ConnectionError: return got, True
        if not d: return got, True
        got += d
    return got, False


async def closed_within(s, secs):
    return await asyncio.get_running_loop().run_in_executor(None, read_all, s, secs)


async def main():
    e = Echo(BASE, "live=on\nlive_wake_word=computer-de-DE\nlive_start_by_bridge=on\nlive_start_wait=1500\n",
             env={"HASSMIC_LIVE_TIMES": "1500:1000:3000:1000:0:0:5000", "HASSMIC_LIVE_QUEUE": "40:4608"})
    e.env["HASSMIC_CAP"] = write_raw(os.path.join(e.top, "room.raw"), np.random.default_rng(3).normal(0, 20, 8 * RATE))
    e.start()
    cap = None
    try:
        check(e.wait_up(), "the Echo is up")
        await until(lambda: e.key() is not None and e.logged("live: listening on TCP"), 5)
        key = e.key()
        ha = await e.home_assistant()
        await e.words("alexa", "computer-de-DE")
        await asyncio.sleep(max(0.0, 4.5 - (time.monotonic() - e.t0)))

        # ---- who gets in
        try:
            s = connect_raw(e.live, FAR_ADDR)
            got, gone = await closed_within(s, 2); s.close()
            check(gone and got == b"", f"from {FAR_ADDR} (not a local network): closed at once, without a byte ({got!r})")
            check(e.logged(rf"live: a connection from {FAR_ADDR}, not a local address: closed"), "  and said in the log")
        except OSError as x:
            print(f"skip: {FAR_ADDR} is not on lo here ({x}); tests/run.py puts it there")
        try:
            await L.connect("127.0.0.1", e.live, bytes(31) + b"\x01", L.Hello(name="other key"))
            check(False, "another key: refused")
        except L.Refused as x:
            check(True, f"another key: refused with the empty frame ({x})")
        for what, data in (("an HTTP request", b"GET / HTTP/1.0\r\n\r\n"), ("a frame of 47", b"\x00\x2f" + bytes(47)),
                            ("48 bytes of noise", b"\x00\x30" + os.urandom(48))):
            s = connect_raw(e.live); s.sendall(data)
            got, gone = await closed_within(s, 2); s.close()
            check(gone and got == b"\x00\x00", f"{what}: refused with the empty frame and closed ({got!r})")
        t0 = time.monotonic(); s = connect_raw(e.live)
        got, gone = await closed_within(s, 4); s.close(); dt = time.monotonic() - t0
        check(gone and got == b"" and 1.3 < dt < 2.5, f"a client that says nothing: closed at the handshake's deadline ({dt:.2f} s)")
        s = connect_raw(e.live); t0 = time.monotonic(); gone = False
        for i in range(10):                               # a byte every 0.4 s
            try: s.send(b"\x00" if i < 1 else b"\x30" if i == 1 else b"\x01")
            except OSError: break
            got, gone = await closed_within(s, 0.4)
            if gone: break
        dt = time.monotonic() - t0; s.close()
        check(gone and dt < 2.5, f"one that dribbles a byte at a time: closed at the deadline ({dt:.2f} s)")
        ch = L.Channel(key, True); s = connect_raw(e.live); s.sendall(ch.first())
        got, gone = await closed_within(s, 4); s.close()
        check(gone and len(got) >= 2 + L.HS_LEN + 2 + 17, f"the handshake and no HELLO: the Echo's answer and HELLO, then closed at the deadline ({len(got)} bytes)")
        # the places in the handshake (O1 of the review): two an address; a newcomer takes the oldest's place whose
        # message 1 has not authenticated, never one whose has
        a = connect_raw(e.live); await asyncio.sleep(0.1); bb = connect_raw(e.live); await asyncio.sleep(0.1)
        got, gone = await closed_within(a, 0.3)
        check(not gone, "two in their handshake from one address: both kept")
        cc = connect_raw(e.live)
        got, gone = await closed_within(a, 1)
        check(gone, "  a third from it: the oldest one's place taken")
        for x in (a, bb, cc): x.close()
        await asyncio.sleep(0.2)
        k = connect_raw(e.live); k.sendall(L.Channel(key, True).first())
        await asyncio.sleep(0.2)
        x1 = connect_raw(e.live); await asyncio.sleep(0.05); x2 = connect_raw(e.live); await asyncio.sleep(0.05); x3 = connect_raw(e.live)
        got1, gone1 = await closed_within(x1, 0.5); gotk, gonek = await closed_within(k, 0.3)
        check(gone1 and not gonek and len(gotk) > L.HS_LEN, f"  one whose message 1 authenticated stays: newcomers from its address take each other's places ({len(gotk)} bytes to it)")
        for x in (k, x1, x2, x3): x.close()
        await asyncio.sleep(0.2)
        keyed = []
        for src in ("127.0.0.1", "127.0.0.1", "127.0.0.2", "127.0.0.2"):
            x = connect_raw(e.live, src); x.sendall(L.Channel(key, True).first()); keyed.append(x)
        await asyncio.sleep(0.3)
        n = connect_raw(e.live, "127.0.0.3")
        got, gone = await closed_within(n, 0.5)
        check(gone and got == b"", f"  all four places held by ones that authenticated: a newcomer closed at once ({got!r})")
        got, gone = await closed_within(keyed[0], 0.1)
        check(not gone, "  and none of the four lost its place")
        for x in keyed + [n]: x.close()
        await asyncio.sleep(1.7)                                  # (the four's handshake deadline)

        # ---- the established link, and who replaces it
        b = await Bridge.link(e, name="first")
        first1 = ch1 = None
        ch1 = L.Channel(key, True); first1 = ch1.first()
        y = connect_raw(e.live); y.sendall(first1)                       # in its handshake, no HELLO
        await asyncio.sleep(0.5)
        check(not b.closed, "a newcomer in its handshake does not replace the link")
        got, gone = await closed_within(y, 3); y.close()
        y = connect_raw(e.live); y.sendall(first1)                       # message 1 again, from the same handshake
        got, gone = await closed_within(y, 3); y.close()
        check(not b.closed and gone and got == b"\x00\x00", f"message 1 replayed: refused with the empty frame (its ephemeral key came before), the link stays ({got!r})")
        try: await L.connect("127.0.0.1", e.live, bytes(32 - 1) + b"\x05", L.Hello(name="third"))
        except L.Refused: pass
        check(not b.closed, "another key does not replace it either")
        # a link replaced while its session starts: Home Assistant gets the request
        m = b.mark(); runs = len(ha.runs)
        e.wake(1, "COMPUTER"); w = await b.next(L.Wake, since=m)
        b2 = await Bridge.link(e, name="second")
        check(await until(lambda: b.closed, 2), "a newcomer whose HELLO came: the old link closed (no END on it)")
        check(not b.of(L.End, m), "  without an END")
        check(await until(lambda: len(ha.runs) > runs, 3), "  its session, starting, handed to Home Assistant")
        e.press(); await until(lambda: e.state_line() == "idle", 3)
        await b.close(); b = b2
        # two bridges racing: one link, the other closed
        x1, x2 = await asyncio.gather(Bridge.link(e, name="racer 1"), Bridge.link(e, name="racer 2"), return_exceptions=True)
        await asyncio.sleep(0.5)
        ups = [x for x in (x1, x2) if isinstance(x, Bridge) and not x.closed]
        check(len(ups) == 1 and b.closed, f"two bridges racing: one link ({len(ups)} open), the one before closed")
        for x in (x1, x2):
            if isinstance(x, Bridge) and x not in ups: await x.close()
        b = ups[0] if ups else await Bridge.link(e)
        m = b.mark(); e.wake(1, "COMPUTER"); w = await b.next(L.Wake, since=m)
        check(w and w.session == 1, f"  sessions on the winner, from 1 ({w})")
        await b.send(L.End(w.session, L.Reason.ERROR, "test")); await asyncio.sleep(0.3)
        e.press(); await until(lambda: e.state_line() == "idle", 3)

        # ---- keepalive and the dead time
        m = b.mark(); await asyncio.sleep(1.6)
        check(b.of(L.Ping, m), "nothing sent for the keepalive (1 s here): the Echo's PING")
        m = b.mark(); await b.send(L.Ping(4242))
        p = await b.next(L.Pong, lambda x: x.token == 4242, since=m, secs=2)
        check(p is not None, "our PING: its PONG with the token")
        b.reading = False; b.link.auto_pong = False             # a bridge gone silent (no PONG, nothing sent)
        t0 = time.monotonic()
        check(await until(lambda: e.logged("closed: nothing from the bridge for too long"), 6), f"nothing from the bridge for the dead time (3 s): closed ({time.monotonic() - t0:.1f} s)")
        await b.close()

        # ---- what the link closes on, and what it ignores
        async def closes(what, act, secs=2):
            bx = await Bridge.link(e, name=what)
            n = e.count(r"live: the bridge's connection from .* closed")
            await act(bx)
            ok = await until(lambda: e.count(r"live: the bridge's connection from .* closed") > n, secs)
            check(ok, f"{what}: the link closed")
            await bx.close()
        await closes("a second HELLO", lambda bx: bx.send(L.Hello(name="again")))
        await closes("a malformed message (END cut short)", lambda bx: bx.link.send_raw(bytes([L.T.END, 1, 0])))
        await closes("a frame that does not authenticate", lambda bx: bx.link.writer.write(b"\x00\x20" + os.urandom(32)) or asyncio.sleep(0))
        await closes("a frame too short (16)", lambda bx: bx.link.writer.write(b"\x00\x10" + bytes(16)) or asyncio.sleep(0))
        await closes("a frame too long (4097)", lambda bx: bx.link.writer.write(b"\x10\x01") or asyncio.sleep(0))
        for what, hello in (("versions that do not meet", L.Hello(version=2, min_version=2, name="v2")),
                            ("the wrong role", L.Hello(role=L.Role.ECHO, name="echo"))):
            try:
                bx = await Bridge.link(e, hello=hello)
                ok = await until(lambda: bx.closed, 2)
                # (livelink sends our HELLO; the Echo closes on it)
            except (L.ProtocolError, ConnectionError, asyncio.IncompleteReadError):
                ok = True
            except Exception:
                ok = False
            check(ok and e.logged("no version both sides speak" if "versions" in what else "the peer's HELLO is not a bridge's"), f"a HELLO with {what}: closed")
        b = await Bridge.link(e, rcvbuf=4096)                  # (small: a bridge that stops reading backs it up at once)
        await b.link.send_raw(bytes([0x30, 1, 2, 3]))            # a later version's type
        await b.link.send_raw(L.encode(L.Ping(77)) + b"later fields")
        p = await b.next(L.Pong, lambda x: x.token == 77, secs=2)
        check(p is not None and not b.closed, "a type of a later version skipped, bytes after the fields ignored: the link stays")

        # ---- START (live_start_by_bridge on)
        check(b.link.peer.caps & L.CAP_START, "HELLO says LIVE_CAP_START")
        m = b.mark(); runs = len(ha.runs)
        await b.send(L.Start())
        w = await b.next(L.Wake, since=m)
        check(w and w.origin == L.Origin.BRIDGE and w.slot == L.U8_NONE and w.phrase == "", f"START: a session of origin 3, no slot, no phrase ({w})")
        m2 = b.mark(); await b.send(L.Start())
        end = await b.next(L.End, lambda x: x.session == 0, since=m2)
        check(end and end.reason == L.Reason.BUSY, f"  another START while it runs: END 0 busy ({end})")
        m3 = b.mark()
        for _ in range(30): await b.send(L.Start())              # a bridge that does not wait for the answers
        await until(lambda: len([x for x in b.of(L.End, m3) if x.session == 0]) >= 30, 2)
        busy = [x for x in b.of(L.End, m3) if x.session == 0]
        check(len(busy) == 30 and sum("before its answer" in x.detail for x in busy) >= 24,
              f"  30 STARTs at once: each answered, all past {5} a second without a look at the core ({len(busy)} answers)")
        end = await b.next(L.End, lambda x: x.session == w.session, since=m, secs=3)
        check(end and end.reason == L.Reason.TIMEOUT, f"  not accepted: END timeout ({end})")
        await asyncio.sleep(0.8)
        check(len(ha.runs) == runs and e.state_line() == "idle", "  and nothing for Home Assistant: it had no request")
        ha.cli.switch_command(ha.by["mute"].key, True); await asyncio.sleep(0.4)
        m = b.mark(); await b.send(L.Start())
        end = await b.next(L.End, since=m)
        check(end and end.session == 0 and end.reason == L.Reason.MUTED, f"START while muted: END 0 muted ({end})")
        ha.cli.switch_command(ha.by["mute"].key, False); await asyncio.sleep(0.4)
        ha.cli.switch_command(ha.by["do_not_disturb"].key, True); await asyncio.sleep(0.4)
        m = b.mark(); await b.send(L.Start())
        end = await b.next(L.End, since=m)
        check(end and end.session == 0 and end.reason == L.Reason.BUSY and "disturb" in end.detail, f"START in do not disturb: END 0 busy ({end})")
        ha.cli.switch_command(ha.by["do_not_disturb"].key, False); await asyncio.sleep(0.4)
        m = b.mark(); await b.send(L.Start()); w = await b.next(L.Wake, since=m); m_live = b.mark() - 0
        await b.send(L.Accept(w.session)); sp = Speaker(b)
        check(await until(lambda: e.logged(rf"session {w.session} live"), 2), "START accepted: live")

        # ---- a bridge that stops reading: frames dropped and counted, nothing waits
        b.reading = False
        await asyncio.sleep(4.0)
        drop0 = e.log()
        b.reading = True
        st = await b.next(L.Stats, lambda x: x.mic_dropped > 0, secs=6)
        check(st is not None, f"the bridge stopped reading: the microphone's frames dropped and counted ({st})")
        m = b.mark(); await asyncio.sleep(1.0)
        late = b.of(L.Mic, m)
        check(len(late) >= 30, f"  reading again: the frames flow ({len(late)} in 1 s)")
        seqs = sorted(x.seq for x in b.of(L.Mic, m_live))
        gaps = [(seqs[i - 1], seqs[i]) for i in range(1, len(seqs)) if seqs[i] != seqs[i - 1] + 1]
        lost = sum(bb - a - 1 for a, bb in gaps)
        st = b.of(L.Stats, m)[-1] if b.of(L.Stats, m) else st     # (the first STATS after it may be older than the last drops)
        check(gaps and len(set(seqs)) == len(seqs) and lost == st.mic_dropped, f"  numbers left out where frames were dropped, as many as counted ({gaps}: {lost}, STATS {st.mic_dropped}), none twice")
        # ---- a bridge that takes nothing for longer (its host gone without a FIN, but this one still sends): the
        # link let go once nothing moved for the take time (5 s here; 2 s by default), not held until the dead time
        b.reading = False; t0 = time.monotonic()
        ok = await until(lambda: e.logged(r"live: the bridge's connection from .* closed: the bridge took nothing for 5000 ms"), 12)
        dt = time.monotonic() - t0
        check(ok and 5 < dt < 9, f"the bridge took nothing (reading stopped, SPK still sent): the link aborted ({dt:.1f} s)")
        check(await until(lambda: e.logged(rf"live: session {w.session} ended \(link, the link"), 2), "  its session ended as with a lost link")
        b.reading = True
        await sp.stop()
        await b.close()

        # ---- the Echo's own cap
        cap = Echo(BASE + 10, "live=on\nlive_wake_word=any\n", env={"HASSMIC_LIVE_TIMES": "5000:5000:15000:1000:3"})
        cap.start(); check(cap.wait_up(), "a second Echo, its cap 3 s")
        await until(lambda: cap.key() is not None and cap.logged("live: listening"), 5)
        await asyncio.sleep(1.5)
        bc = await Bridge.link(cap)
        check(bc.link.peer.max_session_s == 3, f"  HELLO's max_session_s ({bc.link.peer.max_session_s})")
        m = bc.mark(); cap.wake(0, "ALEXA"); w = await bc.next(L.Wake, since=m)
        await bc.send(L.Accept(w.session)); spc = Speaker(bc); t0 = time.monotonic()
        end = await bc.next(L.End, since=m, secs=5)
        check(end and end.reason == L.Reason.CAP and 2.7 < time.monotonic() - t0 + 0.05 < 3.6, f"  a session ends with END cap at that age ({end})")
        await spc.stop(); await bc.close()

        # ---- a host of the network without the key, at the Echo's defaults (O1, O2 of the review)
        lines0 = cap.count(r"live: a connection from 127\.")
        for _ in range(60):
            x = connect_raw(cap.live, "127.0.0.5"); x.sendall(b"GET / HTTP/1.0\r\n\r\n"); x.close()
        await asyncio.sleep(0.5)
        lines = cap.count(r"live: a connection from 127\.") - lines0
        check(lines <= 1, f"60 connections refused in a row: one line in the log, not one each ({lines})")
        # connections opened and left open as fast as they go, from three addresses, while the bridge connects
        # again and again: it gets in every time (newest-wins dropped it for each newcomer in its handshake)
        import threading
        stop = threading.Event(); opened = [0]
        def flood(src):
            held = []
            while not stop.is_set():
                try: held.append(connect_raw(cap.live, src, 0.5)); opened[0] += 1
                except OSError: time.sleep(0.005)
                if len(held) > 8: held.pop(0).close()
            for h in held: h.close()
        th = [threading.Thread(target=flood, args=(f"127.0.0.{n}",), daemon=True) for n in (6, 7, 8)]
        for t in th: t.start()
        await asyncio.sleep(0.5)
        linked = 0
        for _ in range(5):
            try:
                bx = await Bridge.link(cap, timeout=5); linked += not bx.closed; await bx.close()
            except (L.ProtocolError, ConnectionError, OSError, asyncio.TimeoutError, asyncio.IncompleteReadError):
                pass
        stop.set()
        for t in th: t.join(3)
        check(linked == 5, f"the bridge links 5 times of 5 while three hosts open {opened[0]} connections that say nothing")
        lines = cap.count(r"live: a connection from 127\.") - lines0
        check(lines <= 2, f"  their closes counted, not said one each ({lines} lines for all of them)")
    finally:
        e.close()
        if cap: cap.close()
    if check.failed:
        print("     the Echo's log, last lines:\n" + e.tail(60))
    print("FAILED" if check.failed else "all good")
    sys.exit(1 if check.failed else 0)


if __name__ == "__main__":
    asyncio.run(main())
