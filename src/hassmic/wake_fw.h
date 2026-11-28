/* The firmware's own wake word model sets beside its default one (wake_fw.c).
 *
 * The board names one set, board.wake_manifest: <root>/<locale>/<WORD>/pryon.manifest ("Alexa", en-US, on every model
 * so far).  Some firmwares carry more in the same tree: the Echo Show 5's (checkers) {ALEXA,AMAZON,COMPUTER,ECHO} in 20
 * locales (docs/re-checkers.md "Pryon and models"), the Echo Show 8 2nd gen's (athena) 21 locales (docs/re-athena.md).
 * They are Amazon's, shipped with the libpryon that loads them, and need no download.  Amazon's engine lists them next
 * to the board's and the downloaded ones (main.c wake_words_scan); a firmware with only the board's set lists nothing
 * more.  The rule (docs/live.md "Firmware wake word models"):
 *
 *  - only the sets of ONE locale, the one of the language spoken here: the page's "Language you speak", else the time
 *    zone's (core_speech_language); among the firmware's locales of that language the one of the zone's country (en in
 *    Britain: en-GB), else <lang>-<LANG> (de-DE, fr-FR), else the board's own locale (en-US for English), else the
 *    language's only one (ja-JP, pt-BR).  No language known: none.  Read when the list is made (each start), so a
 *    language picked later on the page, or a time zone Home Assistant gave after the start, lists anew at the next start;
 *  - and the firmware's sets that state/wake_word names (a pick stays listed whatever the language says later);
 *  - each as "<word>-<locale>" ("computer-de-DE"), the id a set downloaded from Amazon has: the keyword filter
 *    (main.c wake_open_word), the aligner's file (align_resolve: wakealign/computer-de-DE.wa), the language Home
 *    Assistant is told and the name ("Computer", "Alexa (de-DE)" beside the board's "Alexa") are those of the
 *    downloaded set.  A downloaded set of that id is listed instead (it may be newer; the owner fetched it), and a
 *    pick of the id means the word in that locale wherever its files come from;
 *  - never the board's own set again (by locale and word, and by the manifest's file: a locale that is a link to
 *    another), never one file twice, never one already listed, never more than WAKE_FW_MAX nor more than room.
 */
#ifndef WAKE_FW_H
#define WAKE_FW_H
#include "core.h"

#define WAKE_FW_MAX 8                   /* the firmware's sets in the list at most (one locale has 4 on checkers) */

/* Into out[]: the firmware's sets to list (id and manifest; name and lang are main.c wake_word_add's), at most room and
 * WAKE_FW_MAX; the count.  board_manifest: the board's set, which also says where the tree is; listed[0..n): what the
 * list holds already (the board's, the downloaded ones).  $HASSMIC_FW_KEYWORDS: the tree's root instead (tests; set
 * and empty: none).  Takes no lock: reads the firmware's folders, state/config, state/zone and state/wake_word (main.c
 * calls it with core_lock held once running) */
int wake_fw_scan(const char *board_manifest, const struct core_wake_word *listed, int n, int room,
                 struct core_wake_word out[WAKE_FW_MAX]);

/* for tests/unit/wake_fw_test.c: board_manifest's parts, 0 if it has that shape */
int wake_fw_split(const char *board_manifest, char *root, size_t cap, char loc[8], char word[32]);
/* the locale of lang ("en") among locs[0..n) for country cc ("GB", "" none) and the board's locale: its index, -1 none */
int wake_fw_locale(const char (*locs)[8], int n, const char *lang, const char *cc, const char *board_loc);
#endif
