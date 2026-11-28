/* Fuzz target: src/hassmic/wake_fw.c (the firmware's other wake word model sets) against a model of its rules
 * written from wake_fw.h and docs/live.md "Firmware wake word models" (`make unit-livefuzz`).  An input:
 *   byte 0 % 3 == 0  wake_fw_split on the rest as a path: refused unless it is <root>/<locale>/<WORD>/pryon.manifest
 *                    with the shapes the header names, and then its parts put together are the path again
 *   byte 0 % 3 == 1  wake_fw_locale: up to 16 locales of 7 bytes, the language, the country, the board's locale, each
 *                    held to the header's order of choice
 *   byte 0 % 3 == 2  wake_fw_scan against a tree made from the rest ($HASSMIC_FW_KEYWORDS; folders, words, manifests,
 *                    files where folders go, links to them, to nothing and to themselves, FIFOs, state/wake_word's
 *                    picks, the language and the country, a list so far, the room): its list must be the model's,
 *                    id for id and path for path, in order
 * The stand-ins for settings.c, main.c and clock.c are tests/unit/wake_fw_test.c's. */
#include "wake_fw.h"
#include "wake.h"
#include <ctype.h>
#include <stdint.h>
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(c, ...) do { if (!(c)) { fprintf(stderr, "livefuzz_wakefw: %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); abort(); } } while (0)
/* wake_fw.c's log lines (one a scan, millions a run) into /dev/null while it runs, stderr back for the rest */
static int null_fd = -1, err_fd = -1;

static const char *page_lang = "", *zone_lang = "", *zone_cc = "", *zone_how = "home";
int settings_peek(const char *name, char *out, size_t cap)
{
    if (strcmp(name, "speech_language") || !page_lang[0]) return -1;
    snprintf(out, cap, "%s", page_lang); return 0;
}
void core_speech_language(char *out, size_t cap) { snprintf(out, cap, "%s", zone_lang); }
int clock_zone_info(char *zone, size_t cap, const char **how, char cc[3][3])
{
    snprintf(zone, cap, "%s", zone_cc[0] ? "Some/Zone" : ""); *how = zone_how;
    snprintf(cc[0], 3, "%s", zone_cc); cc[1][0] = cc[2][0] = 0;
    return zone_cc[0] != 0;
}
int wake_is_vendor(const char *m) { size_t n = strlen(m); return strncmp(m, "plugin:", 7) && !(n > 5 && !strcmp(m + n - 5, ".json")); }

static const char BOARD[] = "/system/local/models/keyword/en-US/ALEXA/pryon.manifest";

/* ---------------------------------------------------------------- the shapes, as the header words them */

static int is_lower(int c) { return c >= 'a' && c <= 'z'; }
static int is_upper(int c) { return c >= 'A' && c <= 'Z'; }
static int is_digit(int c) { return c >= '0' && c <= '9'; }
/* "de-DE", "es-419": two or three small letters, a dash, two capitals or three digits, and nothing more */
static int m_locale(const char *s)
{
    size_t n = strlen(s), k = 0;
    while (k < n && is_lower((unsigned char)s[k])) k++;
    if ((k != 2 && k != 3) || s[k] != '-') return 0;
    const char *r = s + k + 1; size_t m = n - k - 1;
    return (m == 2 && is_upper((unsigned char)r[0]) && is_upper((unsigned char)r[1])) ||
           (m == 3 && is_digit((unsigned char)r[0]) && is_digit((unsigned char)r[1]) && is_digit((unsigned char)r[2]));
}
/* "ALEXA", "HEY_DISNEY": a capital first, then capitals, digits and '_', 31 at most */
static int m_word(const char *s)
{
    size_t n = strlen(s);
    if (!n || n > 31 || !is_upper((unsigned char)s[0])) return 0;
    for (size_t i = 0; i < n; i++) if (!is_upper((unsigned char)s[i]) && !is_digit((unsigned char)s[i]) && s[i] != '_') return 0;
    return 1;
}

static void split_case(const uint8_t *d, size_t n)
{
    char m[320], root[256], loc[8], word[32], again[600];
    size_t k = n < sizeof m - 1 ? n : sizeof m - 1;
    memcpy(m, d, k); m[k] = 0;
    int rc = wake_fw_split(m, root, sizeof root, loc, word);
    /* the model: the last three '/' cut it into root, locale, word and "pryon.manifest" */
    int want = 0; char mr[320] = "", ml[320] = "", mw[320] = "";
    size_t len = strlen(m); const char *tail = "/pryon.manifest";
    if (m[0] == '/' && len > strlen(tail) && len <= 255 && !strcmp(m + len - strlen(tail), tail)) {
        char t[320]; snprintf(t, sizeof t, "%.*s", (int)(len - strlen(tail)), m);
        char *w = strrchr(t, '/');
        if (w) { *w = 0; snprintf(mw, sizeof mw, "%s", w + 1);
            char *l = strrchr(t, '/');
            if (l) { *l = 0; snprintf(ml, sizeof ml, "%s", l + 1); snprintf(mr, sizeof mr, "%s", t);
                     want = m_word(mw) && m_locale(ml) && mr[0] && strlen(mr) <= 200; } }
    }
    CHECK((rc == 0) == want, "wake_fw_split(\"%s\") %d, the shape says %d", m, rc, want);
    if (rc) return;
    CHECK(!strcmp(root, mr) && !strcmp(loc, ml) && !strcmp(word, mw), "wake_fw_split(\"%s\"): %s | %s | %s", m, root, loc, word);
    snprintf(again, sizeof again, "%s/%s/%s/pryon.manifest", root, loc, word);
    CHECK(!strcmp(again, m), "its parts are not the path");
}

static void locale_case(const uint8_t *d, size_t n)
{
    char locs[16][8], lang[8] = "", cc[4] = "", board[8] = "";
    int nl = n ? d[0] % 17 : 0; size_t at = 1;
    for (int i = 0; i < nl; i++) {
        memset(locs[i], 0, 8);
        for (int j = 0; j < 7 && at < n; j++) locs[i][j] = (char)d[at++];
    }
    for (int j = 0; j < 4 && at < n; j++) lang[j] = (char)d[at++];
    for (int j = 0; j < 3 && at < n; j++) cc[j] = (char)d[at++];
    for (int j = 0; j < 7 && at < n; j++) board[j] = (char)d[at++];
    int got = wake_fw_locale((const char (*)[8])locs, nl, lang, cc, board);
    /* the model: the zone's country, else <lang>-<LANG>, else the board's locale of the language, else its only one */
    int want = -1; size_t ll = strlen(lang);
    int lang_ok = ll >= 2 && ll <= 3;
    for (size_t i = 0; i < ll; i++) lang_ok &= is_lower((unsigned char)lang[i]);
    if (lang_ok) {
        char w[16];
        if (strlen(cc) == 2 && is_upper((unsigned char)cc[0]) && is_upper((unsigned char)cc[1])) {
            snprintf(w, sizeof w, "%s-%s", lang, cc);
            for (int i = 0; i < nl && want < 0; i++) if (!strcmp(locs[i], w)) want = i;
        }
        if (want < 0) {
            char up[4]; for (size_t i = 0; i <= ll; i++) up[i] = (char)toupper((unsigned char)lang[i]);
            snprintf(w, sizeof w, "%s-%s", lang, up);
            for (int i = 0; i < nl && want < 0; i++) if (!strcmp(locs[i], w)) want = i;
        }
        if (want < 0) {
            int of = 0, only = -1, b = -1;
            for (int i = 0; i < nl; i++) {
                if (strncmp(locs[i], lang, ll) || locs[i][ll] != '-') continue;
                if (b < 0 && !strcmp(locs[i], board)) b = i;
                of++; if (only < 0) only = i;
            }
            want = b >= 0 ? b : of == 1 ? only : -1;
        }
    }
    CHECK(got == want, "wake_fw_locale(%d locales, \"%s\", \"%s\", \"%s\"): %d, the rule %d", nl, lang, cc, board, got, want);
}

/* ---------------------------------------------------------------- the scan */

static char base[200];
static const char *const LOCS[] = { "de-DE", "en-US", "en-GB", "en-CA", "es-419", "abc-419", "fil-PH", "ja-JP", "world", "de-de", "DE-DE",
                                    "en-USA", "e-US", "en_US", "fr-FR" };
static const char *const WORDS[] = { "ALEXA", "COMPUTER", "ECHO", "AMAZON", "HEY_DISNEY", "W9", "Alexa", "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA",
                                     "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA", ".HIDDEN", "9LIVES", "A" };
static const char *const LANGS[] = { "", "de", "en", "es", "abc", "fil", "ja", "auto", "fr", "xx" };
static const char *const CCS[] = { "", "DE", "GB", "US", "CA", "PH", "gb" };
#define N(a) (sizeof (a) / sizeof *(a))

struct rd { const uint8_t *p; size_t n; };
static unsigned r8(struct rd *r) { if (!r->n) return 0; r->n--; return *r->p++; }
static void rname(struct rd *r, char *out, size_t cap, const char *const *dict, size_t nd)
{
    unsigned sel = r8(r);
    if (sel < 200) { snprintf(out, cap, "%s", dict[sel % nd]); return; }
    size_t len = 1 + (sel - 200) % 40, k = 0;                      /* raw bytes, no '/' nor NUL */
    for (; k < len && k < cap - 1 && r->n; k++) { unsigned c = r8(r); out[k] = (char)(c == '/' || !c ? 'x' : c); }
    if (!k) out[k++] = 'x';
    out[k] = 0;
    if (!strcmp(out, ".") || !strcmp(out, "..")) snprintf(out, cap, "dot");
}

static int regular_readable(const char *p) { struct stat st; return !stat(p, &st) && S_ISREG(st.st_mode) && !access(p, R_OK); }
static int is_dir(const char *p) { struct stat st; return !stat(p, &st) && S_ISDIR(st.st_mode); }
static int cmp_str(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

/* the tree away again (links not followed): fast enough for every input */
static void rm_tree(const char *p)
{
    struct stat st; DIR *dd; struct dirent *e; char q[1024];
    if (lstat(p, &st)) return;
    if (S_ISDIR(st.st_mode) && (dd = opendir(p))) {
        while ((e = readdir(dd))) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            snprintf(q, sizeof q, "%s/%s", p, e->d_name); rm_tree(q);
        }
        closedir(dd);
        rmdir(p);
    } else unlink(p);
}

/* a file at p (a FIFO there is left alone: opened for writing it would wait for a reader) */
static void mkfile(const char *p, const char *text)
{
    int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC | O_NONBLOCK, 0644);
    if (fd < 0) return;
    if (text && write(fd, text, strlen(text)) < 0) {}
    close(fd);
}

struct ident { dev_t dev; ino_t ino; };
static int has_ident(const struct ident *s, int n, const struct stat *st) { for (int i = 0; i < n; i++) if (s[i].dev == st->st_dev && s[i].ino == st->st_ino) return 1; return 0; }

static void scan_case(const uint8_t *d, size_t n)
{
    char kw[300], state[300], p[700], q[700], a[64], b[64];
    struct rd r = { d, n };
    snprintf(kw, sizeof kw, "%s/kw", base); snprintf(state, sizeof state, "%s/state", base);
    rm_tree(kw); mkdir(kw, 0755); mkdir(state, 0755);
    setenv("HASSMIC_FW_KEYWORDS", kw, 1); setenv("HASSMIC_STATE", state, 1);
    page_lang = LANGS[r8(&r) % N(LANGS)]; zone_lang = LANGS[r8(&r) % N(LANGS)];
    if (!strcmp(zone_lang, "auto")) zone_lang = "";
    zone_cc = CCS[r8(&r) % N(CCS)]; zone_how = r8(&r) % 4 ? "home" : "guess";
    int room = (int)(r8(&r) % 13) - 2;
    char picks[300] = "";
    struct core_wake_word listed[16]; int nlisted = 1;
    memset(listed, 0, sizeof listed);
    snprintf(listed[0].id, sizeof listed[0].id, "alexa"); snprintf(listed[0].manifest, sizeof listed[0].manifest, "%s", BOARD);
    for (int steps = 0; steps < 64 && r.n; steps++) {
        unsigned kind = r8(&r) % 8;
        rname(&r, a, sizeof a, LOCS, N(LOCS)); rname(&r, b, sizeof b, WORDS, N(WORDS));
        switch (kind) {
        case 0: snprintf(p, sizeof p, "%s/%s", kw, a); mkdir(p, 0755); break;
        case 1: case 2: {                                                       /* a set: folders and its manifest */
            snprintf(p, sizeof p, "%s/%s", kw, a); mkdir(p, 0755);
            snprintf(p, sizeof p, "%s/%s/%s", kw, a, b); mkdir(p, 0755);
            snprintf(p, sizeof p, "%s/%s/%s/pryon.manifest", kw, a, b);
            if (kind == 2 && r8(&r) % 3 == 0) mkfifo(p, 0644);
            else if (kind == 2 && r8(&r) % 2) mkdir(p, 0755);
            else mkfile(p, "model pryon\n");
            break; }
        case 3: snprintf(p, sizeof p, "%s/%s", kw, a); mkfile(p, NULL); break;     /* a file for a folder */
        case 4: {                                                               /* a link: a locale to another, a set to another, to nothing, a loop */
            unsigned how = r8(&r) % 5;
            if (how == 0) { snprintf(p, sizeof p, "%s/%s", kw, a); if (symlink(b[0] ? LOCS[(unsigned char)b[0] % N(LOCS)] : "x", p)) {} }
            else if (how == 1) { snprintf(p, sizeof p, "%s/%s", kw, a); mkdir(p, 0755); snprintf(p, sizeof p, "%s/%s/%s", kw, a, b);
                                 if (symlink(WORDS[(unsigned char)a[0] % N(WORDS)], p)) {} }
            else if (how == 2) { snprintf(p, sizeof p, "%s/%s/%s", kw, a, b); mkdir(p, 0755); snprintf(p, sizeof p, "%s/%s/%s/pryon.manifest", kw, a, b);
                                 if (symlink("/nonexistent/pryon.manifest", p)) {} }
            else if (how == 3) { snprintf(p, sizeof p, "%s/%s", kw, a); if (symlink(a, p)) {} }
            else { snprintf(p, sizeof p, "%s/%s", kw, a); mkdir(p, 0755); snprintf(p, sizeof p, "%s/%s/%s", kw, a, b); mkdir(p, 0755);
                   snprintf(p, sizeof p, "%s/%s/%s/pryon.manifest", kw, a, b);
                   snprintf(q, sizeof q, "%s/%s/%s/pryon.manifest", kw, LOCS[(unsigned char)b[0] % N(LOCS)], WORDS[(unsigned char)a[0] % N(WORDS)]);
                   if (symlink(q, p)) {} }
            break; }
        case 5: {                                                               /* a pick: "<word>-<locale>", the word in small letters */
            char w[64]; size_t i = 0;
            for (; b[i] && i < sizeof w - 1; i++) w[i] = r8(&r) % 8 ? (char)tolower((unsigned char)b[i]) : b[i];
            w[i] = 0;
            size_t pl = strlen(picks);
            if (pl < sizeof picks - 100) snprintf(picks + pl, sizeof picks - pl, "%s-%s%s", w, a, r8(&r) % 4 ? "\n" : " ");
            break; }
        case 6:                                                                 /* a set downloaded under an id the firmware's may have */
            if (nlisted < 16) {
                char w[64]; size_t i = 0; for (; b[i] && i < sizeof w - 1; i++) w[i] = (char)tolower((unsigned char)b[i]); w[i] = 0;
                snprintf(listed[nlisted].id, sizeof listed[0].id, "%.31s-%.7s", w, a);
                if (r8(&r) % 2) snprintf(listed[nlisted].manifest, sizeof listed[0].manifest, "/data/local/hassmic/models/%.40s/pryon.manifest", listed[nlisted].id);
                else snprintf(listed[nlisted].manifest, sizeof listed[0].manifest, "%.200s/%.7s/%.31s/pryon.manifest", kw, a, b);   /* -m's path, another id */
                if (r8(&r) % 2) snprintf(listed[nlisted].id, sizeof listed[0].id, "other%d", nlisted);
                nlisted++;
            }
            break;
        case 7: snprintf(p, sizeof p, "%s/%s", kw, a); mkdir(p, 0755); snprintf(p, sizeof p, "%s/%s/%s", kw, a, b); mkfile(p, NULL); break;
        }
    }
    snprintf(p, sizeof p, "%s/wake_word", state);
    mkfile(p, picks);

    struct core_wake_word out[WAKE_FW_MAX];
    memset(out, 0x5a, sizeof out);
    fflush(stderr); if (null_fd >= 0) dup2(null_fd, 2);
    int k = wake_fw_scan(BOARD, listed, nlisted, room, out);
    fflush(stderr); if (err_fd >= 0) dup2(err_fd, 2);

    /* ---- the model */
    char *locs[256]; int nl = 0; DIR *dd; struct dirent *e;
    if ((dd = opendir(kw))) {
        while ((e = readdir(dd)) && nl < 256) {
            snprintf(p, sizeof p, "%s/%s", kw, e->d_name);
            if (m_locale(e->d_name) && is_dir(p)) locs[nl++] = strdup(e->d_name);
        }
        closedir(dd);
    }
    qsort(locs, (size_t)nl, sizeof *locs, cmp_str);
    int nl_all = nl;
    if (nl > 48) nl = 48;
    char lang[16] = "";
    snprintf(lang, sizeof lang, "%s", page_lang[0] && strcmp(page_lang, "auto") ? page_lang : zone_lang);
    char cc[3] = "";
    if (zone_cc[0] && strcmp(zone_how, "guess")) snprintf(cc, sizeof cc, "%s", zone_cc);
    char larr[48][8]; for (int i = 0; i < nl; i++) snprintf(larr[i], 8, "%s", locs[i]);
    int li = nl && lang[0] ? wake_fw_locale((const char (*)[8])larr, nl, lang, cc, "en-US") : -1;
    char cand[2 + 16][2][64]; int nc = 0, saved;
    /* the picks: the first two words of state/wake_word that are <word in small letters>-<locale> */
    snprintf(p, sizeof p, "%s/wake_word", state);
    { FILE *f = fopen(p, "r"); char tok[64];
      for (int s = 0; f && s < WAKE_SLOTS && fscanf(f, "%63s", tok) == 1; s++) {
          char *dash = strchr(tok, '-'); if (!dash) continue;
          size_t wl = (size_t)(dash - tok); if (!wl || wl > 31) continue;
          char W[32]; int lower = 1;
          for (size_t i = 0; i < wl; i++) { lower &= !is_upper((unsigned char)tok[i]); W[i] = (char)toupper((unsigned char)tok[i]); }
          W[wl] = 0;
          if (!lower || !m_word(W) || !m_locale(dash + 1)) continue;
          snprintf(cand[nc][0], 64, "%s", W); snprintf(cand[nc][1], 64, "%s", dash + 1); nc++;
      }
      if (f) fclose(f); }
    saved = nc; (void)saved;
    if (li >= 0) {
        char *ws[256]; int nw = 0;
        snprintf(q, sizeof q, "%s/%s", kw, larr[li]);
        if ((dd = opendir(q))) {
            while ((e = readdir(dd)) && nw < 256) {
                snprintf(p, sizeof p, "%s/%s/%s/pryon.manifest", kw, larr[li], e->d_name);
                if (m_word(e->d_name) && regular_readable(p)) ws[nw++] = strdup(e->d_name);
            }
            closedir(dd);
        }
        qsort(ws, (size_t)nw, sizeof *ws, cmp_str);
        for (int i = 0; i < nw; i++) { if (i < 16) { snprintf(cand[nc][0], 64, "%s", ws[i]); snprintf(cand[nc][1], 64, "%s", larr[li]); nc++; } free(ws[i]); }
    }
    for (int i = 0; i < nl_all; i++) free(locs[i]);
    struct ident ids[64]; int ni = 0; struct stat st;
    if (!stat(BOARD, &st)) { ids[ni].dev = st.st_dev; ids[ni++].ino = st.st_ino; }
    snprintf(p, sizeof p, "%s/en-US/ALEXA/pryon.manifest", kw);
    if (regular_readable(p) && !stat(p, &st)) { ids[ni].dev = st.st_dev; ids[ni++].ino = st.st_ino; }
    for (int i = 0; i < nlisted; i++) if (wake_is_vendor(listed[i].manifest) && !stat(listed[i].manifest, &st)) { ids[ni].dev = st.st_dev; ids[ni++].ino = st.st_ino; }
    char want_id[WAKE_FW_MAX][64], want_m[WAKE_FW_MAX][256]; int nwant = 0, cap = room < 0 ? 0 : room > WAKE_FW_MAX ? WAKE_FW_MAX : room;
    for (int c = 0; c < nc; c++) {
        char id[80]; size_t i;
        for (i = 0; cand[c][0][i]; i++) id[i] = (char)tolower((unsigned char)cand[c][0][i]);
        snprintf(id + i, sizeof id - i, "-%s", cand[c][1]);
        if (!strcmp(cand[c][1], "en-US") && !strcmp(cand[c][0], "ALEXA")) continue;
        snprintf(p, sizeof p, "%s/%s/%s/pryon.manifest", kw, cand[c][1], cand[c][0]);
        if (!regular_readable(p)) continue;
        int dup = 0;
        for (int j = 0; j < nwant; j++) dup |= !strcmp(want_id[j], id);
        for (int j = 0; j < nlisted; j++) dup |= !strcmp(listed[j].id, id);
        stat(p, &st);
        if (dup || has_ident(ids, ni, &st)) continue;
        if (nwant >= cap) continue;
        snprintf(want_id[nwant], 64, "%s", id); snprintf(want_m[nwant], 256, "%s", p); nwant++;
        ids[ni].dev = st.st_dev; ids[ni++].ino = st.st_ino;
    }
    if (getenv("LIVEFUZZ_TRACE")) {
        fprintf(stderr, "tree %s (kept)\n", kw);
        for (int i = 0; i < k; i++) fprintf(stderr, "  listed %s %s\n", out[i].id, out[i].manifest);
        for (int i = 0; i < nwant; i++) fprintf(stderr, "  rules  %s %s\n", want_id[i], want_m[i]);
        for (int i = 0; i < nlisted; i++) fprintf(stderr, "  before %s %s\n", listed[i].id, listed[i].manifest);
    }
    CHECK(k == nwant, "wake_fw_scan listed %d, the rules %d (language \"%s\", locale %s, picks \"%s\", room %d)", k, nwant, lang, li >= 0 ? larr[li] : "-", picks, room);
    for (int i = 0; i < k; i++)
        CHECK(!strcmp(out[i].id, want_id[i]) && !strcmp(out[i].manifest, want_m[i]) && !out[i].name[0] && !out[i].lang[0],
              "entry %d: %s %s, the rules %s %s", i, out[i].id, out[i].manifest, want_id[i], want_m[i]);
    if (!getenv("LIVEFUZZ_TRACE")) rm_tree(kw);
}

static void rm_base(void) { if (!getenv("LIVEFUZZ_TRACE")) rm_tree(base); }

int LLVMFuzzerInitialize(int *argc, char ***argv)
{
    const char *dir = getenv("LIVEFUZZ_SEEDS"), *t = getenv("TMPDIR");
    (void)argc; (void)argv;
    null_fd = open("/dev/null", O_WRONLY); err_fd = dup(2);
    snprintf(base, sizeof base, "%s/livefuzz-wakefw.%d", access("/dev/shm", W_OK) ? t ? t : "/tmp" : "/dev/shm", (int)getpid());
    mkdir(base, 0755);
    atexit(rm_base);
    if (!dir) return 0;
    static const char *const paths[] = { "/system/local/models/keyword/en-US/ALEXA/pryon.manifest", "//de-DE/ALEXA/pryon.manifest",
                                         "/a/es-419/HEY_DISNEY/pryon.manifest", "/a/abc-419/W/pryon.manifest", "/a/en-US//pryon.manifest" };
    for (unsigned i = 0; i < N(paths); i++) {
        uint8_t in[300]; size_t n = strlen(paths[i]); in[0] = 0; memcpy(in + 1, paths[i], n);
        char name[16]; snprintf(name, sizeof name, "split-%u", i); FILE *f; char path[600];
        snprintf(path, sizeof path, "%s/seed-%s", dir, name); if ((f = fopen(path, "wb"))) { fwrite(in, 1, n + 1, f); fclose(f); }
    }
    {   /* a tree: German, English and es-419 sets, picks of two locales */
        static const uint8_t tree[] = { 2, 1, 2, 1, 1, 8,   1, 0, 0,  1, 0, 1,  1, 1, 2,  2, 4, 4, 0,  1, 2, 1,  5, 4, 1, 1, 1,  5, 0, 2, 1, 1,
                                        4, 3, 0, 0,  6, 0, 2, 1,  3, 6, 0,  7, 0, 5 };
        char path[600]; FILE *f; snprintf(path, sizeof path, "%s/seed-tree", dir);
        if ((f = fopen(path, "wb"))) { fwrite(tree, 1, sizeof tree, f); fclose(f); }
    }
    return 0;
}

int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n)
{
    if (!n) return 0;
    switch (d[0] % 3) {
    case 0: split_case(d + 1, n - 1); break;
    case 1: locale_case(d + 1, n - 1); break;
    case 2: scan_case(d + 1, n - 1); break;
    }
    return 0;
}
