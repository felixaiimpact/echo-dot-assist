/* The Live link's messages and framing (live_proto.h, docs/live.md "Link protocol").  Pure: no I/O, no allocation, no
 * globals; every read of the peer's bytes goes through take(), which never passes the end of what came. */
#include "live_proto.h"
#include <string.h>
#include "../third_party/monocypher.h"

/* ---------------------------------------------------------------- text */

/* The character at p (n bytes left): its length and code point, 0 if p holds no well-formed UTF-8 sequence there.
 * Unicode's table 3-7, which Python's strict decoder follows: no overlong forms, no surrogates, nothing past
 * U+10FFFF, no sequence cut short */
static size_t utf8_at(const uint8_t *p, size_t n, uint32_t *cp)
{
    uint8_t b = p[0], lo = 0x80, hi = 0xbf; size_t k; uint32_t c;
    if (b < 0x80) { *cp = b; return 1; }
    if (b >= 0xc2 && b <= 0xdf) { k = 1; c = b & 0x1f; }
    else if (b >= 0xe0 && b <= 0xef) { k = 2; c = b & 0x0f; if (b == 0xe0) lo = 0xa0; if (b == 0xed) hi = 0x9f; }
    else if (b >= 0xf0 && b <= 0xf4) { k = 3; c = b & 0x07; if (b == 0xf0) lo = 0x90; if (b == 0xf4) hi = 0x8f; }
    else return 0;
    if (k >= n) return 0;
    for (size_t j = 1; j <= k; j++) {
        uint8_t x = p[j];
        if (x < (j == 1 ? lo : 0x80) || x > (j == 1 ? hi : 0xbf)) return 0;
        c = c << 6 | (x & 0x3f);
    }
    *cp = c;
    return k + 1;
}

/* C0 controls, DEL and C1 controls: a newline in a name would make a log line of its own, an escape sequence a
 * terminal's command */
static int control(uint32_t c) { return c < 0x20 || (c >= 0x7f && c <= 0x9f); }

/* What changes how the text around it reads without being seen (docs/live.md "Messages: common rules"): the line and
 * paragraph separators (a line break to a viewer that honours them), Unicode's Bidi_Control characters (U+061C,
 * U+200E/F, U+202A-202E, U+2066-2069: "Trojan Source", a name or a caption shown reversed), the zero-width ones
 * (U+200B-200D) and the byte order mark (hidden differences between texts that look alike), the tag characters
 * (U+E0000-E007F: invisible ASCII) and the 66 noncharacters (no character at all).  Refused where a text arrives,
 * dropped where one is cleaned */
static int invisible(uint32_t c)
{
    return c == 0x061c || (c >= 0x200b && c <= 0x200f) || c == 0x2028 || c == 0x2029 || (c >= 0x202a && c <= 0x202e) ||
           (c >= 0x2066 && c <= 0x2069) || c == 0xfeff || (c >= 0xe0000 && c <= 0xe007f) ||
           (c >= 0xfdd0 && c <= 0xfdef) || (c & 0xfffe) == 0xfffe;
}

int live_text_ok(const char *s, size_t n)
{
    const uint8_t *p = (const uint8_t *)s; uint32_t c;
    for (size_t i = 0; i < n; ) {
        size_t k = utf8_at(p + i, n - i, &c);
        if (!k || control(c) || invisible(c)) return 0;
        i += k;
    }
    return 1;
}

size_t live_text_clean(char *out, size_t cap, const char *in)
{
    if (!cap) return 0;
    const uint8_t *p = (const uint8_t *)(in ? in : "");
    size_t n = strlen((const char *)p), o = 0; uint32_t c;
    for (size_t i = 0; i < n; ) {
        size_t k = utf8_at(p + i, n - i, &c);
        const uint8_t *src = p + i; size_t len = k; uint8_t one;
        if (!k) { one = '?'; src = &one; len = 1; k = 1; }
        else if (control(c)) { one = ' '; src = &one; len = 1; }
        else if (invisible(c)) len = 0;                 /* dropped: nothing of it shows anyway */
        if (len > cap - 1 - o) break;                   /* whole characters only */
        memmove(out + o, src, len); o += len; i += k;   /* out may be in: o <= i, never past what is read */
    }
    out[o] = 0;
    return o;
}

/* ---------------------------------------------------------------- writer and reader */

struct wr { uint8_t *p; size_t n, cap; int bad; };
static void put(struct wr *w, const void *d, size_t n)
{
    if (w->bad || n > w->cap - w->n) { w->bad = 1; return; }
    if (n) memcpy(w->p + w->n, d, n);
    w->n += n;
}
static void w8(struct wr *w, unsigned v) { uint8_t b = (uint8_t)v; put(w, &b, 1); }
static void w16(struct wr *w, unsigned v) { uint8_t b[2] = { (uint8_t)v, (uint8_t)(v >> 8) }; put(w, b, 2); }
static void w32(struct wr *w, uint32_t v)
{
    uint8_t b[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };
    put(w, b, 4);
}
static void wi16(struct wr *w, int v) { w16(w, (unsigned)v & 0xffff); }
/* a text: its length in one byte (wide: two), then its bytes.  s is an array of max + 1: never read past that */
static void wstr(struct wr *w, const char *s, size_t max, int wide)
{
    size_t n = 0;
    while (n <= max && s[n]) n++;
    if (n > max || !live_text_ok(s, n)) { w->bad = 1; return; }
    if (wide) w16(w, (unsigned)n); else w8(w, (unsigned)n);
    put(w, s, n);
}

struct rd { const uint8_t *p; size_t n, at; int bad; };
static const uint8_t *take(struct rd *r, size_t n)
{
    if (r->bad || n > r->n - r->at) { r->bad = 1; return NULL; }
    const uint8_t *q = r->p + r->at;
    r->at += n;
    return q;
}
static uint8_t r8(struct rd *r) { const uint8_t *q = take(r, 1); return q ? q[0] : 0; }
static uint16_t r16(struct rd *r) { const uint8_t *q = take(r, 2); return q ? (uint16_t)(q[0] | q[1] << 8) : 0; }
static uint32_t r32(struct rd *r)
{
    const uint8_t *q = take(r, 4);
    return q ? (uint32_t)q[0] | (uint32_t)q[1] << 8 | (uint32_t)q[2] << 16 | (uint32_t)q[3] << 24 : 0;
}
static int16_t ri16(struct rd *r) { uint16_t v = r16(r); return (int16_t)(v >= 0x8000 ? (int)v - 0x10000 : (int)v); }
static void rstr(struct rd *r, char *out, size_t max, int wide)
{
    size_t n = wide ? r16(r) : r8(r);
    out[0] = 0;
    if (r->bad) return;
    if (n > max) { r->bad = 1; return; }
    const uint8_t *q = take(r, n);
    if (!q) return;
    if (!live_text_ok((const char *)q, n)) { r->bad = 1; return; }
    memcpy(out, q, n); out[n] = 0;
}

/* ---------------------------------------------------------------- messages */

size_t live_encode(const struct live_msg *m, uint8_t *out, size_t cap)
{
    struct wr w = { out, 0, cap, 0 };
    w8(&w, m->type);
    switch (m->type) {
    case LIVE_T_HELLO: {
        const struct live_hello *h = &m->u.hello;
        w8(&w, h->version); w8(&w, h->min_version); w8(&w, h->role); w32(&w, h->caps);
        w16(&w, h->accept_ms); w16(&w, h->max_session_s);
        wstr(&w, h->name, LIVE_NAME_MAX, 0); wstr(&w, h->model, LIVE_MODEL_MAX, 0); wstr(&w, h->software, LIVE_SOFTWARE_MAX, 0);
        break;
    }
    case LIVE_T_PING: case LIVE_T_PONG: w32(&w, m->u.ping.token); break;
    case LIVE_T_END:
        w32(&w, m->u.end.session); w8(&w, m->u.end.reason); wstr(&w, m->u.end.detail, LIVE_DETAIL_MAX, 0);
        break;
    case LIVE_T_WAKE: {
        const struct live_wake *k = &m->u.wake;
        w32(&w, k->session); w8(&w, k->origin); w8(&w, k->slot); w8(&w, k->whispered); w8(&w, k->volume);
        wi16(&w, k->score); wi16(&w, k->level); wstr(&w, k->phrase, LIVE_PHRASE_MAX, 0);
        break;
    }
    case LIVE_T_MIC: case LIVE_T_SPK:
        if (!m->u.audio.pcm) return 0;
        w32(&w, m->u.audio.seq); w8(&w, m->u.audio.flags); put(&w, m->u.audio.pcm, LIVE_PCM_BYTES);
        break;
    case LIVE_T_STATS: {
        const struct live_stats *s = &m->u.stats;
        w32(&w, s->t_ms); wi16(&w, s->mic_db); wi16(&w, s->spk_db); wi16(&w, s->echo_db);
        w16(&w, s->jb_depth); w16(&w, s->gap_max_ms); w8(&w, s->flags);
        w32(&w, s->mic_sent); w32(&w, s->mic_dropped); w32(&w, s->spk_rx); w32(&w, s->spk_played); w32(&w, s->spk_lost); w32(&w, s->spk_late);
        break;
    }
    case LIVE_T_START: break;
    case LIVE_T_ACCEPT: w32(&w, m->u.accept.session); break;
    case LIVE_T_STATE: w8(&w, m->u.state.state); break;
    case LIVE_T_CAPTION:
        w8(&w, m->u.caption.role); w8(&w, m->u.caption.flags); wstr(&w, m->u.caption.text, LIVE_CAPTION_MAX, 1);
        break;
    default: return 0;
    }
    return w.bad ? 0 : w.n;
}

int live_decode(const uint8_t *p, size_t n, struct live_msg *m)
{
    struct rd r = { p, n, 0, 0 };
    memset(m, 0, sizeof *m);
    if (!n) return LIVE_BAD;
    m->type = r8(&r);
    switch (m->type) {
    case LIVE_T_HELLO: {
        struct live_hello *h = &m->u.hello;
        h->version = r8(&r); h->min_version = r8(&r); h->role = r8(&r); h->caps = r32(&r);
        h->accept_ms = r16(&r); h->max_session_s = r16(&r);
        rstr(&r, h->name, LIVE_NAME_MAX, 0); rstr(&r, h->model, LIVE_MODEL_MAX, 0); rstr(&r, h->software, LIVE_SOFTWARE_MAX, 0);
        break;
    }
    case LIVE_T_PING: case LIVE_T_PONG: m->u.ping.token = r32(&r); break;
    case LIVE_T_END:
        m->u.end.session = r32(&r); m->u.end.reason = r8(&r); rstr(&r, m->u.end.detail, LIVE_DETAIL_MAX, 0);
        break;
    case LIVE_T_WAKE: {
        struct live_wake *k = &m->u.wake;
        k->session = r32(&r); k->origin = r8(&r); k->slot = r8(&r); k->whispered = r8(&r); k->volume = r8(&r);
        k->score = ri16(&r); k->level = ri16(&r); rstr(&r, k->phrase, LIVE_PHRASE_MAX, 0);
        break;
    }
    case LIVE_T_MIC: case LIVE_T_SPK:
        m->u.audio.seq = r32(&r); m->u.audio.flags = r8(&r); m->u.audio.pcm = take(&r, LIVE_PCM_BYTES);
        break;
    case LIVE_T_STATS: {
        struct live_stats *s = &m->u.stats;
        s->t_ms = r32(&r); s->mic_db = ri16(&r); s->spk_db = ri16(&r); s->echo_db = ri16(&r);
        s->jb_depth = r16(&r); s->gap_max_ms = r16(&r); s->flags = r8(&r);
        s->mic_sent = r32(&r); s->mic_dropped = r32(&r); s->spk_rx = r32(&r); s->spk_played = r32(&r);
        s->spk_lost = r32(&r); s->spk_late = r32(&r);
        break;
    }
    case LIVE_T_START: break;
    case LIVE_T_ACCEPT: m->u.accept.session = r32(&r); break;
    case LIVE_T_STATE: m->u.state.state = r8(&r); break;
    case LIVE_T_CAPTION:
        m->u.caption.role = r8(&r); m->u.caption.flags = r8(&r); rstr(&r, m->u.caption.text, LIVE_CAPTION_MAX, 1);
        break;
    default: { uint8_t t = m->type; memset(m, 0, sizeof *m); m->type = t; return LIVE_UNKNOWN; }
    }
    if (r.bad) { uint8_t t = m->type; memset(m, 0, sizeof *m); m->type = t; return LIVE_BAD; }
    return LIVE_OK;                                     /* r.at < n: a later version's fields, ignored */
}

const char *live_type_name(int t)
{
    switch (t) {
    case LIVE_T_HELLO: return "HELLO"; case LIVE_T_PING: return "PING"; case LIVE_T_PONG: return "PONG";
    case LIVE_T_END: return "END"; case LIVE_T_WAKE: return "WAKE"; case LIVE_T_MIC: return "MIC";
    case LIVE_T_STATS: return "STATS"; case LIVE_T_START: return "START"; case LIVE_T_ACCEPT: return "ACCEPT";
    case LIVE_T_SPK: return "SPK"; case LIVE_T_STATE: return "STATE"; case LIVE_T_CAPTION: return "CAPTION";
    }
    return "?";
}

const char *live_reason_name(int r)
{
    static const char *const names[] = { "none", "idle", "bye", "button", "stop_word", "muted", "cap", "link",
                                         "fallback", "error", "wake_other", "timeout", "busy", "provider", "shutdown" };
    return r >= 0 && r < (int)(sizeof names / sizeof *names) ? names[r] : names[0];
}

/* ---------------------------------------------------------------- the link */

/* What the Echo takes from the bridge: both ways' types and the bridge's own.  WAKE, MIC, STATS (ours) and anything
 * a later version added are skipped unread */
static int takes(uint8_t t)
{
    switch (t) {
    case LIVE_T_HELLO: case LIVE_T_PING: case LIVE_T_PONG: case LIVE_T_END:
    case LIVE_T_START: case LIVE_T_ACCEPT: case LIVE_T_SPK: case LIVE_T_STATE: case LIVE_T_CAPTION:
        return 1;
    }
    return 0;
}

static int zero_key(const uint8_t k[32]) { static const uint8_t zero[32]; return !crypto_verify32(k, zero); }

void live_link_server(struct live_link *l, const uint8_t psk[32], const struct live_hello *ours)
{
    memset(l, 0, sizeof *l);
    l->st = LIVE_LINK_HS;
    memcpy(l->psk, psk, 32);
    l->no_key = zero_key(psk);                          /* a key wiped or never made opens nothing */
    l->ours = *ours;
    noise_nn_responder_init(&l->hs, LIVE_PROLOGUE, sizeof LIVE_PROLOGUE - 1);
}

/* tx_open is the one word the receiving side writes for the sending side: stored with release once the cipher it
 * set up (Split, our HELLO's nonce) is complete, read with acquire, so a sender on another thread that sees the
 * link open sees that cipher too and never a stale nonce (one used twice is the end of ChaChaPoly) */
int live_link_open(const struct live_link *l) { return __atomic_load_n(&l->tx_open, __ATOMIC_ACQUIRE); }

/* plaintext -> frame, by the sending side's cipher.  Noise keeps the last nonce (2^64 - 1) out of use */
static size_t seal(struct noise_cs *tx, const uint8_t *pt, size_t n, uint8_t *out, size_t cap)
{
    if (!n || n > LIVE_PLAIN_MAX || cap < 2 + n + NOISE_TAG || tx->n == UINT64_MAX) return 0;
    size_t len = noise_encrypt(tx, pt, n, out + 2);
    out[0] = (uint8_t)(len >> 8); out[1] = (uint8_t)len;
    return 2 + len;
}

size_t live_link_seal(struct live_link *l, const struct live_msg *m, uint8_t *out, size_t cap)
{
    uint8_t pt[LIVE_PLAIN_MAX];
    if (!live_link_open(l)) return 0;
    size_t n = live_encode(m, pt, sizeof pt);
    size_t r = n ? seal(&l->tx, pt, n, out, cap) : 0;
    crypto_wipe(pt, sizeof pt);
    return r;
}

static void forget_handshake(struct live_link *l)
{
    crypto_wipe(&l->hs, sizeof l->hs);
    crypto_wipe(l->psk, sizeof l->psk);
}

static int close_ev(struct live_link *l, struct live_event *ev, const char *why, int refuse)
{
    static const uint8_t refusal[2];                    /* an empty frame: "not with that key" */
    l->st = LIVE_LINK_DEAD;
    forget_handshake(l);
    ev->kind = LIVE_EV_CLOSE; ev->why = why;
    ev->out = refuse ? refusal : NULL; ev->out_len = refuse ? sizeof refusal : 0;
    return LIVE_EV_CLOSE;
}

/* A whole frame is in l->in: its body is l->in + 2, len bytes */
static int frame(struct live_link *l, size_t len, struct live_event *ev)
{
    const uint8_t *body = l->in + 2;
    if (l->st == LIVE_LINK_HS) {
        uint8_t payload[1];
        /* the key itself too, not only no_key: a link of all zeros (never given to live_link_server) is in this
         * state with no_key 0, and its zero key and zero handshake state would let anyone through */
        if (l->no_key || zero_key(l->psk)) return close_ev(l, ev, "handshake refused: the Echo has no key", 1);
        if (noise_nn_read_msg1(&l->hs, l->psk, body, len, payload) != 0)
            return close_ev(l, ev, "handshake refused: not the Echo's key", 1);
        l->out[0] = 0; l->out[1] = LIVE_HS_LEN;
        size_t n = 2 + noise_nn_write_msg2(&l->hs, NULL, 0, l->out + 2, &l->tx, &l->rx);
        forget_handshake(l);
        struct live_msg h = { .type = LIVE_T_HELLO }; uint8_t pt[LIVE_HELLO_MAX];
        h.u.hello = l->ours;
        size_t hl = live_encode(&h, pt, sizeof pt), fl = hl ? seal(&l->tx, pt, hl, l->out + n, sizeof l->out - n) : 0;
        if (!fl) return close_ev(l, ev, "our HELLO does not encode (a text not allowed)", 0);
        l->st = LIVE_LINK_HELLO;
        ev->kind = LIVE_EV_SEND; ev->out = l->out; ev->out_len = n + fl;
        return LIVE_EV_SEND;
    }
    if (l->rx.n == UINT64_MAX) return close_ev(l, ev, "receive nonce used up", 0);
    long pl = noise_decrypt(&l->rx, body, len, l->pt);
    if (pl < 1) return close_ev(l, ev, "a frame that does not authenticate", 0);
    uint8_t t = l->pt[0];
    ev->type = t;
    if (l->st == LIVE_LINK_HELLO) {
        if (t != LIVE_T_HELLO) return close_ev(l, ev, "the bridge's first message is not HELLO", 0);
        if (live_decode(l->pt, (size_t)pl, &ev->msg) != LIVE_OK) return close_ev(l, ev, "malformed HELLO", 0);
        const struct live_hello *h = &ev->msg.u.hello;
        if (h->role != LIVE_ROLE_BRIDGE) return close_ev(l, ev, "the peer's HELLO is not a bridge's", 0);
        if (h->min_version > h->version || h->min_version > LIVE_VERSION || h->version < LIVE_MIN_VERSION)
            return close_ev(l, ev, "no version both sides speak", 0);
        l->version = h->version < LIVE_VERSION ? h->version : LIVE_VERSION;
        l->st = LIVE_LINK_OPEN; __atomic_store_n(&l->tx_open, 1, __ATOMIC_RELEASE);
        ev->kind = LIVE_EV_MSG;
        return LIVE_EV_MSG;
    }
    if (!takes(t)) { ev->kind = LIVE_EV_SKIP; return LIVE_EV_SKIP; }
    if (live_decode(l->pt, (size_t)pl, &ev->msg) != LIVE_OK) return close_ev(l, ev, "malformed message", 0);
    if (t == LIVE_T_HELLO) return close_ev(l, ev, "a second HELLO", 0);
    ev->kind = LIVE_EV_MSG;
    return LIVE_EV_MSG;
}

int live_link_input(struct live_link *l, const uint8_t **data, size_t *len, struct live_event *ev)
{
    ev->kind = LIVE_EV_NEED; ev->out = NULL; ev->out_len = 0; ev->type = 0; ev->why = NULL;
    if (l->st == LIVE_LINK_DEAD) { ev->kind = LIVE_EV_CLOSE; ev->why = "closed"; return LIVE_EV_CLOSE; }
    while (*len) {
        if (l->have < 2) {
            l->in[l->have++] = **data; (*data)++; (*len)--;
            if (l->have < 2) continue;
            size_t fl = (size_t)l->in[0] << 8 | l->in[1];
            if (l->st == LIVE_LINK_HS) {
                /* the handshake's first message carries no payload: exactly 48 bytes, or it is no client of ours */
                if (fl != LIVE_HS_LEN) return close_ev(l, ev, "handshake refused: not a Live link client", 1);
            } else if (fl < LIVE_FRAME_MIN || fl > LIVE_FRAME_MAX)
                return close_ev(l, ev, "a frame of a length no message has", 0);
            continue;
        }
        size_t fl = (size_t)l->in[0] << 8 | l->in[1], need = 2 + fl - l->have, n = *len < need ? *len : need;
        memcpy(l->in + l->have, *data, n); l->have += n; *data += n; *len -= n;
        if (l->have == 2 + fl) { l->have = 0; return frame(l, fl, ev); }
    }
    return LIVE_EV_NEED;
}

/* All of it, then dead: wiped, it would be a link in its handshake (LIVE_LINK_HS is 0) with a zero key and a zero
 * handshake state, which a caller that feeds it by mistake must not turn into an open door */
void live_link_wipe(struct live_link *l)
{
    crypto_wipe(l, sizeof *l);
    l->st = LIVE_LINK_DEAD;
}
