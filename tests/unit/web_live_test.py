#!/usr/bin/env python3
"""web/live.js's words (hmlive, pure: docs/live-page.md), through node: a wake word's id as the owner knows it, where the
Live word listens by live_word_slot's values (0, 1, -1, -2, -3), the bridge's line by the status (off, no key, not
listening, not linked, linked), the last session by its END reason and who ended it (every reason docs/live.md lists
has words of its own), the counts, the Live card's warnings (none while off; no key, not listening, no bridge, the word
in no slot, none chosen), the audio test's progress, its sentence per path, its table (a row per measure, a cell per
path, the verdict's class on the verdict and the "over the room" rows, a path that did not run), its recommendation
against the microphone picked now (the call's offered, the assistant's kept, no call microphone, one that delivered
nothing, Kiosk Satellite named where it is installed, both poor), a stopped and a failed test.  What is checked is the
text: the page puts it in as text nodes (app.js h())."""
import json, os, subprocess, sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
JS = r"""
const m = require(process.argv[1]).hmlive;
const st = (o) => Object.assign({ on: true, key: true, port: 28934, listening: true, word: 'computer-de-DE', link: { up: false },
  session: { state: 'ready' }, last_end: { reason: '' }, counts: { sessions: 0 } }, o);
const stage = (o) => Object.assign({ floor_db: -60, echo_db: -49.6, first_db: -49.5, left_db: 10.4, removed_db: 30, at_least: false }, o);
const path = (o) => Object.assign({ path: 'assistant', ran: true, note: '', voip: true, sent_db: -20, delay_ok: true, delay_ms: 150,
  frames: 280, expected: 280, gaps: 0, verdict: 'usable', noisy: false, spk: { fed: 300, played: 299, lost: 0, late: 0 },
  path_stage: stage({}), bridge_stage: stage({ left_db: -14.7 }) }, o);
const test = (o) => Object.assign({ state: 'done', why: '', parts: 2, part: '', volume: 40, elapsed_ms: 12000, total_ms: 13500, ago_s: 3,
  thresholds: { good: 6, usable: 15 }, recommend: 'call',
  paths: [path({}), path({ path: 'call', verdict: 'good', delay_ms: 80, path_stage: stage({ left_db: 4.2, removed_db: 40, floor_db: -62 }) })] }, o);
const out = {};
out.names = ['computer-de-DE', 'alexa', 'none', 'any', 'okay_nabu', 'plugin:mww/hey_jarvis', ''].map(m.wordName);
out.slots = [[0, 'alexa-en-US'], [1, 'computer-de-DE'], [-1, 'computer-de-DE'], [-2, 'any'], [-3, 'none']].map(([s, w]) => m.slotText(s, w));
out.links = [st({ on: false }), st({ key: false }), st({ listening: false }), st({}),
  st({ link: { up: true, name: 'Pi 5', software: 'hassmic-live-bridge 0.1', model: 'gpt-live-1.1', address: '192.168.1.20', since_s: 130 } })].map(m.linkText);
out.reasons = Object.keys(m.END).map((r) => m.lastText(st({ last_end: { reason: r, by: 'bridge', detail: '', ago_s: 200 } }), 81000));
out.lastNone = m.lastText(st({}), -1);
out.lastRun = m.lastText(st({ session: { state: 'live', age_ms: 65000, ducking: true } }), -1);
out.lastDetail = m.lastText(st({ last_end: { reason: 'provider', by: 'bridge', detail: 'insufficient_quota', ago_s: 30 } }), 4000);
out.counts = [m.countsText(st({ counts: { sessions: 1 } })), m.countsText(st({ counts: { sessions: 3, fallbacks: 1, refused: 2, not_local: 1, mic_dropped: 5 } }))];
out.warn = {
  off: m.warnings(st({ on: false, key: false }), -1), fine: m.warnings(st({ link: { up: true } }), 1), nokey: m.warnings(st({ key: false }), 0),
  deaf: m.warnings(st({ listening: false }), 0), unlinked: m.warnings(st({}), 0), slot: m.warnings(st({ link: { up: true } }), -1),
  none: m.warnings(st({ link: { up: true }, word: 'none' }), -3) };
out.progress = [m.progress(test({ state: 'running', part: 'call', elapsed_ms: 9000, total_ms: 13500 })), m.progress(test({ state: 'running', part: 'assistant', elapsed_ms: 20000 })), m.progress(test({}))];
out.heads = test({}).paths.map(m.headline).concat([m.headline(path({ path: 'call', ran: false, note: 'the call microphone delivered nothing: a session falls back to the assistant\'s' })),
  m.headline(path({ verdict: 'good', path_stage: stage({ left_db: -0.3, removed_db: 40, at_least: true }) }))]);
out.rows = m.rows(test({}));
out.rowsNone = m.rows(test({ paths: [path({}), path({ path: 'call', ran: false, voip: null, note: 'x' })] }));
out.rec = {
  callOffered: m.recommend(test({}), 'assistant', false), callKiosk: m.recommend(test({}), 'assistant', true), callHas: m.recommend(test({}), 'call', false),
  keep: m.recommend(test({ recommend: 'assistant', paths: [path({ verdict: 'good' }), path({ path: 'call', verdict: 'good' })] }), 'assistant', true),
  nocall: m.recommend(test({ recommend: 'assistant', parts: 1, paths: [path({})] }), 'assistant', false),
  dead: m.recommend(test({ recommend: 'assistant', paths: [path({}), path({ path: 'call', ran: false, verdict: 'none' })] }), 'call', true),
  poor: m.recommend(test({ recommend: 'assistant', paths: [path({ verdict: 'poor' }), path({ path: 'call', verdict: 'poor' })] }), 'assistant', false),
  none: m.recommend(test({ recommend: null }), 'assistant', false) };
out.stopped = [m.stoppedText(test({ state: 'stopped', why: 'a wake word', paths: [] })), m.stoppedText(test({ state: 'stopped', why: 'the action button' })),
  m.stoppedText(test({ state: 'failed', why: 'no thread for it' })), m.stoppedText(test({}))];
out.limits = m.limitsText(test({}));
out.dur = [m.dur(0), m.dur(59400), m.dur(60000), m.dur(81000), m.dur(3600000), m.dur(3900000)];
out.ago = [m.ago(2), m.ago(40), m.ago(200), m.ago(7300), m.ago(200000)];
console.log(JSON.stringify(out));
"""
bad = n = 0


def check(cond, what):
    global bad, n
    n += 1
    if not cond:
        bad += 1
        print("FAIL", what)


r = subprocess.run(["node", "-e", JS, os.path.join(ROOT, "web/live.js")], capture_output=True, text=True)
if r.returncode:
    print(r.stderr)
    sys.exit(1)
o = json.loads(r.stdout)

check(o["names"] == ["Computer (de-DE)", "Alexa", "None", "Every wake word", "Okay nabu", "Hey jarvis (plugin)", "None"], f"wake word names: {o['names']}")

s = o["slots"]
check(s[0]["ok"] and "slot 1" in s[0]["text"] and '"Wake word"' in s[0]["text"] and "Alexa (en-US)" in s[0]["text"], f"slot 0: listening in slot 1, Home Assistant's Wake word: {s[0]}")
check(s[1]["ok"] and "slot 2" in s[1]["text"] and '"Wake word 2"' in s[1]["text"], f"slot 1: listening in slot 2: {s[1]}")
check(not s[2]["ok"] and "does not listen" in s[2]["text"] and "Wake word 2" in s[2]["text"] and "did not load" in s[2]["text"], f"-1: not picked or not loaded, what to do: {s[2]}")
check(s[3]["ok"] and "Every wake word starts Live" in s[3]["text"], f"-2: every wake word: {s[3]}")
check(not s[4]["ok"] and "No wake word starts Live" in s[4]["text"], f"-3: none chosen: {s[4]}")

L = o["links"]
check([x["kind"] for x in L] == ["off", "bad", "bad", "warn", "ok"], f"the bridge's line by status: {[x['kind'] for x in L]}")
check("28934" in L[3]["text"] and "key" in L[3]["text"], f"not linked: the port and the key named: {L[3]}")
check(L[4]["title"] == "Linked: Pi 5" and "hassmic-live-bridge 0.1" in L[4]["text"] and "gpt-live-1.1" in L[4]["text"] and "192.168.1.20" in L[4]["text"] and "2 min 10 s" in L[4]["text"],
      f"linked: name, software, model, address, since: {L[4]}")

R = o["reasons"]
check(len(R) == 15 and len(set(R)) == 15, f"every END reason (0 to 14) words of its own: {len(R)}, {len(set(R))}")
check(all(x.startswith("3 min ago, 1 min 21 s long: ") and "(the bridge ended it)" in x for x in R), f"when, how long, who: {R[1]}")
check("you said goodbye" in R[2] and "Home Assistant took the request" in R[8], f"bye and fallback in plain words: {R[2]} / {R[8]}")
check(o["lastNone"] == "None since hassmic started.", f"no session yet: {o['lastNone']}")
check(o["lastRun"].startswith("Running now: talking, for 1 min 5 s") and "talking over" in o["lastRun"], f"a session running: {o['lastRun']}")
check('"insufficient_quota"' in o["lastDetail"] and "4 s long" in o["lastDetail"], f"the bridge's detail quoted: {o['lastDetail']}")
check(o["counts"][0] == "1 session since hassmic started." and all(w in o["counts"][1] for w in ("3 sessions", "1 handed to Home Assistant", "2 connections refused (a wrong key)", "1 from outside", "5 microphone frames dropped")),
      f"counts: {o['counts']}")

W = o["warn"]
check(W["off"] == [] and W["fine"] == [], f"no warnings while off, nor when all is well: {W['off']} {W['fine']}")
check(len(W["nokey"]) == 1 and "no key" in W["nokey"][0], f"on without a key: {W['nokey']}")
check(len(W["deaf"]) == 1 and "28934" in W["deaf"][0], f"on, not listening: {W['deaf']}")
check(len(W["unlinked"]) == 1 and "No bridge is linked" in W["unlinked"][0], f"on, no bridge: {W['unlinked']}")
check(len(W["slot"]) == 1 and "neither slot" in W["slot"][0] and "Computer (de-DE)" in W["slot"][0], f"the word in no slot: {W['slot']}")
check(len(W["none"]) == 1 and "No wake word starts Live" in W["none"][0], f"no word chosen: {W['none']}")

P = o["progress"]
check(P[0]["pct"] == 67 and "the call microphone" in P[0]["text"] and "9 s of about 14 s" in P[0]["text"], f"progress: {P[0]}")
check(P[1]["pct"] == 99 and P[2] is None, f"progress capped while it runs on; none once done: {P[1]} {P[2]}")

H = o["heads"]
check(H[0].startswith("The Echo's own sound is removed by 30 dB on the assistant's microphone: what is left stands 10.4 dB over the room's noise. That is usable"), f"the assistant's sentence: {H[0]}")
check("removed by 40 dB on the call microphone" in H[1] and "4.2 dB" in H[1] and "That is good" in H[1], f"the call's sentence: {H[1]}")
check(H[2] == "Call microphone: the call microphone delivered nothing: a session falls back to the assistant's.", f"a path that did not run: {H[2]}")
check("by at least 40 dB" in H[3] and "stands 0.0 dB" in H[3], f"an echo lost in the room: at least, never under 0: {H[3]}")

T = o["rows"]
check(T["heads"] == ["Assistant's microphone", "Call microphone"], f"the table's columns: {T['heads']}")
rows = {label: cells for label, cells in T["rows"]}
OVER, AFTER, ROOM = "Over the room's noise", "After Live's own suppressor", "The room's noise"
check(rows["Verdict"] == [{"text": "Usable", "cls": "usable"}, {"text": "Good", "cls": "good"}], f"verdicts with their class: {rows['Verdict']}")
check([c["text"] for c in rows[OVER]] == ["10.4 dB", "4.2 dB"] and rows[OVER][0]["cls"] == "usable", f"over the room: {rows[OVER]}")
check([c["text"] for c in rows["Its delay"]] == ["150 ms", "80 ms"] and [c["text"] for c in rows["Removed"]] == ["30 dB", "40 dB"], f"delay and removed: {rows['Its delay']} {rows['Removed']}")
check(rows[AFTER][0]["text"] == "14.7 dB under the room's noise" and rows[AFTER][1]["text"] == "14.7 dB under the room's noise", f"Live's own chain, signed: {rows[AFTER]}")
check(rows[ROOM][1]["text"] == "−62.0 dBFS" and rows["Sent"][0]["text"] == "−20.0 dBFS", f"levels with a real minus: {rows[ROOM]}")
rn = {label: cells for label, cells in o["rowsNone"]["rows"]}
check(all(rn[k][1]["text"] == "—" for k in ("Sent", ROOM, "Its delay", "Frames", "The Voip stream played", OVER, AFTER)), f"a path that did not run: dashes: {rn[ROOM]}")
check(rn["The Voip stream played"][1]["text"] == "—" and rn["Its delay"][1]["text"] == "—" and rn["Frames"][1]["text"] == "—", f"a path that did not run: dashes: {rn['Its delay']}")

C = o["rec"]
check(C["callOffered"]["use"] == "call" and C["callOffered"]["text"].startswith("Use the call microphone") and "Kiosk" not in C["callOffered"]["text"], f"the call's offered: {C['callOffered']}")
check("Kiosk Satellite is installed" in C["callKiosk"]["text"] and "compete" in C["callKiosk"]["text"], f"the call's, Kiosk Satellite there: named: {C['callKiosk']}")
check(C["callHas"]["use"] is None, f"the call's picked already: nothing to offer: {C['callHas']}")
check(C["keep"]["use"] is None and "Keep the assistant's" in C["keep"]["text"] and "Kiosk Satellite" in C["keep"]["text"], f"the assistant's kept, why: {C['keep']}")
check("no call microphone" in C["nocall"]["text"], f"no call microphone: {C['nocall']}")
check(C["dead"]["use"] == "assistant" and "delivered nothing" in C["dead"]["text"] and "Kiosk Satellite" in C["dead"]["text"], f"the call's delivered nothing (call picked): back to the assistant's, Kiosk named: {C['dead']}")
check("Neither takes" in C["poor"]["text"], f"both poor: said: {C['poor']}")
check(C["none"] is None, "no recommendation: none")

S = o["stopped"]
check(S[0] == "Stopped: a wake word. Nothing was measured." and "What it measured before that is below" in S[1], f"stopped: {S[:2]}")
check(S[2] == "It did not run: no thread for it." and S[3] == "", f"failed, done: {S[2:]}")
check("provisional" in o["limits"] and "6 dB" in o["limits"] and "15 dB" in o["limits"], f"the limits are said to be provisional: {o['limits']}")
check(o["dur"] == ["0 s", "59 s", "1 min", "1 min 21 s", "1 h", "1 h 5 min"], f"durations: {o['dur']}")
check(o["ago"] == ["just now", "40 s ago", "3 min ago", "2 h ago", "2 d ago"], f"ago: {o['ago']}")
print(f"web live: {n - bad} of {n} passed")
sys.exit(1 if bad else 0)
