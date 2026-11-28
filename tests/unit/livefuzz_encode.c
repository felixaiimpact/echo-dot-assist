/* Fuzz target: live_encode on any message the caller might hand it, then decode -> encode -> decode
 * (`make unit-livefuzz`).  An input is a message's fields as tests/unit/livefuzz.h lf_build reads them (a type, its
 * numbers, texts of any bytes, any length: past the field's array they lack their NUL), then a byte for the buffer's
 * size.  What must hold:
 *   - live_encode never writes past cap (the output is a heap block of exactly cap bytes, ASan sees a byte more), and
 *     a text without its NUL is refused (a read past its array would land in the next field, where ASan cannot see
 *     it: wstr() reads at most max + 1 bytes, by inspection);
 *   - it writes a message exactly when the specification allows one: a known type, PCM where it has some, every
 *     text NUL-terminated within its limit and allowed (lf_text_ok, the rule of its own), and cap enough;
 *   - what it writes decodes to the same message, which writes the same bytes again (idempotence both ways), and
 *     the specification's table reads it whole (lf_ref_decode: its fields end at its end). */
#include "livefuzz.h"

static int text_fits(const char *s, size_t max)
{
    size_t n = strnlen(s, max + 1);
    return n <= max && lf_text_ok((const uint8_t *)s, n);
}

/* whether the specification lets this message be written at all */
static int writable(const struct live_msg *m)
{
    switch (m->type) {
    case LIVE_T_HELLO: return text_fits(m->u.hello.name, LIVE_NAME_MAX) && text_fits(m->u.hello.model, LIVE_MODEL_MAX) && text_fits(m->u.hello.software, LIVE_SOFTWARE_MAX);
    case LIVE_T_END: return text_fits(m->u.end.detail, LIVE_DETAIL_MAX);
    case LIVE_T_WAKE: return text_fits(m->u.wake.phrase, LIVE_PHRASE_MAX);
    case LIVE_T_CAPTION: return text_fits(m->u.caption.text, LIVE_CAPTION_MAX);
    case LIVE_T_MIC: case LIVE_T_SPK: return m->u.audio.pcm != NULL;
    case LIVE_T_PING: case LIVE_T_PONG: case LIVE_T_STATS: case LIVE_T_START: case LIVE_T_ACCEPT: case LIVE_T_STATE: return 1;
    }
    return 0;
}

int LLVMFuzzerInitialize(int *argc, char ***argv)
{
    const char *dir = getenv("LIVEFUZZ_SEEDS");
    (void)argc; (void)argv;
    lf_load();
    if (!dir) return 0;
    /* each well-formed vector as lf_build reads it: the type's index, its fields, then a buffer of any size */
    for (int i = 0; i < lf_nvecs; i++) {
        struct lf_vec *v = &lf_vecs[i]; uint8_t in[2200]; size_t n = 0, at = 1;
        if (strcmp(v->kind, "ok")) continue;
        for (size_t t = 0; t < sizeof lf_types / sizeof *lf_types; t++) if (lf_types[t].t == v->b[0]) in[n++] = (uint8_t)t;
        /* numbers and texts are in lf_build's order already (a text: its length, then its bytes; CAPTION's two) */
        while (at < v->n && n < sizeof in - 1) in[n++] = v->b[at++];
        in[n++] = 0xff;
        lf_seed_file(dir, v->name, in, n);
    }
    return 0;
}

int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n)
{
    static uint8_t pcm[LIVE_PCM_BYTES];
    struct live_msg m, m2; uint8_t full[LIVE_PLAIN_MAX], again[LIVE_PLAIN_MAX];
    const uint8_t *p = d; size_t left = n;
    for (int i = 0; i < LIVE_PCM_BYTES; i++) pcm[i] = (uint8_t)(i * 7 + n);
    lf_build(&m, &p, &left, pcm);
    size_t cap = left ? (size_t)p[0] * 5 : sizeof full;                    /* the buffer: from nothing to 1275 bytes */

    size_t k = live_encode(&m, full, sizeof full);
    LF_CHECK(!k == !writable(&m), "live_encode wrote %zu bytes of a message the specification %s", k, writable(&m) ? "allows" : "refuses");
    uint8_t *out = malloc(cap ? cap : 1);
    size_t kc = live_encode(&m, out, cap);
    LF_CHECK(kc == (k && cap >= k ? k : 0), "into %zu bytes: %zu, into enough: %zu", cap, kc, k);
    if (kc) LF_CHECK(!memcmp(out, full, k), "other bytes into a buffer of its own size");
    free(out);
    if (!k) return 0;
    size_t end = 0;
    LF_CHECK(lf_ref_decode(full, k, &end) == 1 && end == k, "what live_encode wrote is not a message of the table's");
    LF_CHECK(live_decode(full, k, &m2) == LIVE_OK && lf_msg_eq(&m, &m2), "written, does not read back as the message (type 0x%02x)", m.type);
    LF_CHECK(live_encode(&m2, again, sizeof again) == k && !memcmp(full, again, k), "read back, does not write the same bytes");
    return 0;
}
