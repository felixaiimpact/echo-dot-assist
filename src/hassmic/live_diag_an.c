/* hassmic Live's audio test: the sound and the measurement (live_diag.h; docs/live-page.md "The audio test").
 *
 * The echo is measured on the path's own frames, without a model of the room: the sound handed to the playout is
 * known sample for sample and by when (frame i of a part at 20 i ms after its T0), each block of the microphone by when
 * it came.  Both become envelopes of 10 ms bins on that one clock, the delay is where they correlate best, and the
 * echo's level is the microphone's over the bins where the sound was fully on, shifted by that delay.  A noise burst
 * pattern rather than speech: an echo canceller converges on noise at least as fast as on a voice (so what is left
 * here is if anything less than a model's voice leaves), and its envelope has one sharp peak to time by. */
#include "live_diag.h"
#include "live_audio.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define FULL (32768.0 * 32768.0)
#define PI_F 3.14159265f

static double db_of(double p) { return 10 * log10(p / FULL + 1e-12); }

/* ---------------------------------------------------------------- the sound */

void ld_sound(int16_t *out)
{
    const unsigned slots = LD_SOUND_MS / LD_SLOT_MS, per = LD_RATE * LD_SLOT_MS / 1000, ramp = LD_BIN;
    const unsigned first = LD_QUIET_MS * LD_RATE / 1000, len = LD_SOUND_MS * LD_RATE / 1000;
    int on[64];
    /* x^7 + x^6 + 1: a period of 127, 64 ones; started where the first slot is on (the echo's onset to time by) */
    unsigned lfsr = 0x41;
    for (unsigned i = 0; i < slots && i < 64; i++) { on[i] = lfsr & 1; unsigned bit = ((lfsr >> 6) ^ (lfsr >> 5)) & 1; lfsr = ((lfsr << 1) | bit) & 0x7f; }
    memset(out, 0, sizeof *out * LD_SAMPLES);
    float *x = malloc(sizeof *x * len);
    if (!x) return;
    /* white noise (an LCG: the same on every Echo) through a high-pass at ~80 Hz and a low-pass at ~1.1 kHz, with a
     * share of the high-passed noise kept for what speech has above it */
    uint32_t seed = 0x2545f491u; float prev = 0, hp = 0, lp = 0; double sum = 0;
    for (unsigned i = 0; i < len; i++) {
        seed = seed * 1664525u + 1013904223u;
        float w = (float)((int32_t)seed >> 8) / 8388608.0f;
        hp = 0.969f * (hp + w - prev); prev = w;
        lp += 0.35f * (hp - lp);
        x[i] = lp + 0.15f * hp;
        sum += (double)x[i] * x[i];
    }
    float g = (float)(pow(10, LD_LEVEL_DB / 20) / sqrt(sum / len + 1e-20));
    for (unsigned i = 0; i < len; i++) {
        unsigned k = i / per, j = i % per;
        if (!on[k]) continue;
        float e = 1;
        if (j < ramp && (k == 0 || !on[k - 1])) e = 0.5f - 0.5f * cosf(PI_F * (float)j / (float)ramp);
        if (j >= per - ramp && (k + 1 >= slots || !on[k + 1])) e = 0.5f - 0.5f * cosf(PI_F * (float)(per - 1 - j) / (float)ramp);
        float v = x[i] * g * e * 32768.0f;
        out[first + i] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : lrintf(v));
    }
    free(x);
}

/* ---------------------------------------------------------------- the recording */

int ld_rec_init(struct ld_rec *r, uint32_t samples, uint32_t blocks)
{
    memset(r, 0, sizeof *r);
    r->s = malloc(sizeof *r->s * samples); r->b = malloc(sizeof *r->b * blocks);
    if (!r->s || !r->b) { ld_rec_free(r); return -1; }
    r->cap = samples; r->bcap = blocks;
    return 0;
}

void ld_rec_free(struct ld_rec *r) { free(r->s); free(r->b); memset(r, 0, sizeof *r); }
void ld_rec_clear(struct ld_rec *r) { r->n = r->nb = r->gaps = 0; }

int ld_rec_put(struct ld_rec *r, const int16_t *s, uint32_t n, float t_ms, float far, int own)
{
    if (!r->s || r->n + n > r->cap || r->nb >= r->bcap) return -1;
    memcpy(r->s + r->n, s, sizeof *s * n);
    r->b[r->nb++] = (struct ld_blk){ r->n, n, t_ms, far, (uint8_t)(own != 0) };
    r->n += n;
    return 0;
}

void ld_retime(struct ld_rec *r)
{
    float *t = malloc(sizeof *t * (r->nb ? r->nb : 1));
    if (!t) return;
    for (uint32_t k = 0; k < r->nb; k++) {
        float best = 1e30f;
        for (uint32_t j = 0; j < r->nb; j++) {
            if (fabsf(r->b[j].t_ms - r->b[k].t_ms) > 500) continue;
            float off = r->b[j].t_ms - (float)(r->b[j].at + r->b[j].n) * 1000.0f / LD_RATE;
            if (off < best) best = off;
        }
        t[k] = best + (float)(r->b[k].at + r->b[k].n) * 1000.0f / LD_RATE;
    }
    for (uint32_t k = 0; k < r->nb; k++) r->b[k].t_ms = t[k];
    free(t);
}

/* ---------------------------------------------------------------- the measurement */

/* the mean square of each 10 ms bin of S (laid out as R's blocks say, each sample at its block's time less what came
 * after it), and how many samples fell in it */
static void bins_of(const int16_t *s, const struct ld_rec *r, double *e, int *cnt)
{
    memset(e, 0, sizeof *e * LD_BINS); memset(cnt, 0, sizeof *cnt * LD_BINS);
    for (uint32_t k = 0; k < r->nb; k++) {
        const struct ld_blk *b = &r->b[k];
        for (uint32_t j = 0; j < b->n; j++) {
            double t = b->t_ms - (double)(b->n - j) * 1000.0 / LD_RATE;
            if (t < 0) continue;
            int i = (int)(t / LD_BIN_MS);
            if (i >= LD_BINS) break;
            double v = s[b->at + j]; e[i] += v * v; cnt[i]++;
        }
    }
    for (int i = 0; i < LD_BINS; i++) e[i] = cnt[i] >= LD_BIN / 2 ? e[i] / cnt[i] : -1;     /* -1: not enough of it came */
}

static int cmp_d(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return x < y ? -1 : x > y; }

#define QUIET_B0  40                    /* the room: 0.4 to 0.98 s, after whatever opening the stream stirred up */
#define QUIET_B1  98
#define SOUND_B0  (LD_QUIET_MS / LD_BIN_MS)
#define SOUND_B1  ((LD_QUIET_MS + LD_SOUND_MS) / LD_BIN_MS)
#define FIRST_B1  (SOUND_B0 + 1000 / LD_BIN_MS)
#define LAGS      (LD_LAG_MS / LD_BIN_MS)

static void stage(const double *mic, const int *full, int lag, float sent_db, struct ld_stage *o)
{
    double q[QUIET_B1 - QUIET_B0]; int nq = 0;
    memset(o, 0, sizeof *o);
    for (int i = QUIET_B0; i < QUIET_B1; i++) if (mic[i] >= 0) q[nq++] = mic[i];
    if (nq < 20) return;
    qsort(q, (size_t)nq, sizeof *q, cmp_d);
    double floor_p = nq & 1 ? q[nq / 2] : (q[nq / 2 - 1] + q[nq / 2]) / 2, all = 0, first = 0; int na = 0, nf = 0;
    for (int b = SOUND_B0; b < SOUND_B1; b++) {
        if (!full[b] || b + lag >= LD_BINS || mic[b + lag] < 0) continue;
        all += mic[b + lag]; na++;
        if (b < FIRST_B1) { first += mic[b + lag]; nf++; }
    }
    if (na < 20) return;
    all /= na; first = nf ? first / nf : all;
    o->ok = 1;
    o->floor_db = (float)db_of(floor_p); o->echo_db = (float)db_of(all); o->first_db = (float)db_of(first);
    o->left_db = (float)(10 * log10((all + 1e-3) / (floor_p + 1e-3)));
    /* what is left of the echo once the room's share is taken out; within 1 dB of the room it cannot be told apart */
    if (all > floor_p * 1.2589) o->removed_db = (float)(sent_db - db_of(all - floor_p));
    else { o->removed_db = (float)(sent_db - db_of(floor_p)); o->at_least = 1; }
}

/* the masked mean of MIC over the sound's fully-on bins shifted by LAG (the worst case where no delay is found) */
static double at_lag(const double *mic, const int *full, int lag)
{
    double s = 0; int n = 0;
    for (int b = SOUND_B0; b < SOUND_B1; b++) if (full[b] && b + lag < LD_BINS && mic[b + lag] >= 0) { s += mic[b + lag]; n++; }
    return n ? s / n : -1;
}

void ld_analyse(const struct ld_rec *r, const int16_t *sound, int hfp, int level, float echo_cap, struct ld_result *o)
{
    double ref[LD_BINS], mic[LD_BINS], br[LD_BINS]; int cnt[LD_BINS], full[LD_BINS];     /* (18 kB of stack) */
    memset(o, 0, sizeof *o);
    o->expected = LD_SPAN_MS / 20; o->frames = r->n / LD_FRAME; o->gaps = r->gaps;
    if (!r->n || !r->nb) return;
    /* what was sent, by bin; a bin counts as fully on within 1.5 dB of the sound's level (the ramps' bins do not) */
    double target = pow(10, LD_LEVEL_DB / 10) * FULL, on = 0; int non = 0;
    for (int b = 0; b < LD_BINS; b++) {
        double s = 0; unsigned i0 = (unsigned)b * LD_BIN;
        for (unsigned i = i0; i < i0 + LD_BIN && i < LD_SAMPLES; i++) s += (double)sound[i] * sound[i];
        ref[b] = i0 < LD_SAMPLES ? s / LD_BIN : 0;
        full[b] = ref[b] >= target * 0.7079;
        if (full[b]) { on += ref[b]; non++; }
    }
    o->sent_db = non ? (float)db_of(on / non) : -100;
    bins_of(r->s, r, mic, cnt);
    /* the delay: Pearson's correlation of the amplitude envelopes over the sound, at each lag; the best one */
    double best = -2; int lag = 0;
    for (int L = 0; L <= LAGS; L++) {
        double sx = 0, sy = 0, sxx = 0, syy = 0, sxy = 0; int n = 0;
        for (int b = SOUND_B0 - 10; b < SOUND_B1 + 10; b++) {
            if (b + L >= LD_BINS || mic[b + L] < 0) continue;
            double x = sqrt(ref[b]), y = sqrt(mic[b + L]);
            sx += x; sy += y; sxx += x * x; syy += y * y; sxy += x * y; n++;
        }
        if (n < 100) continue;
        double vx = sxx - sx * sx / n, vy = syy - sy * sy / n, c = vx > 0 && vy > 0 ? (sxy - sx * sy / n) / sqrt(vx * vy) : 0;
        if (c > best) { best = c; lag = L; }
    }
    o->delay_r = (float)(best < -1 ? 0 : best);
    o->delay_ok = best >= 0.4;
    if (o->delay_ok) o->delay_ms = (float)(lag * LD_BIN_MS);
    else {                                  /* no echo to time: the lag where the most is heard, the worst case */
        double most = -1;
        for (int L = 0; L <= LAGS; L++) { double p = at_lag(mic, full, L); if (p > most) { most = p; lag = L; } }
    }
    stage(mic, full, lag, o->sent_db, &o->path);
    o->ran = o->path.ok;
    /* the same frames through Live's own chain, as live.c's la_mic puts a session's (micgain where it is micAsr, the
     * echo suppressor against what call.c says plays, each frame with its block's far, own and time) */
    int16_t *c = malloc(sizeof *c * r->n);
    if (c) {
        struct la_up u; uint32_t bi = 0;
        la_up_start(&u, level, 1, hfp, echo_cap);
        memcpy(c, r->s, sizeof *c * r->n);
        for (uint32_t f = 0; f + LA_FRAME <= r->n; f += LA_FRAME) {
            while (bi + 1 < r->nb && r->b[bi].at + r->b[bi].n <= f) bi++;
            la_up_frame(&u, c + f, r->b[bi].far, r->b[bi].own, 1, (long long)r->b[bi].t_ms, NULL);
        }
        bins_of(c, r, br, cnt);
        stage(br, full, lag, o->sent_db, &o->bridge);
        free(c);
    }
    o->noisy = o->path.ok && o->path.floor_db > LD_NOISY_DB;
    o->verdict = ld_verdict(o);
}

int ld_verdict(const struct ld_result *r)
{
    if (!r->ran || !r->path.ok) return LD_V_NONE;
    /* a path that delivers digital silence between sounds (a HAL's noise gate, comfort noise off) has no room to go by:
     * then by how much of what was sent is gone */
    if (r->path.floor_db < -80) return r->path.removed_db >= 40 ? LD_V_GOOD : r->path.removed_db >= 25 ? LD_V_USABLE : LD_V_POOR;
    return r->path.left_db <= LD_GOOD_DB ? LD_V_GOOD : r->path.left_db <= LD_USABLE_DB ? LD_V_USABLE : LD_V_POOR;
}

/* The assistant's unless the call's is clearly better: the assistant's is the recorder hassmic holds anyway (nothing
 * more opened, Kiosk Satellite's microphone left alone), so the call's must be a verdict better, or as good and 3 dB
 * less echo over the room */
int ld_recommend(const struct ld_result *a, const struct ld_result *c)
{
    if (!c || !c->ran || c->verdict == LD_V_NONE) return 0;
    if (!a->ran || a->verdict == LD_V_NONE) return 1;
    if (c->verdict < a->verdict) return 1;              /* (GOOD < USABLE < POOR) */
    if (c->verdict == a->verdict && c->path.left_db + 3 < a->path.left_db) return 1;
    return 0;
}
