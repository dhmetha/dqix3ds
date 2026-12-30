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

#include "platform.h"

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

static void snd_run(void);

/* Once per frame, at the start of VBlank. */
void arm7_vblank(void) {
    if (save_dirty && (g_frame - save_last >= SAVE_QUIET || g_frame - save_first >= SAVE_LATEST)) save_flush();
    buttons_xy_update();
    snd_run();
    if (tp_auto) {
        tp_write_sample();
        ipc_arm7_send(PXI_WORD(TAG_TOUCHPANEL, TP_NOTIFY << 8, false));
    }
}

/* ---------------------------------------------------------------------------------------------
 * Sound (NitroSDK SND). The ARM9 sends lists of commands (SNDCommand: next, id, arg[4]); the
 * ARM7 runs them (sound.c) and counts the lists done in the shared work area, which the ARM9
 * watches to reuse the commands. */

#define SND_SHARED_WORK 29           /* the command that gives the address of the shared work area */
#define SND_SHARED_FINISH_TAG 0x00

static u32 snd_shared;

/* The sound frames due by now. */
static void snd_run(void) {
    for (const u64 now = time_now(); g_sound_next <= now;) {
        SoundFrame f;
        sound_frame(&f);
        platform_sound(&f);
    }
}

static void snd_fifo(u32 data) {
    if (data == 0) return; /* "please run the commands": they already were */
    diag_hit(DIAG_SND_LIST);
    snd_run();
    u32 count = 0;
    for (u32 c = data; c != 0 && count < 4096; c = RD32A(c), count++) {
        const u32 id = RD32A(c + 4), arg[4] = {RD32A(c + 8), RD32A(c + 12), RD32A(c + 16), RD32A(c + 20)};
        diag_named(DN_SND_CMD, id, 0);
        if (id == SND_SHARED_WORK) snd_shared = arg[0];
        if (!snd_instant) sound_command(id, arg);
    }
    if (snd_shared) WR32A(snd_shared + SND_SHARED_FINISH_TAG, RD32A(snd_shared + SND_SHARED_FINISH_TAG) + 1);
}

/* An alarm is due (time.c): the game answers by refilling the part of a stream's buffer that has just
 * been played, so it must have been mixed. */
void arm7_sound_due(void) {
    snd_run();
    platform_sound_sync(0);
    sound_alarms(time_now());
}

void arm7_sound_alarm(u32 no, u32 id) { ipc_arm7_send(PXI_WORD(TAG_SOUND, no | id << 8, false)); }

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
