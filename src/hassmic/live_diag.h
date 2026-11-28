/* hassmic Live's audio test on the Echo (docs/live-page.md "The audio test"): before a real session costs anything,
 * whether Live's audio path works on this Echo.  A short test "call" under Live's claim (call.c, LIVE_CALL): a known
 * sound handed to call.c's playout on the Voip stream at the assistant's volume, as a session's SPK frames are, and
 * what the session's microphone path delivers meanwhile, the assistant's microphone and then the call microphone (as
 * live_microphone picks them), each through the same chain a session's frames take.  No bridge, no model, nothing
 * leaves the Echo; the results are kept in memory only.
 *
 * Two parts.  live_diag.c runs it (a thread, the taps, the claim); live_diag_an.c is the sound and the measurement,
 * no threads, no locks, no I/O, so that `make unit-live_diag` drives it alone (tests/unit/live_diag_test.c). */
#ifndef LIVE_DIAG_H
#define LIVE_DIAG_H
#include <stddef.h>
#include <stdint.h>

struct live_core;

/* ---------------------------------------------------------------- the runner (live_diag.c) */

/* live.c's hooks into it (each one line there, docs/live-page.md lists them) */
void live_diag_init(const struct live_core *core);     /* live_start: main.c's functions (mix_apply) */
void live_diag_capture(const int16_t *pcm, size_t n);   /* live_capture: every micAsr block, the capture thread */
int  live_diag_end_locked(const char *why);             /* core_lock held: the test ends now (a wake word, the button,
                                                           a "stop"); 1 if one ran.  Never waits for the test's thread */
int  live_diag_media(void);                             /* the Voip stream carries the test's sound (live_volume) */
int  live_diag_callmic(void);                           /* -1 no test media; 0: no call microphone for it, 1: one (live_callmic_off) */

/* The settings page (live_web.c), no lock held.  live_diag_begin: the test starts (0), or why not (-1, WHY: plain
 * words for the page).  live_diag_cancel: 1 if one ran.  live_diag_json: where it stands and what the last one found */
int    live_diag_begin(char *why, size_t cap);
int    live_diag_cancel(void);
size_t live_diag_json(char *out, size_t cap);
int    live_diag_volume(void);                          /* core_lock held: the assistant's volume, which the test plays at */

/* ---------------------------------------------------------------- the sound and the measurement (live_diag_an.c) */

#define LD_RATE      16000
#define LD_FRAME     320                /* 20 ms: a session's SPK and MIC frame */
#define LD_BIN_MS    10                 /* the envelopes' step */
#define LD_BIN       (LD_RATE * LD_BIN_MS / 1000)
/* The schedule of one microphone's part, from the first frame of it handed to the playout (T0, frame i at 20 i ms):
 * silence (the room), the sound, silence again (the echo's tail), and then the recording goes on while silence plays,
 * for the echo of the sound's last frames.  Before T0 the playout already plays silence (live_diag.c's lead): the
 * Voip stream is open, the front end in call mode, call.c's jitter buffer at its depth */
#define LD_QUIET_MS  1000
#define LD_SOUND_MS  3000
#define LD_AFTER_MS  1000
#define LD_TAIL_MS   600
#define LD_FRAMES    ((LD_QUIET_MS + LD_SOUND_MS + LD_AFTER_MS) / 20)          /* 250 */
#define LD_SAMPLES   (LD_FRAMES * LD_FRAME)
#define LD_SPAN_MS   (LD_QUIET_MS + LD_SOUND_MS + LD_AFTER_MS + LD_TAIL_MS)    /* what is recorded */
#define LD_BINS      (LD_SPAN_MS / LD_BIN_MS)
#define LD_LEVEL_DB  -20.0f             /* the sound's level while it is on (RMS, dBFS): a model's speech */
#define LD_SLOT_MS   100                /* on or off per slot (a maximal-length sequence): one peak to time the echo by */
#define LD_LAG_MS    800                /* the longest echo delay looked for */

/* The test sound, LD_SAMPLES of it, the same every time: speech-shaped noise (most of it under 1 kHz, some above),
 * in 100 ms slots on or off, 10 ms ramps */
void ld_sound(int16_t *out);

/* What a microphone path delivered: samples [at, at + n) came at t_ms (ms after T0: the block's last sample), with what
 * call.c says plays then (far, dBFS) and whether a sound of the Echo's own played (own) */
struct ld_blk { uint32_t at, n; float t_ms, far; uint8_t own; };
struct ld_rec { int16_t *s; uint32_t n, cap; struct ld_blk *b; uint32_t nb, bcap; uint32_t gaps; };
int  ld_rec_init(struct ld_rec *r, uint32_t samples, uint32_t blocks);   /* 0, -1 no memory */
void ld_rec_free(struct ld_rec *r);
void ld_rec_clear(struct ld_rec *r);
int  ld_rec_put(struct ld_rec *r, const int16_t *s, uint32_t n, float t_ms, float far, int own);   /* 0, -1 full */
/* Each block's time from the stream's own clock: a block comes after its last sample was taken, sooner or later
 * (blocks of a capture thread that was held come in a burst), so each one's samples are put at the promptest arrival
 * of the blocks within half a second of it plus their count.  Lost samples shift that for good, and half a second
 * after a loss the blocks go by the new one */
void ld_retime(struct ld_rec *r);

/* One stage of a path: the room (median of 10 ms bins in the first silence), the echo while the sound was on (its
 * fully-on slots, where the echo of each arrives: at the delay found, else at the delay where it is loudest), the same
 * over the sound's first second (the echo canceller converging), how far the echo stands over the room, and how much
 * under what was sent it is (the room's share taken out; at_least: the echo is lost in the room, so at least that) */
struct ld_stage { int ok; float floor_db, echo_db, first_db, left_db, removed_db; int at_least; };
enum { LD_V_NONE, LD_V_GOOD, LD_V_USABLE, LD_V_POOR };
struct ld_result {
    int ran;                            /* the path delivered audio for the measurement */
    unsigned frames, expected;          /* 20 ms frames recorded, and how many the span has */
    unsigned gaps;                      /* breaks in what came (the capture lost samples; micHfp stalled) */
    float sent_db;                      /* the sound's level while on, as handed to the playout */
    int delay_ok; float delay_ms, delay_r;      /* the echo's delay by correlation of the envelopes, and how sure */
    struct ld_stage path, bridge;       /* as the path delivered it; after Live's own chain (la_up): what a bridge gets */
    int verdict, noisy;                 /* LD_V_*; the room was too loud for the numbers to say much */
};
/* SOUND: what was handed to the playout (ld_sound's).  HFP: the call microphone's frames (Live's chain without its gain,
 * call.c's gate came first); LEVEL, ECHO_CAP: the chain's, as a session's (settings_mic_level, callmic_echo_cap) */
void ld_analyse(const struct ld_rec *r, const int16_t *sound, int hfp, int level, float echo_cap, struct ld_result *o);
/* Provisional thresholds (docs/live-page.md): by how far the echo stands over the room on the path's own stage */
#define LD_GOOD_DB   6.0f
#define LD_USABLE_DB 15.0f
#define LD_NOISY_DB  -35.0f             /* a room this loud: the numbers say little */
int  ld_verdict(const struct ld_result *r);
/* Which microphone to use: 0 the assistant's, 1 the call's (A the assistant's result; C the call's, NULL where this Echo
 * has none or it did not deliver) */
int  ld_recommend(const struct ld_result *a, const struct ld_result *c);
#endif
