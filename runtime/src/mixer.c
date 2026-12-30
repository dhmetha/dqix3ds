/* The 16 channels of the DS: their registers, one sound frame at a time, to samples.
 *
 * A channel plays its samples one after the other, each for a period (in units of 2 cycles) that has
 * nothing to do with the 512 units between two samples of the output: the output repeats a sample or
 * skips some, as the DS does, without interpolation. A streamed channel does the same as long as it
 * stays close to the game's time; beyond, its steps are stretched to stay there (set_stream_step).
 *
 * Nothing here is shared with the rest but the game's memory, only read: it may run on another thread. */

#include <stdbool.h>
#include <string.h>

#include "runtime.h"
#include "sound.h"

#define UNITS_PER_SAMPLE (SOUND_SAMPLE_CYCLES / 2)
#define UNITS_PER_FRAME (SOUND_FRAME_CYCLES / 2)
#define STREAM_SLACK (32 * (s32)UNITS_PER_SAMPLE)   /* 1 ms */
#define FULL 0x7FFF
#define ADPCM_INDEXES 89

typedef enum { PCM8, PCM16, ADPCM, PSG, NOISE } Format;   /* (the first four as in SOUNDxCNT) */

typedef struct {
    bool playing, streamed;
    Format format;
    s16 left, right;            /* volumes, 12 bits */
    s16 value;                  /* the sample being played */
    u32 next;                   /* the number of the one after */
    u32 spent, period;          /* units gone by since it started, and how many it lasts */
    u32 step;                   /* units from a sample of the output to the next */
    s32 late;                   /* streamed: units behind the game's time (less than 0: ahead) */
    u32 longer;                 /* ... and samples of this frame whose step has one unit more */
    const u8 *data;
    u32 end, loop;              /* number of samples, and of the first one of the loop (`end`: played once) */
    u32 row, loop_row;          /* ADPCM: place in adpcm_moves, now and where the loop starts... */
    s16 loop_value;             /* ... with the sample before */
    u32 low;                    /* PSG: how many eighths of the wave are low */
    u32 lfsr;
} Channel;

static Channel channels[SOUND_CHANNELS];

/* ---------------------------------------------------------------------------------------------
 * Samples, one function per format: the next `count` of the channel, fewer at the end of a sound played
 * once. */

/* What a nibble does, a row of 16 for each step: the change of the sample (from bit 11 up) and the next row. */
static s32 adpcm_moves[ADPCM_INDEXES * 16];

/* The steps of IMA-ADPCM: from 7 to 11, then a tenth more each time, up to the largest sample. */
static void adpcm_init(void) {
    static const s8 index_change[8] = {-1, -1, -1, -1, 2, 4, 6, 8};
    u32 x = 0x776D2;
    for (int i = 0; i < ADPCM_INDEXES; i++, x += x / 10) {
        const u32 step = i < 5 ? 7 + (u32)i : x >> 16 > FULL ? FULL : x >> 16;
        for (int n = 0; n < 16; n++) {
            const s32 change = (s32)((step >> 3) + (n & 1 ? step >> 2 : 0) + (n & 2 ? step >> 1 : 0) + (n & 4 ? step : 0));
            int next = i + index_change[n & 7];
            next = next < 0 ? 0 : next > ADPCM_INDEXES - 1 ? ADPCM_INDEXES - 1 : next;
            adpcm_moves[i * 16 + n] = (n & 8 ? -change : change) * 2048 + next * 16;
        }
    }
}

/* How many samples follow without a jump, `count` at most; 0 at the end of a sound played once. */
static u32 in_a_row(Channel *c, u32 count) {
    if (c->next == c->end) c->next = c->loop;
    const u32 left = c->end - c->next;
    return count < left ? count : left;
}

static u32 pcm8_read(Channel *c, s16 *out, u32 count) {
    u32 have = 0;
    for (u32 n; (n = in_a_row(c, count - have)); c->next += n)
        for (const s8 *p = (const s8 *)c->data + c->next, *stop = p + n; p < stop;) out[have++] = (s16)(*p++ * 256);
    return have;
}

static u32 pcm16_read(Channel *c, s16 *out, u32 count) {
    u32 have = 0;
    for (u32 n; (n = in_a_row(c, count - have)); c->next += n, have += n)
        memcpy(out + have, (const s16 *)c->data + c->next, n * sizeof *out);
    return have;
}

static u32 adpcm_read(Channel *c, s16 *out, u32 count) {
    u32 have = 0;
    s32 value = c->value;
    while (have < count) {
        if (c->next == c->end) {
            if (c->loop == c->end) break;
            c->next = c->loop;
            c->row = c->loop_row;
            value = c->loop_value;
        }
        if (c->next == c->loop) {
            c->loop_row = c->row;
            c->loop_value = (s16)value;
        }
        const u32 stop = c->next < c->loop ? c->loop : c->end;
        const u32 last = stop - c->next < count - have ? stop : c->next + count - have;
        const u32 *words = (const u32 *)c->data;
        u32 at = c->next, row = c->row, nibbles = words[at / 8] >> at % 8 * 4;
        for (;;) {
            const s32 move = adpcm_moves[row + (nibbles & 15)];
            value += move >> 11;
            if (value > FULL) value = FULL;
            if (value < -FULL) value = -FULL;
            row = (u32)move & 2047;
            out[have++] = (s16)value;
            if (++at == last) break;
            nibbles >>= 4;
            if (!(at % 8)) nibbles = words[at / 8];
        }
        c->next = at;
        c->row = row;
    }
    return have;
}

static u32 psg_read(Channel *c, s16 *out, u32 count) {
    for (u32 i = 0; i < count; i++) out[i] = (c->next++ & 7) < c->low ? -FULL : FULL;
    return count;
}

static u32 noise_read(Channel *c, s16 *out, u32 count) {
    for (u32 i = 0; i < count; i++) {
        const u32 carry = c->lfsr & 1;
        c->lfsr = c->lfsr >> 1 ^ (carry ? 0x6000 : 0);
        out[i] = carry ? -FULL : FULL;
    }
    return count;
}

static u32 (*const readers[])(Channel *, s16 *, u32) = {
    [PCM8] = pcm8_read, [PCM16] = pcm16_read, [ADPCM] = adpcm_read, [PSG] = psg_read, [NOISE] = noise_read,
};

/* ---------------------------------------------------------------------------------------------
 * A channel in the mix */

#define LINE 256u   /* samples read in one go */

/* line[0] is the sample being played: n samples of the output from there. */
static void mix_line(const Channel *c, const s16 *line, s32 (*mix)[2], u32 n) {
    const s16 left = c->left, right = c->right;
    const u32 whole = c->step / c->period;
    const s32 part = (s32)(c->step % c->period), period = (s32)c->period;
    s32 rest = period - (s32)c->spent;
    for (s32 *m = mix[0], *stop = mix[n]; m < stop; m += 2) {
        const s16 v = *line;
        m[0] += v * left;
        m[1] += v * right;
        line += whole;
        rest -= part;
        if (rest <= 0) {
            rest += period;
            line++;
        }
    }
}

static void mix_channel(Channel *c, s32 (*mix)[2], u32 n) {
    s16 line[LINE + 1];
    while (n && c->playing) {
        u32 part = n;   /* of the output, for which LINE samples are enough */
        if (c->spent >= c->period) part = 1;   /* (a shorter period than before: several samples are over at once) */
        else if (c->spent + n * c->step >= LINE * c->period) part = (LINE * c->period - c->spent) / c->step;
        if (!part) part = 1;
        const u32 units = c->spent + part * c->step;
        u32 count = units / c->period, have = 0;
        line[0] = c->value;
        while (count) {   /* (more than once for a single sample of the output only) */
            const u32 want = count < LINE ? count : LINE;
            have = readers[c->format](c, line + 1, want);
            if (have < want) {
                memset(line + 1 + have, 0, (want - have) * sizeof *line);
                c->playing = false;
                break;
            }
            c->value = line[want];
            count -= want;
        }
        mix_line(c, line, mix, part);
        c->spent = units % c->period;
        mix += part;
        n -= part;
    }
}

/* ---------------------------------------------------------------------------------------------
 * Registers */

/* Where the sound's words are; NULL when they are not all in the main RAM (or one of its mirrors). */
static const u8 *samples(const SoundChannel *reg, u32 words) {
    u32 offset = reg->src & (MAIN_RAM_SIZE - 1) & ~3u;
    if (reg->src >> 24 != 2 || words > (MAIN_RAM_SIZE - offset) / 4) return NULL;
    const u8 *ram = mem_ptr(0x02000000);
    return ram ? ram + offset : NULL;
}

static void start(Channel *c, u32 n, const SoundChannel *reg) {
    c->format = (Format)(reg->cnt >> 29 & 3);
    c->playing = false;
    c->next = 0;
    c->spent = 0;
    c->late = 0;
    if (c->format == PSG) {
        if (n < 8) return;   /* these channels have neither */
        if (n >= 14) c->format = NOISE;
        u32 duty = reg->cnt >> 24 & 7;
        c->low = duty == 7 ? 8 : 7 - duty;
        c->lfsr = 0x7FFF;
    } else {
        u32 words = reg->loop + reg->len, per_word = c->format == PCM8 ? 4 : c->format == PCM16 ? 2 : 8;
        c->data = samples(reg, words);
        if (!c->data || !words) return;
        c->end = words * per_word;
        if (c->format == ADPCM) {   /* the first word: the state before the first sample */
            u32 header = *(const u32 *)c->data;
            c->data += 4;
            c->end -= per_word;
            c->value = (s16)header;
            c->row = header >> 16 & 0x7F;
            if (c->row > ADPCM_INDEXES - 1) c->row = ADPCM_INDEXES - 1;
            c->row *= 16;
        }
        c->loop = c->end;
        if ((reg->cnt >> 27 & 3) == 1) c->loop -= reg->len * per_word < c->end ? reg->len * per_word : c->end;
    }
    c->playing = readers[c->format](c, &c->value, 1);
}

/* Volume and pan count 128 when they are at 127. With 12 bits, 16 channels at their loudest fit in the
 * 32 bits of the mix. */
static void set_volume(Channel *c, u32 cnt) {
    static const u8 divider_shift[4] = {0, 1, 2, 4};
    u32 volume = cnt & 0x7F, pan = cnt >> 16 & 0x7F, shift = 2 + divider_shift[cnt >> 8 & 3];
    if (volume == 127) volume = 128;
    if (pan == 127) pan = 128;
    c->left = (s16)(volume * (128 - pan) >> shift);
    c->right = (s16)(volume * pan >> shift);
}

/* The steps of a streamed channel in a frame of n samples. The game writes its buffer again behind it,
 * at its own time: the channel may be a little late or early, to play its samples one by one in spite of
 * the frames of 170 or 171, but no more than STREAM_SLACK. */
static void set_stream_step(Channel *c, u32 n) {
    s32 units = (s32)(n * UNITS_PER_SAMPLE), late = c->late + (s32)UNITS_PER_FRAME - units;
    c->late = late;
    if (!n) return;   /* (for the next frame) */
    if (late > STREAM_SLACK) c->late = STREAM_SLACK;
    if (late < -STREAM_SLACK) c->late = -STREAM_SLACK;
    units += late - c->late;
    c->longer = (u32)units % n;
    c->step = (u32)units / n;
}

/* ---------------------------------------------------------------------------------------------
 * The mix */

static s16 clip(s32 v) { return (s16)(v > 32767 ? 32767 : v < -32768 ? -32768 : v); }

static void mix_channels(s16 (*out)[2], u32 n) {
    s32 mix[MIXER_MAX][2];
    memset(mix, 0, n * sizeof *mix);
    for (Channel *c = channels; c < channels + SOUND_CHANNELS; c++) {
        const u32 longer = c->longer;
        c->step++;
        mix_channel(c, mix, longer);
        c->step--;
        mix_channel(c, mix + longer, n - longer);
        c->longer = 0;
    }
    for (u32 i = 0; i < n; i++) {
        out[i][0] = clip(mix[i][0] >> 12);
        out[i][1] = clip(mix[i][1] >> 12);
    }
}

void mixer_frame(const SoundFrame *f, s16 (*out)[2], u32 n) {
    if (!adpcm_moves[0]) adpcm_init();
    for (u32 i = 0; i < SOUND_CHANNELS; i++) {
        Channel *c = &channels[i];
        const SoundChannel *reg = &f->ch[i];
        if (!(f->on >> i & 1)) c->playing = false;
        else if (f->started >> i & 1) start(c, i, reg);
        if (!c->playing) continue;
        c->streamed = f->streamed >> i & 1;
        set_volume(c, reg->cnt);
        c->period = 65536 - reg->timer;
        c->step = UNITS_PER_SAMPLE;
        if (c->streamed) set_stream_step(c, n);
    }
    mix_channels(out, n);
}

void mixer_hold(s16 (*out)[2], u32 n) {
    for (Channel *c = channels; c < channels + SOUND_CHANNELS; c++)
        if (c->streamed) c->step = 0;
    mix_channels(out, n);
}

void mixer_stop(u16 mask) {
    for (u32 i = 0; i < SOUND_CHANNELS; i++)
        if (mask >> i & 1) channels[i].playing = false;
}

u32 mixer_pace(s32 ahead, s32 lead, u32 speed) {
    static u32 rest;   /* cycles */
    const s32 frame = (s32)(SOUND_FRAME_CYCLES / speed), most = frame / 16;
    const s32 more = (lead - ahead) * (s32)(SOUND_SAMPLE_CYCLES / 256);   /* closed over some 256 frames: nobody hears it */
    rest += (u32)(frame + (more < -most ? -most : more > most ? most : more));
    const u32 n = rest / SOUND_SAMPLE_CYCLES;
    rest %= SOUND_SAMPLE_CYCLES;
    return n;
}
