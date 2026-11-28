/* The Live link (docs/live.md "Link protocol"): hassmic's side of the encrypted TCP link to the Live bridge, which
 * connects to us and stays connected.  Two layers, neither of which owns a socket, a thread or any memory of its own:
 *
 *   live_encode / live_decode: one message <-> its plaintext (a type byte, then the fields, little-endian), every
 *   length checked.  Both directions' messages: the tests encode what only the bridge sends too.
 *
 *   struct live_link: the byte stream <-> messages, as the server (Noise responder): frames (a big-endian u16 length,
 *   then the body), the Noise NNpsk0 handshake (noise.c), the transport ciphers, and the rules that hold for the link
 *   as a whole (HELLO first and once, versions that meet, the types this side takes).  Bytes read from the socket go
 *   in (live_link_input), frames to write come out (live_link_seal); what a message means is the caller's (live.c).
 *
 * Network input is hostile: fixed sizes throughout, nothing read past what a frame holds, no allocation
 * (tests/unit/live_proto_test.c cuts, flips and garbles every message and frame under ASan and UBSan;
 * tests/live_vectors holds this codec and the Python one, tests/livelink.py, to the same bytes). */
#ifndef LIVE_PROTO_H
#define LIVE_PROTO_H
#include <stddef.h>
#include <stdint.h>
#include "noise.h"

#define LIVE_PORT        28934
#define LIVE_VERSION     1                      /* the newest version this side speaks */
#define LIVE_MIN_VERSION 1                      /* the oldest */
/* Noise's prologue: binds the handshake to this protocol, so a key that opens the Live link opens nothing else (the
 * ESPHome API's is "NoiseAPIInit\0\0"), whatever the key.  The same in every version: versions meet in HELLO */
#define LIVE_PROLOGUE    "hassmic-live-link"
#define LIVE_HS_LEN      48                     /* either handshake message: an ephemeral key, the tag of no payload */
#define LIVE_FRAME_MAX   4096                   /* a frame's body after the handshake, tag included (every version) */
#define LIVE_FRAME_MIN   (1 + NOISE_TAG)        /* the shortest: a type byte */
#define LIVE_PLAIN_MAX   (LIVE_FRAME_MAX - NOISE_TAG)    /* a message: type and fields */
#define LIVE_WIRE_MAX    (2 + LIVE_FRAME_MAX)            /* a whole frame on the wire */

/* Audio both ways: 16 kHz mono s16le, 20 ms a message (call.h's CALL_FRAME, CALL_PCM_BYTES) */
#define LIVE_RATE        16000
#define LIVE_SAMPLES     320
#define LIVE_PCM_BYTES   640

/* Times (docs/live.md "Timing") */
#define LIVE_HANDSHAKE_MS   5000    /* accept() to the bridge's HELLO */
#define LIVE_KEEPALIVE_MS   5000    /* nothing sent for this long: PING */
#define LIVE_DEAD_MS        15000   /* nothing received for this long: the link is closed */
#define LIVE_ACCEPT_MS      3000    /* WAKE to ACCEPT, the Echo's default (its HELLO says the one it uses) */
#define LIVE_ACCEPT_MIN_MS  500
#define LIVE_ACCEPT_MAX_MS  10000
#define LIVE_STALL_MS       1000    /* LIVE: no SPK (Echo) or no MIC (bridge) for this long: a stall, concealed and counted */
#define LIVE_LOSS_MS        5000    /* ... for this long ends the session (LINK; home Wi-Fi stalls 1-3 s: docs/live.md) */
#define LIVE_STATS_MS       1000    /* STATS while a session is live */
#define LIVE_BACKLOG_MAX    150     /* MIC frames (3 s) the Echo sends at once from the wake word's end */
#define LIVE_SPK_LEAD       5       /* SPK frames the bridge may send ahead of its 20 ms clock */

/* Message types.  0x0_: either way, 0x1_: Echo to bridge, 0x2_: bridge to Echo; 0x00 is never sent.  A later version
 * adds types in these ranges (0x05-0x0f, 0x13-0x1f, 0x25-0x2f) or above 0x2f; a receiver skips any it does not take */
enum {
    LIVE_T_HELLO = 0x01, LIVE_T_PING = 0x02, LIVE_T_PONG = 0x03, LIVE_T_END = 0x04,
    LIVE_T_WAKE = 0x10, LIVE_T_MIC = 0x11, LIVE_T_STATS = 0x12,
    LIVE_T_START = 0x20, LIVE_T_ACCEPT = 0x21, LIVE_T_SPK = 0x22, LIVE_T_STATE = 0x23, LIVE_T_CAPTION = 0x24,
};

enum { LIVE_ROLE_ECHO = 1, LIVE_ROLE_BRIDGE = 2 };
/* HELLO caps, the Echo's (the bridge defines none in version 1 and sends 0) */
#define LIVE_CAP_START   (1u << 0)      /* acts on START */
#define LIVE_CAP_CAPTION (1u << 1)      /* shows CAPTION (a screen with "Speech on screen" on) */

/* WAKE: what started the session; unknown values are taken as LIVE_ORIGIN_WAKE */
enum { LIVE_ORIGIN_WAKE = 1, LIVE_ORIGIN_BUTTON = 2, LIVE_ORIGIN_BRIDGE = 3 };
#define LIVE_U8_NONE     0xff           /* slot, whispered, volume: not known */
#define LIVE_DB_NONE     (-32768)       /* a level, score or estimate in 1/100 dB: not known */

#define LIVE_MIC_FAR         (1u << 0)  /* MIC: the bridge's audio plays, its echo may be in this frame */
#define LIVE_MIC_DOUBLE_TALK (1u << 1)  /* MIC: the echo suppressor let this frame through as the user talking over it */
#define LIVE_SPK_FILL        (1u << 0)  /* SPK: the bridge had no audio of the model's for this frame: silence */
#define LIVE_CAPTION_FINAL   (1u << 0)  /* CAPTION: the utterance is complete */
#define LIVE_STATS_DUCKING   (1u << 0)  /* STATS: the Echo ducks the bridge's audio, the user talks */

/* STATE; unknown values: the message is ignored */
enum { LIVE_STATE_LISTENING = 1, LIVE_STATE_THINKING = 2, LIVE_STATE_SPEAKING = 3 };
/* CAPTION roles; unknown values: the message is ignored */
enum { LIVE_CAPTION_USER = 1, LIVE_CAPTION_ASSISTANT = 2 };

/* END reasons; unknown values are taken as LIVE_END_NONE */
enum {
    LIVE_END_NONE = 0,          /* not said */
    LIVE_END_IDLE = 1,          /* bridge: nobody talked for its idle time */
    LIVE_END_BYE = 2,           /* bridge: the user said goodbye, the model answered */
    LIVE_END_BUTTON = 3,        /* Echo: the action button */
    LIVE_END_STOP_WORD = 4,     /* Echo: "<wake word>, stop" */
    LIVE_END_MUTED = 5,         /* Echo: the microphones were muted */
    LIVE_END_CAP = 6,           /* either: the session's hard limit, or the bridge's budget */
    LIVE_END_LINK = 7,          /* either: no SPK (Echo) or MIC (bridge) for LIVE_LOSS_MS */
    LIVE_END_FALLBACK = 8,      /* bridge: the session could not start; the Echo hands the request to Home Assistant */
    LIVE_END_ERROR = 9,         /* either: something failed */
    LIVE_END_WAKE_OTHER = 10,   /* Echo: the other assistant's wake word; Home Assistant gets the request */
    LIVE_END_TIMEOUT = 11,      /* Echo: no ACCEPT within its accept_ms; Home Assistant gets the request */
    LIVE_END_BUSY = 12,         /* Echo: START refused, the Echo is busy (a session, a call, a timer ringing) */
    LIVE_END_PROVIDER = 13,     /* bridge: the model's provider ended the session */
    LIVE_END_SHUTDOWN = 14,     /* either: Live was switched off, or the process stops */
};

/* Text fields: UTF-8 without U+0000-U+001F and U+007F-U+009F (safe for a log line and the screen), at most */
#define LIVE_NAME_MAX     64
#define LIVE_MODEL_MAX    32
#define LIVE_SOFTWARE_MAX 64
#define LIVE_PHRASE_MAX   64
#define LIVE_DETAIL_MAX   128
#define LIVE_CAPTION_MAX  960           /* the screen holds 999 (screen.c) */

/* Text arrays hold the text and its NUL */
struct live_hello {
    uint8_t version, min_version, role;
    uint32_t caps;
    uint16_t accept_ms, max_session_s;  /* the Echo's: how long it waits for ACCEPT, its own limit (0: none); the
                                         * bridge's: 0 and its own limit */
    char name[LIVE_NAME_MAX + 1], model[LIVE_MODEL_MAX + 1], software[LIVE_SOFTWARE_MAX + 1];
};
struct live_ping { uint32_t token; };                   /* PING and PONG */
struct live_end { uint32_t session; uint8_t reason; char detail[LIVE_DETAIL_MAX + 1]; };
struct live_wake {
    uint32_t session;
    uint8_t origin, slot, whispered, volume;            /* whispered 0/1; volume 0-100 */
    int16_t score, level;                               /* 1/100 dB: the detection's signal to noise, the talker */
    char phrase[LIVE_PHRASE_MAX + 1];
};
/* MIC and SPK.  pcm: LIVE_PCM_BYTES of s16le; decoded, it points into the buffer that was decoded */
struct live_audio { uint32_t seq; uint8_t flags; const uint8_t *pcm; };
struct live_stats {
    uint32_t t_ms;                                      /* since WAKE */
    int16_t mic_db, spk_db, echo_db;                    /* 1/100 dB over the last interval */
    uint16_t jb_depth, gap_max_ms;
    uint8_t flags;
    uint32_t mic_sent, mic_dropped, spk_rx, spk_played, spk_lost, spk_late;    /* since WAKE */
};
struct live_session { uint32_t session; };              /* ACCEPT */
struct live_state { uint8_t state; };
struct live_caption { uint8_t role, flags; char text[LIVE_CAPTION_MAX + 1]; };

struct live_msg {
    uint8_t type;
    union {
        struct live_hello hello;
        struct live_ping ping;
        struct live_end end;
        struct live_wake wake;
        struct live_audio audio;
        struct live_stats stats;
        struct live_session accept;
        struct live_state state;
        struct live_caption caption;
    } u;                                                /* START has no fields */
};

/* The longest plaintext of each type this version writes (a later version's may be longer, up to LIVE_PLAIN_MAX) */
#define LIVE_HELLO_MAX   (1 + 11 + 3 + LIVE_NAME_MAX + LIVE_MODEL_MAX + LIVE_SOFTWARE_MAX)
#define LIVE_AUDIO_LEN   (1 + 5 + LIVE_PCM_BYTES)       /* MIC, SPK: always this long */

enum { LIVE_OK = 0, LIVE_UNKNOWN = 1, LIVE_BAD = -1 };
/* Plaintext -> message.  LIVE_UNKNOWN: a type this version does not have (only m->type is set); LIVE_BAD: too short
 * for its type, a length past the end or over its field's limit, a text that is not allowed.  Bytes after the last
 * field this version knows are a later version's and are ignored.  Enum values and flags are not checked: what an
 * unknown one means is the receiver's (above) */
int    live_decode(const uint8_t *p, size_t n, struct live_msg *m);
/* Message -> plaintext into out (cap bytes): its length, 0 for an unknown type, a text too long or not allowed, or
 * too small a buffer */
size_t live_encode(const struct live_msg *m, uint8_t *out, size_t cap);
/* A text field's rule: UTF-8 (as Unicode defines it: no overlong forms, surrogates or values past U+10FFFF) without
 * U+0000-U+001F and U+007F-U+009F, and without what changes a text unseen: U+061C, U+200B-U+200F, U+2028, U+2029,
 * U+202A-U+202E, U+2066-U+2069, U+FEFF, U+E0000-U+E007F and the noncharacters (U+FDD0-U+FDEF, U+xFFFE, U+xFFFF).
 * 1: allowed */
int    live_text_ok(const char *s, size_t n);
/* in made allowed, into out (cap bytes, NUL included; out may be in): a control becomes a space, one of the unseen
 * ones above is dropped, a byte that is not UTF-8 '?', and it is cut at a character's end.  Its length */
size_t live_text_clean(char *out, size_t cap, const char *in);
const char *live_type_name(int type);       /* "HELLO", ...; "?" */
const char *live_reason_name(int reason);   /* "idle", ...; "none" for unknown ones too */

/* ---------------------------------------------------------------- the link, server side */

enum { LIVE_EV_NEED, LIVE_EV_SEND, LIVE_EV_MSG, LIVE_EV_SKIP, LIVE_EV_CLOSE };
struct live_event {
    int kind;
    const uint8_t *out; size_t out_len;     /* SEND: write these bytes now; CLOSE: write these (if any), then close */
    uint8_t type;                           /* MSG, SKIP */
    struct live_msg msg;                    /* MSG (its pcm valid until the next live_link_input) */
    const char *why;                        /* CLOSE: for the log */
};

/* Everything inside is the link's.  The receiving side (live_link_input) and the sending side (live_link_seal)
 * share nothing once the link is open: one thread may read while another sends; senders need a lock among
 * themselves (the nonce).  Tests may set hs.e_priv, hs.e_pub and hs.e_set after live_link_server() for a fixed
 * ephemeral key. */
enum { LIVE_LINK_HS, LIVE_LINK_HELLO, LIVE_LINK_OPEN, LIVE_LINK_DEAD };
struct live_link {
    int st;                                 /* the receiving side's: LIVE_LINK_* */
    int tx_open;                            /* the sending side's: set once with the peer's HELLO, before it returns
                                             * (a release store; live_link_open reads it with acquire) */
    int no_key;                             /* an all-zero PSK: every handshake is refused */
    uint8_t version;                        /* spoken on the link: the lower of both HELLOs' versions */
    uint8_t psk[32];
    struct noise_hs hs;
    struct noise_cs tx, rx;
    struct live_hello ours;                 /* sent right after the handshake's answer */
    size_t have;                            /* bytes of the frame being read, its length's two included */
    uint8_t in[LIVE_WIRE_MAX];
    uint8_t pt[LIVE_PLAIN_MAX];
    uint8_t out[2 + LIVE_HS_LEN + 2 + LIVE_HELLO_MAX + NOISE_TAG];
};

/* A link for a connection just accepted: the PSK (copied; all zero refuses every handshake) and our HELLO (copied;
 * its texts must be allowed, live_text_clean) */
void   live_link_server(struct live_link *l, const uint8_t psk[32], const struct live_hello *ours);
/* Bytes read: takes from *data (*len bytes) up to the end of one frame, moves both on and says what it made:
 *   LIVE_EV_NEED   all taken, no frame complete yet: read more
 *   LIVE_EV_SEND   the handshake went through: write ev->out (its answer and our HELLO); the bridge's HELLO is next
 *   LIVE_EV_MSG    a message of a type this side takes, well-formed: ev->msg (the bridge's HELLO first, once)
 *   LIVE_EV_SKIP   a message of a type this side does not take (a later version's, or the bridge's own): ignore it
 *   LIVE_EV_CLOSE  write ev->out_len bytes of ev->out (a refused handshake's empty frame), close: ev->why
 * Call again while *len is not 0.  Once CLOSE came every call is CLOSE (no bytes). */
int    live_link_input(struct live_link *l, const uint8_t **data, size_t *len, struct live_event *ev);
int    live_link_open(const struct live_link *l);   /* the bridge's HELLO came: messages may be sent */
/* A message as a frame for the wire, into out (cap bytes, LIVE_WIRE_MAX always do): its length; 0: not open, not a
 * message live_encode writes, or the send nonce is used up (close the link) */
size_t live_link_seal(struct live_link *l, const struct live_msg *m, uint8_t *out, size_t cap);
void   live_link_wipe(struct live_link *l);         /* keys and all: the connection is gone.  Then dead: every
                                                     * live_link_input is CLOSE until live_link_server again */

#endif
