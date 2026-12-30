/* The console's link with the PC over Wi-Fi, for the diagnostics (3DS).
 *
 * The PC, while its Wi-Fi mode is open (the window's "Installer par le Wi-Fi", or
 * `python dqix3ds.py serve`), announces itself on the local network: "DQIX3DS-PC <port>" every
 * second on UDP port 8644, broadcast, and straight to the console once it knows its address.
 * tools/dqix3ds/reports.py is the PC's side. Two uses:
 *
 * - Live copy, while the game runs: as soon as the console hears the PC, it connects and sends
 *   its current session folder ("DQIX3DS-DIRECT 1\n", then "F <session>/<name> <size>\n" and the
 *   bytes of each file), then every addition as it is written ("A <session>/<name> <size>\n" and
 *   the bytes: lines of the log, of vitesse.csv, of touches.txt...), every file rewritten or new
 *   (the report every 10 seconds, the captures). The PC's copy in build/rapports/<session>/ is
 *   then up to date while the user plays. If the link breaks, the console listens again and
 *   starts over with the whole folder.
 * - Sending the sessions not sent yet, on the end screen ("A : envoyer les rapports au PC"):
 *   "DQIX3DS-RAPPORTS 1\n", the files as above, then "FIN\n"; the PC answers "OK\n". A session
 *   sent gets an "envoye.txt" file and is not sent again (the current one always is).
 *
 * - Driving the console from the PC (pilotage), over the live link: keys to press, captures, a
 *   restart, a new build to install. See "Remote control" below.
 *
 * The live copy runs on a thread of its own, with plain blocking sockets: the game's thread
 * only puts records in a queue (and logs what the network thread saw), so it never waits for
 * the network, and the network code needs no poll() (whose flags libctru only half knows).
 * The console only listens until a PC announces itself: nothing leaves the console otherwise. */

#include <3ds.h>
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <malloc.h>
#include <netinet/in.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include "platform.h"
#include "sha256.h"

#define ANNOUNCE_PORT 8644
#define SOC_BUFFER_SIZE 0x100000
#define FIND_SECONDS 20
#define SENT_MARK "envoye.txt"
#define QUEUE_MAX (16u << 20)        /* more waiting than that: the link is too slow, start over */
#define MS(n) ((s64)(n) * 1000000LL)

static u32 *soc_buf;
static bool net_ok;
static Result soc_result;             /* socInit's answer, for the status line */

static void close_quietly(int *s) {
    if (*s >= 0) close(*s);
    *s = -1;
}

static const char *ip_text(u32 ip, char buf[16]) {   /* ip in network order */
    const u8 *b = (const u8 *)&ip;
    snprintf(buf, 16, "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
    return buf;
}

static bool send_all(int s, const void *data, size_t size) {
    const u8 *p = data;
    while (size) {
        ssize_t n = send(s, p, size, 0);
        if (n <= 0) return false;
        p += n;
        size -= (size_t)n;
    }
    return true;
}

static bool send_line(int s, const char *fmt, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    return n > 0 && n < (int)sizeof buf && send_all(s, buf, (size_t)n);
}

/* The PC's announcements, on a UDP socket that does not wait. */
static int open_listener(void) {
    int u = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (u < 0) return -1;
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(ANNOUNCE_PORT);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(u, (struct sockaddr *)&a, sizeof a) < 0) {
        close(u);
        return -1;
    }
    fcntl(u, F_SETFL, fcntl(u, F_GETFL, 0) | O_NONBLOCK);
    return u;
}

/* A PC with several addresses (Ethernet and Wi-Fi) announces itself from each: the one that
 * just failed is left aside for 10 seconds, for the others (one of them, cut off by a
 * firewall, kept the console trying it for minutes). */
static u32 failed_ip;
static u64 failed_at;

/* Reads the announcements waiting on `u`: 1 if one came (*ip, *port), 0 if none, -1 if the
 * socket broke (after the console's sleep, say). */
static int read_announces(int u, u32 *ip, u16 *port) {
    int heard = 0;
    for (int i = 0; i < 8; i++) {
        char buf[64];
        struct sockaddr_in from;
        socklen_t len = sizeof from;
        ssize_t n = recvfrom(u, buf, sizeof buf - 1, 0, (struct sockaddr *)&from, &len);
        if (n < 0) return errno == EAGAIN || errno == EWOULDBLOCK ? heard : -1;
        if (n == 0) break;
        buf[n] = 0;
        int p;
        if (sscanf(buf, "DQIX3DS-PC %d", &p) == 1 && p > 0 && p < 65536) {
            if (from.sin_addr.s_addr == failed_ip && osGetTime() - failed_at < 10000) continue;
            *ip = from.sin_addr.s_addr;
            *port = (u16)p;
            heard = 1;
        }
    }
    return heard;
}

/* A blocking TCP connection: 0, or the errno of the failure. */
static int connect_to(u32 ip, u16 port, int *out) {
    int s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s < 0) return errno ? errno : -1;
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = ip;
    if (connect(s, (struct sockaddr *)&a, sizeof a) < 0) {
        int e = errno ? errno : -1;
        close(s);
        return e;
    }
    *out = s;
    return 0;
}

/* ---------------------------------------------------------------------------------------------
 * Live copy: the queue (game's thread in, network thread out) */

typedef struct Chunk {
    struct Chunk *next;
    size_t size, sent;
    size_t file_size;   /* a file's record: its contents, read from the SD card by the network
                         * thread when it sends it (data[] holds the record's line, then the path) */
    bool file;
    bool sync;          /* a file the session appends to: what waits in memory goes to the card
                         * before it is read (session_sync) */
    bool folder;        /* the rest of the session folder, listed and read by the network thread
                         * (data[] holds the folder, then the session's name) */
    u8 data[];
} Chunk;

enum { LIVE_LISTEN, LIVE_NEW, LIVE_CONNECTED, LIVE_DROPPED };

static LightLock q_lock;
static Chunk *q_head, *q_tail;        /* under q_lock */
static size_t q_bytes;                /* under q_lock */
static bool q_overflow;               /* game's thread */

/* shared between the two threads (each state is left by one side only) */
static Thread live_thread;
static volatile bool live_quit, live_drop_request;
static volatile int live_state = LIVE_LISTEN;
static volatile u32 pc_ip;            /* network order, 0 = no PC heard yet */
static volatile u16 pc_port;
static volatile u32 console_ip;       /* 0 = Wi-Fi not connected */
static volatile bool console_checked; /* console_ip has been read once */
static volatile u32 fail_count;       /* connections to the PC that failed */
static volatile int fail_errno, drop_errno;
static volatile bool udp_failed;
static volatile size_t in_flight;     /* bytes taken from the queue, not sent yet */

/* the game's thread: what it already logged */
static u32 logged_pc, logged_console = 1, logged_fails, fails_at_link;
static bool logged_udp;

static void queue_clear(void) {
    LightLock_Lock(&q_lock);
    Chunk *c = q_head;
    q_head = q_tail = NULL;
    q_bytes = 0;
    LightLock_Unlock(&q_lock);
    while (c) {
        Chunk *next = c->next;
        free(c);
        c = next;
    }
    q_overflow = false;
}

static void queue_push(Chunk *c) {
    c->next = NULL;
    c->sent = 0;
    LightLock_Lock(&q_lock);
    if (q_tail) q_tail->next = c;
    else q_head = c;
    q_tail = c;
    q_bytes += c->size;
    LightLock_Unlock(&q_lock);
}

/* A record: its header line, then `size` bytes (from `data`, or read from `from`). */
static void queue_record(char op, const char *name, const void *data, size_t size, FILE *from) {
    const char *session = diag_session_name();
    if (!session || q_overflow) return;
    char head[128];
    int hn = snprintf(head, sizeof head, "%c %s/%s %u\n", op, session, name, (unsigned)size);
    if (hn <= 0 || hn >= (int)sizeof head) return;
    if (q_bytes + (size_t)hn + size > QUEUE_MAX) {
        q_overflow = true;   /* live_frame starts over */
        return;
    }
    Chunk *c = malloc(sizeof *c + (size_t)hn + size);
    if (!c) {
        q_overflow = true;
        return;
    }
    memcpy(c->data, head, (size_t)hn);
    c->file = c->sync = c->folder = false;
    c->file_size = 0;
    if (from) {
        size_t got = fread(c->data + hn, 1, size, from);
        if (got < size) memset(c->data + hn + got, 0, size - got);   /* keep the size announced */
    } else if (size) {
        memcpy(c->data + hn, data, size);
    }
    c->size = (size_t)hn + size;
    queue_push(c);
}

/* A session file as it is now: the game's thread only takes its size, the network thread reads
 * it (a link's start sends the whole session folder: read here, it held the game up 150 to
 * 300 ms). The files only grow, or are rewritten and sent again: the first `size` bytes it reads
 * are the ones the size was taken for. */
static void queue_file_sized(const char *name, size_t size, bool sync) {
    const char *dir = diag_session_dir();
    const char *session = diag_session_name();
    if (!dir || !session || q_overflow) return;
    char path[800];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    char head[128];
    int hn = snprintf(head, sizeof head, "F %s/%s %u\n", session, name, (unsigned)size);
    if (hn <= 0 || hn >= (int)sizeof head) return;
    size_t pn = strlen(path) + 1;
    if (q_bytes + (size_t)hn > QUEUE_MAX) {
        q_overflow = true;
        return;
    }
    Chunk *c = malloc(sizeof *c + (size_t)hn + pn);
    if (!c) {
        q_overflow = true;
        return;
    }
    memcpy(c->data, head, (size_t)hn);
    memcpy(c->data + hn, path, pn);
    c->size = (size_t)hn;
    c->file = true;
    c->sync = sync;
    c->folder = false;
    c->file_size = size;
    queue_push(c);
}

static void queue_file(const char *name) {
    const char *dir = diag_session_dir();
    if (!dir) return;
    char path[800];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    struct stat st;
    if (stat(path, &st) != 0 || st.st_size < 0) return;
    queue_file_sized(name, (size_t)st.st_size, false);
}

void live_append(const char *name, const void *data, size_t size) {
    if (live_state == LIVE_CONNECTED && size) queue_record('A', name, data, size, NULL);
}

void live_file(const char *name) {
    if (live_state == LIVE_CONNECTED) queue_file(name);
}

void live_whole(const char *name, const void *data, size_t size) {
    if (live_state == LIVE_CONNECTED) queue_record('F', name, data, size, NULL);
}

/* The whole session folder, when the link starts, without the card: done by the game's thread
 * (flushing what waited, listing the folder, the size of each file), it held the game 160 to
 * 370 ms at each new link. The files the session appends to go with the size the game wrote so
 * far (the additions after it follow as "A" records); the network thread lists and reads the
 * others itself (written once: the save, the captures, the report). */
static void queue_snapshot(void) {
    const char *dir = diag_session_dir();
    const char *session = diag_session_name();
    if (!dir || !session) return;
    const char *name;
    size_t size;
    for (int i = 0; session_tracked(i, &name, &size); i++) queue_file_sized(name, size, true);
    size_t dn = strlen(dir) + 1, sn = strlen(session) + 1;
    Chunk *c = malloc(sizeof *c + dn + sn);
    if (!c) {
        q_overflow = true;
        return;
    }
    memcpy(c->data, dir, dn);
    memcpy(c->data + dn, session, sn);
    c->size = 0;
    c->file = c->folder = true;
    c->sync = false;
    c->file_size = 0;
    queue_push(c);
}

/* ---------------------------------------------------------------------------------------------
 * Live copy: the network thread */

static u8 out_buf[32 << 10];

/* `size` bytes of a file from the SD card (zeros past its end, to keep the size announced). */
static bool send_contents(int s, const char *path, size_t size) {
    FILE *f = fopen(path, "rb");
    bool ok = true;
    for (size_t left = size; left && ok;) {
        size_t take = left < sizeof out_buf ? left : sizeof out_buf;
        size_t got = f ? fread(out_buf, 1, take, f) : 0;
        if (got < take) memset(out_buf + got, 0, take - got);
        ok = send_all(s, out_buf, take);
        left -= take;
    }
    if (f) fclose(f);
    return ok;
}

/* The session folder's files that the session does not append to, each as a record. */
static bool send_folder(int s, const Chunk *c) {
    const char *dir = (const char *)c->data, *session = dir + strlen(dir) + 1;
    DIR *d = opendir(dir);
    if (!d) return true;
    bool ok = true;
    struct dirent *e;
    while (ok && (e = readdir(d))) {
        const char *n = e->d_name;
        size_t len = strlen(n);
        if (n[0] == '.' || strcmp(n, SENT_MARK) == 0 || len > 64 || (len > 4 && strcmp(n + len - 4, ".tmp") == 0) ||
            session_is_tracked(n))
            continue;
        char path[800], head[160];
        snprintf(path, sizeof path, "%s/%s", dir, n);
        struct stat st;
        if (stat(path, &st) != 0 || st.st_size < 0 || S_ISDIR(st.st_mode)) continue;
        int hn = snprintf(head, sizeof head, "F %s/%s %u\n", session, n, (unsigned)st.st_size);
        if (hn <= 0 || hn >= (int)sizeof head) continue;
        ok = send_all(s, head, (size_t)hn) && send_contents(s, path, (size_t)st.st_size);
    }
    closedir(d);
    return ok;
}

/* A file's record: its line, then its contents. */
static bool send_chunk_file(int s, const Chunk *c) {
    if (c->folder) return send_folder(s, c);
    if (c->sync) session_sync();
    if (!send_all(s, c->data, c->size)) return false;
    return send_contents(s, (const char *)c->data + c->size, c->file_size);
}

/* Sends what waits in the queue; false when the link broke. With `idle_wait`, sleeps a little
 * when there is nothing to send. */
static bool live_send_some(int s, bool idle_wait) {
    size_t len = 0;
    LightLock_Lock(&q_lock);
    Chunk *file = q_head && q_head->file ? q_head : NULL;
    if (file) {   /* taken out whole: sent without holding the lock */
        q_head = file->next;
        if (!q_head) q_tail = NULL;
        q_bytes -= file->size;
        in_flight = file->size + file->file_size;
    }
    while (!file && q_head && !q_head->file && len < sizeof out_buf) {
        Chunk *c = q_head;
        size_t take = c->size - c->sent;
        if (take > sizeof out_buf - len) take = sizeof out_buf - len;
        memcpy(out_buf + len, c->data + c->sent, take);
        len += take;
        c->sent += take;
        if (c->sent < c->size) break;
        q_head = c->next;
        if (!q_head) q_tail = NULL;
        q_bytes -= c->size;
        free(c);
    }
    if (!file) in_flight = len;
    LightLock_Unlock(&q_lock);
    if (file) {
        bool ok = send_chunk_file(s, file);
        free(file);
        if (!ok) drop_errno = errno;
        in_flight = 0;
        return ok;
    }
    if (len == 0) {
        if (idle_wait) svcSleepThread(MS(15));
        return true;
    }
    bool ok = send_all(s, out_buf, len);
    if (!ok) drop_errno = errno;
    in_flight = 0;
    return ok;
}

/* ---------------------------------------------------------------------------------------------
 * Remote control (pilotage)
 *
 * Over the live link the PC can drive the console, to test a build without anyone at it.
 * Each command is signed (HMAC-SHA256) with a key made on the PC at its first 3DS build
 * (build/pilotage.key) and built into this application: only that PC can drive this console.
 * The signature covers the link's nonce (sent in the hello) and a counter that only grows, so a
 * command seen on the network cannot be played again.
 *
 *   PC -> console: "C <counter> <size> <hmac hex>\n", then <size> bytes of command:
 *     touches <steps>     keys for some frames: "A:5 _:30 DOWN+B:4 T128,96:3" (_ none,
 *                         T<x>,<y> a touch of the lower screen; up to 6000 frames a step)
 *     capture             a capture of both screens
 *     vue                 the screens as they are, alone (the game hardly stops)
 *     relancer            quit and start again (a new session)
 *     quitter             quit
 *     installer <size> <sha256 hex>   then <size> bytes: a .cia, installed, then a restart
 * What happens comes back in the log ("pilotage").
 *
 * As soon as keys come from the PC, the game's save goes to dqix_pilote.sav instead of the
 * player's dqix.sav, until the next start (main_3ds.c). */

#ifdef DQIX3DS_PILOT_KEY
static const char pilot_key_hex[] = DQIX3DS_PILOT_KEY;
#else
static const char pilot_key_hex[] = "";
#endif
static u8 pilot_key[32];
static bool pilot_key_ok;
static char nonce_hex[33];            /* of the current link: written before LIVE_CONNECTED */

typedef struct {
    u16 keys, frames;
    s16 tx, ty, stick;   /* stick: circle pad direction 0-255, -1 at rest */
    bool touch;
} Step;
#define STEPS_MAX 512

static LightLock p_lock;
static Step steps[STEPS_MAX];         /* under p_lock */
static int steps_n, steps_pos, step_done;
static char msgs[16][160];            /* under p_lock: for the game's thread to log */
static int msg_head, msg_tail;
static volatile int pilot_action;
static volatile bool pilot_used;      /* the PC sent a command this session */

/* network thread */
static u32 last_counter;
static char in_buf[4096];
static size_t in_len;
static u8 net_buf[128 << 10];
static bool am_ready;

static void pilot_msg(const char *fmt, ...) {
    LightLock_Lock(&p_lock);
    if ((msg_head + 1) % 16 != msg_tail) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(msgs[msg_head], sizeof msgs[0], fmt, ap);
        va_end(ap);
        msg_head = (msg_head + 1) % 16;
    }
    LightLock_Unlock(&p_lock);
}

static int hex_value(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool parse_hex(const char *text, u8 *out, size_t size) {
    if (strlen(text) != size * 2) return false;
    for (size_t i = 0; i < size; i++) {
        int hi = hex_value(text[2 * i]), lo = hex_value(text[2 * i + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = (u8)(hi << 4 | lo);
    }
    return true;
}

static void to_hex(const u8 *data, size_t size, char *out) {
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < size; i++) {
        out[2 * i] = digits[data[i] >> 4];
        out[2 * i + 1] = digits[data[i] & 15];
    }
    out[2 * size] = 0;
}

/* A fresh nonce for each link: only needs never to come twice. */
static void new_nonce(void) {
    static u32 links;
    struct { u64 tick, time; u32 ip, links; } seed = {svcGetSystemTick(), osGetTime(), console_ip, ++links};
    Sha256 c;
    u8 h[32];
    sha256_init(&c);
    sha256_update(&c, &seed, sizeof seed);
    sha256_final(&c, h);
    to_hex(h, 16, nonce_hex);
}

static bool pilot_check(unsigned long counter, const char *cmd, size_t size, const char *mac_hex) {
    if (!pilot_key_ok) {
        pilot_msg("commande refusée : cette version n'a pas de clé de pilotage (construite ailleurs ?)");
        return false;
    }
    char counter_text[16];
    snprintf(counter_text, sizeof counter_text, "%lu", counter);
    const void *parts[5] = {nonce_hex, "\n", counter_text, "\n", cmd};
    size_t sizes[5] = {strlen(nonce_hex), 1, strlen(counter_text), 1, size};
    u8 mac[32], given[32];
    hmac_sha256(pilot_key, sizeof pilot_key, parts, sizes, 5, mac);
    u8 diff = parse_hex(mac_hex, given, 32) ? 0 : 1;
    for (int i = 0; i < 32; i++) diff |= mac[i] ^ given[i];
    if (diff) {
        pilot_msg("commande refusée : signature fausse (ce PC n'a pas la clé de cette version)");
        return false;
    }
    if (counter <= last_counter) {
        pilot_msg("commande refusée : déjà reçue");
        return false;
    }
    last_counter = (u32)counter;
    return true;
}

static const struct { const char *name; u16 bit; } key_names[] = {
    {"A", KEY_A}, {"B", KEY_B}, {"SELECT", KEY_SELECT}, {"START", KEY_START}, {"RIGHT", KEY_DRIGHT},
    {"LEFT", KEY_DLEFT}, {"UP", KEY_DUP}, {"DOWN", KEY_DDOWN}, {"R", KEY_R}, {"L", KEY_L}, {"X", KEY_X}, {"Y", KEY_Y},
    {"ZL", KEY_ZL}, {"ZR", KEY_ZR},
};

/* "A+B:5" or "S64+T128,96:3" -> one step; false if it does not read. */
static bool parse_step(char *tok, Step *st) {
    memset(st, 0, sizeof *st);
    st->stick = -1;
    char *colon = strrchr(tok, ':');
    if (!colon) return false;
    *colon = 0;
    long frames = strtol(colon + 1, NULL, 10);
    if (frames < 1 || frames > 6000) return false;
    st->frames = (u16)frames;
    if (strcmp(tok, "_") == 0) return true;
    for (char *k = strtok(tok, "+"); k; k = strtok(NULL, "+")) {
        int x, y;
        if (k[0] == 'T' && sscanf(k + 1, "%d,%d", &x, &y) == 2 && x >= 0 && x < 256 && y >= 0 && y < 192) {
            st->touch = true;
            st->tx = (s16)x;
            st->ty = (s16)y;
            continue;
        }
        if (k[0] == 'S' && k[1] >= '0' && k[1] <= '9' && sscanf(k + 1, "%d", &x) == 1 && x >= 0 && x < 256) {
            st->stick = (s16)x;
            continue;
        }
        bool found = false;
        for (size_t i = 0; i < sizeof key_names / sizeof key_names[0]; i++)
            if (strcmp(k, key_names[i].name) == 0) {
                st->keys |= key_names[i].bit;
                found = true;
            }
        if (!found) return false;
    }
    return true;
}

static void pilot_keys(char *spec) {
    Step parsed[64];
    int n = 0;
    char *save = NULL;
    for (char *tok = strtok_r(spec, " ", &save); tok; tok = strtok_r(NULL, " ", &save)) {
        if (n == 64 || !parse_step(tok, &parsed[n])) {
            pilot_msg("touches illisibles près de « %s » : rien n'est fait", tok);
            return;
        }
        n++;
    }
    LightLock_Lock(&p_lock);
    if (steps_pos == steps_n) steps_n = steps_pos = step_done = 0;
    if (steps_pos) {   /* (the steps already played give their place) */
        steps_n -= steps_pos;
        memmove(steps, steps + steps_pos, (size_t)steps_n * sizeof steps[0]);
        steps_pos = 0;
    }
    int room = STEPS_MAX - steps_n;
    if (n > room) n = room;
    memcpy(&steps[steps_n], parsed, (size_t)n * sizeof parsed[0]);
    steps_n += n;
    LightLock_Unlock(&p_lock);
}

/* Takes `size` bytes of a .cia from the link (what is already in in_buf first) and installs
 * them; false if the link broke. */
static bool pilot_install(int s, u32 size, const char *sha_hex) {
    u8 expect[32];
    if (!parse_hex(sha_hex, expect, 32) || size == 0) {
        pilot_msg("installation : demande illisible");
        return false;
    }
    Handle h = 0;
    Result r = 0;
    if (!am_ready) {
        r = amInit();
        am_ready = R_SUCCEEDED(r);
    }
    if (am_ready) r = AM_StartCiaInstall(MEDIATYPE_SD, &h);
    bool writing = am_ready && R_SUCCEEDED(r);
    if (writing) pilot_msg("installation d'une nouvelle version (%lu Kio)...", (unsigned long)(size >> 10));
    else pilot_msg("installation impossible (AM %08lX) : la version reçue est ignorée", (unsigned long)r);
    int window = 256 << 10;   /* (the service's default lets little on its way at a time) */
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, &window, sizeof window);
    Sha256 c;
    sha256_init(&c);
    u32 off = 0, tenth = 0;
    bool link_ok = true;
    while (off < size) {
        /* a whole buffer at a time (the last one excepted): AM refuses some writes of odd sizes
         * at odd offsets (E0E083F2), such as the few bytes that came with the request */
        u32 want = size - off < sizeof net_buf ? size - off : (u32)sizeof net_buf, n = 0;
        while (n < want) {
            if (in_len) {
                u32 k = in_len < want - n ? (u32)in_len : want - n;
                memcpy(net_buf + n, in_buf, k);
                memmove(in_buf, in_buf + k, in_len - k);
                in_len -= k;
                n += k;
                continue;
            }
            ssize_t k = recv(s, net_buf + n, want - n, 0);
            if (k <= 0) {
                drop_errno = errno;
                link_ok = false;
                break;
            }
            n += (u32)k;
        }
        if (!link_ok) break;
        sha256_update(&c, net_buf, n);
        if (writing) {
            u32 written = 0;
            Result wr = FSFILE_Write(h, &written, off, net_buf, n, 0);
            if (R_FAILED(wr) || written != n) {
                pilot_msg("installation : écriture impossible (%08lX), abandon", (unsigned long)wr);
                AM_CancelCIAInstall(h);
                writing = false;
            }
        }
        off += n;
        if ((u64)off * 10 / size > tenth) {
            tenth = (u32)((u64)off * 10 / size);
            if (writing) pilot_msg("installation : %lu %%", (unsigned long)tenth * 10);
            if (!live_send_some(s, false)) {
                link_ok = false;
                break;
            }
        }
    }
    if (!link_ok) {
        if (writing) AM_CancelCIAInstall(h);
        pilot_msg("liaison coupée pendant l'installation : rien n'est changé");
        return false;
    }
    u8 got[32];
    sha256_final(&c, got);
    if (memcmp(got, expect, 32) != 0) {
        if (writing) AM_CancelCIAInstall(h);
        pilot_msg("version reçue abîmée (empreinte différente) : rien n'est changé");
        return true;
    }
    if (!writing) return true;
    r = AM_FinishCiaInstall(h);
    if (R_FAILED(r)) {
        pilot_msg("installation refusée à la fin (AM %08lX) : rien n'est changé", (unsigned long)r);
        return true;
    }
    pilot_msg("nouvelle version installée : relance");
    pilot_action = PILOT_RESTART;
    return true;
}

/* One command, checked; false if the link must be dropped. */
static bool pilot_run(int s, unsigned long counter, char *cmd) {
    pilot_used = true;
    char shown[64];
    snprintf(shown, sizeof shown, "%s", cmd);
    pilot_msg("commande %lu du PC : %s%s", counter, shown, strlen(cmd) >= sizeof shown ? "..." : "");
    if (strncmp(cmd, "touches ", 8) == 0) {
        pilot_keys(cmd + 8);
    } else if (strcmp(cmd, "capture") == 0) {
        pilot_action = PILOT_CAPTURE;
    } else if (strcmp(cmd, "vue") == 0) {
        pilot_action = PILOT_VIEW;
    } else if (strncmp(cmd, "rafale ", 7) == 0) {
        int n = atoi(cmd + 7);
        if (n > 0 && n <= 16) g_burst = n;
    } else if (strncmp(cmd, "son ", 4) == 0) {
        int n = atoi(cmd + 4);
        if (n > 0 && n <= 20) g_sound_grab = n;
    } else if (strncmp(cmd, "reglage ", 8) == 0) {
        int n, v;
        if (sscanf(cmd + 8, "%d %d", &n, &v) == 2 && n >= 0 && n < 8) g_tune[n] = v;
    } else if (strcmp(cmd, "relancer") == 0) {
        pilot_action = PILOT_RESTART;
    } else if (strcmp(cmd, "quitter") == 0) {
        pilot_action = PILOT_QUIT;
    } else if (strncmp(cmd, "installer ", 10) == 0) {
        unsigned long size;
        char sha[65];
        if (sscanf(cmd + 10, "%lu %64s", &size, sha) != 2) {
            pilot_msg("installation : demande illisible");
            return false;
        }
        return pilot_install(s, (u32)size, sha);
    } else {
        pilot_msg("commande inconnue");
    }
    return true;
}

/* Reads what the PC sent, without waiting, and runs the complete commands; false if the link
 * broke or the PC sent something unreadable. */
static bool pilot_poll(int s) {
    if (in_len < sizeof in_buf) {
        int flags = fcntl(s, F_GETFL, 0);
        fcntl(s, F_SETFL, flags | O_NONBLOCK);
        ssize_t n = recv(s, in_buf + in_len, sizeof in_buf - in_len, 0);
        int e = errno;
        fcntl(s, F_SETFL, flags & ~O_NONBLOCK);
        if (n == 0) {
            drop_errno = 0;   /* the PC closed the link */
            return false;
        }
        if (n < 0 && e != EAGAIN && e != EWOULDBLOCK) {
            drop_errno = e;
            return false;
        }
        if (n > 0) in_len += (size_t)n;
    }
    for (;;) {
        char *nl = memchr(in_buf, '\n', in_len);
        if (!nl) return in_len < sizeof in_buf;
        unsigned long counter, size;
        char mac[65];
        *nl = 0;
        int got = sscanf(in_buf, "C %lu %lu %64s", &counter, &size, mac);
        *nl = '\n';
        if (got != 3 || size > 2048) {
            pilot_msg("le PC a envoyé une commande illisible : liaison recommencée");
            return false;
        }
        size_t head = (size_t)(nl - in_buf) + 1;
        if (in_len < head + size) return true;   /* the rest is on its way */
        char cmd[2049];
        memcpy(cmd, in_buf + head, size);
        cmd[size] = 0;
        memmove(in_buf, in_buf + head + size, in_len - head - size);
        in_len -= head + size;
        if (pilot_check(counter, cmd, size, mac) && !pilot_run(s, counter, cmd)) return false;
    }
}

bool pilot_input(u32 *buttons, bool *touch, int *tx, int *ty, int *stick) {
    if (!live_thread) return false;
    bool driven = false;
    LightLock_Lock(&p_lock);
    if (steps_pos < steps_n) {
        const Step *st = &steps[steps_pos];
        *buttons |= st->keys;
        if (st->touch) {
            *touch = true;
            *tx = st->tx;
            *ty = st->ty;
        }
        if (st->stick >= 0) *stick = st->stick;
        driven = true;
        if (++step_done >= st->frames) {
            steps_pos++;
            step_done = 0;
            if (steps_pos == steps_n) {
                steps_n = steps_pos = 0;
                if ((msg_head + 1) % 16 != msg_tail) {
                    snprintf(msgs[msg_head], sizeof msgs[0], "touches du PC terminées");
                    msg_head = (msg_head + 1) % 16;
                }
            }
        }
    }
    LightLock_Unlock(&p_lock);
    return driven;
}

int pilot_take_action(void) {
    int a = pilot_action;
    pilot_action = PILOT_NONE;
    return a;
}

static void live_main(void *arg) {
    (void)arg;
    int udp = -1, sock = -1;
    u64 checked = 0;
    while (!live_quit) {
        u64 now = osGetTime();
        if (now - checked >= 1000) {   /* is the Wi-Fi up? */
            console_ip = (u32)gethostid();
            console_checked = true;
            checked = now;
        }
        switch (live_state) {
        case LIVE_LISTEN: {
            if (udp < 0) {
                udp = open_listener();
                udp_failed = udp < 0;
            }
            u32 ip = 0;
            u16 port = 0;
            int r = udp >= 0 ? read_announces(udp, &ip, &port) : 0;
            if (r < 0) close_quietly(&udp);
            if (r <= 0) {
                svcSleepThread(MS(250));
                break;
            }
            pc_ip = ip;
            pc_port = port;
            int e = connect_to(ip, port, &sock);
            failed_ip = e ? ip : 0;
            failed_at = osGetTime();
            if (e == 0) {
                in_len = 0;
                last_counter = 0;
                live_state = LIVE_NEW;   /* the game's thread queues the folder */
            } else {
                fail_errno = e;
                fail_count++;
                for (int i = 0; i < 12 && !live_quit; i++) svcSleepThread(MS(250));   /* try again in 3 s */
            }
            break;
        }
        case LIVE_CONNECTED: {
            static u64 polled;
            bool ok = !live_drop_request && live_send_some(sock, true);
            if (ok && now - polled >= 30) {   /* the PC's commands */
                polled = now;
                ok = pilot_poll(sock);
            }
            if (!ok) {
                close_quietly(&sock);
                live_state = LIVE_DROPPED;   /* the game's thread empties the queue */
            }
            break;
        }
        default:   /* LIVE_NEW, LIVE_DROPPED: the game's thread's turn */
            svcSleepThread(MS(15));
            break;
        }
    }
    close_quietly(&sock);
    close_quietly(&udp);
}

/* The game's thread, once per frame: hands over between the two threads, and logs what the
 * network thread saw (it cannot log itself). */
void live_frame(void) {
    if (!live_thread) return;
    char ip[16];
    if (pc_ip != logged_pc) {
        logged_pc = pc_ip;
        LOGI("direct", "PC entendu : %s, port %u", ip_text(pc_ip, ip), pc_port);
    }
    if (console_checked && console_ip != logged_console) {
        logged_console = console_ip;
        if (console_ip) LOGI("direct", "Wi-Fi connecté (console %s), à l'écoute du PC", ip_text(console_ip, ip));
        else LOGW("direct", "Wi-Fi non connecté");
    }
    if (udp_failed != logged_udp) {
        logged_udp = udp_failed;
        if (udp_failed) LOGW("direct", "port %d indisponible", ANNOUNCE_PORT);
    }
    if (fail_count != logged_fails) {
        if (logged_fails % 10 == 0)   /* not every 3 seconds */
            LOGW("direct", "connexion au PC %s port %u impossible (erreur %d : %s)", ip_text(pc_ip, ip), pc_port,
                 fail_errno, strerror(fail_errno));
        logged_fails = fail_count;
    }
    for (;;) {   /* what the network thread has to say about the PC's commands */
        char msg[160];
        LightLock_Lock(&p_lock);
        bool any = msg_tail != msg_head;
        if (any) {
            memcpy(msg, msgs[msg_tail], sizeof msg);
            msg_tail = (msg_tail + 1) % 16;
        }
        LightLock_Unlock(&p_lock);
        if (!any) break;
        LOGI("pilotage", "%s", msg);
    }
    switch (live_state) {
    case LIVE_NEW: {
        if (!diag_session_name()) break;
        queue_clear();
        new_nonce();
        char hello[64];
        int hn = snprintf(hello, sizeof hello, "DQIX3DS-DIRECT 2 %s\n", nonce_hex);
        Chunk *c = malloc(sizeof *c + (size_t)hn);
        if (c) {
            memcpy(c->data, hello, (size_t)hn);
            c->size = (size_t)hn;
            c->file = c->sync = c->folder = false;
            c->file_size = 0;
            queue_push(c);
        }
        fails_at_link = fail_count;
        live_state = LIVE_CONNECTED;
        LOGI("direct", "relié au PC %s : le dossier de la session s'y recopie en direct", ip_text(pc_ip, ip));
        queue_snapshot();
        break;
    }
    case LIVE_DROPPED:
        queue_clear();
        live_drop_request = false;
        live_state = LIVE_LISTEN;
        LOGW("direct", "liaison avec le PC coupée (erreur %d)", drop_errno);
        break;
    case LIVE_CONNECTED:
        if (q_overflow) live_drop_request = true;   /* too much waiting: start over */
        break;
    }
}

bool live_flush(int max_frames) {
    for (int i = 0; i < max_frames && live_state == LIVE_CONNECTED && (q_head || in_flight); i++) gspWaitForVBlank();
    return live_state == LIVE_CONNECTED && !q_head && !in_flight;
}

/* Stops the live copy (its thread). False if the thread is stuck in the network. */
static bool live_stop(void) {
    if (!live_thread) return true;
    live_quit = true;
    if (R_FAILED(threadJoin(live_thread, MS(3000)))) return false;
    threadFree(live_thread);
    live_thread = NULL;
    queue_clear();
    live_state = LIVE_LISTEN;
    return true;
}

void net_init(void) {
    if (net_ok) return;
    soc_buf = memalign(0x1000, SOC_BUFFER_SIZE);
    soc_result = soc_buf ? socInit(soc_buf, SOC_BUFFER_SIZE) : -1;
    if (R_FAILED(soc_result)) {
        LOGW("direct", "réseau indisponible (%s %08lX)", soc_buf ? "socInit" : "mémoire", (unsigned long)soc_result);
        free(soc_buf);
        soc_buf = NULL;
        return;
    }
    net_ok = true;
    LightLock_Init(&q_lock);
    LightLock_Init(&p_lock);
    pilot_key_ok = parse_hex(pilot_key_hex, pilot_key, sizeof pilot_key);
    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    live_quit = false;
    /* On the game's core, just above its priority: the game does not wait for the VBlank when it
     * is late, and a thread below it would then never run, just when the reports matter most.
     * This one nearly always waits (sleep, or the network service), so it costs the game little. */
    live_thread = threadCreate(live_main, NULL, 0x4000, prio > 0x19 ? prio - 1 : 0x18, -2, false);
    if (!live_thread) LOGW("direct", "pas de fil réseau : pas de copie en direct");
}

void net_exit(void) {
    if (!net_ok) return;
    if (!live_stop()) return;   /* stuck in the network: leave socExit to the system */
    if (am_ready) amExit();
    am_ready = false;
    socExit();
    free(soc_buf);
    soc_buf = NULL;
    net_ok = false;
}

const char *net_status(int *color) {
    static char text[64];
    char ip[16];
    *color = 0;   /* grey; 1 green; 2 red */
    if (!net_ok) {
        *color = 2;
        snprintf(text, sizeof text, "Wi-Fi : reseau indisponible (%08lX)", (unsigned long)soc_result);
    } else if (!live_thread) {
        snprintf(text, sizeof text, "Copie en direct arretee");
    } else if (udp_failed) {
        *color = 2;
        snprintf(text, sizeof text, "Wi-Fi : port %d indisponible", ANNOUNCE_PORT);
    } else if (live_state == LIVE_CONNECTED || live_state == LIVE_NEW) {
        *color = 1;
        snprintf(text, sizeof text, "PC %s : rapports en direct%s", ip_text(pc_ip, ip), pilot_used ? ", pilotage" : "");
    } else if (!console_ip) {
        snprintf(text, sizeof text, "Wi-Fi non connecte");
    } else if (fail_count != fails_at_link) {
        *color = 2;
        snprintf(text, sizeof text, "PC %s ne repond pas (erreur %d)", ip_text(pc_ip, ip), fail_errno);
    } else {
        snprintf(text, sizeof text, "PC : en attente (mode Wi-Fi du PC)");
    }
    return text;
}

/* ---------------------------------------------------------------------------------------------
 * Sending the sessions not sent yet (end screen; the live copy is stopped first) */

static bool send_file(int s, const char *path, const char *session, const char *name, u64 *total) {
    FILE *f = fopen(path, "rb");
    if (!f) return true;   /* gone: nothing to send */
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size < 0) size = 0;
    bool ok = send_line(s, "F %s/%s %ld\n", session, name, size);
    long left = size;
    while (ok && left > 0) {
        size_t want = left > (long)sizeof out_buf ? sizeof out_buf : (size_t)left;
        size_t got = fread(out_buf, 1, want, f);
        if (got < want) memset(out_buf + got, 0, want - got);   /* the file shrank: keep the size announced */
        ok = send_all(s, out_buf, want);
        left -= (long)want;
    }
    fclose(f);
    *total += (u64)size;
    return ok;
}

static int cmp_names(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

static bool file_exists(const char *path) {
    FILE *f = fopen(path, "rb");
    if (f) fclose(f);
    return f != NULL;
}

/* Waits for the PC's announcement, unless the live copy already heard it (B gives up). */
static bool find_pc(u32 *ip, u16 *port, void (*refresh)(void)) {
    if (pc_ip) {
        *ip = pc_ip;
        *port = pc_port;
        return true;
    }
    int u = open_listener();
    if (u < 0) {
        LOGW("rapports", "port %d indisponible", ANNOUNCE_PORT);
        return false;
    }
    bool found = false;
    for (int step = 0; step < FIND_SECONDS * 5; step++) {
        if (read_announces(u, ip, port) > 0) {
            found = true;
            break;
        }
        svcSleepThread(MS(200));
        hidScanInput();
        if ((hidKeysDown() & KEY_B) || !aptMainLoop()) {
            LOGI("rapports", "recherche annulée");
            break;
        }
        if (refresh && step % 5 == 0) refresh();
    }
    close(u);
    return found;
}

bool reports_send(const char *diag_dir, const char *current, void (*refresh)(void)) {
    /* the sessions to send, oldest first */
    char *sessions[64];
    int n = 0;
    DIR *d = opendir(diag_dir);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) && n < 64) {
            if (!diag_is_session_name(e->d_name)) continue;
            char mark[512];
            snprintf(mark, sizeof mark, "%s/%s/" SENT_MARK, diag_dir, e->d_name);
            if (file_exists(mark) && !(current && strcmp(current, e->d_name) == 0)) continue;
            sessions[n++] = strdup(e->d_name);
        }
        closedir(d);
    }
    if (n == 0) {
        LOGI("rapports", "rien à envoyer");
        return true;
    }
    qsort(sessions, (size_t)n, sizeof sessions[0], cmp_names);
    log_flush();

    bool ok = false;
    char ip_buf[16];
    u32 ip = 0;
    u16 port = 0;
    int s = -1;
    if (!net_ok) {
        LOGW("rapports", "réseau indisponible");
        goto out;
    }
    live_flush(120);
    if (!live_stop()) {
        LOGW("rapports", "le réseau ne répond plus : réessaie");
        goto out;
    }
    if (gethostid() == 0) {
        LOGW("rapports", "Wi-Fi non connecté : active le Wi-Fi de la console");
        goto out;
    }
    LOGI("rapports", "%d session(s) à envoyer. Recherche du PC : ouvre la fenêtre > Installer par le Wi-Fi "
                     "(ou python dqix3ds.py serve). B : annuler", n);
    if (refresh) refresh();
    if (!find_pc(&ip, &port, refresh)) {
        LOGW("rapports", "PC introuvable : le mode Wi-Fi est-il ouvert sur le PC, sur le même réseau ?");
        goto out;
    }
    ip_text(ip, ip_buf);
    LOGI("rapports", "connexion au PC %s...", ip_buf);
    if (refresh) refresh();
    int e = connect_to(ip, port, &s);
    if (e) {
        LOGW("rapports", "le PC %s port %u ne répond pas (erreur %d : %s)", ip_buf, port, e, strerror(e));
        goto out;
    }

    u64 total = 0;
    bool sent = send_all(s, "DQIX3DS-RAPPORTS 1\n", 19);
    for (int i = 0; i < n && sent; i++) {
        char dir[512];
        snprintf(dir, sizeof dir, "%s/%s", diag_dir, sessions[i]);
        DIR *sd = opendir(dir);
        if (!sd) continue;
        struct dirent *de;
        while (sent && (de = readdir(sd))) {
            if (de->d_name[0] == '.' || strcmp(de->d_name, SENT_MARK) == 0 || strlen(de->d_name) > 64) continue;
            char path[600];
            snprintf(path, sizeof path, "%s/%s", dir, de->d_name);
            sent = send_file(s, path, sessions[i], de->d_name, &total);
        }
        closedir(sd);
        LOGI("rapports", "%s : %s", sessions[i], sent ? "envoyée" : "envoi interrompu");
        if (refresh) refresh();
    }
    if (sent) sent = send_line(s, "FIN\n");
    if (sent) {   /* the PC answers once everything is written */
        char reply[8] = {0};
        sent = recv(s, reply, sizeof reply - 1, 0) >= 2 && strncmp(reply, "OK", 2) == 0;
    }
    if (sent) {
        for (int i = 0; i < n; i++) {
            char mark[512];
            snprintf(mark, sizeof mark, "%s/%s/" SENT_MARK, diag_dir, sessions[i]);
            FILE *f = fopen(mark, "w");
            if (f) {
                fprintf(f, "envoyée au PC %s\n", ip_buf);
                fclose(f);
            }
        }
        LOGI("rapports", "terminé : %d session(s), %llu Kio, reçues par le PC", n, (unsigned long long)(total >> 10));
        ok = true;
    } else {
        LOGW("rapports", "envoi interrompu : réessaie (A)");
    }
out:
    close_quietly(&s);
    for (int i = 0; i < n; i++) free(sessions[i]);
    return ok;
}
