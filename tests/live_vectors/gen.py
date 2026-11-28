#!/usr/bin/env python3
"""The Live link's test vectors (docs/live.md "Test vectors"), made from tests/livelink.py:

    gen.py            write messages.txt and handshake.txt beside this file
    gen.py --check    make them again and compare (make unit-live_proto; a change of either codec fails here or in
                      tests/unit/live_proto_test.c, which reads the same files and builds the same messages by name)

messages.txt: each message by name as its plaintext (ok), with a later version's bytes after it (ext), types this
version does not have (unknown), and what both codecs must refuse (bad).  handshake.txt: a whole link with fixed
keys, frame by frame: the handshake, then sealed messages both ways."""
import hashlib
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))
import livelink as L  # noqa: E402


def pcm(seed):
    """the test PCM: byte i is (7 i + seed) mod 256 (tests/unit/live_proto_test.c pcm() is the same)"""
    return bytes((7 * i + seed) & 0xFF for i in range(L.PCM_BYTES))


# The messages, by name.  tests/unit/live_proto_test.c build() has every one of these: keep the two in step.
OK = [
    ("hello_echo", L.Hello(1, 1, L.Role.ECHO, L.CAP_START | L.CAP_CAPTION, 3000, 900, "echo-show-8-5695c4", "athena",
                           "hassmic 2026.11.27.120000")),
    ("hello_bridge", L.Hello(1, 1, L.Role.BRIDGE, 0, 0, 1800, "live-bridge", "gpt-live-1.1", "hassmic-live-bridge 0.1")),
    ("hello_max", L.Hello(7, 2, L.Role.ECHO, 0xFFFFFFFF, 0xFFFF, 0xFFFF, "n" * 64, "m" * 32, "€" * 21 + "s")),
    ("hello_empty", L.Hello(1, 1, L.Role.BRIDGE, 0, 0, 0, "", "", "")),
    ("ping", L.Ping(0x01020304)),
    ("pong_max", L.Pong(0xFFFFFFFF)),
    ("end_bye", L.End(1, L.Reason.BYE, "")),
    ("end_busy", L.End(0, L.Reason.BUSY, "a session runs")),
    ("end_detail_max", L.End(0xDEADBEEF, L.Reason.FALLBACK, "ü" * 64)),
    ("end_reason_unknown", L.End(5, 200, "")),
    ("wake_word", L.Wake(1, L.Origin.WAKE, 1, 0, 60, 1873, -2650, "alexa")),
    ("wake_button", L.Wake(2, L.Origin.BUTTON, L.U8_NONE, L.U8_NONE, L.U8_NONE, L.DB_NONE, L.DB_NONE, "")),
    ("wake_bridge", L.Wake(3, L.Origin.BRIDGE, L.U8_NONE, 1, 100, -1, 32767, "Computer")),
    ("wake_phrase_max", L.Wake(4, L.Origin.WAKE, 0, 0, 0, 0, 0, "日" * 21 + "x")),
    ("mic", L.Mic(0, 0, pcm(0))),
    ("mic_flags", L.Mic(0xFFFFFFFE, L.MIC_FAR | L.MIC_DOUBLE_TALK, pcm(1))),
    ("spk", L.Spk(7, 0, pcm(2))),
    ("spk_fill", L.Spk(8, L.SPK_FILL, bytes(L.PCM_BYTES))),
    ("stats", L.Stats(1234, -2500, -1800, -3300, 5, 42, L.STATS_DUCKING, 61, 1, 60, 58, 2, 1)),
    ("stats_none", L.Stats(0, L.DB_NONE, L.DB_NONE, L.DB_NONE, 0, 0, 0, 0, 0, 0, 0, 0, 0)),
    ("stats_max", L.Stats(0xFFFFFFFF, 32767, 32767, 32767, 0xFFFF, 0xFFFF, 0xFF, *[0xFFFFFFFF] * 6)),
    ("start", L.Start()),
    ("accept", L.Accept(1)),
    ("state_listening", L.StateMsg(L.State.LISTENING)),
    ("state_thinking", L.StateMsg(L.State.THINKING)),
    ("state_speaking", L.StateMsg(L.State.SPEAKING)),
    ("state_unknown", L.StateMsg(9)),
    ("caption_user", L.Caption(L.Speaker.USER, 0, "turn on the light")),
    ("caption_final", L.Caption(L.Speaker.ASSISTANT, L.CAPTION_FINAL, "Grüß dich! \U0001f31e")),
    ("caption_edges", L.Caption(L.Speaker.ASSISTANT, 0, "~ ퟿�\U0010fffd")),
    # each character beside a range the text rule refuses (docs/live.md "Messages: common rules"): allowed
    ("caption_beside", L.Caption(L.Speaker.USER, 0, "\u061b\u061d\u200a\u2010\u2027\u202f\u2065\u206a\ufdcf\ufdf0\ufefe"
                                                   "\uff00\U0001fffd\U000dfffd\U000e0080\U0010fffd")),
    ("caption_max", L.Caption(L.Speaker.ASSISTANT, 0, "ä" * 480)),
    ("caption_empty", L.Caption(L.Speaker.USER, L.CAPTION_FINAL, "")),
]

EXT = [  # (name, base, bytes after it)
    ("hello_ext", "hello_echo", b"\x01\x02\x03"),
    ("mic_ext", "mic", b"\xaa"),
    ("start_ext", "start", b"future"),
    ("end_ext", "end_bye", b"\x00"),
    ("caption_ext", "caption_user", b"\x05\x00hello"),
]

UNKNOWN = [
    ("type_00", b"\x00"),
    ("type_05", b"\x05\x01\x02"),
    ("type_13", b"\x13"),
    ("type_25", b"\x25" + bytes(10)),
    ("type_7f", b"\x7f" + bytes(range(100))),
    ("type_ff", b"\xff"),
]


def cap(text):
    b = text if isinstance(text, bytes) else text.encode()
    return b"\x24\x01\x00" + len(b).to_bytes(2, "little") + b


BAD = [
    ("empty", b""),
    ("hello_name_too_long", b"\x01\x01\x01\x02" + bytes(8) + b"\x41" + b"a" * 65 + b"\x00\x00"),
    ("hello_name_past_end", b"\x01\x01\x01\x02" + bytes(8) + b"\x0aabc"),
    ("hello_model_too_long", b"\x01\x01\x01\x02" + bytes(8) + b"\x00\x21" + b"m" * 33 + b"\x00"),
    ("hello_no_software", b"\x01\x01\x01\x02" + bytes(8) + b"\x00\x00"),
    ("hello_short", b"\x01\x01\x01\x02\x00\x00"),
    ("caption_too_long", b"\x24\x02\x00" + (961).to_bytes(2, "little") + b"a" * 961),
    ("caption_len_past_end", b"\x24\x02\x00\x05\x00ab"),
    ("caption_len_cut", b"\x24\x02\x00\x05"),
    ("text_overlong", cap(b"\xc0\xaf")),
    ("text_overlong3", cap(b"\xe0\x80\xaf")),
    ("text_overlong4", cap(b"\xf0\x80\x80\xaf")),
    ("text_surrogate", cap(b"\xed\xa0\x80")),
    ("text_past_max", cap(b"\xf4\x90\x80\x80")),
    ("text_f5", cap(b"\xf5\x80\x80\x80")),
    ("text_cut_seq", cap(b"\xe2\x82")),
    ("text_lone_continuation", cap(b"\x80")),
    ("text_bad_continuation", cap(b"\xc3\x28")),
    ("text_nul", cap(b"a\x00b")),
    ("text_newline", cap(b"a\nb")),
    ("text_tab", cap(b"\t")),
    ("text_del", cap(b"\x7f")),
    ("text_c1", cap(b"\xc2\x85")),
    ("text_c1_last", cap(b"\xc2\x9f")),
    ("text_fe", cap(b"\xfe")),
    ("text_alm", cap(b"ok\xd8\x9cok")),
    ("text_zwsp", cap(b"ok\xe2\x80\x8bok")),
    ("text_zwj", cap(b"ok\xe2\x80\x8dok")),
    ("text_rlm", cap(b"ok\xe2\x80\x8fok")),
    ("text_line_sep", cap(b"ok\xe2\x80\xa8ok")),
    ("text_para_sep", cap(b"ok\xe2\x80\xa9ok")),
    ("text_lre", cap(b"ok\xe2\x80\xaaok")),
    ("text_rlo", cap(b"ok\xe2\x80\xaeok")),
    ("text_lri", cap(b"ok\xe2\x81\xa6ok")),
    ("text_pdi", cap(b"ok\xe2\x81\xa9ok")),
    ("text_bom", cap(b"ok\xef\xbb\xbfok")),
    ("text_tag_first", cap(b"ok\xf3\xa0\x80\x80ok")),
    ("text_tag_last", cap(b"ok\xf3\xa0\x81\xbfok")),
    ("text_nonchar_fdd0", cap(b"ok\xef\xb7\x90ok")),
    ("text_nonchar_fdef", cap(b"ok\xef\xb7\xafok")),
    ("text_nonchar_fffe", cap(b"ok\xef\xbf\xbeok")),
    ("text_nonchar_ffff", cap(b"ok\xef\xbf\xbfok")),
    ("text_nonchar_1fffe", cap(b"ok\xf0\x9f\xbf\xbeok")),
    ("text_nonchar_10ffff", cap(b"ok\xf4\x8f\xbf\xbfok")),
    ("phrase_too_long", b"\x10" + bytes(12) + b"\x41" + b"p" * 65),
    ("detail_too_long", b"\x04" + bytes(5) + b"\x81" + b"d" * 129),
    ("mic_short", b"\x11" + bytes(5) + bytes(639)),
    ("spk_no_pcm", b"\x22" + bytes(5)),
    ("stats_short", b"\x12" + bytes(38)),
    ("wake_short", b"\x10" + bytes(4)),
    ("end_no_detail", b"\x04\x01\x00\x00\x00\x02"),
    ("accept_short", b"\x21\x01\x00\x00"),
    ("ping_short", b"\x02\x01"),
    ("state_empty", b"\x23"),
]

# A whole link: (direction, name), the first two the handshake.  Fixed keys: the transcript is the same every time
PSK = hashlib.sha256(b"hassmic live link test key").digest()
E_BRIDGE = hashlib.sha256(b"hassmic live link test: the bridge's ephemeral key").digest()
E_ECHO = hashlib.sha256(b"hassmic live link test: the Echo's ephemeral key").digest()
LINK = [("c2s", "hello_bridge"), ("s2c", "wake_word"), ("s2c", "mic"), ("c2s", "accept"), ("c2s", "state_speaking"),
        ("c2s", "spk"), ("c2s", "caption_final"), ("s2c", "mic_flags"), ("s2c", "stats"), ("c2s", "ping"),
        ("s2c", "pong_max"), ("c2s", "end_bye"), ("s2c", "end_busy"), ("c2s", "spk_fill")]


def hx(b):
    return b.hex() if b else "-"


def messages():
    ok = dict(OK)
    out = ["# The Live link's messages as plaintext (type byte + fields): made by tests/live_vectors/gen.py from",
           "# tests/livelink.py, read by tests/unit/live_proto_test.c (make unit-live_proto).  docs/live.md \"Test vectors\".",
           "#   ok NAME HEX         NAME encodes to HEX, HEX decodes to NAME",
           "#   ext NAME BASE HEX   HEX decodes to BASE: a later version's bytes after the fields, ignored",
           "#   unknown NAME HEX    a type this version does not have: skipped",
           "#   bad NAME HEX        refused (malformed); - is no bytes at all", ""]
    for name, m in OK:
        b = L.encode(m)
        assert L.decode(b) == m, name
        out.append(f"# {m!r}" if not isinstance(m, (L.Mic, L.Spk)) else
                   f"# {type(m).__name__}(seq={m.seq}, flags={m.flags}, pcm=...)")
        out.append(f"ok {name} {hx(b)}")
    out.append("")
    for name, base, extra in EXT:
        b = L.encode(ok[base]) + extra
        assert L.decode(b) == ok[base], name
        out.append(f"ext {name} {base} {hx(b)}")
    out.append("")
    for name, b in UNKNOWN:
        assert isinstance(L.decode(b), L.Unknown), name
        out.append(f"unknown {name} {hx(b)}")
    out.append("")
    for name, b in BAD:
        try:
            L.decode(b)
        except L.ProtocolError:
            pass
        else:
            raise AssertionError(f"bad vector {name} decodes")
        out.append(f"bad {name} {hx(b)}")
    return "\n".join(out) + "\n"


def handshake():
    ok = dict(OK)
    c = L.Channel(PSK, True, E_BRIDGE)
    s = L.Channel(PSK, False, E_ECHO)
    out = ["# A whole Live link with fixed keys, frame by frame as it goes over TCP (big-endian length, then the body):",
           "# made by tests/live_vectors/gen.py, read by tests/unit/live_proto_test.c.  Each direction's lines are in",
           "# order (each frame takes the next nonce).  c2s: the bridge's; s2c: the Echo's.  The Echo's first answer is",
           "# message 2 of the handshake and its HELLO (hello_echo) in one write, as live_link_input's SEND has them.",
           f"prologue {PROLOGUE_HEX}", f"psk {PSK.hex()}", f"bridge_ephemeral {E_BRIDGE.hex()}",
           f"echo_ephemeral {E_ECHO.hex()}"]
    m1 = c.first()
    answer = s.answer(m1[2:]) + s.seal(ok["hello_echo"])
    c.finish(answer[2:2 + L.HS_LEN])
    assert L.decode(c.open(answer[2 + L.HS_LEN + 2:])) == ok["hello_echo"]
    out += [f"c2s handshake {m1.hex()}", f"s2c handshake+hello_echo {answer.hex()}"]
    for d, name in LINK:
        f = (c if d == "c2s" else s).seal(ok[name])
        got = L.decode((s if d == "c2s" else c).open(f[2:]))
        assert got == ok[name], name
        out.append(f"{d} {name} {f.hex()}")
    return "\n".join(out) + "\n"


PROLOGUE_HEX = L.PROLOGUE.hex()


def main():
    files = {"messages.txt": messages(), "handshake.txt": handshake()}
    if "--check" in sys.argv[1:]:
        bad = [n for n, t in files.items() if open(os.path.join(HERE, n)).read() != t]
        if bad:
            sys.exit(f"tests/live_vectors: {' '.join(bad)} not what tests/livelink.py makes (gen.py writes them anew)")
        print(f"live vectors: tests/livelink.py makes {len(OK)} messages, {len(EXT)} extended, {len(UNKNOWN)} unknown, "
              f"{len(BAD)} refused, a link of {len(LINK) + 2} frames, byte for byte as in tests/live_vectors")
        return
    for n, t in files.items():
        with open(os.path.join(HERE, n), "w") as f:
            f.write(t)
    print("wrote", " ".join(files))


if __name__ == "__main__":
    main()
