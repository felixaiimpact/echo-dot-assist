// hassmic Live on the settings page (docs/live.md "The settings page's API"): the page "Live" beside Plugins, and its audio test.  It joins
// app.js's tables when it loads (PAGES, MOVED, LAYOUT, SUB, HELP, CHOICE_NAMES, FINDABLE, PAGE_BUILD: app.js builds
// the page only at DOMContentLoaded, after every script), so app.js itself has no line of Live's.  What the Echo says
// comes from GET /api/live (src/hassmic/live_web.c), polled while the page shows; the key only ever comes sealed for
// this browser (POST /api/live/key), shown until the page is left.  hmlive is the words, pure (tests/unit/web_live_test.py).
'use strict';

const hmlive = (() => {
  // what ended a session, by the link's END reason (docs/live.md "END"), as the owner reads it
  const END = {
    none: 'it was not said why', idle: 'nobody talked for a while', bye: 'you said goodbye', button: 'the action button',
    stop_word: 'you said stop', muted: 'the microphones were muted', cap: 'it reached its longest time, or the bridge\'s budget',
    link: 'the link to the bridge was lost or stalled', fallback: 'it could not start, so Home Assistant took the request',
    error: 'something failed', wake_other: 'Home Assistant\'s wake word', timeout: 'the bridge did not start it in time, so Home Assistant took the request',
    busy: 'the Echo was busy', provider: 'the model\'s provider ended it', shutdown: 'Live was switched off, or hassmic or the bridge stopped',
  };
  const BY = { bridge: 'the bridge ended it', echo: 'this Echo ended it', link: 'the link went' };
  const STATE = { starting: 'starting', live: 'talking', ending: 'ending' };
  const PATH = { assistant: 'the assistant\'s microphone', call: 'the call microphone' };
  const PATH_T = { assistant: 'Assistant\'s microphone', call: 'Call microphone' };
  const VERDICT = { good: 'Good', usable: 'Usable', poor: 'Poor', none: 'Not measured' };
  const VERDICT_WHY = {
    good: 'good: the model will hardly hear itself, and you can talk over it in a normal voice',
    usable: 'usable: Live\'s own suppressor turns it down while the model talks, but to talk over the model you may have to raise your voice, and a quiet room helps',
    poor: 'poor: the model will likely hear itself (stop, or answer itself), and talking over it takes a loud voice',
  };

  const dur = (ms) => {
    const s = Math.max(0, Math.round(ms / 1000));
    if (s < 60) return `${s} s`;
    const m = Math.floor(s / 60), r = s % 60;
    if (m < 60) return r ? `${m} min ${r} s` : `${m} min`;
    const hh = Math.floor(m / 60), mm = m % 60;
    return mm ? `${hh} h ${mm} min` : `${hh} h`;
  };
  const ago = (s) => s < 5 ? 'just now' : s < 60 ? `${s} s ago` : s < 3600 ? `${Math.floor(s / 60)} min ago` : s < 86400 ? `${Math.floor(s / 3600)} h ago` : `${Math.floor(s / 86400)} d ago`;
  const num = (v, d = 1) => `${v < 0 ? '−' : ''}${Math.abs(v).toFixed(d)}`;

  // a wake word's id as the owner knows it: "computer-de-DE" -> "Computer (de-DE)", a plugin's "plugin:<id>/<word>"
  function wordName(id) {
    if (!id || id === 'none') return 'None';
    if (id === 'any') return 'Every wake word';
    const plug = id.startsWith('plugin:'), w0 = plug ? id.slice(id.indexOf('/') + 1) : id;
    const i = w0.indexOf('-'), w = (i < 0 ? w0 : w0.slice(0, i)).replace(/_/g, ' '), loc = i < 0 ? '' : w0.slice(i + 1);
    return w.charAt(0).toUpperCase() + w.slice(1) + (loc ? ` (${loc})` : '') + (plug ? ' (plugin)' : '');
  }

  // where the Live word listens (live.c live_word_slot): { ok, text }
  function slotText(slot, word) {
    const name = wordName(word);
    if (slot === -3 || word === 'none') return { ok: false, text: 'No wake word starts Live: choose one above.' };
    if (slot === -2) return { ok: true, text: 'Every wake word starts Live. Home Assistant gets a request only when Live cannot take it: no bridge, or it did not start in time.' };
    if (slot === 0 || slot === 1) return { ok: true, text: `Listening in slot ${slot + 1}: ${name} is Home Assistant's "${slot ? 'Wake word 2' : 'Wake word'}" for this Echo. The other wake word stays Home Assistant's.` };
    return { ok: false, text: `${name} does not listen: it is not one of the two wake words Home Assistant picked for this Echo, or it did not load. Pick it as "Wake word 2" in Home Assistant (this Echo's device page, Configuration).` };
  }

  // the bridge's line: { kind: 'ok' | 'warn' | 'bad' | 'off', title, text }
  function linkText(st) {
    if (!st || !st.on) return { kind: 'off', title: 'Live is off', text: 'Nothing listens for a bridge.' };
    if (!st.key) return { kind: 'bad', title: 'No key', text: 'The Echo could not make its key (the log says why): nothing listens.' };
    if (!st.listening) return { kind: 'bad', title: 'Not listening', text: `TCP ${st.port} could not be opened (taken by something else?): the log says why.` };
    const l = st.link || {};
    if (l.up) return { kind: 'ok', title: `Linked: ${l.name || 'a bridge'}`, text: [l.software, l.model, l.address ? `from ${l.address}` : '', `for ${dur((l.since_s || 0) * 1000)}`].filter(Boolean).join(', ') };
    return { kind: 'warn', title: 'Not linked', text: `The Echo waits for the bridge on TCP ${st.port}. Give the bridge this Echo's address and its key (below).` };
  }

  // the last session, or the one running
  function lastText(st, lastMs) {
    if (!st) return '';
    const s = st.session || {}, e = st.last_end || {};
    if (s.state && s.state !== 'ready') return `Running now: ${STATE[s.state] || s.state}, for ${dur(s.age_ms || 0)}${s.ducking ? ' (you are talking over the model)' : ''}.`;
    if (!e.reason) return 'None since hassmic started.';
    const why = END[e.reason] || e.reason, by = BY[e.by] ? ` (${BY[e.by]})` : '';
    return `${ago(e.ago_s || 0)}${lastMs >= 0 ? `, ${dur(lastMs)} long` : ''}: ${why}${by}${e.detail ? `: "${e.detail}"` : ''}.`;
  }

  function countsText(st) {
    const c = (st && st.counts) || {};
    const parts = [`${c.sessions || 0} session${c.sessions === 1 ? '' : 's'} since hassmic started`];
    if (c.fallbacks) parts.push(`${c.fallbacks} handed to Home Assistant`);
    if (c.refused) parts.push(`${c.refused} connection${c.refused === 1 ? '' : 's'} refused (a wrong key)`);
    if (c.not_local) parts.push(`${c.not_local} from outside the local network, closed`);
    if (c.mic_dropped) parts.push(`${c.mic_dropped} microphone frames dropped (the bridge read too slowly)`);
    return parts.join(', ') + '.';
  }

  // what is wrong while Live is on, for the card's head
  function warnings(st, slot) {
    if (!st || !st.on) return [];
    const w = [];
    if (!st.key) w.push('Live is on but has no key: the Echo could not make one (the log says why), so no bridge can link.');
    else if (!st.listening) w.push(`Live is on but does not listen for the bridge: TCP ${st.port} could not be opened.`);
    else if (!(st.link || {}).up) w.push('No bridge is linked: every wake word goes to Home Assistant as before. Set up the bridge with this Echo\'s address and key.');
    if (slot === -1) w.push(`The Live wake word, ${wordName(st.word)}, listens in neither slot: pick it as "Wake word 2" in Home Assistant.`);
    if (slot === -3) w.push('No wake word starts Live: choose one under "Wake word".');
    return w;
  }

  // the audio test: where it stands
  function progress(t) {
    if (!t || t.state !== 'running') return null;
    const total = Math.max(1, t.total_ms || 1), pct = Math.min(99, Math.round((100 * (t.elapsed_ms || 0)) / total));
    return { pct, text: `Measuring ${PATH[t.part] || 'the microphone'}… ${Math.round((t.elapsed_ms || 0) / 1000)} s of about ${Math.round(total / 1000)} s` };
  }

  // one path's result in a sentence
  function headline(p) {
    if (!p.ran) return `${PATH_T[p.path] || p.path}: ${p.note || 'not measured'}.`;
    const s = p.path_stage, by = `${s.at_least ? 'at least ' : ''}${num(s.removed_db, 0)} dB`;
    return `The Echo's own sound is removed by ${by} on ${PATH[p.path]}: what is left stands ${num(Math.max(0, s.left_db))} dB over the room's noise. That is ${VERDICT_WHY[p.verdict] || p.verdict}.`;
  }

  // the table: a row per measure, a cell per path ({ text, cls })
  function rows(t) {
    const ps = (t && t.paths) || [];
    const cell = (p, f) => { try { return f(p); } catch (e) { return { text: '—' }; } };
    const st = (p) => p.path_stage || {};
    const R = [
      ['Verdict', (p) => ({ text: VERDICT[p.verdict] || p.verdict, cls: p.verdict })],
      ['The Voip stream played', (p) => ({ text: p.voip === null ? '—' : p.voip ? 'Yes' : 'No', cls: p.voip === false ? 'poor' : '' })],
      ['Sent', (p) => ({ text: p.ran ? `${num(p.sent_db)} dBFS` : '—' })],
      ['The room\'s noise', (p) => ({ text: p.ran ? `${num(st(p).floor_db)} dBFS` : '—' })],
      ['The Echo\'s own sound, left in it', (p) => ({ text: p.ran ? `${num(st(p).echo_db)} dBFS` : '—' })],
      ['Over the room\'s noise', (p) => ({ text: p.ran ? `${num(Math.max(0, st(p).left_db))} dB` : '—', cls: p.ran ? p.verdict : '' })],
      ['Removed', (p) => ({ text: p.ran ? `${st(p).at_least ? 'at least ' : ''}${num(st(p).removed_db, 0)} dB` : '—' })],
      ['In its first second', (p) => ({ text: p.ran ? `${num(st(p).first_db)} dBFS` : '—' })],
      ['Its delay', (p) => ({ text: !p.ran ? '—' : p.delay_ok ? `${Math.round(p.delay_ms)} ms` : 'not measurable (too little of it)' })],
      // (Live's gain lifts the room and its suppressor ducks what plays: the echo can end up under the room there)
      ['After Live\'s own suppressor', (p) => ({ text: !p.ran || !p.bridge_stage ? '—' : p.bridge_stage.left_db >= 0.5 ? `${num(p.bridge_stage.left_db)} dB over the room's noise` : p.bridge_stage.left_db <= -0.5 ? `${num(-p.bridge_stage.left_db)} dB under the room's noise` : 'at the room\'s noise' })],
      // (the call microphone's start: a session's first seconds after ACCEPT; and what the assistant's lost meanwhile)
      ['First frame after', (p) => ({ text: p.first_ms === undefined ? '—' : p.first_ms < 0 ? 'none came' : `${p.first_ms} ms`, cls: p.first_ms > 1000 ? 'poor' : '' })],
      ['The assistant\'s microphone stood still', (p) => ({ text: p.capture_still_ms === undefined ? '—' : `${p.capture_still_ms} ms at most`, cls: p.capture_still_ms > 300 ? 'poor' : '' })],
      ['Frames', (p) => ({ text: p.ran ? `${p.frames} of ${p.expected}${p.gaps ? `, ${p.gaps} break${p.gaps === 1 ? '' : 's'}` : ''}${p.spk && p.spk.lost ? `; ${p.spk.lost} played without their frame` : ''}` : '—' })],
    ];
    return { heads: ps.map((p) => PATH_T[p.path] || p.path), rows: R.map(([label, f]) => [label, ps.map((p) => cell(p, f))]) };
  }

  // what to pick, against what is picked now (live_microphone): { text, use } (use: the choice to offer, or null)
  // KIOSK: Kiosk Satellite is installed on this Echo (state.kiosk_app): its microphone (kiosk_mic) may hold the call recorder
  function recommend(t, current, kiosk) {
    if (!t || !t.recommend) return null;
    const ps = t.paths || [], call = ps.find((p) => p.path === 'call'), asst = ps.find((p) => p.path === 'assistant');
    const poor = (p) => !p || !p.ran || p.verdict === 'poor';
    let text;
    const ks = ' Kiosk Satellite is installed on this Echo: while its microphone is on, the app and the call recorder compete for it, so a session may get nothing from it or take the app\'s microphone away. Test again with the app set as you use it.';
    if (t.recommend === 'call') text = 'Use the call microphone: it leaves clearly less of the Echo\'s own sound.' + (kiosk ? ks : '');
    else if (!call) text = t.parts > 1 ? 'Keep the assistant\'s microphone.' : 'This Echo has no call microphone: the assistant\'s is the one.';
    else if (!call.ran) text = 'Keep the assistant\'s microphone: the call microphone delivered nothing.' + (kiosk ? ' Kiosk Satellite is installed on this Echo: with its microphone on, the app may hold the call recorder.' : '');
    else text = 'Keep the assistant\'s microphone: the call microphone is not clearly better here, and the assistant\'s is the one hassmic records anyway (nothing more opened, Kiosk Satellite\'s microphone left alone).';
    if (poor(asst) && poor(call)) text += ' Neither takes the Echo\'s own sound out well at this volume: test again at a lower volume, or in a quieter place.';
    const use = t.recommend !== current ? t.recommend : null;
    return { text, use };
  }

  function stoppedText(t) {
    if (!t) return '';
    if (t.state === 'stopped') return `Stopped: ${t.why || 'ended early'}.${(t.paths || []).length ? ' What it measured before that is below.' : ' Nothing was measured.'}`;
    if (t.state === 'failed') return `It did not run: ${t.why || 'unknown'}.`;
    return '';
  }

  function limitsText(t) {
    const th = (t && t.thresholds) || { good: 6, usable: 15 };
    return `The limits are provisional: good up to ${th.good} dB over the room's noise, usable up to ${th.usable} dB, from the PC's numbers and the Dots' call tuning, not yet from an Echo Show 8. The test sound is bursts of noise at a model's level, not speech; a person, a TV or music in the room change the numbers.`;
  }

  return { END, wordName, slotText, linkText, lastText, countsText, warnings, progress, headline, rows, recommend, stoppedText, limitsText, dur, ago };
})();

// ---------------------------------------------------------------- the page (the browser only: node loads hmlive alone)

if (typeof PAGES !== 'undefined') {
  ICONS.live = '<path d="M4 10v4M8 7v10M12 4v16M16 8v8M20 11v2"/>';
  PAGES.splice(Math.max(0, PAGES.findIndex((p) => p.id === 'echos')), 0, {
    id: 'live', title: 'Live', icon: 'live', nav: 'This Echo', groups: ['Live'], always: true,
    intro: 'A conversation with a realtime voice model through the Live bridge, beside Home Assistant: its own wake word starts it, you talk and can interrupt it, Home Assistant is one of its tools. Experimental, off until you switch it on.' });
  MOVED.live = 'live';
  LAYOUT.live = [['', 'live'], ['Wake word', 'live_wake_word'], ['Sessions', 'live_microphone', 'live_max_minutes', 'live_start_wait', 'live_start_by_bridge']];
  Object.assign(SUB, {
    live: 'Talk with a realtime voice model through the Live bridge, beside Home Assistant',
    live_wake_word: 'Which wake word starts a Live session; the other one stays Home Assistant\'s',
    live_microphone: 'What Live hears you with',
    live_max_minutes: 'A session ends after this long, whatever happens (0: no limit on the Echo)',
    live_start_wait: 'How long a wake word waits for the bridge before Home Assistant gets it',
    live_start_by_bridge: 'Lets the bridge open the microphone by itself, without a wake word',
  });
  Object.assign(HELP, {
    live: { tag: 'Experimental', status: () => { liveSettingChanged(); return null; },
      help: 'Live is a conversation with a voice model (OpenAI\'s, through the Live bridge you run at home: a Home Assistant app or a program on a computer of yours). You say Live\'s own wake word and talk; you can interrupt it; it can use Home Assistant as a tool. It needs the bridge: until one is linked, every wake word goes to Home Assistant as before. Leaving it on costs nothing: the Echo only listens for the bridge on TCP 28934, from the local network only, and a session, with what the model costs, starts only after Live\'s wake word. Switched on the first time, the Echo makes the key the bridge needs (Key, below).' },
    live_wake_word: { help: 'One of the wake words this Echo has. It starts Live only while Home Assistant has it as one of this Echo\'s two wake words: "Wake word 2" is the usual place ("Alexa" for Home Assistant, "Computer" for Live); the line below says whether it listens. "Every wake word": Live starts on each, and Home Assistant gets only what Live cannot take. During a session the Live word is ignored, and Home Assistant\'s word ends the session and goes to Home Assistant.' },
    live_microphone: { status: () => liveMicHint(),
      help: 'The assistant\'s (default): the microphone hassmic always records, as Amazon\'s front end makes it for the wake word and requests (its echo canceller takes out what the Echo plays), with Live\'s own echo suppressor and gain on top. Nothing more is opened, and Kiosk Satellite\'s microphone is left alone. The call microphone: Amazon\'s call pipeline (on the Echo Shows the call recorder, on the Dots micHfp), with an echo canceller, noise reduction and gain of its own, opened for each session once the Voip stream has put the front end in call mode; where it delivers nothing, the session stays on the assistant\'s. On the Shows it may compete with Kiosk Satellite\'s microphone. Which one takes the Echo\'s own voice out better differs per model: "Test Live\'s audio" measures both on this Echo.' },
    live_max_minutes: { step: 5, help: 'The Echo\'s own hard limit: the session ends at this age, whatever the bridge does (the bridge has its own idle time and budget besides). 0: no limit on the Echo.' },
    live_start_wait: { step: 100, help: 'When the bridge does not start a session in this time (not linked, slow, out of credit), the request goes to Home Assistant as if Live were off, with the same audio. Less makes that quicker and gives the bridge less time to start a session. 500 to 3000 ms.' },
    live_start_by_bridge: { tag: 'Careful',
      help: 'Off by default. On, the bridge may start a session by itself (a reminder, an automation of its own): the Echo opens its microphone and speaks without anyone saying the wake word. Whoever has the key can then listen in this room. Switch it on only if your bridge needs it.',
      before: async (v) => v !== 'on' || ask({ title: 'Let the bridge start sessions?', danger: true, ok: 'Let it start sessions',
        body: ['The bridge can then open this Echo\'s microphone whenever it likes, with no wake word said. Whoever has the key (the bridge, or anyone who takes it from there) can listen in this room.',
          'The ring shows listening while it does, as for any session. Switch this off again if the bridge does not need it.'] }) },
  });
  CHOICE_NAMES.live_microphone = { assistant: 'The assistant\'s', call: 'The call microphone' };
  CHOICE_NAMES.live_wake_word = new Proxy({}, { get: (o, k) => typeof k === 'string' ? hmlive.wordName(k) : undefined });
  FINDABLE.push(['Live key', 'live', 'live-key', 'bridge key secret show copy new rotate psk'],
    ['Test Live\'s audio', 'live', 'live-test', 'echo canceller aec microphone self test diagnostics call voip measure'],
    ['Live bridge', 'live', 'live-link', 'bridge linked connected gpt realtime voice model openai']);
  PAGE_BUILD.live = (el, list) => buildLive(el, list);
  // the few looks of its own, here rather than in index.html (its tokens: --fg, --ok, --warn, --bad, --line)
  document.head.append(h('style', {}, `
.live-key { font: 14px/1.5 ui-monospace, SFMono-Regular, Menlo, monospace !important; color: var(--fg) !important; background: var(--surface-2);
  border: 1px solid var(--line); border-radius: 8px; padding: 5px 10px; user-select: all; word-break: break-all; }
.live-test { display: grid; gap: 10px; margin-top: 4px; min-width: 0; grid-column: 1 / -1; }
.live-test:empty { display: none; }
.live-test .callout { margin: 0; }
.live-test .callout .grow { display: grid; gap: 8px; justify-items: start; }
.live-head { margin: 0; font-size: 14px; line-height: 1.45; }
.lt-wrap { border: 1px solid var(--line); border-radius: 12px; overflow: hidden; }
.live-table { width: 100%; border-collapse: collapse; table-layout: fixed; font-size: 13px; color: var(--fg); }
.live-table th, .live-table td { padding: 7px 10px; text-align: left; vertical-align: top; line-height: 1.4; overflow-wrap: anywhere; }
.live-table thead th, .live-table thead td { background: var(--surface-2); border-bottom: 1px solid var(--line); font-weight: 620; }
.live-table thead td { width: 36%; }
.row > .live-keyrow { grid-column: 1 / -1; }
.live-table tbody th { color: var(--muted); font-weight: 600; font-size: 12.5px; }
.live-table tbody tr + tr > * { border-top: 1px solid var(--line); }
.live-table td.lv-good { color: var(--ok); font-weight: 620; }
.live-table td.lv-usable { color: var(--warn); font-weight: 620; }
.live-table td.lv-poor { color: var(--bad); font-weight: 620; }
@container (max-width: 400px) {
  .live-table, .live-table tbody, .live-table tr, .live-table th, .live-table td { display: block; }
  .live-table thead { display: none; }
  .live-table tbody tr + tr > * { border-top: 0; }
  .live-table tbody tr + tr { border-top: 1px solid var(--line); }
  .live-table tbody th { padding: 8px 10px 2px; }
  .live-table td { padding: 2px 10px; }
  .live-table td:last-child { padding-bottom: 8px; }
  .live-table td::before { content: attr(data-mode) ": "; color: var(--muted); font-weight: 500; }
}`));
}

let liveSt = null, liveCtl = null, liveKey = null, liveKeyAt = 0, liveBusy = '', liveWasOn = null;

// the Echo's answer (GET /api/live), then the page painted
async function getLive() {
  if (!echo) return;
  try { liveSt = (await echo.call('GET', '/api/live')).json(); }
  catch (e) { if (e.message === 'login') return; liveSt = liveSt || null; }
  liveRepaint();
}

// app.js's refresh (the "live" row's status): the switch moved here or elsewhere, so ask the Echo again
function liveSettingChanged() {
  const on = settingValue('live');
  if (liveWasOn !== null && on !== liveWasOn) getLive().catch(() => {});
  liveWasOn = on;
  liveRepaint();
  return null;
}

function liveMicHint() {
  const t = liveSt && liveSt.test, r = t && t.state === 'done' && hmlive.recommend(t, settingValue('live_microphone'), !!state.kiosk_app);
  if (!r || !r.use) return null;
  return h('div', { class: 'callout info' }, icon('info'), h('p', {}, `The audio test ${hmlive.ago(t.ago_s || 0)} recommends ${r.use === 'call' ? 'the call microphone' : 'the assistant\'s microphone'}.`));
}

function liveRow(id, title, sub, ctl, extra, help) {
  const r = infoRow(title, sub, help || null, ctl, extra);
  r.id = id;
  return r;
}

function buildLive(el, list) {
  const cards = settingCards(list, 'live');
  const warn = h('div', { class: 'net-warn' });
  const linkVal = h('div', { class: 'row-val' }), lastVal = h('div', { class: 'row-val' }), countsVal = h('p', { class: 'help' });
  const slotBox = h('div', { class: 'net-warn' });
  const keyVal = h('div', { class: 'row-val live-keyrow' }), keyBtns = h('span', { class: 'btns' });
  const testBtns = h('span', { class: 'btns' }), testBox = h('div', { class: 'live-test' });
  const mainCard = cards[0], wordCard = cards[1];
  // the Live card: the switch, what is wrong, the bridge, the last session, the audio test
  if (mainCard) {
    mainCard.insertBefore(warn, mainCard.children[1] || null);
    mainCard.append(liveRow('live-link', 'Bridge', 'The Live bridge links to this Echo and keeps the link open', null, null),
      liveRow('live-last', 'Last session', '', null, null),
      liveRow('live-test', 'Test Live\'s audio', 'Plays a test sound and measures how much of it the microphones still hear: whether Live works on this Echo, and which microphone to use. No bridge needed.', testBtns, testBox));
    const lr = mainCard.querySelector('#live-link .row-t'); lr.insertBefore(linkVal, lr.lastChild);
    const ls = mainCard.querySelector('#live-last .row-t'); ls.replaceChild(lastVal, ls.lastChild); ls.append(countsVal);
  }
  if (wordCard) wordCard.append(slotBox);
  const keyCard = h('div', { class: 'card', id: 'live-key-card' }, h('div', { class: 'sub-head' }, 'Key'),
    liveRow('live-key', 'Key', 'What the bridge needs to link to this Echo', keyBtns, keyVal,
      'The bridge proves with it that it is yours, and the link between them is encrypted with it. The Echo makes it when Live is first switched on and keeps it in its state folder; it is never in a settings export, the log or Home Assistant. The page is plain HTTP, so the Echo sends it sealed for this browser alone, and the page hides it again when you leave it, after two minutes, or when the tab goes to the background. A new key lets the bridge linked now go at once.'));
  el.append(flow([mainCard, wordCard, keyCard, ...cards.slice(2)].filter(Boolean)));
  liveCtl = { warn, linkVal, lastVal, countsVal, slotBox, keyVal, keyBtns, testBtns, testBox, keyCard };
  liveRepaint();
  if (echo) getLive().catch(() => {});
}

function liveRepaint() {
  const c = liveCtl;
  if (!c || !c.warn.isConnected) return;
  const st = liveSt && liveSt.status, on = settingValue('live') === 1 || settingValue('live') === true || (st && st.on);
  // what is wrong
  c.warn.replaceChildren(...hmlive.warnings(st && { ...st, on: !!on }, liveSt ? liveSt.slot : null).map((t) => callout('warn', h('p', {}, t))));
  // the bridge
  const l = hmlive.linkText(st && { ...st, on: !!on });
  c.linkVal.replaceChildren(h('span', { class: 'badge ' + (l.kind === 'ok' ? 'ok' : l.kind === 'bad' ? 'bad' : l.kind === 'warn' ? 'warn' : '') }, l.title), h('span', { class: 'row-val-sub' }, l.text));
  c.lastVal.replaceChildren(h('span', {}, hmlive.lastText(st, liveSt ? liveSt.last_ms : -1)));
  c.countsVal.textContent = st ? hmlive.countsText(st) : '';
  // the word
  if (liveSt) {
    const s = hmlive.slotText(liveSt.slot, st.word);
    c.slotBox.replaceChildren(h('div', { class: 'callout ' + (s.ok ? 'ok' : '') }, icon(s.ok ? 'check' : 'warn'), h('p', {}, s.text)));
  }
  // the key
  const has = !!(st && st.key);
  c.keyBtns.replaceChildren(
    liveKey ? h('button', { onclick: () => { liveKey = null; liveRepaint(); } }, 'Hide')
      : h('button', { disabled: !has || !!liveBusy, onclick: () => liveKeyDo('show') }, icon('key'), 'Show key'),
    h('button', { class: 'danger', disabled: !!liveBusy, onclick: liveNewKey }, has ? 'New key…' : 'Make a key…'));
  c.keyVal.replaceChildren(...(liveKey ? [h('code', { class: 'live-key', id: 'live-key-text' }, liveKey), h('button', { class: 'small', onclick: liveCopy }, 'Copy')]
    : [h('span', { class: 'row-val-sub' }, has ? 'Hidden.' : on ? 'None yet.' : 'None yet: the Echo makes one when you switch Live on.')]));
  // the audio test
  const t = liveSt && liveSt.test, running = t && t.state === 'running';
  c.testBtns.replaceChildren(running ? h('button', { onclick: () => liveTestDo('stop') }, 'Stop')
    : h('button', { class: 'primary', disabled: !on || !!liveBusy, title: on ? '' : 'Switch Live on first', onclick: liveTestAsk }, icon('play'), 'Test…'));
  c.testBox.replaceChildren(...liveTestView(t));
}

function liveTestView(t) {
  if (!t || t.state === 'idle') return [];
  const out = [];
  const p = hmlive.progress(t);
  if (p) out.push(h('div', { class: 'busy help' }, p.text), h('div', { class: 'progress', role: 'progressbar', 'aria-valuemin': '0', 'aria-valuemax': '100', 'aria-valuenow': String(p.pct) }, h('div', { style: `width:${p.pct}%` })));
  const stop = hmlive.stoppedText(t);
  if (stop) out.push(callout(t.state === 'failed' ? 'bad' : 'warn', h('p', {}, stop)));
  const paths = t.paths || [];
  if (!paths.length) return out;
  if (t.state === 'done') out.push(h('p', { class: 'help' }, `Measured ${hmlive.ago(t.ago_s || 0)}, at volume ${t.volume}.`));
  for (const x of paths) out.push(h('p', { class: 'live-head ' + (x.verdict || '') }, hmlive.headline(x)), x.noisy ? callout('warn', h('p', {}, `The room was loud (${x.path_stage.floor_db} dBFS) on ${x.path === 'call' ? 'the call microphone' : 'the assistant\'s microphone'}: these numbers say little. Test again when it is quiet.`)) : null);
  const tb = hmlive.rows(t);
  out.push(h('div', { class: 'lt-wrap' }, h('table', { class: 'live-table' },
    h('thead', {}, h('tr', {}, h('td'), tb.heads.map((x) => h('th', { scope: 'col' }, x)))),
    h('tbody', {}, tb.rows.map(([label, cells]) => h('tr', {}, h('th', { scope: 'row' }, label),
      cells.map((c, i) => h('td', { 'data-mode': tb.heads[i], class: c.cls ? 'lv-' + c.cls : '' }, c.text))))))));
  const r = t.state === 'done' ? hmlive.recommend(t, settingValue('live_microphone'), !!state.kiosk_app) : null;
  if (r) out.push(h('div', { class: 'callout ' + (r.use ? 'info' : 'ok') }, icon(r.use ? 'info' : 'check'), h('div', { class: 'grow' }, h('p', {}, r.text),
    r.use ? h('button', { class: 'small primary', onclick: () => set('live_microphone', r.use) }, r.use === 'call' ? 'Use the call microphone' : 'Use the assistant\'s microphone') : null)));
  out.push(h('p', { class: 'help' }, hmlive.limitsText(t)));
  return out.filter(Boolean);
}

async function liveTestAsk() {
  const vol = liveSt ? liveSt.volume : '?', both = liveSt && liveSt.callmic, secs = both ? 15 : 7;
  const go = await ask({ title: 'Test Live\'s audio', ok: 'Play the test sound',
    body: [`The Echo plays a hissing test sound in bursts, about ${secs} s in all, at the assistant's volume (now ${vol}): first for its assistant's microphone${both ? ', then for its call microphone' : ''}.`,
      'Keep the room quiet and nothing else playing, and do not talk meanwhile. A wake word, the action button or "stop" ends it.',
      'It all runs on the Echo: no bridge, nothing on the internet, nothing kept but the result, until hassmic restarts.'] });
  if (go) await liveTestDo('start');
}

async function liveTestDo(what) {
  try { await echo.call('POST', '/api/live/test', what); }
  catch (e) { toast(e.message === 'login' || e.message === 'forged' || e.message === 'old' ? errText(e) : `Not now: ${e.message}`); }
  await getLive();
}

// the key, sealed for this browser under the counter of the request and the Echo's nonce (web.c seal2): opened here
async function liveKeyDo(what) {
  liveBusy = what; liveRepaint();
  try {
    const r = await echo.call('POST', '/api/live/key', what), j = r.json();
    liveKey = dec.decode(seal2(echo.k, r.ctr, unhex(j.key), 'hassmic seal back 3', unhex(j.nonce)));
    if (!/^[A-Za-z0-9+/]{43}=$/.test(liveKey)) { liveKey = null; toast('The key did not open: reload the page'); }
    else { liveKeyAt = Date.now(); if (j.new) toast('A new key: the bridge needs it now'); }
  } catch (e) { toast(errText(e)); }
  liveBusy = ''; await getLive();
}

async function liveNewKey() {
  const has = liveSt && liveSt.status && liveSt.status.key, linked = has && liveSt.status.link && liveSt.status.link.up;
  const go = await ask({ title: has ? 'Make a new key?' : 'Make a key?', danger: !!has, ok: has ? 'Make a new key' : 'Make a key',
    body: has ? [linked ? `The bridge linked now (${liveSt.status.link.name || 'a bridge'}) is let go at once, and cannot link again until you give it the new key.` : 'A bridge with the old key cannot link any more until you give it the new key.',
      'Do this if the key got out (a screenshot, a shared file), or to shut out a bridge you no longer use.']
      : ['The bridge needs this key to link to the Echo. Switching Live on makes one too.'] });
  if (go) await liveKeyDo('new');
}

async function liveCopy() {
  const t = liveKey;
  if (!t) return;
  try {
    if (navigator.clipboard && window.isSecureContext) { await navigator.clipboard.writeText(t); toast('Copied'); return; }
  } catch (e) { /* the fallback below */ }
  // plain HTTP: no clipboard API; a selected text and the old copy command still work in most browsers
  const el = $('live-key-text'), sel = window.getSelection(), range = document.createRange();
  range.selectNodeContents(el); sel.removeAllRanges(); sel.addRange(range);
  let ok = false; try { ok = document.execCommand('copy'); } catch (e) { ok = false; }
  toast(ok ? 'Copied' : 'Selected: copy it with your keyboard (this browser does not let a plain HTTP page copy)');
}

// app.js's foot says the page never shows keys: Live's is the one it shows, sealed for this browser alone.  Said there
// too, whenever app.js writes the foot anew (each build)
if (typeof document !== 'undefined' && typeof PAGES !== 'undefined') {
  const foot = () => { const f = $('foot'); if (f && f.textContent.includes('never shows keys or tokens') && !f.textContent.includes('Live')) f.textContent = f.textContent.replace('never shows keys or tokens', 'never shows keys or tokens (but Live\'s, sealed for this browser alone)'); };
  document.addEventListener('DOMContentLoaded', () => { const f = $('foot'); if (f) new MutationObserver(foot).observe(f, { childList: true, characterData: true, subtree: true }); });
}

// hidden again on leaving the page, when the tab is hidden and after two minutes; asked again while the page shows
// (every 3 s, every second while the test runs)
if (typeof window !== 'undefined' && typeof PAGES !== 'undefined') {
  window.addEventListener('hashchange', () => { if (curPage !== 'live') { if (liveKey) { liveKey = null; liveRepaint(); } } else getLive().catch(() => {}); });
  document.addEventListener('visibilitychange', () => { if (document.hidden && liveKey) { liveKey = null; liveRepaint(); } });
  let tick = 0;
  setInterval(() => {
    tick++;
    if (liveKey && Date.now() - liveKeyAt > 120000) { liveKey = null; liveRepaint(); }
    if (!echo || document.hidden || curPage !== 'live') return;
    const running = liveSt && liveSt.test && liveSt.test.state === 'running';
    if (running || tick % 3 === 0) getLive().catch(() => {});
  }, 1000);
}

if (typeof module !== 'undefined') module.exports = { hmlive };
