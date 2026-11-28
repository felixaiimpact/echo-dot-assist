/* The firmware's own wake word model sets beside its default one: which ones Amazon's engine lists (wake_fw.h has the
 * rule, docs/live.md "Firmware wake word models" the reasons and what to check on an Echo).
 *
 * The tree is Amazon's (/system, read-only), but nothing in it is taken on trust beyond what a set downloaded from
 * Amazon is: only two levels are read, <root>/<locale>/<WORD>/pryon.manifest, never deeper and never recursively (a
 * link that loops fails stat() with ELOOP and is passed over); names are held to the shapes Amazon's have before
 * anything is built from them, a manifest must be a regular file this process can read, and at most ENTRIES_MAX
 * entries of a folder are looked at, so a folder of a million entries costs what one of 256 does.  libpryon opens the
 * manifest only when a set is picked (main.c wake_open_word), as for any set. */
#include "wake_fw.h"
#include "clock.h"
#include "settings.h"
#include "wake.h"
#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define ENTRIES_MAX 256                 /* entries of one folder looked at */
#define LOCALES_MAX 48                  /* locale folders kept (athena: 21) */
#define WORDS_MAX 16                    /* word folders of the locale kept (checkers: 4) */
#define ROOT_MAX 200                    /* the tree's path: with a locale (7), a word (31) and "/pryon.manifest" every
                                         * manifest's path fits core_wake_word's 256 */

/* "de-DE", "en-US", "es-419": two or three small letters, a dash, two capitals or three digits.  "world" (checkers'
 * world/ALEXA, a set for no locale) is none: Home Assistant is told a language per set, and the aligner's file and the
 * listing rule both go by the locale */
static int locale_ok(const char *s)
{
    size_t k = 0;
    while (k < 4 && s[k] >= 'a' && s[k] <= 'z') k++;
    if ((k != 2 && k != 3) || s[k] != '-') return 0;
    const char *r = s + k + 1; size_t m = strnlen(r, 4);
    if (m == 2) return isupper((unsigned char)r[0]) && isupper((unsigned char)r[1]);
    return m == 3 && isdigit((unsigned char)r[0]) && isdigit((unsigned char)r[1]) && isdigit((unsigned char)r[2]);
}

/* "ALEXA", "COMPUTER", "HEY_DISNEY": the keyword as words.shrunk.txt names it, in capitals (the folder's name is what
 * the id is made of, and main.c wake_open_word looks that keyword up in the set) */
static int word_ok(const char *s)
{
    size_t n = strnlen(s, 32);
    if (!n || n > 31 || !isupper((unsigned char)s[0])) return 0;
    for (; *s; s++) if (!isupper((unsigned char)*s) && !isdigit((unsigned char)*s) && *s != '_') return 0;
    return 1;
}

int wake_fw_split(const char *m, char *root, size_t cap, char loc[8], char word[32])
{
    static const char tail[] = "/pryon.manifest";
    size_t n = m ? strnlen(m, 256) : 0, t = sizeof tail - 1;
    if (n <= t || n > 255 || m[0] != '/' || strcmp(m + n - t, tail)) return -1;
    const char *end = m + n - t, *w = end, *l;
    while (w > m && w[-1] != '/') w--;                      /* <WORD> */
    if (w <= m + 1 || end - w > 31) return -1;
    l = w - 1;
    while (l > m && l[-1] != '/') l--;                      /* <locale> */
    if (l <= m + 1 || w - 1 - l > 7) return -1;
    snprintf(word, 32, "%.*s", (int)(end - w), w);
    snprintf(loc, 8, "%.*s", (int)(w - 1 - l), l);
    size_t r = (size_t)(l - 1 - m);                          /* the root, without the slash before <locale> */
    if (!word_ok(word) || !locale_ok(loc) || !r || r > ROOT_MAX || r >= cap) return -1;
    snprintf(root, cap, "%.*s", (int)r, m);
    return 0;
}

int wake_fw_locale(const char (*locs)[8], int n, const char *lang, const char *cc, const char *board_loc)
{
    char want[8]; size_t ll = strnlen(lang, 4); int only = -1, of_lang = 0;
    if (ll < 2 || ll > 3) return -1;
    for (size_t i = 0; i < ll; i++) if (lang[i] < 'a' || lang[i] > 'z') return -1;
    if (cc && isupper((unsigned char)cc[0]) && isupper((unsigned char)cc[1]) && !cc[2]) {
        snprintf(want, sizeof want, "%s-%s", lang, cc);      /* the zone's country: en in Britain is en-GB */
        for (int i = 0; i < n; i++) if (!strcmp(locs[i], want)) return i;
    }
    want[ll] = '-';                                          /* the language's own country: de-DE, fr-FR, it-IT */
    for (size_t i = 0; i < ll; i++) { want[i] = lang[i]; want[ll + 1 + i] = (char)toupper((unsigned char)lang[i]); }
    want[2 * ll + 1] = 0;
    for (int i = 0; i < n; i++) if (!strcmp(locs[i], want)) return i;
    for (int i = 0; i < n; i++) {
        if (strncmp(locs[i], lang, ll) || locs[i][ll] != '-') continue;
        if (board_loc && !strcmp(locs[i], board_loc)) return i;      /* the board's own (en-US: English's) */
        of_lang++; only = i;
    }
    return of_lang == 1 ? only : -1;                         /* the language's only one: ja-JP, pt-BR */
}

/* the language spoken here, "de": the page's setting as this start has it (state/config, a preset over it: the scan at
 * start comes before settings_load), else core_speech_language's (the setting once loaded, else the time zone's) */
static void spoken(char *lang, size_t cap)
{
    char v[16];
    if (!settings_peek("speech_language", v, sizeof v) && v[0] && strcmp(v, "auto")) { snprintf(lang, cap, "%s", v); return; }
    core_speech_language(lang, cap);
}

/* the country the zone was found by (Home Assistant's home location, the Wi-Fi's), else the home's, else the Wi-Fi's
 * (clock.c state/zone); "" none.  Only to choose among one language's locales, never logged: the home's country is
 * private (logread.h) */
static void country(char cc[3])
{
    char zone[100], c[3][3]; const char *how = "";
    cc[0] = 0;
    if (!clock_zone_info(zone, sizeof zone, &how, c)) return;
    int known = !strcmp(how, "home") || !strcmp(how, "wifi") || !strcmp(how, "kept");
    snprintf(cc, 3, "%s", known && c[0][0] ? c[0] : c[1][0] ? c[1] : c[2]);
}

static int is_dir(const char *p) { struct stat st; return !stat(p, &st) && S_ISDIR(st.st_mode); }

/* <root>/<loc>/<word>/pryon.manifest into p if it is a regular file this process can read; its stat into st */
static int set_at(const char *root, const char *loc, const char *word, char *p, size_t cap, struct stat *st)
{
    int k = snprintf(p, cap, "%s/%s/%s/pryon.manifest", root, loc, word);
    return k > 0 && (size_t)k < cap && !stat(p, st) && S_ISREG(st->st_mode) && !access(p, R_OK) ? 0 : -1;
}

/* the files that may not come again: the board's set, every set listed, every one taken here */
struct idents { struct { dev_t dev; ino_t ino; } f[2 + 16 + WAKE_FW_MAX]; int n; };
static void ident_add(struct idents *s, const struct stat *st)
{
    if (s->n < (int)(sizeof s->f / sizeof *s->f)) { s->f[s->n].dev = st->st_dev; s->f[s->n].ino = st->st_ino; s->n++; }
}
static int ident_has(const struct idents *s, const struct stat *st)
{
    for (int i = 0; i < s->n; i++) if (s->f[i].dev == st->st_dev && s->f[i].ino == st->st_ino) return 1;
    return 0;
}

/* s into the sorted a[0..*n) of names w bytes each, the max smallest kept: which ones a folder of too many gives is
 * then its names' and not readdir's order, the same at every start */
static void keep(char *a, int *n, int max, size_t w, const char *s)
{
    int i = *n;
    if (i == max && strcmp(s, a + (size_t)(max - 1) * w) >= 0) return;
    if (i == max) i--;
    for (; i > 0 && strcmp(a + (size_t)(i - 1) * w, s) > 0; i--) memcpy(a + (size_t)i * w, a + (size_t)(i - 1) * w, w);
    snprintf(a + (size_t)i * w, w, "%s", s);
    if (*n < max) (*n)++;
}

/* state/wake_word's ids that name a set of the firmware's shape ("computer-de-DE") into cand: (WORD, locale) */
static int picks(char (*cand)[2][32], int max, char *path, size_t cap)
{
    const char *sd = getenv("HASSMIC_STATE"); char tok[64]; FILE *f; int n = 0;
    snprintf(path, cap, "%s/wake_word", sd ? sd : "/data/local/hassmic/state");
    if (!(f = fopen(path, "r"))) return 0;
    for (int s = 0; s < WAKE_SLOTS && n < max && fscanf(f, "%63s", tok) == 1; s++) {
        char *dash = strchr(tok, '-'); size_t wl = dash ? (size_t)(dash - tok) : 0; int lower = 1;
        if (!wl || wl > 31 || !locale_ok(dash + 1)) continue;             /* a locale as the scan takes one: "abc-419" too */
        for (size_t i = 0; i < wl; i++) { lower &= !isupper((unsigned char)tok[i]); cand[n][0][i] = (char)toupper((unsigned char)tok[i]); }
        cand[n][0][wl] = 0;
        if (!lower || !word_ok(cand[n][0])) continue;            /* ids are in small letters: "COMPUTER-de-DE" is none */
        snprintf(cand[n][1], sizeof cand[n][1], "%s", dash + 1); n++;
    }
    fclose(f);
    return n;
}

int wake_fw_scan(const char *board_manifest, const struct core_wake_word *listed, int n, int room,
                 struct core_wake_word out[WAKE_FW_MAX])
{
    char root[ROOT_MAX + 1], bloc[8], bword[32], p[256], lang[16] = "", cc[3] = "", picked[300];
    char locs[LOCALES_MAX][8], words[WORDS_MAX][32], cand[WAKE_SLOTS + WORDS_MAX][2][32];
    int nl = 0, nw = 0, nc, saved, k = 0, full = 0, li = -1;
    struct idents id = { .n = 0 }; struct stat st; DIR *d; struct dirent *e;
    const char *env = getenv("HASSMIC_FW_KEYWORDS");
    if (room > WAKE_FW_MAX) room = WAKE_FW_MAX;
    if (room < 0) room = 0;
    if (wake_fw_split(board_manifest, root, sizeof root, bloc, bword)) {
        fprintf(stderr, "wake word: the firmware's other model sets not looked for: %s is not <folder>/<locale>/<WORD>/pryon.manifest\n",
                board_manifest ? board_manifest : "(none)");
        return 0;
    }
    if (env) { if (!env[0] || strlen(env) > ROOT_MAX) return 0; snprintf(root, sizeof root, "%s", env); }
    if (!(d = opendir(root))) return 0;                       /* none there (the PC): nothing, not a word */
    for (int seen = 0; (e = readdir(d)) && seen < ENTRIES_MAX; seen++) {
        if (!locale_ok(e->d_name) || strlen(e->d_name) > 7) continue;
        snprintf(p, sizeof p, "%s/%s", root, e->d_name);
        if (is_dir(p)) keep(locs[0], &nl, LOCALES_MAX, sizeof locs[0], e->d_name);
    }
    closedir(d);
    /* the board's set as /system has it and as this tree has it (the same file on an Echo; HASSMIC_FW_KEYWORDS's on the
     * PC), and each set listed so far, by its file */
    if (!stat(board_manifest, &st)) ident_add(&id, &st);
    if (!set_at(root, bloc, bword, p, sizeof p, &st)) ident_add(&id, &st);
    for (int i = 0; i < n && i < 16; i++) if (wake_is_vendor(listed[i].manifest) && !stat(listed[i].manifest, &st)) ident_add(&id, &st);
    /* the picks first: listed whatever the language says now (and first to have a place), or a pick made under another
     * language would fall back to Alexa at the next start */
    nc = saved = picks(cand, WAKE_SLOTS, picked, sizeof picked);
    spoken(lang, sizeof lang);
    if (nl && lang[0]) { country(cc); li = wake_fw_locale((const char (*)[8])locs, nl, lang, cc, bloc); }
    if (li >= 0) {
        snprintf(p, sizeof p, "%s/%s", root, locs[li]);
        if ((d = opendir(p))) {
            for (int seen = 0; (e = readdir(d)) && seen < ENTRIES_MAX; seen++)
                if (word_ok(e->d_name) && !set_at(root, locs[li], e->d_name, p, sizeof p, &st)) keep(words[0], &nw, WORDS_MAX, sizeof words[0], e->d_name);
            closedir(d);
        }
        for (int i = 0; i < nw; i++) { snprintf(cand[nc][0], sizeof cand[0][0], "%.31s", words[i]); snprintf(cand[nc][1], sizeof cand[0][1], "%.7s", locs[li]); nc++; }
    }
    for (int c = 0; c < nc; c++) {
        const char *word = cand[c][0], *loc = cand[c][1]; char cid[64]; int dup = 0;
        snprintf(cid, sizeof cid, "%.31s-%.7s", word, loc);
        for (char *q = cid; *q != '-'; q++) *q = (char)tolower((unsigned char)*q);
        if (!strcmp(loc, bloc) && !strcmp(word, bword)) continue;         /* the board's own: listed as board.wake_id */
        if (set_at(root, loc, word, p, sizeof p, &st)) continue;          /* not there (a pick's set gone), unreadable */
        for (int i = 0; i < k; i++) dup |= !strcmp(out[i].id, cid);
        if (dup) continue;                                                /* a pick that is the locale's too */
        for (int i = 0; i < n; i++) dup |= !strcmp(listed[i].id, cid);
        if (dup) { fprintf(stderr, "wake word: the firmware's %s left out: the one downloaded is listed under that id\n", cid); continue; }
        if (ident_has(&id, &st)) continue;                                /* a link to a set listed (en-CA -> en-US) */
        if (k >= room) { full++; continue; }
        snprintf(out[k].id, sizeof out[k].id, "%s", cid); snprintf(out[k].manifest, sizeof out[k].manifest, "%.255s", p);
        out[k].name[0] = out[k].lang[0] = 0;
        ident_add(&id, &st);
        if (c < saved && (li < 0 || strcmp(loc, locs[li]))) fprintf(stderr, "wake word: the firmware's %s listed: it is picked (%s)\n", cid, picked);
        k++;
    }
    if (full) fprintf(stderr, "wake word: %d of the firmware's model sets left out: the list is full\n", full);
    /* a word only where the firmware has more than the board's set (the Dots: en-US/ALEXA alone, nothing to say) */
    if (li >= 0 && (k || nl > 1 || nw > 1)) {
        char ids[WAKE_FW_MAX * 64 + 1] = ""; size_t m = 0;
        for (int i = 0; i < k; i++) if (!strcmp(strchr(out[i].id, '-') + 1, locs[li])) m += (size_t)snprintf(ids + m, sizeof ids - m, " %s", out[i].id);
        fprintf(stderr, "wake word: the firmware has model sets for %d locale%s; %s's (%s spoken):%s\n", nl, nl == 1 ? "" : "s", locs[li], lang, m ? ids : " none more");
    } else if (li < 0 && (nl > 1 || (nl == 1 && strcmp(locs[0], bloc))))
        fprintf(stderr, "wake word: the firmware has model sets for %d locale%s; none listed for the language spoken: %s\n", nl, nl == 1 ? "" : "s",
                lang[0] ? "none of them is of it, or several and none of its country" : "none known yet (the page's \"Language you speak\", else Home Assistant's time zone; read at the start)");
    return k;
}
