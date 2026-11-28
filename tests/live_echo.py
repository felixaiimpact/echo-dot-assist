"""What the tests of hassmic Live (tests/fake_live*.py, docs/live.md) share: an Echo (build/hassmic-host) with Live's
settings, the wake words its tests fire through main.c's on_wake (HASSMIC_FAKE_WAKE: live.c reads detections from a
file, a slot and a keyword each, at a capture sample of the test's choosing), Home Assistant beside it (aioesphomeapi
over the keyed link: the voice assistant's audio per run, entities, mute), and the bridge: tests/livelink.py's client
with a reader of its own.

    e = Echo(base_port, config="live=on\\n...", cap=<raw file>)
    e.start(); ha = await e.home_assistant(); b = await Bridge.link(e)
    e.wake(1, "COMPUTER", at=<sample>); w = await b.next(livelink.Wake)"""
import asyncio, base64, math, os, re, signal, struct, subprocess, sys, tempfile, time, types
import numpy as np

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tests"))
import livelink as L
from aioesphomeapi import APIClient

RATE = 16000
LEAD_IN = 800 * 32              # main.c lead_in: the zeros ahead of every run Home Assistant starts at STT


def check(cond, what):
    print(("ok   " if cond else "FAIL ") + what, flush=True)
    if not cond: check.failed = True
    return cond
check.failed = False


async def until(cond, secs=5.0, step=0.02):
    end = time.monotonic() + secs
    while time.monotonic() < end:
        if cond(): return True
        await asyncio.sleep(step)
    return bool(cond())


def write_raw(path, x):
    np.asarray(np.clip(np.round(x), -32768, 32767), dtype="<i2").tofile(path)
    return path


def tone(secs, hz=437.31, amp=1500.0, phase=0.0):
    """a sine whose frames never repeat within the file (no whole number of periods in 20 ms)"""
    n = int(RATE * secs)
    return amp * np.sin(2 * np.pi * hz * np.arange(n) / RATE + phase)


def db(x):
    x = np.asarray(x, dtype=float)
    return 10 * np.log10((x ** 2).mean() / 32768 ** 2 + 1e-12) if len(x) else -200.0


def _tidy():
    """the Echos' folders, once all went well (left for a look where something failed)"""
    if not check.failed:
        import shutil
        for d in Echo.made: shutil.rmtree(d, ignore_errors=True)
__import__("atexit").register(_tidy)
_hook = sys.excepthook
def _excepthook(*a):
    check.failed = True                         # (a test that raised: its folders kept too)
    _hook(*a)
sys.excepthook = _excepthook


class Echo:
    """build/hassmic-host with Live: ports BASE (ESPHome), BASE+1 (page), BASE+2 (Live), BASE+3 (Drop In's audio)"""
    made = []
    def __init__(self, base, config="", cap=None, name="Live Echo", env=None, binary="hassmic-host", args=(), net=None,
                 arb=None, models=("computer-de-DE", "echo-de-DE", "alexa-en-US")):
        self.base, self.name, self.binary, self.args = base, name, binary, list(args)
        self.port, self.web, self.live, self.audio = base, base + 1, base + 2, base + 3
        self.top = tempfile.mkdtemp(prefix="hassmic-live."); Echo.made.append(self.top)
        self.state = os.path.join(self.top, "state"); os.mkdir(self.state)
        self.logpath = os.path.join(self.top, "log")
        self.voip, self.play, self.led = (os.path.join(self.top, f) for f in ("voip.raw", "play.raw", "led"))
        self.fake = os.path.join(self.top, "fake-wake")
        self.api_key = base64.b64encode(os.urandom(32)).decode()
        with open(os.path.join(self.state, "api_key"), "w") as f: f.write(self.api_key + "\n")
        with open(os.path.join(self.state, "config"), "w") as f: f.write("even_volume=off\n" + config)
        for m in models:
            os.makedirs(os.path.join(self.state, "models", m)); open(os.path.join(self.state, "models", m, "pryon.manifest"), "w").close()
        if net:
            with open(os.path.join(self.state, "arbitration"), "w") as f: f.write(f"arbitrate 1\nctr 0\nnet {net}\n")
        self.keys = os.path.join(self.top, "keypad"); os.mkfifo(self.keys)
        self.keypad = os.open(self.keys, os.O_RDWR)
        self.env = dict(os.environ, HASSMIC_STATE=self.state, HASSMIC_PLAY=self.play, HASSMIC_VOIP=self.voip,
                        HASSMIC_MDNS_FILE=os.path.join(self.top, "mdns"), HASSMIC_ARB_ADDR="127.255.255.255",
                        HASSMIC_MODELS=os.path.join(self.state, "models"), HASSMIC_FAKE_LED=self.led, HASSMIC_FAKE_LISTEN="1",
                        HASSMIC_FAKE_WAKE=self.fake, HASSMIC_LIVE_PORT=str(self.live), HASSMIC_TEST_SCORE="500",
                        HASSMIC_FAKE_SOURCE=os.path.join(self.top, "music"))
        self.env.pop("HASSMIC_LIVE_FORCE", None)
        if cap: self.env["HASSMIC_CAP"] = cap
        self.env.update(env or {})
        self.arb = arb
        self.proc = None

    def start(self):
        if self.keypad is None: self.keypad = os.open(self.keys, os.O_RDWR)     # (started again after close)
        args = [f"{ROOT}/build/{self.binary}", "-P", "esphome", "-p", str(self.port), "-n", self.name, "-W", str(self.web),
                "-b", self.keys, "-z", "0", "-o", "0", "-i", str(self.audio)]
        args += ["-a", str(self.arb)] if self.arb else ["-a", "0"]
        self.t0 = time.monotonic()
        self.proc = subprocess.Popen(args + self.args, env=self.env, stderr=open(self.logpath, "a"), start_new_session=True)
        return self

    def wait_up(self, secs=20):
        import socket
        end = time.monotonic() + secs
        while time.monotonic() < end:
            try: socket.create_connection(("127.0.0.1", self.port), 0.2).close(); return True
            except OSError: time.sleep(0.05)
        return False

    def log(self):
        try: return open(self.logpath, errors="replace").read()
        except OSError: return ""
    def logged(self, pattern): return re.search(pattern, self.log()) is not None
    def count(self, pattern): return len(re.findall(pattern, self.log()))
    def mark(self): return len(self.log())
    def since(self, mark): return self.log()[mark:]

    def key(self):
        p = os.path.join(self.state, "live.key")
        return open(p, "rb").read() if os.path.exists(p) else None

    def config(self):
        try: return dict(l.strip().split("=", 1) for l in open(os.path.join(self.state, "config")) if "=" in l and not l.startswith("#"))
        except OSError: return {}

    def wake(self, slot, keyword, at=None, ms=None):
        """a detection for on_wake: at the capture sample AT (its end), else as the capture is now"""
        line = f"{slot} {keyword}" + (f" at {at}" if at is not None else "") + (f" ms {ms}" if ms else "") + "\n"
        tmp = self.fake + ".tmp"
        old = open(self.fake).read() if os.path.exists(self.fake) else ""
        with open(tmp, "w") as f: f.write(old + line)
        os.replace(tmp, self.fake)

    async def clock(self):
        """the capture's clock against ours: the sample it is at, taken from the log (live.c's "clock" line)"""
        n = self.count(r"live: test clock: sample")
        with open(self.fake + ".tmp", "w") as f: f.write("clock\n")
        os.replace(self.fake + ".tmp", self.fake)
        t = time.monotonic()
        await until(lambda: self.count(r"live: test clock: sample") > n, 3)
        at = int(re.findall(r"live: test clock: sample (\d+)", self.log())[-1])
        self.clk = (at, t + 0.025)                  # (its block: about half of 50 ms before the line)
        return at

    def sample_now(self):
        """the capture sample now, by the clock taken (the PC's capture runs at real time)"""
        at, t = self.clk
        return int(at + (time.monotonic() - t) * RATE)

    def press(self): self.proc.send_signal(signal.SIGUSR2)          # the action button
    def keyev(self, code):
        for v in (1, 0): os.write(self.keypad, struct.pack("llHHi", 0, 0, 1, code, v))

    def voip_pcm(self):
        try: return np.fromfile(self.voip, dtype="<i2")
        except (OSError, ValueError): return np.zeros(0, dtype="<i2")

    def state_line(self):
        st = re.findall(r"state: \w+ -> (\w+)", self.log())
        return st[-1] if st else "idle"

    async def home_assistant(self):
        """Home Assistant over the keyed link: entities, states, the voice assistant's runs (their audio, each, and the
        sizes of its messages)"""
        cli = APIClient("127.0.0.1", self.port, None, noise_psk=self.api_key)
        await cli.connect(login=True)
        ents, services = await cli.list_entities_services()
        ha = types.SimpleNamespace(cli=cli, by={x.object_id: x for x in ents}, services=services, states={}, events=[], runs=[],
                                   chunks=[], starts=[], stops=[], phrases=[])
        names = {x.key: x.object_id for x in ents}
        def on_state(s):
            ha.states[s.key] = getattr(s, "state", None)
            if getattr(s, "event_type", None): ha.events.append((names.get(s.key), s.event_type))
        cli.subscribe_states(on_state)
        async def handle_start(conv, flags, settings, phrase):
            ha.runs.append(bytearray()); ha.chunks.append([]); ha.starts.append(time.monotonic()); ha.phrases.append(phrase); return 0
        async def handle_stop(abort): ha.stops.append(abort)
        async def handle_audio(data, *_):
            if ha.runs: ha.runs[-1].extend(data); ha.chunks[-1].append(len(data))
        cli.subscribe_voice_assistant(handle_start=handle_start, handle_stop=handle_stop, handle_audio=handle_audio)
        await asyncio.wait_for(cli.device_info(), 5)
        self.ha = ha
        return ha

    async def words(self, *ids):
        await self.ha.cli.set_voice_assistant_configuration(list(ids))
        await asyncio.wait_for(self.ha.cli.device_info(), 5)

    def close(self):
        if self.proc and self.proc.poll() is None:
            self.proc.send_signal(signal.SIGTERM)
            try: self.proc.wait(5)
            except subprocess.TimeoutExpired: self.proc.kill(); self.proc.wait()
        try: os.close(self.keypad)
        except (OSError, TypeError): pass
        self.keypad = None

    def tail(self, n=60):
        return "".join("       " + l for l in self.log().splitlines(True)[-n:])


class Bridge:
    """The bridge's end of the link (livelink's client) with a reader: every message the Echo sent, in order"""
    def __init__(self, link):
        self.link, self.msgs, self.new = link, [], asyncio.Event()
        self.closed = False
        self.reading = True
        self.task = asyncio.get_running_loop().create_task(self._read())

    @classmethod
    async def link(cls, e, key=None, name="test bridge", timeout=5.0, hello=None, rcvbuf=None):
        """linked with E's key (or KEY), our HELLO (or HELLO); RCVBUF: a socket that buffers that little (a bridge
        that stops reading backs the Echo's side up at once)"""
        hello = hello or L.Hello(name=name, model="stand-in", software="fake_live")
        if not rcvbuf:
            return cls(await L.connect("127.0.0.1", e.live, key or e.key(), hello, timeout=timeout))
        import socket as so
        s = so.socket(); s.setsockopt(so.SOL_SOCKET, so.SO_RCVBUF, rcvbuf); s.connect(("127.0.0.1", e.live)); s.setblocking(False)
        reader, writer = await asyncio.open_connection(sock=s, limit=rcvbuf)
        return cls(await asyncio.wait_for(L._client(reader, writer, key or e.key(), hello, None), timeout))

    async def _read(self):
        try:
            while True:
                while not self.reading: await asyncio.sleep(0.02)
                m = await self.link.recv()
                self.msgs.append((time.monotonic(), m)); self.new.set()
        except (ConnectionError, L.ProtocolError, asyncio.CancelledError):
            self.closed = True; self.new.set()

    def of(self, t, since=0): return [m for _, m in self.msgs[since:] if isinstance(m, t)]
    def mark(self): return len(self.msgs)

    async def next(self, t, pred=lambda m: True, since=None, secs=5.0):
        start = self.mark() if since is None else since
        end = time.monotonic() + secs
        while True:
            for _, m in self.msgs[start:]:
                if isinstance(m, t) and pred(m): return m
            if self.closed or time.monotonic() > end: return None
            self.new.clear()
            try: await asyncio.wait_for(self.new.wait(), max(0.01, end - time.monotonic()))
            except asyncio.TimeoutError: pass

    async def send(self, m): await self.link.send(m)

    async def speak(self, session_frames, fill=False, amp=8000, start=0, pace=True, seqs=None):
        """SPK frames START.. (or SEQS): a tone, or FILL silence, at 20 ms each (pace) or at once"""
        t0 = time.monotonic()
        for k, seq in enumerate(seqs if seqs is not None else range(start, start + session_frames)):
            pcm = bytes(L.PCM_BYTES) if fill else L.tone(seq, amp)
            await self.link.send(L.Spk(seq, L.SPK_FILL if fill else 0, pcm))
            if pace: await asyncio.sleep(max(0.0, t0 + (k + 1) * 0.02 - time.monotonic()))

    async def close(self):
        self.link.close("test done"); self.task.cancel()
        try: await self.task
        except (asyncio.CancelledError, Exception): pass


class Speaker:
    """SPK at the bridge's pace (20 ms a frame, SPK_LEAD ahead at most) while the test does other things: a tone while
    talking is set, FILL otherwise"""
    all = []
    def __init__(self, b, amp=8000, frame=None):
        self.b, self.amp, self.talking, self.seq, self.stop_ = b, amp, True, 0, False
        Speaker.all.append(self); self.where = "".join(__import__("traceback").format_stack(limit=4)[:-1])
        self.frame = frame
        self.task = asyncio.get_running_loop().create_task(self._run())

    async def _run(self):
        t0 = time.monotonic()
        try:
            while not self.stop_:
                if self.frame: pcm, flags = self.frame(self.seq), 0
                elif self.talking: pcm, flags = L.tone(self.seq, self.amp), 0
                else: pcm, flags = bytes(L.PCM_BYTES), L.SPK_FILL
                await self.b.link.send(L.Spk(self.seq, flags, pcm))
                self.seq += 1
                await asyncio.sleep(max(0.0, t0 + self.seq * 0.02 - time.monotonic()))
        except (ConnectionError, L.ProtocolError):
            pass

    async def stop(self):
        self.stop_ = True
        try: await self.task
        except Exception: pass


def mic_pcm(msgs):
    """the MIC frames' PCM in order of their numbers, numbers and flags"""
    ms = sorted((m for m in (x[1] if isinstance(x, tuple) else x for x in msgs) if isinstance(m, L.Mic)), key=lambda m: m.seq)
    return [m.seq for m in ms], [m.flags for m in ms], np.frombuffer(b"".join(m.pcm for m in ms), dtype="<i2") if ms else np.zeros(0, "<i2")
