#!/usr/bin/env python3
"""The firmware's own wake word model sets (src/hassmic/wake_fw.c; docs/live.md "Firmware wake word models") as Home
Assistant sees them through the ESPHome API (aioesphomeapi, the library Home Assistant uses), on build/hassmic-host.

A stand-in for the firmware's tree (HASSMIC_FW_KEYWORDS: the PC has no /system) with several locales and words, and
junk in it: a file where a locale's folder belongs and one where a word's does, a folder and a FIFO where a manifest
belongs, links that loop, a link to a set of the same locale, a locale that is a link to another, a name of 200
characters, a locale's folder this process cannot read, "world" (no locale).  The list is made at each start: each
case writes state/config (the page's "Language you speak") and state/zone (as clock.c keeps it) and starts hassmic
again, as root's watcher does on state/restart.  Checked:

  - an Echo whose firmware has the board's set alone (the Dots), and one whose tree is not there (the PC, and
    HASSMIC_FW_KEYWORDS unset), list exactly what upstream lists (the board's "Alexa" and the downloaded sets);
  - German spoken: the four de-DE sets, named as downloaded ones are ("Alexa (de-DE)" beside the board's "Alexa"),
    language "de", nothing of the junk, the board's "Alexa" id and name as they were;
  - one picked in each select ("Wake word", "Wake word 2"): kept, saved in state/wake_word, loaded ("second"), named in
    the run SIGUSR1 starts, and still picked after a restart; and after one with another language (the picks stay
    listed, a name two sets share gets its locale);
  - English in Britain (the zone's country) and with no country (en-US, the board's Alexa not again);
  - a downloaded computer-de-DE: listed once, the downloaded one;
  - a list the downloaded sets fill: the firmware's give way, never more than 16.

The PC's stand-in engine (wake_none.c) loads anything: that a firmware set loads with Amazon's libpryon, and hears its
word, is checked on an Echo only (docs/live.md has the steps)."""
import asyncio, os, shutil, signal, stat, subprocess, sys, tempfile, time
from aioesphomeapi import APIClient
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from webclient import wait_port
from esphome_common import ROOT, check, until, sync, assistant

PORT, WEB = 17271, 17272
WORDS = ("ALEXA", "AMAZON", "COMPUTER", "ECHO")


def a_set(d, word):
    os.makedirs(d, exist_ok=True)
    with open(os.path.join(d, "pryon.manifest"), "w") as f: f.write("model pryon\n")        # (the PC's engine reads none)
    with open(os.path.join(d, "words.shrunk.txt"), "w") as f: f.write(f"{word} 0\nSTOP 1\n")


def tree(kw):
    """the stand-in for /system/local/models/keyword, junk included"""
    for loc in ("de-DE", "en-US"):
        for w in WORDS: a_set(os.path.join(kw, loc, w), w)
    for w in ("ALEXA", "COMPUTER"): a_set(os.path.join(kw, "en-GB", w), w)
    a_set(os.path.join(kw, "fr-FR", "ALEXA"), "ALEXA"); a_set(os.path.join(kw, "world", "ALEXA"), "ALEXA")
    os.symlink("en-US", os.path.join(kw, "en-CA"))                        # a locale that is another's
    os.symlink("ALEXA", os.path.join(kw, "de-DE", "ALEXA2"))              # a set that is another's
    open(os.path.join(kw, "es-ES"), "w").close()                          # a file where a locale's folder belongs
    open(os.path.join(kw, "de-DE", "ZIGGY"), "w").close()                 # ... and where a word's does
    os.makedirs(os.path.join(kw, "de-DE", "HEY", "pryon.manifest"))       # a folder where the manifest belongs
    os.makedirs(os.path.join(kw, "de-DE", "FIFO")); os.mkfifo(os.path.join(kw, "de-DE", "FIFO", "pryon.manifest"))
    os.symlink("LOOP", os.path.join(kw, "de-DE", "LOOP")); os.symlink("en-AU", os.path.join(kw, "en-AU"))
    os.symlink("..", os.path.join(kw, "de-DE", "UP"))
    a_set(os.path.join(kw, "de-DE", "A" * 200), "A")                      # a name too long for a word
    a_set(os.path.join(kw, "de-de", "COMPUTER"), "COMPUTER"); a_set(os.path.join(kw, "de-DE", "Alexa"), "ALEXA")
    a_set(os.path.join(kw, "it-IT", "ALEXA"), "ALEXA"); os.chmod(os.path.join(kw, "it-IT"), 0)   # unreadable


def start(state, log, kw, extra_env=None):
    env = dict(os.environ, HASSMIC_STATE=state, HASSMIC_CAP=f"{ROOT}/testdata/alexa_espeak.raw", HASSMIC_PLAY=os.path.join(state, "play.raw"),
               HASSMIC_MDNS_FILE=os.path.join(state, "none"), HASSMIC_ARB_ADDR="127.255.255.255", HASSMIC_MODELS=os.path.join(state, "models"),
               HASSMIC_FAKE_WHISPER="1", HASSMIC_LOG=log, HASSMIC_CLOCK_SYNCED="0", HASSMIC_FAKE_COUNTRY=os.path.join(state, "country"))
    env.pop("HASSMIC_FW_KEYWORDS", None)
    if kw is not None: env["HASSMIC_FW_KEYWORDS"] = kw
    env.update(extra_env or {})
    with open(log, "a") as f: f.write(f"--- test: start, HASSMIC_FW_KEYWORDS={kw}\n")
    p = subprocess.Popen([f"{ROOT}/build/hassmic-host", "-P", "esphome", "-p", str(PORT), "-n", "Echo FW", "-L", "-z", "0", "-o", "0",
                          "-a", "0", "-i", "0", "-W", str(WEB)], env=env, stderr=open(log, "a"))
    wait_port(PORT, WEB)
    return p


def stop(p):
    p.send_signal(signal.SIGTERM)
    try: p.wait(10)
    except subprocess.TimeoutExpired: p.kill(); p.wait()


def setup(state, lang=None, zone=None):
    """state/config's "Language you speak" (None: none written, Automatic) and state/zone ("Europe/London home GB GB -")"""
    with open(os.path.join(state, "config"), "w") as f:
        f.write("# hassmic settings: name=value; the web page and Home Assistant write it\n")
        if lang: f.write(f"speech_language={lang}\n")
    z = os.path.join(state, "zone")
    if zone: open(z, "w").write(zone + "\n")
    elif os.path.exists(z): os.remove(z)


async def ha():
    cli = APIClient("127.0.0.1", PORT, None); await cli.connect(login=True)
    await cli.list_entities_services()
    cfg = await cli.get_voice_assistant_configuration(5)
    return cli, sorted((w.id, w.wake_word, tuple(w.trained_languages)) for w in cfg.available_wake_words), list(cfg.active_wake_words), cfg.max_active_wake_words


def since(log, mark): return open(log, errors="replace").read()[mark:]


async def logged(log, mark, text, secs=5):
    """text in hassmic's log after offset mark, waited for: the log comes through its reader process (clock.c), which
    under load writes a line after what it tells of has reached Home Assistant"""
    return await until(lambda: text in since(log, mark), secs)


async def main():
    tmp = tempfile.mkdtemp(); state = os.path.join(tmp, "state"); os.makedirs(os.path.join(state, "models"))
    log = os.path.join(tmp, "log"); kw = os.path.join(tmp, "kw"); tree(kw)
    alone = os.path.join(tmp, "alone"); a_set(os.path.join(alone, "en-US", "ALEXA"), "ALEXA")     # a Dot's firmware
    models = os.path.join(state, "models")
    for m in ("echo-de", "computer-en-US"): a_set(os.path.join(models, m), m.split("-")[0].upper())
    proc = None
    try:
        # ---- what upstream lists: no tree (HASSMIC_FW_KEYWORDS unset, the PC has no /system), then the board's set alone
        setup(state, "de"); proc = start(state, log, None)
        cli, up, act, mx = await ha(); await cli.disconnect(); stop(proc)
        check(up == [("alexa", "Alexa", ("en",)), ("computer-en-US", "Computer", ("en",)), ("echo-de", "Echo", ("de",))] and act == ["alexa"],
              f"no firmware tree: the board's Alexa and the downloaded sets, as upstream: {up}")
        for lang, zone in (("de", None), ("en", None), (None, "Europe/Berlin home DE DE -")):
            setup(state, lang, zone); mark = len(open(log).read()); proc = start(state, log, alone)
            cli, got, act, _ = await ha(); await cli.disconnect(); stop(proc)
            check(got == up and act == ["alexa"] and "the firmware" not in since(log, mark),
                  f"a firmware with the board's set alone (language {lang}, zone {zone}): exactly that list, not a word in the log: {got}")
        for m in ("echo-de", "computer-en-US"): shutil.rmtree(os.path.join(models, m))

        # ---- no language known: the board's Alexa alone; the log says why the others are not listed
        setup(state); mark = len(open(log).read()); proc = start(state, log, kw)
        cli, got, act, _ = await ha(); await cli.disconnect(); stop(proc)
        check(got == [("alexa", "Alexa", ("en",))] and await logged(log, mark, "none listed for the language spoken: none known yet"),
              f"no language known: Alexa alone, and the log says why: {got}")

        # ---- German spoken
        setup(state, "de"); mark = len(open(log).read()); proc = start(state, log, kw)
        cli, got, act, mx = await ha()
        want_de = [("alexa", "Alexa", ("en",)), ("alexa-de-DE", "Alexa (de-DE)", ("de",)), ("amazon-de-DE", "Amazon", ("de",)),
                   ("computer-de-DE", "Computer", ("de",)), ("echo-de-DE", "Echo", ("de",))]
        check(got == want_de and act == ["alexa"] and mx == 2,
              f"German: the four de-DE sets beside the board's Alexa (id and name as before), no junk, two may listen: {got}")
        check(await logged(log, mark, "wake word: the firmware has model sets for 6 locales; de-DE's (de spoken): alexa-de-DE amazon-de-DE computer-de-DE echo-de-DE"),
              "the log names the locale and the sets (6 locales: de-DE en-CA en-GB en-US fr-FR it-IT; not world, de-de, a file es-ES, a loop en-AU)")
        check('wake word: computer-de-DE "Computer" (de)' in since(log, mark), "... and the scan's own line for each, as for a downloaded set")
        # one in each select: "Wake word" Alexa (de-DE), "Wake word 2" Computer
        mark = len(open(log).read())
        await cli.set_voice_assistant_configuration(["alexa-de-DE", "computer-de-DE"]); await sync(cli)
        cfg = await cli.get_voice_assistant_configuration(5)
        saved = open(os.path.join(state, "wake_word")).read().split()
        check(list(cfg.active_wake_words) == ["alexa-de-DE", "computer-de-DE"] and saved == ["alexa-de-DE", "computer-de-DE"],
              f"Alexa (de-DE) as the wake word, Computer as wake word 2: active and saved: {list(cfg.active_wake_words)}, {saved}")
        await logged(log, mark, 'wake word: second "Computer"')
        lines = since(log, mark)
        check('wake word: "Alexa (de-DE)" and "Computer"' in lines and 'wake word: now "Alexa (de-DE)"' in lines and 'wake word: second "Computer"' in lines,
              "both loaded, each in its slot (the PC's engine loads any file)")
        va = assistant(cli); await sync(cli)
        proc.send_signal(signal.SIGUSR1)                     # the PC's stand-in wake word: the first slot's
        await asyncio.wait_for(va.started.wait(), 5)
        check(va.handle_start.args[1] == "Alexa (de-DE)", f"the run names the firmware's word: {va.handle_start.args}")
        await cli.disconnect(); stop(proc)

        # ---- the picks after a restart, and after one with another language
        proc = start(state, log, kw)
        cli, got, act, _ = await ha(); await cli.disconnect(); stop(proc)
        check(got == want_de and act == ["alexa-de-DE", "computer-de-DE"], f"after a restart: the same list, both still picked: {act}")
        setup(state, "en"); mark = len(open(log).read()); proc = start(state, log, kw)
        cli, got, act, _ = await ha()
        check(got == [("alexa", "Alexa", ("en",)), ("alexa-de-DE", "Alexa (de-DE)", ("de",)), ("amazon-en-US", "Amazon", ("en",)),
                      ("computer-de-DE", "Computer (de-DE)", ("de",)), ("computer-en-US", "Computer (en-US)", ("en",)), ("echo-en-US", "Echo", ("en",))]
              and act == ["alexa-de-DE", "computer-de-DE"],
              f"English spoken now: en-US's sets (the board's Alexa not again), the picks still listed and picked, a name two share with its locale: {got}, {act}")
        check(await logged(log, mark, "wake word: the firmware's computer-de-DE listed: it is picked"), "the log says why a pick of another locale is listed")
        await cli.set_voice_assistant_configuration(["alexa"]); await sync(cli)
        await cli.disconnect(); stop(proc)

        # ---- English in Britain: the zone's country picks en-GB; in Canada en-CA, a link to en-US: never the board's file again
        setup(state, None, "Europe/London home GB GB -"); proc = start(state, log, kw)
        cli, got, act, _ = await ha(); await cli.disconnect(); stop(proc)
        check(got == [("alexa", "Alexa", ("en",)), ("alexa-en-GB", "Alexa (en-GB)", ("en",)), ("computer-en-GB", "Computer", ("en",))] and act == ["alexa"],
              f"Automatic, a zone in Britain: en-GB's sets: {got}")
        setup(state, "en", "America/Toronto home CA CA -"); proc = start(state, log, kw)
        cli, got, act, _ = await ha(); await cli.disconnect(); stop(proc)
        check(got == [("alexa", "Alexa", ("en",)), ("amazon-en-CA", "Amazon", ("en",)), ("computer-en-CA", "Computer", ("en",)), ("echo-en-CA", "Echo", ("en",))],
              f"English in Canada (en-CA a link to en-US): its sets, not the board's Alexa once more: {got}")
        setup(state, "it"); proc = start(state, log, kw)
        cli, got, act, _ = await ha(); await cli.disconnect(); stop(proc)
        readable = os.geteuid() == 0                          # (root reads a folder of mode 000)
        check(got == ([("alexa", "Alexa", ("en",)), ("alexa-it-IT", "Alexa (it-IT)", ("it",))] if readable else [("alexa", "Alexa", ("en",))]),
              f"Italian, its locale's folder unreadable ({'root reads it' if readable else 'not root'}): {got}")

        # ---- a downloaded computer-de-DE: one "Computer", the downloaded one
        a_set(os.path.join(models, "computer-de-DE"), "COMPUTER")
        setup(state, "de"); mark = len(open(log).read()); proc = start(state, log, kw)
        cli, got, act, _ = await ha()
        await cli.set_voice_assistant_configuration(["computer-de-DE"]); await sync(cli)
        await logged(log, mark, 'wake word: now "Computer"')
        check(got == want_de, f"a downloaded computer-de-DE beside the firmware's: listed once, the same id and name: {got}")
        check(await logged(log, mark, "wake word: the firmware's computer-de-DE left out: the one downloaded is listed under that id"),
              "the log says the downloaded one is the id's")
        await cli.disconnect(); stop(proc)

        # ---- the downloaded sets fill the list: the firmware's give way, never more than 16
        shutil.rmtree(os.path.join(models, "computer-de-DE"))
        for i in range(14): a_set(os.path.join(models, f"w{i:02d}-xx-XX"), f"W{i:02d}")
        open(os.path.join(state, "wake_word"), "w").write("alexa\n")
        mark = len(open(log).read()); proc = start(state, log, kw)
        cli, got, act, _ = await ha()
        full = await logged(log, mark, "of the firmware's model sets left out: the list is full")
        await cli.disconnect(); stop(proc)
        ids = [g[0] for g in got]
        check(len(got) == 16 and sum(i.endswith("-de-DE") for i in ids) == 1 and all(f"w{i:02d}-xx-XX" in ids for i in range(14)),
              f"14 downloaded sets: 16 in all, the firmware's give way ({len(got)}, {[i for i in ids if i.endswith('-de-DE')]})")
        check(full, "the log says so")
        proc = None
    finally:
        if proc and proc.poll() is None: stop(proc)
        os.chmod(os.path.join(kw, "it-IT"), stat.S_IRWXU)
        if check.failed: print("     the Echo's log, last lines:\n" + "".join("       " + l for l in open(log, errors="replace").read().splitlines(True)[-40:]))
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    asyncio.run(main())
    print("FAILED" if check.failed else "all good")
    sys.exit(1 if check.failed else 0)
