/* The DS's sound driver, which runs on its ARM7: here natively, on the game's thread.
 *
 * The game asks for sequences (musics, jingles, effects) on 16 players. A sequence is up to 16 tracks
 * of commands: notes, rests, settings, loops. A note takes a voice, one for each channel of the
 * hardware, which follows it until its end: envelope, vibrato, glide. Every sound frame (5.2 ms) the
 * players move on, then the voices, and what changed goes to the registers of the channels at the
 * beginning of the next frame.
 *
 * All of it is as the driver of the game's own ARM7 does it, to the last bit of the registers: the
 * game watches some of it (shared work), and waits for the end of its sequences. */

#include <math.h>
#include <string.h>

#include "platform.h"

/* ---------------------------------------------------------------------------------------------
 * Tables. Volumes are in tenths of a decibel (0: as recorded), pitches in 1/64 of a semitone. */

#define SILENCE (-723)
#define SEMITONE 64
#define OCTAVE (12 * SEMITONE)

static s16 decibels[128];                /* of a setting from 0 to 127, squared */
static u8 volume_of[1 - SILENCE];        /* register volume, from SILENCE up; for its divider see volume_register */
static u16 pitch_of[OCTAVE];             /* 65536 x (2^(n/768) - 1) */
static s8 sine[33];                      /* a quarter of a wave */
static const u8 divider_shift[4] = {0, 1, 2, 4};
/* The slowest attacks have a formula, the 19 fastest this list (127 down to 109). */
static const u8 fast_attack[19] = {0, 1, 5, 14, 26, 38, 51, 63, 73, 84, 92, 100, 109, 116, 123, 127, 132, 137, 143};

static void volume_table_init(void) {   /* (in the BIOS on the DS) */
    for (int n = 0; n <= -SILENCE; n++) {
        int level = n + SILENCE, k = level < -240 ? 16 : level < -120 ? 4 : level < -60 ? 2 : 1;
        volume_of[n] = (u8)floor(127 * pow(10, level / 200.0) * k + 1e-9);
    }
}

static void pitch_table_init(void) {    /* (in the BIOS on the DS) */
    for (int n = 0; n < OCTAVE; n++) pitch_of[n] = (u16)floor((pow(2, n / 768.0) - 1) * 65536 + 0.5);
}

static void tables_init(void) {
    volume_table_init();
    pitch_table_init();
    decibels[0] = -32768;
    for (int n = 1; n < 128; n++) decibels[n] = (s16)fmax(SILENCE + 1, floor(400 * log10(n / 127.0) + 0.5));
    for (int n = 0; n <= 32; n++) sine[n] = (s8)floor(127 * sin(n * (3.14159265358979 / 64)) + 0.5);
}

static s32 decibels_of(u32 setting) { return decibels[setting & 127]; }   /* (above, the DS reads past its table) */

/* The volume and the divider (bits 8-9) of a level. */
static u16 volume_register(s32 level) {
    if (level < SILENCE) level = SILENCE;
    if (level > 0) level = 0;
    u32 divider = level < -240 ? 3 : level < -120 ? 2 : level < -60 ? 1 : 0;
    return (u16)(volume_of[level - SILENCE] | divider << 8);
}

/* The period of a sound, `pitch` higher than its own. */
static u16 period_at(u32 period, s32 pitch) {
    s32 octaves = -pitch / OCTAVE, rest = -pitch % OCTAVE;
    if (rest < 0) {
        rest += OCTAVE;
        octaves--;
    }
    u64 p = (u64)(0x10000u + pitch_of[rest]) * period;
    s32 shift = octaves - 16;
    if (shift > 0) {
        if (shift >= 32 || p >> (32 - shift)) return 0xFFFF;
        p <<= shift;
    } else {
        p = shift > -64 ? p >> -shift : 0;
    }
    return (u16)(p < 16 ? 16 : p > 0xFFFF ? 0xFFFF : p);
}

static u32 random_state = 0x12345678;

static u32 random16(void) {
    random_state = random_state * 1664525u + 1013904223u;
    return random_state >> 16;
}

/* ---------------------------------------------------------------------------------------------
 * The channels of the hardware: their registers, and when a sound played once is over. */

#define CNT_HOLD 0x8000u
#define FORMAT_PSG 3u          /* (noise on channels 14 and 15) */
enum { REPEAT_LOOP = 1, REPEAT_ONCE = 2 };
#define START_UP 3             /* periods before the first sample is heard */

static SoundFrame regs;        /* `started`: since the last frame handed over */
static u16 busy;               /* the start bits: they clear at the end of a sound played once */
static u16 handed;             /* channels of the last frame handed over whose stop the platform was not told */
static struct { u32 periods, units; } played[SOUND_CHANNELS];   /* units of 2 cycles */

static void channel_start(u32 n) {
    u16 bit = (u16)(1u << n);
    if (!(busy & bit)) {
        regs.started |= bit;
        played[n].periods = played[n].units = 0;
    }
    busy |= bit;
    regs.on |= bit;
}

static void channel_stop(u32 n, bool hold) {
    u16 others = (u16)~(1u << n);
    busy &= others;
    regs.on &= others;
    regs.streamed &= others;
    if (hold) regs.ch[n].cnt |= CNT_HOLD;
}

static void channel_set(u32 n, SoundChannel reg) {
    channel_stop(n, false);
    regs.ch[n] = reg;
}

static void channel_volume(u32 n, u16 volume) { regs.ch[n].cnt = (regs.ch[n].cnt & 0xFFFF0000u) | volume; }
static void channel_pan(u32 n, u32 pan) { regs.ch[n].cnt = (regs.ch[n].cnt & 0xFF00FFFFu) | (pan & 0x7F) << 16; }

/* A sound frame goes by. */
static void channels_play(void) {
    static const u8 samples_per_word[3] = {4, 2, 8};   /* PCM8, PCM16, ADPCM (its first word counts too) */
    for (u32 n = 0; n < SOUND_CHANNELS; n++) {
        const SoundChannel *reg = &regs.ch[n];
        u32 format = reg->cnt >> 29 & 3;
        if (!(busy >> n & 1) || (reg->cnt >> 27 & 3) != REPEAT_ONCE || format == FORMAT_PSG) continue;
        u32 period = 65536u - reg->timer, units = played[n].units + SOUND_FRAME_CYCLES / 2;
        played[n].periods += units / period;
        played[n].units = units % period;
        if (played[n].periods >= START_UP + (reg->loop + reg->len) * samples_per_word[format]) busy &= (u16)~(1u << n);
    }
}

/* Before the game does what it wants with the samples of these channels: the platform may still be
 * playing the last frame it got. */
static void channels_silenced(u32 mask) {
    u16 over = (u16)(handed & mask & (~busy | regs.started));
    if (!over) return;
    handed &= (u16)~over;
    platform_sound_sync(over);
}

/* ---------------------------------------------------------------------------------------------
 * Voices */

typedef struct {
    u8 target;   /* 0 pitch, 1 volume, 2 pan */
    u8 speed, depth, range;
    u16 delay;   /* sound frames before it starts */
} Vibrato;
enum { VIBRATO_PITCH, VIBRATO_VOLUME, VIBRATO_PAN };
static const Vibrato no_vibrato = {.speed = 16, .range = 1};

typedef enum { ATTACK, DECAY, SUSTAIN, RELEASE } Stage;
typedef enum { VOICE_SAMPLES, VOICE_PSG, VOICE_NOISE } VoiceKind;
/* What changed since the registers were written. */
enum { SYNC_START = 1, SYNC_STOP = 2, SYNC_TIMER = 4, SYNC_VOLUME = 8, SYNC_PAN = 16 };

typedef struct Voice {
    struct Track *track;     /* whose note it plays; NULL: let go, it goes on to its end alone */
    struct Voice *next;      /* the track's next one */
    bool active, starting;
    u8 sync;
    u8 priority;
    /* the sound */
    VoiceKind kind;
    SoundChannel sound;      /* its registers: cnt without volume and pan, timer at its own pitch */
    u8 root_key;
    s8 sound_pan;
    /* the note */
    u8 key, velocity;
    s32 length;              /* in ticks; negative: until the track says so */
    Stage stage;
    s32 envelope;            /* 128 x tenths of a decibel */
    u8 attack, sustain;
    u16 decay, release;
    bool sweep_by_frame;     /* the sweep moves on every sound frame, not every tick */
    s16 sweep;               /* pitch at its beginning; 0 at its end */
    s32 sweep_length, sweep_done;
    Vibrato vibrato;
    u16 vibrato_waited, vibrato_phase;
    /* the track's settings */
    s16 track_level, track_fade, track_pitch;
    s8 track_pan;
    u8 pan_range;
    /* the registers, as they are or will be (sync) */
    u16 volume, timer;
    u8 pan;
} Voice;

static Voice voices[SOUND_CHANNELS];
/* Channels the voices leave to the game (streamed musics): for good, or but for the tracks that ask for
 * their channels by name. */
static u16 locked, locked_weakly;

static void voice_detach(Voice *v);

static u32 voice_no(const Voice *v) { return (u32)(v - voices); }

static void voice_end(Voice *v) {
    voice_detach(v);
    v->priority = 0;
    v->volume = 0;
    v->active = false;
}

static void voice_release(Voice *v) { v->stage = RELEASE; }

static u16 fall_rate(u32 setting) {   /* decay and release, by sound frame */
    if (setting == 127) return 0xFFFF;
    if (setting == 126) return 0x3C00;
    if (setting < 50) return (u16)(setting * 2 + 1);
    return (u16)(0x1E00 / (126 - (s32)setting));
}
static void voice_set_attack(Voice *v, u32 setting) {
    v->attack = setting < 109 ? (u8)(255 - setting) : fast_attack[setting < 127 ? 127 - setting : 0];
}

static u32 loudness(u16 volume) { return (volume & 0xFFu) << 4 >> divider_shift[volume >> 8]; }

/* A voice among these channels for a note of this priority, taken from the note that matters least (the
 * lowest priority, then the lowest volume); NULL when they all matter more. */
static Voice *voice_take(struct Track *track, u32 channels, s32 priority, bool by_name) {
    static const u8 order[SOUND_CHANNELS] = {4, 5, 6, 7, 2, 0, 3, 1, 8, 9, 10, 11, 14, 12, 15, 13};
    channels &= ~(u32)locked;
    if (!by_name) channels &= ~(u32)locked_weakly;
    Voice *best = NULL;
    for (int i = 0; i < SOUND_CHANNELS; i++) {
        Voice *v = &voices[order[i]];
        if (!(channels >> order[i] & 1)) continue;
        if (!best || v->priority < best->priority ||
            (v->priority == best->priority && loudness(v->volume) < loudness(best->volume)))
            best = v;
    }
    if (!best || priority < best->priority) return NULL;
    voice_detach(best);
    *best = (Voice){.track = track, .sync = SYNC_STOP, .priority = (u8)priority, .sweep_by_frame = true, .volume = 127,
                    .pan_range = 127, .vibrato = no_vibrato};
    return best;
}

static void voice_start(Voice *v, s32 length) {
    v->envelope = SILENCE * 128;
    v->stage = ATTACK;
    v->length = length;
    v->active = v->starting = true;
}

/* What the voices changed goes to the registers. */
static void voices_write_registers(void) {
    for (u32 n = 0; n < SOUND_CHANNELS; n++) {
        Voice *v = &voices[n];
        if (!v->sync) continue;
        if (v->sync & SYNC_STOP) channel_stop(n, false);
        if (v->sync & SYNC_START) {
            SoundChannel reg = v->sound;
            reg.cnt |= (u32)v->pan << 16 | v->volume;
            reg.timer = (u16)-v->timer;
            channel_set(n, reg);
            channel_start(n);
        } else {
            if (v->sync & SYNC_TIMER) regs.ch[n].timer = (u16)-v->timer;
            if (v->sync & SYNC_VOLUME) channel_volume(n, v->volume);
            if (v->sync & SYNC_PAN) channel_pan(n, v->pan);
        }
        v->sync = 0;
    }
}

/* Each of these moves on by a sound frame and gives what it adds to the voice. */

static s32 envelope_step(Voice *v) {
    s32 lowest = decibels_of(v->sustain) * 128;
    switch (v->stage) {
    case ATTACK:
        v->envelope = -(-v->envelope * v->attack >> 8);
        if (!v->envelope) v->stage = DECAY;
        break;
    case DECAY:
        v->envelope -= v->decay;
        if (v->envelope <= lowest) {
            v->envelope = lowest;
            v->stage = SUSTAIN;
        }
        break;
    case SUSTAIN: break;
    case RELEASE: v->envelope -= v->release; break;
    }
    return v->envelope >> 7;
}

static s32 sweep_step(Voice *v) {
    if (!v->sweep || v->sweep_done >= v->sweep_length) return 0;
    s32 pitch = (s32)((s64)v->sweep * (v->sweep_length - v->sweep_done) / v->sweep_length);
    if (v->sweep_by_frame) v->sweep_done++;
    return pitch;
}

static s32 sine_at(u32 n) {   /* n in 1/128 of a wave */
    s32 half = sine[n & 32 ? 32 - (n & 31) : n & 31];
    return n & 64 ? -half : half;
}

static s32 vibrato_step(Voice *v) {
    if (v->vibrato_waited < v->vibrato.delay) {
        v->vibrato_waited++;
        return 0;
    }
    s32 swing = v->vibrato.depth ? sine_at(v->vibrato_phase >> 8) * v->vibrato.depth * v->vibrato.range : 0;
    v->vibrato_phase = (v->vibrato_phase + v->vibrato.speed * 64) & 0x7FFF;
    return swing * (v->vibrato.target == VIBRATO_VOLUME ? 60 : 64) >> 14;
}

static void voice_step(Voice *v) {
    if (v->starting) {
        v->sync |= SYNC_START;
        v->starting = false;
    } else if (!(busy >> voice_no(v) & 1)) {   /* played to its end */
        voice_end(v);
        return;
    }
    s32 level = decibels_of(v->velocity) + envelope_step(v) + v->track_level + v->track_fade;
    s32 pitch = (v->key - v->root_key) * SEMITONE + sweep_step(v) + v->track_pitch;
    s32 swing = vibrato_step(v), pan = v->sound_pan;
    if (v->vibrato.target == VIBRATO_PITCH) pitch += swing;
    else if (v->vibrato.target == VIBRATO_VOLUME && level > -32768) level += swing;
    else if (v->vibrato.target == VIBRATO_PAN) pan += swing;
    if (v->pan_range != 127) pan = (pan * v->pan_range + 64) >> 7;
    pan += v->track_pan + 64;
    pan = pan < 0 ? 0 : pan > 127 ? 127 : pan;

    if (v->stage == RELEASE && level <= SILENCE) {
        voice_end(v);
        v->sync = SYNC_STOP;
        return;
    }
    u16 volume = volume_register(level), timer = period_at((u16)-v->sound.timer, pitch);
    if (v->kind == VOICE_PSG) timer &= 0xFFFC;
    if (volume != v->volume) v->sync |= SYNC_VOLUME;
    if (timer != v->timer) v->sync |= SYNC_TIMER;
    if (pan != v->pan) v->sync |= SYNC_PAN;
    v->volume = volume;
    v->timer = timer;
    v->pan = (u8)pan;
}

/* The channels go to the game: what the voices play there stops. */
static void voices_lock(u32 mask, bool weakly) {
    for (u32 n = 0; n < SOUND_CHANNELS; n++) {
        if (!(mask >> n & 1) || locked >> n & 1) continue;
        Voice *v = &voices[n];
        voice_detach(v);
        channel_stop(n, false);
        v->priority = 0;
        v->sync = 0;
        v->active = false;
    }
    if (weakly) locked_weakly |= (u16)mask;
    else locked |= (u16)mask;
    channels_silenced(mask);
}

static void voices_unlock(u32 mask, bool weakly) {
    if (weakly) locked_weakly &= (u16)~mask;
    else locked &= (u16)~mask;
}

/* The samples from `first` to `last` will not be there any more. */
static void voices_forget_samples(u32 first, u32 last) {
    for (u32 n = 0; n < SOUND_CHANNELS; n++) {
        Voice *v = &voices[n];
        if (!v->active || v->kind != VOICE_SAMPLES || v->sound.src < first || v->sound.src > last) continue;
        v->starting = false;
        channel_stop(n, false);   /* (the voice sees it at its next step) */
    }
    channels_silenced(0xFFFF);
}

/* ---------------------------------------------------------------------------------------------
 * Tracks and players. The game changes their settings by their place in the driver's structures
 * (PLAYER_PARAM, TRACK_PARAM): the fields up to the settings' end are where the DS has them. */

#define PLAYERS 16
#define PLAYER_TRACKS 16
#define TRACKS 32              /* for all the players */
#define NO_TRACK 0xFF
#define CALLS 3                /* calls and loops one inside the other */
#define NOT_SET 0xFF           /* envelope: as the instrument has it */

typedef struct Track {
    u8 used : 1;
    u8 note_wait : 1;          /* a note lasts its length before the next command */
    u8 muted : 1;
    u8 tied : 1;               /* the next notes only change the key of the one that plays */
    u8 wait_for_end : 1;       /* a note without a length: until its sound is over */
    u8 glide : 1;
    u8 condition : 1;          /* result of the last comparison */
    u8 channels_by_name : 1;   /* `channels` was set by the game */
    u8 pan_range;
    u16 program;               /* instrument */
    u8 volume, expression;
    s8 bend;
    u8 bend_range;             /* semitones */
    s8 pan, extra_pan;
    s16 fade, extra_pitch;     /* set by the game */
    u8 attack, decay, sustain, release;
    u8 priority;
    s8 transpose;
    u8 glide_key, glide_time;
    s16 sweep;
    Vibrato vibrato;
    u16 channels;
    s32 wait;                  /* ticks before the next command */
    u32 base, pc;              /* the sequence's data, the next command (0: the track is not open) */
    u32 stack[CALLS];
    u8 loops[CALLS], depth;
    Voice *voices;             /* the notes that play */
} Track;

typedef struct {
    u8 active : 1;
    u8 started : 1;            /* (prepared before) */
    u8 paused : 1;
    u8 unused[3];
    u8 priority, volume;
    s16 fade;                  /* set by the game */
    u8 tracks[PLAYER_TRACKS];  /* in tracks[], or NO_TRACK */
    u16 tempo, tempo_ratio;    /* beats per minute; x/256 */
    u16 tempo_done;            /* a tick at each 240 */
    u32 bank;                  /* instruments */
} Player;

#define AT(type, field, offset) _Static_assert(offsetof(type, field) == (offset), #type "." #field)
AT(Track, pan_range, 0x01); AT(Track, program, 0x02); AT(Track, volume, 0x04); AT(Track, expression, 0x05);
AT(Track, bend, 0x06); AT(Track, bend_range, 0x07); AT(Track, pan, 0x08); AT(Track, extra_pan, 0x09);
AT(Track, fade, 0x0A); AT(Track, extra_pitch, 0x0C); AT(Track, attack, 0x0E); AT(Track, decay, 0x0F);
AT(Track, sustain, 0x10); AT(Track, release, 0x11); AT(Track, priority, 0x12); AT(Track, transpose, 0x13);
AT(Track, glide_key, 0x14); AT(Track, glide_time, 0x15); AT(Track, sweep, 0x16); AT(Track, vibrato, 0x18);
AT(Track, channels, 0x1E); AT(Track, wait, 0x20);
AT(Player, priority, 0x04); AT(Player, volume, 0x05); AT(Player, fade, 0x06); AT(Player, tracks, 0x08);
AT(Player, tempo, 0x18); AT(Player, tempo_ratio, 0x1A); AT(Player, tempo_done, 0x1C); AT(Player, bank, 0x20);

static Track tracks[TRACKS];
static Player players[PLAYERS];

/* SNDSharedWork: what the game sees of the driver. */
static u32 shared;             /* its address; 0: none yet */
#define SHARED_PLAYERS 0x004   /* u32: bit n, player n is active */
#define SHARED_CHANNELS 0x008  /* u16: bit n, channel n plays; then u16 for the captures */
#define SHARED_PLAYER(p) (shared + 0x20 + (u32)((p) - players) * 0x24)   /* s16 variable[16], then u32 ticks */
#define SHARED_TICKS 0x20
#define SHARED_GLOBALS 0x260   /* s16[16]: variables 16 to 31 */

/* (On the DS too, a player that never had a sequence has track 0 for all its tracks.) */
static Track *track_of(const Player *p, u32 i) {
    return i < PLAYER_TRACKS && p->tracks[i] < TRACKS ? &tracks[p->tracks[i]] : NULL;
}

static void voice_detach(Voice *v) {
    if (!v->track) return;
    for (Voice **link = &v->track->voices; *link; link = &(*link)->next)
        if (*link == v) {
            *link = v->next;
            break;
        }
    v->track = NULL;
}

static s32 clamp16_low(s32 v) { return v < -32768 ? -32768 : v; }

/* The track's settings go to its voices. */
static void track_set_voices(const Track *t, const Player *p, bool release_ended) {
    if (!t->voices) return;
    s16 level = (s16)clamp16_low(decibels_of(t->volume) + decibels_of(t->expression) + decibels_of(p->volume));
    s16 fade = (s16)clamp16_low(t->fade + p->fade);
    s16 pitch = (s16)(t->extra_pitch + (t->bend * t->bend_range * SEMITONE >> 7));
    s32 pan = t->pan;
    if (t->pan_range != 127) pan = (pan * t->pan_range + 64) >> 7;
    pan += t->extra_pan;
    pan = pan < -128 ? -128 : pan > 127 ? 127 : pan;
    for (Voice *v = t->voices; v; v = v->next) {
        v->track_fade = fade;
        if (v->stage == RELEASE) continue;
        v->track_level = level;
        v->track_pitch = pitch;
        v->track_pan = (s8)pan;
        v->pan_range = t->pan_range;
        v->vibrato = t->vibrato;
        if (!v->length && release_ended) {
            v->priority = 1;
            voice_release(v);
        }
    }
}

#define AS_IT_IS (-1)
static void track_release_voices(Track *t, const Player *p, int release) {
    track_set_voices(t, p, false);
    for (Voice *v = t->voices; v; v = v->next) {
        if (!v->active) continue;
        if (release != AS_IT_IS) v->release = fall_rate((u32)release);
        v->priority = 1;
        voice_release(v);
    }
}

static void track_let_go_voices(Track *t) {
    for (Voice *v = t->voices; v; v = v->next) v->track = NULL;
    t->voices = NULL;
}

static void track_mute(Track *t, const Player *p, u32 how) {
    if (how > 3) return;
    t->muted = how != 0;
    if (how == 2) track_release_voices(t, p, AS_IT_IS);
    if (how == 3) {
        track_release_voices(t, p, 127);
        track_let_go_voices(t);
    }
}

/* A free track, as at the start of a sequence; its number, or NO_TRACK. */
static u8 track_take(void) {
    for (u32 i = 0; i < TRACKS; i++) {
        if (tracks[i].used) continue;
        tracks[i] = (Track){
            .used = 1, .note_wait = 1, .condition = 1, .pan_range = 127, .volume = 127, .expression = 127,
            .bend_range = 2, .attack = NOT_SET, .decay = NOT_SET, .sustain = NOT_SET, .release = NOT_SET,
            .priority = 64, .glide_key = 60, .vibrato = no_vibrato, .channels = 0xFFFF,
        };
        return (u8)i;
    }
    return NO_TRACK;
}

static void track_close(Player *p, u32 i) {
    Track *t = track_of(p, i);
    if (!t) return;
    track_release_voices(t, p, AS_IT_IS);
    track_let_go_voices(t);
    t->used = 0;
    p->tracks[i] = NO_TRACK;
}

static void player_stop(Player *p) {
    for (u32 i = 0; i < PLAYER_TRACKS; i++) track_close(p, i);
    p->active = 0;
}

/* ---------------------------------------------------------------------------------------------
 * Instruments */

typedef struct {
    u8 kind;
    u16 wave[2];   /* samples: number, archive (or an address); PSG: duty */
    u8 root_key, attack, decay, sustain, release, pan;
} Instrument;
enum { INS_SAMPLES = 1, INS_PSG, INS_NOISE, INS_SAMPLES_AT, INS_BY_KEY = 16, INS_BY_RANGE };

#define BANK_ARCHIVES 0x18     /* u32 address and 4 bytes for each of the 4 */
#define BANK_COUNT 0x38        /* also in an archive of samples: the number of entries, then the entries */
#define BANK_ENTRIES 0x3C

static bool instrument_find(u32 bank, u32 program, u32 key, Instrument *ins) {
    if (program >= RD32A(bank + BANK_COUNT)) return false;
    u32 entry = RD32A(bank + BANK_ENTRIES + program * 4), at = bank + (entry >> 8);
    ins->kind = (u8)entry;
    if (ins->kind == INS_BY_KEY) {   /* first and last key, then an instrument for each */
        u32 first = RD8(at);
        if (key < first || key > RD8(at + 1)) return false;
        at += 2 + (key - first) * 12;
    } else if (ins->kind == INS_BY_RANGE) {   /* the last key of each range, then their instruments */
        u32 i = 0;
        while (i < 8 && key > RD8(at + i)) i++;
        if (i == 8) return false;
        at += 8 + i * 12;
    }
    if (ins->kind >= INS_BY_KEY) {
        ins->kind = (u8)RD8(at);
        at += 2;
    }
    ins->wave[0] = (u16)RD16(at);
    ins->wave[1] = (u16)RD16(at + 2);
    ins->root_key = (u8)RD8(at + 4);
    ins->attack = (u8)RD8(at + 5);
    ins->decay = (u8)RD8(at + 6);
    ins->sustain = (u8)RD8(at + 7);
    ins->release = (u8)RD8(at + 8);
    ins->pan = (u8)RD8(at + 9);
    return ins->kind >= INS_SAMPLES && ins->kind <= INS_SAMPLES_AT;
}

/* Where the samples of an instrument are (their description, then the samples); 0: not loaded. */
static u32 instrument_samples(u32 bank, const Instrument *ins) {
    if (ins->kind == INS_SAMPLES_AT) return ins->wave[0] | (u32)ins->wave[1] << 16;
    u32 archive = RD32A(bank + BANK_ARCHIVES + ins->wave[1] * 8u);
    if (!archive || ins->wave[0] >= RD32A(archive + BANK_COUNT)) return 0;
    u32 at = RD32A(archive + BANK_ENTRIES + ins->wave[0] * 4u);
    return at && at < 0x02000000 ? archive + at : at;
}

#define PSG_PERIOD 0x1F46u     /* of an eighth of a wave (PSG) or a bit (noise), at key 60 */

/* The voice gets the instrument's sound; false when there is none. */
static bool voice_set_sound(Voice *v, u32 bank, const Instrument *ins) {
    SoundChannel *s = &v->sound;
    if (ins->kind == INS_PSG || ins->kind == INS_NOISE) {
        v->kind = ins->kind == INS_PSG ? VOICE_PSG : VOICE_NOISE;
        s->cnt = FORMAT_PSG << 29 | (ins->kind == INS_PSG ? (ins->wave[0] & 7u) << 24 : 0);
        s->timer = (u16)-PSG_PERIOD;
        return true;
    }
    u32 at = instrument_samples(bank, ins);
    if (!at) return false;
    v->kind = VOICE_SAMPLES;
    s->cnt = (RD8(at) & 3) << 29 | (RD8(at + 1) ? REPEAT_LOOP : REPEAT_ONCE) << 27;
    s->timer = (u16)-RD16(at + 4);
    s->loop = (u16)RD16(at + 6);
    s->len = RD32A(at + 8) & 0x3FFFFF;
    s->src = at + 12;
    return true;
}

/* A new note of the track; NULL when it is not heard (no such instrument, no voice for it). */
static Voice *note_start(Track *t, const Player *p, u32 key, u32 velocity, s32 length) {
    static const u16 channels_for[] = {
        [INS_SAMPLES] = 0xFFFF, [INS_PSG] = 0x3F00, [INS_NOISE] = 0xC000, [INS_SAMPLES_AT] = 0xFFFF,
    };
    Instrument ins;
    if (!instrument_find(p->bank, t->program, key, &ins)) return NULL;
    Voice *v = voice_take(t, channels_for[ins.kind] & t->channels, p->priority + t->priority, t->channels_by_name);
    if (!v) return NULL;
    if (!voice_set_sound(v, p->bank, &ins)) {
        v->priority = 0;
        v->track = NULL;
        return NULL;
    }
    bool endless = ins.release == 0xFF;
    voice_start(v, t->tied || length <= 0 || endless ? -1 : length);
    v->key = (u8)key;
    v->velocity = (u8)velocity;
    v->root_key = ins.root_key;
    v->sound_pan = (s8)(ins.pan - 64);
    voice_set_attack(v, ins.attack);
    v->decay = fall_rate(ins.decay);
    v->sustain = ins.sustain;
    v->release = fall_rate(endless ? 0 : ins.release);
    v->next = t->voices;
    t->voices = v;
    return v;
}

/* ---------------------------------------------------------------------------------------------
 * Commands of a sequence. The last argument of most can be replaced by a random value or a variable
 * (prefixes A0 and A1); after A2 the command only runs if the last comparison was true. */

typedef enum { ARG_U8, ARG_S16, ARG_LENGTH, ARG_RANDOM, ARG_VARIABLE } ArgKind;
#define COMMANDS_MAX 0x4000    /* without a wait: a broken sequence (the DS would hang) */

static u32 fetch8(Track *t) { return RD8(t->pc++); }
static u32 fetch16(Track *t) {
    u32 low = fetch8(t);
    return low | fetch8(t) << 8;
}
static u32 fetch24(Track *t) {
    u32 low = fetch16(t);
    return low | fetch8(t) << 16;
}

/* Address of a variable: 0-15 the player's own, 16-31 everybody's; 0: there is none. */
static u32 variable_at(const Player *p, u32 no) {
    if (!shared || no >= 32) return 0;
    return no < 16 ? SHARED_PLAYER(p) + no * 2 : shared + SHARED_GLOBALS + (no - 16) * 2;
}

static s32 fetch_arg(Track *t, const Player *p, ArgKind kind) {
    switch (kind) {
    case ARG_U8: return (s32)fetch8(t);
    case ARG_S16: return (s16)fetch16(t);
    case ARG_LENGTH: {   /* 7 bits in each byte, the last one without its bit 7 */
        u32 v = 0, byte, guard = 0;
        do {
            byte = fetch8(t);
            v = v << 7 | (byte & 0x7F);
        } while (byte & 0x80 && ++guard < 16);
        return (s32)v;
    }
    case ARG_RANDOM: {
        s32 low = (s16)fetch16(t), high = (s16)fetch16(t);
        return ((s32)(random16() * (u32)(high - low + 1)) >> 16) + low;
    }
    case ARG_VARIABLE: {
        u32 at = variable_at(p, fetch8(t));
        return at ? (s16)RD16(at) : 0;
    }
    }
    return 0;
}

static void track_note(Track *t, const Player *p, s32 key, u32 velocity, s32 length) {
    key += t->transpose;
    key = key < 0 ? 0 : key > 127 ? 127 : key;
    Voice *v = NULL;
    if (!t->muted) {
        v = t->tied ? t->voices : NULL;
        if (v) {
            v->key = (u8)key;
            v->velocity = (u8)velocity;
        } else {
            v = note_start(t, p, (u32)key, velocity, length);
        }
    }
    if (v) {
        if (t->attack != NOT_SET) voice_set_attack(v, t->attack);
        if (t->decay != NOT_SET) v->decay = fall_rate(t->decay);
        if (t->sustain != NOT_SET) v->sustain = t->sustain;
        if (t->release != NOT_SET) v->release = fall_rate(t->release);
        v->sweep = (s16)(t->sweep + (t->glide ? (t->glide_key - key) * SEMITONE : 0));
        v->sweep_done = 0;
        if (t->glide_time) {
            s32 far = v->sweep < 0 ? -v->sweep : v->sweep;
            v->sweep_length = (s32)((u32)(t->glide_time * t->glide_time) * (u32)far) >> 11;
        } else {
            v->sweep_length = length > 0 ? length : -1;
            v->sweep_by_frame = false;
        }
    }
    t->glide_key = (u8)key;
    if (t->note_wait) {
        t->wait = length;
        if (!length) t->wait_for_end = 1;
    }
}

static void track_open(Player *p, Track *from, u32 no, u32 offset) {
    Track *t = track_of(p, no);   /* (only those the sequence asked for at its start) */
    if (!t || t == from) return;
    track_release_voices(t, p, AS_IT_IS);
    track_let_go_voices(t);
    t->base = from->base;
    t->pc = from->base + offset;
}

static void track_push(Track *t, u32 pc) {
    t->stack[t->depth++] = pc;
}

static void track_set(Track *t, Player *p, u32 cmd, u8 v) {   /* C0 to DF */
    switch (cmd) {
    case 0xC0: t->pan = (s8)(v - 64); break;
    case 0xC1: t->volume = v; break;
    case 0xC2: p->volume = v; break;
    case 0xC3: t->transpose = (s8)v; break;
    case 0xC4: t->bend = (s8)v; break;
    case 0xC5: t->bend_range = v; break;
    case 0xC6: t->priority = v; break;
    case 0xC7: t->note_wait = v & 1; break;
    case 0xC8:
        t->tied = v & 1;
        track_release_voices(t, p, AS_IT_IS);
        track_let_go_voices(t);
        break;
    case 0xC9:
        t->glide_key = (u8)(v + t->transpose);
        t->glide = 1;
        break;
    case 0xCA: t->vibrato.depth = v; break;
    case 0xCB: t->vibrato.speed = v; break;
    case 0xCC: t->vibrato.target = v; break;
    case 0xCD: t->vibrato.range = v; break;
    case 0xCE: t->glide = v & 1; break;
    case 0xCF: t->glide_time = v; break;
    case 0xD0: t->attack = v; break;
    case 0xD1: t->decay = v; break;
    case 0xD2: t->sustain = v; break;
    case 0xD3: t->release = v; break;
    case 0xD4:   /* loop: so many times (0: for ever) */
        if (t->depth == CALLS) break;
        t->loops[t->depth] = v;
        track_push(t, t->pc);
        break;
    case 0xD5: t->expression = v; break;
    case 0xD7: track_mute(t, p, v); break;
    default: break;   /* (D6 prints a variable, for the game's makers) */
    }
}

static void track_variable(Track *t, u32 cmd, u32 at, s32 v) {   /* B0 to BD */
    s32 x = (s16)RD16(at);
    switch (cmd) {
    case 0xB0: x = v; break;
    case 0xB1: x += v; break;
    case 0xB2: x -= v; break;
    case 0xB3: x *= v; break;
    case 0xB4:
        if (v) x /= v;
        break;
    case 0xB5: {
        u32 by = (v < 0 ? -v : v) & 0xFF;   /* (as the processor shifts: 32 and more leave nothing) */
        if (v < 0) x >>= by > 31 ? 31 : by;
        else x = by > 31 ? 0 : (s32)((u32)x << by);
        break;
    }
    case 0xB6: {
        s32 top = v < 0 ? (s16)-v : v;
        x = (s32)(random16() * (u32)(top + 1)) >> 16;
        if (v < 0) x = -x;
        break;
    }
    case 0xB8: t->condition = x == v; return;
    case 0xB9: t->condition = x >= v; return;
    case 0xBA: t->condition = x > v; return;
    case 0xBB: t->condition = x <= v; return;
    case 0xBC: t->condition = x < v; return;
    case 0xBD: t->condition = x != v; return;
    default: return;
    }
    WR16(at, (u16)x);
}

static void track_loop_end(Track *t) {
    if (!t->depth) return;
    u8 *left = &t->loops[t->depth - 1];
    if (*left && !--*left) t->depth--;
    else t->pc = t->stack[t->depth - 1];
}

/* Runs one command; false at the end of the track. */
static bool track_command(Track *t, Player *p) {
    u32 cmd = fetch8(t);
    bool runs = true, replaced = false;
    ArgKind other = ARG_U8;
    if (cmd == 0xA2) {
        runs = t->condition;
        cmd = fetch8(t);
    }
    if (cmd == 0xA0) {
        other = ARG_RANDOM;
        replaced = true;
        cmd = fetch8(t);
    }
    if (cmd == 0xA1) {
        other = ARG_VARIABLE;
        replaced = true;
        cmd = fetch8(t);
    }
#define LAST_ARG(kind) fetch_arg(t, p, replaced ? other : (kind))
    if (cmd < 0x80) {
        u32 velocity = fetch8(t);
        s32 length = LAST_ARG(ARG_LENGTH);
        if (runs) track_note(t, p, (s32)cmd, velocity, length);
        return true;
    }
    switch (cmd & 0xF0) {
    case 0x80: {
        s32 v = LAST_ARG(ARG_LENGTH);
        if (runs && cmd == 0x80) t->wait = v;
        if (runs && cmd == 0x81 && v < 0x10000) t->program = (u16)v;
        break;
    }
    case 0x90: {
        if (cmd != 0x93 && cmd != 0x94 && cmd != 0x95) break;
        u32 no = cmd == 0x93 ? fetch8(t) : 0, offset = fetch24(t);
        if (!runs) break;
        if (cmd == 0x93) {
            track_open(p, t, no, offset);
        } else if (cmd == 0x94) {
            t->pc = t->base + offset;
        } else if (t->depth < CALLS) {
            track_push(t, t->pc);
            t->pc = t->base + offset;
        }
        break;
    }
    case 0xB0: {
        u32 at = variable_at(p, fetch8(t));
        s32 v = (s16)LAST_ARG(ARG_S16);
        if (runs && at) track_variable(t, cmd, at, v);
        break;
    }
    case 0xC0:
    case 0xD0: {
        s32 v = LAST_ARG(ARG_U8);
        if (runs) track_set(t, p, cmd, (u8)v);
        break;
    }
    case 0xE0: {
        s32 v = LAST_ARG(ARG_S16);
        if (!runs) break;
        if (cmd == 0xE0) t->vibrato.delay = (u16)v;
        if (cmd == 0xE1) p->tempo = (u16)v;
        if (cmd == 0xE3) t->sweep = (s16)v;
        break;
    }
    case 0xF0:
        if (!runs) break;
        if (cmd == 0xFC) track_loop_end(t);
        if (cmd == 0xFD && t->depth) t->pc = t->stack[--t->depth];
        if (cmd == 0xFF) return false;
        break;
    default: break;
    }
#undef LAST_ARG
    return true;
}

/* A tick of the track; false when it is over. */
static bool track_tick(Track *t, Player *p) {
    for (Voice *v = t->voices; v; v = v->next) {
        if (v->length > 0) v->length--;
        if (!v->sweep_by_frame && v->sweep_done < v->sweep_length) v->sweep_done++;
    }
    if (t->wait_for_end) {
        if (t->voices) return true;
        t->wait_for_end = 0;
    }
    if (t->wait > 0 && --t->wait > 0) return true;
    for (u32 n = 0; !t->wait && !t->wait_for_end; n++) {
        if (n == COMMANDS_MAX) {
            LOGW("son", "séquence sans fin en %08X, piste arrêtée", (unsigned)t->pc);
            return false;
        }
        if (!track_command(t, p)) return false;
    }
    return true;
}

/* A tick of the player; false when its sequence is over. */
static bool player_tick(Player *p) {
    bool goes_on = false;
    for (u32 i = 0; i < PLAYER_TRACKS; i++) {
        Track *t = track_of(p, i);
        if (!t || !t->pc) continue;
        if (track_tick(t, p)) goes_on = true;
        else track_close(p, i);
    }
    return goes_on;
}

static void player_run(Player *p) {
    u32 due = p->tempo_done / 240, ticks = 0;
    p->tempo_done %= 240;
    for (; ticks < due; ticks++)
        if (!player_tick(p)) {
            player_stop(p);
            break;
        }
    if (shared && ticks) WR32A(SHARED_PLAYER(p) + SHARED_TICKS, RD32A(SHARED_PLAYER(p) + SHARED_TICKS) + ticks);
    p->tempo_done += (u16)((u32)p->tempo * p->tempo_ratio >> 8);
}

static void players_run(void) {
    u32 active = 0;
    for (u32 n = 0; n < PLAYERS; n++) {
        Player *p = &players[n];
        if (!p->active) continue;
        if (p->started) {
            if (!p->paused) player_run(p);
            for (u32 i = 0; i < PLAYER_TRACKS; i++) {
                Track *t = track_of(p, i);
                if (t) track_set_voices(t, p, true);
            }
        }
        if (p->active) active |= 1u << n;
    }
    if (shared) WR32A(shared + SHARED_PLAYERS, active);
}

/* A sequence on a player, ready to start. */
static void player_prepare(Player *p, u32 base, u32 offset, u32 bank) {
    if (p->active) player_stop(p);
    p->paused = 0;
    p->bank = bank;
    p->tempo = 120;
    p->tempo_ratio = 256;
    p->tempo_done = 240;
    p->volume = 127;
    p->fade = 0;
    p->priority = 64;
    memset(p->tracks, NO_TRACK, sizeof p->tracks);
    if (shared) {
        WR32A(SHARED_PLAYER(p) + SHARED_TICKS, 0);
        for (u32 i = 0; i < 16; i++) WR16(variable_at(p, i), 0xFFFF);
    }
    u8 no = track_take();
    if (no == NO_TRACK) return;
    Track *t = &tracks[no];
    t->base = base;
    t->pc = base + offset;
    p->tracks[0] = no;
    if (RD8(t->pc) == 0xFE) {   /* the tracks it will open, bit 0 for this one */
        t->pc++;
        u32 wanted = fetch16(t);
        for (u32 i = 1; i < PLAYER_TRACKS; i++) {
            if (!(wanted >> i & 1)) continue;
            no = track_take();
            if (no == NO_TRACK) break;
            p->tracks[i] = no;
        }
    }
    p->active = 1;
    p->started = 0;
    if (shared) WR32A(shared + SHARED_PLAYERS, RD32A(shared + SHARED_PLAYERS) | 1u << (p - players));
}

static void player_stop_now(Player *p) {   /* (and the game sees it at once) */
    if (!p->active) return;
    player_stop(p);
    if (shared) WR32A(shared + SHARED_PLAYERS, RD32A(shared + SHARED_PLAYERS) & ~(1u << (p - players)));
}

static void player_pause(Player *p, u32 pause) {
    p->paused = pause & 1;
    if (!pause) return;
    for (u32 i = 0; i < PLAYER_TRACKS; i++) {
        Track *t = track_of(p, i);
        if (!t) continue;
        track_release_voices(t, p, 127);
        track_let_go_voices(t);
    }
}

static void players_forget_sequences(u32 first, u32 last) {
    for (Player *p = players; p < players + PLAYERS; p++) {
        for (u32 i = 0; p->active && i < PLAYER_TRACKS; i++) {
            const Track *t = track_of(p, i);
            if (t && t->pc >= first && t->pc <= last) player_stop(p);
        }
    }
}

static void players_forget_banks(u32 first, u32 last) {
    for (Player *p = players; p < players + PLAYERS; p++)
        if (p->active && p->bank >= first && p->bank <= last) player_stop(p);
}

/* Changes the field of `size` bytes at `offset`; `end`: where the settings end. */
static void setting_write(void *settings, u32 end, u32 offset, u32 value, u32 size) {
    if ((size == 1 || size == 2 || size == 4) && offset <= end - size) memcpy((u8 *)settings + offset, &value, size);
    else LOGW("son", "réglage de %u octets en +%02X ignoré", (unsigned)size, (unsigned)offset);
}

static void player_setting(Player *p, u32 offset, u32 value, u32 size) {
    setting_write(p, offsetof(Player, tempo_done), offset, value, size);
}

static void tracks_setting(const Player *p, u32 mask, u32 offset, u32 value, u32 size) {
    for (u32 i = 0; i < PLAYER_TRACKS; i++) {
        Track *t = mask >> i & 1 ? track_of(p, i) : NULL;
        if (t) setting_write(t, offsetof(Track, wait), offset, value, size);
    }
}

static void tracks_channels(const Player *p, u32 mask, u32 channels) {
    for (u32 i = 0; i < PLAYER_TRACKS; i++) {
        Track *t = mask >> i & 1 ? track_of(p, i) : NULL;
        if (!t) continue;
        t->channels = (u16)channels;
        t->channels_by_name = 1;
    }
}

/* ---------------------------------------------------------------------------------------------
 * Alarms: the game asks to be told at a given time, then at regular intervals, to fill the buffer of
 * a streamed music. Their number changes when they stop, for the game to know a late one.
 * The first delay counts from the next sound frame, the one that starts the channels, and half a frame
 * (2.6 ms) more: the mixer may be 1 ms behind the game (mixer.c, STREAM_SLACK), and the game must never
 * write over samples that are still to be played. */

#define ALARMS 8
#define ALARM_UNIT 64u         /* cycles */
#define NEVER (~(u64)0)

u64 g_sound_next = NEVER;

static struct {
    bool running;
    u8 id;
    u32 delay, period;         /* period 0: only once */
    u64 due;
} alarms[ALARMS];
u64 g_sound_alarm = NEVER;

static void alarms_next(void) {
    g_sound_alarm = NEVER;
    for (u32 n = 0; n < ALARMS; n++)
        if (alarms[n].running && alarms[n].due < g_sound_alarm) g_sound_alarm = alarms[n].due;
}

static void alarm_set(u32 n, u32 delay, u32 period, u32 id) {
    if (n >= ALARMS) return;
    alarms[n].running = false;
    alarms[n].delay = delay;
    alarms[n].period = period;
    alarms[n].id = (u8)id;
    alarms_next();
}

static void alarms_start(u32 mask) {
    for (u32 n = 0; n < ALARMS; n++) {
        if (!(mask >> n & 1)) continue;
        alarms[n].running = true;
        alarms[n].due = g_sound_next + (u64)alarms[n].delay * ALARM_UNIT + SOUND_FRAME_CYCLES / 2;
    }
    alarms_next();
}

static void alarms_stop(u32 mask) {
    for (u32 n = 0; n < ALARMS; n++) {
        if (!(mask >> n & 1) || !alarms[n].running) continue;
        alarms[n].running = false;
        alarms[n].id++;
    }
    alarms_next();
}

void sound_alarms(u64 now) {
    for (u32 n = 0; n < ALARMS; n++) {
        if (!alarms[n].running || alarms[n].due > now) continue;
        u64 period = (u64)alarms[n].period * ALARM_UNIT;
        alarms[n].due = period ? alarms[n].due + (1 + (now - alarms[n].due) / period) * period : NEVER;
        arm7_sound_alarm(n, alarms[n].id);
    }
    alarms_next();
}

/* ---------------------------------------------------------------------------------------------
 * The game's commands, and the driver's frames */

/* A frame starts with the registers. When the game sends commands between two frames, it starts with
 * the first of them: they always find the registers written. */
static bool frame_begun;

static void frame_begin(void) {
    if (frame_begun) return;
    frame_begun = true;
    if (!decibels[0]) tables_init();
    channels_play();
    voices_write_registers();
}

static void share_channels(void) {
    if (!shared) return;
    WR16(shared + SHARED_CHANNELS, busy);
    WR16(shared + SHARED_CHANNELS + 2, 0);
}

void sound_frame(SoundFrame *out) {
    frame_begin();
    *out = regs;
    handed = regs.on;
    regs.started = 0;
    frame_begun = false;
    if (g_sound_next != NEVER) g_sound_next += SOUND_FRAME_CYCLES;
    players_run();
    for (u32 n = 0; n < SOUND_CHANNELS; n++)
        if (voices[n].active) voice_step(&voices[n]);
    share_channels();
    random16();
}

enum {
    CMD_STOP_SEQ = 1, CMD_PREPARE_SEQ = 2, CMD_START_PREPARED_SEQ = 3, CMD_PAUSE_SEQ = 4, CMD_PLAYER_PARAM = 6,
    CMD_TRACK_PARAM = 7, CMD_ALLOCATABLE_CHANNEL = 9, CMD_START_TIMER = 12, CMD_STOP_TIMER = 13,
    CMD_SETUP_CHANNEL_PCM = 14, CMD_SETUP_ALARM = 18, CMD_CHANNEL_VOLUME = 20, CMD_CHANNEL_PAN = 21,
    CMD_MASTER_VOLUME = 23, CMD_OUTPUT_SELECTOR = 25, CMD_LOCK_CHANNEL = 26, CMD_UNLOCK_CHANNEL = 27,
    CMD_SHARED_WORK = 29, CMD_INVALIDATE_SEQ = 30, CMD_INVALIDATE_BANK = 31, CMD_INVALIDATE_WAVE = 32,
};

static void not_done(u32 id, const u32 arg[4]) {
    static u32 logged;
    if (logged++ < 5)
        LOGW("son", "commande %u non gérée (%08X %08X %08X %08X)", (unsigned)id, (unsigned)arg[0], (unsigned)arg[1],
             (unsigned)arg[2], (unsigned)arg[3]);
}

static void setup_channel(const u32 arg[4]) {
    u32 n = arg[0] & 0xFFFF;
    if (n >= SOUND_CHANNELS) return;
    channel_set(n, (SoundChannel){
        .cnt = (arg[2] >> 24 & 0x7F) | (arg[2] >> 22 & 3) << 8 | (arg[3] >> 16 & 0x7F) << 16 |
               (arg[3] >> 26 & 3) << 27 | (arg[3] >> 24 & 3) << 29,
        .src = arg[1] & 0x07FFFFFF,
        .timer = (u16)-(arg[0] >> 16),
        .loop = (u16)arg[3],
        .len = arg[2] & 0x3FFFFF,
    });
}

static void start_streams(u32 mask) {
    for (u32 n = 0; n < SOUND_CHANNELS; n++)
        if (mask >> n & 1) channel_start(n);
    regs.streamed |= (u16)mask;
}

static void stop_channels(u32 mask, bool hold) {
    for (u32 n = 0; n < SOUND_CHANNELS; n++)
        if (mask >> n & 1) channel_stop(n, hold);
    channels_silenced(mask);
}

static void player_command(u32 id, const u32 arg[4]) {
    u32 n = id == CMD_TRACK_PARAM ? arg[0] & 0xFFFFFF : arg[0];
    if (n >= PLAYERS) {
        not_done(id, arg);
        return;
    }
    Player *p = &players[n];
    switch (id) {
    case CMD_STOP_SEQ: player_stop_now(p); break;
    case CMD_PREPARE_SEQ: player_prepare(p, arg[1], arg[2], arg[3]); break;
    case CMD_START_PREPARED_SEQ: p->started = 1; break;
    case CMD_PAUSE_SEQ: player_pause(p, arg[1]); break;
    case CMD_PLAYER_PARAM: player_setting(p, arg[1], arg[2], arg[3]); break;
    case CMD_TRACK_PARAM: tracks_setting(p, arg[1], arg[2], arg[3], arg[0] >> 24); break;
    case CMD_ALLOCATABLE_CHANNEL: tracks_channels(p, arg[1], arg[2]); break;
    }
}

void sound_command(u32 id, const u32 arg[4]) {
    frame_begin();
    switch (id) {
    case CMD_STOP_SEQ:
    case CMD_PREPARE_SEQ:
    case CMD_START_PREPARED_SEQ:
    case CMD_PAUSE_SEQ:
    case CMD_PLAYER_PARAM:
    case CMD_TRACK_PARAM:
    case CMD_ALLOCATABLE_CHANNEL: player_command(id, arg); break;
    case CMD_START_TIMER:   /* channels, captures, alarms */
        if (arg[1]) not_done(id, arg);
        start_streams(arg[0]);
        alarms_start(arg[2]);
        share_channels();
        break;
    case CMD_STOP_TIMER:
        alarms_stop(arg[2]);
        stop_channels(arg[0], arg[3] & 1);
        share_channels();
        break;
    case CMD_SETUP_CHANNEL_PCM: setup_channel(arg); break;
    case CMD_SETUP_ALARM: alarm_set(arg[0], arg[1], arg[2], arg[3]); break;
    case CMD_CHANNEL_VOLUME:
        for (u32 n = 0; n < SOUND_CHANNELS; n++)
            if (arg[0] >> n & 1) channel_volume(n, (u16)(arg[1] | arg[2] << 8));
        break;
    case CMD_CHANNEL_PAN:
        for (u32 n = 0; n < SOUND_CHANNELS; n++)
            if (arg[0] >> n & 1) channel_pan(n, arg[1]);
        break;
    case CMD_MASTER_VOLUME:   /* only as it always is */
        if (arg[0] != 127) not_done(id, arg);
        break;
    case CMD_OUTPUT_SELECTOR:
        if (arg[0] | arg[1] | arg[2] | arg[3]) not_done(id, arg);
        break;
    case CMD_LOCK_CHANNEL: voices_lock(arg[0], arg[1] & 1); break;
    case CMD_UNLOCK_CHANNEL: voices_unlock(arg[0], arg[1] & 1); break;
    case CMD_SHARED_WORK:
        shared = arg[0];
        if (g_sound_next == NEVER) g_sound_next = time_now();
        break;
    case CMD_INVALIDATE_SEQ: players_forget_sequences(arg[0], arg[1]); break;
    case CMD_INVALIDATE_BANK: players_forget_banks(arg[0], arg[1]); break;
    case CMD_INVALIDATE_WAVE: voices_forget_samples(arg[0], arg[1]); break;
    default: not_done(id, arg); break;
    }
}
