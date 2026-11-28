/* hassmic Live, the Echo's side (docs/live.md): a full-duplex conversation with a realtime voice model through the
 * Live bridge, next to Home Assistant's Assist.  live.c listens for the bridge on TCP 28934 (live_proto.c's link),
 * runs a session as a call (call.c's claim, its PCM media, the Voip stream) on the wake word the owner chose, and
 * hands the request to Home Assistant with the same replay when a session does not start.
 *
 * Off by default.  Off, or without a key, nothing here opens a socket or starts a thread, and every hook below
 * returns at once with "not mine": hassmic is upstream's.  On without a bridge linked, every wake word is upstream's
 * as well.
 *
 * The hooks (each tagged live-hook, docs/live.md): main.c, call.c, settings.c call these and nothing else of live.c. */
#ifndef LIVE_H
#define LIVE_H
#include <stddef.h>
#include <stdint.h>
#include <time.h>
#include "sounds.h"

/* call.c's claim (call.h): Live's value beside CALL_DROPIN, CALL_HFP and CALL_PLUGIN + n, kept here so that call.h's
 * list stays upstream's */
#define LIVE_CALL 8

/* What live.c needs of main.c's own, handed over once by main() (live_start).  All but on_wake run as main.c runs
 * them elsewhere; the comments say under which lock */
struct live_core {
    void (*on_wake)(int slot, const char *keyword, uint64_t begin, uint64_t end);   /* tests: HASSMIC_FAKE_WAKE */
    void (*pipeline_start)(uint64_t from, int source);  /* lock held: Home Assistant's run with the replay from FROM */
    void (*sound)(enum sound s);                        /* any thread: a sound as its switch has it (the wake sound) */
    void (*playback_hint)(void);                        /* any thread: the wake word engine's playback hints again */
    void (*mix_apply)(void);                            /* lock held: the volumes and the streams' gains again */
    time_t *state_since;                                /* lock held: when the core's state began (its timeout) */
    const int *satellite_running;                       /* lock held: Home Assistant runs the voice assistant */
    long long *wake_cut_ms;                             /* lock held: when a wake word last cut something (its stop) */
    void (*led)(const char *op, const char *pattern);   /* lock held: one of the Echo's own ring patterns ("-s"/"-u") */
    long long *last_wake_ms;                            /* lock held (live.c's writes): when the wake word was heard */
    void (*align_ahead)(void);                          /* capture thread, no lock held: the wake word aligner's job */
    uint64_t *replay_from;                              /* lock held: the wake word whose end the aligner places (0: none) */
};

/* main(), once, after settings_load(): starts what the settings say (the listener and its thread only while Live is
 * on).  No lock held */
void live_start(const struct live_core *core);
/* SIGTERM's thread (main.c term_thread), before the plugins are stopped: a session ends with END shutdown, which is
 * written out within LIVE_SHUTDOWN_MS; the link closes.  No lock held.  (main()'s own end: atexit, the same) */
#define LIVE_SHUTDOWN_MS 300
void live_shutdown(void);

/* main.c trigger(), first thing under core_lock (touch: the action button; from: where the wake word ended; slot,
 * begin: the detection's, kw_slot and kw_begin).  1: Live took it (a session started, or the word is the session's
 * own and ignored): trigger ends there.  0: on as upstream; a session that ran ended first when this is the other
 * assistant's word (END wake_other), so that word's run starts with its own replay */
int  live_trigger(int touch, uint64_t from, int slot, uint64_t begin);
/* main.c pipeline_start(), core_lock held, before anything of the run: a session still running ends first (END
 * wake_other), as for the other assistant's wake word.  Home Assistant starts runs of its own (an announcement's
 * start_conversation, a question back): without this the two assistants listened at once, the microphone went to
 * both, and the run's end turned the front end's listening mode off under the session */
void live_run(void);
/* main.c on_wake(), after its keyword filter, on the detector's thread, no lock held: 1 drops the detection (it
 * coincided with the model's own voice and nobody talked over it: what the echo canceller left of the model saying a
 * wake word), 0 on as upstream.  Also notes each "stop" (keyword STOP) */
int  live_wake(int slot, const char *keyword, uint64_t begin, uint64_t end);
/* main.c core_call_button / core_call_hangup, for the claim's owner LIVE_CALL: the button and a "stop" end the session
 * at once (END button, END stop_word).  Not the lock, but for core_hangup's WHY "said hang up": core_transcript holds
 * core_lock there.  1: there was a session */
int  live_button(void);
int  live_hangup(const char *why);
/* main.c capture_thread, every block after the wake word engine had it (the engine's clock): the session's microphone,
 * and its end when the microphones are muted.  No lock held */
void live_capture(const int16_t *pcm, size_t n);
/* main.c mix_apply and on_volume: the Voip stream carries Live's audio, at the assistant's volume (not a call's), and
 * its gain is ducked by this much now (live_downlink_gain: 1, or -12 dB while the person talks over the model or an
 * announcement plays).  Lock held */
int   live_volume(void);
float live_downlink_gain(void);
/* main.c playback_hint: the model's audio plays (the wake word engine lowers its threshold, as for a reply) */
int  live_playing(void);
/* call.c callmic_thread: Live's call takes no call microphone (setting live_microphone "assistant").  Any thread.
 * Through call.c's own pointer, which live_start sets: call.c's unit tests link it without live.c */
int  live_callmic_off(void);
extern int (*_Atomic live_callmic_hook)(void);
/* audio_android.c want_hot, the capture thread every block (atomics only): Live takes the call microphone (on, with
 * live_microphone "call").  The assistant's capture stays on HOTWORD for as long, the one source Fire OS lets the call's
 * VOICE_COMMUNICATION recorder run beside: a session's ACCEPT then only opens that recorder, and the assistant's goes on
 * meanwhile (switched at ACCEPT, athena's one capture stood still 3.1 s, and 3.7 s again after the session's end) */
int  live_hot_hold(void);

/* settings.c's table.  Every row is Live's alone: what live.c keeps, saved in state/config by settings.c as every
 * other.  Lock held (settings.c's) */
/* live_start_wait (the Echo's accept_ms) at most: its fallback replays the request from the wake word's end out of
 * main.c's ring of 4 s (RING_SAMPLES), so the wait and the time to the session's start must fit in it.  The link allows
 * up to 10 s (docs/live.md HELLO); an Echo says 3000 at most */
#define LIVE_ECHO_ACCEPT_MAX_MS 3000
#define LIVE_SETTING_IDS LIVE_S_ON, LIVE_S_WORD, LIVE_S_MIC, LIVE_S_MAX_MIN, LIVE_S_ACCEPT, LIVE_S_START,
#define LIVE_SETTING_CASES case LIVE_S_ON: case LIVE_S_WORD: case LIVE_S_MIC: case LIVE_S_MAX_MIN: case LIVE_S_ACCEPT: case LIVE_S_START:
/* name, label, group, unit, type, min, max, exported, feature.  "live" opens a port and "live_start_by_bridge" lets
 * the bridge open the microphone: neither goes to another Echo with an export (as kiosk_dlna, kiosk_mic) */
#define LIVE_SETTING_ROWS \
    [LIVE_S_ON]      = { "live", "Live (experimental)", "Features", NULL, S_BOOL, 0, 1, 0, 0 }, \
    [LIVE_S_WORD]    = { "live_wake_word", "Wake word that starts Live", "Live", NULL, S_CHOICE, 0, 0, 1, 0 }, \
    [LIVE_S_MIC]     = { "live_microphone", "Live's microphone", "Live", NULL, S_CHOICE, 0, 0, 1, 0 }, \
    [LIVE_S_MAX_MIN] = { "live_max_minutes", "Longest Live session", "Live", "min", S_INT, 0, 240, 1, 0 }, \
    [LIVE_S_ACCEPT]  = { "live_start_wait", "Wait for the bridge before Home Assistant", "Live", "ms", S_INT, 500, LIVE_ECHO_ACCEPT_MAX_MS, 1, 0 }, \
    [LIVE_S_START]   = { "live_start_by_bridge", "The bridge may start a session", "Live", NULL, S_BOOL, 0, 1, 0, 0 },
int  live_setting_get(const char *name);
void live_setting_put(const char *name, int v);
int  live_setting_choices(const char *name, const char *const **names);

/* The settings page (web.c), any thread, no lock held or core_lock held: none of these takes core_lock.
 * live_status_json: {"on","key","port","listening","word","microphone","max_minutes","start_wait_ms","link":{...},
 *   "session":{...},"last_end":{...},"counts":{...}} (docs/live.md "The settings page's API"): the length written
 *   (cut at cap)
 * live_key_text: the key as the bridge takes it (standard base64, 44 characters), into out (45 bytes at least): 0, or
 *   -1 when there is none.  For the page alone: it is never logged, exported or sent to Home Assistant
 * live_key_new: a new key (the first, or another in place of the old one: the bridge linked with the old one is let
 *   go at once and refused after).  0, or -1 (err says why) */
size_t live_status_json(char *out, size_t cap);
int  live_key_text(char *out, size_t cap);
int  live_key_new(char *err, size_t cap);
/* core_lock held: the slot the Live word listens in now (0, 1), -1: it listens in none (not picked in Home Assistant,
 * or it did not load); -2: Live starts on every wake word; -3: no word chosen */
int  live_word_slot(void);
/* the last session's length, ms (WAKE to its end), -1: none since hassmic started.  Any thread */
long long live_last_ms(void);
#endif
