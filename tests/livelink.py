"""The hassmic Live link (docs/live.md "Link protocol"): its messages, frames and Noise handshake, and both ends.

Layers, each usable alone:
  * encode(msg) / decode(plaintext): one message <-> its plaintext (type byte + little-endian fields), the same rules
    as src/hassmic/live_proto.c (tests/live_vectors holds both to the same bytes);
  * Channel: the Noise NNpsk0 side of one connection without I/O: the handshake, then frames sealed and opened;
  * Link, connect(), accept(): an established link over asyncio streams (the bridge is the client, the Echo the
    server), HELLO exchanged and checked, PING answered, the keepalive;
  * Server and StandInEcho: an Echo's side as the protocol has it (one bridge at a time, sessions, its timers), for
    testing a bridge without an Echo.

Standard library plus noiseprotocol (which brings the cryptography package).  It imports nothing else of this tree,
so it can be copied into the bridge as it is."""
import asyncio
import base64
import binascii
import ipaddress
import re
import socket
import struct
import time
import warnings
from dataclasses import dataclass, field
from enum import IntEnum
from typing import ClassVar

from noise.connection import Keypair, NoiseConnection

PORT = 28934
VERSION = 1                     # the newest version this side speaks
MIN_VERSION = 1                 # the oldest
NOISE_NAME = b"Noise_NNpsk0_25519_ChaChaPoly_SHA256"
PROLOGUE = b"hassmic-live-link"
TAG = 16
HS_LEN = 48                     # either handshake message: an ephemeral key and the tag of no payload
FRAME_MAX = 4096                # a frame's body after the handshake, tag included
FRAME_MIN = 1 + TAG
PLAIN_MAX = FRAME_MAX - TAG
RATE = 16000
SAMPLES = 320
PCM_BYTES = 640
FRAME_S = 0.020

HANDSHAKE_S = 5.0               # accept() to the bridge's HELLO (and the bridge's own limit for the Echo's)
KEEPALIVE_S = 5.0               # nothing sent for this long: PING
DEAD_S = 15.0                   # nothing received for this long: the link is closed
ACCEPT_MS = 3000                # WAKE to ACCEPT, the Echo's default
ACCEPT_MIN_MS, ACCEPT_MAX_MS = 500, 10000
STALL_S = 1.0                   # LIVE: no SPK (Echo) or MIC (bridge) for this long: a stall, concealed and counted
LOSS_S = 5.0                    # ... for this long: the session ends (LINK); home Wi-Fi stalls 1-3 s
STATS_S = 1.0
BACKLOG_MAX = 150               # MIC frames the Echo sends at once, from seq 0 (100 ms before the wake word's begin)
SPK_LEAD = 5                    # SPK frames the bridge may send ahead of its 20 ms clock
SPK_LATE_MAX = 3                # SPK frames past their time: one later than this is not sent (the bridge's own stall), a gap
TAKE_S = 6.0                    # what waits for the peer did not move for this long: the link is aborted (both ends)
MIC_FILL_MAX = 25               # MIC numbers missing: the bridge fills at most this many with silence, skips the rest
ACCEPT_MARGIN_MS = 300          # the bridge decides between ACCEPT and END(fallback) by the Echo's accept_ms less this

NAME_MAX, MODEL_MAX, SOFTWARE_MAX, PHRASE_MAX, DETAIL_MAX, CAPTION_MAX = 64, 32, 64, 64, 128, 960
U8_NONE = 0xFF
DB_NONE = -32768


class T(IntEnum):
    HELLO = 0x01; PING = 0x02; PONG = 0x03; END = 0x04
    WAKE = 0x10; MIC = 0x11; STATS = 0x12
    START = 0x20; ACCEPT = 0x21; SPK = 0x22; STATE = 0x23; CAPTION = 0x24


class Role(IntEnum):
    ECHO = 1; BRIDGE = 2


CAP_START = 1 << 0              # the Echo acts on START
CAP_CAPTION = 1 << 1            # the Echo shows CAPTION


class Origin(IntEnum):          # unknown values: take as WAKE
    WAKE = 1; BUTTON = 2; BRIDGE = 3


MIC_FAR = 1 << 0
MIC_DOUBLE_TALK = 1 << 1
SPK_FILL = 1 << 0
CAPTION_FINAL = 1 << 0
STATS_DUCKING = 1 << 0


class State(IntEnum):           # unknown values: the message is ignored
    LISTENING = 1; THINKING = 2; SPEAKING = 3


class Speaker(IntEnum):         # CAPTION's role; unknown values: the message is ignored
    USER = 1; ASSISTANT = 2


class Reason(IntEnum):          # unknown values: take as NONE
    NONE = 0; IDLE = 1; BYE = 2; BUTTON = 3; STOP_WORD = 4; MUTED = 5; CAP = 6; LINK = 7; FALLBACK = 8; ERROR = 9
    WAKE_OTHER = 10; TIMEOUT = 11; BUSY = 12; PROVIDER = 13; SHUTDOWN = 14


def reason_name(r):
    try:
        return Reason(r).name.lower()
    except ValueError:
        return "none"


class ProtocolError(Exception):
    """The peer broke the protocol (or we were about to): the link is closed"""


class Refused(ProtocolError):
    """The handshake was refused: the Echo's answer was the empty frame (not its key), or a client sent no handshake
    of ours"""


# ---------------------------------------------------------------- text

_CONTROL = re.compile("[\x00-\x1f\x7f-\x9f]")
# What changes a text unseen (live_proto.c invisible()): the line and paragraph separators, the Bidi_Control
# characters, the zero-width ones and the byte order mark, the tag characters, the 66 noncharacters
_INVISIBLE = re.compile("[؜​-‏  ‪-‮⁦-⁩﻿\U000e0000-\U000e007f"
                        "﷐-﷯" + "".join(chr(p << 16 | 0xFFFE) + chr(p << 16 | 0xFFFF) for p in range(17)) + "]")


def text_ok(b):
    """bytes -> str when allowed in a text field (strict UTF-8, no C0/DEL/C1 controls, none of the unseen characters
    of _INVISIBLE), else None"""
    try:
        s = bytes(b).decode("utf-8")
    except UnicodeDecodeError:
        return None
    return None if _CONTROL.search(s) or _INVISIBLE.search(s) else s


def clean_text(s, limit, tail=False):
    """s made allowed for a text field of LIMIT bytes: controls become spaces, the unseen characters are dropped, what
    cannot be UTF-8 '?', cut at a character's end; TAIL keeps the end (a caption's newest words) rather than the
    start"""
    s = _INVISIBLE.sub("", _CONTROL.sub(" ", s).encode("utf-8", "replace").decode("utf-8"))
    b = s.encode("utf-8")
    if len(b) <= limit:
        return s
    if tail:
        b = b[len(b) - limit:]
        while b and (b[0] & 0xC0) == 0x80:
            b = b[1:]
    else:
        b = b[:limit]           # s is UTF-8: only its last character can be cut short, which "ignore" drops whole
    return b.decode("utf-8", "ignore")


# ---------------------------------------------------------------- messages

# A field: (name, kind, limit).  Kinds: B H I (unsigned 8/16/32), h (signed 16), s8/s16 (text, length in 1 or 2
# bytes, limit in bytes), pcm (PCM_BYTES).  Little-endian throughout.
_INT = {"B": (1, 0, 0xFF), "H": (2, 0, 0xFFFF), "I": (4, 0, 0xFFFFFFFF), "h": (2, -0x8000, 0x7FFF)}


@dataclass
class _Msg:
    TYPE: ClassVar[int] = 0
    FIELDS: ClassVar[tuple] = ()


@dataclass
class Hello(_Msg):
    TYPE: ClassVar[int] = T.HELLO
    FIELDS: ClassVar[tuple] = (("version", "B", 0), ("min_version", "B", 0), ("role", "B", 0), ("caps", "I", 0),
                               ("accept_ms", "H", 0), ("max_session_s", "H", 0), ("name", "s8", NAME_MAX),
                               ("model", "s8", MODEL_MAX), ("software", "s8", SOFTWARE_MAX))
    version: int = VERSION
    min_version: int = MIN_VERSION
    role: int = Role.BRIDGE
    caps: int = 0
    accept_ms: int = 0
    max_session_s: int = 0
    name: str = ""
    model: str = ""
    software: str = ""


@dataclass
class Ping(_Msg):
    TYPE: ClassVar[int] = T.PING
    FIELDS: ClassVar[tuple] = (("token", "I", 0),)
    token: int = 0


@dataclass
class Pong(_Msg):
    TYPE: ClassVar[int] = T.PONG
    FIELDS: ClassVar[tuple] = (("token", "I", 0),)
    token: int = 0


@dataclass
class End(_Msg):
    TYPE: ClassVar[int] = T.END
    FIELDS: ClassVar[tuple] = (("session", "I", 0), ("reason", "B", 0), ("detail", "s8", DETAIL_MAX))
    session: int = 0
    reason: int = Reason.NONE
    detail: str = ""


@dataclass
class Wake(_Msg):
    TYPE: ClassVar[int] = T.WAKE
    FIELDS: ClassVar[tuple] = (("session", "I", 0), ("origin", "B", 0), ("slot", "B", 0), ("whispered", "B", 0),
                               ("volume", "B", 0), ("score", "h", 0), ("level", "h", 0), ("phrase", "s8", PHRASE_MAX))
    session: int = 0
    origin: int = Origin.WAKE
    slot: int = U8_NONE
    whispered: int = U8_NONE
    volume: int = U8_NONE
    score: int = DB_NONE
    level: int = DB_NONE
    phrase: str = ""


@dataclass
class Mic(_Msg):
    TYPE: ClassVar[int] = T.MIC
    FIELDS: ClassVar[tuple] = (("seq", "I", 0), ("flags", "B", 0), ("pcm", "pcm", PCM_BYTES))
    seq: int = 0
    flags: int = 0
    pcm: bytes = bytes(PCM_BYTES)


@dataclass
class Spk(_Msg):
    TYPE: ClassVar[int] = T.SPK
    FIELDS: ClassVar[tuple] = (("seq", "I", 0), ("flags", "B", 0), ("pcm", "pcm", PCM_BYTES))
    seq: int = 0
    flags: int = 0
    pcm: bytes = bytes(PCM_BYTES)


@dataclass
class Stats(_Msg):
    TYPE: ClassVar[int] = T.STATS
    FIELDS: ClassVar[tuple] = (("t_ms", "I", 0), ("mic_db", "h", 0), ("spk_db", "h", 0), ("echo_db", "h", 0),
                               ("jb_depth", "H", 0), ("gap_max_ms", "H", 0), ("flags", "B", 0),
                               ("mic_sent", "I", 0), ("mic_dropped", "I", 0), ("spk_rx", "I", 0),
                               ("spk_played", "I", 0), ("spk_lost", "I", 0), ("spk_late", "I", 0))
    t_ms: int = 0
    mic_db: int = DB_NONE
    spk_db: int = DB_NONE
    echo_db: int = DB_NONE
    jb_depth: int = 0
    gap_max_ms: int = 0
    flags: int = 0
    mic_sent: int = 0
    mic_dropped: int = 0
    spk_rx: int = 0
    spk_played: int = 0
    spk_lost: int = 0
    spk_late: int = 0


@dataclass
class Start(_Msg):
    TYPE: ClassVar[int] = T.START


@dataclass
class Accept(_Msg):
    TYPE: ClassVar[int] = T.ACCEPT
    FIELDS: ClassVar[tuple] = (("session", "I", 0),)
    session: int = 0


@dataclass
class StateMsg(_Msg):
    TYPE: ClassVar[int] = T.STATE
    FIELDS: ClassVar[tuple] = (("state", "B", 0),)
    state: int = State.LISTENING


@dataclass
class Caption(_Msg):
    TYPE: ClassVar[int] = T.CAPTION
    FIELDS: ClassVar[tuple] = (("role", "B", 0), ("flags", "B", 0), ("text", "s16", CAPTION_MAX))
    role: int = Speaker.ASSISTANT
    flags: int = 0
    text: str = ""


@dataclass
class Unknown:
    """A type this version does not have: skipped by a receiver"""
    type: int
    body: bytes = b""


MESSAGES = {c.TYPE: c for c in (Hello, Ping, Pong, End, Wake, Mic, Stats, Start, Accept, Spk, StateMsg, Caption)}
# what each side takes from the other (its own role as the key); anything else is skipped unread
TAKES = {Role.ECHO: {T.HELLO, T.PING, T.PONG, T.END, T.START, T.ACCEPT, T.SPK, T.STATE, T.CAPTION},
         Role.BRIDGE: {T.HELLO, T.PING, T.PONG, T.END, T.WAKE, T.MIC, T.STATS}}


def encode(msg):
    """message -> plaintext.  ProtocolError for a value its field cannot hold or a text that is not allowed"""
    out = bytearray([msg.TYPE])
    for name, kind, limit in msg.FIELDS:
        v = getattr(msg, name)
        if kind in _INT:
            size, lo, hi = _INT[kind]
            if not isinstance(v, int) or not lo <= v <= hi:
                raise ProtocolError(f"{type(msg).__name__}.{name}: {v!r} does not fit")
            out += int(v).to_bytes(size, "little", signed=kind == "h")
        elif kind == "pcm":
            if not isinstance(v, (bytes, bytearray)) or len(v) != PCM_BYTES:
                raise ProtocolError(f"{type(msg).__name__}.pcm: {PCM_BYTES} bytes, not {len(v)}")
            out += v
        else:
            try:
                b = v.encode("utf-8")
            except (AttributeError, UnicodeEncodeError):
                raise ProtocolError(f"{type(msg).__name__}.{name}: not a text")
            if len(b) > limit or text_ok(b) is None:
                raise ProtocolError(f"{type(msg).__name__}.{name}: over {limit} bytes or not allowed")
            out += len(b).to_bytes(1 if kind == "s8" else 2, "little") + b
    return bytes(out)


def decode(data):
    """plaintext -> message (Unknown for a type this version does not have).  ProtocolError: too short, a length
    past the end or over its limit, a text not allowed.  Bytes after the known fields are a later version's: ignored"""
    data = bytes(data)
    if not data:
        raise ProtocolError("an empty message")
    cls = MESSAGES.get(data[0])
    if cls is None:
        return Unknown(data[0], data[1:])
    at, vals = 1, {}
    for name, kind, limit in cls.FIELDS:
        if kind in _INT:
            size = _INT[kind][0]
            if at + size > len(data):
                raise ProtocolError(f"{cls.__name__} cut short")
            vals[name] = int.from_bytes(data[at:at + size], "little", signed=kind == "h")
            at += size
        elif kind == "pcm":
            if at + PCM_BYTES > len(data):
                raise ProtocolError(f"{cls.__name__} cut short")
            vals[name] = data[at:at + PCM_BYTES]
            at += PCM_BYTES
        else:
            w = 1 if kind == "s8" else 2
            if at + w > len(data):
                raise ProtocolError(f"{cls.__name__} cut short")
            n = int.from_bytes(data[at:at + w], "little")
            at += w
            if n > limit or at + n > len(data):
                raise ProtocolError(f"{cls.__name__}.{name}: {n} bytes")
            s = text_ok(data[at:at + n])
            if s is None:
                raise ProtocolError(f"{cls.__name__}.{name}: not allowed")
            vals[name] = s
            at += n
    return cls(**vals)


# ---------------------------------------------------------------- Noise, without I/O

def _frame(body):
    return len(body).to_bytes(2, "big") + bytes(body)


def parse_key(text):
    """The key as the Echo's settings page shows it (standard base64 of 32 bytes), or 64 hex digits"""
    t = text.strip()
    try:
        k = bytes.fromhex(t) if len(t) == 64 else base64.b64decode(t, validate=True)
    except (ValueError, binascii.Error):
        raise ValueError("not a Live key: 32 bytes as base64 (44 characters) or hex")
    if len(k) != 32:
        raise ValueError("not a Live key: 32 bytes as base64 (44 characters) or hex")
    if not any(k):
        raise ValueError("the all-zero key opens no Live link")
    return k


class Channel:
    """The Noise side of one connection.  The initiator (the bridge): first() -> frame of message 1, finish(body of
    message 2).  The responder (the Echo): answer(body of message 1) -> frame of message 2 (Refused: not our key).
    Then seal() / open().  EPHEMERAL fixes the ephemeral private key (test vectors only)."""

    def __init__(self, psk, initiator, ephemeral=None):
        if len(psk) != 32:
            raise ValueError("a 32-byte key")
        self.no_key = not any(psk)
        self.n = NoiseConnection.from_name(NOISE_NAME)
        self.n.set_psks(psk=bytes(psk))
        self.n.set_prologue(PROLOGUE)
        if initiator:
            self.n.set_as_initiator()
        else:
            self.n.set_as_responder()
        with warnings.catch_warnings():
            if ephemeral is not None:               # noiseprotocol warns, rightly; only test vectors do it
                warnings.simplefilter("ignore", UserWarning)
                self.n.set_keypair_from_private_bytes(Keypair.EPHEMERAL, bytes(ephemeral))
            self.n.start_handshake()

    def first(self):
        return _frame(self.n.write_message())

    def finish(self, body):
        if len(body) == 0:
            raise Refused("the Echo refused the key")
        if len(body) != HS_LEN:
            raise ProtocolError(f"a handshake answer of {len(body)} bytes")
        try:
            self.n.read_message(bytes(body))
        except Exception as e:                              # noqa: BLE001 - any failure: not the Echo we know
            raise ProtocolError(f"the handshake's answer does not authenticate ({e.__class__.__name__})")

    def answer(self, body):
        if self.no_key or len(body) != HS_LEN:
            raise Refused("no handshake of ours")
        try:
            self.n.read_message(bytes(body))
        except Exception:                                   # noqa: BLE001
            raise Refused("not our key")
        return _frame(self.n.write_message())

    def seal_plain(self, plaintext):
        if not 1 <= len(plaintext) <= PLAIN_MAX:
            raise ProtocolError(f"a message of {len(plaintext)} bytes")
        try:
            return _frame(self.n.encrypt(bytes(plaintext)))
        except Exception as e:                              # noqa: BLE001 - the nonce used up
            raise ProtocolError(f"cannot seal ({e})")

    def seal(self, msg):
        return self.seal_plain(encode(msg))

    def open(self, body):
        try:
            return self.n.decrypt(bytes(body))
        except Exception:                                   # noqa: BLE001
            raise ProtocolError("a frame that does not authenticate")


def check_hello(h, peer_role):
    """The peer's HELLO: its role, and a version both speak.  The version spoken"""
    if not isinstance(h, Hello):
        raise ProtocolError(f"the first message is {type(h).__name__}, not HELLO")
    if h.role != peer_role:
        raise ProtocolError(f"the peer's HELLO says role {h.role}")
    if h.min_version > h.version or h.min_version > VERSION or h.version < MIN_VERSION:
        raise ProtocolError(f"no version both speak (peer {h.min_version}..{h.version}, ours {MIN_VERSION}..{VERSION})")
    return min(h.version, VERSION)


# ---------------------------------------------------------------- the link over asyncio

async def _read_frame(reader, lo, hi):
    h = await reader.readexactly(2)
    n = int.from_bytes(h, "big")
    if not lo <= n <= hi:
        raise ProtocolError(f"a frame of {n} bytes")
    return await reader.readexactly(n) if n else b""


def _nodelay(writer):
    s = writer.get_extra_info("socket")
    if s is not None and s.family in (socket.AF_INET, socket.AF_INET6):
        s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)


class Link:
    """One established link, either end.  recv() returns the messages of the types this side takes (skipping the
    rest, counted in .skipped) and answers PING itself; it may be cancelled (asyncio.wait_for) at any point without
    losing a byte: a frame whose length was read waits for its body in the next call.  send() seals and writes.
    .peer is the peer's HELLO, .version the version spoken.  run_keepalive() (a task of the caller's) sends PING when
    nothing went out for KEEPALIVE_S and closes the link when nothing came for DEAD_S.  One task reads; any task may
    send (asyncio runs one at a time, and seal-and-write is not interrupted)."""
    keepalive_s = KEEPALIVE_S
    dead_s = DEAD_S

    def __init__(self, reader, writer, channel, role):
        self.reader, self.writer, self.ch, self.role = reader, writer, channel, role
        self.peer = None
        self.version = None
        self.skipped = 0
        self.auto_pong = True
        self.closed = False
        self.why = None
        now = time.monotonic()
        self.last_rx = self.last_tx = now
        self._ping = 0
        self._need = None                       # the length of a frame whose body has not come yet

    async def send(self, msg):
        self.write(self.ch.seal(msg))
        await self.writer.drain()

    def send_nowait(self, msg):
        self.write(self.ch.seal(msg))

    async def send_raw(self, plaintext):
        """a plaintext as it is, sealed (tests: types and fields of a later version)"""
        self.write(self.ch.seal_plain(plaintext))
        await self.writer.drain()

    def write(self, data):
        if self.closed:
            raise ConnectionError(self.why or "link closed")
        self.writer.write(data)
        self.last_tx = time.monotonic()

    async def recv(self):
        while True:
            try:
                if self._need is None:
                    n = int.from_bytes(await self.reader.readexactly(2), "big")   # readexactly: all or nothing
                    if not FRAME_MIN <= n <= FRAME_MAX:
                        raise ProtocolError(f"a frame of {n} bytes")
                    self._need = n
                body = await self.reader.readexactly(self._need)
                self._need = None
            except (asyncio.IncompleteReadError, ConnectionError) as e:
                self.close(f"connection lost ({e.__class__.__name__})")
                raise ConnectionError(self.why)
            except ProtocolError as e:
                self.close(str(e))
                raise
            self.last_rx = time.monotonic()
            try:
                pt = self.ch.open(body)
                if not pt:
                    raise ProtocolError("an empty message")
                if self.peer is None and pt[0] != T.HELLO:
                    raise ProtocolError("the first message is not HELLO")
                if pt[0] not in TAKES[self.role]:
                    self.skipped += 1
                    continue
                msg = decode(pt)
                if self.peer is not None and isinstance(msg, Hello):
                    raise ProtocolError("a second HELLO")
            except ProtocolError as e:
                self.close(str(e))
                raise
            if isinstance(msg, Ping) and self.auto_pong:
                await self.send(Pong(msg.token))
            return msg

    async def run_keepalive(self):
        try:
            while not self.closed:
                await asyncio.sleep(min(self.keepalive_s, self.dead_s) / 5)
                now = time.monotonic()
                if now - self.last_rx >= self.dead_s:
                    self.close(f"nothing received for {self.dead_s:g} s")
                    return
                if now - self.last_tx >= self.keepalive_s:
                    self._ping = (self._ping + 1) & 0xFFFFFFFF
                    await self.send(Ping(self._ping))
        except (ConnectionError, ProtocolError):
            return

    def close(self, why="closed"):
        if not self.closed:
            self.closed, self.why = True, why
            self.writer.close()

    async def wait_closed(self):
        try:
            await self.writer.wait_closed()
        except (ConnectionError, OSError):
            pass


async def connect(host, port, psk, hello, *, timeout=HANDSHAKE_S, ephemeral=None):
    """The bridge's end: connect, handshake, HELLO both ways.  Refused: the Echo has another key"""
    reader, writer = await asyncio.wait_for(asyncio.open_connection(host, port), timeout)
    try:
        return await asyncio.wait_for(_client(reader, writer, psk, hello, ephemeral), timeout)
    except BaseException:
        writer.close()
        raise


async def _client(reader, writer, psk, hello, ephemeral):
    _nodelay(writer)
    ch = Channel(psk, True, ephemeral)
    writer.write(ch.first())
    try:
        ch.finish(await _read_frame(reader, 0, FRAME_MAX))
    except asyncio.IncompleteReadError:
        raise ConnectionError("the Echo closed the connection during the handshake")
    link = Link(reader, writer, ch, Role.BRIDGE)
    await link.send(hello)
    peer = await link.recv()
    link.version = check_hello(peer, Role.ECHO)
    link.peer = peer
    return link


async def accept(reader, writer, psk, hello, *, timeout=HANDSHAKE_S, ephemeral=None):
    """The Echo's end of a connection just accepted: the handshake (a refusal answered with the empty frame), our
    HELLO with its answer, the bridge's HELLO within TIMEOUT"""
    try:
        return await asyncio.wait_for(_server(reader, writer, psk, hello, ephemeral), timeout)
    except BaseException:
        writer.close()
        raise


async def _server(reader, writer, psk, hello, ephemeral):
    _nodelay(writer)
    ch = Channel(psk, False, ephemeral)
    try:
        n = int.from_bytes(await reader.readexactly(2), "big")
        if n != HS_LEN:
            raise Refused("no handshake of ours")
        answer = ch.answer(await reader.readexactly(n))
    except Refused:
        writer.write(b"\0\0")
        await writer.drain()
        raise
    except asyncio.IncompleteReadError:
        raise ConnectionError("the client went during the handshake")
    link = Link(reader, writer, ch, Role.ECHO)
    writer.write(answer)
    await link.send(hello)
    peer = await link.recv()
    link.version = check_hello(peer, Role.BRIDGE)
    link.peer = peer
    return link


class Server:
    """The Echo's listener as the protocol has it: one established link; a connection whose handshake and HELLO went
    through replaces it (the bridge restarted), one still in its handshake is dropped for a newer one, and nobody
    gets in without the key.  on_link(link) runs as a task per established link; the server closes it when it is
    replaced.  port=0: any free port (.port says which)."""

    def __init__(self, psk, hello, on_link, *, host="127.0.0.1", port=PORT, handshake_s=HANDSHAKE_S):
        self.psk, self.hello, self.on_link, self.host, self.port_asked = psk, hello, on_link, host, port
        self.handshake_s = handshake_s
        self.link = None
        self.refused = 0
        self._pending = None
        self._task = None
        self._srv = None

    async def start(self):
        self._srv = await asyncio.start_server(self._conn, self.host, self.port_asked)
        self.port = self._srv.sockets[0].getsockname()[1]
        return self

    async def _conn(self, reader, writer):
        peer = writer.get_extra_info("peername")
        try:
            a = ipaddress.ip_address(peer[0])
            local = a.is_private or a.is_link_local or a.is_loopback
        except (TypeError, ValueError, IndexError):
            local = False
        if not local:                                       # the Echo talks to its own network only
            self.refused += 1
            writer.close()
            return
        me = asyncio.current_task()
        if self._pending is not None and not self._pending.done():
            self._pending.cancel()                          # the newer one waiting for its handshake wins
        self._pending = me
        try:
            link = await accept(reader, writer, self.psk, self.hello, timeout=self.handshake_s)
        except asyncio.CancelledError:
            writer.close()
            return
        except (ProtocolError, ConnectionError, asyncio.TimeoutError, OSError):
            self.refused += 1
            return
        finally:
            if self._pending is me:
                self._pending = None
        old, oldtask = self.link, self._task
        self.link = link
        if old is not None:
            old.close("replaced by a newer link")
        if oldtask is not None:
            oldtask.cancel()
        self._task = asyncio.current_task()
        try:
            await self.on_link(link)
        finally:
            link.close(link.why or "done")
            if self.link is link:
                self.link = None

    async def close(self):
        if self.link is not None:
            self.link.close("server closed")
        if self._srv is not None:
            self._srv.close()
            await self._srv.wait_closed()


# ---------------------------------------------------------------- a stand-in Echo

_STATES = {int(x) for x in State}
_SPEAKERS = {int(x) for x in Speaker}


def tone(seq, amp=3000, hz=440.0):
    """20 ms of a sine wave, frame SEQ of a continuous tone: test audio"""
    import math
    return b"".join(struct.pack("<h", int(amp * math.sin(2 * math.pi * hz * (seq * SAMPLES + i) / RATE)))
                    for i in range(SAMPLES))


@dataclass
class Session:
    """One session as the stand-in Echo saw it"""
    id: int
    origin: int
    state: str = "starting"                     # starting, live, ended
    outcome: str = ""                           # live, fallback (Home Assistant would get the request), ended
    end_reason: int | None = None
    end_by: str = ""                            # echo, bridge, link
    end_detail: str = ""
    mic_sent: int = 0
    spk: list = field(default_factory=list)     # (seq, flags, pcm)
    states: list = field(default_factory=list)
    captions: list = field(default_factory=list)
    stats_sent: int = 0
    t_wake: float = 0.0
    link: object = None                         # the link it ran on
    t_accept: float | None = None
    spk_at: float | None = None
    ended: asyncio.Event = field(default_factory=asyncio.Event)
    accepted: asyncio.Event = field(default_factory=asyncio.Event)


class StandInEcho:
    """An Echo's side of the link for tests of a bridge (docs/live.md "Link protocol"): Server's rules for
    connections; sessions with WAKE (wake()) or, with CAP_START in caps, the bridge's START; the microphone (the
    backlog at once, then one frame every 20 ms: AUDIO, then silence); ACCEPT within accept_ms or END TIMEOUT and a
    fallback; SPK, STATE, CAPTION kept on the Session; STATS every second while live; END from either side; a
    session's end when SPK stops for loss_s or max_session_s passes.  Plays nothing."""

    def __init__(self, psk, *, host="127.0.0.1", port=0, caps=CAP_CAPTION, accept_ms=ACCEPT_MS, max_session_s=0,
                 loss_s=LOSS_S, stats_s=STATS_S, handshake_s=HANDSHAKE_S, keepalive_s=KEEPALIVE_S, dead_s=DEAD_S,
                 name="stand-in-echo", model="pc", software="livelink"):
        self.hello = Hello(VERSION, MIN_VERSION, Role.ECHO, caps, accept_ms, max_session_s, name, model, software)
        self.server = Server(psk, self.hello, self._serve, host=host, port=port, handshake_s=handshake_s)
        self.loss_s, self.stats_s, self.keepalive_s, self.dead_s = loss_s, stats_s, keepalive_s, dead_s
        self.link = None
        self.session = None
        self.sessions = []
        self.pongs = []
        self.ends_ignored = []                  # END for a session that is not the current one, or session 0
        self.ignored = []                       # messages not expected in the state they came in
        self._next = 0
        self._linked = asyncio.Event()
        self._tasks = set()

    async def start(self):
        await self.server.start()
        self.port = self.server.port
        return self

    async def close(self):
        if self.session is not None and self.session.state != "ended":
            await self._end(self.session, Reason.SHUTDOWN, "echo", send=True)
        for t in list(self._tasks):
            t.cancel()
        await self.server.close()

    async def wait_bridge(self, timeout=5.0):
        await asyncio.wait_for(self._linked.wait(), timeout)
        return self.link

    async def _serve(self, link):
        link.keepalive_s, link.dead_s = self.keepalive_s, self.dead_s
        self.link = link
        self._next = 0                          # session numbers are per link, from 1
        self._linked.set()
        ka = asyncio.create_task(link.run_keepalive())
        try:
            while True:
                try:
                    msg = await link.recv()
                except (ConnectionError, ProtocolError):
                    break
                await self._on(msg)
        finally:
            ka.cancel()
            s = self.session
            if s is not None and s.state != "ended" and s.link is link:
                await self._end(s, Reason.LINK, "link", send=False)
            if self.link is link:
                self.link = None
                self._linked.clear()

    async def _send(self, msg):
        if self.link is not None and not self.link.closed:
            try:
                await self.link.send(msg)
            except (ConnectionError, ProtocolError):
                pass

    def _spawn(self, coro):
        t = asyncio.create_task(coro)
        self._tasks.add(t)
        t.add_done_callback(self._tasks.discard)
        return t

    async def _on(self, m):
        s = self.session
        cur = s is not None and s.state != "ended"
        if isinstance(m, Pong):
            self.pongs.append(m.token)
        elif isinstance(m, Start):
            if not self.hello.caps & CAP_START:
                await self._send(End(0, Reason.ERROR, "START is not taken here"))
            elif cur:
                await self._send(End(0, Reason.BUSY, "a session runs"))
            else:
                await self.wake(origin=Origin.BRIDGE, slot=U8_NONE, phrase="")
        elif isinstance(m, Accept):
            if cur and s.state == "starting" and m.session == s.id:
                s.state, s.outcome, s.t_accept, s.spk_at = "live", "live", time.monotonic(), time.monotonic()
                s.accepted.set()
                self._spawn(self._live_timers(s))
            else:
                self.ignored.append(m)
        elif isinstance(m, End):
            if cur and m.session == s.id:
                await self._end(s, m.reason, "bridge", send=False, detail=m.detail)
            else:
                self.ends_ignored.append(m)
        elif isinstance(m, (Spk, StateMsg, Caption)):
            if not (cur and s.state == "live"):
                self.ignored.append(m)
            elif isinstance(m, Spk):
                s.spk.append((m.seq, m.flags, m.pcm))
                s.spk_at = time.monotonic()
                if not m.flags & SPK_FILL:
                    self._far_until = time.monotonic() + 0.6
            elif isinstance(m, StateMsg):
                if m.state in _STATES:
                    s.states.append(m.state)
            elif m.role in _SPEAKERS:
                s.captions.append((m.role, m.flags, m.text))

    _far_until = 0.0                            # the bridge's last audible frame plays until then (echo in the mic)

    async def wake(self, *, origin=Origin.WAKE, slot=0, phrase="alexa", whispered=U8_NONE, volume=50, score=1500,
                   level=-3000, backlog=b"", audio=b""):
        """A session as the wake word (or the button) starts one: WAKE, BACKLOG's frames at once, then AUDIO's and
        silence every 20 ms.  The Session; await session.accepted / session.ended, or see session.outcome"""
        if self.link is None:
            raise ConnectionError("no bridge")
        if self.session is not None and self.session.state != "ended":
            raise RuntimeError("a session runs")
        self._next += 1
        s = Session(self._next, origin, t_wake=time.monotonic(), link=self.link)
        self.session = s
        self.sessions.append(s)
        await self._send(Wake(s.id, origin, slot, whispered, volume, score, level, phrase))
        self._spawn(self._mic(s, backlog, audio))
        self._spawn(self._accept_timer(s))
        return s

    async def end(self, reason, detail=""):
        """The Echo ends the current session (the button, "stop", mute...)"""
        if self.session is not None and self.session.state != "ended":
            await self._end(self.session, reason, "echo", send=True, detail=detail)

    async def _end(self, s, reason, by, send, detail=""):
        if s.state == "ended":
            return
        # Home Assistant gets the request: a start that failed (the bridge's END, the link gone, no ACCEPT in time),
        # or the other assistant's wake word
        failed = s.state == "starting" and s.origin != Origin.BRIDGE and (by in ("bridge", "link") or reason == Reason.TIMEOUT)
        if failed or reason == Reason.WAKE_OTHER:
            s.outcome = "fallback"
        elif not s.outcome or s.outcome == "live":
            s.outcome = "ended"
        s.state, s.end_reason, s.end_by, s.end_detail = "ended", reason, by, detail
        if send:
            await self._send(End(s.id, reason, detail))
        s.ended.set()

    async def _mic(self, s, backlog, audio):
        def frames(b):
            for i in range(0, len(b) - len(b) % PCM_BYTES, PCM_BYTES):
                yield b[i:i + PCM_BYTES]
        seq = 0
        for f in list(frames(backlog))[:BACKLOG_MAX]:
            if s.state == "ended":
                return
            await self._send(Mic(seq, 0, f))
            seq += 1
        src = frames(audio)
        t0 = time.monotonic()
        k = 0
        while s.state != "ended":
            f = next(src, bytes(PCM_BYTES))
            flags = MIC_FAR if time.monotonic() < self._far_until else 0
            await self._send(Mic(seq, flags, f))
            seq += 1
            k += 1
            s.mic_sent = seq
            await asyncio.sleep(max(0.0, t0 + k * FRAME_S - time.monotonic()))

    async def _accept_timer(self, s):
        await asyncio.sleep(self.hello.accept_ms / 1000)
        if s.state == "starting":
            await self._end(s, Reason.TIMEOUT, "echo", send=True)

    async def _live_timers(self, s):
        last_stats = time.monotonic()
        while s.state == "live":
            await asyncio.sleep(0.02)
            now = time.monotonic()
            if now - s.spk_at >= self.loss_s:
                await self._end(s, Reason.LINK, "echo", send=True,
                                detail=f"no audio from the bridge for {now - s.spk_at:.1f} s")
                return
            if self.hello.max_session_s and now - s.t_wake >= self.hello.max_session_s:
                await self._end(s, Reason.CAP, "echo", send=True)
                return
            if now - last_stats >= self.stats_s:
                last_stats = now
                s.stats_sent += 1
                await self._send(Stats(int((now - s.t_wake) * 1000) & 0xFFFFFFFF, -2500, -2000, -3500, 4, 25,
                                       0, s.mic_sent, 0, len(s.spk), len(s.spk), 0, 0))
