/* hassmic Live's audio test, the runner (live_diag.h; docs/live-page.md "The audio test").
 *
 * One test at a time, on the settings page's word (live_web.c), in a thread of its own.  It takes Live's claim
 * (call.c, LIVE_CALL) as a session does, so Drop In, a plugin's call and the bridge's START are refused busy while it
 * runs, and for each microphone path in turn
 *   - starts call.c's media as a session's ACCEPT does (call_begin, CALL_CODEC_PCM): the playout opens the Voip stream,
 *     which puts the front end in call mode; live_volume (live.c) is on meanwhile, so main.c's mix_apply plays it at
 *     the assistant's volume, as Live's audio;
 *   - hands the test sound to the playout a frame every 20 ms (call_rx), as a session's SPK frames come;
 *   - records what the path delivers as a session's MIC would get it: the assistant's microphone from the capture
 *     thread (live_capture hands every block over), the call microphone from call.c's call microphone thread, which
 *     sends its frames through call.c's gate to the send() of this media, as it does to live.c's in a session;
 *   - ends the media, and measures (live_diag_an.c).
 * The claim is let go at the end, by whatever ends it.  What ends it early: a wake word (live_trigger), the action
 * button (live_button), a "stop" (live_hangup), the page's Stop, a mute, Live switched off, the assistant starting or
 * the Echo playing a sound of its own (each would be in what is measured).  None of these waits for the thread: they
 * end the media and let the claim go under core_lock (live_diag_end_locked), and the thread finds it gone.
 *
 * Locks: core_lock > dg (the test's state) > call.c's ml.  The taps take dg only (the capture thread, call.c's call
 * microphone thread under its tx_mu); call_far_level (ml) is read before dg.  Nothing here is kept but in memory.
 *
 * Tests: HASSMIC_LIVE_DIAG_ECHO="<ms>:<dB>[,<ms>:<dB>]" (the PC has no room between its speaker and its microphone):
 * each path's taps add the test sound to what they record, that many ms after it was handed to the playout and that
 * many dB under it, the assistant's first, the call's second (on the call path after call.c's gate, which on an Echo
 * comes after the echo).  HASSMIC_LIVE_DIAG_TIMES="<lead ms>:<call mic wait ms>:<between ms>" */
#define _GNU_SOURCE
#include "live_diag.h"
#include "live.h"
#include "audio.h"
#include "call.h"
#include "core.h"
#include "settings.h"
#include "wake.h"
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define PREBUF        4                 /* call.c PREBUF: frames the playout waits for before it plays */
#define TAIL_FRAMES   (LD_TAIL_MS / 20)
#define REC_SAMPLES   (LD_RATE * (LD_SPAN_MS + 1500) / 1000)
#define REC_BLOCKS    1024
enum { P_ASSISTANT, P_CALL, P_N };
static const char *const path_names[P_N] = { "assistant", "call" };
enum { T_IDLE, T_RUNNING, T_DONE, T_STOPPED, T_FAILED };
static const char *const state_names[] = { "idle", "running", "done", "stopped", "failed" };
static const char *const verdict_names[] = { "none", "good", "usable", "poor" };

/* silence before each part's T0 (the Voip stream open, call mode on, the jitter buffer at its depth); how long the
 * call microphone may take to deliver (call.c waits up to 1.5 s for call mode, athena's callmic_open up to 3 s for
 * its recorders); between the parts (the Voip stream closed, call mode off and on again).  HASSMIC_LIVE_DIAG_TIMES */
static int lead_ms = 300, hfp_wait_ms = 5000, between_ms = 500;

static const struct live_core *_Atomic core;
static pthread_mutex_t dg = PTHREAD_MUTEX_INITIALIZER;
static atomic_int media_on, callmic_want = -1;
static struct {
    int state, own, media, phase;       /* own: the claim is the test's (core_lock and dg); media: call.c's, -1; phase:
                                           the path the taps record, -1 none */
    long long t0, start;                /* the part's T0 (us, 0 before it) and the part's start (us) */
    unsigned pre;                       /* frames the path delivered before T0 */
    uint64_t seen;                      /* samples the taps saw in this part, before and after T0 */
    double offs[32]; unsigned noffs;    /* the last blocks' arrivals (ms after the part's start, less the samples so far):
                                           the stream's clock for the PC's stand-in echo, as ld_retime's, kept local (the
                                           PC's capture runs a little slower than real time) */
    uint64_t cap_end; float hfp_at;     /* the capture's clock at the last block; the call microphone's last frame (ms) */
    long long cap_last;                 /* us: the assistant's capture's last block in this part (from its start) */
    int first_ms[P_N], cap_gap_ms[P_N]; /* each part: its path's first frame after the part's start, -1 none; the longest
                                           the assistant's capture stood still meanwhile (athena's one recorder switching
                                           for the call microphone: 3.1 s, 2026-11-28: what a session would miss) */
    char why[160];                      /* stopped or failed: why */
    long long started, ended;           /* ms */
    int parts, part, volume, recommend;
    int done[P_N], voip[P_N]; char note[P_N][120];     /* voip: the Voip stream played (call.c had its level), -1 not known */
    struct ld_result res[P_N];
    struct call_stats spk[P_N]; unsigned fed[P_N];
    struct ld_rec rec;
    int16_t *sound;
    int echo_n; float echo_ms[P_N], echo_g[P_N];
} d = { .media = -1, .phase = -1, .recommend = -1 };

static long long mono_us(void)
{
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

void live_diag_init(const struct live_core *c)
{
    const char *e = getenv("HASSMIC_LIVE_DIAG_ECHO");
    if (e) {
        for (int i = 0; i < P_N && e && *e; i++) {
            float ms, dbv;
            if (sscanf(e, "%f:%f", &ms, &dbv) != 2) break;
            d.echo_ms[i] = ms; d.echo_g[i] = powf(10, dbv / 20); d.echo_n = i + 1;
            e = strchr(e, ','); if (e) e++;
        }
    }
    if ((e = getenv("HASSMIC_LIVE_DIAG_TIMES"))) sscanf(e, "%d:%d:%d", &lead_ms, &hfp_wait_ms, &between_ms);
    atomic_store(&core, c);
}

int live_diag_media(void) { return atomic_load(&media_on); }
int live_diag_callmic(void) { return atomic_load(&callmic_want); }

/* lock held: as live.c's assistant_volume (what WAKE tells a bridge, main.c kind_now(VOL_ASSISTANT)) */
int live_diag_volume(void)
{
    if (!core_separate_volumes(-1)) return core_volume();
    if (!core_kind_linked(VOL_ASSISTANT, -1)) return core_kind_volume(VOL_ASSISTANT, -1);
    int v = core_volume() + core_kind_offset(VOL_ASSISTANT);
    return v < 0 ? 0 : v > 100 ? 100 : v;
}

/* ---------------------------------------------------------------- the taps */

/* what PHASE's path delivered: N samples that came now; dg not held */
static void tap(int phase, const int16_t *pcm, size_t n, int own, int capture)
{
    float far = call_far_level();       /* (ml: before dg, the order's) */
    long long now = mono_us();
    uint64_t clk = capture ? wake_fed() : 0;
    pthread_mutex_lock(&dg);
    if (d.phase != phase || !n) { pthread_mutex_unlock(&dg); return; }
    double since = (now - d.start) / 1000.0;
    if (d.first_ms[phase] < 0) d.first_ms[phase] = (int)since;
    d.seen += n;
    d.offs[d.noffs++ % 32] = since - (double)d.seen * 1000.0 / LD_RATE;
    double min_off = 1e9;
    for (unsigned i = 0; i < 32 && i < d.noffs; i++) if (d.offs[i] < min_off) min_off = d.offs[i];
    if (!d.t0) { d.pre += (unsigned)(n / LD_FRAME ? n / LD_FRAME : 1); pthread_mutex_unlock(&dg); return; }
    double t = (now - d.t0) / 1000.0;
    if (t > LD_SPAN_MS + 300) { pthread_mutex_unlock(&dg); return; }
    /* breaks in what came: the capture's clock jumped (samples lost before the wake word engine got them), the call
     * microphone stalled (call.c: micHfp silent, the assistant's filling in) */
    if (capture) { if (d.cap_end && clk - n != d.cap_end) d.rec.gaps++; d.cap_end = clk; }
    else { if (d.hfp_at > 0 && t - d.hfp_at > 120) d.rec.gaps++; d.hfp_at = (float)t; }
    int16_t buf[1024];
    for (size_t j0 = 0; j0 < n; j0 += sizeof buf / sizeof *buf) {
        size_t k = n - j0 < sizeof buf / sizeof *buf ? n - j0 : sizeof buf / sizeof *buf;
        memcpy(buf, pcm + j0, k * sizeof *buf);
        if (phase < d.echo_n && d.sound) {
            /* the PC's stand-in room: each sample at the stream's own time (the promptest arrival so far plus the
             * samples since: the call microphone's frames come in bursts), the sound as it was that long before */
            double first = min_off + (double)(d.seen - n + j0) * 1000.0 / LD_RATE - (d.t0 - d.start) / 1000.0;
            for (size_t j = 0; j < k; j++) {
                long r = lround((first + (double)j * 1000.0 / LD_RATE - d.echo_ms[phase]) * LD_RATE / 1000);
                if (r < 0 || r >= LD_SAMPLES) continue;
                float v = buf[j] + d.sound[r] * d.echo_g[phase];
                buf[j] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : lrintf(v));
            }
        }
        ld_rec_put(&d.rec, buf, (uint32_t)k, (float)(t - (double)(n - j0 - k) * 1000.0 / LD_RATE), far, own);
    }
    pthread_mutex_unlock(&dg);
}

/* the assistant's capture's longest stand-still in the part that runs (dg held) */
static void cap_gap_note(long long now)
{
    if (d.phase < 0 || !d.cap_last) return;
    int g = (int)((now - d.cap_last) / 1000);
    if (g > d.cap_gap_ms[d.phase]) d.cap_gap_ms[d.phase] = g;
}

void live_diag_capture(const int16_t *pcm, size_t n)
{
    if (atomic_load(&callmic_want) < 0) return;
    long long now = mono_us();
    pthread_mutex_lock(&dg); cap_gap_note(now); if (d.phase >= 0) d.cap_last = now; pthread_mutex_unlock(&dg);
    if (atomic_load(&callmic_want) != 0) return;            /* (the assistant's part only: -1 none, 1 the call's) */
    tap(P_ASSISTANT, pcm, n, core_own_sound(), 1);
}

/* call.c's send() for the test's media: the call microphone's frames after call.c's gate (callmic_thread, tx_mu held) */
static void diag_send(const uint8_t *frame, size_t len, uint32_t seq, void *arg)
{
    (void)seq; (void)arg;
    if (len != LD_FRAME * 2 || core_muted()) return;
    int16_t f[LD_FRAME]; memcpy(f, frame, sizeof f);
    tap(P_CALL, f, LD_FRAME, core_own_sound(), 0);
}

/* ---------------------------------------------------------------- the end */

int live_diag_end_locked(const char *why)
{
    pthread_mutex_lock(&dg);
    if (!d.own) { pthread_mutex_unlock(&dg); return 0; }
    int media = d.media;
    d.own = 0; d.media = -1; d.phase = -1;
    if (why && !d.why[0]) snprintf(d.why, sizeof d.why, "%s", why);
    pthread_mutex_unlock(&dg);
    atomic_store(&callmic_want, -1);
    if (media >= 0) call_end(media);
    if (atomic_exchange(&media_on, 0) && core) core->mix_apply();
    call_release(LIVE_CALL);
    if (why) fprintf(stderr, "live: audio test stopped: %s\n", why);
    return 1;
}

int live_diag_cancel(void)
{
    pthread_mutex_lock(&core_lock);
    int r = live_diag_end_locked("stopped on the settings page");
    pthread_mutex_unlock(&core_lock);
    return r;
}

/* ---------------------------------------------------------------- the run */

static int still(void) { pthread_mutex_lock(&dg); int r = d.own; pthread_mutex_unlock(&dg); return r; }
static void stop_by(const char *why) { pthread_mutex_lock(&core_lock); live_diag_end_locked(why); pthread_mutex_unlock(&core_lock); }

/* each frame: what would be in the measurement and must end it (the core's lock only if it is free right now: a slow
 * write may hold it, and the frames must keep their time) */
static const char *disturbed(void)
{
    if (core_muted()) return "the microphones were muted";
    if (!live_setting_get("live")) return "Live was switched off";
    if (core_own_sound()) return "the Echo played a sound of its own (a timer, an announcement)";
    if (!pthread_mutex_trylock(&core_lock)) {
        int busy = core_state() != IDLE;
        pthread_mutex_unlock(&core_lock);
        if (busy) return "the assistant started";
    }
    return NULL;
}

static void sleep_until(long long us)
{
    struct timespec t = { (time_t)(us / 1000000), (long)(us % 1000000) * 1000 };
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &t, NULL) == EINTR) {}
}

static const int16_t silence[LD_FRAME];

/* one path: 0 measured (or nothing delivered, said in its note), -1 ended early */
static int part(int p)
{
    uint32_t seq = 0; const char *why; float far = -100;
    pthread_mutex_lock(&core_lock);
    pthread_mutex_lock(&dg);
    int mine = d.own;
    if (mine) {
        ld_rec_clear(&d.rec); d.t0 = 0; d.pre = 0; d.seen = 0; d.noffs = 0; d.cap_end = 0; d.hfp_at = 0;
        d.start = d.cap_last = mono_us(); d.phase = p; d.part = p; d.first_ms[p] = -1; d.cap_gap_ms[p] = 0;
    }
    pthread_mutex_unlock(&dg);
    if (!mine) { pthread_mutex_unlock(&core_lock); return -1; }
    atomic_store(&callmic_want, p == P_CALL);              /* before call_begin: call.c's call microphone thread asks at once */
    int media = call_begin(LIVE_CALL, CALL_CODEC_PCM, diag_send, NULL);
    pthread_mutex_lock(&dg); d.media = media; pthread_mutex_unlock(&dg);
    if (media >= 0) { atomic_store(&media_on, 1); core->mix_apply(); }
    pthread_mutex_unlock(&core_lock);
    if (media < 0) { stop_by("call.c gave no media"); return -1; }
    fprintf(stderr, "live: audio test: the %s microphone\n", p == P_CALL ? "call" : "assistant's");
    /* the lead: the playout's buffer filled at once, then a frame every 20 ms; the call microphone's first frames */
    long long t = mono_us(), wait_until = t + (long long)(p == P_CALL ? hfp_wait_ms : lead_ms) * 1000, ready = 0;
    for (int i = 0; i < PREBUF; i++) call_rx(media, seq++, (const uint8_t *)silence, sizeof silence);
    for (;;) {
        t += 20000; sleep_until(t);
        if (!still()) return -1;
        if ((why = disturbed())) { stop_by(why); return -1; }
        call_rx(media, seq++, (const uint8_t *)silence, sizeof silence);
        pthread_mutex_lock(&dg); unsigned pre = d.pre; pthread_mutex_unlock(&dg);
        if (p == P_ASSISTANT && t >= wait_until) break;
        if (p == P_CALL && pre >= 3 && !ready) ready = t + (long long)lead_ms * 1000;
        if (ready && t >= ready) break;
        if (p == P_CALL && !ready && t >= wait_until) break;
    }
    if (p == P_CALL && !ready) {
        pthread_mutex_lock(&dg); snprintf(d.note[p], sizeof d.note[p], "%s", "the call microphone delivered nothing: a session falls back to the assistant's"); pthread_mutex_unlock(&dg);
        fprintf(stderr, "live: audio test: the call microphone delivered nothing in %d ms\n", hfp_wait_ms);
    } else {
        /* the schedule: frame i at T0 + 20 i ms, the sound's frames, then silence while the recording goes on */
        long long t0 = t + 20000;
        pthread_mutex_lock(&dg); d.t0 = t0; pthread_mutex_unlock(&dg);
        for (int i = 0; i < LD_FRAMES + TAIL_FRAMES; i++) {
            sleep_until(t0 + (long long)i * 20000);
            if (!still()) return -1;
            if ((why = disturbed())) { stop_by(why); return -1; }
            call_rx(media, seq++, (const uint8_t *)(i < LD_FRAMES ? d.sound + i * LD_FRAME : silence), LD_FRAME * 2);
            /* the playout's own level of what it wrote (call.c far_db): only what an open Voip stream played has one */
            float f = call_far_level(); if (f > far) far = f;
        }
        sleep_until(t0 + (long long)(LD_FRAMES + TAIL_FRAMES) * 20000);
    }
    struct call_stats cs; call_stats(&cs);
    pthread_mutex_lock(&core_lock);
    pthread_mutex_lock(&dg);
    mine = d.own && d.media == media;
    if (mine) cap_gap_note(mono_us());              /* (a capture that still stands still now) */
    if (mine) { d.media = -1; d.phase = -1; d.spk[p] = cs; d.fed[p] = seq; d.voip[p] = d.t0 ? far > -100 : -1; }
    pthread_mutex_unlock(&dg);
    if (mine) {
        atomic_store(&callmic_want, -1);
        call_end(media);
        if (atomic_exchange(&media_on, 0)) core->mix_apply();
    }
    pthread_mutex_unlock(&core_lock);
    if (!mine) return -1;
    /* measured outside every lock: the taps record nothing now (phase -1), and the page reads a part only once done */
    struct ld_result res; memset(&res, 0, sizeof res); const char *note = NULL;
    if (d.t0) {
        ld_retime(&d.rec);
        ld_analyse(&d.rec, d.sound, p == P_CALL, settings_mic_level(), p == P_CALL ? callmic_echo_cap() : 0, &res);
        if (!res.ran) note = p == P_CALL ? "too little came from the call microphone to measure" : "too little came from the microphone to measure";
        if (far <= -100) note = "the Voip stream did not play (call.c could not open it): nothing of Live's would be heard";
    }
    pthread_mutex_lock(&dg);
    d.res[p] = res; if (note) snprintf(d.note[p], sizeof d.note[p], "%s", note);
    d.done[p] = 1;
    pthread_mutex_unlock(&dg);
    return 0;
}

static void stage_text(char *o, size_t cap, const struct ld_stage *s)
{
    if (!s->ok) { snprintf(o, cap, "-"); return; }
    snprintf(o, cap, "floor %.1f, echo %.1f (%.1f over the floor, %s%.1f under what was sent)", s->floor_db, s->echo_db, s->left_db, s->at_least ? "at least " : "", s->removed_db);
}

static void *run(void *arg)
{
    (void)arg;
    int ended = 0;
    for (int p = 0; p < d.parts && !ended; p++) {
        if (p) {                                        /* the Voip stream closed, call mode off, before the next */
            long long t = mono_us() + (long long)between_ms * 1000;
            while (mono_us() < t && still()) usleep(20000);
            if (!still()) { ended = 1; break; }
        }
        ended = part(p) < 0;
    }
    pthread_mutex_lock(&core_lock);
    live_diag_end_locked(NULL);
    pthread_mutex_unlock(&core_lock);
    /* what it found: one line (levels and delays only, nothing said in the room) */
    char line[1400]; size_t n = 0;
    pthread_mutex_lock(&dg);
    d.recommend = d.done[P_ASSISTANT] ? ld_recommend(&d.res[P_ASSISTANT], d.parts > 1 && d.done[P_CALL] ? &d.res[P_CALL] : NULL) : -1;
    d.state = ended ? T_STOPPED : T_DONE;
    d.ended = mono_us() / 1000;
    n += (size_t)snprintf(line + n, sizeof line - n, "live: audio test %s at volume %d", ended ? "stopped" : "done", d.volume);
    for (int p = 0; p < d.parts && n < sizeof line; p++) {
        const struct ld_result *r = &d.res[p]; char a[200], b[200];
        if (!d.done[p]) continue;
        /* the call microphone's start, and what the assistant's lost meanwhile: a session's first seconds after ACCEPT */
        if (p == P_CALL && n < sizeof line) {
            if (d.first_ms[p] >= 0) n += (size_t)snprintf(line + n, sizeof line - n, "; call: first frame after %d ms", d.first_ms[p]);
            else n += (size_t)snprintf(line + n, sizeof line - n, "; call: no frame");
            if (n < sizeof line) n += (size_t)snprintf(line + n, sizeof line - n, ", the assistant's microphone stood still %d ms at most meanwhile", d.cap_gap_ms[p]);
        }
        if (n >= sizeof line) break;
        if (!r->ran) { n += (size_t)snprintf(line + n, sizeof line - n, "; %s: %s", path_names[p], d.note[p]); continue; }
        stage_text(a, sizeof a, &r->path); stage_text(b, sizeof b, &r->bridge);
        n += (size_t)snprintf(line + n, sizeof line - n, "; %s: sent %.1f dBFS, %s, delay %s%.0f ms, %s; after Live's chain %s; frames %u of %u, gaps %u",
                              path_names[p], r->sent_db, a, r->delay_ok ? "" : "not measurable, ", r->delay_ms, verdict_names[r->verdict], b, r->frames, r->expected, r->gaps);
    }
    if (n < sizeof line && d.recommend >= 0) snprintf(line + n, sizeof line - n, "; recommends the %s microphone", d.recommend ? "call" : "assistant's");
    free(d.sound); d.sound = NULL; ld_rec_free(&d.rec);
    pthread_mutex_unlock(&dg);
    fprintf(stderr, "%s\n", line);
    return NULL;
}

int live_diag_begin(char *why, size_t cap)
{
    const char *no = NULL;
    if (!core) { snprintf(why, cap, "Live has not started"); return -1; }
    int16_t *sound = malloc(sizeof *sound * LD_SAMPLES);
    struct ld_rec rec;
    if (!sound || ld_rec_init(&rec, REC_SAMPLES, REC_BLOCKS)) { free(sound); snprintf(why, cap, "no memory for it"); return -1; }
    ld_sound(sound);
    pthread_mutex_lock(&core_lock);
    pthread_mutex_lock(&dg); int running = d.state == T_RUNNING; pthread_mutex_unlock(&dg);
    int vol = live_diag_volume();
    if (running) no = "a test runs";
    else if (!live_setting_get("live")) no = "Live is off: switch it on first";
    else if (!core_local_wake) no = "the wake word is Home Assistant's here (-w remote): Live does not run on this Echo";
    else if (call_claimed() != CALL_NOBODY) no = "a call or a Live session has the Echo";
    else if (core_muted()) no = "the microphones are off";
    else if (core_dnd(-1)) no = "do not disturb is on";
    else if (core_timers_ringing(NULL, 0)) no = "a timer rings";
    else if (core_state() != IDLE) no = "the assistant is busy";
    else if (core_own_sound()) no = "the Echo plays something";
    else if (vol <= 0) no = "the assistant's volume is 0: nothing would play";
    else if (call_claim(LIVE_CALL)) no = "a call has the Echo";
    if (no) {
        pthread_mutex_unlock(&core_lock);
        free(sound); ld_rec_free(&rec);
        snprintf(why, cap, "%s", no);
        return -1;
    }
    pthread_mutex_lock(&dg);
    free(d.sound); ld_rec_free(&d.rec);
    for (int i = 0; i < P_N; i++) { d.first_ms[i] = -1; d.cap_gap_ms[i] = 0; }
    memset(d.res, 0, sizeof d.res); memset(d.done, 0, sizeof d.done); memset(d.note, 0, sizeof d.note); memset(d.spk, 0, sizeof d.spk); memset(d.fed, 0, sizeof d.fed); d.voip[0] = d.voip[1] = -1;
    d.sound = sound; d.rec = rec; d.why[0] = 0; d.recommend = -1; d.part = 0;
    d.parts = callmic_present() ? 2 : 1; d.volume = vol;
    d.own = 1; d.media = -1; d.phase = -1; d.state = T_RUNNING; d.started = mono_us() / 1000; d.ended = 0;
    pthread_mutex_unlock(&dg);
    pthread_t th;
    if (pthread_create(&th, NULL, run, NULL)) {
        live_diag_end_locked(NULL);
        pthread_mutex_lock(&dg); d.state = T_FAILED; snprintf(d.why, sizeof d.why, "no thread for it"); pthread_mutex_unlock(&dg);
        pthread_mutex_unlock(&core_lock);
        snprintf(why, cap, "no thread for it");
        return -1;
    }
    pthread_detach(th);
    pthread_mutex_unlock(&core_lock);
    fprintf(stderr, "live: audio test started at volume %d (%s)\n", vol, d.parts > 1 ? "the assistant's microphone, then the call microphone" : "the assistant's microphone: no call microphone here");
    return 0;
}

/* ---------------------------------------------------------------- the page */

static size_t stage_json(char *o, size_t cap, const struct ld_stage *s)
{
    if (!s->ok) return (size_t)snprintf(o, cap, "null");
    return (size_t)snprintf(o, cap, "{\"floor_db\":%.1f,\"echo_db\":%.1f,\"first_db\":%.1f,\"left_db\":%.1f,\"removed_db\":%.1f,\"at_least\":%s}",
                            s->floor_db, s->echo_db, s->first_db, s->left_db, s->removed_db, s->at_least ? "true" : "false");
}

#define APP(...) do { if (n < cap) { int k_ = snprintf(o + n, cap - n, __VA_ARGS__); n = k_ < 0 ? n : n + (size_t)k_ < cap ? n + (size_t)k_ : cap - 1; } } while (0)

size_t live_diag_json(char *o, size_t cap)
{
    size_t n = 0; long long now = mono_us() / 1000;
    if (!cap) return 0;
    o[0] = 0;
    pthread_mutex_lock(&dg);
    /* the run's length as planned: each part's lead, the schedule and the tail, the waits between */
    long long total = (long long)d.parts * (lead_ms + LD_SPAN_MS + 100) + (d.parts > 1 ? between_ms + 1000 : 0);
    APP("{\"state\":\"%s\",\"why\":\"%s\",\"parts\":%d,\"part\":\"%s\",\"volume\":%d,\"elapsed_ms\":%lld,\"total_ms\":%lld,\"ago_s\":%lld,"
        "\"thresholds\":{\"good\":%.0f,\"usable\":%.0f,\"noisy\":%.0f,\"provisional\":true},\"recommend\":%s%s%s,\"paths\":[",
        state_names[d.state], d.why, d.parts, d.state == T_RUNNING ? path_names[d.part] : "", d.volume,
        d.started ? (d.ended ? d.ended : now) - d.started : 0, total, d.ended ? (now - d.ended) / 1000 : -1,
        LD_GOOD_DB, LD_USABLE_DB, LD_NOISY_DB,
        d.recommend < 0 ? "" : "\"", d.recommend < 0 ? "null" : path_names[d.recommend], d.recommend < 0 ? "" : "\"");
    for (int p = 0, k = 0; p < d.parts && d.state != T_IDLE; p++) {
        const struct ld_result *r = &d.res[p];
        if (!d.done[p]) continue;
        APP("%s{\"path\":\"%s\",\"ran\":%s,\"note\":\"%s\",\"voip\":%s,\"sent_db\":%.1f,\"delay_ok\":%s,\"delay_ms\":%.0f,\"delay_r\":%.2f,"
            "\"frames\":%u,\"expected\":%u,\"gaps\":%u,\"verdict\":\"%s\",\"noisy\":%s,\"first_ms\":%d,\"capture_still_ms\":%d,\"spk\":{\"fed\":%u,\"played\":%u,\"lost\":%u,\"late\":%u},\"path_stage\":",
            k++ ? "," : "", path_names[p], r->ran ? "true" : "false", d.note[p], d.voip[p] < 0 ? "null" : d.voip[p] ? "true" : "false", r->sent_db,
            r->delay_ok ? "true" : "false", r->delay_ms, r->delay_r, r->frames, r->expected, r->gaps, verdict_names[r->verdict], r->noisy ? "true" : "false",
            d.first_ms[p], d.cap_gap_ms[p], d.fed[p], d.spk[p].played, d.spk[p].lost, d.spk[p].late);
        if (n < cap) n += stage_json(o + n, cap - n, &r->path);
        APP(",\"bridge_stage\":");
        if (n < cap) n += stage_json(o + n, cap - n, &r->bridge);
        APP("}");
        if (n >= cap) n = cap - 1;
    }
    APP("]}");
    pthread_mutex_unlock(&dg);
    return n;
}
