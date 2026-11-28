/* hassmic Live's audio on the Echo (docs/live.md "Design"): what live.c does to the microphone before a frame goes to
 * the bridge, and to the bridge's audio before it plays.  No threads, no locks, no I/O: live.c holds its own lock
 * around these, and `make unit-live` drives them alone (tests/unit/live_test.c).
 *
 *   la_ring   a copy of micAsr as the wake word engine was fed it, by the engine's sample clock (wake_fed()): the
 *             session's first frames come from it (the backlog), the rest as the capture brings them, one run of
 *             samples through one chain, so the burst and the live frames are one signal at one level
 *   la_mic    that run: from a sample on, 20 ms frames through la_up, numbered from 0
 *   la_up     the chain of a frame: micgain (micAsr only: Amazon's call pipeline has an AGC of its own), the echo
 *             suppressor and the double-talk estimate (call.c's, with Live's profile: no room gate, double talk after
 *             two frames), and this side's talking for the front end's listening mode
 *   la_down   the local ducking of the bridge's audio: the person talks over the model (double talk), or the Echo
 *             plays something of its own (an announcement): -12 dB until the model is quiet or a hold ran out */
#ifndef LIVE_AUDIO_H
#define LIVE_AUDIO_H
#include <stddef.h>
#include <stdint.h>
#include "micgain.h"

#define LA_RATE     16000
#define LA_FRAME    320                 /* 20 ms: LIVE_SAMPLES, CALL_FRAME */
#define LA_RING     (LA_RATE * 4)       /* 4 s, as main.c's ring: the backlog is at most 3 s (LIVE_BACKLOG_MAX) */
#define LA_OWN_PASS 50                  /* frames (1 s) a sound of ours that plays at ACCEPT passes unducked at most */
#define LA_HIST     128                 /* frames of la_up's verdicts kept by capture sample (2.56 s): the wake word's */

/* n: samples put so far (the engine's clock); first: the first one put since the last la_ring_at (Live switched on
 * while the capture ran: what lies before it in the buffer is not this run's) */
struct la_ring { int16_t s[LA_RING]; uint64_t n, first; };
void   la_ring_at(struct la_ring *r, uint64_t at);         /* empty, its next sample is AT */
void   la_ring_put(struct la_ring *r, const int16_t *s, size_t n);
uint64_t la_ring_oldest(const struct la_ring *r);          /* the first sample it still holds */
/* samples [at, at + n) into out: 1, or 0 when not all of them are held (gone, or not there yet) */
int    la_ring_get(const struct la_ring *r, uint64_t at, int16_t *out, size_t n);
double la_ring_power(const struct la_ring *r, uint64_t a, uint64_t b);    /* mean square over what it holds of [a, b) */
/* dB x 100 of the wake word [begin, end) over the half second before it (ending 100 ms ahead): main.c wake_score's
 * measure on this ring; *level_db100 the word's own level, dBFS x 100 */
int    la_ring_snr(const struct la_ring *r, uint64_t begin, uint64_t end, int *level_db100);

/* What a frame carries (MIC flags and more) */
enum { LA_F_FAR = 1, LA_F_DT = 2,       /* = LIVE_MIC_FAR, LIVE_MIC_DOUBLE_TALK */
       LA_F_NEAR = 4,                   /* this side talks (the gate's "near": listening mode follows it) */
       LA_F_OVER = 8 };                 /* over the echo estimate by the double-talk margin (one frame of it) */

struct la_up {
    int hfp;                            /* the frames are the call pipeline's (micHfp): no gain, call.c's gate before */
    struct micgain g;
    float es_c, es_g;                   /* the echo against what plays (dB, peak held); the gate's gain now (linear) */
    float far_hold, far_floor;          /* what plays, held (falls a little each frame); the quietest it played lately */
    float floor_db;                     /* the room in the microphone */
    float echo_cap;                     /* micHfp: the estimate held this far under what plays (0: none) */
    int dt_n, dt;                       /* frames in a row over the estimate; double talk now */
    long long near_until;               /* this side talked until then (+ the hang) */
    int own_pass;                       /* our own sound that plays as the session goes live (its wake sound, a fast
                                         * ACCEPT) passes as before ACCEPT, its gain held, not ducked: the person's
                                         * request over it is what the model must hear.  Set by live.c at ACCEPT,
                                         * cleared by the first frame without one, and after LA_OWN_PASS frames of it
                                         * (the wake sound and its hang are well under a second; an announcement that
                                         * happened to play at ACCEPT must not reach the model whole); a sound after
                                         * that is ducked */
};
void     la_up_start(struct la_up *u, int level, float keyword_db, int hfp, float echo_cap);
/* One frame, in place.  far: the loudest the Echo played of the bridge's audio that can be in the microphone now
 * (dBFS; call_far_level(), -100: nothing); own: a sound or reply of the Echo's own plays (core_own_sound); gate: the
 * session is live, the suppressor may duck (before ACCEPT nothing of the model plays: the frame passes as the
 * pipeline's would, the gain only held over our own sounds); now: ms.  The LA_F_* flags; *lv the frame's level as it
 * came, dBFS */
unsigned la_up_frame(struct la_up *u, int16_t f[LA_FRAME], float far, int own, int gate, long long now, float *lv);
float    la_up_echo_db(const struct la_up *u);             /* the echo estimate, dB (STATS echo_db) */

/* The microphone's run for one session */
struct la_mic {
    uint64_t next;                      /* the next sample to send */
    uint32_t seq;                       /* the next frame's number */
    int on;
    struct la_up up, other;             /* micAsr's chain; the other source's (micHfp) */
    float echo_cap;
    /* the verdicts of the last LA_HIST frames by their first sample, for the wake word's coincidence test */
    struct { uint64_t at; unsigned flags; } hist[LA_HIST];
    unsigned nhist;
};
/* The run from sample FROM on: held to what the ring still has and to MAX_FRAMES frames before its end now (the
 * backlog's bound; the oldest are left out).  The sample it starts at */
uint64_t la_mic_start(struct la_mic *m, const struct la_ring *r, uint64_t from, unsigned max_frames,
                      int level, float keyword_db, float echo_cap);
/* Every whole frame the ring has from m->next on, through the chain, to emit (flags: LA_F_*).  far, own, gate, now as
 * la_up_frame's (one value for the frames of this call: the capture's block).  Frames the ring no longer has (the run
 * fell 4 s behind: never with the capture thread feeding it) are skipped, their numbers kept: the bridge fills them.
 * The number of frames emitted */
int la_mic_run(struct la_mic *m, const struct la_ring *r, float far, int own, int gate, long long now,
               void (*emit)(void *arg, uint32_t seq, unsigned flags, const int16_t *pcm, float lv), void *arg);
/* A frame from elsewhere (micHfp, through call.c), standing for the capture's sample AT: numbered on, its verdicts
 * kept, through a chain of its own (the call pipeline's: no gain).  The ring's own samples meanwhile are the caller's
 * to pass over (la_mic_skip, the capture thread: the ring is its alone) */
void la_mic_other(struct la_mic *m, uint64_t at, int16_t f[LA_FRAME], float far, int own, long long now,
                  void (*emit)(void *arg, uint32_t seq, unsigned flags, const int16_t *pcm, float lv), void *arg);
void la_mic_skip(struct la_mic *m, const struct la_ring *r);   /* the run's next sample is the ring's end */
/* Of the frames whose first sample lies in [begin, end): how many had the model audible (FAR) and how many were over
 * the echo estimate (OVER); 0 frames known: -1 */
int la_mic_heard(const struct la_mic *m, uint64_t begin, uint64_t end, int *far, int *over);

/* The bridge's audio: its gain now (linear, 1 or LA_DUCK), from what happens now.  dt: the person talks over the model
 * (la_up's double talk); audible: the model's audio plays (an SPK that was not FILL within the last ECHO); own: a sound
 * or reply of the Echo's own plays (an announcement) */
#define LA_DUCK_DB   -12.0f
#define LA_DUCK_HOLD 1500               /* ms after the last double talk while the model goes on */
#define LA_QUIET_MS  200                /* the model silent this long: the ducking ends at once */
struct la_down { int ducking, own; long long dt_at, loud_at; };
float la_down_gain(struct la_down *d, int dt, int audible, int own, long long now);

/* The two clocks.  The bridge paces SPK by its own clock (docs/live.md "Audio"), the Voip stream plays by the Echo's
 * DAC: 100 ppm apart is a frame every 200 s, 18 in an hour, which call.c's jitter buffer would end with a skip of ~9
 * frames once more than MAXBUF (12) wait (the bridge faster: 180 ms of the model cut), or ride at its empty edge with
 * a concealed frame wherever the network is late (slower).  So the depth the session settled at (the average waiting
 * once LA_SLIP_SETTLE frames came) is held: a FILL frame (nothing audible in it) is left out where the average is
 * LA_SLIP_OVER over it, or played twice where it is LA_SLIP_UNDER under it (never over LA_SLIP_HI, never under
 * LA_SLIP_LO); and a FILL frame that comes while LA_SLIP_HI frames wait already is left out at once (a burst after a
 * stall).
 * The model's words are never touched, and the numbers call_rx gets have no gap.  A late frame is numbered as its
 * neighbours were (the step before the last slip is kept: slips are LA_SLIP_GAP apart, more than call.c's 32 frames
 * of reach back). */
#define LA_SLIP_UNDER   1.0f            /* frames under the settled depth, on average: a frame twice (a buffer that
                                         * runs low conceals a frame of words at the next stall; one that runs high
                                         * only costs 20 ms of latency) */
#define LA_SLIP_OVER    2.0f            /* frames over it: a frame left out */
#define LA_SLIP_LO      1.5f            /* the least it aims for (40 ms of jitter would then conceal a frame) */
#define LA_SLIP_HI      9.0f            /* the most: three under MAXBUF */
#define LA_SLIP_GAP     50              /* frames between two slips at least (1 s: 100 ppm asks for one in 200 s) */
#define LA_SLIP_SETTLE  150             /* frames before the depth is taken: the buffer fills from nothing at ACCEPT */
#define LA_SLIP_ALPHA   0.02f           /* the average's weight of each frame (~1 s) */
struct la_slip { int any, since; float avg, lo, hi; int32_t adj, adj_old; uint32_t from; };
/* SPK number SEQ (fill: a FILL frame; newest: no higher number came before; waiting: frames in the jitter buffer
 * now).  0: leave it out; 1: hand it to call_rx as *out; 2: as *out, and a FILL frame as *out + 1 */
int la_slip(struct la_slip *s, uint32_t seq, int fill, int newest, int waiting, uint32_t *out);
/* the numbers from SEQ on moved by DELTA (a gap closed: la_guard) */
void la_slip_shift(struct la_slip *s, uint32_t seq, int32_t delta);

/* The playout's guard.  call.c's jitter buffer skips ahead to PREBUF - 1 (3) frames behind its newest once more than
 * MAXBUF (12) numbers lie between what it plays next and its newest, and counts what it passed over nowhere (neither
 * played nor lost: Live's STATS kept it as waiting for the rest of the session, docs/live-e2e.md).  A bridge that
 * stalled and then sends what came late at once, with its lead after it, crossed that: ~120 ms of the model's words
 * cut after ~200 ms concealed.  So nothing is handed to call_rx more than LA_SPAN numbers past where the playout is
 * (its first number + every frame it played or concealed, call_stats played: exact while no skip ever happens, which
 * this keeps so); the rest waits here, in order, and goes as the playout moves on: a burst is played whole, later,
 * and la_slip takes the depth back down at FILL frames.  And where the playout has played everything it was given and
 * waits (concealing) when the next frame comes with numbers missing before it (a bridge that drops what came too
 * late, docs/live.md "Audio"), that frame is played next: the stall was concealed once, while it lasted, not a second
 * time for the numbers it cost (LA_GAP_KEEP of them stay: the depth a fresh start has; else every frame after it
 * would come just as its turn comes, and wait at the next jitter).  The playout cannot stall on what is held: it waits
 * only where it played all it was given, and there the next frame is brought within reach */
#define LA_SPAN         11              /* one under call.c's MAXBUF */
#define LA_GAP_KEEP     4               /* a gap closed to this far ahead of the playout: call.c's PREBUF */
#define LA_HOLD         320             /* frames held at most (6.4 s: more than LIVE_LOSS_MS, the stall that ends a session) */
struct la_guard {
    int any; uint32_t first, hi;        /* the first number handed to call_rx, the highest */
    unsigned n, head;                   /* frames held, the oldest's place */
    uint32_t closed, dropped, left;     /* numbers passed over to close a gap; frames with no room to wait; FILL frames
                                         * left out rather than held */
    uint64_t seen; uint32_t twice;      /* the last 64 numbers up to hi handed on (bit 0: hi); frames that came again
                                         * (a duplicate would count as one more waiting in call.c's numbers for good) */
    struct { uint32_t at; int16_t pcm[LA_FRAME]; } h[LA_HOLD];
};
/* A frame for call_rx, numbered *AT (newest: no higher number came before; fill: a FILL frame; played: call_stats
 * played now).  1: hand it on now (*AT may have moved to close a gap: *shift says by how much, for la_slip_shift);
 * 0: held (la_guard_pop gives it later); 2: a FILL frame that would have been held, left out (*shift -1: the next
 * frame takes its number); -1: no room, dropped, or a number handed on before (a duplicate) */
int la_guard_put(struct la_guard *g, uint32_t *at, int newest, int fill, unsigned played, const int16_t *pcm, int32_t *shift);
/* the oldest frame held that may go now (played: as above): 1, into *at and pcm; 0: none.  *shift: what a gap closed
 * moved it and every frame held after it by (la_slip_shift, for the frames still to come) */
int la_guard_pop(struct la_guard *g, unsigned played, uint32_t *at, int16_t pcm[LA_FRAME], int32_t *shift);
/* The PC's backend (audio_file.c, tests): HASSMIC_CALL_CAP_START=<ms>[:one] makes callmic_open take that long, as
 * athena's does while its recorders change (3.1 s, 2026-11-28); with "one" the assistant's capture delivers nothing
 * meanwhile either (its one recorder changing its source), cap_read waiting in live_cap_still.
 * tests/fake_live_callmic.py */
void live_callmic_start(void);
void live_cap_still(void);

#endif
