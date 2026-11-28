/* The Live link's two sides on two threads, under ThreadSanitizer (make unit-live_proto): live_proto.h lets one
 * thread read (live_link_input) while another sends (live_link_seal), the sender going by live_link_open().  The
 * receiving thread sets up the sending cipher in the handshake (Split, then our HELLO's nonce) and later marks the
 * link open; a sender that saw "open" before it saw that cipher would seal with a stale nonce, a nonce used twice
 * (ChaChaPoly's keystream and its MAC key both repeat).  Here the reader feeds the bridge's side of
 * tests/live_vectors/handshake.txt while the sender waits for the link to open and then seals the Echo's messages of
 * the transcript, which must be the transcript's frames byte for byte; TSan fails the run on any race between the
 * two.  Usage: live_proto_race <tests/live_vectors> */
#include <pthread.h>
#include <sched.h>
#include "livefuzz.h"

static struct live_link link_;
static int sent_ok, received;

static void *reader(void *arg)
{
    (void)arg;
    for (int i = 0; i < lf_nframes; i++) {
        if (strcmp(lf_frames[i].dir, "c2s")) continue;
        const uint8_t *q = lf_frames[i].b; size_t n = lf_frames[i].n;
        while (n) {
            struct live_event ev;
            int k = live_link_input(&link_, &q, &n, &ev);
            if (k == LIVE_EV_CLOSE) { fprintf(stderr, "closed: %s\n", ev.why); return NULL; }
            if (k == LIVE_EV_MSG || k == LIVE_EV_SEND) received++;
            if (k == LIVE_EV_NEED) break;
        }
        sched_yield();
    }
    return NULL;
}

static void *sender(void *arg)
{
    (void)arg;
    for (long spins = 0; !live_link_open(&link_); spins++) {
        if (spins > 200000000L) { fprintf(stderr, "the link never opened\n"); return NULL; }
        sched_yield();
    }
    int after = 0;
    for (int i = 0; i < lf_nframes; i++) {
        if (strcmp(lf_frames[i].dir, "s2c")) continue;
        if (!after++) continue;                                   /* the handshake's answer and HELLO: the reader's */
        const struct lf_vec *v = NULL;
        for (int j = 0; j < lf_nvecs; j++) if (!strcmp(lf_vecs[j].kind, "ok") && !strcmp(lf_vecs[j].name, lf_frames[i].name)) v = &lf_vecs[j];
        struct live_msg m; uint8_t out[LIVE_WIRE_MAX];
        if (!v || live_decode(v->b, v->n, &m) != LIVE_OK) { fprintf(stderr, "no message %s\n", lf_frames[i].name); return NULL; }
        size_t n = live_link_seal(&link_, &m, out, sizeof out);
        if (n != lf_frames[i].n || memcmp(out, lf_frames[i].b, n)) { fprintf(stderr, "%s sealed to other bytes than the transcript's\n", lf_frames[i].name); return NULL; }
        sent_ok++;
    }
    return NULL;
}

int main(int argc, char **argv)
{
    if (argc > 1) setenv("LIVEFUZZ_VECTORS", argv[1], 1);
    lf_load();
    struct live_hello h; struct live_msg hm;
    const struct lf_vec *he = NULL;
    for (int j = 0; j < lf_nvecs; j++) if (!strcmp(lf_vecs[j].name, "hello_echo")) he = &lf_vecs[j];
    if (!he || live_decode(he->b, he->n, &hm) != LIVE_OK) { printf("no hello_echo vector\n"); return 2; }
    h = hm.u.hello;
    int rounds = 20, ok = 0;
    for (int r = 0; r < rounds; r++) {
        live_link_server(&link_, lf_psk, &h);
        memcpy(link_.hs.e_priv, lf_echo_e, 32); crypto_x25519_public_key(link_.hs.e_pub, lf_echo_e); link_.hs.e_set = 1;
        sent_ok = received = 0;
        pthread_t a, b;
        pthread_create(&b, NULL, sender, NULL);
        pthread_create(&a, NULL, reader, NULL);
        pthread_join(a, NULL); pthread_join(b, NULL);
        int want = 0, s2c = 0;
        for (int i = 0; i < lf_nframes; i++) { if (!strcmp(lf_frames[i].dir, "c2s")) want++; else s2c++; }
        if (received == want && sent_ok == s2c - 1) ok++;
        else printf("round %d: %d of %d frames received, %d of %d sealed as the transcript's\n", r, received, want, sent_ok, s2c - 1);
        live_link_wipe(&link_);
    }
    printf("%s: %d of %d rounds, the reader and the sender on threads of their own\n", ok == rounds ? "ok" : "FAIL", ok, rounds);
    return ok != rounds;
}
