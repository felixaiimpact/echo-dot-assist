/* What the Live link's fuzz targets share (tests/unit/livefuzz_*.c, `make unit-livefuzz` in live/live.mk; libFuzzer,
 * ASan and UBSan, or MSan):
 *   - noise.c's randomness, made a sequence each input starts again (ws_random: hassmic's is ws.c's), so that an input
 *     a run found does the same again;
 *   - tests/live_vectors read (the PSK, both ephemeral keys, the transcript's frames, the messages by kind), and seeds
 *     for a corpus made of them ($LIVEFUZZ_SEEDS, as unit-plugfuzz's PLUGFUZZ_SEEDS);
 *   - the bridge's end of the handshake written again here from the Noise specification (rev 34, NNpsk0), on hash.c
 *     and Monocypher only and not on noise.c, so that a harness talks to the Echo's responder as a second
 *     implementation would, and checks it against the transcript of tests/live_vectors (which python's noiseprotocol
 *     made) before it starts;
 *   - the message format as a table (docs/live.md "Messages") with a decoder and a text rule of their own, written
 *     from the specification and not from live_proto.c, for the harnesses to hold live_decode and live_text_ok to.
 * Everything is static (and may go unused): each harness is one translation unit with live_proto.c, noise.c, hash.c
 * and Monocypher. */
#ifndef LIVEFUZZ_H
#define LIVEFUZZ_H
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "live_proto.h"
#include "hash.h"
#include "../../src/third_party/monocypher.h"

#pragma GCC diagnostic ignored "-Wunused-function"

#define LF_CHECK(c, ...) do { if (!(c)) { fprintf(stderr, "livefuzz: %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); abort(); } } while (0)

/* ---------------------------------------------------------------- randomness: one sequence per input */

static uint64_t lf_rs = 1;
static void lf_seed(uint64_t s) { lf_rs = s * 0x9e3779b97f4a7c15ull ^ 0x2545f4914f6cdd1dull; if (!lf_rs) lf_rs = 1; }
static uint64_t lf_next(void) { lf_rs ^= lf_rs << 13; lf_rs ^= lf_rs >> 7; lf_rs ^= lf_rs << 17; return lf_rs; }
void ws_random(void *out, size_t len)
{
    uint8_t *o = out;
    for (size_t i = 0; i < len; i++) o[i] = (uint8_t)(lf_next() >> 29);
}

/* ---------------------------------------------------------------- tests/live_vectors */

struct lf_frame { char dir[4], name[48]; uint8_t b[LIVE_WIRE_MAX]; size_t n; };
static struct lf_frame lf_frames[32]; static int lf_nframes;
static uint8_t lf_psk[32], lf_bridge_e[32], lf_echo_e[32];
struct lf_vec { char kind[8], name[48]; uint8_t b[2048]; size_t n; };
static struct lf_vec lf_vecs[128]; static int lf_nvecs;

static size_t lf_unhex(const char *s, uint8_t *out, size_t cap)
{
    size_t n = 0; unsigned v;
    if (!strcmp(s, "-")) return 0;
    while (n < cap && s[0] && s[1] && sscanf(s, "%2x", &v) == 1) { out[n++] = (uint8_t)v; s += 2; }
    return n;
}

static const char *lf_dir(void) { const char *d = getenv("LIVEFUZZ_VECTORS"); return d ? d : "tests/live_vectors"; }

static void lf_load(void)
{
    static char line[16384], a[64], b[64], hex[16384]; char path[600]; FILE *f;
    snprintf(path, sizeof path, "%s/handshake.txt", lf_dir());
    LF_CHECK((f = fopen(path, "r")), "no %s (LIVEFUZZ_VECTORS: tests/live_vectors)", path);
    while (fgets(line, sizeof line, f)) {
        if (line[0] == '#' || line[0] == '\n') continue;
        if (sscanf(line, "%63s %16383s", a, hex) != 2) continue;
        if (!strcmp(a, "psk")) lf_unhex(hex, lf_psk, 32);
        else if (!strcmp(a, "bridge_ephemeral")) lf_unhex(hex, lf_bridge_e, 32);
        else if (!strcmp(a, "echo_ephemeral")) lf_unhex(hex, lf_echo_e, 32);
        else if ((!strcmp(a, "c2s") || !strcmp(a, "s2c")) && lf_nframes < 32 && sscanf(line, "%63s %63s %16383s", a, b, hex) == 3) {
            struct lf_frame *fr = &lf_frames[lf_nframes++];
            snprintf(fr->dir, sizeof fr->dir, "%.3s", a); snprintf(fr->name, sizeof fr->name, "%.47s", b);
            fr->n = lf_unhex(hex, fr->b, sizeof fr->b);
        }
    }
    fclose(f);
    snprintf(path, sizeof path, "%s/messages.txt", lf_dir());
    LF_CHECK((f = fopen(path, "r")), "no %s", path);
    while (fgets(line, sizeof line, f) && lf_nvecs < 128) {
        if (line[0] == '#' || line[0] == '\n') continue;
        struct lf_vec *v = &lf_vecs[lf_nvecs]; char *last = strrchr(line, ' ');
        if (sscanf(line, "%7s %47s", v->kind, v->name) != 2 || !last) continue;
        last[strcspn(last, "\n")] = 0;
        v->n = lf_unhex(last + 1, v->b, sizeof v->b);
        lf_nvecs++;
    }
    fclose(f);
    LF_CHECK(lf_nframes >= 4 && lf_nvecs >= 40, "tests/live_vectors: %d frames, %d messages", lf_nframes, lf_nvecs);
}

static const struct lf_frame *lf_frame_named(const char *name)
{
    for (int i = 0; i < lf_nframes; i++) if (!strcmp(lf_frames[i].name, name)) return &lf_frames[i];
    LF_CHECK(0, "no frame %s in handshake.txt", name);
    return NULL;
}

/* a seed file of the corpus: DIR/NAME */
static void lf_seed_file(const char *dir, const char *name, const uint8_t *p, size_t n)
{
    char path[600]; FILE *f;
    snprintf(path, sizeof path, "%s/seed-%s", dir, name);
    if ((f = fopen(path, "wb"))) { fwrite(p, 1, n, f); fclose(f); }
}

/* ---------------------------------------------------------------- the bridge's end of NNpsk0, from the specification */

struct lf_cs { uint8_t k[32]; uint64_t n; };
struct lf_ini { uint8_t h[32], ck[32], k[32]; uint64_t n; uint8_t e[32], e_pub[32]; struct lf_cs tx, rx; };

static void lf_mix_hash(struct lf_ini *s, const void *d, size_t n)
{
    struct sha256 c; sha256_init(&c); sha256_update(&c, s->h, 32); if (n) sha256_update(&c, d, n); sha256_final(&c, s->h);
}
/* HKDF(chaining_key, input_key_material, num_outputs), section 4.3 */
static void lf_hkdf(const uint8_t ck[32], const void *ikm, size_t n, uint8_t o1[32], uint8_t o2[32], uint8_t *o3)
{
    uint8_t temp[32], c;
    hmac_sha256(ck, 32, ikm, n, NULL, 0, temp);
    c = 1; hmac_sha256(temp, 32, &c, 1, NULL, 0, o1);
    c = 2; hmac_sha256(temp, 32, o1, 32, &c, 1, o2);
    if (o3) { c = 3; hmac_sha256(temp, 32, o2, 32, &c, 1, o3); }
}
static void lf_mix_key(struct lf_ini *s, const void *ikm, size_t n)
{
    uint8_t ck[32], k[32];
    lf_hkdf(s->ck, ikm, n, ck, k, NULL);
    memcpy(s->ck, ck, 32); memcpy(s->k, k, 32); s->n = 0;
}
/* ChaChaPoly's nonce: 32 bits of zeros, then the counter, 64 bits little-endian (section 12.3) */
static void lf_aead_seal(const uint8_t k[32], uint64_t n, const uint8_t *ad, size_t adn, const uint8_t *pt, size_t len, uint8_t *out)
{
    crypto_aead_ctx c; uint8_t nonce[12] = { 0 };
    for (int i = 0; i < 8; i++) nonce[4 + i] = (uint8_t)(n >> (8 * i));
    crypto_aead_init_ietf(&c, k, nonce);
    crypto_aead_write(&c, out, out + len, ad, adn, pt, len);
}
static int lf_aead_open(const uint8_t k[32], uint64_t n, const uint8_t *ad, size_t adn, const uint8_t *ct, size_t len, uint8_t *out)
{
    crypto_aead_ctx c; uint8_t nonce[12] = { 0 };
    if (len < 16) return -1;
    for (int i = 0; i < 8; i++) nonce[4 + i] = (uint8_t)(n >> (8 * i));
    crypto_aead_init_ietf(&c, k, nonce);
    return crypto_aead_read(&c, out, ct + len - 16, ad, adn, ct, len - 16);
}

/* Initialize(), the prologue, then "psk" (MixKeyAndHash) */
static void lf_ini_start(struct lf_ini *s, const uint8_t psk[32], const uint8_t e[32])
{
    static const char name[] = "Noise_NNpsk0_25519_ChaChaPoly_SHA256";          /* 36 bytes > HASHLEN: hashed */
    uint8_t ck[32], th[32];
    memset(s, 0, sizeof *s);
    sha256(name, sizeof name - 1, s->h);
    memcpy(s->ck, s->h, 32);
    lf_mix_hash(s, LIVE_PROLOGUE, sizeof LIVE_PROLOGUE - 1);
    lf_hkdf(s->ck, psk, 32, ck, th, s->k);
    memcpy(s->ck, ck, 32); lf_mix_hash(s, th, 32); s->n = 0;
    memcpy(s->e, e, 32); crypto_x25519_public_key(s->e_pub, e);
}
/* -> e (and, with a PSK, MixKey(e.public_key)), EncryptAndHash of no payload: the frame of message 1 (50 bytes) */
static size_t lf_ini_msg1(struct lf_ini *s, uint8_t out[2 + LIVE_HS_LEN])
{
    out[0] = 0; out[1] = LIVE_HS_LEN;
    memcpy(out + 2, s->e_pub, 32);
    lf_mix_hash(s, s->e_pub, 32); lf_mix_key(s, s->e_pub, 32);
    lf_aead_seal(s->k, s->n++, s->h, 32, NULL, 0, out + 34);
    lf_mix_hash(s, out + 34, 16);
    return 2 + LIVE_HS_LEN;
}
/* <- e, ee, then DecryptAndHash of no payload, Split(): 0, -1 if message 2 does not authenticate */
static int lf_ini_msg2(struct lf_ini *s, const uint8_t *body, size_t len)
{
    uint8_t dh[32], k1[32], k2[32];
    if (len != LIVE_HS_LEN) return -1;
    lf_mix_hash(s, body, 32); lf_mix_key(s, body, 32);
    crypto_x25519(dh, s->e, body); lf_mix_key(s, dh, 32);
    if (lf_aead_open(s->k, s->n++, s->h, 32, body + 32, 16, NULL)) return -1;
    lf_mix_hash(s, body + 32, 16);
    lf_hkdf(s->ck, NULL, 0, k1, k2, NULL);
    memcpy(s->tx.k, k1, 32); s->tx.n = 0; memcpy(s->rx.k, k2, 32); s->rx.n = 0;
    return 0;
}
static size_t lf_seal_frame(struct lf_cs *c, const uint8_t *pt, size_t n, uint8_t *out)
{
    lf_aead_seal(c->k, c->n++, NULL, 0, pt, n, out + 2);
    out[0] = (uint8_t)((n + 16) >> 8); out[1] = (uint8_t)(n + 16);
    return 2 + n + 16;
}
static long lf_open_frame(struct lf_cs *c, const uint8_t *body, size_t len, uint8_t *pt)
{
    if (len < 16 || lf_aead_open(c->k, c->n, NULL, 0, body, len, pt)) return -1;
    c->n++;
    return (long)(len - 16);
}

/* The initiator against the transcript: message 1 from the vectors' keys is the vector's, the Echo's answer from
 * the vector authenticates, and the bridge's HELLO sealed here is the vector's frame */
static void lf_ini_selfcheck(void)
{
    struct lf_ini s; uint8_t m1[2 + LIVE_HS_LEN], out[LIVE_WIRE_MAX], pt[LIVE_PLAIN_MAX];
    const struct lf_frame *h1 = lf_frame_named("handshake"), *h2 = lf_frame_named("handshake+hello_echo"), *hb = lf_frame_named("hello_bridge");
    lf_ini_start(&s, lf_psk, lf_bridge_e);
    LF_CHECK(lf_ini_msg1(&s, m1) == h1->n && !memcmp(m1, h1->b, h1->n), "the initiator's message 1 is not the vector's");
    LF_CHECK(lf_ini_msg2(&s, h2->b + 2, LIVE_HS_LEN) == 0, "the vector's message 2 does not authenticate at the initiator");
    size_t hl = (size_t)h2->b[2 + LIVE_HS_LEN] << 8 | h2->b[3 + LIVE_HS_LEN];
    LF_CHECK(lf_open_frame(&s.rx, h2->b + 4 + LIVE_HS_LEN, hl, pt) > 0 && pt[0] == LIVE_T_HELLO, "the Echo's HELLO of the vector does not open");
    long pl = 0; struct lf_cs c = { { 0 }, 0 };
    /* the bridge's HELLO: the vector's plaintext is the frame opened with the responder's view of the key */
    memcpy(c.k, s.tx.k, 32);
    LF_CHECK((pl = lf_open_frame(&c, hb->b + 2, hb->n - 2, pt)) > 0, "the vector's bridge HELLO does not open with the initiator's key");
    LF_CHECK(lf_seal_frame(&s.tx, pt, (size_t)pl, out) == hb->n && !memcmp(out, hb->b, hb->n), "the bridge's HELLO sealed here is not the vector's");
}

/* ---------------------------------------------------------------- messages, field by field */

/* a struct's padding is nobody's */
static int lf_msg_eq(const struct live_msg *a, const struct live_msg *b)
{
    if (a->type != b->type) return 0;
    switch (a->type) {
    case LIVE_T_HELLO: {
        const struct live_hello *x = &a->u.hello, *y = &b->u.hello;
        return x->version == y->version && x->min_version == y->min_version && x->role == y->role && x->caps == y->caps &&
               x->accept_ms == y->accept_ms && x->max_session_s == y->max_session_s && !strcmp(x->name, y->name) &&
               !strcmp(x->model, y->model) && !strcmp(x->software, y->software);
    }
    case LIVE_T_PING: case LIVE_T_PONG: return a->u.ping.token == b->u.ping.token;
    case LIVE_T_END: return a->u.end.session == b->u.end.session && a->u.end.reason == b->u.end.reason && !strcmp(a->u.end.detail, b->u.end.detail);
    case LIVE_T_WAKE: {
        const struct live_wake *x = &a->u.wake, *y = &b->u.wake;
        return x->session == y->session && x->origin == y->origin && x->slot == y->slot && x->whispered == y->whispered &&
               x->volume == y->volume && x->score == y->score && x->level == y->level && !strcmp(x->phrase, y->phrase);
    }
    case LIVE_T_MIC: case LIVE_T_SPK:
        return a->u.audio.seq == b->u.audio.seq && a->u.audio.flags == b->u.audio.flags && a->u.audio.pcm && b->u.audio.pcm &&
               !memcmp(a->u.audio.pcm, b->u.audio.pcm, LIVE_PCM_BYTES);
    case LIVE_T_STATS: {
        const struct live_stats *x = &a->u.stats, *y = &b->u.stats;
        return x->t_ms == y->t_ms && x->mic_db == y->mic_db && x->spk_db == y->spk_db && x->echo_db == y->echo_db &&
               x->jb_depth == y->jb_depth && x->gap_max_ms == y->gap_max_ms && x->flags == y->flags && x->mic_sent == y->mic_sent &&
               x->mic_dropped == y->mic_dropped && x->spk_rx == y->spk_rx && x->spk_played == y->spk_played &&
               x->spk_lost == y->spk_lost && x->spk_late == y->spk_late;
    }
    case LIVE_T_START: return 1;
    case LIVE_T_ACCEPT: return a->u.accept.session == b->u.accept.session;
    case LIVE_T_STATE: return a->u.state.state == b->u.state.state;
    case LIVE_T_CAPTION: return a->u.caption.role == b->u.caption.role && a->u.caption.flags == b->u.caption.flags && !strcmp(a->u.caption.text, b->u.caption.text);
    }
    return 0;
}

/* The text rule as the specification words it: well-formed UTF-8 (each code point in its shortest form, no surrogate,
 * none past U+10FFFF), none of U+0000-U+001F, U+007F-U+009F.  Written by the code point, not by table 3-7's byte
 * ranges as live_proto.c's is */
static int lf_char(const uint8_t *s, size_t n, uint32_t *cp)    /* one character's length at s, 0: none */
{
    static const uint32_t least[5] = { 0, 0, 0x80, 0x800, 0x10000 };
    uint8_t b = s[0]; size_t len; uint32_t c;
    if (b < 0x80) { *cp = b; return 1; }
    if ((b & 0xe0) == 0xc0) { len = 2; c = b & 0x1f; }
    else if ((b & 0xf0) == 0xe0) { len = 3; c = b & 0x0f; }
    else if ((b & 0xf8) == 0xf0) { len = 4; c = b & 0x07; }
    else return 0;
    if (len > n) return 0;
    for (size_t j = 1; j < len; j++) { if ((s[j] & 0xc0) != 0x80) return 0; c = c << 6 | (s[j] & 0x3f); }
    if (c < least[len] || c > 0x10ffff || (c >= 0xd800 && c <= 0xdfff)) return 0;
    *cp = c;
    return len;
}
static int lf_control(uint32_t c) { return c <= 0x1f || (c >= 0x7f && c <= 0x9f); }
/* docs/live.md's list of what changes a text unseen, written out from the list (not from live_proto.c) */
static int lf_unseen(uint32_t c)
{
    static const uint32_t r[][2] = { { 0x061c, 0x061c }, { 0x200b, 0x200f }, { 0x2028, 0x2029 }, { 0x202a, 0x202e },
                                     { 0x2066, 0x2069 }, { 0xfeff, 0xfeff }, { 0xe0000, 0xe007f }, { 0xfdd0, 0xfdef } };
    for (unsigned i = 0; i < sizeof r / sizeof *r; i++) if (c >= r[i][0] && c <= r[i][1]) return 1;
    for (uint32_t p = 0; p <= 16; p++) if (c == (p << 16 | 0xfffe) || c == (p << 16 | 0xffff)) return 1;
    return 0;
}
static int lf_text_ok(const uint8_t *s, size_t n)
{
    for (size_t i = 0; i < n; ) {
        uint32_t c; size_t k = lf_char(s + i, n - i, &c);
        if (!k || lf_control(c) || lf_unseen(c)) return 0;
        i += k;
    }
    return 1;
}

/* The table of docs/live.md "Messages": per type its fields in order.  b u8, h u16, i i16, I u32, s text (u8 length),
 * S text (u16 length), p 640 bytes of PCM; lim: the texts' limits in order */
struct lf_type { uint8_t t; const char *f; uint16_t lim[3]; };
static const struct lf_type lf_types[] = {
    { LIVE_T_HELLO, "bbbIhhsss", { LIVE_NAME_MAX, LIVE_MODEL_MAX, LIVE_SOFTWARE_MAX } },
    { LIVE_T_PING, "I", { 0 } }, { LIVE_T_PONG, "I", { 0 } },
    { LIVE_T_END, "Ibs", { LIVE_DETAIL_MAX } },
    { LIVE_T_WAKE, "Ibbbbiis", { LIVE_PHRASE_MAX } },
    { LIVE_T_MIC, "Ibp", { 0 } },
    { LIVE_T_STATS, "IiiihhbIIIIII", { 0 } },
    { LIVE_T_START, "", { 0 } },
    { LIVE_T_ACCEPT, "I", { 0 } },
    { LIVE_T_SPK, "Ibp", { 0 } },
    { LIVE_T_STATE, "b", { 0 } },
    { LIVE_T_CAPTION, "bbS", { LIVE_CAPTION_MAX } },
};
static const struct lf_type *lf_type_of(uint8_t t)
{
    for (size_t i = 0; i < sizeof lf_types / sizeof *lf_types; i++) if (lf_types[i].t == t) return &lf_types[i];
    return NULL;
}
/* the specification's reading of a plaintext: 1 well-formed (*end: where its fields end), 0 malformed, -1 a type of
 * no version known here */
static int lf_ref_decode(const uint8_t *p, size_t n, size_t *end)
{
    const struct lf_type *t; size_t at = 1; int texts = 0;
    if (!n) return 0;
    if (!(t = lf_type_of(p[0]))) return -1;
    for (const char *f = t->f; *f; f++) {
        size_t w = *f == 'b' ? 1 : *f == 'h' || *f == 'i' ? 2 : *f == 'I' ? 4 : *f == 'p' ? LIVE_PCM_BYTES : *f == 's' ? 1 : 2;
        if (n - at < w) return 0;
        if (*f == 's' || *f == 'S') {
            size_t len = p[at] | (*f == 'S' ? (size_t)p[at + 1] << 8 : 0);
            at += w;
            if (len > t->lim[texts++] || n - at < len || !lf_text_ok(p + at, len)) return 0;
            at += len;
        } else at += w;
    }
    *end = at;
    return 1;
}

/* What the Echo takes from the bridge (docs/live.md: both ways' and the bridge's types) */
static int lf_echo_takes(uint8_t t)
{
    return t == LIVE_T_HELLO || t == LIVE_T_PING || t == LIVE_T_PONG || t == LIVE_T_END || (t >= LIVE_T_START && t <= LIVE_T_CAPTION);
}

/* A message of the type a selects, its fields from the bytes at *p (*n left, taken from the front): numbers as they
 * come, a text as a length byte and that many bytes (past the field's array: the array whole, without its NUL, which
 * live_encode must refuse without reading past it), the PCM as pcm or, with the top bit of the type byte, none */
static void lf_build(struct live_msg *m, const uint8_t **p, size_t *n, const uint8_t *pcm)
{
#define LF_TAKE(dst) do { uint8_t tmp_[8] = { 0 }; size_t w_ = sizeof(dst), k_ = *n < w_ ? *n : w_; memcpy(tmp_, *p, k_); *p += k_; *n -= k_; \
                          uint64_t v_ = 0; for (size_t j_ = 0; j_ < w_; j_++) v_ |= (uint64_t)tmp_[j_] << (8 * j_); (dst) = (__typeof__(dst))v_; } while (0)
    uint8_t sel = 0; memset(m, 0, sizeof *m);
    LF_TAKE(sel);
    m->type = lf_types[(sel & 0x7f) % (sizeof lf_types / sizeof *lf_types)].t;
    if ((sel & 0x7f) >= 96) m->type = sel & 0x7f ? (uint8_t)(sel * 37) : 0;          /* now and then a type of no version */
    char *texts[3] = { 0 }; size_t caps[3] = { 0 }; int nt = 0;
    switch (m->type) {
    case LIVE_T_HELLO: { struct live_hello *h = &m->u.hello;
        LF_TAKE(h->version); LF_TAKE(h->min_version); LF_TAKE(h->role); LF_TAKE(h->caps); LF_TAKE(h->accept_ms); LF_TAKE(h->max_session_s);
        texts[0] = h->name; caps[0] = sizeof h->name; texts[1] = h->model; caps[1] = sizeof h->model; texts[2] = h->software; caps[2] = sizeof h->software; nt = 3;
        break; }
    case LIVE_T_PING: case LIVE_T_PONG: LF_TAKE(m->u.ping.token); break;
    case LIVE_T_END: LF_TAKE(m->u.end.session); LF_TAKE(m->u.end.reason); texts[0] = m->u.end.detail; caps[0] = sizeof m->u.end.detail; nt = 1; break;
    case LIVE_T_WAKE: { struct live_wake *k = &m->u.wake;
        LF_TAKE(k->session); LF_TAKE(k->origin); LF_TAKE(k->slot); LF_TAKE(k->whispered); LF_TAKE(k->volume); LF_TAKE(k->score); LF_TAKE(k->level);
        texts[0] = k->phrase; caps[0] = sizeof k->phrase; nt = 1;
        break; }
    case LIVE_T_MIC: case LIVE_T_SPK: LF_TAKE(m->u.audio.seq); LF_TAKE(m->u.audio.flags); m->u.audio.pcm = sel & 0x80 ? NULL : pcm; break;
    case LIVE_T_STATS: { struct live_stats *s = &m->u.stats;
        LF_TAKE(s->t_ms); LF_TAKE(s->mic_db); LF_TAKE(s->spk_db); LF_TAKE(s->echo_db); LF_TAKE(s->jb_depth); LF_TAKE(s->gap_max_ms); LF_TAKE(s->flags);
        LF_TAKE(s->mic_sent); LF_TAKE(s->mic_dropped); LF_TAKE(s->spk_rx); LF_TAKE(s->spk_played); LF_TAKE(s->spk_lost); LF_TAKE(s->spk_late);
        break; }
    case LIVE_T_ACCEPT: LF_TAKE(m->u.accept.session); break;
    case LIVE_T_STATE: LF_TAKE(m->u.state.state); break;
    case LIVE_T_CAPTION: LF_TAKE(m->u.caption.role); LF_TAKE(m->u.caption.flags); texts[0] = m->u.caption.text; caps[0] = sizeof m->u.caption.text; nt = 1; break;
    }
    for (int i = 0; i < nt; i++) {
        size_t len = 0;
        if (m->type == LIVE_T_CAPTION) { uint16_t l16 = 0; LF_TAKE(l16); len = l16; } else { uint8_t l8 = 0; LF_TAKE(l8); len = l8; }
        if (len > *n) len = *n;
        if (len >= caps[i]) { memcpy(texts[i], *p, caps[i] <= *n ? caps[i] : *n); if (*n < caps[i]) memset(texts[i] + *n, 'x', caps[i] - *n); }
        else { memcpy(texts[i], *p, len); texts[i][len] = 0; }
        *p += len; *n -= len;
    }
#undef LF_TAKE
}

#endif
