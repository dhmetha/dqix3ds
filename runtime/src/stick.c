/* The circle pad steers the hero in the field at any angle.
 *
 * The game moves the hero two ways (HeroControl, 02038148 in the European version): with the
 * D-pad, in eight directions turned by the camera's angle and pulled toward the line of the
 * path the hero walks on, or with a stylus drag on the bottom screen, at any angle. The 3DS
 * circle pad also gives the game the D-pad, for the menus; when the game asks HeroControl
 * where the hero goes, the runtime answers with the pad's own angle instead, the way the
 * stylus does: same walk, same camera, any direction.
 *
 * The pad's direction is one of 256 (0 toward the camera, 64 right, 128 away from it, 192
 * left: the game's own angles, which are radians in 20.12 fixed point, 0 toward the camera).
 * It is recorded with the buttons in the session's inputs, so a replay steers the same way. */

#include <math.h>

#include "dispatch.h"
#include "platform.h"

#define STICK_STEPS 256
#define TWO_PI 0x6488            /* 2 pi in 20.12 fixed point */

/* The hero's controller (r0 of HeroControl): the same offsets in every version. */
#define HERO_KIND 0x0C0          /* u8: 0 and 0x0A start the walk the way the D-pad does */
#define HERO_ENABLED 0x252       /* u8: the player may move the hero */
#define HERO_PATH_DIR 0x255      /* s8: the D-pad direction the path pull was worked out for */
#define TOUCH_HELD 0x24          /* u16 in TouchInput: the stylus is down */
#define CAMERA 0x3B0             /* in the camera holder */
#define CAMERA_YAW 0x70          /* s32, radians 20.12 */
#define FIELD_BUSY 0x14          /* s32 in the field manager: > 0, the hero may not walk */

static int stick_dir = -1;       /* as the game gets it this frame; -1 at rest */

void stick_set(int dir) {
    stick_dir = dir >= 0 ? dir % STICK_STEPS : -1;
}

int stick_direction(float right, float down, int previous) {
    float steps = atan2f(right, down) * (STICK_STEPS / 6.2831853f);
    if (previous >= 0) {   /* a little hysteresis: no back and forth on a boundary */
        float d = fmodf(steps - (float)previous + 1.5f * STICK_STEPS, (float)STICK_STEPS) - 0.5f * STICK_STEPS;
        if (fabsf(d) < 0.75f) return previous;
    }
    return (int)lroundf(steps) & (STICK_STEPS - 1);
}

static bool in_ram(u32 a) {   /* main RAM and the DTCM (where the camera is) */
    return a >= 0x02000000 && a < 0x03000000 && !(a & 3);
}

void O_HeroControl(void);   /* the game's own (recomp.py, original_name) */

void hook_HeroControl(void) {
    const u32 hero = cpu.r[0];
    if (stick_dir < 0 || RD16(g_version.touch_input + TOUCH_HELD) || !RD8(hero + HERO_ENABLED)) {
        O_HeroControl();
        return;
    }
    u32 camera = RD32A(g_version.camera_holder + CAMERA);
    u32 field = RD32A(g_version.field_manager + 4);
    if (!in_ram(camera) || !in_ram(field) || (s32)RD32A(field + FIELD_BUSY) > 0) {
        O_HeroControl();   /* the hero may not walk now: the game's own answer */
        return;
    }
    /* What the D-pad branch does, with the pad's angle and without the pull toward the path
     * (the stylus has none either). */
    const u32 lr = cpu.r[14];
    u32 kind = RD8(hero + HERO_KIND);
    cpu.r[0] = hero;
    cpu.r[1] = 1;   /* walking */
    rt_call(kind == 0 || kind == 0x0A ? g_version.hero_walk : g_version.hero_set_state);
    s32 angle = (s32)(stick_dir * TWO_PI / STICK_STEPS) + (s32)RD32A(camera + CAMERA_YAW);
    angle %= TWO_PI;
    if (angle < 0) angle += TWO_PI;
    cpu.r[0] = hero;
    cpu.r[1] = (u32)angle;
    rt_call(g_version.hero_set_heading);
    WR8(hero + HERO_PATH_DIR, 0xFF);
    cpu.r[14] = lr;
}
