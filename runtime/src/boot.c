/* Start of the game, the same on every platform: what the DS firmware and cartridge loader do
 * before the game's first instruction, then the game itself on its own coroutine.
 *
 * Nothing here comes from Nintendo: no BIOS, no firmware dump. The few values the firmware
 * leaves in memory are rebuilt from the cartridge header and the options of the platform. */

#include <stdlib.h>
#include <string.h>

#include "coro.h"
#include "dispatch.h"
#include "platform.h"

void time_force_tick(void);
void profile_report(void);
void arm7_init(const char *save_path, s64 clock);
void arm7_set_buttons(u32 pressed);
void arm7_set_touch(bool pressed, u16 adc_x, u16 adc_y);
void dispatch_track_overlays(void);
void threads_report(void);
void selftest_interp(void);

bool g_selftest_interp;

static u8 header[0x200];

static u32 rd_le32(const u8 *p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((u32)p[3] << 24); }

/* Touch screen calibration written into the firmware settings: two points, raw ADC value and
 * the pixel it stands for. input_set converts pixels back with the same points. */
#define CAL_ADC_X1 0x02DF
#define CAL_ADC_Y1 0x032C
#define CAL_PX_X1 0x20
#define CAL_PX_Y1 0x20
#define CAL_ADC_X2 0x0D3B
#define CAL_ADC_Y2 0x0CE7
#define CAL_PX_X2 0xE0
#define CAL_PX_Y2 0xA0

/* What the firmware leaves in memory for the game: the cartridge header, chip IDs, the user's
 * settings (language, name...), the Wi-Fi MAC address. */
static void boot_area(const BootOptions *opt) {
    mem_copy_in(0x027FFE00, header, 0x170);
    u32 chip_id = cart_chip_id();
    u16 bios_crc = 0x5835;
    for (u32 base = 0x027FF800; base <= 0x027FFC00; base += 0x400) {
        mem_copy_in(base + 0, &chip_id, 4);
        mem_copy_in(base + 4, &chip_id, 4);
        mem_copy_in(base + 8, header + 0x15E, 2);   /* header CRC */
        mem_copy_in(base + 10, header + 0x6C, 2);   /* secure area CRC */
    }
    mem_copy_in(0x027FF850, &bios_crc, 2);
    mem_copy_in(0x027FFC10, &bios_crc, 2);
    u16 boot = 1;
    mem_copy_in(0x027FFC40, &boot, 2);

    u8 user[0x70];
    memset(user, 0, sizeof user);
    user[0] = 5;                                   /* version */
    user[2] = 11;                                  /* favorite color */
    user[3] = 1;                                   /* birthday: 1 January */
    user[4] = 1;
    int len = 0;
    while (len < 10 && opt->user_name[len]) len++;
    if (len == 0) {
        static const char def[] = "Celestrien";
        for (len = 0; def[len]; len++) user[6 + 2 * len] = (u8)def[len];
    } else {
        memcpy(user + 6, opt->user_name, 2 * (size_t)len);
    }
    user[0x1A] = (u8)len;
    u16 cal1[] = {CAL_ADC_X1, CAL_ADC_Y1}, cal2[] = {CAL_ADC_X2, CAL_ADC_Y2};
    memcpy(user + 0x58, cal1, 4);
    user[0x5C] = CAL_PX_X1;
    user[0x5D] = CAL_PX_Y1;
    memcpy(user + 0x5E, cal2, 4);
    user[0x62] = CAL_PX_X2;
    user[0x63] = CAL_PX_Y2;
    user[0x64] = (u8)(opt->language >= 0 && opt->language <= 5 ? opt->language : 1);
    mem_copy_in(0x027FFC80, user, sizeof user);

    /* The console's MAC address (OS_GetMacAddress), copied there from the firmware as on a
     * real console, whose firmware always holds one: the game reads it while it starts.
     * Nintendo's prefix, the rest made up. */
    static const u8 mac[6] = {0x00, 0x09, 0xBF, 0x5A, 0x3C, 0x71};
    mem_copy_in(0x027FFCF4, mac, sizeof mac);
}

/* The ARM9 binary as loaded, kept for the self-test (selftest.c). */
u8 *g_arm9_image;
u32 g_arm9_addr, g_arm9_size, g_arm9_params;

static void load_program(u32 hdr_off) {
    u32 rom_off = rd_le32(header + hdr_off), entry = rd_le32(header + hdr_off + 4);
    u32 ram = rd_le32(header + hdr_off + 8), size = rd_le32(header + hdr_off + 12);
    u8 *buf = malloc(size);
    if (!buf) fatal("mémoire insuffisante");
    cart_read(rom_off, buf, size);
    mem_copy_in(ram, buf, size);
    if (hdr_off == 0x20 && g_selftest_interp) {
        g_arm9_image = buf;
        g_arm9_addr = ram;
        g_arm9_size = size;
        /* end of the compressed part, in the SDK's module parameters (_start_ModuleParams) */
        g_arm9_params = rd_le32(buf + 0xBB4);
    } else {
        free(buf);
    }
    LOGI("boot", "%s chargé en %08X (%u octets)", hdr_off == 0x20 ? "ARM9" : "ARM7", ram, size);
    (void)entry;
}

static void game_main(void *arg) {
    (void)arg;
    threads_init();   /* the game's first thread is this coroutine */
    u32 entry = rd_le32(header + 0x24);
    cpu.r[13] = 0x02FFFC00;   /* the startup code sets its own stacks */
    cpu.r[14] = 0xFFFF0F00;
    rt_call(entry);
    fatal("le jeu est sorti de son point d'entrée");
}

void runtime_run(const BootOptions *opt) {
    if (!cart_open(opt->rom_path)) fatal("impossible d'ouvrir la ROM %s", opt->rom_path);
    cart_read(0, header, sizeof header);
    /* The recompiled code is that of one version of the game: its ROM must be that one too. */
    if (memcmp(header + 0x0C, g_version.code, 4) != 0)
        fatal("%s n'est pas Dragon Quest IX, version %s (%s) : c'est %.4s. Cette application a été fabriquée "
              "depuis la version %s, elle ne lit que celle-là.", opt->rom_path, g_version.name, g_version.code,
              (const char *)header + 0x0C, g_version.name);

    mem_init();
    io_init();
    gpu3d_init();
    gpu2d_init();
    cpu_reset();
    boot_area(opt);
    arm7_init(opt->save_path, opt->clock);
    load_program(0x20);
    load_program(0x30);
    time_advance_to(0);

    /* The game runs on its own coroutine; this one stays for the platform. */
    Coro *game = coro_create(game_main, NULL, CORO_STACK_GAME);
    coro_switch(game);
    fatal("retour inattendu au programme principal");
}

/* time.c calls this at the start of each VBlank. */
void frontend_vblank(void) {
    PROF_PHASE(PH_VBLANK);
    gpu2d_vblank();   /* the frame's last lines drawn, before the game changes the graphics */
    if (g_selftest_interp && g_frame == 30) selftest_interp();
    dispatch_track_overlays();
    gpu3d_vblank();
    diag_frame();
    if (g_frame % 60 == 0) {
        LOGD("image", "image %llu", (unsigned long long)g_frame);
        profile_report();
        diag_prof_reset();
        log_flush_soon();
        if (g_frame % 600 == 0) {
            threads_report();
            coro_report();
        }
    }
    platform_vblank();
    PROF_END();
}

/* time.c calls this at line 215, where a DS starts rendering the 3D. */
void frontend_render3d(void) {
    gpu3d_frame();
}

void input_set(u32 buttons, bool touching, int x, int y, int stick) {
    diag_input(buttons & 0xFFF, touching && x >= 0 && x < 256 && y >= 0 && y < 192, x, y, stick);
    arm7_set_buttons(buttons & 0xFFF);
    stick_set(stick);
    if (touching && x >= 0 && x < 256 && y >= 0 && y < 192) {
        int ax = CAL_ADC_X1 + (x - CAL_PX_X1) * (CAL_ADC_X2 - CAL_ADC_X1) / (CAL_PX_X2 - CAL_PX_X1);
        int ay = CAL_ADC_Y1 + (y - CAL_PX_Y1) * (CAL_ADC_Y2 - CAL_ADC_Y1) / (CAL_PX_Y2 - CAL_PX_Y1);
        arm7_set_touch(true, (u16)(ax < 0 ? 0 : ax > 0xFFF ? 0xFFF : ax), (u16)(ay < 0 ? 0 : ay > 0xFFF ? 0xFFF : ay));
    } else {
        arm7_set_touch(false, 0, 0);
    }
}
