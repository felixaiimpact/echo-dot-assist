/* src/hassmic/live_proto.c for tests/unit/live_proto_ref.py, which holds it to the Python reference (tests/livelink.py):
 *   live_proto_peer codec       hex plaintexts on stdin, one a line: "ok <hex written again>", "unknown <type>", "bad"
 *   live_proto_peer text        hex byte strings on stdin: "1" if a text field may hold them, else "0"
 *   live_proto_peer clean       "<cap> <hex>" on stdin: the text cleaned (live_text_clean) into cap bytes, in hex
 *   live_proto_peer stream <psk hex> <ephemeral hex>
 *                               connections' bytes on stdin, what the link made of them out (stream() says how)
 *   live_proto_peer serve <psk hex> <n>
 *                               an Echo with a script: listens on 127.0.0.1 (prints "port <n>"), takes n connections one
 *                               after the other and says what came, "c<i> <what>" a line.  On the bridge's HELLO it
 *                               sends WAKE 1 and MIC 0-2; ACCEPT: STATS; SPK k: MIC 3 + k with its PCM and FAR; PING:
 *                               PONG; START: END 0 BUSY; END: PING 0x5a5a, whose PONG ends the connection.
 * All I/O is here; the link is live_proto.c's (feed bytes in, frames out), as live.c will use it. */
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <unistd.h>
#include "live_proto.h"
#include "../../src/third_party/monocypher.h"

void ws_random(void *out, size_t len)
{
    if (getrandom(out, len, 0) != (ssize_t)len) abort();
}

static size_t unhex(const char *s, uint8_t *out, size_t cap)
{
    size_t n = 0; unsigned v;
    while (n < cap && s[0] && s[1] && s[0] != '\n' && sscanf(s, "%2x", &v) == 1) { out[n++] = (uint8_t)v; s += 2; }
    return n;
}
static void puthex(const uint8_t *p, size_t n) { for (size_t i = 0; i < n; i++) printf("%02x", p[i]); }

static int codec(void)
{
    static char line[2 * LIVE_PLAIN_MAX + 64]; static uint8_t in[LIVE_PLAIN_MAX], out[LIVE_PLAIN_MAX];
    while (fgets(line, sizeof line, stdin)) {
        size_t n = strcmp(line, "-\n") ? unhex(line, in, sizeof in) : 0;
        uint8_t *exact = malloc(n ? n : 1);                 /* ASan: not a byte past the message */
        memcpy(exact, in, n);
        struct live_msg m;
        int rc = live_decode(exact, n, &m);
        if (rc == LIVE_OK) {
            size_t k = live_encode(&m, out, sizeof out);
            printf("ok "); puthex(out, k); printf("\n");
        } else if (rc == LIVE_UNKNOWN) printf("unknown %u\n", m.type);
        else printf("bad\n");
        free(exact);
    }
    return 0;
}

static int text(void)
{
    static char line[4096]; static uint8_t in[2048];
    while (fgets(line, sizeof line, stdin)) {
        size_t n = strcmp(line, "-\n") ? unhex(line, in, sizeof in) : 0;
        char *exact = malloc(n ? n : 1);
        memcpy(exact, in, n);
        printf("%d\n", live_text_ok(exact, n));
        free(exact);
    }
    return 0;
}

/* "<cap> <hex>" a line: the text (to its first NUL) cleaned into cap bytes, its hex ("-" for none) */
static int clean(void)
{
    static char line[4096]; static uint8_t in[2048]; char out[2048];
    while (fgets(line, sizeof line, stdin)) {
        char *sp = strchr(line, ' '); unsigned cap = (unsigned)atoi(line);
        size_t n = sp && strcmp(sp + 1, "-\n") ? unhex(sp + 1, in, sizeof in - 1) : 0;
        in[n] = 0;
        if (cap > sizeof out) cap = sizeof out;
        size_t k = live_text_clean(out, cap, (const char *)in);
        if (k) puthex((const uint8_t *)out, k); else printf("-");
        printf("\n");
    }
    return 0;
}

/* The link as live.c's listener runs it, fed from stdin: "new" a link (the PSK and the Echo's ephemeral key of argv,
 * the HELLO of serve()), "<hex>" bytes from the bridge, "end" the connection gone.  Out, a line each: "send <hex>"
 * (the handshake's answer), "msg <hex>" (a message taken, written again by live_encode), "skip <type>", "refused",
 * "close"; "end" after each connection */
static int stream(const char *pskhex, const char *ehex)
{
    static char line[2 * LIVE_WIRE_MAX * 8 + 16]; static uint8_t in[LIVE_WIRE_MAX * 8], out[LIVE_PLAIN_MAX];
    static struct live_link l; uint8_t psk[32], e[32]; int dead = 0;
    if (unhex(pskhex, psk, 32) != 32 || unhex(ehex, e, 32) != 32) { fprintf(stderr, "a 32-byte key and ephemeral key in hex\n"); return 2; }
    struct live_hello h = { LIVE_VERSION, LIVE_MIN_VERSION, LIVE_ROLE_ECHO, LIVE_CAP_START | LIVE_CAP_CAPTION, LIVE_ACCEPT_MS, 600,
                            "peer-echo", "pc", "live_proto_peer" };
    while (fgets(line, sizeof line, stdin)) {
        if (!strcmp(line, "new\n")) {
            live_link_server(&l, psk, &h);
            memcpy(l.hs.e_priv, e, 32); crypto_x25519_public_key(l.hs.e_pub, e); l.hs.e_set = 1;
            dead = 0;
            continue;
        }
        if (!strcmp(line, "end\n")) { live_link_wipe(&l); printf("end\n"); fflush(stdout); continue; }
        size_t n = unhex(line, in, sizeof in); const uint8_t *q = in;
        while (n && !dead) {
            struct live_event ev;
            int k = live_link_input(&l, &q, &n, &ev);
            if (k == LIVE_EV_NEED) break;
            if (k == LIVE_EV_SEND) { printf("send "); puthex(ev.out, ev.out_len); printf("\n"); }
            else if (k == LIVE_EV_MSG) { size_t m = live_encode(&ev.msg, out, sizeof out); printf("msg "); puthex(out, m); printf("\n"); }
            else if (k == LIVE_EV_SKIP) printf("skip %u\n", ev.type);
            else { printf(ev.out_len ? "refused\n" : "close\n"); dead = 1; }
        }
    }
    return 0;
}

static int fd = -1, conn;
static void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *fmt, ...)
{
    va_list a; va_start(a, fmt);
    printf("c%d ", conn); vprintf(fmt, a); printf("\n"); fflush(stdout);
    va_end(a);
}

static int write_all(const uint8_t *p, size_t n)
{
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0) { if (errno == EINTR) continue; return -1; }
        p += w; n -= (size_t)w;
    }
    return 0;
}

static struct live_link link_;
static int send_msg(const struct live_msg *m)
{
    uint8_t out[LIVE_WIRE_MAX];
    size_t n = live_link_seal(&link_, m, out, sizeof out);
    if (!n) { say("seal failed (%s)", live_type_name(m->type)); return -1; }
    return write_all(out, n);
}

static uint8_t pcm[3][LIVE_PCM_BYTES];

/* one message of the bridge's: what the script does with it.  1: the connection is done */
static int on(const struct live_msg *m)
{
    struct live_msg r; memset(&r, 0, sizeof r);
    switch (m->type) {
    case LIVE_T_HELLO:
        say("hello %s|%s|%s v%u caps %u", m->u.hello.name, m->u.hello.model, m->u.hello.software, link_.version, m->u.hello.caps);
        r.type = LIVE_T_WAKE;
        r.u.wake = (struct live_wake){ 1, LIVE_ORIGIN_WAKE, 0, LIVE_U8_NONE, 40, 1200, -3100, "alexa" };
        send_msg(&r);
        for (int i = 0; i < 3; i++) {
            for (int k = 0; k < LIVE_PCM_BYTES; k++) pcm[i][k] = (uint8_t)((7 * k + i) & 0xff);
            struct live_msg a = { .type = LIVE_T_MIC }; a.u.audio.seq = (uint32_t)i; a.u.audio.pcm = pcm[i];
            send_msg(&a);
        }
        return 0;
    case LIVE_T_ACCEPT:
        say("accept %u", m->u.accept.session);
        r.type = LIVE_T_STATS;
        r.u.stats = (struct live_stats){ 1000, -2400, -1900, -3200, 4, 22, 0, 53, 0, 3, 2, 1, 0 };
        send_msg(&r);
        return 0;
    case LIVE_T_SPK:
        r.type = LIVE_T_MIC; r.u.audio.seq = 3 + m->u.audio.seq; r.u.audio.flags = LIVE_MIC_FAR; r.u.audio.pcm = m->u.audio.pcm;
        send_msg(&r);
        return 0;
    case LIVE_T_STATE: say("state %u", m->u.state.state); return 0;
    case LIVE_T_CAPTION: say("caption %u %u %s", m->u.caption.role, m->u.caption.flags, m->u.caption.text); return 0;
    case LIVE_T_PING:
        say("ping %u", m->u.ping.token);
        r.type = LIVE_T_PONG; r.u.ping.token = m->u.ping.token;
        send_msg(&r);
        return 0;
    case LIVE_T_PONG: say("pong %u", m->u.ping.token); return m->u.ping.token == 0x5a5a;
    case LIVE_T_START:
        say("start");
        r.type = LIVE_T_END; r.u.end.reason = LIVE_END_BUSY; strcpy(r.u.end.detail, "a session runs");
        send_msg(&r);
        return 0;
    case LIVE_T_END:
        say("end %u %s %s", m->u.end.session, live_reason_name(m->u.end.reason), m->u.end.detail);
        r.type = LIVE_T_PING; r.u.ping.token = 0x5a5a;
        send_msg(&r);
        return 0;
    }
    say("message %s not in the script", live_type_name(m->type));
    return 0;
}

static int serve(const char *pskhex, int n)
{
    uint8_t psk[32];
    if (unhex(pskhex, psk, 32) != 32) { fprintf(stderr, "a 32-byte key in hex\n"); return 2; }
    int ls = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) }; socklen_t al = sizeof a;
    if (ls < 0 || bind(ls, (struct sockaddr *)&a, sizeof a) || listen(ls, 4) || getsockname(ls, (struct sockaddr *)&a, &al)) { perror("listen"); return 2; }
    printf("port %u\n", ntohs(a.sin_port)); fflush(stdout);
    struct live_hello h = { LIVE_VERSION, LIVE_MIN_VERSION, LIVE_ROLE_ECHO, LIVE_CAP_START | LIVE_CAP_CAPTION, LIVE_ACCEPT_MS, 600,
                            "peer-echo", "pc", "live_proto_peer" };
    for (conn = 0; conn < n; conn++) {
        struct pollfd p = { ls, POLLIN, 0 };
        if (poll(&p, 1, 20000) != 1) { say("no connection"); return 1; }
        fd = accept(ls, NULL, NULL);
        if (fd < 0) { perror("accept"); return 2; }
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        live_link_server(&link_, psk, &h);
        for (int done = 0; !done; ) {
            static uint8_t buf[8192]; struct live_event ev;
            struct pollfd q = { fd, POLLIN, 0 };
            if (poll(&q, 1, 20000) != 1) { say("timeout"); return 1; }
            ssize_t r = read(fd, buf, sizeof buf);
            if (r <= 0) { say("eof"); break; }
            const uint8_t *d = buf; size_t len = (size_t)r;
            while (!done) {
                int k = live_link_input(&link_, &d, &len, &ev);
                if (k == LIVE_EV_NEED) break;
                if (k == LIVE_EV_SEND) { say("handshake"); write_all(ev.out, ev.out_len); }
                else if (k == LIVE_EV_MSG) done = on(&ev.msg);
                else if (k == LIVE_EV_SKIP) say("skip 0x%02x", ev.type);
                else { if (ev.out_len) write_all(ev.out, ev.out_len); say("close %s", ev.why); done = 2; }
            }
            if (done == 1) say("done");
        }
        live_link_wipe(&link_);
        close(fd); fd = -1;
    }
    close(ls);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc >= 2 && !strcmp(argv[1], "codec")) return codec();
    if (argc >= 2 && !strcmp(argv[1], "text")) return text();
    if (argc >= 2 && !strcmp(argv[1], "clean")) return clean();
    if (argc >= 4 && !strcmp(argv[1], "stream")) return stream(argv[2], argv[3]);
    if (argc >= 4 && !strcmp(argv[1], "serve")) return serve(argv[2], atoi(argv[3]));
    fprintf(stderr, "usage: %s codec | text | clean | stream <psk hex> <ephemeral hex> | serve <psk hex> <connections>\n", argv[0]);
    return 2;
}
