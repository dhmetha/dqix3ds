/* Stand-in for the ARM7 until it is recompiled too (phase 3): it receives what the ARM9 sends
 * through the IPC registers and answers like the real one for what the game needs.
 *
 * Implemented so far:
 * - the start-up handshake on IPCSYNC;
 * - the CARD requests (save memory), with the save kept in a .sav file, in the raw format
 *   flashcarts and emulators use;
 * - the touch screen, the X and Y buttons, the sound command lists (without sound, but each
 *   sequence plays out its length, as the game waits on it);
 * - the real-time clock: the clock of the PC or of the console at the start, then the game's own
 *   time (so a session replays the same on PC, see diag.c). */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "runtime.h"

void ipc_arm7_set_sync(u32 value, bool irq);
bool ipc_arm7_send(u32 word);

/* PXI channels ("tags") of NitroSDK */
enum {
    TAG_NVRAM = 4, TAG_RTC = 5, TAG_TOUCHPANEL = 6, TAG_SOUND = 7, TAG_PM = 8, TAG_MIC = 9, TAG_WM = 10,
    TAG_FS = 11, TAG_OS = 12, TAG_CTRDG = 13, TAG_CARD = 14, TAG_WVR = 15,
};
#define PXI_FLAG (1u << 5)
#define PXI_WORD(tag, data, flag) ((tag) | ((flag) ? PXI_FLAG : 0) | ((u32)(data) << 6))

/* Where each processor marks the channels it listens to (PXI_SetFifoRecvCallback). */
#define PXI_HANDLERS_ARM7 0x027FFF8Cu

static char save_path[1024];         /* read at the start */
static char save_write_path[1024];   /* written: the same, unless the PC drives the console */
static u32 journal_frame;            /* when the adventure log was last written (0: not yet) */
static s64 clock_start;
static bool snd_instant;   /* sound as the sessions recorded before played it: every sequence over at once */
static void buttons_xy_update(void);

void arm7_init(const char *path, s64 clock) {
    clock_start = clock;
    snd_instant = getenv("DQIX_SND_INSTANT") != NULL;   /* (set by the replay of an older session) */
    u32 tags = 0;
    for (int t = TAG_NVRAM; t <= TAG_WVR; t++) tags |= 1u << t;
    WR32A(PXI_HANDLERS_ARM7, tags);
    buttons_xy_update();
    snprintf(save_path, sizeof save_path, "%s", path);
    snprintf(save_write_path, sizeof save_write_path, "%s", path);
}

/* IPCSYNC: at start-up (PXI_InitFifo) the ARM9 echoes the ARM7's value and waits for it to
 * change, several times in a row. The ARM7 answers each value with the next one. */
void arm7_sync_from_arm9(u32 value, bool irq) {
    LOGT("arm7", "IPCSYNC <- %X%s", value, irq ? " (interruption)" : "");
    ipc_arm7_set_sync((value + 1) & 0xF, false);
}

/* ---------------------------------------------------------------------------------------------
 * CARD: save memory requests. The ARM9 describes the request in a shared structure
 * (CARDiCommandArg), sends its number on the FS channel and sleeps until the ARM7 answers. */

enum {
    CARD_REQ_INIT, CARD_REQ_ACK, CARD_REQ_IDENTIFY, CARD_REQ_READ_ID, CARD_REQ_READ_ROM, CARD_REQ_WRITE_ROM,
    CARD_REQ_READ_BACKUP, CARD_REQ_WRITE_BACKUP, CARD_REQ_PROGRAM_BACKUP, CARD_REQ_VERIFY_BACKUP,
    CARD_REQ_ERASE_PAGE_BACKUP, CARD_REQ_ERASE_SECTOR_BACKUP, CARD_REQ_ERASE_CHIP_BACKUP,
    CARD_REQ_READ_STATUS, CARD_REQ_WRITE_STATUS, CARD_REQ_ERASE_SUBSECTOR_BACKUP,
};
enum { CARD_RESULT_SUCCESS = 0, CARD_RESULT_FAILURE = 1, CARD_RESULT_UNSUPPORTED = 3 };

/* CARDiCommandArg */
#define ARG_RESULT 0x00
#define ARG_TYPE 0x04
#define ARG_SRC 0x0C
#define ARG_DEST 0x10
#define ARG_LEN 0x14
#define ARG_TOTAL_SIZE 0x18
#define ARG_SECT_SIZE 0x1C
#define ARG_PAGE_SIZE 0x20

static u32 card_arg;            /* address of the shared structure */
static bool card_expect_arg;
static u8 *save;
static u32 save_size;

/* The game writes its save a page at a time, hundreds of them one after the other: the file is
 * written once, when it is done (rewritten for each page, a save stopped the game for 6 seconds). */
#define SAVE_QUIET 8      /* frames without a write */
#define SAVE_LATEST 60    /* ... or since the first one */
static bool save_dirty;
static u64 save_first, save_last;

static void save_changed(void) {
    if (!save_dirty) save_first = g_frame;
    save_dirty = true;
    save_last = g_frame;
}

static void save_flush(void) {
    save_dirty = false;
    FILE *f = fopen(save_write_path, "wb");
    if (!f || fwrite(save, 1, save_size, f) != save_size) LOGE("save", "écriture de %s impossible", save_write_path);
    if (f) fclose(f);
}

void arm7_save_now(void) {
    if (save_dirty) save_flush();
}

/* From now on the save is written to `path` (the player's own file is left as it is). */
void arm7_redirect_save(const char *path) {
    arm7_save_now();   /* (what was saved before is the player's) */
    snprintf(save_write_path, sizeof save_write_path, "%s", path);
    if (save) save_flush();
    LOGW("save", "la partie s'enregistre désormais dans %s", path);
}

static void save_open(u32 size) {
    if (save && save_size == size) return;
    free(save);
    save = malloc(size);
    save_size = size;
    memset(save, 0xFF, size);
    FILE *f = fopen(save_path, "rb");
    if (f) {
        size_t n = fread(save, 1, size, f);
        fclose(f);
        LOGI("save", "sauvegarde %s chargée (%u octets, mémoire de %u Kio)", save_path, (u32)n, size >> 10);
    } else {
        LOGI("save", "pas de sauvegarde %s : mémoire de %u Kio vierge", save_path, size >> 10);
    }
}

static bool save_range(u32 offset, u32 len) {
    return save && offset <= save_size && len <= save_size - offset;
}

static u32 card_request(u32 req) {
    u32 a = card_arg;
    u32 src = RD32A(a + ARG_SRC), dest = RD32A(a + ARG_DEST), len = RD32A(a + ARG_LEN);
    switch (req) {
    case CARD_REQ_IDENTIFY: {
        u32 type = RD32A(a + ARG_TYPE), total = RD32A(a + ARG_TOTAL_SIZE);
        LOGI("save", "type de sauvegarde %08X, %u octets (secteur %u, page %u)", type, total,
             RD32A(a + ARG_SECT_SIZE), RD32A(a + ARG_PAGE_SIZE));
        if (total) save_open(total);
        return CARD_RESULT_SUCCESS;
    }
    case CARD_REQ_READ_BACKUP:
        if (!save_range(src, len)) return CARD_RESULT_FAILURE;
        mem_copy_in(dest, save + src, len);
        LOGD("save", "lecture %05X+%X -> %08X", src, len, dest);
        return CARD_RESULT_SUCCESS;
    case CARD_REQ_WRITE_BACKUP:
    case CARD_REQ_PROGRAM_BACKUP:
        if (!save_range(dest, len)) return CARD_RESULT_FAILURE;
        for (u32 i = 0; i < len; i++) save[dest + i] = (u8)RD8(src + i);
        save_changed();
        LOGD("save", "écriture %08X -> %05X+%X", src, dest, len);
        /* DQIX: the header of the quick save (0x8010), whose flags the game clears when it is
         * resumed, as on a DS; then a restart of the game loses what was played since */
        if (dest <= 0x8014 && dest + len > 0x8014)
            LOGI("save", "%s", save[0x8014]                                     ? "sauvegarde rapide enregistrée"
                               : journal_frame && g_frame - journal_frame < 600 ? "sauvegarde rapide effacée : le journal d'aventure la remplace, comme sur DS"
                                                                                : "sauvegarde rapide reprise : le jeu l'efface, comme sur DS");
        else if (dest <= 0x14 && dest + len > 0x14) {
            LOGI("save", "journal d'aventure enregistré");
            journal_frame = g_frame ? g_frame : 1;
        }
        return CARD_RESULT_SUCCESS;
    case CARD_REQ_VERIFY_BACKUP:
        if (!save_range(dest, len)) return CARD_RESULT_FAILURE;
        for (u32 i = 0; i < len; i++)
            if (save[dest + i] != (u8)RD8(src + i)) return CARD_RESULT_FAILURE;
        return CARD_RESULT_SUCCESS;
    case CARD_REQ_ERASE_PAGE_BACKUP:
    case CARD_REQ_ERASE_SECTOR_BACKUP:
    case CARD_REQ_ERASE_SUBSECTOR_BACKUP: {
        u32 unit = req == CARD_REQ_ERASE_PAGE_BACKUP ? RD32A(a + ARG_PAGE_SIZE) : RD32A(a + ARG_SECT_SIZE);
        if (!unit) unit = len;
        u32 start = unit ? dest / unit * unit : dest;
        if (!save_range(start, unit)) return CARD_RESULT_FAILURE;
        memset(save + start, 0xFF, unit);
        save_changed();
        return CARD_RESULT_SUCCESS;
    }
    case CARD_REQ_ERASE_CHIP_BACKUP:
        if (save) {
            memset(save, 0xFF, save_size);
            save_changed();
        }
        return CARD_RESULT_SUCCESS;
    case CARD_REQ_READ_STATUS:
    case CARD_REQ_WRITE_STATUS:
        return CARD_RESULT_SUCCESS;
    default:
        LOGW("save", "requête CARD %u non gérée", req);
        return CARD_RESULT_UNSUPPORTED;
    }
}

static void card_fifo(u32 data) {
    if (card_expect_arg) {
        card_expect_arg = false;
        card_arg = data;
        WR32A(card_arg + ARG_RESULT, CARD_RESULT_SUCCESS);
        ipc_arm7_send(PXI_WORD(TAG_FS, CARD_REQ_ACK, true));
        return;
    }
    if (data == CARD_REQ_INIT) {
        card_expect_arg = true;
        return;
    }
    if (!card_arg) {
        LOGW("save", "requête CARD %u avant l'initialisation", data);
        return;
    }
    WR32A(card_arg + ARG_RESULT, card_request(data));
    ipc_arm7_send(PXI_WORD(TAG_FS, CARD_REQ_ACK, true));
}

/* ---------------------------------------------------------------------------------------------
 * Touch screen (NitroSDK TP). A command takes one or two packets: bit 25 marks the first, which
 * holds the command number in bits 8-14, bit 24 the last. The ARM7 answers with the command
 * number, bit 24 and a result (0: done). While auto-sampling is on, it writes the touch
 * position for the ARM9 and notifies it (command 16) each frame. */

#define TP_DATA 0x027FFFAAu
enum { TP_SAMPLE = 0, TP_AUTO_ON = 1, TP_AUTO_OFF = 2, TP_NOTIFY = 16 };

static u32 tp_cmd;
static bool tp_auto;
static u16 tp_x, tp_y;
static bool tp_pressed;

static void tp_write_sample(void) {
    u32 v = tp_pressed ? (tp_x & 0xFFF) | ((u32)(tp_y & 0xFFF) << 12) | (1u << 24) : 0;
    WR16(TP_DATA, v & 0xFFFF);
    WR16(TP_DATA + 2, v >> 16);
}

static void tp_fifo(u32 data) {
    if (data & 0x02000000) tp_cmd = (data >> 8) & 0x7F;
    if (!(data & 0x01000000)) return;
    switch (tp_cmd) {
    case TP_SAMPLE: tp_write_sample(); break;
    case TP_AUTO_ON: tp_auto = true; break;
    case TP_AUTO_OFF: tp_auto = false; break;
    default: LOGW("arm7", "commande tactile %u inconnue", tp_cmd); break;
    }
    ipc_arm7_send(PXI_WORD(TAG_TOUCHPANEL, 0x01000000 | (tp_cmd << 8), false));
}

void arm7_set_touch(bool pressed, u16 adc_x, u16 adc_y) {
    tp_pressed = pressed;
    tp_x = adc_x;
    tp_y = adc_y;
}

/* ---------------------------------------------------------------------------------------------
 * Buttons. A, B, Select, Start, the pad, R and L are read by the ARM9 itself (KEYINPUT); X, Y,
 * the pen and the hinge only reach it through the ARM7, which copies them here every frame. */

#define BUTTONS_XY 0x027FFFA8u

static u32 pad_pressed;   /* NitroSDK PAD bits: 0-9 as KEYINPUT, 10 X, 11 Y */

void arm7_set_buttons(u32 pressed) {
    pad_pressed = pressed;
    io_set_keys((u16)(~pressed & 0x3FF));
}

/* The NitroSDK ARM7 does not copy EXTKEYIN as it is: it moves its bits to where PAD_Read
 * wants them, next to KEYINPUT's: X bit 10, Y bit 11, debug button bit 13, pen bit 14 (all
 * active low), hinge bit 15 (set: the console is closed). */
static void buttons_xy_update(void) {
    u16 v = 0x6C00;
    if (pad_pressed & (1u << 10)) v &= ~0x0400u;
    if (pad_pressed & (1u << 11)) v &= ~0x0800u;
    if (tp_pressed) v &= ~0x4000u;
    WR16(BUTTONS_XY, v);
}

static void snd_vblank(void);

/* Once per frame, at the start of VBlank. */
void arm7_vblank(void) {
    if (save_dirty && (g_frame - save_last >= SAVE_QUIET || g_frame - save_first >= SAVE_LATEST)) save_flush();
    buttons_xy_update();
    snd_vblank();
    if (tp_auto) {
        tp_write_sample();
        ipc_arm7_send(PXI_WORD(TAG_TOUCHPANEL, TP_NOTIFY << 8, false));
    }
}

/* ---------------------------------------------------------------------------------------------
 * Sound (NitroSDK SND). The ARM9 sends lists of commands (SNDCommand: next, id, arg[4]); the
 * ARM7 runs them and counts the lists done in the shared work area, which the ARM9 watches to
 * reuse the commands. Nothing is heard yet, but the sequences run for their length: the shared
 * work area shows each player active while its sequence plays (a looping music until it is
 * stopped), with its tick counter and its variables, as the ARM7's sound driver keeps them.
 * The game waits on them: at the church, the save is written while the saving tune plays,
 * once the game has seen it start (with every tune over at once, the save never came). */

enum {
    SND_START_SEQ = 0, SND_STOP_SEQ = 1, SND_PREPARE_SEQ = 2, SND_START_PREPARED_SEQ = 3, SND_PAUSE_SEQ = 4,
    SND_SKIP_SEQ = 5, SND_PLAYER_PARAM = 6, SND_PLAYER_LOCAL_VAR = 10, SND_PLAYER_GLOBAL_VAR = 11, SND_SETUP_ALARM = 18,
    SND_SHARED_WORK = 29, SND_INVALIDATE_SEQ = 30, SND_READ_DRIVER_INFO = 33,
};
/* SNDSharedWork */
#define SND_SHARED_FINISH_TAG 0x00
#define SND_SHARED_PLAYER_STATUS 0x04
#define SND_SHARED_PLAYER(n) (0x20 + (n) * 0x24)   /* s16 variable[16], u32 tickCounter */
#define SND_SHARED_GLOBALS 0x260                   /* s16 globalVariable[16] */
#define SND_DEFAULT_VARIABLE 0xFFFF                /* -1 */
#define SND_PLAYER_TEMPO_RATIO 0x1A                /* offset in SNDPlayer, for SND_PLAYER_PARAM */

static u32 snd_shared;
static u32 snd_lists;

/* The timing of the sequences: what the driver's sequencer does, without the notes. A player
 * runs every 5.2 ms (SND_PROC_INTERVAL: 2728 x 64 cycles) and moves on tempo / 240 ticks; each
 * track waits for its rests and, in note-wait mode, its notes. */
#define SND_FRAME_CYCLES (2728u * 64u)
#define SEQ_TRACKS 16
#define SEQ_DEPTH 3

typedef struct {
    bool on;
    u32 pc;                 /* address of the next command */
    s32 wait;               /* ticks */
    bool note_wait, cmp;
    u8 depth;
    u32 stack[SEQ_DEPTH];
    u8 loops[SEQ_DEPTH];
} SeqTrack;

typedef struct {
    bool active, started, paused;
    u32 base;               /* the sequence data (SND_StartSeq's seqBase) */
    u16 tempo, tempo_ratio; /* beats per minute; x/256 (SND_SetPlayerTempoRatio) */
    u32 tempo_counter;
    SeqTrack tracks[SEQ_TRACKS];
} SeqPlayer;

static SeqPlayer seq_players[16];
static u64 snd_frames_done, snd_time0;
static bool snd_timing_on;
static u32 seq_random = 0x12345678u;
static u32 seq_bad_logged;

/* Variable `var` of player `n` (0-15 its own, 16-31 the global ones), in the shared work. */
static u32 seq_var_ptr(int n, u32 var) {
    return snd_shared + (var < 16 ? SND_SHARED_PLAYER(n) + var * 2 : SND_SHARED_GLOBALS + (var - 16) * 2);
}

static u32 seq_rand(void) {
    seq_random = seq_random * 1664525u + 1013904223u;
    return seq_random >> 16;
}

static u32 seq_varlen(u32 *pc) {
    u32 v = 0;
    for (int i = 0; i < 4; i++) {
        u8 b = (u8)RD8((*pc)++);
        v = v << 7 | (b & 0x7F);
        if (!(b & 0x80)) break;
    }
    return v;
}

static u32 seq_u24(u32 *pc) {
    u32 v = (u32)RD8(*pc) | (u32)RD8(*pc + 1) << 8 | (u32)RD8(*pc + 2) << 16;
    *pc += 3;
    return v;
}

static s32 seq_s16(u32 *pc) {
    s32 v = (s16)(RD8(*pc) | RD8(*pc + 1) << 8);
    *pc += 2;
    return v;
}

/* The last argument of a command: as written (kind 0: u8, 1: s16, 2: varlen), or replaced by
 * the random (0xA0) or variable (0xA1) prefix. */
static s32 seq_arg(int n, u32 *pc, int kind, int prefix) {
    if (prefix == 0xA0) {
        s32 lo = seq_s16(pc), hi = seq_s16(pc);
        return hi > lo ? lo + (s32)(seq_rand() % (u32)(hi - lo + 1)) : lo;
    }
    if (prefix == 0xA1) {
        u32 var = (u8)RD8((*pc)++);
        return var < 32 && snd_shared ? (s16)RD16(seq_var_ptr(n, var)) : 0;
    }
    if (kind == 0) return (u8)RD8((*pc)++);
    if (kind == 1) return seq_s16(pc);
    return (s32)seq_varlen(pc);
}

static void seq_track_open(SeqTrack *t, u32 pc) {
    memset(t, 0, sizeof *t);
    t->on = true;
    t->pc = pc;
    t->note_wait = t->cmp = true;
}

/* Runs track `t` of player `n` until it waits; false when it is over (or not understood). */
static bool seq_track_run(int n, SeqPlayer *pl, SeqTrack *t) {
    for (int guard = 0; guard < 256; guard++) {
        u32 pc = t->pc;
        u8 cmd = (u8)RD8(pc++);
        int prefix = 0;
        bool skip = false;
        while (cmd == 0xA0 || cmd == 0xA1 || cmd == 0xA2) {
            if (cmd == 0xA2) skip = !t->cmp;
            else prefix = cmd;
            cmd = (u8)RD8(pc++);
        }
        if (cmd < 0x80) {   /* note: velocity, length */
            pc++;
            s32 len = seq_arg(n, &pc, 2, prefix);
            t->pc = pc;
            if (!skip && t->note_wait && len > 0) {
                t->wait = len;
                return true;
            }
            continue;
        }
        switch (cmd) {
        case 0x80: {   /* rest */
            s32 len = seq_arg(n, &pc, 2, prefix);
            t->pc = pc;
            if (!skip && len > 0) {
                t->wait = len;
                return true;
            }
            continue;
        }
        case 0x81: seq_arg(n, &pc, 2, prefix); break;   /* program */
        case 0x93: {   /* open a track */
            u32 no = (u8)RD8(pc++), off = seq_u24(&pc);
            if (!skip && no < SEQ_TRACKS && &pl->tracks[no] != t) seq_track_open(&pl->tracks[no], pl->base + off);
            break;
        }
        case 0x94: {   /* jump */
            u32 off = seq_u24(&pc);
            if (!skip) pc = pl->base + off;
            break;
        }
        case 0x95: {   /* call */
            u32 off = seq_u24(&pc);
            if (!skip && t->depth < SEQ_DEPTH) {
                t->stack[t->depth] = pc;
                t->loops[t->depth++] = 0;
                pc = pl->base + off;
            }
            break;
        }
        case 0xB0: case 0xB1: case 0xB2: case 0xB3: case 0xB4: case 0xB5: case 0xB6:
        case 0xB8: case 0xB9: case 0xBA: case 0xBB: case 0xBC: case 0xBD: {   /* variables */
            u32 var = (u8)RD8(pc++);
            s32 v = seq_arg(n, &pc, 1, prefix);
            if (skip || var >= 32 || !snd_shared) break;
            u32 at = seq_var_ptr(n, var);
            s32 x = (s16)RD16(at);
            switch (cmd) {
            case 0xB0: x = v; break;
            case 0xB1: x += v; break;
            case 0xB2: x -= v; break;
            case 0xB3: x *= v; break;
            case 0xB4: if (v) x /= v; break;
            case 0xB5: x = v >= 0 ? x << v : x >> -v; break;
            case 0xB6: x = v > 0 ? (s32)(seq_rand() % (u32)(v + 1)) : v < 0 ? -(s32)(seq_rand() % (u32)(-v + 1)) : 0; break;
            case 0xB8: t->cmp = x == v; break;
            case 0xB9: t->cmp = x >= v; break;
            case 0xBA: t->cmp = x > v; break;
            case 0xBB: t->cmp = x <= v; break;
            case 0xBC: t->cmp = x < v; break;
            default: t->cmp = x != v; break;
            }
            if (cmd <= 0xB6) WR16(at, (u16)x);
            break;
        }
        case 0xC7: {   /* note wait on or off */
            s32 v = seq_arg(n, &pc, 0, prefix);
            if (!skip) t->note_wait = v != 0;
            break;
        }
        case 0xD4: {   /* loop start: count (0: for ever) */
            s32 count = seq_arg(n, &pc, 0, prefix);
            if (!skip && t->depth < SEQ_DEPTH) {
                t->stack[t->depth] = pc;
                t->loops[t->depth++] = (u8)count;
            }
            break;
        }
        case 0xE1: {   /* tempo */
            s32 v = seq_arg(n, &pc, 1, prefix);
            if (!skip) pl->tempo = (u16)v;
            break;
        }
        case 0xE0: case 0xE3: seq_arg(n, &pc, 1, prefix); break;
        case 0xFC:   /* loop end */
            if (!skip && t->depth) {
                u8 count = t->loops[t->depth - 1];
                if (count && --count == 0) t->depth--;
                else {
                    t->loops[t->depth - 1] = count;
                    pc = t->stack[t->depth - 1];
                }
            }
            break;
        case 0xFD:   /* return */
            if (!skip && t->depth) pc = t->stack[--t->depth];
            break;
        case 0xFE: pc += 2; break;   /* tracks to allocate */
        case 0xFF:
            if (!skip) {
                t->on = false;
                return false;
            }
            break;
        default:
            if (cmd >= 0xC0 && cmd <= 0xD7) {   /* one byte: volume, pan, envelope... */
                seq_arg(n, &pc, 0, prefix);
                break;
            }
            if (seq_bad_logged++ < 5)
                LOGW("son", "séquence du lecteur %d : commande %02X inconnue en %08lX, piste arrêtée", n, cmd,
                     (unsigned long)t->pc);
            t->on = false;
            return false;
        }
        t->pc = pc;
    }
    t->on = false;   /* (no wait in 256 commands: not a sequence after all) */
    return false;
}

static void seq_stop(int n) {
    seq_players[n].active = false;
    seq_players[n].started = false;
}

static void seq_prepare(int n, u32 base, u32 offset) {
    SeqPlayer *pl = &seq_players[n];
    memset(pl, 0, sizeof *pl);
    pl->active = true;
    pl->base = base;
    pl->tempo = 120;
    pl->tempo_ratio = 256;
    pl->tempo_counter = 240;
    u32 pc = base + offset;
    if ((u8)RD8(pc) == 0xFE) pc += 3;   /* the tracks to allocate */
    seq_track_open(&pl->tracks[0], pc);
    if (snd_shared) {
        for (int v = 0; v < 16; v++) WR16(snd_shared + SND_SHARED_PLAYER(n) + v * 2, SND_DEFAULT_VARIABLE);
        WR32A(snd_shared + SND_SHARED_PLAYER(n) + 0x20, 0);
    }
}

/* One tick of player n: false when its sequence is over. */
static bool seq_tick(int n, SeqPlayer *pl) {
    bool any = false;
    for (int i = 0; i < SEQ_TRACKS; i++) {
        SeqTrack *t = &pl->tracks[i];
        if (!t->on) continue;
        if (t->wait > 0 && --t->wait > 0) {
            any = true;
            continue;
        }
        if (seq_track_run(n, pl, t)) any = true;
    }
    return any;
}

static void seq_frame(void) {
    for (int n = 0; n < 16; n++) {
        SeqPlayer *pl = &seq_players[n];
        if (!pl->active || !pl->started || pl->paused) continue;
        u32 ticks = 0;
        while (pl->tempo_counter >= 240) {
            pl->tempo_counter -= 240;
            ticks++;
        }
        for (u32 i = 0; i < ticks && pl->active; i++)
            if (!seq_tick(n, pl)) seq_stop(n);
        if (snd_shared) WR32A(snd_shared + SND_SHARED_PLAYER(n) + 0x20, RD32A(snd_shared + SND_SHARED_PLAYER(n) + 0x20) + ticks);
        pl->tempo_counter += (u32)pl->tempo * pl->tempo_ratio >> 8;
    }
}

static void snd_update_status(void) {
    if (!snd_shared || snd_instant) return;
    u32 status = 0;
    for (int n = 0; n < 16; n++)
        if (seq_players[n].active) status |= 1u << n;
    WR32A(snd_shared + SND_SHARED_PLAYER_STATUS, status);
}

/* At each VBlank: the sound frames of the time gone by, in the game's own time. */
static void snd_vblank(void) {
    if (!snd_timing_on || snd_instant) return;
    u64 due = (time_now() - snd_time0) / SND_FRAME_CYCLES;
    if (due - snd_frames_done > 64) snd_frames_done = due - 64;   /* (after a long stop) */
    while (snd_frames_done < due) {
        seq_frame();
        snd_frames_done++;
    }
    snd_update_status();
}

static void snd_fifo(u32 data) {
    if (data == 0) return; /* "please run the commands": they already were */
    u32 count = 0;
    diag_hit(DIAG_SND_LIST);
    for (u32 c = data; c != 0 && count < 4096; c = RD32A(c), count++) {
        u32 id = RD32A(c + 4), a0 = RD32A(c + 8);
        diag_named(DN_SND_CMD, id, 0);
        switch (id) {
        case SND_SHARED_WORK:   /* (SNDi_InitSharedWork) */
            snd_shared = a0;
            LOGD("son", "zone partagée en %08X", a0);
            if (snd_shared && !snd_instant) {
                WR32A(snd_shared + SND_SHARED_FINISH_TAG, 0);
                WR32A(snd_shared + SND_SHARED_PLAYER_STATUS, 0);
                WR32A(snd_shared + 8, 0);   /* channel and capture status */
                for (int n = 0; n < 16; n++) {
                    for (int v = 0; v < 16; v++) WR16(snd_shared + SND_SHARED_PLAYER(n) + v * 2, SND_DEFAULT_VARIABLE);
                    WR32A(snd_shared + SND_SHARED_PLAYER(n) + 0x20, 0);
                }
                for (int v = 0; v < 16; v++) WR16(snd_shared + SND_SHARED_GLOBALS + v * 2, SND_DEFAULT_VARIABLE);
            }
            if (!snd_timing_on) {
                snd_timing_on = true;
                snd_time0 = time_now();
                snd_frames_done = 0;
            }
            break;
        case SND_START_SEQ:
        case SND_PREPARE_SEQ:   /* player, sequence data, offset of its start, bank */
            if (a0 < 16 && !snd_instant) {
                seq_prepare((int)a0, RD32A(c + 12), RD32A(c + 16));
                seq_players[a0].started = id == SND_START_SEQ;
            }
            diag_hit(DIAG_SND_SEQ);
            LOGT("son", "séquence en %08X lancée sur le lecteur %u (sans son pour l'instant)", RD32A(c + 12), a0);
            break;
        case SND_START_PREPARED_SEQ:
            if (snd_instant) break;
            if (a0 < 16 && seq_players[a0].active) seq_players[a0].started = true;
            break;
        case SND_STOP_SEQ:
            if (snd_instant) break;
            if (a0 < 16) seq_stop((int)a0);
            break;
        case SND_PAUSE_SEQ:
            if (snd_instant) break;
            if (a0 < 16) seq_players[a0].paused = RD32A(c + 12) != 0;
            break;
        case SND_SKIP_SEQ:   /* player, ticks */
            if (snd_instant) break;
            if (a0 < 16)
                for (u32 i = 0, n = RD32A(c + 12); i < n && i < 100000 && seq_players[a0].active; i++)
                    if (!seq_tick((int)a0, &seq_players[a0])) seq_stop((int)a0);
            break;
        case SND_PLAYER_PARAM:   /* player, offset in SNDPlayer, value, size */
            if (snd_instant) break;
            if (a0 < 16 && RD32A(c + 12) == SND_PLAYER_TEMPO_RATIO) seq_players[a0].tempo_ratio = (u16)RD32A(c + 16);
            break;
        case SND_PLAYER_LOCAL_VAR:   /* player, variable, value */
            if (snd_instant) break;
            if (snd_shared && a0 < 16 && RD32A(c + 12) < 16) WR16(seq_var_ptr((int)a0, RD32A(c + 12)), (u16)RD32A(c + 16));
            break;
        case SND_PLAYER_GLOBAL_VAR:   /* variable, value */
            if (snd_instant) break;
            if (snd_shared && a0 < 16) WR16(snd_shared + SND_SHARED_GLOBALS + a0 * 2, (u16)RD32A(c + 12));
            break;
        case SND_INVALIDATE_SEQ:   /* the players whose sequence lies in [a0, a1) stop */
            if (snd_instant) break;
            for (int n = 0; n < 16; n++)
                if (seq_players[n].active && seq_players[n].base >= a0 && seq_players[n].base < RD32A(c + 12)) seq_stop(n);
            break;
        case SND_READ_DRIVER_INFO:
            LOGW("son", "lecture de l'état du pilote son vers %08X non simulée", a0);
            break;
        default:
            LOGT("son", "commande %u (%08X %08X %08X %08X)", id, a0, RD32A(c + 12), RD32A(c + 16), RD32A(c + 20));
            break;
        }
    }
    snd_lists++;
    snd_update_status();
    if (snd_shared) WR32A(snd_shared + SND_SHARED_FINISH_TAG, RD32A(snd_shared + SND_SHARED_FINISH_TAG) + 1);
}

/* ---------------------------------------------------------------------------------------------
 * Real-time clock (NitroSDK RTC). The ARM9 sends a command number in bits 8-14 and waits
 * (spinning, for the synchronous calls) until the ARM7 answers with the same number, bit 15
 * and a result in bits 0-7. The values read go to the system work area, in the RTC chip's
 * own format (BCD): date at 0x027FFDE8 (year, month, day, day of the week), time at
 * 0x027FFDEC (hour, minute, second), status at 0x027FFDEA. The clock starts at the platform's
 * local time and then follows the game's own time (time_now), not the host's: the same session
 * then reads the same times on every run. Settings the game writes (date, alarms) are
 * acknowledged but not kept. */

#define RTC_DATE 0x027FFDE8u
#define RTC_TIME 0x027FFDECu
enum {
    RTC_READ_DATETIME = 0x10, RTC_READ_DATE = 0x11, RTC_READ_TIME = 0x12, RTC_READ_STATUS1 = 0x16,
    RTC_READ_STATUS2 = 0x17,
};
enum { RTC_SUCCESS = 0, RTC_INVALID_COMMAND = 1 };

static u32 bcd(int v) { return (u32)((v / 10) << 4 | (v % 10)); }

#define SYSTEM_CLOCK_HZ 33513982u

static void rtc_read_clock(bool date, bool clock) {
    s64 now = clock_start + (s64)(time_now() / SYSTEM_CLOCK_HZ);
    int y, mo, d, h, mi, s, wday;
    diag_civil(now, &y, &mo, &d, &h, &mi, &s, &wday);
    if (date) WR32A(RTC_DATE, bcd(y % 100) | bcd(mo) << 8 | bcd(d) << 16 | (u32)wday << 24);
    if (clock)   /* bit 6: afternoon, which the chip also sets in 24-hour mode */
        WR32A(RTC_TIME, bcd(h) | (h >= 12 ? 0x40u : 0) | bcd(mi) << 8 | bcd(s) << 16);
}

static void rtc_fifo(u32 data) {
    u32 cmd = (data >> 8) & 0x7F, result = RTC_SUCCESS;
    switch (cmd) {
    case RTC_READ_DATETIME: rtc_read_clock(true, true); break;
    case RTC_READ_DATE: rtc_read_clock(true, false); break;
    case RTC_READ_TIME: rtc_read_clock(false, true); break;
    case RTC_READ_STATUS1:
    case RTC_READ_STATUS2:   /* read by the ARM9 at 0x027FFDEA: no alarm, no interrupt */
        WR16(RTC_DATE + 2, 0);
        break;
    default:
        if (cmd > 0x2F) result = RTC_INVALID_COMMAND;
        LOGD("arm7", "horloge : commande %02X %s", cmd, result == RTC_SUCCESS ? "acceptée sans effet" : "inconnue");
        break;
    }
    LOGT("arm7", "horloge : commande %02X, date %08X heure %08X", cmd, RD32A(RTC_DATE), RD32A(RTC_TIME));
    ipc_arm7_send(PXI_WORD(TAG_RTC, 0x8000 | cmd << 8 | result, false));
}

/* ---------------------------------------------------------------------------------------------
 * FIFO */

void arm7_fifo_from_arm9(u32 word) {
    u32 tag = word & 0x1F, data = word >> 6;
    bool flag = word & PXI_FLAG;
    switch (tag) {
    case TAG_FS:
        card_fifo(data);
        return;
    case TAG_TOUCHPANEL:
        tp_fifo(data);
        return;
    case TAG_SOUND:
        snd_fifo(data);
        return;
    case TAG_RTC:
        rtc_fifo(data);
        return;
    }
    diag_named(DN_ARM7, tag, 0);
    LOGD("arm7", "FIFO <- %08X (canal %u, données %07X%s) : non géré", word, tag, data, flag ? ", drapeau" : "");
}
