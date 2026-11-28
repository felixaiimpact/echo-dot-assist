/* The Live link's codec and framing (src/hassmic/live_proto.c) under ASan and UBSan: every message of
 * tests/live_vectors/messages.txt written and read back byte for byte as the Python reference (tests/livelink.py) has
 * them, cut at every length, every bit and byte changed, random messages; the link of handshake.txt fed whole, byte
 * by byte and in random pieces, every byte of every frame changed, frames forged with the bridge's key (a copy of the
 * link's receiving cipher sends what the bridge would), refusals, versions, skips, the nonces at their end.  A read
 * past a buffer ends the test.  Usage: live_proto_test <tests/live_vectors> */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include "live_proto.h"
#include "hash.h"
#include "../../src/third_party/monocypher.h"

/* noise.c takes its randomness from ws.c, which brings TLS and sockets along: the test's own */
void ws_random(void *out, size_t len)
{
    if (getrandom(out, len, 0) != (ssize_t)len) abort();
}

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* a deterministic random sequence: a failure repeats */
static uint64_t rs = 0x9e3779b97f4a7c15ull;
static uint32_t rnd(void) { rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17; return (uint32_t)(rs >> 16); }

static size_t unhex(const char *s, uint8_t *out, size_t cap)
{
    size_t n = 0;
    if (!strcmp(s, "-")) return 0;
    for (; s[0] && s[1] && s[0] != '\n'; s += 2) {
        unsigned v;
        if (n == cap || sscanf(s, "%2x", &v) != 1) { printf("bad hex in the vectors\n"); exit(2); }
        out[n++] = (uint8_t)v;
    }
    return n;
}

/* ---------------------------------------------------------------- the messages by name (tests/live_vectors/gen.py OK) */

static uint8_t pcms[3][LIVE_PCM_BYTES], silence[LIVE_PCM_BYTES];
static const uint8_t *pcm(int seed)
{
    for (int i = 0; i < LIVE_PCM_BYTES; i++) pcms[seed][i] = (uint8_t)((7 * i + seed) & 0xff);
    return pcms[seed];
}
static void rep(char *out, const char *s, int times) { out[0] = 0; while (times--) strcat(out, s); }

static int build(const char *name, struct live_msg *m)
{
    memset(m, 0, sizeof *m);
#define IS(x) (!strcmp(name, x))
#define HELLO(...) do { m->type = LIVE_T_HELLO; struct live_hello h = { __VA_ARGS__ }; m->u.hello = h; } while (0)
#define WAKE(...) do { m->type = LIVE_T_WAKE; struct live_wake k = { __VA_ARGS__ }; m->u.wake = k; } while (0)
#define STATS(...) do { m->type = LIVE_T_STATS; struct live_stats s = { __VA_ARGS__ }; m->u.stats = s; } while (0)
#define END(s, r, d) do { m->type = LIVE_T_END; m->u.end.session = s; m->u.end.reason = r; strcpy(m->u.end.detail, d); } while (0)
#define AUDIO(t, s, f, p) do { m->type = t; m->u.audio.seq = s; m->u.audio.flags = f; m->u.audio.pcm = p; } while (0)
#define CAPTION(r, f, t) do { m->type = LIVE_T_CAPTION; m->u.caption.role = r; m->u.caption.flags = f; strcpy(m->u.caption.text, t); } while (0)
    if (IS("hello_echo")) HELLO(1, 1, LIVE_ROLE_ECHO, LIVE_CAP_START | LIVE_CAP_CAPTION, 3000, 900, "echo-show-8-5695c4", "athena", "hassmic 2026.11.27.120000");
    else if (IS("hello_bridge")) HELLO(1, 1, LIVE_ROLE_BRIDGE, 0, 0, 1800, "live-bridge", "gpt-live-1.1", "hassmic-live-bridge 0.1");
    else if (IS("hello_max")) {
        HELLO(7, 2, LIVE_ROLE_ECHO, 0xffffffffu, 0xffff, 0xffff, "", "", "");
        rep(m->u.hello.name, "n", 64); rep(m->u.hello.model, "m", 32); rep(m->u.hello.software, "\xe2\x82\xac", 21); strcat(m->u.hello.software, "s");
    }
    else if (IS("hello_empty")) HELLO(1, 1, LIVE_ROLE_BRIDGE, 0, 0, 0, "", "", "");
    else if (IS("ping")) { m->type = LIVE_T_PING; m->u.ping.token = 0x01020304; }
    else if (IS("pong_max")) { m->type = LIVE_T_PONG; m->u.ping.token = 0xffffffffu; }
    else if (IS("end_bye")) END(1, LIVE_END_BYE, "");
    else if (IS("end_busy")) END(0, LIVE_END_BUSY, "a session runs");
    else if (IS("end_detail_max")) { END(0xdeadbeefu, LIVE_END_FALLBACK, ""); rep(m->u.end.detail, "\xc3\xbc", 64); }
    else if (IS("end_reason_unknown")) END(5, 200, "");
    else if (IS("wake_word")) WAKE(1, LIVE_ORIGIN_WAKE, 1, 0, 60, 1873, -2650, "alexa");
    else if (IS("wake_button")) WAKE(2, LIVE_ORIGIN_BUTTON, LIVE_U8_NONE, LIVE_U8_NONE, LIVE_U8_NONE, LIVE_DB_NONE, LIVE_DB_NONE, "");
    else if (IS("wake_bridge")) WAKE(3, LIVE_ORIGIN_BRIDGE, LIVE_U8_NONE, 1, 100, -1, 32767, "Computer");
    else if (IS("wake_phrase_max")) { WAKE(4, LIVE_ORIGIN_WAKE, 0, 0, 0, 0, 0, ""); rep(m->u.wake.phrase, "\xe6\x97\xa5", 21); strcat(m->u.wake.phrase, "x"); }
    else if (IS("mic")) AUDIO(LIVE_T_MIC, 0, 0, pcm(0));
    else if (IS("mic_flags")) AUDIO(LIVE_T_MIC, 0xfffffffeu, LIVE_MIC_FAR | LIVE_MIC_DOUBLE_TALK, pcm(1));
    else if (IS("spk")) AUDIO(LIVE_T_SPK, 7, 0, pcm(2));
    else if (IS("spk_fill")) AUDIO(LIVE_T_SPK, 8, LIVE_SPK_FILL, silence);
    else if (IS("stats")) STATS(1234, -2500, -1800, -3300, 5, 42, LIVE_STATS_DUCKING, 61, 1, 60, 58, 2, 1);
    else if (IS("stats_none")) STATS(0, LIVE_DB_NONE, LIVE_DB_NONE, LIVE_DB_NONE, 0, 0, 0, 0, 0, 0, 0, 0, 0);
    else if (IS("stats_max")) STATS(0xffffffffu, 32767, 32767, 32767, 0xffff, 0xffff, 0xff, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu, 0xffffffffu);
    else if (IS("start")) m->type = LIVE_T_START;
    else if (IS("accept")) { m->type = LIVE_T_ACCEPT; m->u.accept.session = 1; }
    else if (IS("state_listening")) { m->type = LIVE_T_STATE; m->u.state.state = LIVE_STATE_LISTENING; }
    else if (IS("state_thinking")) { m->type = LIVE_T_STATE; m->u.state.state = LIVE_STATE_THINKING; }
    else if (IS("state_speaking")) { m->type = LIVE_T_STATE; m->u.state.state = LIVE_STATE_SPEAKING; }
    else if (IS("state_unknown")) { m->type = LIVE_T_STATE; m->u.state.state = 9; }
    else if (IS("caption_user")) CAPTION(LIVE_CAPTION_USER, 0, "turn on the light");
    else if (IS("caption_final")) CAPTION(LIVE_CAPTION_ASSISTANT, LIVE_CAPTION_FINAL, "Gr\xc3\xbc\xc3\x9f dich! \xf0\x9f\x8c\x9e");
    else if (IS("caption_edges")) CAPTION(LIVE_CAPTION_ASSISTANT, 0, "~\xc2\xa0\xed\x9f\xbf\xee\x80\x80\xef\xbf\xbd\xf4\x8f\xbf\xbd");
    else if (IS("caption_beside")) CAPTION(LIVE_CAPTION_USER, 0, "\xd8\x9b\xd8\x9d\xe2\x80\x8a\xe2\x80\x90\xe2\x80\xa7\xe2\x80\xaf\xe2\x81\xa5"
                                                                "\xe2\x81\xaa\xef\xb7\x8f\xef\xb7\xb0\xef\xbb\xbe\xef\xbc\x80\xf0\x9f\xbf\xbd"
                                                                "\xf3\x9f\xbf\xbd\xf3\xa0\x82\x80\xf4\x8f\xbf\xbd");
    else if (IS("caption_max")) { CAPTION(LIVE_CAPTION_ASSISTANT, 0, ""); rep(m->u.caption.text, "\xc3\xa4", 480); }
    else if (IS("caption_empty")) CAPTION(LIVE_CAPTION_USER, LIVE_CAPTION_FINAL, "");
    else return 0;
    return 1;
}

/* field by field: a struct's padding is nobody's */
static int msg_eq(const struct live_msg *a, const struct live_msg *b)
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

/* What a message that decodes must hold to: written again it is the bytes it was read from, up to where its fields
 * end (the rest a later version's), and those decode to it again */
static void canonical(const uint8_t *p, size_t n, const char *what)
{
    struct live_msg m, m2; uint8_t out[LIVE_PLAIN_MAX];
    int rc = live_decode(p, n, &m);
    if (rc != LIVE_OK) return;
    size_t k = live_encode(&m, out, sizeof out);
    CHECK(k && k <= n && !memcmp(out, p, k), "%s: decoded, not written back as it came (%zu of %zu)", what, k, n);
    CHECK(live_decode(out, k, &m2) == LIVE_OK && msg_eq(&m, &m2), "%s: written, does not read back", what);
}

/* ---------------------------------------------------------------- messages.txt */

struct vec { char kind[8], name[48], base[48]; uint8_t b[2048]; size_t n; };
static struct vec vecs[256]; static int nvec;

static void load_messages(const char *dir)
{
    char path[512], line[8192]; snprintf(path, sizeof path, "%s/messages.txt", dir);
    FILE *f = fopen(path, "r");
    if (!f) { printf("no %s\n", path); exit(2); }
    while (fgets(line, sizeof line, f)) {
        if (line[0] == '#' || line[0] == '\n') continue;
        struct vec *v = &vecs[nvec++]; char hex[sizeof line];
        if (!strncmp(line, "ext ", 4)) {
            if (sscanf(line, "%7s %47s %47s %8191s", v->kind, v->name, v->base, hex) != 4) { printf("bad line: %s", line); exit(2); }
        } else if (sscanf(line, "%7s %47s %8191s", v->kind, v->name, hex) != 3) { printf("bad line: %s", line); exit(2); }
        v->n = unhex(hex, v->b, sizeof v->b);
    }
    fclose(f);
}

static void test_vectors(void)
{
    int ok = 0, ext = 0, unk = 0, bad = 0;
    for (int i = 0; i < nvec; i++) {
        struct vec *v = &vecs[i]; struct live_msg want, got; uint8_t out[LIVE_PLAIN_MAX];
        if (!strcmp(v->kind, "ok")) {
            ok++;
            CHECK(build(v->name, &want), "%s: no such message here (tests/live_vectors/gen.py OK and build() differ)", v->name);
            size_t n = live_encode(&want, out, sizeof out);
            CHECK(n == v->n && !memcmp(out, v->b, n), "%s: encodes to other bytes than the vector", v->name);
            CHECK(live_decode(v->b, v->n, &got) == LIVE_OK && msg_eq(&got, &want), "%s: the vector does not decode to it", v->name);
            /* every shorter cut is refused: every field is required, a text's bytes too */
            for (size_t k = 0; k < v->n; k++) CHECK(live_decode(v->b, k, &got) == LIVE_BAD, "%s cut to %zu decodes", v->name, k);
            /* every buffer too small is refused by the encoder, the right one taken */
            for (size_t c = 0; c < n; c++) CHECK(live_encode(&want, out, c) == 0, "%s encoded into %zu bytes", v->name, c);
            CHECK(live_encode(&want, out, n) == n, "%s: not into exactly its length", v->name);
            /* every bit, every byte changed */
            uint8_t b[2048];
            for (size_t k = 0; k < v->n; k++) {
                for (int bit = 0; bit < 9; bit++) {
                    memcpy(b, v->b, v->n); b[k] ^= bit < 8 ? (uint8_t)(1 << bit) : 0xff;
                    canonical(b, v->n, v->name);
                }
            }
        } else if (!strcmp(v->kind, "ext")) {
            ext++;
            CHECK(build(v->base, &want), "%s: no base %s", v->name, v->base);
            CHECK(live_decode(v->b, v->n, &got) == LIVE_OK && msg_eq(&got, &want), "%s: does not decode to %s", v->name, v->base);
        } else if (!strcmp(v->kind, "unknown")) {
            unk++;
            CHECK(live_decode(v->b, v->n, &got) == LIVE_UNKNOWN && got.type == v->b[0], "%s: not unknown", v->name);
        } else if (!strcmp(v->kind, "bad")) {
            bad++;
            CHECK(live_decode(v->b, v->n, &got) == LIVE_BAD, "%s: decodes", v->name);
        } else CHECK(0, "a vector of kind %s", v->kind);
    }
    CHECK(ok >= 30 && ext && unk && bad >= 30, "too few vectors (%d ok, %d ext, %d unknown, %d bad)", ok, ext, unk, bad);
    printf("vectors: %d messages, %d extended, %d unknown, %d refused (each cut, each bit changed)\n", ok, ext, unk, bad);
}

/* ---------------------------------------------------------------- the encoder's refusals, texts */

static void test_encoder(void)
{
    struct live_msg m; uint8_t out[LIVE_PLAIN_MAX];
    build("hello_echo", &m); memset(m.u.hello.name, 'a', sizeof m.u.hello.name);       /* no NUL: never read past */
    CHECK(live_encode(&m, out, sizeof out) == 0, "a name without its NUL");
    build("hello_echo", &m); memset(m.u.hello.model, 'a', LIVE_MODEL_MAX); m.u.hello.model[LIVE_MODEL_MAX] = 0;
    CHECK(live_encode(&m, out, sizeof out) > 0, "a model at its limit");
    build("hello_echo", &m); strcpy(m.u.hello.software, "a\nb");
    CHECK(live_encode(&m, out, sizeof out) == 0, "a newline in a text");
    build("caption_user", &m); strcpy(m.u.caption.text, "\xff");
    CHECK(live_encode(&m, out, sizeof out) == 0, "a text that is not UTF-8");
    build("mic", &m); m.u.audio.pcm = NULL;
    CHECK(live_encode(&m, out, sizeof out) == 0, "MIC without PCM");
    m.type = 0x7f;
    CHECK(live_encode(&m, out, sizeof out) == 0, "an unknown type");
    m.type = 0;
    CHECK(live_encode(&m, out, sizeof out) == 0, "type 0");

    char c[32];
    CHECK(live_text_clean(c, sizeof c, "a\nb\tc\x7f") == 6 && !strcmp(c, "a b c "), "controls to spaces: '%s'", c);
    CHECK(live_text_clean(c, sizeof c, "x\xffy\xc3") == 4 && !strcmp(c, "x?y?"), "bytes that are not UTF-8: '%s'", c);
    CHECK(live_text_clean(c, sizeof c, "\xc2\x85") == 1 && !strcmp(c, " "), "C1 control");
    CHECK(live_text_clean(c, 4, "\xc3\xa4\xc3\xa4") == 2 && !strcmp(c, "\xc3\xa4"), "cut at a character's end");
    CHECK(live_text_clean(c, 1, "abc") == 0 && !c[0], "room for the NUL only");
    CHECK(live_text_clean(c, 0, "abc") == 0, "no room");
    CHECK(live_text_clean(c, sizeof c, NULL) == 0 && !c[0], "NULL");
    CHECK(live_text_ok(c, live_text_clean(c, sizeof c, "\xed\xa0\x80\xf4\x90\x80\x80")), "clean is allowed");
    /* what changes a text unseen is dropped, not spaced: a bidi override, a line separator, a tag, a noncharacter */
    CHECK(live_text_clean(c, sizeof c, "a\xe2\x80\xae" "b\xe2\x80\xa8" "c\xf3\xa0\x80\x81" "d\xef\xbf\xbf" "e") == 5 && !strcmp(c, "abcde"),
          "the unseen dropped: '%s'", c);
    CHECK(live_text_clean(c, 3, "\xe2\x80\x8b" "ab") == 2 && !strcmp(c, "ab"), "a dropped one takes no room");
    CHECK(!live_text_ok("\xef\xbb\xbf", 3) && !live_text_ok("\xd8\x9c", 2) && live_text_ok("\xd8\x9b", 2) &&
          !live_text_ok("\xf4\x8f\xbf\xbe", 4) && live_text_ok("\xf4\x8f\xbf\xbd", 4), "the unseen refused, their neighbours not");
    /* in place (a field cleaned into itself): a control of two bytes, then text that moves one byte back */
    strcpy(c, "\xc2\x85\xe2\x82\xac ok\xff!");
    CHECK(live_text_clean(c, sizeof c, c) == 9 && !strcmp(c, " \xe2\x82\xac ok?!"), "in place: '%s'", c);
    strcpy(c, "\xc3\xa4\xc3\xa4\xc3\xa4");
    CHECK(live_text_clean(c, 5, c) == 4 && !strcmp(c, "\xc3\xa4\xc3\xa4"), "in place, cut: '%s'", c);
    CHECK(!strcmp(live_reason_name(LIVE_END_WAKE_OTHER), "wake_other") && !strcmp(live_reason_name(99), "none") &&
          !strcmp(live_reason_name(-1), "none") && !strcmp(live_type_name(LIVE_T_CAPTION), "CAPTION") &&
          !strcmp(live_type_name(0x7f), "?"), "names");
}

/* random messages: any type (most of them ours), any length.  Nothing read past them, every one that decodes
 * canonical */
static void test_random(void)
{
    static const uint8_t types[] = { 1, 2, 3, 4, 0x10, 0x11, 0x12, 0x20, 0x21, 0x22, 0x23, 0x24 };
    uint8_t *b = malloc(LIVE_PLAIN_MAX); int decoded = 0;
    for (int i = 0; i < 300000; i++) {
        size_t n = rnd() % (i % 10 ? 160 : 1100);
        for (size_t k = 0; k < n; k++) b[k] = (uint8_t)rnd();
        if (n && rnd() % 8) b[0] = types[rnd() % sizeof types];
        if (n > 13 && rnd() % 2) b[rnd() % 14] = (uint8_t)(rnd() % 40);        /* plausible lengths */
        /* exactly n bytes of the heap: ASan sees a read one past them */
        uint8_t *exact = malloc(n ? n : 1); memcpy(exact, b, n);
        struct live_msg m;
        if (live_decode(exact, n, &m) == LIVE_OK) decoded++;
        canonical(exact, n, "random");
        free(exact);
    }
    free(b);
    printf("random: 300000 messages, %d of them well-formed\n", decoded);
}

/* ---------------------------------------------------------------- the link */

struct frame { char dir[4], name[48]; uint8_t b[LIVE_WIRE_MAX + 256]; size_t n; };
static struct frame frames[64]; static int nframes;
static uint8_t psk[32], echo_e[32];

static void load_handshake(const char *dir)
{
    char path[512], line[16384], key[48], hex[sizeof line]; snprintf(path, sizeof path, "%s/handshake.txt", dir);
    FILE *f = fopen(path, "r");
    if (!f) { printf("no %s\n", path); exit(2); }
    while (fgets(line, sizeof line, f)) {
        if (line[0] == '#' || line[0] == '\n') continue;
        if (sscanf(line, "%47s %16383s", key, hex) != 2) { printf("bad line: %s", line); exit(2); }
        uint8_t b[64];
        if (!strcmp(key, "psk")) unhex(hex, psk, 32);
        else if (!strcmp(key, "echo_ephemeral")) unhex(hex, echo_e, 32);
        else if (!strcmp(key, "prologue")) { size_t n = unhex(hex, b, sizeof b);
                                             CHECK(n == sizeof LIVE_PROLOGUE - 1 && !memcmp(b, LIVE_PROLOGUE, n), "the prologue"); }
        else if (!strcmp(key, "bridge_ephemeral")) ;
        else {
            struct frame *fr = &frames[nframes++];
            if (sscanf(line, "%3s %47s %16383s", fr->dir, fr->name, hex) != 3) { printf("bad line: %s", line); exit(2); }
            fr->n = unhex(hex, fr->b, sizeof fr->b);
        }
    }
    fclose(f);
    CHECK(nframes >= 4 && !strcmp(frames[0].dir, "c2s") && !strcmp(frames[1].name, "handshake+hello_echo"), "the transcript's head");
}

static struct live_hello hello_echo(void) { struct live_msg m; build("hello_echo", &m); return m.u.hello; }

static void server(struct live_link *l, const uint8_t key[32], int fixed)
{
    struct live_hello h = hello_echo();
    live_link_server(l, key, &h);
    if (fixed) { memcpy(l->hs.e_priv, echo_e, 32); crypto_x25519_public_key(l->hs.e_pub, echo_e); l->hs.e_set = 1; }
}

/* feed all of p in pieces (piece 0: at once; else random pieces up to that), record each event */
struct evrec { int kind; uint8_t type; struct live_msg msg; uint8_t out[512]; size_t out_len; const char *why; };
static int feed(struct live_link *l, const uint8_t *p, size_t n, int piece, struct evrec *ev, int max)
{
    int k = 0; struct live_event e;
    while (n) {
        size_t take = piece ? 1 + rnd() % (unsigned)piece : n;
        if (take > n) take = n;
        const uint8_t *q = p; size_t m = take;
        while (m) {
            int kind = live_link_input(l, &q, &m, &e);
            if (kind == LIVE_EV_NEED) break;
            if (k < max) {
                ev[k].kind = kind; ev[k].type = e.type; ev[k].why = e.why; ev[k].out_len = e.out_len;
                if (e.out_len && e.out_len <= sizeof ev[k].out) memcpy(ev[k].out, e.out, e.out_len);
                ev[k].msg = e.msg;
                if (kind == LIVE_EV_MSG && (e.msg.type == LIVE_T_MIC || e.msg.type == LIVE_T_SPK)) {
                    static uint8_t keep[64][LIVE_PCM_BYTES];        /* the PCM points into the link: valid until the next input */
                    memcpy(keep[k % 64], e.msg.u.audio.pcm, LIVE_PCM_BYTES); ev[k].msg.u.audio.pcm = keep[k % 64];
                }
            }
            k++;
            if (kind == LIVE_EV_CLOSE) return k;
        }
        p += take; n -= take;
    }
    return k;
}

/* the whole transcript: the handshake's answer and our HELLO byte for byte, the bridge's messages decoded, ours
 * sealed byte for byte */
static void test_transcript(int piece)
{
    struct live_link *l = malloc(sizeof *l); static struct evrec ev[64];
    server(l, psk, 1);
    static uint8_t all[64 * LIVE_WIRE_MAX]; size_t n = 0;
    for (int i = 0; i < nframes; i++) if (!strcmp(frames[i].dir, "c2s")) { memcpy(all + n, frames[i].b, frames[i].n); n += frames[i].n; }
    CHECK(!live_link_open(l), "open before the handshake");
    int k = feed(l, all, n, piece, ev, 64), e = 0;
    for (int i = 0; i < nframes; i++) {
        struct frame *fr = &frames[i]; struct live_msg want;
        if (!strcmp(fr->name, "handshake")) continue;
        if (!strcmp(fr->name, "handshake+hello_echo")) {
            CHECK(e < k && ev[e].kind == LIVE_EV_SEND && ev[e].out_len == fr->n && !memcmp(ev[e].out, fr->b, fr->n),
                  "piece %d: the handshake's answer and HELLO are not the vector's", piece);
            e++;
            continue;
        }
        CHECK(build(fr->name, &want), "transcript: no message %s", fr->name);
        if (!strcmp(fr->dir, "c2s")) {
            CHECK(e < k && ev[e].kind == LIVE_EV_MSG && msg_eq(&ev[e].msg, &want), "piece %d: frame %d (%s) not received as it was sent", piece, i, fr->name);
            if (!strcmp(fr->name, "hello_bridge")) CHECK(live_link_open(l) && l->version == 1, "open after the bridge's HELLO");
            e++;
        } else {
            uint8_t out[LIVE_WIRE_MAX];
            size_t sn = live_link_seal(l, &want, out, sizeof out);
            CHECK(sn == fr->n && !memcmp(out, fr->b, sn), "piece %d: %s sealed to other bytes than the vector", piece, fr->name);
        }
    }
    CHECK(e == k, "piece %d: %d events more than the transcript has", piece, k - e);
    live_link_wipe(l);
    free(l);
}

/* a link through the handshake and the bridge's HELLO (from the transcript), for the cases below */
static void opened(struct live_link *l)
{
    struct evrec ev[4];
    server(l, psk, 1);
    int k = feed(l, frames[0].b, frames[0].n, 0, ev, 4);
    k += feed(l, frames[2].b, frames[2].n, 0, ev + k, 4 - k);
    CHECK(k == 2 && ev[0].kind == LIVE_EV_SEND && ev[1].kind == LIVE_EV_MSG && live_link_open(l), "the link did not open");
}

/* a frame as the bridge would send it next: sealed with a copy of what the link will open it with */
static size_t forge(const struct live_link *l, uint64_t ahead, const uint8_t *pt, size_t n, uint8_t *out)
{
    struct noise_cs c = l->rx; c.n += ahead;
    size_t len = noise_encrypt(&c, pt, n, out + 2);
    out[0] = (uint8_t)(len >> 8); out[1] = (uint8_t)len;
    return 2 + len;
}
static size_t forge_msg(const struct live_link *l, const char *name, uint8_t *out)
{
    struct live_msg m; uint8_t pt[LIVE_PLAIN_MAX];
    build(name, &m);
    return forge(l, 0, pt, live_encode(&m, pt, sizeof pt), out);
}

static int one(struct live_link *l, const uint8_t *b, size_t n, struct evrec *ev) { return feed(l, b, n, 0, ev, 1) ? ev->kind : LIVE_EV_NEED; }

/* Message 1 (its frame, 50 bytes) for a responder whose whole state is zeros: h, ck and the PSK, as in a struct
 * live_link of all zeros, which is in LIVE_LINK_HS.  Anyone can make it: if such a link took it, the sender would
 * hold the session's keys.  Noise's MixKeyAndHash(psk), then e with MixHash and MixKey, then the tag of no payload */
static void zero_state_msg1(uint8_t out[50])
{
    uint8_t h[32] = { 0 }, ck[32] = { 0 }, k[32], th[32], t[32], e[32], one_ = 1, two = 2, three = 3; struct sha256 c;
    hmac_sha256(ck, 32, h, 32, NULL, 0, t);                                     /* the zero PSK (h is 32 zeros too) */
    hmac_sha256(t, 32, &one_, 1, NULL, 0, ck); hmac_sha256(t, 32, ck, 32, &two, 1, th); hmac_sha256(t, 32, th, 32, &three, 1, k);
    sha256_init(&c); sha256_update(&c, h, 32); sha256_update(&c, th, 32); sha256_final(&c, h);
    memset(e, 0x42, 32); crypto_x25519_public_key(out + 2, e);
    sha256_init(&c); sha256_update(&c, h, 32); sha256_update(&c, out + 2, 32); sha256_final(&c, h);
    hmac_sha256(ck, 32, out + 2, 32, NULL, 0, t);
    hmac_sha256(t, 32, &one_, 1, NULL, 0, ck); hmac_sha256(t, 32, ck, 32, &two, 1, k);
    crypto_aead_ctx a; uint8_t nonce[12] = { 0 };
    crypto_aead_init_ietf(&a, k, nonce);
    crypto_aead_write(&a, NULL, out + 34, h, 32, NULL, 0);
    out[0] = 0; out[1] = LIVE_HS_LEN;
}

static void test_link(void)
{
    struct live_link *l = malloc(sizeof *l), *snap = malloc(sizeof *snap); struct evrec ev[8]; static uint8_t b[LIVE_WIRE_MAX * 2];
    uint8_t wrong[32], zero[32] = { 0 }; size_t n;

    /* refusals: another key, no key, every byte of message 1 changed, lengths that are no handshake */
    memcpy(wrong, psk, 32); wrong[31] ^= 1;
    server(l, wrong, 0);
    CHECK(one(l, frames[0].b, frames[0].n, ev) == LIVE_EV_CLOSE && ev->out_len == 2 && !ev->out[0] && !ev->out[1], "another key: refused with the empty frame");
    CHECK(one(l, frames[0].b, 1, ev) == LIVE_EV_CLOSE && ev->out_len == 0, "closed stays closed, nothing more sent");
    server(l, zero, 0);
    CHECK(one(l, frames[0].b, frames[0].n, ev) == LIVE_EV_CLOSE && ev->out_len == 2, "the zero key refuses");
    for (size_t k = 0; k < frames[0].n; k++)
        for (int x = 1; x < 256; x <<= 1) {
            memcpy(b, frames[0].b, frames[0].n); b[k] ^= (uint8_t)x;
            server(l, psk, 0);
            int kind = one(l, b, frames[0].n, ev);
            CHECK(kind == LIVE_EV_CLOSE && ev->out_len == 2, "message 1 with byte %zu ^ %02x: not refused (%d)", k, x, kind);
        }
    /* an HTTP client, an ESPHome client (its plaintext hello), lengths around 48 */
    static const struct { const char *b; size_t n; } junk[] = { { "GET / HTTP/1.1\r\n\r\n", 18 }, { "\x00\x00", 2 },
        { "\x01\x00\x00", 3 }, { "\x00\x2f", 2 }, { "\x00\x31", 2 }, { "\xff\xff", 2 } };
    for (unsigned i = 0; i < sizeof junk / sizeof *junk; i++) {
        server(l, psk, 0);
        CHECK(one(l, (const uint8_t *)junk[i].b, junk[i].n, ev) == LIVE_EV_CLOSE && ev->out_len == 2, "junk %u not refused", i);
    }
    server(l, psk, 0);
    CHECK(one(l, frames[0].b, 49, ev) == LIVE_EV_NEED, "message 1 cut short waits for the rest");

    /* the first message must be the bridge's HELLO, with a version both speak */
    struct { const char *pt; size_t n; int ok; const char *what; } hellos[] = {
        { "\x02\x01\x00\x00\x00", 5, 0, "PING first" },
        { "\x7f", 1, 0, "an unknown type first" },
        { "\x01\x01\x01\x01\0\0\0\0\0\0\0\0\0\0\0", 15, 0, "an Echo's HELLO" },
        { "\x01\x01\x01\x02\0\0\0\0\0\0\0\0\0\0", 14, 0, "a HELLO cut short" },
        { "\x01\x00\x00\x02\0\0\0\0\0\0\0\0\0\0\0", 15, 0, "version 0" },
        { "\x01\x03\x02\x02\0\0\0\0\0\0\0\0\0\0\0", 15, 0, "versions 2-3 only" },
        { "\x01\x01\x02\x02\0\0\0\0\0\0\0\0\0\0\0", 15, 0, "min_version over version" },
        { "\x01\x09\x01\x02\0\0\0\0\0\0\0\0\0\0\0", 15, 1, "versions 1-9" },
        { "\x01\x01\x01\x02\0\0\0\0\0\0\0\0\0\0\0\x42\x42", 17, 1, "a HELLO with a later version's fields" },
    };
    for (unsigned i = 0; i < sizeof hellos / sizeof *hellos; i++) {
        server(l, psk, 1);
        one(l, frames[0].b, frames[0].n, ev);
        n = forge(l, 0, (const uint8_t *)hellos[i].pt, hellos[i].n, b);
        int kind = one(l, b, n, ev);
        CHECK(hellos[i].ok ? kind == LIVE_EV_MSG && live_link_open(l) && l->version == 1 : kind == LIVE_EV_CLOSE && !live_link_open(l),
              "%s: %d", hellos[i].what, kind);
    }

    /* an open link: what it takes, skips and refuses */
    opened(l); *snap = *l;
    static const char *const taken[] = { "ping", "pong_max", "end_bye", "start", "accept", "spk", "spk_fill", "state_thinking",
                                         "state_unknown", "caption_max", "caption_edges", "end_reason_unknown" };
    for (unsigned i = 0; i < sizeof taken / sizeof *taken; i++) {
        struct live_msg want; build(taken[i], &want);
        n = forge_msg(l, taken[i], b);
        CHECK(one(l, b, n, ev) == LIVE_EV_MSG && msg_eq(&ev->msg, &want), "%s not taken", taken[i]);
    }
    static const char *const ours[] = { "wake_word", "mic", "stats" };
    for (unsigned i = 0; i < sizeof ours / sizeof *ours; i++) {
        struct live_msg m; build(ours[i], &m);
        n = forge_msg(l, ours[i], b);
        CHECK(one(l, b, n, ev) == LIVE_EV_SKIP && ev->type == m.type, "%s from the bridge not skipped", ours[i]);
    }
    for (int i = 0; i < nvec; i++) {
        if (strcmp(vecs[i].kind, "unknown")) continue;
        n = forge(l, 0, vecs[i].b, vecs[i].n, b);
        CHECK(one(l, b, n, ev) == LIVE_EV_SKIP && ev->type == vecs[i].b[0], "%s not skipped", vecs[i].name);
    }
    /* the Echo's own types are skipped unread, well-formed or not: a later version may give them other fields */
    n = forge(l, 0, (const uint8_t *)"\x11\x01", 2, b);
    CHECK(one(l, b, n, ev) == LIVE_EV_SKIP, "a short MIC from the bridge is skipped, not judged");
    for (int i = 0; i < nvec; i++) {
        if (strcmp(vecs[i].kind, "ext")) continue;
        struct live_msg want; build(vecs[i].base, &want);
        if (want.type == LIVE_T_HELLO || want.type == LIVE_T_MIC) continue;
        n = forge(l, 0, vecs[i].b, vecs[i].n, b);
        CHECK(one(l, b, n, ev) == LIVE_EV_MSG && msg_eq(&ev->msg, &want), "%s (a later version's) not taken as %s", vecs[i].name, vecs[i].base);
    }
    /* every refused vector of a type the Echo takes closes the link; of one it does not, is skipped */
    for (int i = 0; i < nvec; i++) {
        if (strcmp(vecs[i].kind, "bad") || !vecs[i].n) continue;
        *l = *snap;
        n = forge(l, 0, vecs[i].b, vecs[i].n, b);
        int kind = one(l, b, n, ev), t = vecs[i].b[0];
        int takes = t == 1 || t == 2 || t == 3 || t == 4 || (t >= 0x20 && t <= 0x24);
        CHECK(kind == (takes ? LIVE_EV_CLOSE : LIVE_EV_SKIP), "%s: %d", vecs[i].name, kind);
    }
    *l = *snap;
    n = forge_msg(l, "hello_bridge", b);
    CHECK(one(l, b, n, ev) == LIVE_EV_CLOSE, "a second HELLO");
    *l = *snap;
    n = forge(l, 0, (const uint8_t *)"", 0, b);          /* the tag alone: a frame of 16 */
    CHECK(one(l, b, n, ev) == LIVE_EV_CLOSE, "an empty message");
    static const uint8_t lens[][2] = { { 0, 0 }, { 0, 16 }, { 0x10, 0x01 }, { 0xff, 0xff } };
    for (unsigned i = 0; i < 4; i++) { *l = *snap; CHECK(one(l, lens[i], 2, ev) == LIVE_EV_CLOSE, "a frame of %u bytes", lens[i][0] << 8 | lens[i][1]); }
    *l = *snap;
    { uint8_t big[2 + LIVE_FRAME_MAX]; uint8_t pt[LIVE_PLAIN_MAX]; memset(pt, 0, sizeof pt); pt[0] = 0x7f;
      n = forge(l, 0, pt, LIVE_PLAIN_MAX, big);
      CHECK(n == LIVE_WIRE_MAX && one(l, big, n, ev) == LIVE_EV_SKIP, "the largest frame of a later version's type"); }
    /* replayed, out of order, changed */
    *l = *snap;
    n = forge_msg(l, "ping", b);
    CHECK(one(l, b, n, ev) == LIVE_EV_MSG && one(l, b, n, ev) == LIVE_EV_CLOSE, "a frame replayed");
    *l = *snap;
    n = forge(l, 1, (const uint8_t *)"\x02\0\0\0\0", 5, b);
    CHECK(one(l, b, n, ev) == LIVE_EV_CLOSE, "a frame out of order");
    *l = *snap;
    n = forge_msg(l, "spk", b);
    for (size_t k = 0; k < n; k++) {
        static uint8_t c[LIVE_WIRE_MAX];
        memcpy(c, b, n); c[k] ^= (uint8_t)(1 << (k % 8));
        *l = *snap;
        int kind = feed(l, c, n, 0, ev, 1) ? ev->kind : LIVE_EV_NEED;
        /* a changed length byte: shorter frames close at once or after their bytes (CLOSE), longer ones wait for more */
        CHECK(kind == LIVE_EV_CLOSE || (k < 2 && kind == LIVE_EV_NEED), "SPK with byte %zu changed: %d", k, kind);
    }
    /* every byte of every frame of the transcript changed, the frames before it as they were */
    int flips = 0;
    for (int i = 2; i < nframes; i++) {
        if (strcmp(frames[i].dir, "c2s")) continue;
        server(l, psk, 1);
        for (int j = 0; j < i; j++) if (!strcmp(frames[j].dir, "c2s")) feed(l, frames[j].b, frames[j].n, 0, ev, 8);
        *snap = *l;
        for (size_t k = 2; k < frames[i].n; k++) {
            static uint8_t c[LIVE_WIRE_MAX + 256];
            memcpy(c, frames[i].b, frames[i].n); c[k] ^= 0x80;
            *l = *snap;
            CHECK(one(l, c, frames[i].n, ev) == LIVE_EV_CLOSE, "frame %d (%s) with byte %zu changed: not closed", i, frames[i].name, k);
            flips++;
        }
    }
    /* the nonces at their end: Noise keeps 2^64 - 1 out of use */
    opened(l);
    struct live_msg m; build("mic", &m);
    l->tx.n = UINT64_MAX - 1;
    CHECK(live_link_seal(l, &m, b, sizeof b) > 0 && l->tx.n == UINT64_MAX, "the last nonce but one is used");
    CHECK(live_link_seal(l, &m, b, sizeof b) == 0, "the last nonce is not");
    opened(l);
    n = forge_msg(l, "ping", b);
    l->rx.n = UINT64_MAX;
    CHECK(one(l, b, n, ev) == LIVE_EV_CLOSE, "a frame at the last receive nonce");
    /* sealing: not before the link is open, not into too little, not what does not encode */
    server(l, psk, 1);
    CHECK(live_link_seal(l, &m, b, sizeof b) == 0, "sealed before the link is open");
    opened(l);
    CHECK(live_link_seal(l, &m, b, 2 + LIVE_AUDIO_LEN + NOISE_TAG - 1) == 0, "sealed into too small a buffer");
    CHECK(live_link_seal(l, &m, b, 2 + LIVE_AUDIO_LEN + NOISE_TAG) == 2 + LIVE_AUDIO_LEN + NOISE_TAG, "MIC's frame: 664 bytes");
    m.type = 0x7f;
    CHECK(live_link_seal(l, &m, b, sizeof b) == 0, "an unknown type sealed");
    /* an Echo HELLO that does not encode: the handshake goes no further */
    { struct live_hello h = hello_echo(); strcpy(h.name, "bad\x01"); live_link_server(l, psk, &h);
      CHECK(one(l, frames[0].b, frames[0].n, ev) == LIVE_EV_CLOSE && !ev->out_len, "a HELLO of ours that does not encode"); }
    /* random bytes: from the start, and after an open link */
    for (int i = 0; i < 3000; i++) {
        int after = i & 1; size_t len = rnd() % 3000;
        for (size_t k = 0; k < len; k++) b[k] = (uint8_t)rnd();
        if (after) { if (i % 64 == 1) { opened(l); *snap = *l; } else *l = *snap; }
        else server(l, psk, 0);
        if (after && len > 2 && rnd() % 2) { b[0] = 0; b[1] = (uint8_t)(17 + rnd() % 200); }    /* lengths that pass */
        int k = feed(l, b, len, (int)(rnd() % 40), ev, 8);
        for (int j = 0; j < k && j < 8; j++) CHECK(ev[j].kind != LIVE_EV_MSG && ev[j].kind != LIVE_EV_SEND && ev[j].kind != LIVE_EV_SKIP,
                                                   "random bytes made a message (%d)", ev[j].kind);
    }
    live_link_wipe(l);
    CHECK(l->st == LIVE_LINK_DEAD && !l->tx_open && !l->psk[0], "wiped");
    /* a link never given to live_link_server (all zeros), and one wiped after a session: the handshake of the zero
     * key and the zero state is refused, not answered (it would open the link to anyone) */
    {
        uint8_t m1[50]; zero_state_msg1(m1);
        memset(l, 0, sizeof *l);
        CHECK(one(l, m1, sizeof m1, ev) == LIVE_EV_CLOSE && ev->out_len == 2 && !live_link_open(l), "a link of all zeros took the zero key's handshake (%d)", ev->kind);
        opened(l); live_link_wipe(l);
        CHECK(one(l, m1, sizeof m1, ev) == LIVE_EV_CLOSE && !ev->out_len && !live_link_open(l), "a wiped link took a handshake (%d)", ev->kind);
        CHECK(one(l, frames[0].b, frames[0].n, ev) == LIVE_EV_CLOSE && !ev->out_len, "a wiped link took the transcript's handshake");
    }
    free(l); free(snap);
    printf("link: refusals, versions, skips, %d frames with a byte changed, nonces, random bytes\n", flips);
}

int main(int argc, char **argv)
{
    if (argc < 2) { printf("usage: %s <tests/live_vectors>\n", argv[0]); return 2; }
    load_messages(argv[1]);
    load_handshake(argv[1]);
    test_vectors();
    test_encoder();
    test_random();
    test_transcript(0);
    test_transcript(1);
    for (int i = 0; i < 20; i++) test_transcript(2 + (int)(rnd() % 700));
    printf("transcript: the link of handshake.txt at once, byte by byte and in random pieces\n");
    test_link();
    printf("%s: %d checks, %d failed\n", fails ? "FAIL" : "ok", checks, fails);
    return fails != 0;
}
