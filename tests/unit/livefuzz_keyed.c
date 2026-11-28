/* Fuzz target: the Live link after the handshake, from a peer WITH the key (`make unit-livefuzz`): what a bridge,
 * or whoever holds the key, can make the Echo's side of the link do.  The peer is tests/unit/livefuzz.h's initiator
 * (the Noise specification's NNpsk0 written again, not noise.c), so every frame is really encrypted, and every
 * message's fate is predicted from docs/live.md by the model below, not by live_proto.c.  An input:
 *   byte 0   bits 0-1: where it starts: 0 the handshake done, the bridge's HELLO not yet sent; 1 the bridge's HELLO
 *            taken; 2, 3 the same after a handshake of their own (both ephemeral keys from the input's sequence)
 *            bits 2-7 and byte 1: the sequence the pieces' sizes come from (1 to 64 bytes, or a frame at once)
 *   then     records, an op byte each (op % 10) and its bytes:
 *     0 L P      a plaintext of L bytes (u16, little-endian, at most 4080) sealed and sent
 *     1 L B      a frame of L bytes (any length, u16 big-endian as on the wire) of the input's bytes: no key's
 *     2 L B      L bytes into the stream as they are: after them the model cannot follow the frames
 *     3 c M      the Echo seals a message (lf_build's fields) into c * 17 bytes: what the peer opens must be it
 *     4          the last frame sent, again (a replay)
 *     5 M        a message (lf_build's fields) encoded by live_encode, sealed and sent
 *     6 s L P    the peer's send nonce moved on by 1 + s % 3 (frames lost on the way), then as 0
 *     7 x L P    as 0 with bit x % 8 of byte x / 8 of the frame changed
 *     8 s        both send nonces moved to 2^64 - 1 - s % 3 (the end of the nonces)
 *     9 L P      as 0, the frame cut after L % frame's length bytes, the rest never sent (the end of the input)
 * What must hold beyond ASan and UBSan: each frame gives exactly the event the specification says, at its last
 * byte (MSG with the message sent, SKIP of its type, or CLOSE); a message's PCM points into the link and is the
 * sent one; nothing after a CLOSE but CLOSE, with no byte taken; what the Echo seals opens at the peer, in order,
 * as what live_encode writes; nothing of the handshake's secrets left in the link once it is through. */
#include "livefuzz.h"

static struct live_hello hello;
static int trace;                           /* $LIVEFUZZ_TRACE: each op and event on stderr (a crash's input, run alone) */
struct state { struct live_link l; struct lf_ini ini; int st; };            /* st: the model's, LIVE_LINK_* */
static struct state snap_hs, snap_open;

static void hello_echo(struct live_hello *h)
{
    memset(h, 0, sizeof *h);
    h->version = 1; h->min_version = 1; h->role = LIVE_ROLE_ECHO; h->caps = LIVE_CAP_START | LIVE_CAP_CAPTION; h->accept_ms = 3000; h->max_session_s = 900;
    snprintf(h->name, sizeof h->name, "echo-show-8-5695c4"); snprintf(h->model, sizeof h->model, "athena");
    snprintf(h->software, sizeof h->software, "hassmic 2026.11.27.120000");
}

static int all_zero(const void *p, size_t n) { const uint8_t *b = p; for (size_t i = 0; i < n; i++) if (b[i]) return 0; return 1; }

/* a handshake from scratch, ephemeral keys from the current sequence; the Echo's HELLO checked at the peer */
static void handshake(struct state *s)
{
    uint8_t m1[50], e[32], pt[LIVE_PLAIN_MAX]; struct live_event ev; const uint8_t *q = m1; size_t n;
    struct live_msg got;
    live_link_server(&s->l, lf_psk, &hello);
    ws_random(e, 32);
    lf_ini_start(&s->ini, lf_psk, e);
    n = lf_ini_msg1(&s->ini, m1);
    LF_CHECK(live_link_input(&s->l, &q, &n, &ev) == LIVE_EV_SEND && !n, "the handshake: no SEND");
    LF_CHECK(ev.out_len > 52 && ev.out[0] == 0 && ev.out[1] == LIVE_HS_LEN, "the handshake's answer: %zu bytes", ev.out_len);
    LF_CHECK(lf_ini_msg2(&s->ini, ev.out + 2, LIVE_HS_LEN) == 0, "message 2 does not authenticate at the peer");
    size_t hl = (size_t)ev.out[50] << 8 | ev.out[51];
    LF_CHECK(52 + hl == ev.out_len, "the Echo's HELLO frame is not the rest of the answer");
    long pl = lf_open_frame(&s->ini.rx, ev.out + 52, hl, pt);
    LF_CHECK(pl > 0 && live_decode(pt, (size_t)pl, &got) == LIVE_OK, "the Echo's HELLO does not open or decode");
    struct live_msg want = { .type = LIVE_T_HELLO }; want.u.hello = hello;
    LF_CHECK(lf_msg_eq(&got, &want), "the Echo's HELLO is not the one it was given");
    LF_CHECK(all_zero(s->l.psk, 32) && all_zero(&s->l.hs, sizeof s->l.hs), "the handshake's secrets kept in the link");
    LF_CHECK(!live_link_open(&s->l), "open before the bridge's HELLO");
    s->st = LIVE_LINK_HELLO;
}

static size_t bridge_hello(uint8_t *pt)
{
    struct live_msg b = { .type = LIVE_T_HELLO };
    b.u.hello.version = 1; b.u.hello.min_version = 1; b.u.hello.role = LIVE_ROLE_BRIDGE; b.u.hello.max_session_s = 1800;
    snprintf(b.u.hello.name, sizeof b.u.hello.name, "live-bridge"); snprintf(b.u.hello.model, sizeof b.u.hello.model, "gpt-live-1.1");
    snprintf(b.u.hello.software, sizeof b.u.hello.software, "hassmic-live-bridge 0.1");
    return live_encode(&b, pt, LIVE_PLAIN_MAX);
}

static void open_it(struct state *s)
{
    uint8_t pt[LIVE_PLAIN_MAX], fr[LIVE_WIRE_MAX]; struct live_event ev; const uint8_t *q = fr;
    size_t n = lf_seal_frame(&s->ini.tx, pt, bridge_hello(pt), fr);
    LF_CHECK(live_link_input(&s->l, &q, &n, &ev) == LIVE_EV_MSG && ev.msg.type == LIVE_T_HELLO && live_link_open(&s->l), "the bridge's HELLO not taken");
    s->st = LIVE_LINK_OPEN;
}

int LLVMFuzzerInitialize(int *argc, char ***argv)
{
    const char *dir = getenv("LIVEFUZZ_SEEDS");
    (void)argc; (void)argv;
    lf_load();
    lf_ini_selfcheck();
    hello_echo(&hello);
    trace = getenv("LIVEFUZZ_TRACE") != NULL;
    lf_seed(1);
    handshake(&snap_hs);
    snap_open = snap_hs;
    open_it(&snap_open);
    if (!dir) return 0;
    /* seeds: each start, then every vector as a plaintext (op 0), and the bridge's HELLO first where it is due */
    static uint8_t in[1 << 16]; uint8_t pt[LIVE_PLAIN_MAX];
    for (int start = 0; start < 4; start++) {
        size_t n = 0; in[n++] = (uint8_t)start; in[n++] = 0;
        if (!(start & 1)) { size_t hl = bridge_hello(pt); in[n++] = 0; in[n++] = (uint8_t)hl; in[n++] = 0; memcpy(in + n, pt, hl); n += hl; }
        for (int i = 0; i < lf_nvecs && n + lf_vecs[i].n + 8 < sizeof in; i++) {
            in[n++] = 0;
            in[n++] = (uint8_t)lf_vecs[i].n; in[n++] = (uint8_t)(lf_vecs[i].n >> 8);
            memcpy(in + n, lf_vecs[i].b, lf_vecs[i].n); n += lf_vecs[i].n;
            if (i % 5 == 0) { in[n++] = 3; in[n++] = 0xff; in[n++] = (uint8_t)(i % 12); }      /* the Echo sends one */
        }
        in[n++] = 4;                                                     /* a replay at the end */
        char name[32]; snprintf(name, sizeof name, "vectors-%d", start);
        lf_seed_file(dir, name, in, n);
        n = 2; in[0] = (uint8_t)start; in[1] = 9;
        in[n++] = 8; in[n++] = 1; in[n++] = 0; in[n++] = 5; in[n++] = 0; memcpy(in + n, "\x02\x01\x02\x03\x04", 5); n += 5;
        in[n++] = 0; in[n++] = 5; in[n++] = 0; memcpy(in + n, "\x02\x01\x02\x03\x04", 5); n += 5;
        snprintf(name, sizeof name, "nonces-%d", start);
        lf_seed_file(dir, name, in, n);
    }
    return 0;
}

/* ---------------------------------------------------------------- the model and the feeding */

struct run {
    struct state *s;
    uint64_t pieces;
    int lost;                       /* the stream's frames are no longer the model's (raw bytes went in) */
    int closed;                     /* a CLOSE came */
    uint8_t last[LIVE_WIRE_MAX]; size_t last_n;
};

/* bytes into the link in pieces: the events that are not NEED, at most max */
static int feed(struct run *r, const uint8_t *b, size_t n, struct live_event *evs, size_t *at_last, int max)
{
    int k = 0; const uint8_t *start = b;
    while (n) {
        size_t piece = r->pieces % 5 == 0 ? n : 1 + lf_next() % 64;
        if (piece > n) piece = n;
        const uint8_t *p = b; size_t m = piece;
        while (m) {
            struct live_event ev; const uint8_t *before = p; size_t mb = m;
            int kind = live_link_input(&r->s->l, &p, &m, &ev);
            LF_CHECK(kind == ev.kind && p == before + (mb - m), "the event and the bytes taken disagree");
            if (r->closed) { LF_CHECK(kind == LIVE_EV_CLOSE && m == mb && !ev.out_len, "after CLOSE: %d, %zu bytes taken", kind, mb - m); break; }
            if (kind == LIVE_EV_NEED) { LF_CHECK(!m, "NEED with %zu bytes left", m); break; }
            /* bytes the model does not follow (raw, or a frame cut short) can only end the link */
            LF_CHECK(evs || kind == LIVE_EV_CLOSE, "bytes without the key made an event of kind %d", kind);
            LF_CHECK(kind != LIVE_EV_SEND, "a second handshake answer");
            if (kind == LIVE_EV_CLOSE) {
                LF_CHECK(!ev.out_len && ev.why, "CLOSE after the handshake writes %zu bytes", ev.out_len);
                LF_CHECK(r->s->l.st == LIVE_LINK_DEAD, "closed, not dead");
                r->closed = 1; r->s->st = LIVE_LINK_DEAD;
            }
            if (trace) fprintf(stderr, "  event %d type 0x%02x at %zu%s%s\n", kind, ev.type, (size_t)(p - start), ev.why ? ": " : "", ev.why ? ev.why : "");
            if (k < max) { evs[k] = ev; at_last[k] = (size_t)(p - start); }
            if (kind == LIVE_EV_MSG && (ev.msg.type == LIVE_T_SPK || ev.msg.type == LIVE_T_MIC))
                LF_CHECK(ev.msg.u.audio.pcm >= r->s->l.pt && ev.msg.u.audio.pcm + LIVE_PCM_BYTES <= r->s->l.pt + sizeof r->s->l.pt, "the PCM points out of the link");
            k++;
        }
        b += piece; n -= piece;
    }
    return k;
}

enum { X_MSG, X_SKIP, X_CLOSE };
/* what the specification makes of a frame of this plaintext, sent with nonce nonce, in the model's state */
static int expect(const struct state *s, const uint8_t *pt, size_t n, uint64_t nonce)
{
    size_t end; struct live_msg m;
    if (n == 0 || nonce == UINT64_MAX) return X_CLOSE;                     /* a frame of 16 bytes; the last nonce */
    if (s->st == LIVE_LINK_HELLO) {
        if (pt[0] != LIVE_T_HELLO || lf_ref_decode(pt, n, &end) != 1) return X_CLOSE;
        live_decode(pt, n, &m);
        const struct live_hello *h = &m.u.hello;
        if (h->role != LIVE_ROLE_BRIDGE) return X_CLOSE;
        /* versions meet: min <= version, the peer's min <= ours, the peer's version >= our min */
        if (h->min_version > h->version || h->min_version > LIVE_VERSION || h->version < LIVE_MIN_VERSION) return X_CLOSE;
        return X_MSG;
    }
    if (!lf_echo_takes(pt[0])) return X_SKIP;
    if (lf_ref_decode(pt, n, &end) != 1 || pt[0] == LIVE_T_HELLO) return X_CLOSE;
    return X_MSG;
}

/* a frame the model follows: sent, and its one event checked against the model */
static void frame_known(struct run *r, const uint8_t *fr, size_t n, int want, const uint8_t *pt, size_t ptn)
{
    struct live_event evs[4]; size_t at[4];
    int was = r->s->st, k = feed(r, fr, n, evs, at, 4);
    if (r->lost) { LF_CHECK(k <= 1 && (!k || evs[0].kind == LIVE_EV_CLOSE), "after raw bytes: an event of kind %d", evs[0].kind); return; }
    if (was == LIVE_LINK_DEAD) return;                                     /* feed() held it to CLOSE */
    LF_CHECK(k == 1, "a frame made %d events (%s, expected %d)", k, k ? evs[0].why ? evs[0].why : "" : "", want);
    struct live_event *ev = &evs[0];
    if (want == X_CLOSE) { LF_CHECK(ev->kind == LIVE_EV_CLOSE, "kind %d where the specification closes (type 0x%02x)", ev->kind, ptn ? pt[0] : 0); return; }
    LF_CHECK(at[0] == n, "the event came at byte %zu of %zu", at[0], n);
    if (want == X_SKIP) { LF_CHECK(ev->kind == LIVE_EV_SKIP && ev->type == pt[0], "type 0x%02x not skipped (%d, %s)", pt[0], ev->kind, ev->why ? ev->why : ""); return; }
    struct live_msg m;
    LF_CHECK(ev->kind == LIVE_EV_MSG && ev->type == pt[0], "type 0x%02x not taken (%d, %s)", pt[0], ev->kind, ev->why ? ev->why : "");
    LF_CHECK(live_decode(pt, ptn, &m) == LIVE_OK && lf_msg_eq(&ev->msg, &m), "the message taken is not the one sent");
    if (was == LIVE_LINK_HELLO) {
        LF_CHECK(live_link_open(&r->s->l) && r->s->l.version == (m.u.hello.version < LIVE_VERSION ? m.u.hello.version : LIVE_VERSION), "the bridge's HELLO did not open the link");
        r->s->st = LIVE_LINK_OPEN;
    }
}

static void send_plain(struct run *r, const uint8_t *pt, size_t n, int flip_at, int cut)
{
    static uint8_t fr[LIVE_WIRE_MAX];
    uint64_t nonce = r->s->ini.tx.n;
    size_t fn = lf_seal_frame(&r->s->ini.tx, pt, n, fr);
    memcpy(r->last, fr, fn); r->last_n = fn;
    if (cut >= 0) { feed(r, fr, (size_t)cut % fn, NULL, NULL, 0); r->lost = 1; return; }
    if (flip_at >= 0) {
        size_t byte = (size_t)flip_at / 8 % fn;
        fr[byte] ^= (uint8_t)(1 << (flip_at % 8));
        if (byte < 2) {
            /* another length: the frame is cut or swallows what follows; one under 17 or over 4096 closes at once */
            size_t len = (size_t)fr[0] << 8 | fr[1];
            if (len < LIVE_FRAME_MIN || len > LIVE_FRAME_MAX) { frame_known(r, fr, fn, X_CLOSE, pt, n); return; }
            struct live_event evs[4]; size_t at[4];
            int k = feed(r, fr, fn, evs, at, 4);
            LF_CHECK(k == 0 || (k == 1 && evs[0].kind == LIVE_EV_CLOSE), "a frame of a changed length made kind %d", k ? evs[0].kind : -1);
            if (!k) r->lost = 1;
            return;
        }
        frame_known(r, fr, fn, X_CLOSE, pt, n);
        return;
    }
    frame_known(r, fr, fn, expect(r->s, pt, n, nonce), pt, n);
}

static size_t take16(const uint8_t **p, size_t *n)
{
    size_t v = *n >= 2 ? (size_t)((*p)[0] | (*p)[1] << 8) : *n ? (*p)[0] : 0;
    size_t k = *n < 2 ? *n : 2; *p += k; *n -= k;
    return v;
}

int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n)
{
    static struct state s; static uint8_t pt[LIVE_PLAIN_MAX], fr[LIVE_WIRE_MAX], out[LIVE_WIRE_MAX + 64], opened[LIVE_PLAIN_MAX], pcm[LIVE_PCM_BYTES];
    if (n < 2) return 0;
    struct run r = { .s = &s, .pieces = (uint64_t)(d[0] >> 2) << 8 | d[1] };
    int start = d[0] & 3;
    lf_seed(r.pieces + 0x1000);
    if (start == 0) s = snap_hs;
    else if (start == 1) s = snap_open;
    else { handshake(&s); if (start == 3) open_it(&s); }
    for (int i = 0; i < LIVE_PCM_BYTES; i++) pcm[i] = (uint8_t)(i + n);
    lf_seed(r.pieces);
    const uint8_t *p = d + 2; size_t left = n - 2;
    while (left) {
        int op = p[0] % 10; p++; left--;
        if (trace) fprintf(stderr, "op %d (%zu left; tx %llu, rx %llu; peer tx %llu, rx %llu; model %d, lost %d)\n", op, left,
                           (unsigned long long)s.l.tx.n, (unsigned long long)s.l.rx.n, (unsigned long long)s.ini.tx.n, (unsigned long long)s.ini.rx.n, s.st, r.lost);
        switch (op) {
        case 0: case 6: case 7: case 9: {
            int flip = -1, cut = -1;
            if (op == 6 && left) { s.ini.tx.n += 1 + p[0] % 3; p++; left--; }
            if (op == 7) flip = (int)take16(&p, &left);
            size_t L = take16(&p, &left);
            if (L > LIVE_PLAIN_MAX) L = L % (LIVE_PLAIN_MAX + 1);
            if (L > left) L = left;
            memcpy(pt, p, L); p += L; left -= L;
            if (op == 9) cut = (int)(L ? pt[0] : 0) + 1;
            if (op == 6) { size_t fn = lf_seal_frame(&s.ini.tx, pt, L, fr); memcpy(r.last, fr, fn); r.last_n = fn;
                           frame_known(&r, fr, fn, X_CLOSE, pt, L); break; }        /* a nonce the Echo is not at */
            send_plain(&r, pt, L, flip, cut);
            if (op == 9) left = 0;                                         /* nothing follows a frame cut short */
            break;
        }
        case 1: {
            size_t L = left >= 2 ? (size_t)(p[0] << 8 | p[1]) : 0;
            size_t k = left < 2 ? left : 2; p += k; left -= k;
            fr[0] = (uint8_t)(L >> 8); fr[1] = (uint8_t)L;
            size_t body = L > LIVE_FRAME_MAX ? 0 : L, have = body < left ? body : left;
            memcpy(fr + 2, p, have); memset(fr + 2 + have, 0, body - have); p += have; left -= have;
            frame_known(&r, fr, 2 + body, X_CLOSE, NULL, 0);
            if (L > LIVE_FRAME_MAX) left = 0;
            break;
        }
        case 2: {
            size_t L = take16(&p, &left);
            if (L > left) L = left;
            if (L) { feed(&r, p, L, NULL, NULL, 0); r.lost = 1; }
            p += L; left -= L;
            break;
        }
        case 3: {
            struct live_msg m; size_t cap = left ? (size_t)p[0] * 17 : 0;
            if (left) { p++; left--; }
            if (cap > sizeof out) cap = sizeof out;
            lf_build(&m, &p, &left, pcm);
            uint8_t want[LIVE_PLAIN_MAX]; size_t wn = live_encode(&m, want, sizeof want);
            int open = live_link_open(&s.l);
            uint64_t nonce = s.l.tx.n;
            size_t k = live_link_seal(&s.l, &m, out, cap);
            size_t need = 2 + wn + NOISE_TAG;
            int ok = open && wn && cap >= need && nonce != UINT64_MAX;
            LF_CHECK(!k == !ok, "live_link_seal: %zu bytes (open %d, encoded %zu, cap %zu, nonce end %d)", k, open, wn, cap, nonce == UINT64_MAX);
            if (!k) { LF_CHECK(s.l.tx.n == nonce, "a seal that failed used a nonce"); break; }
            LF_CHECK(k == need && out[0] == (uint8_t)((wn + 16) >> 8) && out[1] == (uint8_t)(wn + 16), "the frame's length");
            LF_CHECK(s.ini.rx.n == nonce, "the peer's receive nonce is not the Echo's send nonce");
            long ol = lf_open_frame(&s.ini.rx, out + 2, k - 2, opened);
            LF_CHECK(ol == (long)wn && !memcmp(opened, want, wn), "what the Echo sealed does not open at the peer as the message");
            break;
        }
        case 4:
            if (r.last_n) frame_known(&r, r.last, r.last_n, X_CLOSE, NULL, 0);
            break;
        case 5: {
            struct live_msg m; lf_build(&m, &p, &left, pcm);
            size_t L = live_encode(&m, pt, sizeof pt);
            if (L) send_plain(&r, pt, L, -1, -1);
            break;
        }
        case 8: {
            unsigned b = left ? p[0] % 3 : 0;
            if (left) { p++; left--; }
            s.l.tx.n = s.ini.rx.n = UINT64_MAX - b;
            s.l.rx.n = s.ini.tx.n = UINT64_MAX - b;
            r.last_n = 0;                       /* a frame before this is of nonces made again: no replay of it */
            break;
        }
        }
    }
    return 0;
}
