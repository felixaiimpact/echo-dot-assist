/* hassmic Live's audio on the Echo: live_audio.h says what each part is for, docs/live.md "Design" why.
 *
 * The echo suppressor and the double-talk estimate are call.c's (send_frame_locked), tuned there for Drop In from
 * 2026-10-08 on, with Live's profile:
 *  - no gate for the room: a Drop In's gate ducks this side whenever it does not talk (a person on the other end would
 *    hear the room's noise lifted by the gain); the model's voice activity detector wants the stream as it is, and
 *    before ACCEPT (the backlog, the first live frames) nothing gates either, so the session's audio is one signal from
 *    its first sample to its last;
 *  - the echo estimate learns only from frames under the double-talk margin: call.c learns from every frame until
 *    double talk is confirmed, which lifts the estimate to the talker's own level at its first frames, so that steady
 *    talking over the far end seldom passes (call.c's own comment on micHfp says so); here the person talking over the
 *    model is what the local ducking and the model's barge-in need to hear at once;
 *  - double talk after LA_DT_N frames (40 ms) rather than three;
 *  - the gain (micgain, micAsr only) starts where the pipeline's does, at the wake word's level, not at its default:
 *    the first frames of a session are the request, and the pipeline gives them that level too.
 * What stays call.c's: the far end's level by when it plays (call_far_level, the playout's own reference), the ducks
 * (-25 dB under the model's voice, -40 dB under the Echo's own sounds), the hold of the gain while the far end plays,
 * this side's talking for listening mode (9 dB over the room and over -58 dBFS, 1.5 s hang). */
#include "live_audio.h"
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define FAR_DB          -55.0f          /* the model talks: what plays is this loud ... */
#define FAR_OVER_DB     25.0f           /* ... and this far over what it plays in its pauses */
#define FAR_FALL        0.4f            /* dB a frame the held level falls: the echo's tail outlasts what plays */
#define FAR_FALL_HFP    1.0f            /* micHfp with a measured cap (call.c FAR_FALL_HFP) */
#define SUPPRESS_DB     -25.0f
#define SUPPRESS_OWN_DB -40.0f
#define DOUBLE_TALK_DB  6.0f
#define LA_DT_N         2
#define NEAR_DB         9.0f
#define NEAR_MIN_DB     -58.0f
#define NEAR_MIN_HFP_DB -45.0f
#define HANG_MS         1500

/* ---------------------------------------------------------------- the ring */

void la_ring_at(struct la_ring *r, uint64_t at) { r->n = r->first = at; }

void la_ring_put(struct la_ring *r, const int16_t *s, size_t n)
{
    while (n) {
        size_t o = (size_t)(r->n % LA_RING), k = LA_RING - o < n ? LA_RING - o : n;
        memcpy(r->s + o, s, k * sizeof *s);
        r->n += k; s += k; n -= k;
    }
}

uint64_t la_ring_oldest(const struct la_ring *r) { return r->n - r->first > LA_RING ? r->n - LA_RING : r->first; }

int la_ring_get(const struct la_ring *r, uint64_t at, int16_t *out, size_t n)
{
    if (at < la_ring_oldest(r) || at + n > r->n) return 0;
    while (n) {
        size_t o = (size_t)(at % LA_RING), k = LA_RING - o < n ? LA_RING - o : n;
        memcpy(out, r->s + o, k * sizeof *out);
        at += k; out += k; n -= k;
    }
    return 1;
}

double la_ring_power(const struct la_ring *r, uint64_t a, uint64_t b)
{
    double sum = 0; uint64_t n = 0;
    if (a < la_ring_oldest(r)) a = la_ring_oldest(r);
    if (b > r->n) b = r->n;
    for (uint64_t i = a; i < b; i++, n++) { double v = r->s[i % LA_RING]; sum += v * v; }
    return n ? sum / n : 0;
}

int la_ring_snr(const struct la_ring *r, uint64_t begin, uint64_t end, int *level_db100)
{
    uint64_t gap = LA_RATE / 10, len = LA_RATE / 2;
    uint64_t ne = begin > gap ? begin - gap : 0, nb = ne > len ? ne - len : 0;
    double w = la_ring_power(r, begin, end), n = la_ring_power(r, nb, ne), fs = 32768.0 * 32768.0;
    if (level_db100) *level_db100 = (int)lround(1000 * log10((w + 1) / fs));
    return (int)lround(1000 * log10((w + 1) / (n + 1)));
}

/* ---------------------------------------------------------------- the chain */

static float level_db(const int16_t *s, size_t n)
{
    double sum = 0;
    for (size_t i = 0; i < n; i++) sum += (double)s[i] * s[i];
    return (float)(10 * log10(sum / (n ? n : 1) / (32768.0 * 32768.0) + 1e-10));
}

void la_up_start(struct la_up *u, int level, float keyword_db, int hfp, float echo_cap)
{
    memset(u, 0, sizeof *u);
    u->hfp = hfp; u->echo_cap = hfp ? echo_cap : 0;
    micgain_init(&u->g, level);
    micgain_start(&u->g, keyword_db);
    u->g.limit_stays = 1;                       /* people speak on over the wake sound (main.c send_mic) */
    u->es_c = -30; u->es_g = 1; u->far_hold = -100; u->far_floor = -90; u->floor_db = hfp ? -40 : -70;
}

float la_up_echo_db(const struct la_up *u) { return u->es_c; }

unsigned la_up_frame(struct la_up *u, int16_t f[LA_FRAME], float far, int own, int gate, long long now, float *lvp)
{
    float lv = level_db(f, LA_FRAME);
    int tuned = u->hfp && u->echo_cap < 0;
    float fall = tuned ? FAR_FALL_HFP : FAR_FALL, es_max = tuned ? u->echo_cap : 0;
    if (far < -100) far = -100;
    u->far_hold = far > u->far_hold - fall ? far : u->far_hold - fall;
    if (u->far_hold < -100) u->far_hold = -100;
    u->far_floor = far < u->far_floor ? (far > -90 ? far : -90) : u->far_floor + 0.03f;
    int farend = u->far_hold > FAR_DB && u->far_hold > u->far_floor + FAR_OVER_DB;
    if (u->es_c > es_max) u->es_c = es_max;
    int over = farend && lv >= u->far_hold + u->es_c + DOUBLE_TALK_DB;
    u->dt_n = over ? u->dt_n + 1 : 0;
    u->dt = u->dt_n >= LA_DT_N;
    if (farend && !own && !over) {              /* echo, as far as we can tell: its peak against what plays */
        float x = lv - u->far_hold;
        u->es_c = x > u->es_c ? x : u->es_c - 0.04f;
        if (u->es_c < -60) u->es_c = -60;
        if (u->es_c > es_max) u->es_c = es_max;
    }
    u->floor_db = lv < u->floor_db ? (lv > -90 ? lv : -90) : u->floor_db + 0.03f;
    int near = !own && lv > u->floor_db + NEAR_DB && lv > (u->hfp ? NEAR_MIN_HFP_DB : NEAR_MIN_DB) && (!farend || u->dt);
    if (near) u->near_until = now + HANG_MS;
    /* the gain first (after the duck it would give the 25 dB back), and learnt only while the model is quiet */
    if (!u->hfp) { u->g.hold = own || farend; micgain_run(&u->g, f, f, LA_FRAME); }
    float target = 1;
    if (!own) u->own_pass = 0; else if (u->own_pass) u->own_pass--;     /* (LA_OWN_PASS frames of it at most) */
    if (gate && !u->hfp) {                      /* (micHfp: call.c's gate for it ducked it already) */
        if (own && !u->own_pass) target = powf(10, SUPPRESS_OWN_DB / 20);
        else if (farend && !u->dt) target = powf(10, SUPPRESS_DB / 20);
    }
    if (u->es_g != target || target != 1) {     /* within the frame from where the last left off: no step, no onset cut */
        float from = u->es_g, d = (target - from) / LA_FRAME;
        for (int i = 0; i < LA_FRAME; i++) {
            float v = f[i] * (from + d * (i + 1));
            f[i] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : lrintf(v));
        }
        u->es_g = target;
    }
    if (lvp) *lvp = lv;
    return (farend ? LA_F_FAR : 0) | (u->dt ? LA_F_DT : 0) | (near ? LA_F_NEAR : 0) | (over ? LA_F_OVER : 0);
}

/* ---------------------------------------------------------------- the session's run */

uint64_t la_mic_start(struct la_mic *m, const struct la_ring *r, uint64_t from, unsigned max_frames,
                      int level, float keyword_db, float echo_cap)
{
    uint64_t end = r->n, old = la_ring_oldest(r);
    if (from > end) from = end;
    if (from < old) from = old;
    if (max_frames && end - from > (uint64_t)max_frames * LA_FRAME) from = end - (uint64_t)max_frames * LA_FRAME;
    memset(m, 0, sizeof *m);
    m->next = from; m->on = 1; m->echo_cap = echo_cap;
    la_up_start(&m->up, level, keyword_db, 0, 0);
    la_up_start(&m->other, level, 1, 1, echo_cap);
    return from;
}

static void hist_add(struct la_mic *m, uint64_t at, unsigned flags)
{
    m->hist[m->nhist % LA_HIST].at = at; m->hist[m->nhist % LA_HIST].flags = flags;
    m->nhist++;
}

int la_mic_run(struct la_mic *m, const struct la_ring *r, float far, int own, int gate, long long now,
               void (*emit)(void *, uint32_t, unsigned, const int16_t *, float), void *arg)
{
    int16_t f[LA_FRAME]; int k = 0; float lv;
    if (!m->on) return 0;
    while (m->next + LA_FRAME <= r->n) {
        if (!la_ring_get(r, m->next, f, LA_FRAME)) {        /* gone already: its numbers stay missing */
            uint64_t old = la_ring_oldest(r), lost = (old - m->next + LA_FRAME - 1) / LA_FRAME;
            m->next += lost * LA_FRAME; m->seq += (uint32_t)lost;
            continue;
        }
        unsigned fl = la_up_frame(&m->up, f, far, own, gate, now, &lv);
        hist_add(m, m->next, fl);
        emit(arg, m->seq, fl, f, lv);
        m->next += LA_FRAME; m->seq++; k++;
    }
    return k;
}

void la_mic_other(struct la_mic *m, uint64_t at, int16_t f[LA_FRAME], float far, int own, long long now,
                  void (*emit)(void *, uint32_t, unsigned, const int16_t *, float), void *arg)
{
    float lv;
    if (!m->on) return;
    unsigned fl = la_up_frame(&m->other, f, far, own, 1, now, &lv);
    hist_add(m, at, fl);
    emit(arg, m->seq, fl, f, lv);
    m->seq++;
}

void la_mic_skip(struct la_mic *m, const struct la_ring *r) { if (m->next < r->n) m->next = r->n; }

int la_mic_heard(const struct la_mic *m, uint64_t begin, uint64_t end, int *far, int *over)
{
    int n = 0; *far = *over = 0;
    for (unsigned i = 0; i < LA_HIST && i < m->nhist; i++) {
        const unsigned j = (m->nhist - 1 - i) % LA_HIST;
        if (m->hist[j].at < begin || m->hist[j].at >= end) continue;
        n++;
        if (m->hist[j].flags & LA_F_FAR) (*far)++;
        if (m->hist[j].flags & LA_F_OVER) (*over)++;
    }
    return n ? n : -1;
}

/* ---------------------------------------------------------------- the bridge's audio */

float la_down_gain(struct la_down *d, int dt, int audible, int own, long long now)
{
    if (audible) d->loud_at = now;
    if (dt && audible) { if (!d->ducking) d->dt_at = now; d->ducking = 1; d->dt_at = now; }
    if (d->ducking && (now - d->loud_at >= LA_QUIET_MS || now - d->dt_at >= LA_DUCK_HOLD)) d->ducking = 0;
    d->own = own;
    return d->ducking || own ? powf(10, LA_DUCK_DB / 20) : 1;
}

/* ---------------------------------------------------------------- the two clocks */

int la_slip(struct la_slip *s, uint32_t seq, int fill, int newest, int waiting, uint32_t *out)
{
    if (!s->any) { s->any = 1; s->since = -LA_SLIP_SETTLE; s->avg = (float)waiting; s->adj = s->adj_old = 0; s->from = seq; }
    s->avg += ((float)waiting - s->avg) * LA_SLIP_ALPHA;
    if (newest && ++s->since == 0) {            /* settled: the depth to hold */
        s->lo = s->avg - LA_SLIP_UNDER < LA_SLIP_LO ? LA_SLIP_LO : s->avg - LA_SLIP_UNDER;
        s->hi = s->avg + LA_SLIP_OVER > LA_SLIP_HI ? LA_SLIP_HI : s->avg + LA_SLIP_OVER;
        if (s->hi < s->lo + LA_SLIP_OVER) s->hi = s->lo + LA_SLIP_OVER;
    }
    *out = seq + (uint32_t)((int32_t)(seq - s->from) >= 0 ? s->adj : s->adj_old);
    if (!fill || !newest) return 1;
    /* far too many waiting right now (a burst after a stall: the playout waited meanwhile, and what came late came at
     * once): this FILL frame would only keep everything after it that much later.  Whatever the average says */
    if (waiting >= (int)LA_SLIP_HI) { s->adj_old = s->adj; s->adj--; s->from = seq + 1; s->avg -= 1; if (s->since > 0) s->since = 0; return 0; }
    if (s->since < LA_SLIP_GAP) return 1;
    if (s->avg > s->hi) {                       /* left out: the frames after it take its number */
        s->adj_old = s->adj; s->adj--; s->from = seq + 1; s->since = 0; s->avg -= 1;
        return 0;
    }
    if (s->avg < s->lo) {                       /* twice: the frames after it one number on */
        s->adj_old = s->adj; s->adj++; s->from = seq + 1; s->since = 0; s->avg += 1;
        return 2;
    }
    return 1;
}

void la_slip_shift(struct la_slip *s, uint32_t seq, int32_t delta)
{
    s->adj_old = s->adj; s->adj += delta; s->from = seq;
}

/* ---------------------------------------------------------------- the playout's guard */

/* the frame numbered *AT is the next to go, and the playout has played all it was given and waits: numbers missing
 * before it were concealed already while it waited, so it goes LA_GAP_KEEP after where the playout is (the depth a
 * fresh start has: what comes on time after it plays without a wait).  The shift (0: none) */
static int32_t gap_close(struct la_guard *g, uint32_t at, unsigned played)
{
    uint32_t next = g->first + played;
    if (next != g->hi + 1 || (int32_t)(at - next) <= LA_GAP_KEEP) return 0;
    int32_t shift = (int32_t)(next + LA_GAP_KEEP - at);
    g->closed += (uint32_t)-shift;
    return shift;
}

/* number AT goes to call_rx: noted.  0: it went before (a duplicate: not again) */
static int handed(struct la_guard *g, uint32_t at)
{
    int32_t d = (int32_t)(at - g->hi);
    if (d > 0) { g->seen = d < 64 ? g->seen << d | 1 : 1; g->hi = at; return 1; }
    if (d > -64) {
        if (g->seen >> -d & 1) { g->twice++; return 0; }
        g->seen |= (uint64_t)1 << -d;
    }
    return 1;                                   /* (further back than 64: call.c drops it as too late itself) */
}

int la_guard_put(struct la_guard *g, uint32_t *at, int newest, int fill, unsigned played, const int16_t *pcm, int32_t *shift)
{
    *shift = 0;
    if (!g->any) { g->any = 1; g->first = *at; g->hi = *at - 1; }
    if (newest && !g->n && (*shift = gap_close(g, *at, played))) *at += (uint32_t)*shift;
    if (!g->n && (int32_t)(*at - (g->first + played)) <= LA_SPAN) return handed(g, *at) ? 1 : -1;
    /* a FILL frame is never held: it would only put what comes after it later.  Left out, its number the next one's */
    if (fill && newest) { *shift = -1; g->left++; return 2; }
    if (g->n == LA_HOLD) { g->dropped++; return -1; }
    unsigned k = (g->head + g->n) % LA_HOLD;
    g->h[k].at = *at; memcpy(g->h[k].pcm, pcm, sizeof g->h[k].pcm); g->n++;
    return 0;
}

int la_guard_pop(struct la_guard *g, unsigned played, uint32_t *at, int16_t pcm[LA_FRAME], int32_t *shift)
{
    *shift = 0;
    if (!g->n) return 0;
    /* (a gap behind frames that were held: closed as they come to it, every frame held moved with it) */
    if ((*shift = gap_close(g, g->h[g->head].at, played)))
        for (unsigned i = 0; i < g->n; i++) g->h[(g->head + i) % LA_HOLD].at += (uint32_t)*shift;
    if ((int32_t)(g->h[g->head].at - (g->first + played)) > LA_SPAN) return 0;
    *at = g->h[g->head].at; memcpy(pcm, g->h[g->head].pcm, sizeof g->h[g->head].pcm);
    g->head = (g->head + 1) % LA_HOLD; g->n--;
    handed(g, *at);
    return 1;
}

/* ---------------------------------------------------------------- the PC's stand-in for athena's call microphone */

static atomic_llong still_until;                /* ms (monotonic): the assistant's capture delivers nothing until then */
static long long now_ms_(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000; }

void live_callmic_start(void)
{
    const char *e = getenv("HASSMIC_CALL_CAP_START"); int ms = e ? atoi(e) : 0, one = e && strstr(e, ":one");
    if (ms <= 0) return;
    if (one) atomic_store(&still_until, now_ms_() + ms);
    fprintf(stderr, "audio: the call microphone opens in %d ms%s\n", ms, one ? ", the assistant's capture standing still meanwhile" : "");
    usleep((useconds_t)ms * 1000);
}

void live_cap_still(void) { while (now_ms_() < atomic_load(&still_until)) usleep(10000); }
