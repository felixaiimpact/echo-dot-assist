#!/usr/bin/env python3
"""hassmic Live's captions on the PC: CAPTION to the Echo Show's screen (screen.c's words, as Home Assistant's
transcript and reply are shown: issue #104), on build/hassmic-host-screen with tests/fake_screen.py's stand-in UI.

"Speech on screen" on: the Echo's HELLO says LIVE_CAP_CAPTION; during a live session the person's words go to the UI
as "wh", the model's as "wr", each at most every 200 ms however fast the bridge sends them (the latest text then), a
final one at once, the last text always shown; text that is not one line (a newline, control characters) reaches the
UI as one; none before ACCEPT or after the session; the session's start clears the last words, its end says idle.
"Speech on screen" off: no LIVE_CAP_CAPTION on a new link, and nothing reaches the UI."""
import asyncio, os, re, sys, tempfile, time
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import livelink as L
from live_echo import Echo, Bridge, Speaker, check, until, write_raw, tone, RATE, ROOT

BASE = 26750


def ui_lines(path):
    """the UI's text lines, the band's and the artwork's bytes cut out (as tests/fake_screen_words.py reads them)"""
    try: b = open(path, "rb").read()
    except OSError: return []
    out, i = [], 0
    while i < len(b):
        j = b.find(b"\n", i)
        if j < 0: break
        l = b[i:j].decode("utf-8", "replace"); i = j + 1
        out.append(l)
        m = re.fullmatch(r"band (\d+)", l)
        if m: i += 4 * int(m.group(1))
        m = re.fullmatch(r"art (\d+)", l)
        if m: i += int(m.group(1))
    return out


async def session(e, b):
    m = b.mark(); e.wake(1, "COMPUTER")
    w = await b.next(L.Wake, since=m, secs=3)
    return w


async def main():
    ui_dir = tempfile.mkdtemp(); ui_log = os.path.join(ui_dir, "ui.log"); fifo = os.path.join(ui_dir, "ui.fifo"); os.mkfifo(fifo)
    runner = os.path.join(ui_dir, "ui.sh")
    open(runner, "w").write(f"#!/bin/sh\nexec {sys.executable} {ROOT}/tests/fake_screen.py --ui {ui_dir}\n"); os.chmod(runner, 0o755)
    e = Echo(BASE, "live=on\nlive_wake_word=computer-de-DE\nscreen_text=on\nscreen_text_seconds=0\n", binary="hassmic-host-screen",
             env={"HASSMIC_SCREEN": runner, "FAKE_UI_LOG": ui_log, "FAKE_UI_FIFO": fifo, "HASSMIC_SCREEN_READY_MS": "5000"})
    e.env["HASSMIC_CAP"] = write_raw(os.path.join(e.top, "room.raw"), tone(4, amp=300))
    e.start()
    b = None
    def ui(n=0): return [l for l in ui_lines(ui_log)[n:] if l[:3] in ("wh ", "wr ", "ws ")]
    try:
        check(e.wait_up(), "the Echo (with a screen) is up")
        await until(lambda: e.key() and e.logged("live: listening"), 5)
        ha = await e.home_assistant(); await e.words("alexa", "computer-de-DE")
        check(await until(lambda: any(l.startswith("wo 1") for l in ui_lines(ui_log)), 8), "the UI is told: speech on screen")
        await asyncio.sleep(max(0.0, 4.5 - (time.monotonic() - e.t0)))
        b = await Bridge.link(e)
        check(b.link.peer.caps & L.CAP_CAPTION, f"HELLO says LIVE_CAP_CAPTION (caps {b.link.peer.caps})")

        w = await session(e, b)
        n = len(ui_lines(ui_log))
        await b.send(L.Caption(L.Speaker.USER, 0, "too early")); await asyncio.sleep(0.4)
        check(not any("too early" in l for l in ui(n)), "a caption before ACCEPT: not shown")
        await b.send(L.Accept(w.session)); sp = Speaker(b); sp.talking = False
        await until(lambda: e.logged(rf"session {w.session} live"), 2)
        # the person's words as a bridge's recognizer grows them, a partial every 20 ms for 1 s, then the final
        words = "turn the kitchen light on and tell me what the weather will be like tomorrow morning please".split()
        n = len(ui_lines(ui_log)); t0 = time.monotonic()
        for i in range(50):
            await b.send(L.Caption(L.Speaker.USER, 0, " ".join(words[:1 + i * len(words) // 50])))
            await asyncio.sleep(max(0.0, t0 + (i + 1) * 0.02 - time.monotonic()))
        await b.send(L.Caption(L.Speaker.USER, L.CAPTION_FINAL, " ".join(words) + "."))
        await asyncio.sleep(0.5)
        wh = [l for l in ui(n) if l.startswith("wh ")]
        check(2 <= len(wh) <= 8, f"50 partials in 1 s: shown {len(wh)} times (at most every 200 ms)")
        check(wh and wh[-1] == "wh " + " ".join(words) + ".", f"  the final at once, shown last ({wh[-1:] if wh else None})")
        # the model's: a partial, another within 200 ms (held, then shown: the latest), a final
        n = len(ui_lines(ui_log))
        await b.send(L.Caption(L.Speaker.ASSISTANT, 0, "Sure,"))
        await asyncio.sleep(0.05)
        await b.send(L.Caption(L.Speaker.ASSISTANT, 0, "Sure, the light"))
        await asyncio.sleep(0.5)
        wr = [l for l in ui(n) if l.startswith("wr ")]
        check(wr == ["wr Sure,", "wr Sure, the light"], f"the model's words: the second, within 200 ms of the first, shown after it ({wr})")
        n = len(ui_lines(ui_log))
        dirty = "Sure,\nthe light is on.\x07\x1b[2J It will rain."
        await b.send(L.Caption(L.Speaker.ASSISTANT, L.CAPTION_FINAL, L.clean_text(dirty, L.CAPTION_MAX)))
        await asyncio.sleep(0.4)
        wr = [l for l in ui(n) if l.startswith("wr ")]
        raw = ui_lines(ui_log)[n:]
        check(len(wr) == 1 and "the light is on." in wr[0] and "It will rain." in wr[0] and not any(l.startswith("the light") for l in raw),
              f"a text with a newline and controls, cleaned by the bridge (docs/live.md): one line on the screen ({wr})")
        m = e.mark()
        await b.send(L.End(w.session, L.Reason.IDLE, "test")); await sp.stop()
        await until(lambda: e.logged(rf"session {w.session} ended"), 3)
        n = len(ui_lines(ui_log))
        await b.send(L.Caption(L.Speaker.USER, 0, "too late")); await asyncio.sleep(0.5)
        check(not any("too late" in l for l in ui(n)), "a caption after the session: not shown")
        check(await until(lambda: any(l.startswith("ws ") and l != "ws -1" for l in ui_lines(ui_log)), 3), "the session's end: the words' idle (ws)")
        # the next session's start takes the last words away
        n = len(ui_lines(ui_log))
        w = await session(e, b)
        check(await until(lambda: any(l.startswith("ws -1") or l.startswith("wh ") and l == "wh " for l in ui_lines(ui_log)[n:]) or len(ui_lines(ui_log)) > n, 2),
              f"a new session clears them ({ui_lines(ui_log)[n:][:4]})")
        # one not cleaned: malformed, the link closed (docs/live.md "Texts"), nothing of it on the screen
        await b.send(L.Accept(w.session)); sp = Speaker(b); sp.talking = False
        await until(lambda: e.logged(rf"session {w.session} live"), 2)
        raw = L.encode(L.Caption(L.Speaker.USER, L.CAPTION_FINAL, "two lines here")).replace(b"two lines here", b"two\nlines\x1bhere")
        n = len(ui_lines(ui_log)); m = e.mark()
        await b.link.send_raw(raw); await sp.stop()
        check(await until(lambda: re.search(r"session \d+ ended \(link", e.since(m)) is not None, 3), "a text with a newline as it is: malformed, the link closed, the session ended")
        check(not any("lines" in l for l in ui_lines(ui_log)[n:]), "  and nothing of it on the screen")
        await b.close(); b = await Bridge.link(e)

        # off: no CAP_CAPTION on a new link, nothing shown
        await b.close(); b = None
        await ha.cli.disconnect(); e.close()                # (a page-only setting: the Echo started again with it off)
        cfg = os.path.join(e.state, "config")
        text = open(cfg).read(); open(cfg, "w").write(text.replace("screen_text=on", "screen_text=off"))
        e.start(); check(e.wait_up(), "started again with speech on screen off")
        await until(lambda: e.count(r"live: listening on TCP") >= 2, 5)
        ha = await e.home_assistant(); await e.words("alexa", "computer-de-DE")
        await asyncio.sleep(4.5)
        b = await Bridge.link(e)
        check(not b.link.peer.caps & L.CAP_CAPTION, f"speech on screen off: no LIVE_CAP_CAPTION ({b.link.peer.caps})")
        w = await session(e, b)
        await b.send(L.Accept(w.session)); sp = Speaker(b); sp.talking = False
        await until(lambda: e.logged(rf"session {w.session} live"), 2)
        n = len(ui_lines(ui_log))
        await b.send(L.Caption(L.Speaker.USER, L.CAPTION_FINAL, "not for the screen")); await asyncio.sleep(0.5)
        check(not any("not for the screen" in l for l in ui_lines(ui_log)), "  and a caption is not shown")
        await b.send(L.End(w.session, L.Reason.IDLE, "test")); await sp.stop()
    finally:
        if b: await b.close()
        e.close()
    if check.failed: print("     the Echo's log, last lines:\n" + e.tail(40) + "\n     the UI's:\n" + "\n".join(ui_lines(ui_log)[-30:]))
    print("FAILED" if check.failed else "all good")
    sys.exit(1 if check.failed else 0)


if __name__ == "__main__":
    asyncio.run(main())
