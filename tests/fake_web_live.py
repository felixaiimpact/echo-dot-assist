#!/usr/bin/env python3
"""hassmic Live on the settings page (docs/live.md "The settings page's API"; src/hassmic/live_web.c): what a browser gets about Live
and how, against build/hassmic-host with Live on, a browser approved with the action button (tests/webclient.py) and
the bridge's end of the link (tests/livelink.py through tests/live_echo.py).

  - nothing about Live without a signature: unsigned, a wrong MAC, a counter used again, a browser not approved, and
    every route of it: 401 and no word of Live; a path that only starts like it is not Live's;
  - GET /api/live: live.c's status (on, key, port, listening, the link, the session, the last end, the counts), the slot
    the Live word listens in by Home Assistant's two wake words (none chosen -3, not picked -1, slot 1 or 2, any -2),
    the last session's length, the assistant's volume, the call microphone, the audio test's state;
  - the key: sealed for the browser that asked (web.c seal2 under the request's counter and a nonce of the Echo's
    own): it opens to the base64 of state/live.key, a second browser's answer is another ciphertext of the same key,
    the plain key is in no answer and never in the log;
  - a new key: the bridge linked now is let go at once, the old key refused from then on, the new one taken; the
    answer is the new key sealed; "say show or new" for anything else;
  - the settings through /api/set reach live.c (the status and the bridge's HELLO say so); the export carries
    live_wake_word, live_microphone, live_max_minutes, live_start_wait, and neither live, live_start_by_bridge nor the
    key;
  - Live off: the status says so, the key stays shown, the audio test is refused."""
import asyncio, base64, json, os, re, sys, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import livelink as L
from live_echo import Echo, Bridge, check, until
from webclient import Browser, req, wait_port

BASE = 26800


def live(b):
    st, _, data = b.call("GET", "/api/live")
    return json.loads(data) if st == 200 else {"_status": st}


def key_of(b, what=b"show"):
    """the key as the page gets it: (plain text or None, the answer, its status)"""
    seen = {}
    def body(c): seen["ctr"] = c; return what
    st, _, data = b.call("POST", "/api/live/key", body)
    if st != 200: return None, data, st
    j = json.loads(data)
    plain = b.seal2(seen["ctr"], bytes.fromhex(j["key"]), b"hassmic seal back 3", bytes.fromhex(j["nonce"]))
    return plain.decode(errors="replace"), j, st


async def main():
    e = Echo(BASE, "live=on\nmic_level=-26\n", env={"HASSMIC_LOGIN_MS": "20000:500"})
    e.start()
    b = br = None
    try:
        check(e.wait_up(), "the Echo is up"); wait_port(e.web)
        await until(lambda: e.key() is not None and e.logged("live: listening"), 5)
        b = Browser(e.web)
        check(b.login_with_button(e.proc), "a browser approved with the action button")

        # ---- nothing about Live without a signature
        for method, path, body in (("GET", "/api/live", b""), ("POST", "/api/live/key", b"show"), ("POST", "/api/live/key", b"new"), ("POST", "/api/live/test", b"start")):
            st, h, data = req(e.web, method, path, body)
            check(st == 401 and json.loads(data) == {"error": "not logged in"}, f"unsigned {method} {path}: 401, nothing about Live ({st} {data[:60]})")
        hd = b.headers("GET", "/api/live", b""); hd["X-HM-Mac"] = "00" * 16
        st, _, data = req(e.web, "GET", "/api/live", b"", hd)
        check(st == 401 and b"on" not in data, f"a wrong MAC: 401 ({st})")
        hd = b.headers("POST", "/api/live/key", b"show")
        st1, _, _ = req(e.web, "POST", "/api/live/key", b"show", hd); st2, _, data = req(e.web, "POST", "/api/live/key", b"show", hd)
        check(st1 == 200 and st2 == 401, f"a counter used again: refused ({st1}, {st2})")
        stranger = Browser(e.web)
        st, _, data = stranger.call("GET", "/api/live")
        check(st == 401, f"a browser not approved, signing properly: 401 ({st})")
        st, _, data = stranger.call("POST", "/api/live/key", b"show")
        check(st == 401 and b"key" not in data.replace(b"not logged in", b""), f"  nor the key ({st} {data[:60]})")
        st, h, data = req(e.web, "GET", "/api/livex", b"", b.headers("GET", "/api/livex", b""))
        check(st == 404 and "X-HM-Mac" not in h, f"/api/livex is not Live's: web.c's own unsigned 404 ({st})")
        st, _, data = b.call("GET", "/api/live/nothing")
        check(st == 404, f"an unknown route of Live's: 404, signed ({st})")
        st, _, data = b.call("POST", "/api/live/key", b"give")
        check(st == 400 and b"show or new" in data, f"the key route takes show or new only ({st} {data})")

        # ---- the status
        s = live(b)
        st_ = s.get("status", {})
        check(st_.get("on") is True and st_.get("key") is True and st_.get("port") == e.live and st_.get("listening") is True, f"status: on, a key, the port, listening ({st_})")
        check(st_.get("link", {}).get("up") is False and st_.get("session", {}).get("state") == "ready", "  no bridge linked, no session")
        check(s.get("slot") == -3 and st_.get("word") == "none", f"  no word chosen: slot -3 ({s.get('slot')}, {st_.get('word')})")
        check(s.get("last_ms") == -1 and st_.get("last_end", {}).get("reason") == "", f"  no session yet: last_ms -1 ({s.get('last_ms')})")
        check(isinstance(s.get("volume"), int) and s.get("callmic") is False and s.get("test", {}).get("state") == "idle", f"  the volume, no call microphone here, no test ({s.get('volume')}, {s.get('callmic')}, {s.get('test', {}).get('state')})")

        # ---- the Live word's slot as Home Assistant picks wake words
        r = b.set(live_wake_word="computer-de-DE")
        check(r.get("applied") == 1, f"live_wake_word through /api/set ({r})")
        s = live(b)
        check(s["status"]["word"] == "computer-de-DE" and s["slot"] == -1, f"chosen but not picked in Home Assistant: slot -1 ({s['slot']})")
        ha = await e.home_assistant()
        await e.words("alexa-en-US", "computer-de-DE")
        await until(lambda: live(b)["slot"] == 1, 3)
        check(live(b)["slot"] == 1, "picked as Home Assistant's Wake word 2: slot 1")
        await e.words("computer-de-DE")
        await until(lambda: live(b)["slot"] == 0, 3)
        check(live(b)["slot"] == 0, "picked as Home Assistant's only wake word: slot 0")
        await e.words("alexa-en-US")
        await until(lambda: live(b)["slot"] == -1, 3)
        check(live(b)["slot"] == -1, "no longer picked: slot -1 again")
        b.set(live_wake_word="any")
        check(live(b)["slot"] == -2, "every wake word: slot -2")
        b.set(live_wake_word="computer-de-DE")

        # ---- the key, sealed for this browser
        m0 = e.mark()
        plain, j, st = key_of(b)
        want = base64.b64encode(e.key()).decode()
        check(st == 200 and plain == want and len(plain) == 44, f"the key opens with this browser's K to state/live.key ({st}, {plain == want})")
        raw = json.dumps(j).encode()
        check(want.encode() not in raw and e.key().hex().encode() not in raw and j.get("new") is False, "  the plain key is not in the answer")
        b2 = Browser(e.web)
        check(b2.login_with_button(e.proc), "a second browser approved")
        plain2, j2, _ = key_of(b2)
        check(plain2 == want and j2["key"] != j["key"] and j2["nonce"] != j["nonce"], "  its answer: another ciphertext, the same key")
        wrong = b2.seal2(1, bytes.fromhex(j["key"]), b"hassmic seal back 3", bytes.fromhex(j["nonce"]))
        check(wrong != want.encode(), "  the first browser's answer does not open with the second's K")
        plain3, j3, _ = key_of(b)
        check(plain3 == want and j3["key"] != j["key"], "  asked again: a nonce of its own, the same key")
        log = e.since(m0)
        check(want not in e.log() and e.key().hex() not in e.log() and "the key shown on the settings page" in log, "the key is never in the log (that it was shown is)")

        # ---- a new key lets the linked bridge go; the old key refused, the new one taken
        old = e.key()
        br = await Bridge.link(e, name="kitchen bridge")
        await until(lambda: live(b)["status"]["link"]["up"], 3)
        s = live(b)["status"]
        check(s["link"]["up"] and s["link"]["name"] == "kitchen bridge" and s["link"]["software"] == "fake_live" and s["link"]["model"] == "stand-in", f"the bridge linked: its name, software, model ({s['link']})")
        new, jn, st = key_of(b, b"new")
        check(st == 200 and jn.get("new") is True and new and new != want and new == base64.b64encode(e.key()).decode(), f"a new key: answered sealed, the one in state/live.key now ({st})")
        check(await until(lambda: br.closed, 3), "  the bridge linked with the old key is let go at once")
        check(await until(lambda: not live(b)["status"]["link"]["up"], 3), "  the status says not linked")
        try:
            x = await Bridge.link(e, key=old, timeout=3); await x.close(); refused = False
        except Exception: refused = True
        check(refused, "  the old key is refused from then on")
        await br.close()
        br = await Bridge.link(e, name="kitchen bridge")
        check(await until(lambda: live(b)["status"]["link"]["up"], 3), "  the new key links")

        # ---- the settings reach live.c
        r = b.set(live_microphone="call", live_max_minutes=45, live_start_wait=1500, live_start_by_bridge="on")
        check(r.get("applied") == 4, f"four of Live's settings through /api/set ({r})")
        s = live(b)["status"]
        check(s["microphone"] == "call" and s["max_minutes"] == 45 and s["start_wait_ms"] == 1500, f"  live.c has them ({s['microphone']}, {s['max_minutes']}, {s['start_wait_ms']})")
        await br.close()
        br = await Bridge.link(e, name="kitchen bridge")
        hello = br.link.peer
        check(hello and hello.caps & L.CAP_START and hello.accept_ms == 1500 and hello.max_session_s == 45 * 60, f"  the bridge's next link says so: START allowed, 1500 ms, 45 min ({hello})")
        b.set(live_start_by_bridge="off", live_microphone="assistant")

        # ---- the export: Live's settings, not the switch, not the bridge's START, not the key
        st, _, data = b.call("GET", "/api/export")
        text = data.decode()
        lines = {l.split("=", 1)[0] for l in text.splitlines() if "=" in l and not l.startswith("#")}
        check({"live_wake_word", "live_microphone", "live_max_minutes", "live_start_wait"} <= lines, f"the export carries Live's settings ({sorted(x for x in lines if x.startswith('live'))})")
        check("live" not in lines and "live_start_by_bridge" not in lines, "  not live (it opens a port) nor live_start_by_bridge (it opens the microphone)")
        check(base64.b64encode(e.key()).decode() not in text and e.key().hex() not in text, "  nor the key")
        b.set(live="off")
        check(not live(b)["status"]["on"], "Live switched off through /api/set: the status says so")

        # ---- Live off: said, the key still shown to the owner, the test refused
        check(await until(lambda: br.closed, 3), "Live off: the bridge let go")
        plain4, _, st = key_of(b)
        check(st == 200 and plain4 == base64.b64encode(e.key()).decode(), "  the key is still shown (it stays the Echo's)")
        st, _, data = b.call("POST", "/api/live/test", b"start")
        check(st == 409 and b"Live is off" in data, f"  the audio test refused: Live is off ({st} {data})")
        st, _, data = b.call("POST", "/api/live/test", b"go")
        check(st == 400, f"  the test route takes start or stop only ({st})")
        st, _, data = b.call("POST", "/api/live/test", b"stop")
        check(st == 200 and json.loads(data) == {"test": "none"}, f"  stop with none running: none ({data})")
        check(e.proc.poll() is None, "hassmic still runs")
    finally:
        if br: await br.close()
        e.close()
    if check.failed: print("     the Echo's log, last lines:\n" + e.tail(50))
    print("FAILED" if check.failed else "all good")
    sys.exit(1 if check.failed else 0)


if __name__ == "__main__":
    asyncio.run(main())
