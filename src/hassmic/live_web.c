/* hassmic Live on the settings page: its API (live_web.h; docs/live.md "The settings page's API").  Every route takes a signed
 * request of an approved browser (web.c signed_ok, which web.c ran before it handed the request here); anything else
 * is told 401 and nothing about Live.
 *
 *   GET  /api/live         where Live stands: live.c's status (live_status_json), the slot its wake word listens in
 *                          (live_word_slot), the last session's length, whether this Echo has a call microphone, the
 *                          assistant's volume (the audio test plays at it), the audio test (live_diag_json)
 *   POST /api/live/key     "show": the key, sealed for this browser; "new": a new key (the bridge linked now is let go
 *                          and refused from then on), sealed as well.  The page is plain HTTP: the key travels as an
 *                          approved browser's sealed answers do (web.c seal2, "hassmic seal back 3", under the counter of
 *                          the request and a nonce of the Echo's own, new with every answer and sent in clear beside
 *                          it), and the answer is signed (web.c respond_s) so that nobody between swaps it
 *   POST /api/live/test    "start" | "stop": the audio test (live_diag.c)
 *
 * The key is never logged, exported or sent to Home Assistant; this file holds it on its stack for the moment it takes
 * to seal it, and wipes it. */
#include "live_web.h"
#include "live.h"
#include "live_diag.h"
#include "audio.h"
#include "core.h"
#include "ws.h"
#include "../third_party/monocypher.h"
#include <pthread.h>
#include <stdio.h>
#include <string.h>

static void say(struct live_web_ans *a, int code, const char *json)
{
    a->code = code; a->type = "application/json";
    a->len = (size_t)snprintf(a->body, sizeof a->body, "%s", json);
}

static void error(struct live_web_ans *a, int code, const char *why)
{
    char t[300]; size_t k = 0;
    for (const char *c = why; *c && k + 3 < sizeof t; c++) if (*c != '"' && *c != '\\' && (unsigned char)*c >= 0x20) t[k++] = *c;
    t[k] = 0;
    a->code = code; a->type = "application/json";
    a->len = (size_t)snprintf(a->body, sizeof a->body, "{\"error\":\"%s\"}", t);
}

static int unhex32(uint8_t out[32], const char *h)
{
    if (strlen(h) != 64) return -1;
    for (int i = 0; i < 32; i++) {
        unsigned v = 0;
        for (int j = 0; j < 2; j++) {
            char c = h[2 * i + j];
            int x = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
            if (x < 0) return -1;
            v = v * 16 + (unsigned)x;
        }
        out[i] = (uint8_t)v;
    }
    return 0;
}

static void hex(char *o, const uint8_t *b, size_t n) { static const char d[] = "0123456789abcdef"; for (size_t i = 0; i < n; i++) { o[2 * i] = d[b[i] >> 4]; o[2 * i + 1] = d[b[i] & 15]; } o[2 * n] = 0; }

static int is(const struct live_web_req *q, const char *word) { size_t k = strlen(word); return q->blen == k && !memcmp(q->body, word, k); }

/* the key, sealed for the browser that asked (made is said beside it) */
static void key_answer(const struct live_web_req *q, struct live_web_ans *a, live_web_seal seal, int made)
{
    uint8_t pub[32], nonce[16], d[48]; char k[48], kh[2 * 44 + 1], nh[33];
    if (unhex32(pub, q->pub)) { error(a, 401, "not logged in"); return; }
    if (live_key_text(k, sizeof k)) { error(a, 404, "no key yet: switch Live on and the Echo makes one"); return; }
    size_t n = strlen(k);                       /* 44: standard base64 of 32 bytes */
    memcpy(d, k, n); crypto_wipe(k, sizeof k);
    ws_random(nonce, sizeof nonce);
    if (n != 44 || seal(pub, q->ctr, nonce, "hassmic seal back 3", d, n)) { crypto_wipe(d, sizeof d); error(a, 401, "not logged in"); return; }
    hex(kh, d, n); hex(nh, nonce, sizeof nonce); crypto_wipe(d, sizeof d);
    a->code = 200; a->type = "application/json";
    a->len = (size_t)snprintf(a->body, sizeof a->body, "{\"key\":\"%s\",\"nonce\":\"%s\",\"new\":%s}", kh, nh, made ? "true" : "false");
    fprintf(stderr, "live: the key %s on the settings page (sealed for the browser)\n", made ? "renewed and shown" : "shown");
}

static void status(struct live_web_ans *a)
{
    size_t cap = sizeof a->body, n = 0;
    pthread_mutex_lock(&core_lock);
    int slot = live_word_slot(), vol = live_diag_volume();
    pthread_mutex_unlock(&core_lock);
    n += (size_t)snprintf(a->body + n, cap - n, "{\"status\":");
    if (n < cap) n += live_status_json(a->body + n, cap - n);
    if (n < cap) n += (size_t)snprintf(a->body + n, cap - n, ",\"slot\":%d,\"last_ms\":%lld,\"callmic\":%s,\"volume\":%d,\"test\":",
                                       slot, live_last_ms(), callmic_present() ? "true" : "false", vol);
    if (n < cap) n += live_diag_json(a->body + n, cap - n);
    if (n < cap) n += (size_t)snprintf(a->body + n, cap - n, "}");
    if (n >= cap - 1) { error(a, 500, "the answer did not fit"); return; }     /* (never cut: the page would take half of it) */
    a->code = 200; a->type = "application/json"; a->len = n;
}

void live_web(const struct live_web_req *q, struct live_web_ans *a, live_web_seal seal)
{
    a->code = 404; a->type = "application/json"; a->len = 0; a->body[0] = 0;
    if (!q->sig) { say(a, 401, "{\"error\":\"not logged in\"}"); return; }
    int get = !strcmp(q->method, "GET"), post = !strcmp(q->method, "POST");
    if (get && !strcmp(q->path, "/api/live")) { status(a); return; }
    if (post && !strcmp(q->path, "/api/live/key")) {
        if (is(q, "show")) { key_answer(q, a, seal, 0); return; }
        if (is(q, "new")) {
            char err[120] = "";
            if (live_key_new(err, sizeof err)) { error(a, 500, err[0] ? err : "no new key"); return; }
            key_answer(q, a, seal, 1);
            return;
        }
        error(a, 400, "say show or new");
        return;
    }
    if (post && !strcmp(q->path, "/api/live/test")) {
        char why[200];
        if (is(q, "start")) {
            if (live_diag_begin(why, sizeof why)) { error(a, 409, why); return; }
            say(a, 200, "{\"test\":\"started\"}");
            return;
        }
        if (is(q, "stop")) { say(a, 200, live_diag_cancel() ? "{\"test\":\"stopped\"}" : "{\"test\":\"none\"}"); return; }
        error(a, 400, "say start or stop");
        return;
    }
    say(a, 404, "{\"error\":\"not found\"}");
}
