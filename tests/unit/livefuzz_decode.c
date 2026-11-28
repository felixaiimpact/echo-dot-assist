/* Fuzz target: live_decode (src/hassmic/live_proto.c) on any bytes, every type, both ways' messages
 * (`make unit-livefuzz`, live/live.mk).  An input is one plaintext as it comes out of a frame.  What must hold:
 *   - nothing read past it (libFuzzer hands over exactly its bytes; ASan sees one more), nothing undefined (UBSan),
 *     nothing read that was never written (MSan's build);
 *   - live_decode says what the specification's table says (tests/unit/livefuzz.h lf_ref_decode, its own decoder and
 *     text rule): a type of no version is LIVE_UNKNOWN, a message too short, a text too long, past the end or not
 *     allowed LIVE_BAD, anything else LIVE_OK;
 *   - a message that decodes is canonical: written again (live_encode) it is the bytes it came from up to the end of
 *     its fields (the rest a later version's), those decode to the same message, and that writes the same bytes;
 *     its texts are NUL-terminated within their arrays and allowed, its PCM points into the input;
 *   - refused or unknown, the message is all zeros but its type: nothing half-read is left for the caller. */
#include "livefuzz.h"

static int zero_but_type(const struct live_msg *m)
{
    const uint8_t *b = (const uint8_t *)&m->u;
    for (size_t i = 0; i < sizeof m->u; i++) if (b[i]) return 0;
    return 1;
}

static void text_in(const char *s, size_t cap, const char *what)
{
    size_t n = strnlen(s, cap);
    LF_CHECK(n < cap, "%s: no NUL within its array", what);
    LF_CHECK(live_text_ok(s, n) && lf_text_ok((const uint8_t *)s, n), "%s: a text decoded that is not allowed", what);
}

int LLVMFuzzerInitialize(int *argc, char ***argv)
{
    const char *dir = getenv("LIVEFUZZ_SEEDS");
    (void)argc; (void)argv;
    lf_load();
    if (dir) for (int i = 0; i < lf_nvecs; i++) lf_seed_file(dir, lf_vecs[i].name, lf_vecs[i].b, lf_vecs[i].n);
    return 0;
}

int LLVMFuzzerTestOneInput(const uint8_t *p, size_t n)
{
    struct live_msg m, m2; uint8_t out[LIVE_PLAIN_MAX], out2[LIVE_PLAIN_MAX]; size_t end = 0;
    int rc = live_decode(p, n, &m), ref = lf_ref_decode(p, n, &end);
    LF_CHECK(rc == LIVE_OK || rc == LIVE_UNKNOWN || rc == LIVE_BAD, "live_decode answered %d", rc);
    LF_CHECK((rc == LIVE_OK) == (ref == 1) && (rc == LIVE_UNKNOWN) == (ref == -1), "live_decode %d, the specification %d (%zu bytes, type 0x%02x)", rc, ref, n, n ? p[0] : 0);
    if (n) LF_CHECK(m.type == p[0], "the type not kept");
    if (rc != LIVE_OK) { LF_CHECK(zero_but_type(&m), "a refused message left fields set"); return 0; }
    switch (m.type) {
    case LIVE_T_HELLO: text_in(m.u.hello.name, sizeof m.u.hello.name, "name"); text_in(m.u.hello.model, sizeof m.u.hello.model, "model");
                       text_in(m.u.hello.software, sizeof m.u.hello.software, "software"); break;
    case LIVE_T_END: text_in(m.u.end.detail, sizeof m.u.end.detail, "detail"); break;
    case LIVE_T_WAKE: text_in(m.u.wake.phrase, sizeof m.u.wake.phrase, "phrase"); break;
    case LIVE_T_CAPTION: text_in(m.u.caption.text, sizeof m.u.caption.text, "caption"); break;
    case LIVE_T_MIC: case LIVE_T_SPK:
        LF_CHECK(m.u.audio.pcm == p + 6 && n >= LIVE_AUDIO_LEN, "the PCM does not point into the message");
        break;
    }
    size_t k = live_encode(&m, out, sizeof out);
    LF_CHECK(k && k == end && !memcmp(out, p, k), "decoded, not written back as it came (%zu, its fields end at %zu)", k, end);
    LF_CHECK(live_decode(out, k, &m2) == LIVE_OK && lf_msg_eq(&m, &m2), "written again, does not read back the same");
    LF_CHECK(live_encode(&m2, out2, sizeof out2) == k && !memcmp(out, out2, k), "not the same bytes the second time");
    LF_CHECK(live_encode(&m, out2, k - 1) == 0 && live_encode(&m, out2, k) == k, "encoded into less than its length, or not into exactly it");
    return 0;
}
