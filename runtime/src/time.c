/* Virtual time. The game's code runs without counting cycles; it spends an instruction budget
 * at each loop iteration (TICK in the generated code). When the budget runs out, or when the
 * game waits for an interrupt, time moves forward here: display lines, VBlank, timers. One
 * instruction counts as CYCLES_PER_INSN cycles of the 33.51 MHz system clock. */

#include "runtime.h"
#include "sound.h"

#define CYCLES_PER_INSN 1
#define MAX_SLICE 4096
#define HBLANK_START 1606

static s32 budget_start = 1;   /* (and g_budget, mem_init) */
static u64 now_base;          /* time when the current budget was given */
u64 g_frame;

/* Display */
static u32 line;              /* current line (VCOUNT) */
static u64 line_start;        /* when it started */
static bool in_hblank;

/* Implemented in io.c */
void io_display_line(u32 line);
void io_display_hblank(u32 line);
void io_timers_update(u64 now);
u64 io_timers_next_event(void);
void frontend_vblank(void);
void frontend_render3d(void);
void arm7_vblank(void);
void arm7_sound_due(void);

u64 time_now(void) {
    return now_base + (u64)(s64)(budget_start - g_budget) * CYCLES_PER_INSN;
}

u32 time_vcount(void) { return line; }
bool time_in_hblank(void) { return in_hblank; }

static u64 next_display_event(void) {
    return in_hblank ? line_start + CYCLES_PER_LINE : line_start + HBLANK_START;
}

static void display_event(void) {
    if (!in_hblank) {
        in_hblank = true;
        io_display_hblank(line);
        return;
    }
    in_hblank = false;
    line_start += CYCLES_PER_LINE;
    line = (line + 1) % LINES_PER_FRAME;
    if (line == 192) {
        g_frame++;
        arm7_vblank();
        frontend_vblank();
    } else if (line == 215) {
        frontend_render3d();
    }
    io_display_line(line);
    if (UNLIKELY(now_base >= g_sound_alarm)) arm7_sound_due();
}

static u64 next_event(void) {
    u64 next = next_display_event();
    u64 tn = io_timers_next_event();
    return tn < next ? tn : next;
}

/* The timers count when somebody reads them (io.c); here, only an overflow that matters. */
static void timers_reach(u64 now) {
    if (now >= io_timers_next_event()) io_timers_update(now);
}

static void event_at(u64 when) {
    now_base = when;
    timers_reach(when);
    if (when == next_display_event()) display_event();
}

void time_advance_to(u64 when) {
    PROF_PHASE(PH_EVENTS);
    /* While events are processed, time_now() is exactly the event's time. */
    now_base = time_now();
    budget_start = g_budget = 0;
    if (when < now_base) when = now_base;
    for (u64 next; (next = next_event()) <= when;) event_at(next);
    now_base = when;
    u64 slice = (next_event() - now_base) / CYCLES_PER_INSN;
    if (slice > MAX_SLICE) slice = MAX_SLICE;
    if (slice < 1) slice = 1;
    budget_start = g_budget = (s32)slice;
    PROF_END();
}

u64 time_next_event(void) { return next_event(); }

/* Something changed (an interrupt was requested or enabled): end the budget now, without
 * counting more time, so the next loop iteration goes through rt_tick. */
void time_force_tick(void) {
    budget_start -= g_budget;
    g_budget = 0;
}

/* Halt (BIOS) or CP15 wait for interrupt: time runs until an enabled interrupt is requested. */
void time_halt(void) {
    if (!io_irq_waiting()) {
        PROF_PHASE(PH_EVENTS);
        time_advance_to(time_now());   /* what is late first */
        budget_start = g_budget = 0;
        const u64 from = now_base;
        for (u32 guard = 0; !io_irq_waiting(); guard++) {
            if (guard > 10u * LINES_PER_FRAME * 2) fatal("attente d'interruption sans fin (IE=%08X)", io_read32(0x04000210));
            event_at(next_event());
        }
        g_halted_cycles += now_base - from;
        time_advance_to(now_base);   /* the budget up to the next event */
        PROF_END();
    }
    cpu_check_irq();
}
