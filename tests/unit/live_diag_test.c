/* hassmic Live's audio test, its measurement alone (src/hassmic/live_diag_an.c; docs/live-page.md "The audio test"):
 * recordings made here with an echo of known delay and level over a room of known noise, as the PC's and an Echo's
 * paths would deliver them (blocks of 50 ms with their times, or 20 ms frames), and what ld_analyse finds in them: the
 * level sent, the room, the echo, how far it stands over the room and how much under what was sent, its delay; no echo,
 * a loud one, lost blocks, a path of digital silence, Live's own chain (the bridge's stage); the verdicts and the
 * recommendation.  make unit-live_diag (live/live.mk), under ASan and UBSan */
#include "live_diag.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int bad, n;
static void ok(int c, const char *what, double a, double b)
{
    n++;
    if (!c) { bad++; printf("FAIL %s (%.2f, %.2f)\n", what, a, b); }
}
#define NEAR(x, want, tol, what) ok(fabs((double)(x) - (want)) <= (tol), what, (double)(x), (double)(want))

static int16_t snd[LD_SAMPLES];

static uint32_t seed = 12345;
static double gauss(void)       /* Box-Muller on an LCG: the same numbers every run */
{
    seed = seed * 1103515245u + 12345u; double u1 = ((seed >> 8) + 1.0) / 16777217.0;
    seed = seed * 1103515245u + 12345u; double u2 = ((seed >> 8) + 1.0) / 16777217.0;
    return sqrt(-2 * log(u1)) * cos(2 * 3.14159265358979 * u2);
}

/* a recording of the whole span: room noise at FLOOR dBFS (or none: below -150), the sound's echo DELAY ms late and
 * ATT dB under it, in blocks of BLOCK samples (each at the time of its last sample); SKIP: every SKIP-th block lost */
static void make(struct ld_rec *r, double floor_db, double delay_ms, double att_db, unsigned block, unsigned skip)
{
    unsigned total = LD_SPAN_MS * LD_RATE / 1000;
    double fl = floor_db < -150 ? 0 : pow(10, floor_db / 20) * 32768, g = pow(10, att_db / 20);
    int16_t *b = malloc(sizeof *b * block);
    ld_rec_clear(r);
    for (unsigned at = 0, k = 0; at + block <= total; at += block, k++) {
        for (unsigned j = 0; j < block; j++) {
            long i = (long)(at + j) - (long)lround(delay_ms * LD_RATE / 1000);
            double v = fl * gauss() + (i >= 0 && i < LD_SAMPLES ? snd[i] * g : 0);
            b[j] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : lround(v));
        }
        if (skip && k % skip == skip - 1) { r->gaps++; continue; }
        /* what call.c says plays: the sound's level from its start until 600 ms after it (ECHO_MS), else nothing */
        double t = (at + block) * 1000.0 / LD_RATE;
        float far = t >= LD_QUIET_MS && t < LD_QUIET_MS + LD_SOUND_MS + 600 ? LD_LEVEL_DB : -100;
        ld_rec_put(r, b, block, (float)t, far, 0);
    }
    free(b);
}

/* as call.c hands the call microphone's frames over: 20 ms frames, but in bursts, each when the 50 ms block it ends in
 * came (LATE ms after that block's end, and every seventh block 120 ms later still: a held thread) */
static void bursts(struct ld_rec *r, double late)
{
    struct ld_rec m; ld_rec_init(&m, r->cap, r->bcap);
    m.n = r->n; memcpy(m.s, r->s, sizeof *m.s * r->n);
    ld_rec_clear(r);
    for (uint32_t at = 0, k = 0; at + LD_FRAME <= m.n; at += LD_FRAME, k++) {
        uint32_t blk = (at + LD_FRAME + 799) / 800;
        double t = blk * 50.0 + late + (blk % 7 == 0 ? 120 : 0);
        double tf = (at + LD_FRAME) * 1000.0 / LD_RATE;
        ld_rec_put(r, m.s + at, LD_FRAME, (float)t, tf >= LD_QUIET_MS && tf < LD_QUIET_MS + LD_SOUND_MS + 600 ? LD_LEVEL_DB : -100, 0);
    }
    ld_rec_free(&m);
}

int main(void)
{
    struct ld_rec r; struct ld_result a, c, x;
    if (ld_rec_init(&r, LD_SPAN_MS * LD_RATE / 1000 + 4000, 4000)) { puts("no memory"); return 1; }

    /* the sound: silence, then the bursts, then silence; the same every time; its level */
    ld_sound(snd);
    { static int16_t again[LD_SAMPLES]; ld_sound(again); ok(!memcmp(snd, again, sizeof snd), "the sound is the same every time", 0, 0); }
    double q = 0, t = 0; int slots_on = 0;
    for (unsigned i = 0; i < LD_QUIET_MS * 16; i++) q += abs(snd[i]);
    for (unsigned i = (LD_QUIET_MS + LD_SOUND_MS) * 16; i < LD_SAMPLES; i++) q += abs(snd[i]);
    ok(q == 0, "silence before and after the sound", q, 0);
    for (unsigned s = 0; s < LD_SOUND_MS / LD_SLOT_MS; s++) {
        double e = 0; unsigned i0 = LD_QUIET_MS * 16 + s * 1600 + 400;
        for (unsigned i = i0; i < i0 + 800; i++) e += (double)snd[i] * snd[i];
        if (e > 0) { slots_on++; t += e / 800; }
    }
    ok(slots_on >= 10 && slots_on <= 20, "about half of the 30 slots on", slots_on, 15);
    NEAR(10 * log10(t / slots_on / (32768.0 * 32768.0)), LD_LEVEL_DB, 0.5, "the sound's level while on");
    { double e0 = 0; for (unsigned i = LD_QUIET_MS * 16; i < LD_QUIET_MS * 16 + 1600; i++) e0 += abs(snd[i]); ok(e0 > 0, "its first slot is on", e0, 0); }

    /* the PC's micAsr: blocks of 800 samples, a room at -60 dBFS, the echo 30 dB under the sound and 150 ms late */
    make(&r, -60, 150, -30, 800, 0);
    ld_analyse(&r, snd, 0, -26, 0, &a);
    ok(a.ran, "the assistant's path: measured", a.ran, 1);
    NEAR(a.sent_db, -20, 0.5, "the level sent");
    NEAR(a.path.floor_db, -60, 1.0, "the room");
    NEAR(a.path.echo_db, 10 * log10(pow(10, -5.0) + pow(10, -6.0)), 1.0, "the echo with the room in it");
    NEAR(a.path.removed_db, 30, 1.5, "30 dB under what was sent");
    NEAR(a.path.left_db, 10 * log10(11.0), 1.5, "10.4 dB over the room");
    ok(a.delay_ok, "the delay found", a.delay_r, 0.4);
    NEAR(a.delay_ms, 150, 10, "the delay, 150 ms");
    ok(a.verdict == LD_V_USABLE, "10 dB over the room: usable", a.verdict, LD_V_USABLE);
    ok(a.frames >= 270 && a.frames <= LD_SPAN_MS / 20, "every frame recorded", a.frames, a.expected);
    /* Live's chain: the suppressor ducks what plays, the gain lifts both alike: the echo stands lower over the room */
    ok(a.bridge.ok && a.bridge.left_db < a.path.left_db - 5, "after Live's chain the echo stands lower over the room", a.bridge.left_db, a.path.left_db);
    NEAR(a.path.first_db, a.path.echo_db, 1.5, "the first second as the rest (no canceller converging here)");

    /* another delay and a quieter echo: 420 ms, 45 dB under */
    make(&r, -60, 420, -45, 800, 0);
    ld_analyse(&r, snd, 0, -26, 0, &x);
    ok(x.delay_ok, "420 ms found", x.delay_r, 0.4);
    NEAR(x.delay_ms, 420, 10, "the delay, 420 ms");
    NEAR(x.path.removed_db, 45, 2.5, "45 dB under what was sent");
    ok(x.verdict == LD_V_GOOD, "under the room's noise: good", x.verdict, LD_V_GOOD);

    /* no echo at all: nothing to time, the echo is the room, at least that much removed; good */
    make(&r, -60, 0, -300, 800, 0);
    ld_analyse(&r, snd, 0, -26, 0, &x);
    ok(!x.delay_ok, "no echo: no delay", x.delay_r, 0.4);
    NEAR(x.path.left_db, 0, 1.0, "no echo: nothing over the room");
    ok(x.path.at_least, "no echo: at least what the room leaves", x.path.at_least, 1);
    NEAR(x.path.removed_db, 40, 1.0, "at least 40 dB (sent -20, room -60)");
    ok(x.verdict == LD_V_GOOD, "no echo: good", x.verdict, LD_V_GOOD);

    /* a loud echo: 10 dB under the sound, 30 over the room: poor */
    make(&r, -60, 90, -10, 800, 0);
    ld_analyse(&r, snd, 0, -26, 0, &x);
    NEAR(x.path.left_db, 30, 1.5, "a loud echo: 30 dB over the room");
    ok(x.verdict == LD_V_POOR, "a loud echo: poor", x.verdict, LD_V_POOR);
    NEAR(x.delay_ms, 90, 10, "its delay");

    /* a loud room: said to be one */
    make(&r, -30, 150, -30, 800, 0);
    ld_analyse(&r, snd, 0, -26, 0, &x);
    ok(x.noisy, "a room at -30 dBFS: noisy", x.noisy, 1);

    /* every fifth block lost: still measured, the gaps counted, fewer frames */
    make(&r, -60, 150, -30, 800, 5);
    ld_analyse(&r, snd, 0, -26, 0, &x);
    ok(x.ran && x.gaps > 0 && x.frames < a.frames, "lost blocks: counted, the rest measured", x.frames, a.frames);
    NEAR(x.path.removed_db, 30, 1.5, "lost blocks: the same echo");
    NEAR(x.delay_ms, 150, 10, "lost blocks: the same delay");

    /* the call microphone: 20 ms frames, its own room (an AGC's -45), the echo 40 dB under and 70 ms late */
    make(&r, -45, 70, -40, LD_FRAME, 0);
    ld_analyse(&r, snd, 1, -26, -30, &c);
    ok(c.ran, "the call path: measured", c.ran, 1);
    NEAR(c.path.floor_db, -45, 1.0, "its room");
    ok(c.path.left_db < 1.5 && c.path.at_least, "its echo lost in the room", c.path.left_db, 0);
    ok(!c.delay_ok, "an echo 15 dB under the room: no delay to find", c.delay_r, 0.4);
    ok(c.verdict == LD_V_GOOD, "the call path: good", c.verdict, LD_V_GOOD);

    /* frames of 20 ms, an echo over the room: timed as the blocks are */
    make(&r, -60, 70, -25, LD_FRAME, 0);
    ld_analyse(&r, snd, 1, -26, -30, &x);
    ok(x.delay_ok, "20 ms frames: the delay found", x.delay_r, 0.4);
    NEAR(x.delay_ms, 70, 10, "20 ms frames: 70 ms");
    NEAR(x.path.removed_db, 25, 1.5, "20 ms frames: 25 dB under what was sent");

    /* the same in call.c's bursts (2 or 3 frames at once, some held back): put back on the stream's clock first */
    bursts(&r, 7);
    ld_retime(&r);
    ld_analyse(&r, snd, 1, -26, -30, &x);
    NEAR(x.delay_ms, 77, 10, "bursts, retimed: 70 ms and the 7 ms of arrival");
    NEAR(x.path.removed_db, 25, 1.5, "bursts, retimed: 25 dB under what was sent");
    {   uint32_t bad_t = 0;
        for (uint32_t k = 0; k < r.nb; k++) if (fabsf(r.b[k].t_ms - ((r.b[k].at + r.b[k].n) / 16.0f + 7)) > 1) bad_t++;
        ok(bad_t == 0, "bursts, retimed: every frame at its own time", bad_t, 0); }

    /* digital silence between sounds: by what is removed */
    make(&r, -300, 100, -50, LD_FRAME, 0);
    ld_analyse(&r, snd, 1, -26, -30, &x);
    ok(x.path.floor_db < -80, "digital silence: no room", x.path.floor_db, -100);
    NEAR(x.path.removed_db, 50, 1.5, "digital silence: 50 dB removed");
    ok(x.verdict == LD_V_GOOD, "digital silence, 50 dB removed: good", x.verdict, LD_V_GOOD);
    make(&r, -300, 100, -20, LD_FRAME, 0);
    ld_analyse(&r, snd, 1, -26, -30, &x);
    ok(x.verdict == LD_V_POOR, "digital silence, 20 dB removed: poor", x.verdict, LD_V_POOR);

    /* nothing recorded */
    ld_rec_clear(&r);
    ld_analyse(&r, snd, 0, -26, 0, &x);
    ok(!x.ran && x.verdict == LD_V_NONE, "nothing recorded: not measured", x.ran, 0);

    /* the recommendation: the assistant's unless the call's is clearly better */
    ok(ld_recommend(&a, NULL) == 0, "no call microphone: the assistant's", 0, 0);
    ok(ld_recommend(&a, &c) == 1, "the call's good against the assistant's usable: the call's", 1, 0);
    struct ld_result c2 = c; c2.verdict = LD_V_USABLE; c2.path.left_db = a.path.left_db - 1;
    ok(ld_recommend(&a, &c2) == 0, "as good and only 1 dB less: the assistant's", 0, 0);
    c2.path.left_db = a.path.left_db - 4;
    ok(ld_recommend(&a, &c2) == 1, "as good and 4 dB less: the call's", 1, 0);
    c2.verdict = LD_V_POOR;
    ok(ld_recommend(&a, &c2) == 0, "the call's worse: the assistant's", 0, 0);
    c2.ran = 0;
    ok(ld_recommend(&a, &c2) == 0, "the call's delivered nothing: the assistant's", 0, 0);
    struct ld_result a2 = a; a2.ran = 0; a2.verdict = LD_V_NONE;
    ok(ld_recommend(&a2, &c) == 1, "the assistant's delivered nothing: the call's", 1, 0);

    ld_rec_free(&r);
    printf("live diag: %d of %d passed\n", n - bad, n);
    return bad != 0;
}
