/* Fuzz target: live_link_input as the Echo's listener sees a client WITHOUT the key (`make unit-livefuzz`): any
 * bytes, in any pieces.  An input:
 *   byte 0   bits 0-1: whose bytes: 0 a stranger (the Echo's key is one the input cannot know: its message 1, the
 *            vectors' included, is another key's); 1 a replay (the Echo has the vectors' key, the input starts with
 *            the vectors' message 1 as recorded on the network, then its own bytes: the handshake goes through, but
 *            the Echo's ephemeral key is not the vectors' and nothing after it can authenticate); 2 an Echo without a
 *            key (all zero); 3 a link that was wiped (live_link_wipe) after a whole session, then fed
 *            bits 2-7 and byte 1: the pieces' sizes (a sequence seeded with them: 1 to 64 bytes, or all at once)
 *   then     the stream
 * What must hold: no MSG and no SKIP ever, a SEND only for the replay and only for exactly the recorded message 1;
 * every call takes bytes or says CLOSE, NEED only with all taken; the refusal (00 00) only from a link in its
 * handshake; after CLOSE every call is CLOSE, takes nothing and writes nothing; the key is gone once the link is
 * closed. */
#include "livefuzz.h"

static struct live_hello hello;
static struct live_link *session_done;      /* a link through a whole session, wiped: mode 3 starts from a copy */

static void hello_echo(struct live_hello *h)
{
    memset(h, 0, sizeof *h);
    h->version = 1; h->min_version = 1; h->role = LIVE_ROLE_ECHO; h->caps = LIVE_CAP_START | LIVE_CAP_CAPTION; h->accept_ms = 3000;
    snprintf(h->name, sizeof h->name, "echo-show-8-5695c4"); snprintf(h->model, sizeof h->model, "athena");
    snprintf(h->software, sizeof h->software, "hassmic 2026.11.27.120000");
}

int LLVMFuzzerInitialize(int *argc, char ***argv)
{
    const char *dir = getenv("LIVEFUZZ_SEEDS");
    (void)argc; (void)argv;
    lf_load();
    lf_ini_selfcheck();
    hello_echo(&hello);
    /* a whole session on a link, the way live.c ends it: the bridge's HELLO, then wiped */
    session_done = malloc(sizeof *session_done);
    {
        struct lf_ini ini; uint8_t m1[50], fr[LIVE_WIRE_MAX], pt[LIVE_PLAIN_MAX]; struct live_event ev; const uint8_t *q; size_t n;
        struct live_msg b = { .type = LIVE_T_HELLO };
        lf_seed(7);
        live_link_server(session_done, lf_psk, &hello);
        lf_ini_start(&ini, lf_psk, lf_bridge_e);
        q = m1; n = lf_ini_msg1(&ini, m1);
        LF_CHECK(live_link_input(session_done, &q, &n, &ev) == LIVE_EV_SEND && lf_ini_msg2(&ini, ev.out + 2, LIVE_HS_LEN) == 0, "a session's handshake");
        b.u.hello.version = 1; b.u.hello.min_version = 1; b.u.hello.role = LIVE_ROLE_BRIDGE;
        n = lf_seal_frame(&ini.tx, pt, live_encode(&b, pt, sizeof pt), fr); q = fr;
        LF_CHECK(live_link_input(session_done, &q, &n, &ev) == LIVE_EV_MSG && live_link_open(session_done), "a session's HELLO");
        live_link_wipe(session_done);
    }
    if (dir) {
        const struct lf_frame *h1 = lf_frame_named("handshake");
        uint8_t in[LIVE_WIRE_MAX * 4]; size_t n = 0;
        for (int mode = 0; mode < 4; mode++) {
            n = 0; in[n++] = (uint8_t)mode; in[n++] = 0;
            memcpy(in + n, h1->b, h1->n); n += h1->n;
            /* the rest of the bridge's side of the transcript: frames of another link's keys */
            for (int i = 1; i < lf_nframes && n + lf_frames[i].n < sizeof in; i++)
                if (!strcmp(lf_frames[i].dir, "c2s")) { memcpy(in + n, lf_frames[i].b, lf_frames[i].n); n += lf_frames[i].n; }
            char name[32]; snprintf(name, sizeof name, "transcript-%d", mode);
            lf_seed_file(dir, name, in, n);
            static const char *const junk[] = { "GET / HTTP/1.1\r\n\r\n", "\x00\x00", "\x01\x00\x30", "\x00\x2f", "\x00\x31", "\xff\xff" };
            for (unsigned j = 0; j < sizeof junk / sizeof *junk; j++) {
                n = 2; in[0] = (uint8_t)mode; in[1] = (uint8_t)j; size_t jl = j == 1 ? 2 : strlen(junk[j]);
                memcpy(in + n, junk[j], jl); n += jl;
                snprintf(name, sizeof name, "junk-%d-%u", mode, j);
                lf_seed_file(dir, name, in, n);
            }
        }
    }
    return 0;
}

static int all_zero(const void *p, size_t n) { const uint8_t *b = p; for (size_t i = 0; i < n; i++) if (b[i]) return 0; return 1; }

int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n)
{
    static struct live_link l; static uint8_t stream[LIVE_WIRE_MAX * 8];
    if (n < 2) return 0;
    int mode = d[0] & 3; uint64_t pieces = (uint64_t)(d[0] >> 2) << 8 | d[1];
    const struct lf_frame *h1 = lf_frame_named("handshake");
    size_t sn = 0, rec = 0;
    lf_seed(pieces * 31 + 3);                       /* the Echo's ephemeral key: never the vectors' */
    uint8_t key[32];
    if (mode == 0) { memcpy(key, lf_psk, 32); key[0] ^= 0x5a; key[31] ^= 0xa5; }
    else if (mode == 1) memcpy(key, lf_psk, 32);
    else memset(key, 0, 32);
    if (mode == 3) l = *session_done;
    else live_link_server(&l, key, &hello);
    if (mode == 1) { memcpy(stream, h1->b, h1->n); sn = rec = h1->n; }
    size_t rest = n - 2 > sizeof stream - sn ? sizeof stream - sn : n - 2;
    memcpy(stream + sn, d + 2, rest); sn += rest;

    const uint8_t *q = stream; size_t left = sn; int closed = 0, sends = 0, in_hs = l.st == LIVE_LINK_HS;
    lf_seed(pieces);
    while (left) {
        size_t piece = pieces % 7 == 0 ? left : 1 + lf_next() % 64;
        if (piece > left) piece = left;
        const uint8_t *p = q; size_t m = piece;
        while (m) {
            struct live_event ev; const uint8_t *before = p; size_t mb = m;
            int k = live_link_input(&l, &p, &m, &ev);
            LF_CHECK(k == ev.kind, "the answer is not the event's kind");
            LF_CHECK(p == before + (mb - m), "the data pointer and the length moved apart");
            if (closed) { LF_CHECK(k == LIVE_EV_CLOSE && m == mb && !ev.out_len, "a call after CLOSE: %d, %zu of %zu bytes taken", k, mb - m, mb); break; }
            LF_CHECK(k != LIVE_EV_MSG && k != LIVE_EV_SKIP, "a message from a client without the key (mode %d, %d)", mode, k);
            if (k == LIVE_EV_NEED) { LF_CHECK(!m, "NEED with %zu bytes left", m); break; }
            if (k == LIVE_EV_SEND) {
                sends++;
                LF_CHECK(mode == 1 && sends == 1 && (size_t)(p - stream) == rec, "a handshake went through without the key (mode %d, at %zu)", mode, (size_t)(p - stream));
                LF_CHECK(ev.out_len > 2 + LIVE_HS_LEN && ev.out[0] == 0 && ev.out[1] == LIVE_HS_LEN, "the answer is not message 2 and HELLO");
                in_hs = 0;
                LF_CHECK(all_zero(l.psk, 32) && all_zero(&l.hs, sizeof l.hs), "the PSK or the handshake kept after it");
                continue;
            }
            LF_CHECK(k == LIVE_EV_CLOSE && ev.why, "an event of kind %d", k);
            LF_CHECK(ev.out_len == 0 || (in_hs && ev.out_len == 2 && !ev.out[0] && !ev.out[1]), "CLOSE writes %zu bytes", ev.out_len);
            LF_CHECK(all_zero(l.psk, 32) && all_zero(&l.hs, sizeof l.hs) && l.st == LIVE_LINK_DEAD, "closed, the key kept");
            closed = 1;
        }
        q += piece; left -= piece;
    }
    LF_CHECK(!live_link_open(&l) || mode == 3, "open without the key");
    uint8_t out[LIVE_WIRE_MAX]; struct live_msg ping = { .type = LIVE_T_PING };
    LF_CHECK(live_link_seal(&l, &ping, out, sizeof out) == 0, "sealed on a link no bridge opened");
    live_link_wipe(&l);
    return 0;
}
