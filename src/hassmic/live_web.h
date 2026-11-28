/* hassmic Live on the settings page (docs/live.md "The settings page's API"): web.c hands every /api/live request here at one
 * line (live-hook), with what it found (signed_ok) and its own sealing for answers (seal2), and sends what this
 * answers through its own respond (signed by the browser's K).  Plain HTTP: the key only ever goes out sealed. */
#ifndef LIVE_WEB_H
#define LIVE_WEB_H
#include <stddef.h>
#include <stdint.h>

#define LIVE_WEB_MAX 8192

/* the request as web.c read it: method, path (no query), body, the browser's key (hex) and counter as sent; sig: it
 * passed signed_ok (an approved browser's, its counter fresh) */
struct live_web_req { const char *method, *path, *body, *pub, *ctr; size_t blen; int sig; };
/* the answer: its status and type, BODY of LEN bytes; 401 goes out unsigned (web.c's way: there is no K to sign with) */
struct live_web_ans { int code; const char *type; size_t len; char body[LIVE_WEB_MAX]; };
/* web.c seal2: D (N bytes) XORed in place with the key stream of the browser PUB's K over PURPOSE, the request's
 * counter CTR and NONCE; -1 when PUB is not approved */
typedef int (*live_web_seal)(const uint8_t pub[32], const char *ctr, const uint8_t *nonce, const char *purpose, uint8_t *d, size_t n);

/* Any connection thread, no lock held */
void live_web(const struct live_web_req *q, struct live_web_ans *a, live_web_seal seal);
#endif
