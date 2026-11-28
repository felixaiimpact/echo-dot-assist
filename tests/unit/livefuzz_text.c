/* Fuzz target: the text rule and the cleaner (live_text_ok, live_text_clean) on any bytes (`make unit-livefuzz`).
 * An input: byte 0 the cleaner's buffer (0 to 255 bytes; 255: 4 KiB), then the text.  What must hold:
 *   - live_text_ok says what tests/unit/livefuzz.h lf_text_ok says (the rule by code point, not by table 3-7), on
 *     the whole input and on every prefix that ends where a character of it may (cuts are what texts get);
 *   - live_text_clean (of the text up to its first NUL) writes a NUL-terminated text of at most cap - 1 bytes that
 *     is allowed; it is the longest whole-character prefix of the text cleaned without a limit, which is the
 *     specification's cleaning (a control a space, an unseen one dropped, a byte that starts no character '?') done
 *     here byte by byte;
 *     a text that is allowed and fits comes out as it went in; cleaning again changes nothing;
 *   - in place (out == in) it does the same: live.c's callers may clean a field into itself. */
#include "livefuzz.h"

/* the specification's cleaning, no limit: into out (room for 4n + 1) */
static size_t ref_clean(const uint8_t *in, size_t n, uint8_t *out, size_t *bounds, size_t *nb)
{
    size_t o = 0; *nb = 0;
    for (size_t i = 0; i < n; ) {
        uint32_t c; size_t k = lf_char(in + i, n - i, &c);
        bounds[(*nb)++] = o;
        if (!k) { out[o++] = '?'; i++; }
        else if (lf_control(c)) { out[o++] = ' '; i += k; }
        else if (lf_unseen(c)) i += k;
        else { memcpy(out + o, in + i, k); o += k; i += k; }
    }
    bounds[(*nb)++] = o;
    out[o] = 0;
    return o;
}

int LLVMFuzzerInitialize(int *argc, char ***argv)
{
    const char *dir = getenv("LIVEFUZZ_SEEDS");
    (void)argc; (void)argv;
    if (!dir) return 0;
    static const char *const seeds[] = { "turn on the light", "Gr\xc3\xbc\xc3\x9f dich! \xf0\x9f\x8c\x9e", "~\xc2\xa0\xed\x9f\xbf\xee\x80\x80\xef\xbf\xbd\xf4\x8f\xbf\xbf",
        "a\xe2\x80\xae" "b\xe2\x80\xa8\xef\xbb\xbf\xf3\xa0\x80\x81\xef\xb7\x90\xd8\x9c",
        "a\nb\tc\x7f", "\xc2\x85\xc2\x9f\xc2\xa0", "\xed\xa0\x80\xf4\x90\x80\x80\xc0\xaf\xe0\x80\xaf", "\xe2\x82\xac\xe2\x82", "\xf0\x90\x80" };
    for (unsigned i = 0; i < sizeof seeds / sizeof *seeds; i++) {
        uint8_t in[128]; size_t n = strlen(seeds[i]);
        in[0] = (uint8_t)(i * 3 + 2); memcpy(in + 1, seeds[i], n);
        char name[16]; snprintf(name, sizeof name, "text-%u", i);
        lf_seed_file(dir, name, in, n + 1);
    }
    return 0;
}

int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n)
{
    static uint8_t ref[4 * 4096 + 1], again[4097]; static size_t bounds[4097];
    if (!n || n > 4097) return 0;
    size_t cap = d[0] == 255 ? 4096 : d[0];
    const uint8_t *s = d + 1; size_t sn = n - 1;
    /* the rule: the whole, and every prefix */
    char *exact = malloc(sn ? sn : 1); memcpy(exact, s, sn);
    LF_CHECK(live_text_ok(exact, sn) == lf_text_ok(s, sn), "live_text_ok %d, the rule %d (%zu bytes)", live_text_ok(exact, sn), lf_text_ok(s, sn), sn);
    for (size_t k = 0; k < sn && k < 64; k++) LF_CHECK(live_text_ok(exact, k) == lf_text_ok(s, k), "live_text_ok of the first %zu bytes", k);
    free(exact);

    /* the cleaner: of the text up to its first NUL, as C strings are */
    size_t len = strnlen((const char *)s, sn);
    char *in = malloc(len + 1); memcpy(in, s, len); in[len] = 0;
    size_t nb, full = ref_clean((const uint8_t *)in, len, ref, bounds, &nb);
    char *out = malloc(cap ? cap : 1);
    size_t o = live_text_clean(out, cap, in);
    if (!cap) { LF_CHECK(o == 0, "no room, %zu bytes", o); free(out); free(in); return 0; }
    LF_CHECK(o < cap && out[o] == 0 && strlen(out) == o, "not a text of at most cap - 1 bytes");
    LF_CHECK(live_text_ok(out, o) && lf_text_ok((const uint8_t *)out, o), "cleaned, not allowed");
    size_t want = 0;
    for (size_t i = 0; i < nb; i++) if (bounds[i] <= cap - 1) want = bounds[i];
    LF_CHECK(o == want && !memcmp(out, ref, o), "cleaned into %zu: %zu bytes, the longest whole prefix is %zu (of %zu)", cap, o, want, full);
    if (lf_text_ok((const uint8_t *)in, len) && len < cap) LF_CHECK(o == len && !memcmp(out, in, len), "an allowed text that fits changed");
    LF_CHECK(live_text_clean((char *)again, sizeof again, out) == o && !memcmp(again, out, o + 1), "cleaning again changed it");
    /* in place */
    char *place = malloc(len + 1 > cap ? len + 1 : cap); memcpy(place, in, len + 1);
    size_t op = live_text_clean(place, cap, place);
    LF_CHECK(op == o && !memcmp(place, out, o + 1), "in place: %zu bytes, not the %zu of a buffer of its own", op, o);
    free(place); free(out); free(in);
    return 0;
}
