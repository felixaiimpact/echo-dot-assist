/* wake_fw.c: the board manifests' shape (every devices/<codename>/board.c's, and ones that are not: nothing listed),
 * the locale picked for a language and country, and the scan against a stand-in tree ($HASSMIC_FW_KEYWORDS) with
 * junk in it: files where folders belong and folders where files do, a FIFO, links that loop or lead nowhere or to a
 * set listed already, names too long or of the wrong shape, an unreadable set, a folder of 600 entries, too many
 * words; the picks of state/wake_word listed whatever the language; a downloaded set of the same id; room and the cap.
 * The language, the zone's country and the list so far are this file's stand-ins for settings.c, main.c and clock.c. */
#include "wake_fw.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int fails;
static void check(int ok, const char *what) { printf("%s %s\n", ok ? "ok  " : "FAIL", what); if (!ok) fails++; }

/* stand-ins: the page's language, the zone's language, the zone's country */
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
static char tmp[64] = "/tmp/wake_fw_test.XXXXXX", kw[128], state[128];

static void mk(const char *rel) { char p[400]; snprintf(p, sizeof p, "%s/%s", kw, rel); mkdir(p, 0755); }
static void set(const char *rel)            /* <rel>/pryon.manifest, folders made */
{
    char p[400], *s; snprintf(p, sizeof p, "%s/%s/pryon.manifest", kw, rel);
    for (s = strchr(p + strlen(kw) + 1, '/'); s; s = strchr(s + 1, '/')) { *s = 0; mkdir(p, 0755); *s = '/'; }
    FILE *f = fopen(p, "w"); if (f) { fputs("model pryon\n", f); fclose(f); }
}
static void file(const char *rel) { char p[400]; snprintf(p, sizeof p, "%s/%s", kw, rel); FILE *f = fopen(p, "w"); if (f) fclose(f); }
static void link_(const char *to, const char *rel) { char p[400]; snprintf(p, sizeof p, "%s/%s", kw, rel); if (symlink(to, p)) perror(p); }
static void picks(const char *text) { char p[200]; snprintf(p, sizeof p, "%s/wake_word", state); FILE *f = fopen(p, "w"); if (f) { fputs(text, f); fclose(f); } }

static struct core_wake_word listed[16], out[WAKE_FW_MAX];
static int nlisted;
static void list_reset(void)
{
    memset(listed, 0, sizeof listed); nlisted = 1;
    snprintf(listed[0].id, sizeof listed[0].id, "alexa"); snprintf(listed[0].manifest, sizeof listed[0].manifest, "%s", BOARD);
}
static void list_add(const char *id, const char *manifest)
{
    snprintf(listed[nlisted].id, sizeof listed[0].id, "%s", id); snprintf(listed[nlisted].manifest, sizeof listed[0].manifest, "%s", manifest); nlisted++;
}

/* the scan's ids, " "-joined */
static const char *scan(int room)
{
    static char s[WAKE_FW_MAX * 64 + 1]; size_t m = 0;
    int k = wake_fw_scan(BOARD, listed, nlisted, room, out);
    s[0] = 0;
    for (int i = 0; i < k; i++) m += (size_t)snprintf(s + m, sizeof s - m, "%s%s", i ? " " : "", out[i].id);
    return s;
}

/* every board.c's .wake_manifest = "..." */
static void boards(void)
{
    DIR *d = opendir("devices"); struct dirent *e; int n = 0, good = 0;
    if (!d) { check(0, "devices/ readable (run from the tree's root, as make does)"); return; }
    while ((e = readdir(d))) {
        char p[300], line[400], *q, *r; FILE *f;
        if (e->d_name[0] == '.') continue;
        snprintf(p, sizeof p, "devices/%s/board.c", e->d_name);
        if (!(f = fopen(p, "r"))) continue;
        while (fgets(line, sizeof line, f))
            if ((q = strstr(line, ".wake_manifest")) && (q = strchr(q, '"')) && (r = strchr(q + 1, '"'))) {
                char m[300], root[256], loc[8], word[32]; *r = 0; snprintf(m, sizeof m, "%s", q + 1); n++;
                int ok = !wake_fw_split(m, root, sizeof root, loc, word) && !strcmp(root, "/system/local/models/keyword");
                good += ok;
                /* a note, not a failure: such a board lists its own set alone, as before (a new board of upstream's
                 * must not stop the fork's tests), but its firmware's other sets would want a look */
                if (!ok) printf("note %s: %s is of another shape: that model lists none of its firmware's other sets\n", p, m);
            }
        fclose(f);
    }
    closedir(d);
    char what[160]; snprintf(what, sizeof what, "the boards' wake_manifest: %d of %d /system/local/models/keyword/<locale>/<WORD>/pryon.manifest (all 9 of 2026-11-27)", good, n);
    check(n >= 9 && good >= 9, what);
}

int main(void)
{
    char root[256], loc[8], word[32], what[300], p[400]; const char *s;
    if (!mkdtemp(tmp)) { perror("mkdtemp"); return 1; }
    snprintf(kw, sizeof kw, "%s/kw", tmp); snprintf(state, sizeof state, "%s/state", tmp);
    mkdir(kw, 0755); mkdir(state, 0755);
    setenv("HASSMIC_FW_KEYWORDS", kw, 1); setenv("HASSMIC_STATE", state, 1);

    /* ---- the board's manifest */
    boards();
    check(!wake_fw_split(BOARD, root, sizeof root, loc, word) && !strcmp(root, "/system/local/models/keyword") && !strcmp(loc, "en-US") && !strcmp(word, "ALEXA"),
          "the board's manifest: root, locale and word");
    static const char *const odd[] = { "", "pryon.manifest", "/pryon.manifest", "/en-US/ALEXA/pryon.manifest", "/a/en-US/ALEXA/other.manifest",
        "/a/ALEXA/en-US/pryon.manifest", "/a/en-US/alexa/pryon.manifest", "/a/world/ALEXA/pryon.manifest", "a/en-US/ALEXA/pryon.manifest",
        "/a//ALEXA/pryon.manifest", "/a/en-US//pryon.manifest", "/data/local/hassmic/models/echo-de-DE/pryon.manifest",
        "/a/en-US/ALEXA/pryon.manifest/", "/a/en-us/ALEXA/pryon.manifest", "/a/en-US/AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA/pryon.manifest" };
    int all = 1;
    for (size_t i = 0; i < sizeof odd / sizeof *odd; i++) if (!wake_fw_split(odd[i], root, sizeof root, loc, word)) { all = 0; printf("     taken: %s\n", odd[i]); }
    check(all && wake_fw_split(NULL, root, sizeof root, loc, word), "manifests of another shape: refused (nothing listed)");
    { char longm[400]; snprintf(longm, sizeof longm, "/%0210d/en-US/ALEXA/pryon.manifest", 0);
      check(wake_fw_split(longm, root, sizeof root, loc, word) != 0, "a root over 200 characters: refused"); }
    list_reset();
    check(wake_fw_scan("/a/b/pryon.manifest", listed, nlisted, 8, out) == 0, "the scan with a board manifest of another shape: nothing");

    /* ---- the locale for a language */
    { const char locs[][8] = { "de-DE", "en-AU", "en-CA", "en-GB", "en-IN", "en-US", "es-ES", "es-MX", "es-US", "fr-CA", "fr-FR", "it-IT", "ja-JP", "pt-BR", "ar-SA", "es-419" };
      int n = (int)(sizeof locs / sizeof *locs);
      static const struct { const char *lang, *cc, *want; } t[] = {
          { "de", "DE", "de-DE" }, { "de", "AT", "de-DE" }, { "de", "", "de-DE" }, { "en", "GB", "en-GB" }, { "en", "AU", "en-AU" },
          { "en", "IN", "en-IN" }, { "en", "CA", "en-CA" }, { "en", "US", "en-US" }, { "en", "IE", "en-US" }, { "en", "", "en-US" },
          { "en", "DE", "en-US" }, { "es", "MX", "es-MX" }, { "es", "AR", "es-ES" }, { "fr", "CA", "fr-CA" }, { "fr", "BE", "fr-FR" },
          { "ja", "", "ja-JP" }, { "pt", "PT", "pt-BR" }, { "ar", "", "ar-SA" }, { "nl", "NL", NULL }, { "", "DE", NULL },
          { "DE", "", NULL }, { "deu", "DE", NULL }, { "e", "", NULL }, { "en", "gb", "en-US" } };
      for (size_t i = 0; i < sizeof t / sizeof *t; i++) {
          int k = wake_fw_locale(locs, n, t[i].lang, t[i].cc, "en-US");
          snprintf(what, sizeof what, "language \"%s\", country \"%s\": %s", t[i].lang, t[i].cc, t[i].want ? t[i].want : "none");
          check(t[i].want ? k >= 0 && !strcmp(locs[k], t[i].want) : k < 0, what);
      }
      const char two[][8] = { "es-MX", "es-US" };
      check(wake_fw_locale(two, 2, "es", "", "en-US") < 0, "two of a language, neither its own country's nor the board's: none");
      check(wake_fw_locale(two, 2, "es", "US", "en-US") == 1, "... the zone's country picks one");
      check(wake_fw_locale(locs, 0, "de", "DE", "en-US") < 0, "no locales: none"); }

    /* ---- the scan: a stand-in tree */
    list_reset();
    check(!strcmp(scan(8), ""), "an empty tree: nothing");
    set("en-US/ALEXA");                                         /* a Dot's: the board's set alone */
    page_lang = "en";
    check(!strcmp(scan(8), ""), "only the board's own set (en-US/ALEXA), English spoken: nothing (listed as \"alexa\" already)");
    page_lang = "";
    for (const char *w = "ALEXA\0AMAZON\0COMPUTER\0ECHO\0"; *w; w += strlen(w) + 1) {
        snprintf(p, sizeof p, "de-DE/%s", w); set(p); snprintf(p, sizeof p, "en-US/%s", w); set(p);
    }
    set("en-GB/COMPUTER"); set("en-GB/ALEXA"); set("ja-JP/ALEXA"); set("fr-FR/ALEXA"); set("fr-FR/ECHO"); set("world/ALEXA");
    for (int i = 0; i < 20; i++) { snprintf(p, sizeof p, "nl-NL/W%02d", i); set(p); }
    link_("en-US", "en-CA");                                    /* a locale that is another's */
    link_("ALEXA", "de-DE/ALEXA2");                             /* a set that is another's */
    /* junk */
    file("es-ES"); file("de-DE/ZIGGY"); mk("de-DE/HEY"); mk("de-DE/HEY/pryon.manifest");
    mk("de-DE/FIFO"); snprintf(p, sizeof p, "%s/de-DE/FIFO/pryon.manifest", kw); mkfifo(p, 0644);
    mk("de-DE/GONE"); link_("/nonexistent/pryon.manifest", "de-DE/GONE/pryon.manifest");
    link_("LOOP", "de-DE/LOOP"); link_("en-AU", "en-AU"); link_("..", "de-DE/UP"); link_("../..", "de-DE/UPUP");
    { char a[201]; memset(a, 'A', 200); a[200] = 0; snprintf(p, sizeof p, "de-DE/%s", a); set(p); }
    { char a[120]; snprintf(a, sizeof a, "de-DE%0100d", 0); mk(a); snprintf(p, sizeof p, "%s/ALEXA", a); set(p); }
    set("de-de/COMPUTER"); set("DE-DE/COMPUTER"); set("de_DE/COMPUTER"); set("de-DE/Alexa"); set("de-DE/.HIDDEN"); set("de-DE/9LIVES");
    mk("it-IT"); set("it-IT/ALEXA"); snprintf(p, sizeof p, "%s/it-IT", kw); chmod(p, 0);        /* unreadable */
    snprintf(p, sizeof p, "%s/fr-FR/ECHO/pryon.manifest", kw); chmod(p, 0);
    int root_user = geteuid() == 0;

    page_lang = ""; zone_lang = ""; zone_cc = "";
    check(!strcmp(scan(8), ""), "no language known: nothing");
    page_lang = "de";
    s = scan(8);
    snprintf(what, sizeof what, "German: the four de-DE sets, sorted, the link to one of them and every piece of junk passed over: %s", s);
    check(!strcmp(s, "alexa-de-DE amazon-de-DE computer-de-DE echo-de-DE"), what);
    snprintf(p, sizeof p, "%s/de-DE/COMPUTER/pryon.manifest", kw);
    check(!strcmp(out[2].manifest, p) && !out[2].name[0], "... each with its manifest's path, the name left to main.c");
    page_lang = "auto"; zone_lang = "de";
    check(!strcmp(scan(8), "alexa-de-DE amazon-de-DE computer-de-DE echo-de-DE"), "Automatic, the zone's German: the same");
    zone_lang = "";
    page_lang = "de"; list_add("computer-de-DE", "/data/local/hassmic/models/computer-de-DE/pryon.manifest");
    s = scan(8);
    snprintf(what, sizeof what, "a downloaded computer-de-DE: the firmware's left out, the downloaded one stays the id's: %s", s);
    check(!strcmp(s, "alexa-de-DE amazon-de-DE echo-de-DE"), what);
    list_reset();
    snprintf(p, sizeof p, "%s/de-DE/ECHO/pryon.manifest", kw); list_add("echo-de", p);   /* -m's path, under another id */
    s = scan(8);
    snprintf(what, sizeof what, "a set listed already under another id (its file): not again: %s", s);
    check(!strcmp(s, "alexa-de-DE amazon-de-DE computer-de-DE"), what);
    list_reset();
    page_lang = "en"; zone_cc = "GB";
    s = scan(8); snprintf(what, sizeof what, "English in Britain: en-GB's: %s", s);
    check(!strcmp(s, "alexa-en-GB computer-en-GB"), what);
    zone_how = "guess"; s = scan(8); snprintf(what, sizeof what, "... a zone only guessed: its country not taken, en-US's but the board's: %s", s);
    check(!strcmp(s, "amazon-en-US computer-en-US echo-en-US"), what);
    zone_how = "home"; zone_cc = "";
    s = scan(8); snprintf(what, sizeof what, "English, no country: en-US's but the board's own set: %s", s);
    check(!strcmp(s, "amazon-en-US computer-en-US echo-en-US"), what);
    zone_cc = "CA";
    s = scan(8); snprintf(what, sizeof what, "English in Canada (en-CA a link to en-US): its sets, the board's file not again: %s", s);
    check(!strcmp(s, "amazon-en-CA computer-en-CA echo-en-CA"), what);
    zone_cc = "AU";
    check(!strcmp(scan(8), "amazon-en-US computer-en-US echo-en-US"), "English in Australia (en-AU a link to itself): en-US's");
    zone_cc = "";
    page_lang = "ja"; check(!strcmp(scan(8), "alexa-ja-JP"), "Japanese: the language's one locale");
    page_lang = "fr"; s = scan(8);
    snprintf(what, sizeof what, "French: an unreadable manifest passed over (%s): %s", root_user ? "root reads it" : "not root", s);
    check(!strcmp(s, root_user ? "alexa-fr-FR echo-fr-FR" : "alexa-fr-FR"), what);
    page_lang = "it"; s = scan(8);
    snprintf(what, sizeof what, "Italian: an unreadable locale (%s): %s", root_user ? "root reads it" : "not root", s);
    check(!strcmp(s, root_user ? "alexa-it-IT" : ""), what);
    page_lang = "pl"; check(!strcmp(scan(8), ""), "Polish: none of its locales: nothing");
    page_lang = "nl"; s = scan(8);
    snprintf(what, sizeof what, "Dutch, 20 word folders: WAKE_FW_MAX (%d) of them: %s", WAKE_FW_MAX, s);
    check(!strcmp(s, "w00-nl-NL w01-nl-NL w02-nl-NL w03-nl-NL w04-nl-NL w05-nl-NL w06-nl-NL w07-nl-NL"), what);
    page_lang = "de";
    check(!strcmp(scan(2), "alexa-de-DE amazon-de-DE"), "room for 2: the first 2");
    check(!strcmp(scan(0), "") && !strcmp(scan(-5), ""), "no room (0, or less): nothing, nothing written");

    /* the picks: listed whatever the language */
    picks("alexa\ncomputer-de-DE\n");
    page_lang = "en";
    s = scan(8); snprintf(what, sizeof what, "the pick computer-de-DE (state/wake_word) with English spoken: listed first, then en-US's: %s", s);
    check(!strcmp(s, "computer-de-DE amazon-en-US computer-en-US echo-en-US"), what);
    page_lang = ""; s = scan(8); snprintf(what, sizeof what, "... with no language known: the pick alone: %s", s);
    check(!strcmp(s, "computer-de-DE"), what);
    check(!strcmp(scan(1), "computer-de-DE"), "... the pick first to have a place");
    page_lang = "de"; s = scan(8); snprintf(what, sizeof what, "... German: once, the pick first: %s", s);
    check(!strcmp(s, "computer-de-DE alexa-de-DE amazon-de-DE echo-de-DE"), what);
    picks("COMPUTER-de-DE\nzzz-xx-YY\n../../etc-de-DE\nalexa-en-US\nfoo\n");
    page_lang = ""; check(!strcmp(scan(8), ""), "picks that are no firmware set (capitals, not there, a path, the board's, no locale): nothing");
    picks("echo-fr-FR\nalexa-ja-JP\n");
    s = scan(8); snprintf(what, sizeof what, "two picks of other locales: both (the unreadable one only where it can be read): %s", s);
    check(!strcmp(s, root_user ? "echo-fr-FR alexa-ja-JP" : "alexa-ja-JP"), what);
    /* a locale of seven characters (three letters and a region of three digits, as locale_ok takes and the scan
     * lists): its pick is kept too */
    set("abc-419/W9"); picks("");
    page_lang = "abc"; s = scan(8); snprintf(what, sizeof what, "the language abc: its one locale, abc-419: %s", s);
    check(!strcmp(s, "w9-abc-419"), what);
    picks("w9-abc-419\n"); page_lang = "";
    s = scan(8); snprintf(what, sizeof what, "... picked, with no language known: listed (a pick of a locale of 7): %s", s);
    check(!strcmp(s, "w9-abc-419"), what);
    picks("");

    /* a tree whose root holds 600 entries before anything else: looked at 256 at most, quickly */
    { char big[160]; snprintf(big, sizeof big, "%s/big", tmp); mkdir(big, 0755);
      for (int i = 0; i < 600; i++) { snprintf(p, sizeof p, "%s/junk%03d", big, i); mkdir(p, 0755); }
      snprintf(p, sizeof p, "%s/de-DE", big); mkdir(p, 0755); snprintf(p, sizeof p, "%s/de-DE/ECHO", big); mkdir(p, 0755);
      snprintf(p, sizeof p, "%s/de-DE/ECHO/pryon.manifest", big); FILE *f = fopen(p, "w"); if (f) fclose(f);
      setenv("HASSMIC_FW_KEYWORDS", big, 1);
      struct timespec a, b; clock_gettime(CLOCK_MONOTONIC, &a); s = scan(8); clock_gettime(CLOCK_MONOTONIC, &b);
      double ms = (double)(b.tv_sec - a.tv_sec) * 1e3 + (double)(b.tv_nsec - a.tv_nsec) / 1e6;
      snprintf(what, sizeof what, "600 junk folders in the root: at most one set, in %.1f ms: \"%s\"", ms, s);
      check(ms < 500 && (!strcmp(s, "") || !strcmp(s, "echo-de-DE")), what);
      setenv("HASSMIC_FW_KEYWORDS", "", 1); check(!strcmp(scan(8), ""), "HASSMIC_FW_KEYWORDS set and empty: nothing");
      setenv("HASSMIC_FW_KEYWORDS", "/nonexistent/keyword", 1); check(!strcmp(scan(8), ""), "a root that is not there: nothing"); }

    snprintf(p, sizeof p, "%s/it-IT", kw); chmod(p, 0755);
    { char cmd[200]; snprintf(cmd, sizeof cmd, "rm -rf -- '%s'", tmp); if (system(cmd)) fprintf(stderr, "could not remove %s\n", tmp); }
    printf("%s\n", fails ? "wake_fw: FAILED" : "wake_fw: all ok");
    return fails != 0;
}
