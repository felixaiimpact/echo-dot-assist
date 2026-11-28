/*
 * hassmic Live, the Echo's side (live.h; docs/live.md: "Link protocol" for the wire, "Design" for this file).
 *
 * Threads.  One of Live's own, the link thread (link_main), started the first time Live is switched on with a key
 * and never before: the listener, the connection in its handshake, the established link, every message from the
 * bridge, every timer.  It is the one sealer of the link (live_proto.h: senders need one order for the nonce), from a
 * queue of plaintext messages (q[]) that everyone else fills without ever waiting on the network: a frame of the
 * microphone that does not fit is dropped and counted.  Besides it, Live runs on hassmic's threads through the hooks:
 * the capture thread (live_capture: the microphone's frames, the mute's end), the detector's (live_wake), whoever
 * calls trigger() (live_trigger: the capture thread, Pryon's), the buttons' (live_button), stop_word's and Home
 * Assistant's (live_hangup), settings.c's callers, call.c's call microphone thread (path "call": send_cb).
 *
 * Locks, in this order: call.c's tx_mu (send_cb runs under it) > core_lock > kmu (the key file: never under lv, which
 * the capture thread takes every block) > lv (Live's state) > call.c's ml and sl, qmu (the queue: a leaf), screen.c's.  Never core_lock while holding lv: what needs both takes core_lock first
 * (teardown_locked, start_locked, apply_state); what has lv lets it go before it calls into the core.  core_lock is
 * taken by the link thread only for a change of the session (start, end, the state shown), never per message of audio.
 *
 * The session: READY -> STARTING (WAKE sent, the microphone flows: the backlog, then live) -> LIVE (ACCEPT: call.c's
 * media, the bridge's audio into call_rx) -> DRAIN (the bridge's END: the jitter buffer plays out) -> READY.  Every
 * end goes through teardown_locked (core_lock held), the one place that ends the media, lets the claim go and puts
 * the core back as it was; a start that fails hands the request to Home Assistant there (the same replay, from the
 * wake word's end, as upstream's run would have had: main.c pipeline_start).
 */
#define _GNU_SOURCE
#include "live.h"
#include "live_audio.h"
#include "live_proto.h"
#include "live_diag.h"                 /* the audio test (live_diag.c): its hooks below, one line each */
#include "audio.h"
#include "board.h"
#include "call.h"
#include "core.h"
#include "logread.h"
#include "plugin.h"
#include "screen.h"
#include "settings.h"
#include "statefile.h"
#include "wake.h"
#include "../third_party/monocypher.h"
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define LEAD_MS        100              /* the session's audio from this far ahead of the wake word's begin */
#define REPLAY_KEEP    (LA_RATE * 7 / 2)  /* a fallback starts while the wake word's end is at most 3.5 s back (main.c's ring: 4 s) */
#define DRAIN_MS       600              /* the bridge's END while live: its last words play out, this long at most */
#define AUDIBLE_MS     600              /* an SPK that was not FILL plays and is in the microphone this long (call.c ECHO_MS) */
#define HFP_STALE_MS   250              /* path "call": micHfp silent this long, micAsr fills in (call.c HFP_STALE_MS) */
/* No frame of either microphone this long (the capture thread delivers nothing: athena's one recorder changing its
 * source for the call microphone stood still 3.1 s, 2026-11-28, and the bridge ends a session after 1 s without MIC):
 * silence goes to the bridge in their place, a frame per 20 ms, from the last frame on, until either microphone is
 * back.  Over the capture's own blocks (20 ms on an Echo, 50 ms on the PC) and a stall it rides out (a held-up
 * capture's backlog, up to 640 ms, comes after it as a burst: kept, a little later than it was said) */
#define MIC_FILL_MS    300
#define SLIP_SAY_MS    1000             /* the bridge's clock against the speaker's: a line per second at most, counted */
#define CAPTION_MS     200              /* the screen's words at most this often per speaker, the final ones at once */
#define LISTEN_MIN_MS  250              /* the front end's listening mode changes at most this often (call.c) */
#define KEEP_MS        100              /* the state shown: put back this soon after the core showed another */
#define STATE_MS       50               /* the bridge's STATE shown at once at most this often, the rest by KEEP_MS */
#define Q_SLOTS        256              /* messages waiting for the link thread (MIC: 5 s) */
#define Q_RESERVE      16               /* of them for the rest: a microphone frame never takes the last ones */
#define OBUF           (16 * LIVE_WIRE_MAX)
/* Connections in their handshake (docs/live.md "Transport"; ota.c's PRE_ADDR/PRE_MAX in spirit): a host on the LAN
 * without the key that connects again and again must not keep a bridge out, so a newcomer only takes the place of one
 * whose message 1 has not authenticated (keyed), the oldest of its own address once that has PEND_ADDR, and a
 * message 1 seen before (a replay: Noise NN has no freshness from the initiator, a recorded one authenticates) is
 * refused.  The ones there are read before new ones are accepted, at most ACCEPTS a round, and a newcomer is read at
 * once: a bridge's message 1 follows its connect within a round trip */
#define PEND_MAX       4
#define PEND_ADDR      2
#define ACCEPTS        2
#define SEEN_MAX       64               /* message 1s taken since hassmic started, by their ephemeral key */
#define SAY_MS         10000            /* a line about connections in their handshake at most this often, the rest counted */
/* the bridge took nothing of what waits for it this long: the link aborted (also the kernel's TCP_USER_TIMEOUT: data
 * it never acknowledged).  Over LIVE_LOSS_MS, so a stall of the Wi-Fi ends the session first, by its own rule, and a
 * stall under it keeps both (docs/live.md "Timing", 2026-11-28: 2 s had aborted links a stall of 3 s would leave) */
#define TAKE_MS        6000
#define WORD_MAX_MS    2000             /* a session's first sample at most this far before the wake word's end */
#define SAME_WORD_MS   500              /* the other slot's word this close to the one a session starts on: one utterance */
#define STARTS_PER_S   5                /* STARTs looked at under core_lock a second, the rest answered busy at once */

/* the setting live_microphone */
enum { MIC_ASSISTANT, MIC_CALL };
static const char *const mic_names[] = { "assistant", "call" };

/* ---------------------------------------------------------------- state */

/* main.c's, from live_start: stored last, after everything live_start sets, and an atomic, for the capture thread and
 * call.c's, which run before it (TSan: tests/fake_live_stress.py --build tsan) */
static const struct live_core *_Atomic core;
static pthread_mutex_t lv = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t done_cond = PTHREAD_COND_INITIALIZER;

/* the settings (settings.c's lock when written; read anywhere) */
static atomic_int on_, mic_path, max_min = 30, accept_ms = LIVE_ACCEPT_MS, start_ok;
static char word[64] = "none";                  /* lv: "none", "any" or a wake word's id */
static int word_read;                           /* lv: word taken from state/config once (the choice kept if missing) */

/* the key: lv */
static uint8_t key[32];
static int have_key, key_changed;

/* the link thread and what it says about the link: lv */
static int thr_started, thr_quit, thr_done;
static int port = LIVE_PORT;
static int link_up;                             /* an established link (the bridge's HELLO came) */
static unsigned link_gen;                       /* one more for each established link */
static uint32_t link_caps; static int link_accept_ms, link_max_s;     /* what our HELLO said on it */
static struct live_hello peer;                  /* the bridge's HELLO */
static char peer_addr[INET_ADDRSTRLEN];
static long long link_since;
static uint32_t next_id;                        /* the last session's number on this link */
static int listening_now;                       /* the listener is open */
static struct { unsigned sessions, fallbacks, refused, not_local, replaced, dropped_mic, ignored, crowded, slips; } counts;
static struct { int reason; char by[8]; char detail[LIVE_DETAIL_MAX + 1]; long long at; uint32_t id; } last_end;
static long long last_ms;                       /* lv: the last session's length (teardown_locked; the page: live_last_ms) */
/* times (tests: HASSMIC_LIVE_TIMES="<handshake>:<keepalive>:<dead>:<loss>[:<cap s>[:<say>[:<take>]]]" ms, the Echo's
 * cap in seconds in place of live_max_minutes', SAY_MS, TAKE_MS), the queue's slots and the socket's send buffer
 * (HASSMIC_LIVE_QUEUE=<slots>:<bytes>) */
static int handshake_ms = LIVE_HANDSHAKE_MS, keepalive_ms = LIVE_KEEPALIVE_MS, dead_ms = LIVE_DEAD_MS, loss_ms = LIVE_LOSS_MS, cap_s = -1;
static int say_ms = SAY_MS, take_ms = TAKE_MS;
static unsigned q_slots = Q_SLOTS; static int sndbuf = 64 * 1024;

enum { S_READY, S_STARTING, S_LIVE, S_DRAIN };
static const char *const st_names[] = { "ready", "starting", "live", "ending" };
static struct sess {                            /* lv */
    int st;
    uint32_t id; unsigned gen;                  /* its number and the link it runs on */
    int origin, slot, path, level, volume;
    char phrase[LIVE_PHRASE_MAX + 1];
    uint64_t kw_begin, kw_end, from;            /* the wake word, and the first sample asked for */
    long long t_wake, t_sent, t_accept, spk_at, stats_at, drain_at, audible_until, hfp_at, listen_at, keep_at, since_at, state_at;
    int accept, max_s;                          /* the link's accept_ms and our cap (0: none), as at the start */
    int wake_sent, mic_req, media;              /* WAKE went out; the capture thread is to begin; call.c's gen, -1 */
    int shown, want;                            /* the core's state Live set; the bridge's (STATE) */
    int listen, listen_want;                    /* the front end's listening mode: ours on; what the microphone says */
    int ducked;                                 /* the bridge's audio ducked now (la_down) */
    uint32_t mic_sent, mic_dropped, spk_rx, spk_old, spk_hi;     /* spk_old: so late call.c drops it uncounted */
    double mic_pow, spk_pow; unsigned mic_n, spk_n;
    long long spk_last, gap_max;
    unsigned stalls; long long stall_max;       /* gaps of LIVE_STALL_MS or more between two SPK that the session rode out */
    int dt;                                     /* the microphone's last frame: double talk */
    int bridge_ended;                           /* its END came from the bridge (DRAIN): ours would answer it */
    struct la_slip slip;                        /* the bridge's clock against the Voip stream's (la_slip) */
    struct la_guard guard;                      /* what call_rx gets: never past MAXBUF, gaps closed (la_guard) */
    struct { long long at; int pending; char text[LIVE_CAPTION_MAX + 1]; } cap[2];
    long long mic_at;                           /* the last MIC frame's time (a fill's: its own 20 ms on), 0 none yet */
    int filling; long long fill_from;           /* MIC_FILL_MS without a microphone: silence since fill_from */
    uint32_t filled, fills;                     /* silent frames sent in place of the microphone; how often */
    int own_accept;                             /* our own sound sounded at ACCEPT: the wake sound's end (go_live) */
    int slip_out, slip_twice; long long slip_said;  /* la_slip's verdicts not said yet, and when they were last */
} s;
static struct la_down down;                     /* lv */
static atomic_int media_on;                     /* the Voip stream carries Live's audio (live_volume) */
static atomic_int down_q16 = 65536;             /* its ducking */
static atomic_int playing;                      /* the model's audio is audible (live_playing) */
static atomic_llong last_stop_ms;               /* the last "stop" keyword (live_wake) */
static struct { long long at; uint64_t end; int dropped; } heard[2];    /* lv: each slot's last wake word (live_wake) */

/* the capture thread's: the ring and the session's run (mic under lv: call.c's thread adds to it on path "call") */
static struct la_ring ring;
static struct la_mic mic;
static atomic_ullong cap_n;                     /* ring.n for other threads (START's first sample) */

/* tests: HASSMIC_FAKE_WAKE, a file of detections the capture hook hands to on_wake */
static const char *fake_wake;

static long long mono_ms(void)
{
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static const char *state_dir(void) { const char *e = getenv("HASSMIC_STATE"); return e ? e : "/data/local/hassmic/state"; }

/* ---------------------------------------------------------------- the queue to the link thread */

struct qslot { unsigned gen; uint16_t len; uint8_t d[LIVE_AUDIO_LEN]; };
static struct qslot q[Q_SLOTS];
static unsigned q_in, q_out;
static pthread_mutex_t qmu = PTHREAD_MUTEX_INITIALIZER;
static int wake_fd[2] = { -1, -1 };

static void poke(void) { if (wake_fd[1] >= 0) { char c = 1; ssize_t w = write(wake_fd[1], &c, 1); (void)w; } }

/* a message for link GEN; AUDIO: a microphone frame, dropped (-1) when the queue holds more than all but the reserve */
static int qpush(unsigned gen, const struct live_msg *m, int audio)
{
    pthread_mutex_lock(&qmu);
    if (q_in - q_out >= q_slots - (audio ? Q_RESERVE : 0)) { pthread_mutex_unlock(&qmu); return -1; }
    struct qslot *o = &q[q_in % Q_SLOTS];
    size_t n = live_encode(m, o->d, sizeof o->d);
    if (!n) { pthread_mutex_unlock(&qmu); return -1; }
    o->gen = gen; o->len = (uint16_t)n; q_in++;
    pthread_mutex_unlock(&qmu);
    poke();
    return 0;
}

static void end_msg(struct live_msg *m, uint32_t id, int reason, const char *detail)
{
    memset(m, 0, sizeof *m);
    m->type = LIVE_T_END; m->u.end.session = id; m->u.end.reason = (uint8_t)reason;
    live_text_clean(m->u.end.detail, sizeof m->u.end.detail, detail ? detail : "");
}

/* ---------------------------------------------------------------- the key (state/live.key, 0600) */

static void key_path(char *p, size_t cap) { snprintf(p, cap, "%s/live.key", state_dir()); }

/* The key file is read and written under kmu alone, never under lv: lv is the capture thread's every block and
 * trigger()'s under core_lock, and a write is an fsync on the flash (statefile.c).  Order: core_lock > kmu > lv */
static pthread_mutex_t kmu = PTHREAD_MUTEX_INITIALIZER;

static void key_set(const uint8_t k[32])        /* kmu held: the key in use */
{
    pthread_mutex_lock(&lv); memcpy(key, k, 32); have_key = 1; pthread_mutex_unlock(&lv);
}

static int key_load(void)                       /* kmu held */
{
    char p[300]; uint8_t k[33]; static const uint8_t zero[32];
    key_path(p, sizeof p);
    int fd = open(p, O_RDONLY | O_NOFOLLOW | O_NONBLOCK), n = -1;
    struct stat st;
    if (fd >= 0 && !fstat(fd, &st) && S_ISREG(st.st_mode)) n = (int)read(fd, k, sizeof k);
    if (fd >= 0) close(fd);
    if (n != 32 || !memcmp(k, zero, 32)) { crypto_wipe(k, sizeof k); return -1; }
    key_set(k); crypto_wipe(k, sizeof k);
    return 0;
}

static int key_make(char *err, size_t cap)      /* kmu held: 32 bytes from the kernel's generator, kept */
{
    char p[300]; uint8_t k[32]; static const uint8_t zero[32]; struct statefile sf;
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC), n = fd >= 0 ? (int)read(fd, k, sizeof k) : -1;
    if (fd >= 0) close(fd);
    if (n != 32 || !memcmp(k, zero, 32)) { snprintf(err, cap, "no random bytes"); crypto_wipe(k, sizeof k); return -1; }
    key_path(p, sizeof p);
    /* unbuffered: no copy of the key left behind in stdio's buffer on the heap */
    int bad = statefile_open(&sf, p, 0600);
    if (!bad) { setvbuf(sf.f, NULL, _IONBF, 0); if (fwrite(k, 1, sizeof k, sf.f) != sizeof k) { statefile_abort(&sf); bad = 1; } else bad = statefile_commit(&sf); }
    if (bad || chmod(p, 0600)) { snprintf(err, cap, "cannot write %s", p); crypto_wipe(k, sizeof k); return -1; }
    key_set(k); crypto_wipe(k, sizeof k);
    fprintf(stderr, "live: a new key (state/live.key): the bridge needs it from the settings page\n");
    return 0;
}

static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
int live_key_text(char *out, size_t cap)
{
    if (cap < 45) return -1;
    pthread_mutex_lock(&kmu);
    pthread_mutex_lock(&lv); int have = have_key; pthread_mutex_unlock(&lv);
    int r = have ? 0 : key_load();
    pthread_mutex_unlock(&kmu);
    if (r) return -1;
    pthread_mutex_lock(&lv);
    size_t o = 0;
    for (int i = 0; i < 32; i += 3) {
        unsigned v = (unsigned)key[i] << 16 | (i + 1 < 32 ? (unsigned)key[i + 1] << 8 : 0) | (i + 2 < 32 ? key[i + 2] : 0);
        out[o++] = b64[v >> 18 & 63]; out[o++] = b64[v >> 12 & 63];
        out[o++] = i + 1 < 32 ? b64[v >> 6 & 63] : '='; out[o++] = i + 2 < 32 ? b64[v & 63] : '=';
    }
    out[o] = 0;
    pthread_mutex_unlock(&lv);
    return 0;
}

int live_key_new(char *err, size_t cap)
{
    pthread_mutex_lock(&kmu);
    int r = key_make(err, cap);
    if (!r) { pthread_mutex_lock(&lv); key_changed = 1; pthread_mutex_unlock(&lv); }    /* the link thread lets the old link and handshakes go */
    pthread_mutex_unlock(&kmu);
    poke();
    return r;
}

/* ---------------------------------------------------------------- settings (settings.c's lock) */

static int id_ok(const char *v) { size_t n = strlen(v); if (!n || n > 63) return 0; for (; *v; v++) if (!isalnum((unsigned char)*v) && *v != '-' && *v != '_') return 0; return 1; }

static void word_once(void)                     /* lv held: the choice as state/config has it, also of a word not here */
{
    char v[64];
    if (word_read) return;
    word_read = 1;
    if (!settings_peek_raw("live_wake_word", v, sizeof v) && id_ok(v)) snprintf(word, sizeof word, "%s", v);
}

static const char *wnames[2 + 16 + 1];
static char wkept[64];
static int word_choices(void)                   /* core_lock held: none, any, the engine's words, the one chosen */
{
    const struct core_wake_word *w; int n = core_wake_words(&w), k = 0, have = 0;
    pthread_mutex_lock(&lv); word_once(); snprintf(wkept, sizeof wkept, "%s", word); pthread_mutex_unlock(&lv);
    wnames[k++] = "none"; wnames[k++] = "any";
    for (int i = 0; i < n && k < 18; i++) { wnames[k++] = w[i].id; have |= !strcmp(w[i].id, wkept); }
    if (!have && strcmp(wkept, "none") && strcmp(wkept, "any")) wnames[k++] = wkept;
    return k;
}

int live_setting_choices(const char *name, const char *const **names)
{
    if (!strcmp(name, "live_wake_word")) { int k = word_choices(); *names = wnames; return k; }
    if (!strcmp(name, "live_microphone")) { *names = mic_names; return 2; }
    *names = NULL; return 0;
}

int live_setting_get(const char *name)
{
    if (!strcmp(name, "live")) return atomic_load(&on_);
    if (!strcmp(name, "live_wake_word")) {
        int k = word_choices();
        for (int i = 0; i < k; i++) if (!strcmp(wnames[i], wkept)) return i;
        return 0;
    }
    if (!strcmp(name, "live_microphone")) return atomic_load(&mic_path);
    if (!strcmp(name, "live_max_minutes")) return atomic_load(&max_min);
    if (!strcmp(name, "live_start_wait")) return atomic_load(&accept_ms);
    if (!strcmp(name, "live_start_by_bridge")) return atomic_load(&start_ok);
    return 0;
}

static void teardown_locked(uint32_t id, int reason, int how, const char *detail);
enum { T_SEND = 1, T_FALLBACK = 2, T_ERROR = 4, T_BRIDGE = 8, T_LINK = 16 };
static void thread_start(void);

/* Live switched on: a key made if there is none (once, on demand), the link thread started (lv not held) */
static void enable(void)
{
    char err[80];
    pthread_mutex_lock(&kmu);
    pthread_mutex_lock(&lv); int have = have_key; pthread_mutex_unlock(&lv);
    if (!have && key_load() && key_make(err, sizeof err)) fprintf(stderr, "live: no key (%s): nothing listens\n", err);
    pthread_mutex_unlock(&kmu);
    thread_start();
    poke();
}

void live_setting_put(const char *name, int v)
{
    if (!strcmp(name, "live")) {
        int was = atomic_exchange(&on_, v != 0);
        if (!core || was == (v != 0)) return;            /* settings_load: live_start does the rest */
        fprintf(stderr, "live: switched %s\n", v ? "on" : "off");
        if (v) {
            /* the first time: the word that starts Live is the one in Home Assistant's "Wake word 2" now, if any */
            int act[2], n = core_wake_active(act); const struct core_wake_word *w; core_wake_words(&w);
            pthread_mutex_lock(&lv); word_once();
            if (!strcmp(word, "none") && n > 1) { snprintf(word, sizeof word, "%s", w[act[1]].id); fprintf(stderr, "live: the wake word that starts it: %s (Home Assistant's Wake word 2)\n", word); }
            pthread_mutex_unlock(&lv);
            enable();
        } else {
            /* (core_lock held, as for every setting): the audio test too, at once, so that off means nothing of Live's
             * runs, which live_trigger's first test relies on */
            live_diag_end_locked("Live was switched off");
            teardown_locked(0, LIVE_END_SHUTDOWN, T_SEND, "Live was switched off"); poke();
        }
        return;
    }
    if (!strcmp(name, "live_wake_word")) {
        int k = word_choices();
        if (v >= 0 && v < k) { pthread_mutex_lock(&lv); snprintf(word, sizeof word, "%s", wnames[v]); pthread_mutex_unlock(&lv); }
        return;
    }
    if (!strcmp(name, "live_microphone")) atomic_store(&mic_path, v == MIC_CALL);
    else if (!strcmp(name, "live_max_minutes")) atomic_store(&max_min, v < 0 ? 0 : v);
    else if (!strcmp(name, "live_start_wait")) atomic_store(&accept_ms, v < LIVE_ACCEPT_MIN_MS ? LIVE_ACCEPT_MIN_MS : v > LIVE_ECHO_ACCEPT_MAX_MS ? LIVE_ECHO_ACCEPT_MAX_MS : v);
    else if (!strcmp(name, "live_start_by_bridge")) atomic_store(&start_ok, v != 0);
}

/* core_lock held: the slot the word starts Live from: 0, 1; -1: none of the active ones; -2 every word; -3 none */
static int routed_slot(void)
{
    char w_[64]; int act[2], n = core_wake_active(act); const struct core_wake_word *w; core_wake_words(&w);
    pthread_mutex_lock(&lv); word_once(); snprintf(w_, sizeof w_, "%s", word); pthread_mutex_unlock(&lv);
    if (!strcmp(w_, "any")) return -2;
    if (!strcmp(w_, "none")) return -3;
    for (int i = 0; i < n; i++) if (!strcmp(w[act[i]].id, w_)) return i;
    return -1;
}
int live_word_slot(void) { return routed_slot(); }
long long live_last_ms(void) { pthread_mutex_lock(&lv); long long v = last_end.at ? last_ms : -1; pthread_mutex_unlock(&lv); return v; }

static int routed(int slot) { int r = routed_slot(); return r == -2 || (r >= 0 && r == slot); }

/* ---------------------------------------------------------------- the hooks' small ones */

int   live_volume(void) { return atomic_load(&media_on) || live_diag_media(); }     /* (the audio test plays as Live's audio) */
float live_downlink_gain(void) { return atomic_load(&down_q16) / 65536.0f; }
int   live_playing(void) { return atomic_load(&playing); }
int   live_hot_hold(void) { return core_local_wake && atomic_load(&on_) && atomic_load(&mic_path) == MIC_CALL; }
int   live_callmic_off(void)
{
    if (call_claimed() != LIVE_CALL) return 0;
    int d = live_diag_callmic(); if (d >= 0) return !d;     /* the audio test's media: the microphone it measures */
    pthread_mutex_lock(&lv); int off = s.path != MIC_CALL; pthread_mutex_unlock(&lv);
    return off;
}

/* lock held: the assistant's volume, as WAKE tells it (main.c kind_now(VOL_ASSISTANT)) */
static int assistant_volume(void)
{
    if (!core_separate_volumes(-1)) return core_volume();
    if (!core_kind_linked(VOL_ASSISTANT, -1)) return core_kind_volume(VOL_ASSISTANT, -1);
    int v = core_volume() + core_kind_offset(VOL_ASSISTANT);
    return v < 0 ? 0 : v > 100 ? 100 : v;
}

/* ---------------------------------------------------------------- start and end */

/* core_lock held, lv not: a session begins (the WAKE and its audio are the capture thread's, at its next block).
 * 1, or 0 when it cannot (a call has the Echo, no link, not ready): nothing changed then */
static int start_locked(int origin, int slot, uint64_t begin, uint64_t end, const char *phrase)
{
    if (call_claim(LIVE_CALL)) { fprintf(stderr, "live: a call has the Echo, no session\n"); return 0; }
    pthread_mutex_lock(&lv);
    if (s.st != S_READY || !atomic_load(&on_) || !link_up || !have_key) { pthread_mutex_unlock(&lv); call_release(LIVE_CALL); return 0; }
    long long now = mono_ms();
    memset(&s, 0, sizeof s);
    s.id = ++next_id; s.gen = link_gen; s.origin = origin; s.slot = slot; s.path = atomic_load(&mic_path);
    s.level = settings_mic_level(); s.volume = assistant_volume();
    snprintf(s.phrase, sizeof s.phrase, "%s", phrase ? phrase : "");
    s.kw_begin = begin; s.kw_end = end;
    uint64_t lead = (uint64_t)LA_RATE * LEAD_MS / 1000, far = (uint64_t)LA_RATE * WORD_MAX_MS / 1000;
    s.from = origin == LIVE_ORIGIN_WAKE ? (begin > lead ? begin - lead : 0) : atomic_load(&cap_n);
    /* a begin the detector did not give (0) or one far off: the backlog would reach back up to 3 s before the word,
     * audio said before anyone woke the Echo.  Never more than WORD_MAX_MS before the word's end */
    if (origin == LIVE_ORIGIN_WAKE && end > far && s.from < end - far) s.from = end - far;
    s.t_wake = s.since_at = now; s.accept = link_accept_ms; s.max_s = cap_s >= 0 ? cap_s : atomic_load(&max_min) * 60;
    s.media = -1; s.mic_req = 1; s.st = S_STARTING; s.shown = s.want = LISTENING; s.listen = s.listen_want = 1;
    memset(&down, 0, sizeof down);
    counts.sessions++;
    uint32_t id = s.id;
    pthread_mutex_unlock(&lv);
    core_set_state(LISTENING);
    afe_listening(1);
    /* main.c's aligner places this word's end as for upstream's run, at its time from its window (align_ahead, which
     * live_capture calls while the session starts): a fallback's replay is upstream's.  No run streams meanwhile */
    if (origin == LIVE_ORIGIN_WAKE) *core->replay_from = end;
    core->sound(SND_WAKE);
    if (origin == LIVE_ORIGIN_WAKE) fprintf(stderr, "live: session %u, the wake word \"%s\" (slot %d)\n", id, phrase, slot);
    else fprintf(stderr, "live: session %u, asked for by the bridge\n", id);
    poke();
    return 1;
}

/* core_lock held, lv not.  Ends session ID (0: whichever runs) for REASON: END sent (T_SEND, once WAKE went out), the
 * media ended, the core's state, listening mode, the Voip gain and the playback hint as they were, the claim let go;
 * then Home Assistant's run with the replay (T_FALLBACK, a wake word's session only) or the error ring (T_ERROR) */
static void teardown_locked(uint32_t id, int reason, int how, const char *detail)
{
    pthread_mutex_lock(&lv);
    if (s.st == S_READY || (id && s.id != id)) { pthread_mutex_unlock(&lv); return; }
    int media = s.media, origin = s.origin, shown = s.shown, listen = s.listen, was = s.st;
    uint64_t from = s.kw_end; uint32_t sid = s.id; long long age = mono_ms() - s.t_wake, stall_max = s.stall_max; unsigned stalls = s.stalls;
    if ((how & T_SEND) && s.wake_sent && !s.bridge_ended && s.gen == link_gen && link_up) {
        struct live_msg m; end_msg(&m, sid, reason, detail); qpush(s.gen, &m, 0);
    }
    last_end.reason = reason; last_end.at = mono_ms(); last_end.id = sid;
    last_ms = age;
    snprintf(last_end.by, sizeof last_end.by, "%s", how & T_BRIDGE ? "bridge" : how & T_LINK ? "link" : "echo");
    live_text_clean(last_end.detail, sizeof last_end.detail, detail ? detail : "");
    int fallback = (how & T_FALLBACK) && origin == LIVE_ORIGIN_WAKE && was == S_STARTING;
    if (fallback) counts.fallbacks++;
    s.st = S_DRAIN; s.media = -1; mic.on = 0;
    atomic_store(&media_on, 0); atomic_store(&down_q16, 65536); atomic_store(&playing, 0);
    pthread_mutex_unlock(&lv);
    if (media >= 0) call_end(media);
    if (origin == LIVE_ORIGIN_WAKE && *core->replay_from == from) *core->replay_from = 0;   /* (a fallback, the other word's run set it again) */
    if ((int)core_state() == shown) core_set_state(IDLE);     /* (another's state, an announcement's, is the core's) */
    if (listen) afe_listening(0);
    core->mix_apply();
    core->playback_hint();
    call_release(LIVE_CALL);
    pthread_mutex_lock(&lv);
    if (s.id == sid) { s.st = S_READY; s.media = -1; }
    pthread_mutex_unlock(&lv);
    char rode[64] = "";
    if (stalls) snprintf(rode, sizeof rode, ", %u stall%s of the link ridden out (the longest %lld ms)", stalls, stalls == 1 ? "" : "s", stall_max);
    fprintf(stderr, "live: session %u ended (%s, %s%s%s) after %lld ms%s%s\n", sid, live_reason_name(reason), how & T_BRIDGE ? "the bridge" : how & T_LINK ? "the link" : "here",
            detail && detail[0] ? ": " : "", detail ? detail : "", age, rode, fallback ? ": Home Assistant gets the request" : "");
    if (fallback) {
        /* as trigger() would have started it at the wake word (main.c), the wake sound aside: it played then */
        if (!core_muted() && core_ha_linked() && *core->satellite_running && core_state() == IDLE) {
            if (core_timers_ringing(NULL, 0)) *core->wake_cut_ms = mono_ms();
            /* the run's gain from its wake word's level, as upstream's (main.c send_mic: within 3 s of the word) */
            *core->last_wake_ms = mono_ms();
            core->pipeline_start(from, PLUGIN_REQ_WAKE_WORD);
        } else if (!core_muted()) { fprintf(stderr, "live: no Home Assistant to hand the request to\n"); core->led("-s", "anim_start_error_short"); }
    } else if (how & T_ERROR) core->led("-s", "anim_start_error_short");     /* (core_error's ring: it may be swallowed there) */
}

/* No lock held: the same, core_lock taken first */
static void teardown(uint32_t id, int reason, int how, const char *detail)
{
    pthread_mutex_lock(&core_lock); teardown_locked(id, reason, how, detail); pthread_mutex_unlock(&core_lock);
}

/* ---------------------------------------------------------------- the hooks */

int live_trigger(int touch, uint64_t from, int slot, uint64_t begin)
{
    if (!core) return 0;
    /* off: upstream's, and no lock taken.  core_lock is held here and Live goes off under it with its session's end
     * (live_setting_put), so off means no session */
    if (!atomic_load(&on_)) return 0;
    live_diag_end_locked(touch ? "the action button" : "a wake word");    /* the audio test ends; the word goes on as without it */
    pthread_mutex_lock(&lv);
    int st = s.st, ready = link_up && have_key, same = 0;
    long long stop = atomic_load(&last_stop_ms), now = mono_ms();
    int heard_here = slot >= 0 && slot < 2 && heard[slot].end == from, was_dropped = heard_here && heard[slot].dropped;
    long long heard_at = heard_here ? heard[slot].at : 0;
    if (st == S_STARTING && s.origin == LIVE_ORIGIN_WAKE && from && slot != s.slot)
        same = (from > s.kw_end ? from - s.kw_end : s.kw_end - from) < (uint64_t)LA_RATE * SAME_WORD_MS / 1000;
    pthread_mutex_unlock(&lv);
    if (st == S_READY && !ready) return 0;                      /* no bridge: upstream's, all of it */
    if (st != S_READY) {
        if (touch) return 1;                                    /* (core_call_button ends a session: a press is not here) */
        if (was_dropped) return 1;
        if (routed(slot)) { fprintf(stderr, "live: the wake word that started it, during the session: ignored\n"); return 1; }
        /* the other slot's decoder on the same utterance (both fired on one word): what upstream does with a second
         * detection while its run listens, nothing; else the order the two came in would decide who answers */
        if (same) { fprintf(stderr, "live: the other wake word on the same utterance as the session's: ignored\n"); return 1; }
        /* the other assistant's word: Live ends, and the run of that word goes on as upstream's, its replay from the
         * word's end.  A "stop" right behind the word drops that run again (stop_word: what the wake word cut) */
        teardown_locked(0, LIVE_END_WAKE_OTHER, T_SEND, "the other assistant's wake word");
        *core->wake_cut_ms = mono_ms();
        return 0;
    }
    if (touch || !from || !routed(slot) || core_state() != IDLE || core_muted()) return 0;
    if (heard_at && stop >= heard_at && now - stop < 4000) {       /* "<word>, stop": its stop came during the round */
        fprintf(stderr, "live: stop came during the round, no session\n");
        return 1;
    }
    const struct core_wake_word *w; int act[2], n = core_wake_active(act); core_wake_words(&w);
    char phrase[LIVE_PHRASE_MAX + 1] = "";
    if (slot >= 0 && slot < n) {                                /* "computer-de-DE" -> "computer", as wake_open_word's keyword */
        snprintf(phrase, sizeof phrase, "%.*s", (int)strcspn(w[act[slot]].id, "-"), w[act[slot]].id);
        for (char *c = phrase; *c; c++) *c = (char)tolower((unsigned char)*c);
    }
    return start_locked(LIVE_ORIGIN_WAKE, slot, begin, from, phrase);
}

void live_run(void)
{
    if (!core || !atomic_load(&on_)) return;                    /* off: upstream's, no lock taken */
    live_diag_end_locked("Home Assistant's own run");          /* the audio test: the run's audio would be in it */
    pthread_mutex_lock(&lv); int run = s.st != S_READY; pthread_mutex_unlock(&lv);
    if (run) teardown_locked(0, LIVE_END_WAKE_OTHER, T_SEND, "Home Assistant's own run");
}

int live_wake(int slot, const char *keyword, uint64_t begin, uint64_t end)
{
    if (!core || slot < 0 || slot > 1 || !atomic_load(&on_)) return 0;     /* off: upstream's, no lock taken */
    long long now = mono_ms();
    if (!strcasecmp(keyword, "STOP")) {
        /* the stop of a wake word this dropped (the model's own "<word>, stop") is the model's too */
        pthread_mutex_lock(&lv); int self = heard[slot].dropped && now - heard[slot].at < 3000; pthread_mutex_unlock(&lv);
        if (self) { fprintf(stderr, "live: stop after a wake word of the model's own: ignored\n"); return 1; }
        atomic_store(&last_stop_ms, now);
        return 0;
    }
    int drop = 0, n = 0, far = 0, over = 0;
    pthread_mutex_lock(&lv);
    if (s.st == S_LIVE) {
        n = la_mic_heard(&mic, begin, end, &far, &over);
        /* the model was audible over most of the word, and no frame of it stood over the echo estimate: nobody here
         * said it (call.c's rule for a Drop In drops every word while the far side talks; this keeps a person's) */
        drop = n > 0 && far * 2 >= n && over < 3;
    }
    heard[slot].at = now; heard[slot].end = end; heard[slot].dropped = drop;
    pthread_mutex_unlock(&lv);
    if (drop) fprintf(stderr, "live: wake word while the model talks (%d of %d frames), nobody over it (%d): ignored\n", far, n, over);
    return drop;
}

int live_button(void)
{
    pthread_mutex_lock(&core_lock);
    live_diag_end_locked("the action button");                  /* (the audio test has Live's claim while it runs) */
    teardown_locked(0, LIVE_END_BUTTON, T_SEND, "the action button");
    pthread_mutex_unlock(&core_lock);
    return 1;
}

int live_hangup(const char *why)
{
    int held = !strcmp(why, "said hang up");                    /* core_transcript: core_lock is held there */
    int screen = !strcmp(why, "the screen");
    if (!held) pthread_mutex_lock(&core_lock);
    int test = live_diag_end_locked(screen ? "the screen" : "a stop");      /* the audio test, if it ran */
    pthread_mutex_lock(&lv); int had = s.st != S_READY || test; pthread_mutex_unlock(&lv);
    teardown_locked(0, screen ? LIVE_END_BUTTON : LIVE_END_STOP_WORD, T_SEND, why);
    if (!held) pthread_mutex_unlock(&core_lock);
    return had;
}

/* ---------------------------------------------------------------- the microphone */

/* lv held: a frame of the session's run to the bridge */
#define FILL_ARG ((void *)&s.filled)          /* emit's ARG for a silent frame of session_tick's (mic_fill) */
static void emit(void *arg, uint32_t seq, unsigned flags, const int16_t *pcm, float lv_db)
{
    (void)lv_db;
    if (arg != FILL_ARG) {
        long long now = mono_ms();
        if (s.filling) {
            fprintf(stderr, "live: session %u: the microphone back after %lld ms, %u frames of silence sent meanwhile\n",
                    s.id, now - s.fill_from, s.filled);
            s.filling = 0; s.filled = 0;
        }
        s.mic_at = now;
    }
    struct live_msg m = { .type = LIVE_T_MIC };
    m.u.audio.seq = seq; m.u.audio.flags = (uint8_t)((flags & LA_F_FAR ? LIVE_MIC_FAR : 0) | (flags & LA_F_DT ? LIVE_MIC_DOUBLE_TALK : 0));
    m.u.audio.pcm = (const uint8_t *)pcm;
    if (qpush(s.gen, &m, 1)) { s.mic_dropped++; counts.dropped_mic++; }
    else s.mic_sent++;
    double e = 0; for (int i = 0; i < LA_FRAME; i++) e += (double)pcm[i] * pcm[i];
    s.mic_pow += e / LA_FRAME / (32768.0 * 32768.0); s.mic_n++;
    s.dt = (flags & LA_F_DT) != 0;
}

/* call.c's call microphone thread (path "call"), its tx_mu held: a frame of micHfp after call.c's gate */
static void send_cb(const uint8_t *frame, size_t len, uint32_t seq, void *arg)
{
    (void)seq; (void)arg;
    if (len != LIVE_PCM_BYTES || core_muted()) return;
    int16_t f[LA_FRAME]; memcpy(f, frame, sizeof f);
    float far = call_far_level(); int own = core_own_sound(); long long now = mono_ms();
    pthread_mutex_lock(&lv);
    if (s.st == S_LIVE && s.path == MIC_CALL && mic.on) {
        if (!s.hfp_at) fprintf(stderr, "live: the call microphone (micHfp) from frame %u on\n", mic.seq);
        s.hfp_at = now;
        la_mic_other(&mic, atomic_load(&cap_n), f, far, own, now, emit, NULL);
    }
    pthread_mutex_unlock(&lv);
}

static void fake_wake_poll(void);

void live_capture(const int16_t *pcm, size_t n)
{
    if (!core || !core_local_wake) return;
    live_diag_capture(pcm, n);                                  /* the audio test's assistant microphone */
    uint64_t end = wake_fed();
    if (fake_wake) fake_wake_poll();
    if (!atomic_load(&on_)) return;
    if (ring.n != end - n) la_ring_at(&ring, end - n);         /* (switched on meanwhile: from here) */
    la_ring_put(&ring, pcm, n);
    atomic_store(&cap_n, ring.n);
    long long now = mono_ms();
    pthread_mutex_lock(&lv);
    if (s.st != S_STARTING && s.st != S_LIVE) { pthread_mutex_unlock(&lv); return; }
    uint32_t id = s.id;
    if (core_muted()) {                                         /* no microphone audio leaves a muted Echo */
        pthread_mutex_unlock(&lv);
        teardown(id, LIVE_END_MUTED, T_SEND, "the microphones are off");
        return;
    }
    if (s.mic_req) {                                            /* WAKE, then the run from before the wake word */
        int level100 = LIVE_DB_NONE, score = LIVE_DB_NONE; float kdb = 1;
        if (s.origin == LIVE_ORIGIN_WAKE && s.kw_end > s.kw_begin) {
            score = la_ring_snr(&ring, s.kw_begin, s.kw_end, &level100);
            kdb = level100 / 100.0f;
        }
        struct live_msg m = { .type = LIVE_T_WAKE };
        m.u.wake.session = s.id; m.u.wake.origin = (uint8_t)s.origin;
        m.u.wake.slot = s.origin == LIVE_ORIGIN_WAKE && s.slot >= 0 ? (uint8_t)s.slot : LIVE_U8_NONE;
        m.u.wake.whispered = LIVE_U8_NONE; m.u.wake.volume = (uint8_t)s.volume;
        m.u.wake.score = (int16_t)(score < -32767 ? -32767 : score > 32767 ? 32767 : score);
        m.u.wake.level = (int16_t)(level100 < -32767 ? (level100 == LIVE_DB_NONE ? LIVE_DB_NONE : -32767) : level100 > 32767 ? 32767 : level100);
        if (score == LIVE_DB_NONE) m.u.wake.score = LIVE_DB_NONE;
        live_text_clean(m.u.wake.phrase, sizeof m.u.wake.phrase, s.phrase);
        qpush(s.gen, &m, 0);
        s.wake_sent = 1; s.mic_req = 0; s.t_sent = now;          /* accept_ms counts from here (docs/live.md) */
        s.from = la_mic_start(&mic, &ring, s.from, LIVE_BACKLOG_MAX, s.level, kdb, callmic_echo_cap());
        if (s.origin == LIVE_ORIGIN_WAKE)
            fprintf(stderr, "live: session %u: the microphone from %lld ms before the wake word's end, %llu ms at once\n", s.id,
                    (long long)((int64_t)s.kw_end - (int64_t)s.from) * 1000 / LA_RATE, (unsigned long long)(ring.n - s.from) * 1000 / LA_RATE);
        else fprintf(stderr, "live: session %u: the microphone from the bridge's START on\n", s.id);
    }
    int live = s.st == S_LIVE, own = core_own_sound(), align = !live && s.origin == LIVE_ORIGIN_WAKE;
    float far = live ? call_far_level() : -100;
    if (live && s.path == MIC_CALL && s.hfp_at && now - s.hfp_at < HFP_STALE_MS) la_mic_skip(&mic, &ring);
    else la_mic_run(&mic, &ring, far, own, live, now, emit, NULL);
    /* the bridge's audio ducked while the person talks over the model, or an announcement plays */
    int audible = live && now < s.audible_until;
    if (s.own_accept && (!own || now - s.t_accept >= LA_OWN_PASS * 20)) s.own_accept = 0;
    float g = live ? la_down_gain(&down, s.dt, audible, own && !s.own_accept, now) : 1;
    int ducked = g < 1, duck_changed = ducked != s.ducked;
    s.ducked = ducked;
    if (duck_changed) atomic_store(&down_q16, (int)lroundf(g * 65536));
    /* listening mode: the request before ACCEPT; then while this side talks (call.c's rule) */
    int want = !live || now < mic.up.near_until, listen_changed = 0;
    if (want != s.listen && now - s.listen_at >= LISTEN_MIN_MS) { s.listen = want; s.listen_at = now; listen_changed = 1; }
    pthread_mutex_unlock(&lv);
    /* the aligner places the word's end as for upstream's run (its window filled, once): the fallback's replay */
    if (align) core->align_ahead();
    if (duck_changed || listen_changed) {
        pthread_mutex_lock(&core_lock);
        pthread_mutex_lock(&lv); int same = s.id == id && (s.st == S_STARTING || s.st == S_LIVE); pthread_mutex_unlock(&lv);
        if (same && duck_changed) { core->mix_apply(); fprintf(stderr, "live: the model %s\n", ducked ? "ducked (the person talks over it, or an announcement)" : "back to its level"); }
        if (same && listen_changed) afe_listening(want);
        pthread_mutex_unlock(&core_lock);
    }
}

/* ---------------------------------------------------------------- tests: detections from a file */

/* HASSMIC_FAKE_WAKE=<file>: lines "<slot> <KEYWORD> [at <sample>] [ms <length>]" (or "clock": the sample now, in
 * the log), one taken per block once the
 * capture is 128 ms past its end (as late as Pryon accepts one): main.c's on_wake gets it as from the engine, with
 * the begin and end on the engine's clock (at: the end, else the block's end less 128 ms; length: 600 ms).  The file
 * is rewritten without the line taken, removed after the last.  Whether or not Live is on */
static void fake_wake_poll(void)
{
    char buf[1024], kw[32]; int slot, len = 600; unsigned long long at = 0; FILE *f;
    if (access(fake_wake, F_OK) || !(f = fopen(fake_wake, "r"))) return;
    size_t n = fread(buf, 1, sizeof buf - 1, f); fclose(f); buf[n] = 0;
    char *nl = strchr(buf, '\n'), *rest = nl ? nl + 1 : buf + n;
    if (nl) *nl = 0;
    if (!strncmp(buf, "clock", 5)) {                   /* the capture's sample now, for the test's clock */
        fprintf(stderr, "live: test clock: sample %llu\n", (unsigned long long)wake_fed());
        if (*rest) { char tmp[300]; snprintf(tmp, sizeof tmp, "%s.new", fake_wake); FILE *o = fopen(tmp, "w"); if (o) { fputs(rest, o); fclose(o); rename(tmp, fake_wake); } }
        else unlink(fake_wake);
        return;
    }
    if (sscanf(buf, "%d %31s", &slot, kw) != 2 || slot < 0 || slot > 1) { unlink(fake_wake); return; }
    const char *a = strstr(buf, " at "), *m = strstr(buf, " ms ");
    if (a) at = strtoull(a + 4, NULL, 10);
    if (m) len = atoi(m + 4);
    uint64_t now = wake_fed(), lag = LA_RATE * 128 / 1000, need = lag + (uint64_t)len * LA_RATE / 1000;
    if (now < need || (at && now < at + lag)) return;      /* (the capture has the word and Pryon's lag) */
    uint64_t e = at ? at : now - lag;
    if (*rest) { char tmp[300]; snprintf(tmp, sizeof tmp, "%s.new", fake_wake); FILE *o = fopen(tmp, "w"); if (o) { fputs(rest, o); fclose(o); rename(tmp, fake_wake); } }
    else unlink(fake_wake);
    uint64_t b = e > (uint64_t)len * LA_RATE / 1000 ? e - (uint64_t)len * LA_RATE / 1000 : 0;
    fprintf(stderr, "live: test detection: slot %d %s, samples %llu-%llu\n", slot, kw, (unsigned long long)b, (unsigned long long)e);
    core->on_wake(slot, kw, b, e);
}

/* ---------------------------------------------------------------- the link thread */

struct conn {
    int fd; unsigned gen;
    long long t0, rx_at, tx_at;
    long long stuck_at;                         /* since then nothing of obuf moved (0: it moves, or is empty) */
    char addr[INET_ADDRSTRLEN]; uint32_t ip;
    int keyed;                                  /* in its handshake: its message 1 authenticated, answered */
    uint8_t hs1[2 + LIVE_HS_LEN]; size_t hs_n;  /* the first bytes as they came: message 1, its ephemeral key */
    uint8_t obuf[OBUF]; size_t olen, ooff;
    struct live_link link;
};
static struct conn pend[PEND_MAX] = { [0 ... PEND_MAX - 1] = { .fd = -1 } }, est = { .fd = -1 };
static int ls = -1;
static uint32_t ping_token;
static uint8_t seen[SEEN_MAX][16]; static unsigned seen_n;     /* message 1s taken: their ephemeral keys' first bytes */

static int private_source(uint32_t a)           /* host order: private (RFC 1918), link-local, loopback */
{
    return (a & 0xff000000u) == 0x0a000000u || (a & 0xfff00000u) == 0xac100000u || (a & 0xffff0000u) == 0xc0a80000u ||
           (a & 0xffff0000u) == 0xa9fe0000u || (a & 0xff000000u) == 0x7f000000u;
}

/* A line about a connection in its handshake: one per SAY_MS, the rest counted into the next.  Anyone on the network
 * can make these happen as fast as it connects; the bridge's own (the wrong key: it waits 60 s between tries) and the
 * established link's are never more than that (O2 of the review, 2026-11-28) */
static void pend_say(const char *addr, const char *why)
{
    static long long said; static unsigned unsaid;
    long long now = mono_ms();
    if (said && now - said < say_ms) { unsaid++; return; }
    if (unsaid) fprintf(stderr, "live: a connection from %s closed: %s (%u more closed since the last line)\n", addr, why, unsaid);
    else fprintf(stderr, "live: a connection from %s closed: %s\n", addr, why);
    said = now; unsaid = 0;
}

static void conn_close(struct conn *c, const char *why)
{
    if (c->fd < 0) return;
    close(c->fd); c->fd = -1;
    live_link_wipe(&c->link);
    c->olen = c->ooff = 0; c->stuck_at = 0; c->keyed = 0; c->hs_n = 0;
    if (why && c == &est) fprintf(stderr, "live: the bridge's connection from %s closed: %s\n", c->addr, why);
    else if (why) pend_say(c->addr, why);
}

/* the established link is gone: its session ends as with a lost link (no lock held) */
static void est_lost(const char *why)
{
    if (est.fd < 0) return;
    unsigned gen = est.gen;
    conn_close(&est, why);
    pthread_mutex_lock(&lv);
    link_up = 0;
    int st = s.st; uint32_t id = s.id; int mine = s.gen == gen && st != S_READY;
    pthread_mutex_unlock(&lv);
    if (!mine) return;
    teardown(id, LIVE_END_LINK, T_LINK | (st == S_STARTING ? T_FALLBACK : st == S_LIVE ? T_ERROR : 0), why);
}

static int out_put(struct conn *c, const uint8_t *b, size_t n)  /* into the connection's buffer: 0, -1 no room */
{
    if (c->ooff && c->olen + n > sizeof c->obuf) { memmove(c->obuf, c->obuf + c->ooff, c->olen - c->ooff); c->olen -= c->ooff; c->ooff = 0; }
    if (c->olen + n > sizeof c->obuf) return -1;
    memcpy(c->obuf + c->olen, b, n); c->olen += n;
    return 0;
}

static int out_flush(struct conn *c)            /* what fits now: 0, -1 the connection failed */
{
    int moved = 0;
    while (c->ooff < c->olen) {
        ssize_t w = send(c->fd, c->obuf + c->ooff, c->olen - c->ooff, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (w < 0) {
            if (errno == EINTR) continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK) return -1;
            /* the socket's buffer is full: from now (or from the last time anything moved) the peer takes nothing,
             * which TAKE_MS bounds */
            if (moved || !c->stuck_at) c->stuck_at = mono_ms();
            return 0;
        }
        c->ooff += (size_t)w; c->tx_at = mono_ms(); moved = 1;
    }
    c->olen = c->ooff = 0; c->stuck_at = 0;
    return 0;
}

static int seal_put(struct conn *c, const struct live_msg *m)  /* 0; -1: no room; -2 the nonce is used up */
{
    uint8_t w[LIVE_WIRE_MAX];
    if (c->olen - c->ooff + LIVE_WIRE_MAX > sizeof c->obuf) return -1;
    size_t n = live_link_seal(&c->link, m, w, sizeof w);
    if (!n) return -2;
    out_put(c, w, n);
    return 0;
}

/* the queue into the established link's buffer, as far as it has room; slots of an older link are dropped */
static void q_drain(void)
{
    for (;;) {
        pthread_mutex_lock(&qmu);
        if (q_in == q_out) { pthread_mutex_unlock(&qmu); return; }
        struct qslot *o = &q[q_out % Q_SLOTS];
        if (est.fd < 0 || o->gen != est.gen) { q_out++; pthread_mutex_unlock(&qmu); continue; }
        if (est.olen - est.ooff + LIVE_WIRE_MAX > sizeof est.obuf) { pthread_mutex_unlock(&qmu); return; }
        struct live_msg m; uint8_t pt[LIVE_AUDIO_LEN]; size_t n = o->len;
        memcpy(pt, o->d, n); q_out++;
        pthread_mutex_unlock(&qmu);
        if (live_decode(pt, n, &m) != LIVE_OK || seal_put(&est, &m) == -2) { est_lost("the send nonce is used up"); return; }
    }
}

static void our_hello(struct live_hello *h)
{
    memset(h, 0, sizeof *h);
    h->version = LIVE_VERSION; h->min_version = LIVE_MIN_VERSION; h->role = LIVE_ROLE_ECHO;
    h->caps = (atomic_load(&start_ok) ? LIVE_CAP_START : 0) | (screen_words_on(-1) == 1 ? LIVE_CAP_CAPTION : 0);
    h->accept_ms = (uint16_t)atomic_load(&accept_ms);
    int ms = cap_s >= 0 ? cap_s : atomic_load(&max_min) * 60; h->max_session_s = (uint16_t)(ms > 65535 ? 65535 : ms);
    live_text_clean(h->name, sizeof h->name, core_name ? core_name : "");
    live_text_clean(h->model, sizeof h->model, board.codename ? board.codename : "");
    live_text_clean(h->software, sizeof h->software, "hassmic " VERSION_NAME);
}

static int conn_input(struct conn *c);
static int pend_n(void) { int n = 0; for (int i = 0; i < PEND_MAX; i++) n += pend[i].fd >= 0; return n; }

/* one connection from the listener: 1, or 0 when none was waiting */
static int do_accept(void)
{
    struct sockaddr_in a; socklen_t al = sizeof a;
    int fd = accept4(ls, (struct sockaddr *)&a, &al, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (fd < 0) return 0;
    char addr[INET_ADDRSTRLEN] = "?";
    inet_ntop(AF_INET, &a.sin_addr, addr, sizeof addr);
    if ((size_t)al < sizeof a || a.sin_family != AF_INET || !private_source(ntohl(a.sin_addr.s_addr))) {
        static long long said; static unsigned unsaid;
        close(fd);
        pthread_mutex_lock(&lv); counts.not_local++; pthread_mutex_unlock(&lv);
        long long now = mono_ms();
        if (!said || now - said > 10000) { fprintf(stderr, "live: a connection from %s, not a local address: closed (%u more since the last word)\n", addr, unsaid); said = now; unsaid = 0; }
        else unsaid++;
        return 1;
    }
    /* its place in the handshake (PEND_MAX above): a free one, else that of the oldest whose message 1 has not
     * authenticated, of its own address once that one has PEND_ADDR; never the place of one that authenticated */
    uint32_t ip = a.sin_addr.s_addr; int free_ = -1, mine = 0, old_mine = -1, old_any = -1;
    for (int i = 0; i < PEND_MAX; i++) {
        struct conn *c = &pend[i];
        if (c->fd < 0) { if (free_ < 0) free_ = i; continue; }
        mine += c->ip == ip;
        if (c->keyed) continue;
        if (c->ip == ip && (old_mine < 0 || c->t0 < pend[old_mine].t0)) old_mine = i;
        if (old_any < 0 || c->t0 < pend[old_any].t0) old_any = i;
    }
    int at = mine >= PEND_ADDR ? old_mine : free_ >= 0 ? free_ : old_any;
    if (at < 0) {
        close(fd);
        pthread_mutex_lock(&lv); counts.crowded++; pthread_mutex_unlock(&lv);
        pend_say(addr, "no place: the ones in their handshake have all authenticated");
        return 1;
    }
    struct conn *c = &pend[at];
    if (c->fd >= 0) conn_close(c, "a newer connection took its place in the handshake");
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof sndbuf);
#ifdef TCP_USER_TIMEOUT
    /* what we sent and the bridge never acknowledged for TAKE_MS: the kernel ends the connection (ETIMEDOUT).  Our
     * own TAKE_MS rule sees that only once the socket's buffer is full, ~4 s of MIC later; this sees it as it is */
    unsigned uto = (unsigned)take_ms; setsockopt(fd, IPPROTO_TCP, TCP_USER_TIMEOUT, &uto, sizeof uto);
#endif
    struct live_hello h; our_hello(&h);
    pthread_mutex_lock(&lv); uint8_t k[32]; memcpy(k, key, 32); pthread_mutex_unlock(&lv);
    c->fd = fd; c->t0 = c->rx_at = c->tx_at = mono_ms(); c->olen = c->ooff = 0; c->stuck_at = 0;
    c->ip = ip; c->keyed = 0; c->hs_n = 0;
    snprintf(c->addr, sizeof c->addr, "%s", addr);
    live_link_server(&c->link, k, &h);
    crypto_wipe(k, sizeof k);
    conn_input(c);                              /* its message 1 is likely here already: before another takes its place */
    return 1;
}

/* Message 1 with this ephemeral key (its first 16 bytes: random) came before since hassmic started: a replay.  Else it
 * is noted.  The link thread's */
static int seen_before(const uint8_t *e)
{
    for (unsigned i = 0; i < SEEN_MAX && i < seen_n; i++) if (!memcmp(seen[i], e, 16)) return 1;
    memcpy(seen[seen_n++ % SEEN_MAX], e, 16);
    return 0;
}

/* the bridge's HELLO came on connection C, in its handshake: it is the link now, the one before closed */
static void promote(struct conn *c, const struct live_hello *ph)
{
    if (est.fd >= 0) {
        pthread_mutex_lock(&lv); counts.replaced++; pthread_mutex_unlock(&lv);
        est_lost("replaced by a newer link");
    }
    est = *c;                                   /* (the link's keys move with it) */
    c->fd = -1; live_link_wipe(&c->link); c->olen = c->ooff = 0; c->stuck_at = 0; c->keyed = 0; c->hs_n = 0;
    pthread_mutex_lock(&lv);
    est.gen = ++link_gen; link_up = 1; next_id = 0; peer = *ph; link_since = mono_ms();
    snprintf(peer_addr, sizeof peer_addr, "%s", est.addr);
    link_caps = est.link.ours.caps; link_accept_ms = est.link.ours.accept_ms; link_max_s = est.link.ours.max_session_s;
    pthread_mutex_unlock(&lv);
    log_private("live: the bridge \"%s\" (%s, %s) linked from %s, version %d", ph->name, ph->model, ph->software, est.addr, est.link.version);
}

static void on_msg(const struct live_msg *m);
static int jb_waiting(void);
static int jb_count(const struct call_stats *st);

/* bytes for connection C: what the codec makes of them.  0, or -1: C is gone */
static int conn_input(struct conn *c)
{
    uint8_t buf[4096];
    for (int rounds = 0; rounds < 16; rounds++) {
        ssize_t r = recv(c->fd, buf, sizeof buf, MSG_DONTWAIT);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return 0;
        if (r <= 0) {
            char why[96]; snprintf(why, sizeof why, "a read failed (%s)", r ? strerror(errno) : "");
            if (c == &est) est_lost(r ? why : "the bridge closed it"); else conn_close(c, r ? why : "closed during its handshake");
            return -1;
        }
        c->rx_at = mono_ms();
        if (c != &est && !c->keyed && c->hs_n < sizeof c->hs1) {      /* message 1 as it came (its ephemeral key) */
            size_t k = sizeof c->hs1 - c->hs_n < (size_t)r ? sizeof c->hs1 - c->hs_n : (size_t)r;
            memcpy(c->hs1 + c->hs_n, buf, k); c->hs_n += k;
        }
        const uint8_t *p = buf; size_t n = (size_t)r;
        while (n) {
            struct live_event ev;
            int k = live_link_input(&c->link, &p, &n, &ev);
            if (k == LIVE_EV_NEED) break;
            if (k == LIVE_EV_SEND) {
                /* message 1 authenticated; one the Echo took before is someone's recording of it (the replay
                 * passes Noise NN's handshake): refused as another key is, and it never holds a keyed place */
                if (c != &est && c->hs_n >= 2 + 16 && seen_before(c->hs1 + 2)) {
                    static const uint8_t refusal[2];
                    (void)send(c->fd, refusal, sizeof refusal, MSG_DONTWAIT | MSG_NOSIGNAL);
                    pthread_mutex_lock(&lv); counts.refused++; pthread_mutex_unlock(&lv);
                    conn_close(c, "handshake refused: its message 1 came before (a replay)");
                    return -1;
                }
                if (c != &est) c->keyed = 1;
                out_put(c, ev.out, ev.out_len); if (out_flush(c)) { conn_close(c, "a write failed"); return -1; }
                continue;
            }
            if (k == LIVE_EV_CLOSE) {
                if (ev.out_len) { (void)send(c->fd, ev.out, ev.out_len, MSG_DONTWAIT | MSG_NOSIGNAL); }
                if (c != &est) { pthread_mutex_lock(&lv); counts.refused++; pthread_mutex_unlock(&lv); conn_close(c, ev.why); }
                else est_lost(ev.why);
                return -1;
            }
            if (k == LIVE_EV_SKIP) continue;
            if (c != &est) {                    /* the first message: the bridge's HELLO (the codec checked it) */
                if (ev.msg.type == LIVE_T_HELLO) { promote(c, &ev.msg.u.hello); c = &est; }
                continue;
            }
            on_msg(&ev.msg);
            if (est.fd < 0) return -1;          /* (a message that ended the link) */
        }
    }
    return 0;
}

/* core_lock taken here, then lv: the state the bridge says, where the core shows Live's (or nothing) */
static void apply_state(uint32_t id)
{
    pthread_mutex_lock(&core_lock);
    pthread_mutex_lock(&lv);
    int set = -1;
    if (s.id == id && s.st == S_LIVE && s.want != s.shown && (core_state() == (enum state)s.shown || core_state() == IDLE)) { set = s.want; s.shown = s.want; }
    pthread_mutex_unlock(&lv);
    if (set >= 0) core_set_state((enum state)set);
    pthread_mutex_unlock(&core_lock);
}

static void go_live(uint32_t id)
{
    int media = call_begin(LIVE_CALL, CALL_CODEC_PCM, send_cb, NULL);
    pthread_mutex_lock(&lv);
    int ok = media >= 0 && s.id == id && s.st == S_STARTING;
    /* (mic.up.own_pass: the wake sound may still play, a bridge that ACCEPTs at once: the request over it is not
     * ducked as our own sound's echo, as it was not before ACCEPT; found by tests/fake_live_e2e.py, 240 ms cut) */
    if (ok) { s.media = media; s.st = S_LIVE; s.t_accept = s.spk_at = s.stats_at = s.spk_last = mono_ms(); atomic_store(&media_on, 1); mic.up.own_pass = LA_OWN_PASS; }
    /* a sound of ours that sounds at ACCEPT is the wake sound's end (on athena play_earcon returns 1.7 s after the
     * wake sound began: its player's close, 2026-11-28): not an announcement to duck the model's first words under,
     * for as long as the microphone lets it pass (LA_OWN_PASS) */
    if (ok) s.own_accept = core_own_sound();
    long long ms = s.t_accept - s.t_wake;
    pthread_mutex_unlock(&lv);
    if (!ok) {
        if (media >= 0) call_end(media);
        if (media < 0) teardown(id, LIVE_END_ERROR, T_SEND | T_FALLBACK, "no call media");
        return;
    }
    pthread_mutex_lock(&core_lock); core->mix_apply(); pthread_mutex_unlock(&core_lock);      /* the assistant's volume */
    fprintf(stderr, "live: session %u live, %lld ms after the wake word\n", id, ms);
}

static void start_asked(void)                   /* START: a session of the bridge's, if nothing else has the Echo */
{
    struct live_msg m; const char *why = NULL; int reason = LIVE_END_BUSY;
    static long long win; static int n;             /* (the link thread's) */
    long long now = mono_ms();
    pthread_mutex_lock(&lv); unsigned gen = link_gen; int caps = (int)link_caps; int st = s.st; pthread_mutex_unlock(&lv);
    /* the answers to a bridge that does not wait for them (one START at a time, docs/live.md) never take the queue's
     * reserve, which an END of a session needs, nor core_lock more than STARTS_PER_S times a second */
    if (now - win >= 1000) { win = now; n = 0; }
    /* the setting as it is now, not only what our HELLO said: the owner's "off" counts at once, not at the next link */
    if (!(caps & LIVE_CAP_START) || !atomic_load(&start_ok)) { end_msg(&m, 0, LIVE_END_ERROR, "START is not taken here (live_start_by_bridge is off)"); qpush(gen, &m, 1); return; }
    if (++n > STARTS_PER_S) { end_msg(&m, 0, LIVE_END_BUSY, "START again before its answer"); qpush(gen, &m, 1); return; }
    pthread_mutex_lock(&core_lock);
    if (st != S_READY) why = "a session runs";
    else if (core_muted()) { why = "the microphones are off"; reason = LIVE_END_MUTED; }
    else if (core_dnd(-1)) why = "do not disturb is on";
    else if (call_claimed()) why = "a call has the Echo";
    else if (core_timers_ringing(NULL, 0)) why = "a timer rings";
    else if (core_state() != IDLE) why = "the assistant is busy";
    else if (!start_locked(LIVE_ORIGIN_BRIDGE, -1, 0, 0, "")) why = "it cannot start now";
    pthread_mutex_unlock(&core_lock);
    if (why) { fprintf(stderr, "live: the bridge's START refused: %s\n", why); end_msg(&m, 0, reason, why); qpush(gen, &m, 1); }
}

static void on_msg(const struct live_msg *m)
{
    long long now = mono_ms();
    switch (m->type) {
    case LIVE_T_PING: { struct live_msg p = { .type = LIVE_T_PONG }; p.u.ping.token = m->u.ping.token; seal_put(&est, &p); break; }
    case LIVE_T_PONG: break;
    case LIVE_T_START: start_asked(); break;
    case LIVE_T_ACCEPT: {
        pthread_mutex_lock(&lv); int ok = s.st == S_STARTING && s.gen == est.gen && s.id == m->u.accept.session && s.wake_sent; uint32_t id = s.id; if (!ok) counts.ignored++; pthread_mutex_unlock(&lv);
        if (ok) go_live(id);
        break;
    }
    case LIVE_T_END: {
        pthread_mutex_lock(&lv);
        int match = s.gen == est.gen && s.id == m->u.end.session && m->u.end.session && s.wake_sent, st = s.st; uint32_t id = s.id;
        if (match && st == S_LIVE) {            /* its last words play out first (DRAIN), the microphone stops now */
            s.st = S_DRAIN; s.drain_at = now; mic.on = 0; s.bridge_ended = 1;
            last_end.reason = m->u.end.reason; snprintf(last_end.by, sizeof last_end.by, "bridge");
            live_text_clean(last_end.detail, sizeof last_end.detail, m->u.end.detail);
        }
        if (!match || (st != S_STARTING && st != S_LIVE)) counts.ignored++;
        /* the bridge's END of the session we ended ourselves a moment ago (both ends' rules at once: a stall both
         * ways): said, so the log tells what each side saw */
        int crossed = s.gen == est.gen && s.id == m->u.end.session && m->u.end.session && last_end.id == s.id && last_end.at && st == S_READY;
        char cdet[LIVE_DETAIL_MAX + 1]; snprintf(cdet, sizeof cdet, "%s", m->u.end.detail);
        pthread_mutex_unlock(&lv);
        if (crossed) fprintf(stderr, "live: session %u: the bridge's END (%s%s%s) crossed ours\n", m->u.end.session, live_reason_name(m->u.end.reason), cdet[0] ? ": " : "", cdet);
        if (match && st == S_STARTING) teardown(id, m->u.end.reason, T_BRIDGE | T_FALLBACK, m->u.end.detail);
        else if (match && st == S_LIVE) fprintf(stderr, "live: session %u: the bridge's END (%s): its last words play out\n", id, live_reason_name(m->u.end.reason));
        break;
    }
    case LIVE_T_SPK: {
        struct call_stats cs; call_stats(&cs);      /* (call.c's lock: before lv) */
        int waiting = jb_count(&cs);
        pthread_mutex_lock(&lv);
        int ok = s.st == S_LIVE && s.gen == est.gen, media = s.media, was_playing = atomic_load(&playing), now_playing = was_playing;
        int play = 1, slipped = 0, slip_n[2] = { 0, 0 }; uint32_t at = m->u.audio.seq; long long stalled = 0; uint32_t sid = s.id;
        if (ok) {
            int newest = s.spk_rx == 0 || (int32_t)(m->u.audio.seq - s.spk_hi) > 0;
            s.spk_rx++; s.spk_at = now;
            if (s.spk_rx > 1 && (int32_t)(m->u.audio.seq - s.spk_hi) <= -32) s.spk_old++;      /* (call.c JB: past it) */
            if (newest) s.spk_hi = m->u.audio.seq;
            /* the bridge's clock against the Voip stream's: a FILL frame left out or played twice (la_slip) */
            play = la_slip(&s.slip, m->u.audio.seq, (m->u.audio.flags & LIVE_SPK_FILL) != 0, newest, waiting + (int)s.guard.n, &at);
            if (play != 1) { counts.slips++; if (play) s.slip_twice++; else s.slip_out++; }
            /* (said once a second at most: a burst after a stall, or the playout not started yet, leaves out a FILL
             * frame per frame that comes while LA_SLIP_HI wait; only silence goes, the model's words never) */
            if ((s.slip_out || s.slip_twice) && now - s.slip_said >= SLIP_SAY_MS) {
                slipped = 1; slip_n[0] = s.slip_out; slip_n[1] = s.slip_twice; s.slip_out = s.slip_twice = 0; s.slip_said = now;
            }
            /* FILL: nothing of the model's is audible in it, whatever its bytes are: played as silence (docs/live.md) */
            static const int16_t silence[LA_FRAME]; int16_t pcm[LA_FRAME]; int32_t shift;
            if (m->u.audio.flags & LIVE_SPK_FILL) memcpy(pcm, silence, sizeof pcm); else memcpy(pcm, m->u.audio.pcm, sizeof pcm);
            for (int k = 0; k < play; k++) {        /* (2: the FILL frame twice, the second right after) */
                uint32_t q = k ? at + 1 : at;
                int r = la_guard_put(&s.guard, &q, newest, k || (m->u.audio.flags & LIVE_SPK_FILL), cs.played, k ? silence : pcm, &shift);
                if (shift) { la_slip_shift(&s.slip, r == 2 ? m->u.audio.seq + 1 : m->u.audio.seq, shift); if (!k && r != 2) at = q; }
                if (r == 2) break;                  /* (its second, if it had one, goes too) */
                if (r > 0) call_rx(media, q, (const uint8_t *)(k ? silence : pcm), LIVE_PCM_BYTES);     /* (lv > ml) */
            }
            if (now - s.spk_last > s.gap_max) s.gap_max = now - s.spk_last;
            if (now - s.spk_last >= LIVE_STALL_MS) { stalled = now - s.spk_last; s.stalls++; if (stalled > s.stall_max) s.stall_max = stalled; }
            s.spk_last = now;
            if (!(m->u.audio.flags & LIVE_SPK_FILL)) s.audible_until = now + AUDIBLE_MS;
            const int16_t *p = (const int16_t *)(const void *)m->u.audio.pcm; double e = 0;
            for (int i = 0; i < LA_FRAME && !(m->u.audio.flags & LIVE_SPK_FILL); i++) { int16_t v; memcpy(&v, p + i, 2); e += (double)v * v; }
            s.spk_pow += e / LA_FRAME / (32768.0 * 32768.0) * (s.ducked ? 0.0631 : 1); s.spk_n++;
            now_playing = now < s.audible_until;
            atomic_store(&playing, now_playing);
        } else counts.ignored++;
        pthread_mutex_unlock(&lv);
        /* a stall the session rode out (docs/live.md "Timing"): the playout concealed it, what came meanwhile
         * comes now at once and plays whole, later (la_guard), the silence in it left out (la_slip) */
        if (stalled) fprintf(stderr, "live: session %u: no audio from the bridge for %lld ms (the link stalled), then it came again: %d waiting\n", sid, stalled, waiting);
        if (slipped) fprintf(stderr, "live: the bridge's clock against the speaker's: FILL frames left out %d, played twice %d (%d waiting)\n", slip_n[0], slip_n[1], waiting);
        if (ok && now_playing != was_playing) {
            core->playback_hint();
            fprintf(stderr, now_playing ? "live: the model's audio plays (the wake word's playback hint on)\n" : "live: the model is quiet (the playback hint off)\n");
        }
        break;
    }
    case LIVE_T_STATE: {
        int st = m->u.state.state == LIVE_STATE_LISTENING ? LISTENING : m->u.state.state == LIVE_STATE_THINKING ? THINKING
               : m->u.state.state == LIVE_STATE_SPEAKING ? SPEAKING : -1;
        pthread_mutex_lock(&lv);
        int ok = st >= 0 && s.st == S_LIVE && s.gen == est.gen, changed = ok && s.want != st && now - s.state_at >= STATE_MS;
        uint32_t id = s.id;
        if (ok) s.want = st; else counts.ignored++;
        if (changed) s.state_at = now;
        pthread_mutex_unlock(&lv);
        /* core_lock only for a change, STATE_MS apart at most: a bridge that sends its state 1000 times a second must
         * not keep the core's lock busy; one that came sooner is shown by session_tick's keep (KEEP_MS) */
        if (changed) apply_state(id);
        break;
    }
    case LIVE_T_CAPTION: {
        int r = m->u.caption.role == LIVE_CAPTION_USER ? 0 : m->u.caption.role == LIVE_CAPTION_ASSISTANT ? 1 : -1;
        pthread_mutex_lock(&lv);
        int ok = r >= 0 && s.st == S_LIVE && s.gen == est.gen && (link_caps & LIVE_CAP_CAPTION), show = 0;
        char text[LIVE_CAPTION_MAX + 1];
        if (ok) {
            snprintf(s.cap[r].text, sizeof s.cap[r].text, "%s", m->u.caption.text);
            if ((m->u.caption.flags & LIVE_CAPTION_FINAL) || now - s.cap[r].at >= CAPTION_MS) { show = 1; s.cap[r].at = now; s.cap[r].pending = 0; snprintf(text, sizeof text, "%s", s.cap[r].text); }
            else s.cap[r].pending = 1;
        } else counts.ignored++;
        pthread_mutex_unlock(&lv);
        if (show) screen_words(r ? SCREEN_WORDS_REPLY : SCREEN_WORDS_HEARD, text);
        break;
    }
    default: break;                             /* (HELLO twice: the codec closed the link) */
    }
}

/* frames in call.c's jitter buffer: what came, less what came too late, less what played of it (exact: la_guard keeps
 * its playout from ever skipping ahead, which counted what it passed over nowhere) */
static int jb_count(const struct call_stats *st)
{
    long w = (long)st->rx - (long)st->late - ((long)st->played - (long)st->lost);
    return w > 0 ? (int)w : 0;
}
static int jb_waiting(void) { struct call_stats st; call_stats(&st); return jb_count(&st); }
static int guard_n(void) { pthread_mutex_lock(&lv); int n = (int)s.guard.n; pthread_mutex_unlock(&lv); return n; }

/* lv held: what the guard held back that may go now (the playout moved on) */
static void guard_feed(const struct call_stats *cs)
{
    uint32_t at; int16_t pcm[LA_FRAME]; int32_t shift;
    while ((s.st == S_LIVE || s.st == S_DRAIN) && s.media >= 0 && la_guard_pop(&s.guard, cs->played, &at, pcm, &shift)) {
        if (shift) la_slip_shift(&s.slip, s.spk_hi + 1, shift);     /* (the frames still to come: as those held) */
        call_rx(s.media, at, (const uint8_t *)pcm, LIVE_PCM_BYTES);
    }
}

/* once a second while live: STATS (counters since WAKE, levels over the second) */
static void stats_send(void)
{
    struct call_stats cs; call_stats(&cs);
    int w = jb_count(&cs);
    pthread_mutex_lock(&lv);
    w += (int)s.guard.n;                        /* (what the guard holds waits too) */
    struct live_msg m = { .type = LIVE_T_STATS }; struct live_stats *t = &m.u.stats; long long now = mono_ms();
    t->t_ms = (uint32_t)(now - (s.t_sent ? s.t_sent : s.t_wake));
    t->mic_db = s.mic_n ? (int16_t)lround(1000 * log10(s.mic_pow / s.mic_n + 1e-10)) : LIVE_DB_NONE;
    t->spk_db = s.spk_n ? (int16_t)lround(1000 * log10(s.spk_pow / s.spk_n + 1e-10)) : LIVE_DB_NONE;
    t->echo_db = (int16_t)lround(la_up_echo_db(&mic.up) * 100);
    t->jb_depth = (uint16_t)(w > 65535 ? 65535 : w);
    t->gap_max_ms = (uint16_t)(s.gap_max > 65535 ? 65535 : s.gap_max);
    t->flags = s.ducked ? LIVE_STATS_DUCKING : 0;
    t->mic_sent = s.mic_sent; t->mic_dropped = s.mic_dropped; t->spk_rx = s.spk_rx;
    /* lost: numbers that never played, concealed in their place or passed over by the guard to close a gap the
     * playout had concealed already; late: came after their turn, too far behind to place, or with no room to wait */
    t->spk_played = cs.played; t->spk_lost = cs.lost + s.guard.closed; t->spk_late = cs.late + s.spk_old + s.guard.dropped + s.guard.twice;
    s.mic_pow = s.spk_pow = 0; s.mic_n = s.spk_n = 0; s.gap_max = 0;
    /* queued under lv, as long as the session is the one counted: with lv let go first, an end and the next start
     * could come in between and put this STATS behind that END, or the next session's WAKE (docs/live.md: nothing of
     * a session after its END) */
    if (s.st == S_LIVE) qpush(s.gen, &m, 0);
    pthread_mutex_unlock(&lv);
}

/* lv held: the microphone's gaps closed with silence (MIC_FILL_MS); how long it was gone when a gap begins, else 0 */
static long long mic_fill(int st, long long now)
{
    static const int16_t silence[LA_FRAME];
    long long began = 0;
    if (!((st == S_STARTING && s.wake_sent) || st == S_LIVE) || !mic.on || !s.mic_at) return 0;
    if (!s.filling) {
        if (now - s.mic_at < MIC_FILL_MS) return 0;
        s.filling = 1; s.fill_from = s.mic_at; s.filled = 0; s.fills++; began = now - s.mic_at;
    }
    /* a frame for each 20 ms since the last, numbered on: the bridge's timeline stays the room's */
    for (int k = 0; now - s.mic_at >= LA_FRAME * 1000 / LA_RATE && k < 64; k++) {
        emit(FILL_ARG, mic.seq++, 0, silence, -100);
        s.mic_at += LA_FRAME * 1000 / LA_RATE; s.filled++;
    }
    return began;
}

/* the session's clocks (no lock held): what is due now */
static void session_tick(void)
{
    long long now = mono_ms();
    struct call_stats cs; call_stats(&cs);      /* (call.c's lock: before lv) */
    pthread_mutex_lock(&lv);
    guard_feed(&cs);
    int st = s.st, keep = 0, cap_show[2] = { 0, 0 }, falls = 0; uint32_t id = s.id;
    /* from WAKE sent (the capture thread's next block); a capture that never came: a second more, then all the same */
    int timeout = st == S_STARTING && ((s.t_sent && now - s.t_sent >= s.accept) || now - s.t_wake >= s.accept + 1000);
    /* and before main.c's ring loses the word's end, which the fallback replays from (a trigger late after a long
     * arbitration round): the Echo's timer is the one that counts (docs/live.md) */
    if (st == S_STARTING && s.origin == LIVE_ORIGIN_WAKE && atomic_load(&cap_n) > s.kw_end + REPLAY_KEEP) timeout = 1;
    long long silent = st == S_LIVE ? now - s.spk_at : 0; int loss = silent >= loss_ms;
    int capped = (st == S_STARTING || st == S_LIVE) && s.max_s && now - s.t_wake >= (long long)s.max_s * 1000;
    int stats = st == S_LIVE && now - s.stats_at >= LIVE_STATS_MS;
    int drain_at = st == S_DRAIN ? (int)(now - s.drain_at) : -1;
    if (stats) s.stats_at += LIVE_STATS_MS;
    if (st == S_LIVE && now - s.keep_at >= KEEP_MS) { keep = 1; s.keep_at = now; }
    char text[2][LIVE_CAPTION_MAX + 1];
    for (int r = 0; r < 2 && st == S_LIVE; r++)
        if (s.cap[r].pending && now - s.cap[r].at >= CAPTION_MS) { cap_show[r] = 1; s.cap[r].pending = 0; s.cap[r].at = now; snprintf(text[r], sizeof text[r], "%s", s.cap[r].text); }
    if (st == S_LIVE && atomic_load(&playing) && now >= s.audible_until) { atomic_store(&playing, 0); falls = 1; }
    int dreason = last_end.reason; char ddetail[LIVE_DETAIL_MAX + 1]; snprintf(ddetail, sizeof ddetail, "%s", last_end.detail);
    long long fill_began = mic_fill(st, now);
    pthread_mutex_unlock(&lv);
    if (fill_began) fprintf(stderr, "live: session %u: no microphone audio for %lld ms (the capture stands still), silence to the bridge meanwhile\n", id, fill_began);
    if (falls) { core->playback_hint(); fprintf(stderr, "live: the model is quiet (the playback hint off)\n"); }
    for (int r = 0; r < 2; r++) if (cap_show[r]) screen_words(r ? SCREEN_WORDS_REPLY : SCREEN_WORDS_HEARD, text[r]);
    if (timeout) { teardown(id, LIVE_END_TIMEOUT, T_SEND | T_FALLBACK, "no ACCEPT in time"); return; }
    if (capped) { teardown(id, LIVE_END_CAP, T_SEND, "the Echo's longest session"); return; }
    if (loss) {
        /* LIVE_LOSS_MS without SPK: the link is gone (a stall under it is ridden out: the SPK handler).  The detail names
         * the time, so the log and the page's "Last session" say who ended it and on what */
        char why[64]; snprintf(why, sizeof why, "no audio from the bridge for %.1f s", (double)silent / 1000);
        teardown(id, LIVE_END_LINK, T_SEND | T_ERROR, why); return;
    }
    if (stats) stats_send();
    if (drain_at >= 0 && (drain_at >= DRAIN_MS || (jb_waiting() == 0 && !guard_n() && drain_at >= 60))) { teardown(id, dreason, T_BRIDGE, ddetail); return; }
    if (keep) {
        /* the state shown again where the core showed another and is idle now (an announcement's end, Home
         * Assistant's link lost); the pipeline's timeout never counts Live's states */
        pthread_mutex_lock(&core_lock);
        pthread_mutex_lock(&lv);
        int again = s.id == id && s.st == S_LIVE && ((core_state() == IDLE && !core_own_sound()) ||
                    (s.want != s.shown && core_state() == (enum state)s.shown)) ? s.want : -1;
        if (s.id == id && s.st == S_LIVE && core_state() == (enum state)s.shown) *core->state_since = time(NULL);
        if (again >= 0) s.shown = again;
        pthread_mutex_unlock(&lv);
        if (again >= 0) core_set_state((enum state)again);
        pthread_mutex_unlock(&core_lock);
    }
}

static int listen_open(void)
{
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0), one = 1;
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port), .sin_addr.s_addr = INADDR_ANY };
    if (fd < 0) return -1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (bind(fd, (struct sockaddr *)&a, sizeof a) || listen(fd, 4)) { close(fd); return -1; }
    return fd;
}

/* everything closed: the queue written out first as far as LIMIT ms allow (an END that was queued) */
static void close_all(int limit, const char *why)
{
    long long until = mono_ms() + limit;
    while (est.fd >= 0 && limit > 0) {
        q_drain();
        if (out_flush(&est) || est.ooff >= est.olen) break;
        int left = (int)(until - mono_ms());
        if (left <= 0) break;
        struct pollfd p = { est.fd, POLLOUT, 0 }; poll(&p, 1, left);
    }
    if (est.fd >= 0) est_lost(why);
    for (int i = 0; i < PEND_MAX; i++) conn_close(&pend[i], why);
    if (ls >= 0) { close(ls); ls = -1; fprintf(stderr, "live: not listening (%s)\n", why); }
    pthread_mutex_lock(&lv); listening_now = 0; pthread_mutex_unlock(&lv);
}

static void *link_main(void *arg)
{
    (void)arg;
    long long retry_at = 0;
    for (;;) {
        pthread_mutex_lock(&lv);
        int quit = thr_quit, want = atomic_load(&on_) && have_key && !thr_quit, keychg = key_changed;
        key_changed = 0;
        pthread_mutex_unlock(&lv);
        if (quit) {
            close_all(LIVE_SHUTDOWN_MS, "hassmic stops");
            pthread_mutex_lock(&lv); thr_done = 1; pthread_cond_broadcast(&done_cond); pthread_mutex_unlock(&lv);
            return NULL;
        }
        if (keychg) {
            pthread_mutex_lock(&lv); uint32_t id = s.id; int run = s.st != S_READY; pthread_mutex_unlock(&lv);
            if (run) teardown(id, LIVE_END_SHUTDOWN, T_SEND, "the Echo's key changed");
            close_all(200, "the key changed");
            continue;
        }
        if (!want) {
            if (ls >= 0 || est.fd >= 0 || pend_n()) close_all(200, "Live is off");
            struct pollfd p = { wake_fd[0], POLLIN, 0 };
            poll(&p, 1, 1000);
            char c[64]; while (read(wake_fd[0], c, sizeof c) > 0) {}
            continue;
        }
        long long now = mono_ms();
        if (ls < 0 && now >= retry_at) {
            ls = listen_open();
            if (ls < 0) { retry_at = now + 2000; fprintf(stderr, "live: cannot listen on TCP %d (%s), again in 2 s\n", port, strerror(errno)); }
            else { fprintf(stderr, "live: listening on TCP %d\n", port); pthread_mutex_lock(&lv); listening_now = 1; pthread_mutex_unlock(&lv); }
        }
        q_drain();
        struct pollfd p[3 + PEND_MAX]; int np = 0, il = -1, ip[PEND_MAX], ie = -1;
        p[np++] = (struct pollfd){ wake_fd[0], POLLIN, 0 };
        if (ls >= 0) { il = np; p[np++] = (struct pollfd){ ls, POLLIN, 0 }; }
        for (int i = 0; i < PEND_MAX; i++) {
            struct conn *c = &pend[i]; ip[i] = -1;
            if (c->fd >= 0) { ip[i] = np; p[np++] = (struct pollfd){ c->fd, (short)(POLLIN | (c->ooff < c->olen ? POLLOUT : 0)), 0 }; }
        }
        if (est.fd >= 0) { ie = np; p[np++] = (struct pollfd){ est.fd, (short)(POLLIN | (est.ooff < est.olen ? POLLOUT : 0)), 0 }; }
        pthread_mutex_lock(&lv); int busy = s.st != S_READY; pthread_mutex_unlock(&lv);
        int r = poll(p, (nfds_t)np, busy ? 20 : est.fd >= 0 || pend_n() ? 250 : 1000);
        if (r < 0 && errno != EINTR) usleep(10000);
        if (p[0].revents) { char c[64]; while (read(wake_fd[0], c, sizeof c) > 0) {} }
        /* the ones in their handshake first, then newcomers (O1: a message 1 that came is read before anyone can take
         * its place) */
        for (int i = 0; i < PEND_MAX; i++) {
            struct conn *c = &pend[i];
            if (ip[i] < 0 || c->fd < 0 || c->fd != p[ip[i]].fd || !p[ip[i]].revents) continue;
            if (p[ip[i]].revents & (POLLIN | POLLHUP | POLLERR)) conn_input(c);
            if (c->fd >= 0 && out_flush(c)) conn_close(c, "a write failed");
        }
        if (ie >= 0 && est.fd >= 0 && p[ie].revents & (POLLIN | POLLHUP | POLLERR)) conn_input(&est);
        if (il >= 0 && p[il].revents & POLLIN) for (int i = 0; i < ACCEPTS && ls >= 0; i++) if (!do_accept()) break;
        q_drain();
        if (est.fd >= 0 && out_flush(&est)) est_lost("a write failed");
        now = mono_ms();
        for (int i = 0; i < PEND_MAX; i++)
            if (pend[i].fd >= 0 && now - pend[i].t0 >= handshake_ms) conn_close(&pend[i], "no handshake and HELLO in time");
        if (est.fd >= 0 && now - est.rx_at >= dead_ms) est_lost("nothing from the bridge for too long");
        /* a bridge that takes nothing (stopped, its host gone without a FIN) while it sends: the link is let go rather
         * than held with every frame dropped until DEAD_MS, which its own sending keeps from coming */
        if (est.fd >= 0 && est.stuck_at && now - est.stuck_at >= take_ms) {
            char why[64]; snprintf(why, sizeof why, "the bridge took nothing for %d ms", take_ms); est_lost(why);
        }
        if (est.fd >= 0 && now - est.tx_at >= keepalive_ms) {
            struct live_msg m = { .type = LIVE_T_PING }; m.u.ping.token = ++ping_token;
            if (seal_put(&est, &m) == -2) est_lost("the send nonce is used up");
            else if (out_flush(&est)) est_lost("a write failed");
        }
        session_tick();
    }
}

static void thread_start(void)
{
    pthread_mutex_lock(&lv);
    int go = !thr_started && !thr_quit;
    if (go) thr_started = 1;
    pthread_mutex_unlock(&lv);
    if (!go) return;
    pthread_t t;
    if (pipe2(wake_fd, O_NONBLOCK | O_CLOEXEC) || pthread_create(&t, NULL, link_main, NULL)) {
        fprintf(stderr, "live: no link thread (%s)\n", strerror(errno));
        pthread_mutex_lock(&lv); thr_started = 0; pthread_mutex_unlock(&lv);
        return;
    }
    pthread_detach(t);
}

/* ---------------------------------------------------------------- start, shutdown, the page */

static void at_exit(void) { live_shutdown(); }

void live_start(const struct live_core *c)
{
    const char *e;
    if ((e = getenv("HASSMIC_LIVE_PORT"))) port = atoi(e);
    if ((e = getenv("HASSMIC_LIVE_TIMES"))) sscanf(e, "%d:%d:%d:%d:%d:%d:%d", &handshake_ms, &keepalive_ms, &dead_ms, &loss_ms, &cap_s, &say_ms, &take_ms);
    if ((e = getenv("HASSMIC_LIVE_QUEUE"))) { unsigned k = 0; sscanf(e, "%u:%d", &k, &sndbuf); if (k > Q_RESERVE && k <= Q_SLOTS) q_slots = k; }
    if (getenv("HASSMIC_LIVE_FORCE")) atomic_store(&on_, 1);     /* tests: the suites of upstream with Live on, no bridge */
    fake_wake = getenv("HASSMIC_FAKE_WAKE");
    s.st = S_READY; s.media = -1;
    live_callmic_hook = live_callmic_off;
    live_diag_init(c);
    core = c;
    atexit(at_exit);
    if (atomic_load(&on_)) { fprintf(stderr, "live: on\n"); enable(); }
}

void live_shutdown(void)
{
    pthread_mutex_lock(&lv); int run = thr_started && !thr_quit, sess = s.st != S_READY; uint32_t id = s.id; unsigned gen = s.gen; int sent = s.wake_sent; pthread_mutex_unlock(&lv);
    if (!run) return;
    if (sess) {
        /* the core's lock if it can be had soon (a thread may hold it on a slow write): else END alone */
        int got = 0;
        for (int i = 0; i < 20 && !(got = !pthread_mutex_trylock(&core_lock)); i++) usleep(10000);
        if (got) { teardown_locked(id, LIVE_END_SHUTDOWN, T_SEND, "hassmic stops"); pthread_mutex_unlock(&core_lock); }
        else if (sent) { struct live_msg m; end_msg(&m, id, LIVE_END_SHUTDOWN, "hassmic stops"); qpush(gen, &m, 0); }
    }
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += (LIVE_SHUTDOWN_MS + 100) * 1000000L; ts.tv_sec += ts.tv_nsec / 1000000000L; ts.tv_nsec %= 1000000000L;
    pthread_mutex_lock(&lv);
    thr_quit = 1;
    poke();
    while (!thr_done) if (pthread_cond_timedwait(&done_cond, &lv, &ts) == ETIMEDOUT) break;
    pthread_mutex_unlock(&lv);
}

static size_t jstr(char *o, size_t cap, const char *t)           /* a JSON string of text t (allowed texts only) */
{
    size_t n = 0;
    if (cap) o[n++] = '"';
    for (; *t && n + 7 < cap; t++) {
        unsigned char c = (unsigned char)*t;
        if (c == '"' || c == '\\') { o[n++] = '\\'; o[n++] = (char)c; }
        else if (c < 0x20) n += (size_t)snprintf(o + n, cap - n, "\\u%04x", c);
        else o[n++] = (char)c;
    }
    if (n < cap) o[n++] = '"';
    if (n < cap) o[n] = 0; else if (cap) o[cap - 1] = 0;
    return n < cap ? n : cap - 1;
}

size_t live_status_json(char *out, size_t cap)
{
    char a[200], b[200], c[200], d[80], w[80], det[300];
    long long now = mono_ms();
    pthread_mutex_lock(&lv);
    jstr(a, sizeof a, peer.name); jstr(b, sizeof b, peer.model); jstr(c, sizeof c, peer.software); jstr(d, sizeof d, peer_addr);
    jstr(w, sizeof w, word); jstr(det, sizeof det, last_end.detail);
    int n = snprintf(out, cap,
        "{\"on\":%s,\"key\":%s,\"port\":%d,\"listening\":%s,\"word\":%s,\"microphone\":\"%s\",\"max_minutes\":%d,\"start_wait_ms\":%d,"
        "\"link\":{\"up\":%s,\"name\":%s,\"model\":%s,\"software\":%s,\"address\":%s,\"version\":%d,\"since_s\":%lld},"
        "\"session\":{\"state\":\"%s\",\"id\":%u,\"origin\":%d,\"age_ms\":%lld,\"microphone\":\"%s\",\"mic_sent\":%u,\"mic_dropped\":%u,\"spk_rx\":%u,\"ducking\":%s},"
        "\"last_end\":{\"id\":%u,\"reason\":\"%s\",\"by\":\"%s\",\"detail\":%s,\"ago_s\":%lld},"
        "\"counts\":{\"sessions\":%u,\"fallbacks\":%u,\"refused\":%u,\"not_local\":%u,\"replaced\":%u,\"mic_dropped\":%u,\"ignored\":%u,\"crowded\":%u,\"slips\":%u}}",
        atomic_load(&on_) ? "true" : "false", have_key ? "true" : "false", port, listening_now ? "true" : "false", w,
        mic_names[atomic_load(&mic_path) ? 1 : 0], atomic_load(&max_min), atomic_load(&accept_ms),
        link_up ? "true" : "false", link_up ? a : "\"\"", link_up ? b : "\"\"", link_up ? c : "\"\"", link_up ? d : "\"\"",
        link_up ? (int)peer.version : 0, link_up ? (now - link_since) / 1000 : 0,
        st_names[s.st], s.st != S_READY ? s.id : 0, s.st != S_READY ? s.origin : 0, s.st != S_READY ? now - s.t_wake : 0,
        mic_names[s.path ? 1 : 0], s.mic_sent, s.mic_dropped, s.spk_rx, s.ducked ? "true" : "false",
        last_end.id, last_end.at ? live_reason_name(last_end.reason) : "", last_end.by, det, last_end.at ? (now - last_end.at) / 1000 : 0,
        counts.sessions, counts.fallbacks, counts.refused, counts.not_local, counts.replaced, counts.dropped_mic, counts.ignored,
        counts.crowded, counts.slips);
    pthread_mutex_unlock(&lv);
    return n < 0 ? 0 : (size_t)n < cap ? (size_t)n : cap ? cap - 1 : 0;
}
