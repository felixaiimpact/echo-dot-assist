/* hassmic Live's audio on the Echo (src/hassmic/live_audio.c), alone: make unit-live (ASan, UBSan).
 *
 *  1. the ring: every way a block can fall on its wrap, what it still holds, a new start in the middle of a run;
 *  2. the session's microphone is one signal: a tone through the capture's blocks of random sizes, a wake word at a
 *     random place, the backlog from before it, the frames as the capture brings them, ACCEPT somewhere after: every
 *     frame's samples are the capture's at exactly their place (a sample early or late is off by far more than the
 *     gain's rounding), numbered without a gap, at one gain from the first frame to the last (no step at ACCEPT, none
 *     between the burst and the live frames), thousands of times over;
 *  3. the backlog's bound, a run that fell behind (numbers left out, none repeated), frames from the other source;
 *  4. the suppressor: the model's echo ducked once learnt, a person over it passing as double talk within two frames
 *     (and flagged), our own sounds ducked only once the session is live, the gain held over them;
 *  5. the coincidence test's counts; the bridge's audio ducked and released by its rules;
 *  6. the two clocks: an hour at +-100 and +-300 ppm through call.c's jitter buffer, with and without la_slip;
 *  7. the playout's guard: a 300 ms stall of the bridge, its frames late at once or dropped, with and without it. */
#include "live_audio.h"
#include "live_proto.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static uint64_t rng = 88172645463325252ull;
static uint32_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return (uint32_t)(rng >> 11); }

#define AMP 1500.0
#define HZ  437.31                       /* no two frames alike: a frame's place shows in its samples */
static int16_t tone_at(uint64_t i) { return (int16_t)lrint(AMP * sin(2 * M_PI * HZ * (double)i / LA_RATE)); }

static struct la_ring ring;              /* (big: not on the stack) */
static struct la_mic mic;

/* what the session sent */
#define MAXF 4000
static struct { uint32_t seq; unsigned flags; int16_t pcm[LA_FRAME]; } got[MAXF];
static int ngot;
static void collect(void *arg, uint32_t seq, unsigned flags, const int16_t *pcm, float lv)
{
    (void)arg; (void)lv;
    if (ngot < MAXF) { got[ngot].seq = seq; got[ngot].flags = flags; memcpy(got[ngot].pcm, pcm, sizeof got[ngot].pcm); ngot++; }
}

static void test_ring(void)
{
    static int16_t in[3 * LA_RING], out[LA_RING];
    for (size_t i = 0; i < sizeof in / sizeof *in; i++) in[i] = (int16_t)(i * 7919u);
    for (int round = 0; round < 200; round++) {
        memset(&ring, 0, sizeof ring);
        uint64_t start = rnd() % 100000; la_ring_at(&ring, start);
        size_t put = 0, total = rnd() % (2 * LA_RING) + 1;
        while (put < total) { size_t k = rnd() % 3000 + 1; if (k > total - put) k = total - put; la_ring_put(&ring, in + put, k); put += k; }
        CHECK(ring.n == start + total, "ring.n");
        uint64_t old = la_ring_oldest(&ring);
        CHECK(old == (total > LA_RING ? start + total - LA_RING : start), "oldest %llu", (unsigned long long)old);
        for (int t = 0; t < 20; t++) {
            uint64_t at = old + rnd() % (ring.n - old + 1); size_t k = rnd() % LA_RING;
            int ok = la_ring_get(&ring, at, out, k), want = at + k <= ring.n;
            CHECK(ok == want, "get at %llu, %zu: %d", (unsigned long long)at, k, ok);
            if (ok) CHECK(!memcmp(out, in + (at - start), k * 2), "get's samples");
        }
        if (old > start) CHECK(!la_ring_get(&ring, old - 1, out, 1), "a sample no longer held");
        CHECK(!la_ring_get(&ring, ring.n, out, 1), "a sample not there yet");
    }
}

static void feed(uint64_t *pos, size_t k)
{
    static int16_t b[2048];
    while (k) {
        size_t n = k < 2048 ? k : 2048;
        for (size_t i = 0; i < n; i++) b[i] = tone_at(*pos + i);
        la_ring_put(&ring, b, n); *pos += n; k -= n;
    }
}

/* every frame against the tone at its place: the largest error at the place, and at a sample either side */
static void check_run(uint64_t from, int nframes, const char *what)
{
    double g = 0; int gi = 0;
    for (int f = 0; f < nframes && !gi; f++)         /* the gain: from the first frame's largest sample */
        for (int i = 0; i < LA_FRAME; i++) {
            int16_t x = tone_at(from + (uint64_t)f * LA_FRAME + i);
            if (abs(x) > AMP * 0.9) { g = (double)got[f].pcm[i] / x; gi = 1; break; }
        }
    CHECK(gi && g > 0.1, "%s: a gain (%g)", what, g);
    double worst = 0, worst_g = 0, best_off = 1e9;
    for (int f = 0; f < nframes; f++) {
        CHECK(got[f].seq == (uint32_t)f, "%s: frame %d numbered %u", what, f, got[f].seq);
        double e0 = 0, e1 = 0, e2 = 0, sx = 0, sy = 0;
        for (int i = 0; i < LA_FRAME; i++) {
            uint64_t at = from + (uint64_t)f * LA_FRAME + i; double y = got[f].pcm[i];
            double d0 = fabs(y - g * tone_at(at)), d1 = fabs(y - g * tone_at(at + 1)), d2 = fabs(y - g * tone_at(at - 1));
            e0 = d0 > e0 ? d0 : e0; e1 = d1 > e1 ? d1 : e1; e2 = d2 > e2 ? d2 : e2;
            sx += (double)tone_at(at) * tone_at(at); sy += y * y;
        }
        double fg = sqrt(sy / (sx + 1e-9));
        if (fabs(20 * log10(fg / g)) > worst_g) worst_g = fabs(20 * log10(fg / g));
        if (e0 > worst) worst = e0;
        double off = (e1 < e2 ? e1 : e2);
        if (off < best_off) best_off = off;
    }
    /* the gain's rounding and its tiny drift (micgain's level is a running mean): a sample's worth or two */
    CHECK(worst <= 3, "%s: a frame off its place's samples by %.1f", what, worst);
    CHECK(best_off > 30, "%s: a frame as close to the next or previous sample (%.1f): not exact", what, best_off);
    CHECK(worst_g < 0.05, "%s: the gain moved by %.3f dB between frames", what, worst_g);
}

static void test_continuity(void)
{
    for (int round = 0; round < 300; round++) {
        memset(&ring, 0, sizeof ring); ngot = 0;
        uint64_t pos = rnd() % 50000; la_ring_at(&ring, pos);
        /* 1-4 s of capture before the wake word, in blocks of the backends' sizes and odd ones */
        uint64_t until = pos + LA_RATE + rnd() % (3 * LA_RATE);
        while (pos < until) feed(&pos, rnd() % 4 == 0 ? rnd() % 1500 + 1 : (rnd() % 2 ? 800 : 160));
        /* the wake word ended a little ago; the session from 100 ms before its begin */
        uint64_t end = pos - rnd() % 4000, begin = end - 9600, from = begin - LA_RATE / 10;
        double tone_db = 10 * log10(AMP * AMP / 2 / (32768.0 * 32768));
        uint64_t s0 = la_mic_start(&mic, &ring, from, 150, MICGAIN_LEVEL, (float)tone_db, -30);
        CHECK(s0 == from, "started at %llu, not %llu", (unsigned long long)s0, (unsigned long long)from);
        int accept_after = rnd() % 60;              /* blocks until ACCEPT: the gate may duck from then on */
        la_mic_run(&mic, &ring, -100, 0, 0, 0, collect, NULL);
        int burst = ngot;
        CHECK(burst == (int)((pos - from) / LA_FRAME), "the burst: %d frames, %llu samples back", burst, (unsigned long long)(pos - from));
        for (int b = 0; b < 120; b++) {
            feed(&pos, rnd() % 4 == 0 ? rnd() % 1500 + 1 : (rnd() % 2 ? 800 : 320));
            la_mic_run(&mic, &ring, -100, 0, b >= accept_after, 20 * b, collect, NULL);
        }
        CHECK(ngot == (int)((pos - from) / LA_FRAME), "%d frames for %llu samples", ngot, (unsigned long long)(pos - from));
        check_run(from, ngot, "tone");
        if (fails > 20) return;
    }
}

static void test_bounds(void)
{
    memset(&ring, 0, sizeof ring); ngot = 0;
    uint64_t pos = 0; la_ring_at(&ring, 0);
    while (pos < 3 * LA_RATE + 7000) feed(&pos, 800);
    /* from long before: no more than 150 frames back from the ring's end */
    uint64_t s0 = la_mic_start(&mic, &ring, 10, 150, MICGAIN_LEVEL, 1, -30);
    CHECK(s0 == pos - 150 * LA_FRAME, "the backlog's bound: from %llu", (unsigned long long)s0);
    la_mic_run(&mic, &ring, -100, 0, 0, 0, collect, NULL);
    CHECK(ngot == 150, "150 frames at once, not %d", ngot);
    /* from before what the ring holds (a 4 s ring, the run asked for 5 s back): its oldest */
    uint64_t s1 = la_mic_start(&mic, &ring, 0, 0, MICGAIN_LEVEL, 1, -30);
    CHECK(s1 == la_ring_oldest(&ring), "from the ring's oldest: %llu", (unsigned long long)s1);
    /* a run that fell behind by more than the ring: frames left out, their numbers too, none twice */
    memset(&ring, 0, sizeof ring); ngot = 0; pos = 0; la_ring_at(&ring, 0);
    feed(&pos, 1600);
    la_mic_start(&mic, &ring, 0, 150, MICGAIN_LEVEL, 1, -30);
    la_mic_run(&mic, &ring, -100, 0, 0, 0, collect, NULL);
    int before = ngot;
    for (int i = 0; i < 100; i++) feed(&pos, 800);       /* 5 s without a run */
    la_mic_run(&mic, &ring, -100, 0, 0, 0, collect, NULL);
    CHECK(ngot > before, "frames after the gap");
    uint32_t last = got[before - 1].seq, next = got[before].seq;
    CHECK(next > last + 1, "the frames lost are numbers left out (%u after %u)", next, last);
    for (int i = before + 1; i < ngot; i++) CHECK(got[i].seq == got[i - 1].seq + 1, "numbered on");
    CHECK((uint64_t)got[ngot - 1].seq * LA_FRAME + LA_FRAME <= pos, "numbers by place");
    /* the other source: numbered on from where the ring's left off, the ring's own passed over meanwhile */
    int16_t f[LA_FRAME]; for (int i = 0; i < LA_FRAME; i++) f[i] = (int16_t)(i * 50);
    uint32_t s = mic.seq; int k = ngot;
    la_mic_other(&mic, ring.n, f, -100, 0, 0, collect, NULL);
    CHECK(ngot == k + 1 && got[k].seq == s, "the other source's frame is the next number");
    CHECK(!memcmp(got[k].pcm, f, sizeof f), "the other source's frame as it came (no gain on micHfp, nothing plays)");
    feed(&pos, 800); la_mic_skip(&mic, &ring);
    la_mic_run(&mic, &ring, -100, 0, 1, 0, collect, NULL);
    CHECK(ngot == k + 1, "nothing of the ring's while the other source delivers");
    feed(&pos, 640);
    la_mic_run(&mic, &ring, -100, 0, 1, 0, collect, NULL);
    CHECK(ngot == k + 3 && got[k + 1].seq == s + 1, "the ring's again after it, numbered on");
}

static float lvl(const int16_t *f) { double e = 0; for (int i = 0; i < LA_FRAME; i++) e += (double)f[i] * f[i]; return (float)(10 * log10(e / LA_FRAME / (32768.0 * 32768) + 1e-10)); }
static void frame_at(int16_t *f, float db, int k)
{
    double a = pow(10, db / 20) * 32768 * sqrt(2);
    for (int i = 0; i < LA_FRAME; i++) f[i] = (int16_t)lrint(a * sin(2 * M_PI * 523.0 * (k * LA_FRAME + i) / LA_RATE));
}

static void test_suppressor(void)
{
    struct la_up u; int16_t f[LA_FRAME]; float lv; unsigned fl = 0;
    /* the model at -10 dBFS, its echo in micAsr 45 dB under it: learnt as echo, ducked by 25 dB */
    la_up_start(&u, MICGAIN_LEVEL, -55, 0, 0);
    int k = 0;
    for (; k < 100; k++) { frame_at(f, -55, k); fl = la_up_frame(&u, f, -10, 0, 1, 20 * k, &lv); }
    CHECK(fl & 1 && !(fl & 2), "the echo: FAR, no double talk (%u)", fl);
    /* (it starts at -30 dB, call.c's, and comes down 2 dB/s to the echo's -45 dB: conservative while it learns) */
    CHECK(la_up_echo_db(&u) >= -45.5 && la_up_echo_db(&u) < -30, "the echo estimate %.1f", la_up_echo_db(&u));
    float g_echo = lvl(f) - lv;                         /* what the chain did to it: the gain, minus 25 dB */
    /* a person over it, 20 dB over the echo: double talk by its second frame, flagged, not ducked */
    int dt_at = -1; float g_dt = 0;
    for (int j = 0; j < 20; j++, k++) {
        frame_at(f, -35, k); fl = la_up_frame(&u, f, -10, 0, 1, 20 * k, &lv);
        if (fl & 2 && dt_at < 0) dt_at = j;
        if (j == 10) g_dt = lvl(f) - lv;
        CHECK(fl & 8, "over the estimate (%u)", fl);
    }
    CHECK(dt_at == 1, "double talk at the second frame, not %d", dt_at);
    CHECK(g_dt - g_echo > 22 && g_dt - g_echo < 28, "the person passes 25 dB louder than the echo did (%.1f)", g_dt - g_echo);
    CHECK(la_up_echo_db(&u) < -30, "the estimate did not learn the person (%.1f)", la_up_echo_db(&u));
    /* the model quiet (FILL), the person alone: once the hold of what played fell (20 dB/s, call.c's: the echo's
     * tail), no FAR, NEAR, no duck */
    for (int j = 0; j < 150; j++, k++) { frame_at(f, -35, k); fl = la_up_frame(&u, f, -100, 0, 1, 20 * k, &lv); }
    CHECK(!(fl & 1) && fl & 4, "the person alone: NEAR, not FAR (%u)", fl);
    /* before ACCEPT (gate 0): nothing ducked, our own sound neither, the gain held over it */
    la_up_start(&u, MICGAIN_LEVEL, -50, 0, 0);
    float g0 = u.g.gain_db;
    for (int j = 0; j < 30; j++) { frame_at(f, -20, j); fl = la_up_frame(&u, f, -100, 1, 0, 20 * j, &lv); }
    CHECK(fabsf(u.g.gain_db - g0) < 0.01f, "the gain held over our own sound (%.2f -> %.2f)", g0, u.g.gain_db);
    CHECK(lvl(f) - lv > g0 - 13, "our own sound not ducked before ACCEPT (%.1f, gain %.1f)", lvl(f) - lv, g0);
    for (int j = 0; j < 5; j++) { frame_at(f, -20, j); la_up_frame(&u, f, -100, 1, 1, 20 * j, &lv); }
    CHECK(lvl(f) - lv < g0 - 35, "our own sound ducked by 40 dB once live (%.1f)", lvl(f) - lv);
    /* the sound that plays as the session goes live (its wake sound: a bridge that ACCEPTs at once, live.c sets
     * own_pass) passes as before ACCEPT, the gain held; it ends, and one after it is ducked (tests/fake_live_e2e.py) */
    la_up_start(&u, MICGAIN_LEVEL, -50, 0, 0);
    float g1 = u.g.gain_db;
    for (int j = 0; j < 10; j++) { frame_at(f, -20, j); la_up_frame(&u, f, -100, 1, 0, 20 * j, &lv); }
    u.own_pass = LA_OWN_PASS;
    for (int j = 10; j < 20; j++) { frame_at(f, -20, j); la_up_frame(&u, f, -100, 1, 1, 20 * j, &lv); }
    CHECK(lvl(f) - lv > g1 - 13 && fabsf(u.g.gain_db - g1) < 0.01f, "the sound playing at ACCEPT not ducked, the gain held (%.1f)", lvl(f) - lv);
    frame_at(f, -20, 20); la_up_frame(&u, f, -100, 0, 1, 400, &lv);
    CHECK(!u.own_pass, "own_pass ends with the first frame without our sound");
    for (int j = 21; j < 26; j++) { frame_at(f, -20, j); la_up_frame(&u, f, -100, 1, 1, 20 * j, &lv); }
    CHECK(lvl(f) - lv < g1 - 35, "a sound after it ducked as before (%.1f)", lvl(f) - lv);
    /* a sound of ours that plays on and on from ACCEPT (an announcement that began just before): passes for
     * LA_OWN_PASS frames, then ducked as any */
    la_up_start(&u, MICGAIN_LEVEL, -50, 0, 0); u.own_pass = LA_OWN_PASS; g1 = u.g.gain_db;
    for (int j = 0; j < LA_OWN_PASS; j++) { frame_at(f, -20, j); la_up_frame(&u, f, -100, 1, 1, 20 * j, &lv); }
    CHECK(lvl(f) - lv > g1 - 13, "a second of our sound from ACCEPT on: not ducked (%.1f)", lvl(f) - lv);
    for (int j = 0; j < 5; j++) { frame_at(f, -20, 60 + j); la_up_frame(&u, f, -100, 1, 1, 20 * (60 + j), &lv); }
    CHECK(lvl(f) - lv < g1 - 35, "and past it, ducked (%.1f)", lvl(f) - lv);
    /* the coincidence test: a word under the model with nobody over it, and one somebody said over it */
    memset(&ring, 0, sizeof ring); la_ring_at(&ring, 0); uint64_t pos = 0; ngot = 0;
    feed(&pos, LA_RATE);
    la_mic_start(&mic, &ring, 0, 150, MICGAIN_LEVEL, -55, -30);
    for (int j = 0; j < 30; j++) { feed(&pos, LA_FRAME); la_mic_run(&mic, &ring, -10, 0, 1, 20 * j, collect, NULL); }
    int far, over, n = la_mic_heard(&mic, pos - 20 * LA_FRAME, pos, &far, &over);
    CHECK(n == 20 && far == 20, "20 frames under the model (%d, %d)", n, far);
    CHECK(la_mic_heard(&mic, pos + 10, pos + 100, &far, &over) == -1, "no frames there: -1");
}

static void test_down(void)
{
    struct la_down d; memset(&d, 0, sizeof d);
    float duck = powf(10, LA_DUCK_DB / 20);
    CHECK(la_down_gain(&d, 0, 1, 0, 0) == 1, "nothing: full");
    CHECK(la_down_gain(&d, 1, 1, 0, 20) == duck, "double talk: ducked");
    CHECK(la_down_gain(&d, 0, 1, 0, 100) == duck, "held while the model goes on");
    CHECK(la_down_gain(&d, 0, 1, 0, 20 + LA_DUCK_HOLD) == 1, "the hold ran out: full");
    CHECK(la_down_gain(&d, 1, 1, 0, 3000) == duck, "again");
    CHECK(la_down_gain(&d, 0, 0, 0, 3100) == duck, "the model just went quiet: still");
    CHECK(la_down_gain(&d, 0, 0, 0, 3000 + LA_QUIET_MS) == 1, "quiet for 200 ms: full at once");
    CHECK(la_down_gain(&d, 0, 1, 1, 4000) == duck, "an announcement: ducked");
    CHECK(la_down_gain(&d, 0, 1, 0, 4020) == 1, "over: full");
}

/* 6. the two clocks (la_slip): call.c's jitter buffer and playout as they are (call.c playout(): PREBUF, MAXBUF, the
 * wait for a late frame), a bridge that sends each frame up to 5 ahead of its clock (docs/live.md SPK_LEAD), the
 * network's delay with jitter and stalls, the model talking and silent in turns (FILL), and the bridge's clock off the
 * DAC's by PPM, for an hour.  Without la_slip 100 ppm ends in a skip (the bridge faster) or in waits for late frames
 * in the middle of the model's words (slower); with it, neither, a slip only on FILL frames */
#define CJB 32
#define CPREBUF 4
#define CMAXBUF 12
struct clocks { int skipped, stretched_audio, stretched, lost_audio, slips, maxdepth; long played; };
static struct clocks run_clocks(double ppm, int slip, uint64_t seed, int minutes)
{
    struct clocks r = { 0 };
    static struct { uint32_t seq; int len, fill; } jb[CJB];
    memset(jb, 0, sizeof jb);
    struct la_slip sl = { 0 };
    uint64_t save = rng; rng = seed;
    int jb_any = 0, started = 0; uint32_t jb_hi = 0, jb_lo = 0, next = 0, play_next = 0;
    long rx = 0, late = 0, played = 0, lost = 0;
    long frames = (long)minutes * 60 * 50;
    double arrive_last = 0; long k = 0;                        /* the bridge's frame k */
    int talk = 1; long turn = 100;                             /* frames left in this turn of talking or silence */
    double t0 = 0;                                             /* the first frame's arrival: the playout's start */
    long tick = 0;
    for (;;) {
        /* the next event: frame k's arrival, or the playout's next 20 ms (by the DAC's clock: the Echo's) */
        double due = k * 20.0 / (1 + ppm * 1e-6), send = due - 100;           /* ms, Echo's time; 5 frames ahead */
        double d = 2 + (rnd() % 3000) / 100.0 + (rnd() % 1000 < 5 ? 150 : 0); /* 2-32 ms, now and then a stall */
        double arrive = send + d < arrive_last ? arrive_last : send + d;       /* (TCP: in order) */
        double play_at = t0 + tick * 20.0;
        if (k == 0 || arrive <= play_at || !jb_any) {
            if (k >= frames) break;
            arrive_last = arrive;
            if (--turn <= 0) { talk = !talk; turn = talk ? 100 + rnd() % 300 : 25 + rnd() % 150; }
            int fill = !talk;
            int newest = 1;                                     /* (in order: TCP) */
            int waiting = (int)(rx - late - (played - lost));
            uint32_t at = (uint32_t)k; int n = 1;
            if (slip) { n = la_slip(&sl, (uint32_t)k, fill, newest, waiting, &at); if (n != 1) { r.slips++; CHECK(fill, "a slip on a frame of the model's words"); } }
            for (int j = 0; j < n; j++) {                       /* call.c call_rx */
                uint32_t q = at + (uint32_t)j;
                if (jb_any && (int32_t)(q - jb_hi) <= -CJB) continue;
                jb[q % CJB].seq = q; jb[q % CJB].len = 1; jb[q % CJB].fill = fill || j;
                if (!jb_any || (int32_t)(q - jb_hi) > 0) jb_hi = q;
                if (!jb_any || (int32_t)(q - jb_lo) < 0) jb_lo = q;
                if (jb_any && (int32_t)(q - play_next) < 0) late++;
                jb_any = 1; rx++;
            }
            if (k == 0) t0 = arrive;
            k++;
            continue;
        }
        /* call.c playout(): one frame */
        tick++;
        if (!started && jb_any && (jb_hi - jb_lo >= CPREBUF - 1 || play_at - t0 > 300)) { started = 1; next = jb_lo; }
        if (started && (int32_t)(jb_hi - next) > CMAXBUF) { next = jb_hi - (CPREBUF - 1); r.skipped++; }
        if (!started) continue;
        int depth = (int)(jb_hi - next); if (depth > r.maxdepth) r.maxdepth = depth;
        if (jb[next % CJB].len && jb[next % CJB].seq == next) { jb[next % CJB].len = 0; next++; played++; play_next = next; }
        else if ((int32_t)(jb_hi - next) <= 0) { r.stretched++; if (talk) r.stretched_audio++; }
        else { if (talk) r.lost_audio++; lost++; next++; played++; play_next = next; }
    }
    r.played = played;
    rng = save;
    return r;
}

static void test_clocks(void)
{
    static const double ppms[] = { 100, -100, 300, -300, 0 };
    for (unsigned i = 0; i < sizeof ppms / sizeof *ppms; i++) {
        double ppm = ppms[i];
        struct clocks w = run_clocks(ppm, 1, 0x5eed + i, 60), wo = run_clocks(ppm, 0, 0x5eed + i, 60);
        int want = (int)fabs(ppm) * 60 * 60 / 20000;          /* a frame's worth of drift each 20 ms / ppm */
        printf("  %+5.0f ppm, an hour: with la_slip %d slips, %d skips, %d waits (%d in words), %d lost in words, at most %d waiting; "
               "without: %d skips, %d waits (%d in words), %d lost in words\n", ppm, w.slips, w.skipped, w.stretched, w.stretched_audio,
               w.lost_audio, w.maxdepth, wo.skipped, wo.stretched, wo.stretched_audio, wo.lost_audio);
        CHECK(w.skipped == 0 && w.stretched_audio == 0 && w.maxdepth <= CMAXBUF, "%+.0f ppm: a skip or a wait in the model's words with la_slip", ppm);
        CHECK(w.slips >= want - 2 && w.slips <= want + 4, "%+.0f ppm: %d slips, not about %d", ppm, w.slips, want);
        if (ppm >= 100) CHECK(wo.skipped > 0, "%+.0f ppm without la_slip: no skip (the model would not show the problem)", ppm);
        if (ppm <= -100) CHECK(wo.stretched_audio > 0, "%+.0f ppm without la_slip: no wait in the words", ppm);
    }
    /* the numbers: a late frame keeps the place its neighbours had, a slip leaves no gap */
    struct la_slip sl = { 0 }; uint32_t at;
    for (uint32_t q = 0; q < 200; q++) CHECK(la_slip(&sl, q, q & 1, 1, 5, &at) == 1 && at == q, "settled at 5: no slip");
    for (uint32_t q = 200; q < 220; q++) CHECK(la_slip(&sl, q, 0, 1, 30, &at) == 1 && at == q, "words never slip");
    CHECK(la_slip(&sl, 220, 1, 1, 30, &at) == 0, "deep: a FILL frame left out");
    CHECK(la_slip(&sl, 221, 0, 1, 30, &at) == 1 && at == 220, "the next takes its number");
    CHECK(la_slip(&sl, 219, 0, 0, 30, &at) == 1 && at == 219, "a late one before it keeps its own");
    CHECK(la_slip(&sl, 222, 1, 1, 30, &at) == 0, "far too many waiting: every FILL frame left out, at once");
    CHECK(la_slip(&sl, 223, 1, 1, 7, &at) == 1 && at == 221, "none again within a second where few wait (%u)", at);
    for (uint32_t q = 223; q < 400; q++) la_slip(&sl, q, 0, 1, 0, &at);
    CHECK(la_slip(&sl, 400, 1, 1, 0, &at) == 2 && at == 398, "low: a FILL frame twice (%u)", at);
    CHECK(la_slip(&sl, 401, 0, 1, 0, &at) == 1 && at == 400, "the next one number on");
    CHECK(la_slip(&sl, 399, 0, 0, 0, &at) == 1 && at == 397, "a late one before it as its neighbours were");
}

/* 7. the playout's guard (la_guard) in front of call.c's jitter buffer as built (the model of 6): the bridge stalls
 * 300 ms while the model talks, then either sends what came late at once with its lead after it (the burst that
 * crossed MAXBUF in docs/live-e2e.md) or drops what came too late and goes on with what is due (docs/live.md "Audio").
 * The burst: no skip, every frame of the model's played once and in order.  The drop: the gap closed, so nothing is
 * concealed but the stall itself, and the frames after it play in order */
struct gsim { int skipped, stretched, lost, played_twice, order_bad, maxspan; uint32_t closed; int played_n; int32_t last; };
static struct gsim run_guard(int burst, int guard, int stall_ms)
{
    struct gsim r = { 0 }; r.last = -1;
    static struct { uint32_t seq; int len; int32_t id; } jb[CJB];
    memset(jb, 0, sizeof jb);
    static struct la_guard g; memset(&g, 0, sizeof g);
    struct la_slip sl = { 0 };
    int jb_any = 0, started = 0; uint32_t jb_hi = 0, jb_lo = 0, next = 0, play_next = 0; long played = 0;
    static int seen[1000]; memset(seen, 0, sizeof seen);
    /* frame k due at 20 k ms, sent 100 ms early; the stall: frames due in [600, 600 + stall) ms not sent (or, a link
     * that stalled, not delivered) until its end */
    double t0 = -1; int k = 0; const int frames = stall_ms <= 300 ? 300 : 300 + stall_ms / 20;
    for (int ms = -100; ms < frames * 20 + 400 + stall_ms; ms++) {
        /* arrivals at this ms (2 ms of network) */
        while (k < frames) {
            double send = k * 20.0 - 100, arrive;
            int stalled = send >= 600 && send < 600 + stall_ms;
            if (stalled && !burst) { k++; continue; }           /* (dropped: too late by the bridge's own clock) */
            arrive = (stalled ? 600 + stall_ms : send) + 2;
            if (arrive > ms) break;
            int16_t pcm[LA_FRAME]; memset(pcm, 0, sizeof pcm); pcm[0] = (int16_t)k;
            uint32_t at = (uint32_t)k; int32_t shift = 0;
            la_slip(&sl, (uint32_t)k, 0, 1, 5, &at);            /* (words only: no slip) */
            int give = 1;
            if (guard) { give = la_guard_put(&g, &at, 1, 0, (unsigned)played, pcm, &shift) > 0; if (shift) la_slip_shift(&sl, (uint32_t)k, shift); }
            if (give) {
                if (!(jb_any && (int32_t)(at - jb_hi) <= -CJB)) {
                    jb[at % CJB].seq = at; jb[at % CJB].len = 1; jb[at % CJB].id = k;
                    if (!jb_any || (int32_t)(at - jb_hi) > 0) jb_hi = at;
                    if (!jb_any || (int32_t)(at - jb_lo) < 0) jb_lo = at;
                    jb_any = 1;
                }
            }
            if (t0 < 0) t0 = arrive;
            k++;
        }
        if (t0 < 0 || ((ms - (int)t0) % 20) != 0) continue;
        if (guard) {                                           /* the feeder: each tick, as session_tick does */
            uint32_t at; int16_t pcm[LA_FRAME];
            int32_t sh;
            while (la_guard_pop(&g, (unsigned)played, &at, pcm, &sh)) {
                if (sh) la_slip_shift(&sl, (uint32_t)k, sh);
                jb[at % CJB].seq = at; jb[at % CJB].len = 1; jb[at % CJB].id = pcm[0];
                if ((int32_t)(at - jb_hi) > 0) jb_hi = at;
            }
        }
        if (!started && jb_any && (jb_hi - jb_lo >= CPREBUF - 1 || ms - t0 > 300)) { started = 1; next = jb_lo; }
        if (started && (int32_t)(jb_hi - next) > CMAXBUF) { next = jb_hi - (CPREBUF - 1); r.skipped++; }
        if (!started) continue;
        if ((int)(jb_hi - next) > r.maxspan) r.maxspan = (int)(jb_hi - next);
        if (jb[next % CJB].len && jb[next % CJB].seq == next) {
            int32_t id = jb[next % CJB].id; jb[next % CJB].len = 0; next++; played++; play_next = next; r.played_n++;
            if (id >= 0 && id < 1000) { if (seen[id]++) r.played_twice++; }
            if (id <= r.last) r.order_bad++;
            r.last = id;
        }
        else if ((int32_t)(jb_hi - next) <= 0) r.stretched++;
        else { r.lost++; next++; played++; play_next = next; }
    }
    (void)play_next;
    r.closed = g.closed;
    return r;
}

static void test_guard(void)
{
    struct gsim b0 = run_guard(1, 0, 300), b1 = run_guard(1, 1, 300), d0 = run_guard(0, 0, 300), d1 = run_guard(0, 1, 300);
    printf("  a 300 ms stall, its frames sent late at once: without the guard %d skips, %d of 300 played, %d waits; with it %d skips, "
           "%d played, %d waits, at most %d waiting\n", b0.skipped, b0.played_n, b0.stretched, b1.skipped, b1.played_n, b1.stretched, b1.maxspan);
    printf("  the same, its frames dropped: without the guard %d lost after %d waits; with it %d lost, %d waits, %u numbers closed\n",
           d0.lost, d0.stretched, d1.lost, d1.stretched, d1.closed);
    CHECK(b0.skipped > 0, "the burst without the guard: no skip (the model shows nothing)");
    CHECK(b1.skipped == 0 && b1.played_n == 300 && !b1.played_twice && !b1.order_bad && b1.maxspan <= CMAXBUF,
          "the burst with the guard: %d skips, %d of 300 played, %d twice, %d out of order, span %d", b1.skipped, b1.played_n, b1.played_twice, b1.order_bad, b1.maxspan);
    CHECK(d1.skipped == 0 && d1.lost <= LA_GAP_KEEP && d1.closed >= 10 && !d1.order_bad && !d1.played_twice && d1.stretched <= d0.stretched + 1,
          "the drop with the guard: %d skips, %d lost, %u closed, %d out of order, %d waits (without: %d)", d1.skipped, d1.lost, d1.closed, d1.order_bad, d1.stretched, d0.stretched);
    /* a stall of the link the session rides out (LIVE_STALL_MS up to LIVE_LOSS_MS, docs/live.md "Timing"): TCP brings
     * what the bridge sent meanwhile at once after it; with the guard every frame plays once, in order, no skip */
    for (int st = 1500; st <= LIVE_LOSS_MS - 500; st += 1500) {
        struct gsim w = run_guard(1, 1, st), wo = run_guard(1, 0, st); int all = 300 + st / 20;
        printf("  the link stalled %d ms, then all of it at once: with the guard %d skips, %d of %d played, %d waits; without %d skips, %d played\n",
               st, w.skipped, w.played_n, all, w.stretched, wo.skipped, wo.played_n);
        CHECK(w.skipped == 0 && w.played_n == all && !w.played_twice && !w.order_bad && w.maxspan <= CMAXBUF,
              "a %d ms stall of the link: %d skips, %d of %d played, %d twice, %d out of order, span %d", st, w.skipped, w.played_n, all,
              w.played_twice, w.order_bad, w.maxspan);
    }
    /* the held frames go in order as the playout moves on; no room: dropped and counted */
    static struct la_guard g; memset(&g, 0, sizeof g); int16_t pcm[LA_FRAME] = { 0 }; uint32_t at; int32_t sh;
    int given = 0, held = 0;
    /* (LA_HOLD: more than LIVE_LOSS_MS of frames, so a stall the session rides out loses nothing to it) */
    CHECK(LA_HOLD * 20 > LIVE_LOSS_MS + LA_SPAN * 20, "LA_HOLD (%d frames) holds a stall of LIVE_LOSS_MS (%d ms)", LA_HOLD, LIVE_LOSS_MS);
    enum { BURST = LA_HOLD + 100 };
    for (uint32_t q = 0; q < BURST; q++) { at = q; int r = la_guard_put(&g, &at, 1, 0, 0, pcm, &sh); given += r > 0; held += r == 0; }
    CHECK(given == LA_SPAN + 1 && held == LA_HOLD && g.dropped == BURST - LA_SPAN - 1 - LA_HOLD, "a burst of %d: %d on, %d held, %u dropped", BURST, given, held, g.dropped);
    CHECK(la_guard_pop(&g, 0, &at, pcm, &sh) == 0 && la_guard_pop(&g, 1, &at, pcm, &sh) == 1 && at == LA_SPAN + 1 && la_guard_pop(&g, 1, &at, pcm, &sh) == 0,
          "held frames go one by one as the playout moves on");
    /* the playout played all it was given and waits, and what is held lies past its reach (a gap behind a burst):
     * brought within it, never left waiting for good */
    unsigned played = LA_SPAN + 2;                     /* (0..12 played: it waits for 13; 13.. held) */
    CHECK(la_guard_pop(&g, played, &at, pcm, &sh) == 1 && at == LA_SPAN + 2, "a held frame in reach goes (%u)", at);
    memset(&g, 0, sizeof g);
    for (uint32_t q = 0; q < 12; q++) { at = q; la_guard_put(&g, &at, 1, 0, 0, pcm, &sh); }
    for (uint32_t q = 40; q < 50; q++) { at = q; la_guard_put(&g, &at, 1, 0, 0, pcm, &sh); }    /* held (a gap 12..39) */
    CHECK(g.n == 10 && la_guard_pop(&g, 5, &at, pcm, &sh) == 0, "held past reach while frames wait");
    CHECK(la_guard_pop(&g, 12, &at, pcm, &sh) == 1 && sh == -(40 - 12 - LA_GAP_KEEP) && at == 12 + LA_GAP_KEEP && g.closed == (uint32_t)(40 - 12 - LA_GAP_KEEP),
          "all played, the gap closed at the pop, the rest moved with it (%u, shift %d)", at, sh);
    CHECK(la_guard_pop(&g, 12, &at, pcm, &sh) == 1 && at == 12 + LA_GAP_KEEP + 1 && !sh, "and the next held one follows");
    /* a FILL frame that would wait is left out, the next frame taking its number; one in reach goes as any */
    memset(&g, 0, sizeof g);
    for (uint32_t q = 0; q < 12; q++) { at = q; la_guard_put(&g, &at, 1, 1, 0, pcm, &sh); }
    at = 12; CHECK(la_guard_put(&g, &at, 1, 1, 0, pcm, &sh) == 2 && sh == -1 && g.left == 1 && !g.n, "a FILL frame past reach: left out (%d)", sh);
    at = 12; CHECK(la_guard_put(&g, &at, 1, 0, 0, pcm, &sh) == 0 && g.n == 1, "a frame of words past reach: held");
    /* a number that came before is not handed on again; one that crossed its neighbour is; and all of it across the
     * numbers' wrap (2^32: 2.7 years of a session, and nothing here may depend on it not happening) */
    for (int round = 0; round < 2; round++) {
        uint32_t base = round ? 0xfffffff8u : 1000; unsigned pl = 0; int on = 0, again = 0;
        memset(&g, 0, sizeof g);
        static const int order[] = { 0, 1, 2, 4, 3, 3, 5, 6, 2, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 };
        for (unsigned i = 0; i < sizeof order / sizeof *order; i++) {
            at = base + (uint32_t)order[i];
            int r = la_guard_put(&g, &at, order[i] != 3 && order[i] != 2, 0, pl, pcm, &sh);
            on += r == 1; again += r == -1;
            if (i >= 4) pl++;                                  /* (the playout moves on) */
        }
        CHECK(on == 17 && again == 2 && g.twice == 2 && !g.n && g.hi == base + 16, "%s: 17 numbers on once each, 2 duplicates not (%d, %d, hi %u)",
              round ? "across the wrap" : "in order and crossed", on, again, g.hi);
    }
}

int main(void)
{
    test_ring(); test_continuity(); test_bounds(); test_suppressor(); test_down(); test_clocks(); test_guard();
    if (fails) { fprintf(stderr, "live_test: %d failures\n", fails); return 1; }
    printf("live_test: the ring, one signal from the backlog to the end (300 runs), bounds, the suppressor, ducking, the two clocks, the playout's guard: ok\n");
    return 0;
}
