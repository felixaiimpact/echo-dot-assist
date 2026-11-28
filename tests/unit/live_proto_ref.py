"""The Live link in C (src/hassmic/live_proto.c, through build/live_proto_peer) against the Python reference
(tests/livelink.py), and the reference's two ends against each other:

  1. both codecs on the same plaintexts: every vector, each cut, changed and lengthened, and random messages; both
     must say the same (refused, unknown, or the same bytes written again);
  2. the text rule on every one- and two-byte string and the three- and four-byte ones that matter; the two text
     cleaners on 30 000 texts and limits; the framing layer and the reference's Echo end on 2 000 connections'
     bytes (LIVE_REF_LINKS), right and wrong ones; the fuzz targets' corpora where LIVE_REF_CORPUS names them;
  3. the C framing layer as the Echo, the reference's client as the bridge, over TCP: another key, a whole session's
     messages both ways, types skipped, a later version's fields, garbage after the handshake, a frame too long, a
     client that is not one of ours;
  4. the stand-in Echo (livelink.StandInEcho) against the reference's client: sessions started, accepted, ended by
     either side, fallbacks, timeouts, stalls, START, stale messages, a bridge replaced, keepalive, handshake limits.

Usage: live_proto_ref.py build/live_proto_peer [--corpus <decode corpus>:<text corpus>]"""
import asyncio
import os
import random
import re
import subprocess
import sys
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
import livelink as L  # noqa: E402

PEER = sys.argv[1] if len(sys.argv) > 1 else "build/live_proto_peer"
VECTORS = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "live_vectors", "messages.txt")
rng = random.Random(20261127)
fails = 0


def check(cond, what):
    global fails
    if not cond:
        fails += 1
        print("FAIL", what, flush=True)


def py_says(b):
    try:
        m = L.decode(b)
    except L.ProtocolError:
        return "bad"
    if isinstance(m, L.Unknown):
        return f"unknown {m.type}"
    return "ok " + L.encode(m).hex()


def run_peer(mode, lines):
    out = subprocess.run([PEER, mode], input="".join(lines), capture_output=True, text=True, timeout=600)
    if out.returncode:
        sys.exit(f"{PEER} {mode} failed ({out.returncode}): {out.stderr[-2000:]}")
    return out.stdout.splitlines()


def hexline(b):
    return (b.hex() if b else "-") + "\n"


# ---------------------------------------------------------------- 1. the codecs

def codecs():
    vecs = []
    for line in open(VECTORS):
        if line.startswith("#") or not line.strip():
            continue
        f = line.split()
        vecs.append((f[0], bytes.fromhex(f[-1]) if f[-1] != "-" else b""))
    inputs = [b for _, b in vecs]
    for kind, b in vecs:
        if kind != "ok":
            continue
        inputs += [b[:k] for k in range(len(b))]                            # every cut
        for k in range(len(b)):                                             # every byte changed, three ways and one at random
            for x in (0x01, 0x80, 0xFF, rng.randrange(1, 256)):
                c = bytearray(b); c[k] ^= x; inputs.append(bytes(c))
        for _ in range(3):
            inputs.append(b + bytes(rng.randrange(256) for _ in range(rng.randrange(1, 9))))
    types = [t.value for t in L.T] + [0, 5, 0x13, 0x25, 0x7F, 0xFF]
    for i in range(30000):
        n = rng.randrange(0, 1100 if i % 10 == 0 else 120)
        b = bytearray(rng.randrange(256) for _ in range(n))
        if n and rng.randrange(8):
            b[0] = rng.choice(types)
        if n > 13 and rng.randrange(2):
            b[rng.randrange(14)] = rng.randrange(40)
        inputs.append(bytes(b))
    got = run_peer("codec", [hexline(b) for b in inputs])
    check(len(got) == len(inputs), f"codec: {len(got)} answers to {len(inputs)} messages")
    differ = [(b, g, py_says(b)) for b, g in zip(inputs, got) if g != py_says(b)]
    for b, g, p in differ[:10]:
        print(f"  {b.hex()[:120]}: C {g[:60]}, Python {p[:60]}")
    check(not differ, f"codec: C and Python differ on {len(differ)} of {len(inputs)} messages")
    print(f"codecs: C and Python agree on {len(inputs)} messages "
          f"({sum(1 for _, g, _ in [(0, x, 0) for x in got] if g.startswith('ok'))} well-formed)", flush=True)


# ---------------------------------------------------------------- 2. the text rule

# The code points at and beside each range the text rule refuses beyond the controls (live_proto.c invisible()): every
# one of them and its neighbours, so that a bound off by one shows in both directions
EDGES = sorted({c + d for lo, hi in [(0x061C, 0x061C), (0x200B, 0x200F), (0x2028, 0x2029), (0x202A, 0x202E), (0x2066, 0x2069),
                                     (0xFEFF, 0xFEFF), (0xE0000, 0xE007F), (0xFDD0, 0xFDEF)]
                + [(p << 16 | 0xFFFE, p << 16 | 0xFFFF) for p in range(17)]
                for c in (lo, hi) for d in (-1, 0, 1) if 0 <= c + d < 0x110000 and not 0xD800 <= c + d < 0xE000})


def texts():
    cands = [b""] + [bytes([a]) for a in range(256)] + [bytes([a, b]) for a in range(256) for b in range(256)]
    edge = [0x00, 0x7F, 0x80, 0x8F, 0x90, 0x9F, 0xA0, 0xBF, 0xC0, 0xFF]
    cands += [bytes([a, b, c]) for a in range(0xE0, 0x100) for b in range(256) for c in edge]
    cands += [bytes([a, b, c, d]) for a in range(0xF0, 0xF8) for b in range(256) for c in (0x80, 0xBF, 0x7F) for d in (0x80, 0xBF, 0xC0)]
    for _ in range(20000):
        s = "".join(chr(rng.choice((rng.randrange(0x20, 0x7F), rng.randrange(0x7F, 0xD800), rng.randrange(0xE000, 0x110000),
                                    rng.choice(EDGES))))
                    for _ in range(rng.randrange(1, 6)))
        cands.append(s.encode("utf-8", "surrogatepass"))
    cands += [chr(c).encode() for c in EDGES] + [b"a" + chr(c).encode() + b"z" for c in EDGES]
    got = run_peer("text", [hexline(b) for b in cands])
    py = ["1" if L.text_ok(b) is not None else "0" for b in cands]
    differ = [(b, g, p) for b, g, p in zip(cands, got, py) if g != p]
    for b, g, p in differ[:10]:
        print(f"  {b.hex()}: C {g}, Python {p}")
    check(len(got) == len(cands) and not differ, f"text: C and Python differ on {len(differ)} of {len(cands)} strings")
    print(f"texts: C and Python agree on {len(cands)} byte strings ({py.count('1')} allowed)", flush=True)


def corpora(spec):
    """Both codecs and both text rules on what the fuzz targets kept (make unit-livefuzz; LIVE_REF_CORPUS=<dir of
    build/livefuzz-decode-corpus>:<dir of build/livefuzz-text-corpus>): each plaintext, every cut of it and every
    byte changed; each text and every prefix of it"""
    dec, _, txt = spec.partition(":")
    inputs, texts_in = [], []
    for name in sorted(os.listdir(dec)) if dec else []:
        b = open(os.path.join(dec, name), "rb").read()[:L.PLAIN_MAX]
        inputs.append(b)
        inputs += [b[:k] for k in range(min(len(b), 700))]
        for k in range(min(len(b), 700)):
            c = bytearray(b); c[k] ^= rng.choice((0x01, 0x80, 0xFF)); inputs.append(bytes(c))
    for name in sorted(os.listdir(txt)) if txt else []:
        b = open(os.path.join(txt, name), "rb").read()[1:1024]
        texts_in += [b[:k] for k in range(len(b) + 1)]
    if inputs:
        got = run_peer("codec", [hexline(b) for b in inputs])
        differ = [(b, g, py_says(b)) for b, g in zip(inputs, got) if g != py_says(b)]
        for b, g, p in differ[:10]:
            print(f"  {b.hex()[:120]}: C {g[:60]}, Python {p[:60]}")
        check(len(got) == len(inputs) and not differ, f"corpus: C and Python differ on {len(differ)} of {len(inputs)} messages")
        print(f"corpus: C and Python agree on {len(inputs)} messages from {dec}", flush=True)
    if texts_in:
        got = run_peer("text", [hexline(b) for b in texts_in])
        py = ["1" if L.text_ok(b) is not None else "0" for b in texts_in]
        differ = [(b, g, p) for b, g, p in zip(texts_in, got, py) if g != p]
        for b, g, p in differ[:10]:
            print(f"  {b.hex()}: C {g}, Python {p}")
        check(len(got) == len(texts_in) and not differ, f"corpus: the text rules differ on {len(differ)} of {len(texts_in)}")
        print(f"corpus: C and Python agree on {len(texts_in)} texts from {txt} ({py.count('1')} allowed)", flush=True)


def cleaners():
    """livelink.clean_text and live_text_clean on the same texts (without NUL, which ends a C string, and without lone
    surrogates, which only a Python string can hold): the same bytes for every limit, cut or not"""
    pools = [range(0x20, 0x7F), range(0x00, 0x20), range(0x7F, 0xA0), range(0xA0, 0x800), range(0x800, 0xD800),
             range(0xE000, 0x10000), range(0x10000, 0x110000), EDGES]
    cases = []
    for i in range(30000):
        s = "".join(chr(rng.choice(rng.choice(pools))) for _ in range(rng.randrange(0, 40 if i % 5 else 300)))
        s = s.replace("\0", "")
        cases.append((s, rng.randrange(0, 100 if i % 7 else 1000)))
    got = run_peer("clean", [f"{n + 1} {(s.encode() or b'').hex() or '-'}\n" for s, n in cases])
    py = [L.clean_text(s, n).encode().hex() or "-" for s, n in cases]
    differ = [(s, n, g, p) for (s, n), g, p in zip(cases, got, py) if g != p]
    for s, n, g, p in differ[:10]:
        print(f"  {s!r} into {n}: C {g}, Python {p}")
    check(len(got) == len(cases) and not differ, f"clean: C and Python differ on {len(differ)} of {len(cases)} texts")
    print(f"cleaning: C and Python agree on {len(cases)} texts and limits", flush=True)


# ---------------------------------------------------------------- the framing layer against the reference's, on the same bytes

class _Writer:
    """an asyncio writer that keeps what is written"""
    def __init__(self):
        self.out = bytearray()

    def write(self, b):
        self.out += b

    async def drain(self):
        pass

    def close(self):
        pass

    def get_extra_info(self, key):
        return None

    async def wait_closed(self):
        pass


STREAM_HELLO = L.Hello(1, 1, L.Role.ECHO, L.CAP_START | L.CAP_CAPTION, 3000, 600, "peer-echo", "pc", "live_proto_peer")


async def py_echo(psk, e, data):
    """what livelink's Echo end (accept(), Link.recv()) makes of a connection's bytes, in live_proto_peer stream's
    lines (a skip without its type: recv() only counts them)"""
    r = asyncio.StreamReader()
    r.feed_data(data)
    r.feed_eof()
    w = _Writer()
    lines = []
    try:
        link = await L.accept(r, w, psk, STREAM_HELLO, ephemeral=e)
    except L.Refused:
        return ["refused"]
    except L.ProtocolError:
        return [f"send {bytes(w.out).hex()}", "close"] if w.out else ["close"]
    except ConnectionError:
        return [f"send {bytes(w.out).hex()}"] if w.out else []
    lines += [f"send {bytes(w.out).hex()}", "msg " + L.encode(link.peer).hex()]
    while True:
        before = link.skipped
        try:
            m = await link.recv()
        except L.ProtocolError:
            lines += ["skip"] * (link.skipped - before) + ["close"]
            break
        except ConnectionError:
            lines += ["skip"] * (link.skipped - before)
            break
        lines += ["skip"] * (link.skipped - before) + ["msg " + L.encode(m).hex()]
    return lines


def bridge_stream(psk, e_echo, e_bridge, pool):
    """one connection's bytes as a bridge (right or wrong) may send them: message 1 (of the key, another key, junk),
    the first message (the bridge's HELLO, or one that is not), then messages of POOL sealed, and now and then a frame
    of no key, a length no frame has, a replay, a frame lost on the way, the end in the middle of a frame"""
    out = bytearray()
    first = rng.randrange(20)
    if first == 0:
        return bytes(rng.randrange(256) for _ in range(rng.randrange(0, 80)))
    if first == 1:
        return L.Channel(os.urandom(32), True).first()
    if first == 2:
        return rng.choice([b"\x00\x30" + os.urandom(48), b"\x00\x2f" + os.urandom(47), b"\x00\x00", b"\xff\xff"])
    ch = L.Channel(psk, True, e_bridge)
    m1 = ch.first()
    ch.finish(L.Channel(psk, False, e_echo).answer(m1[2:])[2:])
    out += m1
    hello = L.Hello(1, 1, L.Role.BRIDGE, 0, 0, 1800, "live-bridge", "gpt-live-1.1", "live_proto_ref")
    k = rng.randrange(10)
    if k == 0:
        pt = rng.choice(pool)
    elif k == 1:
        pt = L.encode(L.Hello(rng.randrange(4), rng.randrange(4), rng.randrange(4), 0, 0, 0, "", "", ""))
    elif k == 2:
        pt = L.encode(hello) + bytes(rng.randrange(256) for _ in range(rng.randrange(1, 9)))
    else:
        pt = L.encode(hello)
    frames = [pt] + [rng.choice(pool) for _ in range(rng.randrange(0, 12))]
    last = None
    for pt in frames:
        r = rng.randrange(40)
        if r == 0:
            out += L._frame(bytes(rng.randrange(256) for _ in range(rng.randrange(17, 80))))      # no key's
        elif r == 1:
            out += rng.choice([b"\x00\x00", b"\x00\x10", b"\x10\x01", b"\xff\xff"])                # no frame's length
        elif r == 2 and last:
            out += last                                                                      # replayed
        elif r == 3:
            ch.n.encrypt(b"x")                                                               # lost on the way
        f = L._frame(ch.n.encrypt(bytes(pt)))
        out += f
        last = f
    if rng.randrange(8) == 0:
        out = out[:rng.randrange(len(out) + 1)]                                              # cut short
    return bytes(out)


def links(n):
    """the C framing layer (live_proto_peer stream) and livelink's Echo end on the same N connections' bytes: the
    same answer, the same messages, skips and end, byte for byte"""
    psk, e_echo, e_bridge = os.urandom(32), os.urandom(32), os.urandom(32)
    pool = []
    for line in open(VECTORS):
        if line.startswith("#") or not line.strip():
            continue
        f = line.split()
        b = bytes.fromhex(f[-1]) if f[-1] != "-" else b""
        pool.append(b)
        for _ in range(3):                                                  # changed, cut, lengthened
            if b:
                c = bytearray(b); c[rng.randrange(len(c))] ^= 1 << rng.randrange(8); pool.append(bytes(c))
                pool.append(b[:rng.randrange(len(b))])
            pool.append(b + bytes(rng.randrange(256) for _ in range(rng.randrange(1, 5))))
    pool += [bytes([t]) + bytes(rng.randrange(256) for _ in range(rng.randrange(0, 30))) for t in range(256)]
    pool.append(bytes([0x7F]) + bytes(L.PLAIN_MAX - 1))                      # the largest frame
    streams = [bridge_stream(psk, e_echo, e_bridge, pool) for _ in range(n)]
    lines = []
    for b in streams:
        lines.append("new\n")
        at = 0
        while at < len(b):
            k = rng.randrange(1, 3000)
            lines.append(b[at:at + k].hex() + "\n")
            at += k
        lines.append("end\n")
    out = subprocess.run([PEER, "stream", psk.hex(), e_echo.hex()], input="".join(lines), capture_output=True, text=True, timeout=1200)
    if out.returncode:
        sys.exit(f"{PEER} stream failed ({out.returncode}): {out.stderr[-2000:]}")
    got, cur = [], []
    for line in out.stdout.splitlines():
        if line == "end":
            got.append(cur)
            cur = []
        else:
            cur.append("skip" if line.startswith("skip ") else line)

    async def all_py():
        return [await py_echo(psk, e_echo, b) for b in streams]
    py = asyncio.run(all_py())
    differ = [(b, g, p) for b, g, p in zip(streams, got, py) if g != p]
    for b, g, p in differ[:5]:
        print(f"  {b.hex()[:160]}...: C {[x[:40] for x in g]}, Python {[x[:40] for x in p]}")
    check(len(got) == n and not differ, f"links: C and Python differ on {len(differ)} of {n} connections")
    print(f"links: C and Python agree on {n} connections ({sum(1 for g in got if any(x.startswith('msg') for x in g))} with messages, "
          f"{sum(g.count('skip') for g in got)} skips, {sum(1 for g in got if g and g[-1] == 'close')} closed, "
          f"{sum(1 for g in got if g == ['refused'])} refused)", flush=True)


# ---------------------------------------------------------------- 3. the C framing layer serving the Python client

BRIDGE = L.Hello(L.VERSION, L.MIN_VERSION, L.Role.BRIDGE, 0, 0, 1800, "live-bridge", "gpt-live-1.1", "live_proto_ref")


async def cross():
    psk = os.urandom(32)
    proc = await asyncio.create_subprocess_exec(PEER, "serve", psk.hex(), "5", stdout=asyncio.subprocess.PIPE)
    port = int((await proc.stdout.readline()).split()[1])

    async def said(want):
        line = (await asyncio.wait_for(proc.stdout.readline(), 10)).decode().rstrip("\n")
        check(line == want, f"cross: the C Echo said {line!r}, not {want!r}")

    async def recv(link, cls):
        m = await asyncio.wait_for(link.recv(), 5)
        check(isinstance(m, cls), f"cross: {m!r} where {cls.__name__} was due")
        return m

    # 0: another key: the empty frame, then the end
    wrong = bytearray(psk); wrong[0] ^= 1
    try:
        await L.connect("127.0.0.1", port, bytes(wrong), BRIDGE)
        check(False, "cross: another key got in")
    except L.Refused:
        pass
    await said("c0 close handshake refused: not the Echo's key")

    # 1: a session's messages both ways
    link = await L.connect("127.0.0.1", port, psk, BRIDGE)
    check(link.peer == L.Hello(1, 1, L.Role.ECHO, L.CAP_START | L.CAP_CAPTION, 3000, 600, "peer-echo", "pc", "live_proto_peer")
          and link.version == 1, f"cross: the Echo's HELLO {link.peer}")
    await said("c1 handshake")
    await said("c1 hello live-bridge|gpt-live-1.1|live_proto_ref v1 caps 0")
    w = await recv(link, L.Wake)
    check(w == L.Wake(1, L.Origin.WAKE, 0, L.U8_NONE, 40, 1200, -3100, "alexa"), f"cross: {w}")
    for i in range(3):
        m = await recv(link, L.Mic)
        check(m.seq == i and m.flags == 0 and m.pcm == bytes((7 * k + i) & 0xFF for k in range(L.PCM_BYTES)), f"cross: MIC {i}")
    await link.send(L.Accept(1))
    await said("c1 accept 1")
    s = await recv(link, L.Stats)
    check(s == L.Stats(1000, -2400, -1900, -3200, 4, 22, 0, 53, 0, 3, 2, 1, 0), f"cross: {s}")
    await link.send(L.StateMsg(L.State.SPEAKING))
    await said("c1 state 3")
    text = "Grüß dich! \U0001f31e"
    await link.send(L.Caption(L.Speaker.ASSISTANT, L.CAPTION_FINAL, text))
    await said(f"c1 caption 2 1 {text}")
    for k in range(5):
        pcm = L.tone(k)
        await link.send(L.Spk(k, 0, pcm))
        m = await recv(link, L.Mic)
        check(m.seq == 3 + k and m.flags == L.MIC_FAR and m.pcm == pcm, f"cross: SPK {k} not back as MIC {3 + k}")
    await link.send_raw(L.encode(L.Wake(9)))                                  # the Echo's own type: skipped
    await said("c1 skip 0x10")
    await link.send_raw(b"\x7f" + bytes(50))                                  # a later version's type
    await said("c1 skip 0x7f")
    await link.send_raw(L.encode(L.Caption(L.Speaker.USER, 0, "later")) + b"\x01\x02")     # a later version's field
    await said("c1 caption 1 0 later")
    await link.send(L.Ping(9))
    p = await recv(link, L.Pong)
    check(p.token == 9, f"cross: {p}")
    await said("c1 ping 9")
    await link.send(L.Start())
    await said("c1 start")
    e = await recv(link, L.End)
    check(e == L.End(0, L.Reason.BUSY, "a session runs"), f"cross: {e}")
    await link.send(L.End(1, L.Reason.BYE, "bye now"))
    await said("c1 end 1 bye bye now")
    ping = await recv(link, L.Ping)                                           # answered by recv() itself
    check(ping.token == 0x5A5A, f"cross: {ping}")
    await said("c1 pong 23130")
    await said("c1 done")
    try:
        await asyncio.wait_for(link.recv(), 5)
        check(False, "cross: the link stayed open")
    except ConnectionError:
        pass

    # 2: garbage after the handshake: closed, nothing sent
    link = await L.connect("127.0.0.1", port, psk, BRIDGE)
    await said("c2 handshake")
    await said("c2 hello live-bridge|gpt-live-1.1|live_proto_ref v1 caps 0")
    await recv(link, L.Wake)
    link.writer.write(b"\x00\x20" + os.urandom(32))
    await said("c2 close a frame that does not authenticate")

    # 3: a frame longer than any
    link = await L.connect("127.0.0.1", port, psk, BRIDGE)
    await said("c3 handshake")
    await said("c3 hello live-bridge|gpt-live-1.1|live_proto_ref v1 caps 0")
    link.writer.write(b"\xff\xff")
    await said("c3 close a frame of a length no message has")

    # 4: no client of ours: the empty frame
    r, w = await asyncio.open_connection("127.0.0.1", port)
    w.write(b"GET / HTTP/1.1\r\n\r\n")
    check(await asyncio.wait_for(r.read(), 5) == b"\0\0", "cross: an HTTP request not answered with the empty frame")
    w.close()
    await said("c4 close handshake refused: not a Live link client")
    check(await asyncio.wait_for(proc.wait(), 10) == 0, "cross: the C Echo did not end well")
    print("cross: the C framing layer served the Python client: refusals, a session's messages, skips, garbage", flush=True)


# ---------------------------------------------------------------- 4. the stand-in Echo against the client

async def until(cond, timeout=3.0):
    t = time.monotonic() + timeout
    while not cond():
        if time.monotonic() > t:
            return False
        await asyncio.sleep(0.01)
    return True


async def next_msg(link, timeout=3.0, skip=(L.Mic, L.Ping, L.Pong, L.Stats)):
    """the next message that is not of SKIP's types (audio and keepalive go on meanwhile)"""
    t = time.monotonic() + timeout
    while True:
        m = await asyncio.wait_for(link.recv(), max(0.01, t - time.monotonic()))
        if not isinstance(m, skip):
            return m


async def quiet(link, secs):
    """read (answering PINGs) for SECS: the messages that came"""
    got, t = [], time.monotonic() + secs
    while (left := t - time.monotonic()) > 0:
        try:
            got.append(await asyncio.wait_for(link.recv(), left))
        except asyncio.TimeoutError:
            break
    return got


async def standin():
    psk = os.urandom(32)
    echo = await L.StandInEcho(psk, caps=L.CAP_CAPTION | L.CAP_START, accept_ms=600, loss_s=0.4, stats_s=0.2,
                               handshake_s=1.0, keepalive_s=0.3, dead_s=1.0).start()
    try:
        link = await L.connect("127.0.0.1", echo.port, psk, BRIDGE)
        await echo.wait_bridge()
        check(link.peer.role == L.Role.ECHO and link.peer.accept_ms == 600 and link.peer.caps == L.CAP_CAPTION | L.CAP_START,
              f"standin: {link.peer}")

        # a session: WAKE, the backlog at once, then 20 ms frames; ACCEPT; SPK, STATE, CAPTION; STATS; the bridge's END
        backlog = b"".join(L.tone(k) for k in range(10))
        t0 = time.monotonic()
        s = await echo.wake(backlog=backlog, audio=L.tone(10) * 2)
        w = await next_msg(link)
        check(isinstance(w, L.Wake) and w.session == 1 and w.phrase == "alexa" and w.origin == L.Origin.WAKE, f"standin: {w}")
        mics = [await asyncio.wait_for(link.recv(), 1) for _ in range(10)]
        check(all(isinstance(m, L.Mic) and m.seq == k and m.pcm == L.tone(k) for k, m in enumerate(mics)) and
              time.monotonic() - t0 < 0.15, f"standin: the backlog came in {time.monotonic() - t0:.3f} s")
        paced = [m for m in await quiet(link, 0.2) if isinstance(m, L.Mic)]
        check(5 <= len(paced) <= 12 and paced[0].seq == 10, f"standin: {len(paced)} frames paced in 0.2 s")
        await link.send(L.Accept(1))
        check(await until(lambda: s.state == "live"), "standin: ACCEPT did not make it live")
        await link.send(L.StateMsg(L.State.SPEAKING))
        await link.send(L.Caption(L.Speaker.ASSISTANT, L.CAPTION_FINAL, "hello"))
        await link.send(L.StateMsg(77))                                       # unknown: ignored
        got, t1 = [], time.monotonic()
        for k in range(30):                                                   # 0.6 s of SPK at its pace
            await link.send(L.Spk(k, L.SPK_FILL if k % 2 else 0, L.tone(k)))
            got += await quiet(link, t1 + (k + 1) * L.FRAME_S - time.monotonic())
        check(await until(lambda: len(s.spk) == 30) and [q for q, _, _ in s.spk] == list(range(30)), f"standin: {len(s.spk)} SPK kept")
        check(s.states == [L.State.SPEAKING] and s.captions == [(L.Speaker.ASSISTANT, L.CAPTION_FINAL, "hello")],
              f"standin: {s.states} {s.captions}")
        check(sum(isinstance(m, L.Stats) for m in got) >= 2, "standin: STATS every 0.2 s")
        check(any(isinstance(m, L.Mic) and m.flags & L.MIC_FAR for m in got), "standin: MIC_FAR while audio plays")
        await link.send(L.End(1, L.Reason.BYE, ""))
        check(await until(lambda: s.state == "ended"), "standin: the bridge's END did not end it")
        check(s.outcome == "ended" and s.end_by == "bridge" and s.end_reason == L.Reason.BYE, f"standin: {s.outcome} {s.end_by}")
        await quiet(link, 0.1)                                                # what was on its way
        check(not [m for m in await quiet(link, 0.2) if isinstance(m, (L.Mic, L.Stats))], "standin: MIC or STATS after END")

        # the bridge's END while starting: Home Assistant gets it (fallback)
        s = await echo.wake()
        m = await next_msg(link)
        check(isinstance(m, L.Wake) and m.session == 2, f"standin: {m}")
        await link.send(L.End(2, L.Reason.FALLBACK, "no key"))
        check(await until(lambda: s.state == "ended") and s.outcome == "fallback" and s.end_detail == "no key", f"standin: {s.outcome}")

        # no ACCEPT in time: END TIMEOUT, a fallback; the late ACCEPT ignored
        s = await echo.wake()
        m = await next_msg(link)
        check(isinstance(m, L.Wake) and m.session == 3, f"standin: {m}")
        m = await next_msg(link, 2)
        check(m == L.End(3, L.Reason.TIMEOUT, "") and s.outcome == "fallback" and 0.55 < time.monotonic() - s.t_wake < 1.5,
              f"standin: the ACCEPT deadline {m}")
        await link.send(L.Accept(3))
        check(await until(lambda: any(isinstance(x, L.Accept) for x in echo.ignored)), "standin: a late ACCEPT not ignored")

        # live, then no SPK: END LINK after loss_s, its detail the time
        s = await echo.wake()
        m = await next_msg(link)
        await link.send(L.Accept(m.session))
        m = await next_msg(link, 2)
        check(isinstance(m, L.End) and (m.session, m.reason) == (s.id, L.Reason.LINK) and re.fullmatch(r"no audio from the bridge for 0\.[45] s", m.detail)
              and s.end_by == "echo", f"standin: stall {m}")

        # the Echo ends (the button); a stale END and ACCEPT ignored
        s = await echo.wake(origin=L.Origin.BUTTON, slot=L.U8_NONE, phrase="")
        m = await next_msg(link)
        check(m.origin == L.Origin.BUTTON and m.slot == L.U8_NONE, f"standin: {m}")
        await link.send(L.Accept(m.session))
        check(await until(lambda: s.state == "live"), "standin: live")
        await link.send(L.End(99, L.Reason.BYE, ""))
        await link.send(L.Accept(99))
        check(await until(lambda: any(e.session == 99 for e in echo.ends_ignored)), "standin: a stale END")
        await echo.end(L.Reason.BUTTON)
        m = await next_msg(link)
        check(m == L.End(s.id, L.Reason.BUTTON, "") and s.state == "ended" and s.outcome == "ended", f"standin: {m}")

        # START: a session of the bridge's; again during it: BUSY; its END is no fallback
        await link.send(L.Start())
        m = await next_msg(link)
        check(isinstance(m, L.Wake) and m.origin == L.Origin.BRIDGE, f"standin: START {m}")
        await link.send(L.Start())
        m = await next_msg(link)
        check(m == L.End(0, L.Reason.BUSY, "a session runs"), f"standin: {m}")
        await link.send(L.End(echo.session.id, L.Reason.IDLE, ""))
        check(await until(lambda: echo.session.state == "ended") and echo.session.outcome == "ended", "standin: START's END")

        # keepalive: nothing else going, the Echo PINGs (and hears the PONGs recv() sends); with a shorter time of
        # its own the bridge PINGs, and its PONGs keep the Echo's own PINGs back (sending counts, whatever it is)
        pongs0 = len(echo.pongs)
        got = await quiet(link, 1.0)
        check(sum(isinstance(m, L.Ping) for m in got) >= 2 and len(echo.pongs) >= pongs0 + 2 and not link.closed,
              f"standin: the Echo's keepalive {[type(m).__name__ for m in got]}")
        link.keepalive_s = 0.12
        ka = asyncio.create_task(link.run_keepalive())
        got = await quiet(link, 1.0)
        ka.cancel()
        check(sum(isinstance(m, L.Pong) for m in got) >= 4 and not link.closed, f"standin: the bridge's keepalive {[type(m).__name__ for m in got]}")

        # another key: refused
        try:
            await L.connect("127.0.0.1", echo.port, os.urandom(32), BRIDGE)
            check(False, "standin: another key got in")
        except L.Refused:
            pass

        # a session, then a connection in its handshake (dropped for a newer one), then a newer bridge: it replaces
        # this link, whose session ends
        s = await echo.wake()
        m = await next_msg(link)
        await link.send(L.Accept(m.session))
        old = echo.server.link
        lr, lw = await asyncio.open_connection("127.0.0.1", echo.port)
        await asyncio.sleep(0.05)
        link2 = await L.connect("127.0.0.1", echo.port, psk, BRIDGE)
        check(await asyncio.wait_for(lr.read(), 2) == b"", "standin: the older pending connection was not dropped")
        lw.close()
        check(await until(lambda: echo.server.link is not None and echo.server.link is not old), "standin: the newer link")
        try:
            while True:
                await asyncio.wait_for(link.recv(), 2)
        except ConnectionError:
            pass
        check(link.closed, "standin: the replaced link still open")
        check(await until(lambda: s.state == "ended") and s.end_reason == L.Reason.LINK and s.end_by == "link",
              f"standin: the old link's session {s.state} {s.end_reason}")

        # the new link counts its own sessions
        await echo.wake()
        m = await next_msg(link2)
        check(isinstance(m, L.Wake) and m.session == 1, f"standin: numbers per link {m}")
        await link2.send(L.End(1, L.Reason.FALLBACK, ""))

        # a bridge that goes silent (reads nothing, answers no PING): the Echo closes after dead_s
        t = time.monotonic()
        check(await until(lambda: echo.server.link is None, 3) and 0.9 < time.monotonic() - t < 2.5,
              f"standin: a silent bridge kept ({time.monotonic() - t:.2f} s)")

        # a first message that is not HELLO (a type of no version, which would be skipped later): closed
        refused = echo.server.refused
        r, w = await asyncio.open_connection("127.0.0.1", echo.port)
        ch = L.Channel(psk, True)
        w.write(ch.first())
        ch.finish(await r.readexactly(int.from_bytes(await r.readexactly(2), "big")))
        w.write(ch.seal_plain(b"\x7f"))
        await asyncio.wait_for(r.read(), 3)                                    # the Echo's HELLO, then the end
        check(echo.server.refused == refused + 1 and echo.server.link is None, "standin: a first message not HELLO")
        w.close()

        # a connection that never finishes its handshake: dropped after handshake_s
        r, w = await asyncio.open_connection("127.0.0.1", echo.port)
        t = time.monotonic()
        check(await asyncio.wait_for(r.read(), 3) == b"" and 0.8 < time.monotonic() - t < 2.5, "standin: the handshake limit")
        w.close()
    finally:
        await echo.close()
    print("standin: sessions, fallbacks, deadlines, stalls, START, stale messages, replacement, keepalive", flush=True)


def cleaning():
    check(L.clean_text("a\nb\tc\x7f\x85", 64) == "a b c  ", "clean_text: controls")
    check(L.clean_text("x\ud800y", 64) == "x?y", "clean_text: a lone surrogate")
    check(L.clean_text("\u00e4" * 10, 5) == "\u00e4\u00e4", "clean_text: cut at a character's end")
    # the cut right after a character of two, three or four bytes keeps it (it fits); one cut short goes whole
    for s, n, want in (("a\u00e9b", 3, "a\u00e9"), ("a\u20acb", 4, "a\u20ac"), ("\U0001f600x", 4, "\U0001f600"), ("ab\U0001f600c", 6, "ab\U0001f600"),
                       ("a\u20acb", 3, "a"), ("\U0001f600x", 3, ""), ("\u00e9\u00e9", 3, "\u00e9")):
        check(L.clean_text(s, n) == want, f"clean_text({s!r}, {n}): {L.clean_text(s, n)!r}, not {want!r}")
    check(L.clean_text("ab\u00e4\u00e4", 5, tail=True) == "b\u00e4\u00e4", "clean_text: the tail")
    check(L.clean_text("\u00e4\u00e4\u00e4", 5, tail=True) == "\u00e4\u00e4", "clean_text: the tail at a character's start")
    long = "word " * 400
    c = L.clean_text(long, L.CAPTION_MAX, tail=True)
    check(len(c.encode()) <= L.CAPTION_MAX and long.endswith(c) and L.decode(L.encode(L.Caption(2, 0, c))).text == c,
          "clean_text: a caption's tail fits")
    for bad in ("ab", "", "A" * 44, "00" * 32):
        try:
            L.parse_key(bad)
            check(False, f"parse_key took {bad!r}")
        except ValueError:
            pass
    k = os.urandom(32)
    import base64
    check(L.parse_key(base64.b64encode(k).decode()) == k and L.parse_key(k.hex()) == k, "parse_key")
    print("texts cleaned, keys parsed", flush=True)


def main():
    if "--corpus" in sys.argv:                         # make unit-livefuzz: the fuzz targets' corpora alone
        corpora(sys.argv[sys.argv.index("--corpus") + 1])
        if fails:
            sys.exit(f"live_proto_ref: {fails} failed")
        print("live_proto_ref: corpora ok")
        return
    cleaning()
    codecs()
    texts()
    cleaners()
    links(int(os.environ.get("LIVE_REF_LINKS", "2000")))
    if os.environ.get("LIVE_REF_CORPUS"):
        corpora(os.environ["LIVE_REF_CORPUS"])
    asyncio.run(cross())
    asyncio.run(standin())
    if fails:
        sys.exit(f"live_proto_ref: {fails} failed")
    print("live_proto_ref: ok")


if __name__ == "__main__":
    main()
