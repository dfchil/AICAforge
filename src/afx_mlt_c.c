/* Manatee sequences as AICAflow flows: see afx_mlt_c.h.
 *
 * A sequence (SMSD) is MIDI in Sega's encoding: each event has a step, the
 * time until the next, and a note has a gate, the time until its key-off.
 * Steps last tempo * tpqn / 65536 ms, the tempo in ms a quarter note. The
 * driver plays a note on a channel with the program its bank and program
 * select: a voice for each of the program's four layers whose splits take the
 * key and velocity, from the first such split of the layer. A split's
 * registers are the voice's AICA setup; its pitch follows the key from the
 * split's base note and fine tune and the channel's bend, its level the
 * product of the velocity by the split's curve, the channel's volume and
 * expression and the room the split's own total level leaves, as
 * manatee.drv 2.02.08 maps it to a total level, and its pan the split's own
 * moved by the channel's, through the driver's table: a MIDI pan of 48 to 79
 * sounds in the middle, and the side away from it falls a 3 dB step lower
 * each 8, 8, 8, 4, 4, 4, 2, 2, 2, 1, 1, 1, 1, 1 and 1 pans further out. */
#include "afx_mlt_c.h"

#include <aicaflow/codec.h>

#include <stdlib.h>
#include <string.h>

enum {
    TICK_RATE = 1000,
    /* an MLT's header and its units' records */
    MLT_UNITS = 0x20, MLT_UNIT = 0x20, MLT_COUNT = 0x08, MLT_UNIT_BANK = 0x04,
    MLT_UNIT_FILE = 0x10, MLT_UNIT_FILE_BYTES = 0x14,
    /* a sequence bank and a sequence */
    SMSB_HEADER = 0x10, SMSB_COUNT = 0x0c, SMSD_HEADER = 12, SMSD_TPQN = 4, SMSD_TEMPO = 8,
    REFERENCE_DEPTH = 8, MESSAGES_MOST = 1 << 20, STEP_ONE = 65536,
    /* a program bank, a layer's head and a split */
    BANK_HEADER = 0x30, BANK_PROGRAMS = 0x10, BANK_PROGRAM_COUNT = 0x14, BANK_CURVES = 0x18,
    BANK_CURVE_COUNT = 0x1c, PROGRAMS_MOST = 128, CURVES_MOST = 128, CURVE = 128, LAYERS = 4,
    LAYER_HEAD = 0x10, LAYER_SPLITS = 0x04, LAYER_BEND_UP = 0x0c, LAYER_BEND_DOWN = 0x0d,
    SPLIT = 0x30, SPLITS_IN_LAYER_MOST = 128, SPLIT_KEY_LOW = 0x24, SPLIT_KEY_HIGH = 0x25,
    SPLIT_BASE = 0x26, SPLIT_FINE = 0x27, SPLIT_CURVE = 0x2a, SPLIT_VELOCITY_LOW = 0x2b,
    SPLIT_VELOCITY_HIGH = 0x2c, BEND_DEFAULT = 2,
    /* a setup's CONTROL word */
    CONTROL_ADDRESS = 0x007f, CONTROL_FORMAT_SHIFT = 7, CONTROL_FORMAT = 3, CONTROL_LOOP = 0x0200,
    CONTROL_NOISE = 0x0400,
    /* ENV_DR: the release rate and the key rate scaling, which 15 turns off */
    ENV_RATE = 0x1f, ENV_KRS_SHIFT = 10, ENV_KRS = 15,
    PITCH_OCTAVE_SHIFT = 11, PITCH_OCTAVE = 15, PITCH_FNS = 0x3ff,
    DIRECT_LEVEL = 0xff00, MIX_TOTAL_SHIFT = 8, MIX_LOW = 0x00ff,
    /* the levels the driver remaps: DSP_SEND's IMXL over its ISEL, and DIRECT's
     * DISDL in quarters, with its reserved bits 7 and 6, over its pan */
    SEND_LEVEL = 0xf0, SEND_SELECT = 0x0f, DIRECT_QUARTERS_SHIFT = 6, DIRECT_PAN = 0x1f,
    LEVEL_SHIFT_SEND = 4, LEVEL_SHIFT_DIRECT = 8, DRIVER_LEVELS = 64,
    /* DIRECT's pan: 3 dB steps off the far side, PAN_LEFT for a pan to the left */
    PAN_STEP_MASK = 0x0f, PAN_LEFT = 0x10, PAN_STEPS = 15, PAN_MIDDLE = 64, PAN_HELD = 16,
    MIDI_MAX = 127, BEND_MIDDLE = 0x2000, BEND_SHIFT = 7,
    CONTROL_BANK = 0, CONTROL_BANK_LOW = 32, CONTROL_VOLUME = 7, CONTROL_PAN = 10,
    CONTROL_EXPRESSION = 11, CONTROL_HOLD = 64, CONTROL_SOUND_OFF = 120, CONTROL_RESET = 121,
    CONTROL_NOTES_OFF = 123,
    /* CC64's value holds the channel's voices where it has this bit, as the driver reads it */
    HOLD_DOWN = 0x40,
    RATE = 44100, ONE = 65536, CENTS_OCTAVE = 1200, CENTS_SEMITONE = 100, CENTS_STEP = 25,
    ONE_SHOT_SLACK_MS = 50, RELEASE_MOST_MS = 8000,
    CHANNELS = 16, NONE = -1, DEAD = 0xff
};

enum { MSG_NOTE, MSG_CONTROL, MSG_PROGRAM, MSG_BEND, MSG_TEMPO };

typedef struct {
    uint32_t step, gate;
    uint16_t tempo;
    uint8_t kind, channel, first, second;
} message_t;

typedef struct {
    const uint8_t *data; /* the sequence, from its header to its bank's end */
    uint32_t bytes;
    message_t *messages;
    uint32_t count, capacity, step, ignored;
    /* the first two loop marks outside references: the messages and steps
     * from the first to the second, and how many times more the loop plays
     * (0: forever), which the first mark gives */
    uint32_t marks, loop_from, loop_to, loop_from_step, loop_to_step, loop_count;
} parser_t;

typedef struct {
    uint16_t control, loop_start, loop_end, env_dr, pitch, direct, mix;
    uint32_t offset; /* of its registers in the bank */
    uint8_t key_low, key_high, velocity_low, velocity_high, base, curve;
    int8_t fine;
} split_t;

typedef struct {
    uint32_t first, count;
    uint8_t bend_up, bend_down;
} layer_t;

typedef struct {
    const afx_mlt_unit_t *unit;
    uint32_t program_count, split_count, curve_count;
    layer_t *layers; /* LAYERS for each program */
    split_t *splits;
    int32_t *zones; /* each split's zone in the flow, or NONE */
    const uint8_t *curves;
} programs_t;

/* a zone's split: its registers at offset in its bank */
typedef struct {
    const programs_t *programs;
    uint32_t offset;
} zone_source_t;

typedef struct {
    uint8_t bank, program, volume, expression, pan, hold;
    uint16_t bend;
} channel_t;

/* The key-off of a voice that CC64 holds: none, until the pedal comes up. */
#define HELD UINT32_MAX

typedef struct {
    const programs_t *programs; /* the bank it plays from */
    const split_t *split;
    /* busy: until it falls silent, its release after its key-off, or its
     * sample's end where that comes sooner. key_up: when its key comes up,
     * which keys it off unless CC64 holds it, when its key-off is HELD */
    uint32_t zone, start, keyoff, busy, release, sample_end, key_up;
    int32_t keyoff_event;
    uint8_t channel, source, key, velocity, bend_up, bend_down;
} voice_t;

typedef struct {
    afx_c_event_t *events;
    uint32_t count, capacity, order;
    voice_t *voices;
    uint32_t voice_count, voice_capacity;
    int32_t owner[AFX_MAX_FLOW_CHANNELS]; /* each channel's voice, or NONE */
    afx_c_zone_t *zones;
    zone_source_t *zone_sources;
    uint32_t zone_count, zone_capacity, sources_capacity;
    /* the program banks the flow plays from, AFX_MAX_FLOW_BANKS at most */
    const programs_t *banks[AFX_MAX_FLOW_BANKS];
    uint32_t bank_count;
    channel_t channels[CHANNELS];
    afx_mlt_report_t report;
} builder_t;

static const uint16_t gate_extends[4] = {0x200, 0x800, 0x1000, 0x2000};
static const uint16_t step_extends[4] = {0x100, 0x200, 0x800, 0x1000};
/* 2 to the power i/48, in 65536ths, for i from 0 to 48 */
static const uint32_t octave_steps[49] = {
    65536,  66489,  67456,  68438,  69433,  70443,  71468,  72507,  73562,  74632,
    75717,  76819,  77936,  79069,  80220,  81386,  82570,  83771,  84990,  86226,
    87480,  88752,  90043,  91353,  92682,  94030,  95398,  96785,  98193,  99621,
    101070, 102540, 104032, 105545, 107080, 108638, 110218, 111821, 113448, 115098,
    116772, 118470, 120194, 121942, 123715, 125515, 127341, 129193, 131072};
/* the chip's total level for a linear level, 0 silent to 255 full:
 * manatee.drv's table at 0x4f70 */
static const uint8_t driver_totals[256] = {
    255, 251, 247, 243, 239, 235, 231, 227, 223, 219, 215, 209, 203, 197, 193, 187, 183, 179,
    177, 173, 169, 165, 163, 159, 157, 153, 151, 149, 147, 145, 143, 141, 139, 137, 135, 133,
    131, 129, 127, 125, 123, 122, 121, 119, 117, 116, 115, 113, 111, 110, 109, 108, 107, 105,
    103, 102, 101, 100, 99,  98,  97,  96,  95,  94,  93,  92,  91,  90,  89,  88,  87,  86,
    85,  84,  83,  82,  81,  80,  79,  78,  77,  77,  76,  76,  75,  74,  73,  72,  71,  71,
    70,  70,  69,  68,  67,  66,  65,  65,  64,  64,  63,  62,  61,  61,  60,  60,  59,  59,
    58,  58,  57,  56,  55,  55,  54,  54,  53,  53,  52,  52,  51,  51,  50,  50,  49,  49,
    48,  48,  47,  47,  46,  46,  45,  45,  44,  44,  43,  43,  42,  42,  41,  41,  40,  40,
    39,  39,  38,  38,  37,  37,  36,  36,  35,  35,  35,  34,  34,  34,  33,  33,  32,  32,
    31,  31,  30,  30,  29,  29,  29,  28,  28,  28,  27,  27,  27,  26,  26,  26,  25,  25,
    24,  24,  23,  23,  23,  22,  22,  22,  21,  21,  21,  20,  20,  20,  19,  19,  19,  18,
    18,  18,  17,  17,  17,  16,  16,  16,  15,  15,  15,  14,  14,  14,  13,  13,  13,  13,
    12,  12,  12,  12,  11,  11,  11,  10,  10,  10,  9,   9,   9,   8,   8,   8,   7,   7,
    7,   7,   6,   6,   6,   6,   5,   5,   5,   5,   4,   4,   4,   4,   3,   3,   2,   2,
    1,   1,   0,   0};
/* the runs of MIDI pans, out from the middle's, that give each step of DIRECT's pan */
static const uint8_t pan_runs[PAN_STEPS] = {8, 8, 8, 4, 4, 4, 2, 2, 2, 1, 1, 1, 1, 1, 1};
/* the share of an octave each quarter of the four rates in which a decay's
 * time halves leaves of it, in thousandths */
static const uint16_t rate_quarters[4] = {1000, 841, 707, 595};
/* the level a split's DSP send or direct level plays at, from its level in
 * quarters moved by the port's: manatee.drv's table at 0x5070 */
static const uint8_t driver_levels[DRIVER_LEVELS] = {
    0,  1,  1,  2,  2,  3,  3,  3,  4,  4,  4,  5,  5,  5,  6,  6,  6,  7,  7,  7,  8,  8,
    8,  8,  9,  9,  9,  9,  10, 10, 10, 10, 10, 11, 11, 11, 11, 11, 12, 12, 12, 12, 12, 13,
    13, 13, 13, 13, 13, 14, 14, 14, 14, 14, 14, 14, 15, 15, 15, 15, 15, 15, 15, 15};

/* a level in quarters as the driver plays it at a note's start, moved by its
 * port's fx or direct level (-128 to 127, the middle 0) */
static uint16_t driver_level(int quarters, int port_level) {
    quarters += ((port_level + 128) >> 1) - 64;
    quarters = quarters < 0 ? 0 : quarters >= DRIVER_LEVELS ? DRIVER_LEVELS - 1 : quarters;
    return driver_levels[quarters];
}

/* a split's DSP_SEND and DIRECT words as the driver writes them at a note's
 * start, at a port's middle level. A channel's CC91 moves the send too, but
 * no game's sequence has one: it is ignored, as the port's levels are */
static uint16_t driver_send(uint16_t send) {
    return (uint16_t)(driver_level((send & SEND_LEVEL) >> 2, 0) << LEVEL_SHIFT_SEND | (send & SEND_SELECT));
}

static uint16_t driver_direct(uint16_t direct) {
    return (uint16_t)(driver_level((direct >> DIRECT_QUARTERS_SHIFT) & (DRIVER_LEVELS - 1), 0) << LEVEL_SHIFT_DIRECT |
                      (direct & DIRECT_PAN));
}

static int within(uint32_t at, uint32_t size, uint32_t bytes) { return at <= bytes && size <= bytes - at; }

static int grow(void **data, uint32_t *capacity, uint32_t count, size_t element) {
    if (count < *capacity) return 0;
    uint32_t next = *capacity ? *capacity * 2u : 64u;
    if (next > MESSAGES_MOST) return -1;
    void *grown = realloc(*data, next * element);
    if (!grown) return -1;
    *data = grown; *capacity = next;
    return 0;
}

int afx_mlt_units(const uint8_t *data, uint32_t bytes, afx_mlt_unit_t *units, uint32_t room) {
    if (!data || bytes < MLT_UNITS || memcmp(data, "SMLT", 4)) return -1;
    uint32_t count = afx_read32(data + MLT_COUNT), found = 0;
    if (count > (bytes - MLT_UNITS) / MLT_UNIT) return -1;
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t *record = data + MLT_UNITS + i * MLT_UNIT;
        uint32_t at = afx_read32(record + MLT_UNIT_FILE), size = afx_read32(record + MLT_UNIT_FILE_BYTES);
        if (at == UINT32_MAX || size == UINT32_MAX) continue;
        if (!within(at, size, bytes)) return -1;
        if (found < room) {
            memcpy(units[found].type, record, 4); units[found].type[4] = 0;
            units[found].bank = (int8_t)record[MLT_UNIT_BANK];
            units[found].data = data + at; units[found].bytes = size;
        }
        ++found;
    }
    return (int)found;
}

int afx_mlt_sequence_count(const uint8_t *smsb, uint32_t bytes) {
    if (!smsb || bytes < SMSB_HEADER || memcmp(smsb, "SMSB", 4)) return -1;
    uint32_t count = afx_read32(smsb + SMSB_COUNT);
    if (count > (bytes - SMSB_HEADER) / 4u) return -1;
    return (int)count;
}

/* Sequences. */

static int push(parser_t *p, message_t message) {
    if (grow((void **)&p->messages, &p->capacity, p->count, sizeof(*p->messages))) return -1;
    message.step = p->step;
    p->messages[p->count++] = message;
    return 0;
}

/* an event's step: two bytes where wide, else one */
static int read_step(parser_t *p, uint32_t *at, int wide, uint32_t *step) {
    if (!within(*at, wide ? 2u : 1u, p->bytes)) return -1;
    *step = wide ? (uint32_t)p->data[*at] << 8 | p->data[*at + 1] : p->data[*at];
    *at += wide ? 2u : 1u;
    return 0;
}

/* the event at *at, after the extends before it; *more turns 0 at the end */
static int parse_one(parser_t *p, uint32_t *at, int depth, int *more) {
    uint32_t gate_extend = 0, step_extend = 0, step = 0;
    const uint8_t *d = p->data;
    for (;;) {
        if (*at >= p->bytes) return -1;
        uint8_t c = d[(*at)++];
        if (c >= 0x88 && c <= 0x8b) { gate_extend += gate_extends[c & 3]; continue; }
        if (c >= 0x8c && c <= 0x8f) { step_extend += step_extends[c & 3]; continue; }
        message_t m = {.channel = c & 0x0f};
        *more = 1;
        if (c < 0x80) {
            /* the gate takes one to four bytes; 0x10 makes the step two */
            uint32_t gate_bytes = (c >> 5) + 1u, gate = 0;
            if (!within(*at, 2u + gate_bytes, p->bytes)) return -1;
            m.kind = MSG_NOTE; m.first = d[*at] & MIDI_MAX; m.second = d[*at + 1] & MIDI_MAX;
            *at += 2;
            while (gate_bytes--) gate = gate << 8 | d[(*at)++];
            if (read_step(p, at, c & 0x10, &step)) return -1;
            m.gate = gate + gate_extend;
            if (push(p, m)) return -1;
            p->step += step + step_extend;
            return 0;
        }
        uint8_t kind = c & 0xf0;
        if (kind == 0xb0 || kind == 0xc0 || kind == 0xd0 || kind == 0xe0) {
            /* the first data byte's top bit makes the step two bytes */
            uint32_t data_bytes = kind == 0xb0 ? 2u : 1u;
            if (!within(*at, data_bytes, p->bytes)) return -1;
            uint8_t first = d[*at];
            m.first = first & MIDI_MAX;
            if (kind == 0xb0) m.second = d[*at + 1] & MIDI_MAX;
            *at += data_bytes;
            if (read_step(p, at, first & 0x80, &step)) return -1;
            if (kind == 0xd0) ++p->ignored;
            else {
                m.kind = kind == 0xb0 ? MSG_CONTROL : kind == 0xc0 ? MSG_PROGRAM : MSG_BEND;
                if (push(p, m)) return -1;
            }
            p->step += step + step_extend;
            return 0;
        }
        switch (c) {
        case 0x81: {
            /* a reference: so many events at an offset from the sequence's
             * start, whose extends don't count */
            if (depth >= REFERENCE_DEPTH || !within(*at, 3, p->bytes)) return -1;
            uint32_t to = (uint32_t)d[*at] << 8 | d[*at + 1], n = d[*at + 2];
            *at += 3;
            for (uint32_t i = 0; i < n; ++i) {
                int inner = 1;
                if (parse_one(p, &to, depth + 1, &inner)) return -1;
                if (!inner) break;
            }
            return 0;
        }
        case 0x82: {
            /* a loop's mark: the first starts the loop, and at the second the
             * driver goes back to it. Marks in references, and any after
             * those two, are ignored */
            if (!within(*at, 1, p->bytes)) return -1;
            uint8_t first = d[(*at)++];
            if (read_step(p, at, first & 0x80, &step)) return -1;
            if (depth || p->marks == 2) ++p->ignored;
            else if (p->marks++) { p->loop_to = p->count; p->loop_to_step = p->step; }
            else { p->loop_from = p->count; p->loop_from_step = p->step; p->loop_count = first & MIDI_MAX; }
            p->step += step + step_extend;
            return 0;
        }
        case 0x83:
            *more = 0;
            return 0;
        case 0x84:
            if (!within(*at, 3, p->bytes)) return -1;
            m.kind = MSG_TEMPO; m.tempo = (uint16_t)(d[*at] << 8 | d[*at + 1]);
            step = d[*at + 2];
            *at += 3;
            if (push(p, m)) return -1;
            p->step += step + step_extend;
            return 0;
        case 0xf0: {
            /* system exclusive: a step, a length, the data, then one byte, or
             * two where the step's top bit is set */
            if (!within(*at, 2, p->bytes)) return -1;
            step = d[*at];
            uint32_t n = d[*at + 1], tail = (step & 0x80) ? 2u : 1u;
            *at += 2;
            if (!within(*at, n + tail, p->bytes)) return -1;
            *at += n + tail;
            ++p->ignored;
            p->step += step + step_extend;
            return 0;
        }
        default:
            return -1;
        }
    }
}

static int parse(parser_t *p, const uint8_t *data, uint32_t bytes) {
    *p = (parser_t){.data = data, .bytes = bytes};
    uint32_t at = SMSD_HEADER;
    int more = 1;
    while (more)
        if (parse_one(p, &at, 0, &more)) return -1;
    return 0;
}

/* Time: a step's ms from the sequence's start, by its tempo changes. */
typedef struct {
    const message_t *messages;
    uint32_t count, tpqn, tempo;
} timing_t;

static uint32_t tick_of(const timing_t *timing, uint32_t step) {
    /* ms per step: tempo * tpqn / 65536 */
    uint64_t numerator = 0; /* ms * STEP_ONE, so far */
    uint32_t from = 0, tempo = timing->tempo;
    for (uint32_t i = 0; i < timing->count; ++i) {
        const message_t *m = &timing->messages[i];
        if (m->kind != MSG_TEMPO) continue;
        if (m->step > step) break;
        numerator += (uint64_t)(m->step - from) * tempo * timing->tpqn;
        from = m->step;
        if (m->tempo) tempo = m->tempo;
    }
    numerator += (uint64_t)(step - from) * tempo * timing->tpqn;
    return (uint32_t)((numerator * TICK_RATE / 1000u + STEP_ONE / 2) / STEP_ONE);
}

/* Time with a loop that plays forever: before it as tick_of gives it, then
 * pass by pass, each a whole number of ms from the tempo it starts at, so
 * that passes that start at one tempo keep their events at the same ms in
 * them. Without such a loop (length 0), tick_of. */
typedef struct {
    timing_t timing; /* the messages before the loop */
    const message_t *body; /* the loop's, for its tempo changes */
    uint32_t body_count, from, length; /* the loop's first step and its steps */
    uint32_t from_tick, first_tempo, later_tempo, first_ticks, later_ticks;
} loop_clock_t;

/* the ms offset steps into a pass that starts at tempo */
static uint32_t pass_ticks(const loop_clock_t *clock, uint32_t tempo, uint32_t offset) {
    uint64_t numerator = 0;
    uint32_t from = 0;
    for (uint32_t i = 0; i < clock->body_count; ++i) {
        const message_t *m = &clock->body[i];
        if (m->kind != MSG_TEMPO) continue;
        uint32_t at = m->step - clock->from;
        if (at > offset) break;
        numerator += (uint64_t)(at - from) * tempo * clock->timing.tpqn;
        from = at;
        if (m->tempo) tempo = m->tempo;
    }
    numerator += (uint64_t)(offset - from) * tempo * clock->timing.tpqn;
    return (uint32_t)((numerator * TICK_RATE / 1000u + STEP_ONE / 2) / STEP_ONE);
}

static uint32_t clock_tick(const loop_clock_t *clock, uint32_t step) {
    if (!clock->length || step < clock->from) return tick_of(&clock->timing, step);
    uint32_t pass = (step - clock->from) / clock->length, offset = (step - clock->from) % clock->length;
    uint64_t tick = clock->from_tick + (pass ? clock->first_ticks + (uint64_t)(pass - 1u) * clock->later_ticks : 0) +
                    pass_ticks(clock, pass ? clock->later_tempo : clock->first_tempo, offset);
    return tick > UINT32_MAX ? UINT32_MAX : (uint32_t)tick;
}

/* the tick pass starts at */
static uint32_t pass_tick(const loop_clock_t *clock, uint32_t pass) {
    return clock_tick(clock, clock->from + pass * clock->length);
}

/* the clock of parser's loop, from timing over all its messages */
static void clock_loop(loop_clock_t *clock, const timing_t *timing, const parser_t *parser) {
    *clock = (loop_clock_t){.timing = *timing, .body = parser->messages + parser->loop_from,
                            .body_count = parser->loop_to - parser->loop_from, .from = parser->loop_from_step,
                            .length = parser->loop_to_step - parser->loop_from_step};
    clock->timing.count = parser->loop_from;
    uint32_t tempo = timing->tempo;
    for (uint32_t i = 0; i < parser->loop_to; ++i) {
        const message_t *m = &parser->messages[i];
        if (i == parser->loop_from) clock->first_tempo = tempo;
        if (m->kind == MSG_TEMPO && m->tempo) tempo = m->tempo;
    }
    if (parser->loop_from == parser->loop_to) clock->first_tempo = tempo;
    clock->later_tempo = tempo;
    clock->from_tick = tick_of(&clock->timing, clock->from);
    clock->first_ticks = pass_ticks(clock, clock->first_tempo, clock->length);
    clock->later_ticks = pass_ticks(clock, clock->later_tempo, clock->length);
}

/* Program banks. */

static void programs_free(programs_t *programs) {
    free(programs->layers); free(programs->splits); free(programs->zones);
    *programs = (programs_t){0};
}

static int programs_read(programs_t *out, const afx_mlt_unit_t *unit) {
    const uint8_t *data = unit->data;
    uint32_t size = unit->bytes;
    *out = (programs_t){.unit = unit};
    if (size < BANK_HEADER || memcmp(data, "SMPB", 4)) return -1;
    uint32_t count = afx_read32(data + BANK_PROGRAM_COUNT), table = afx_read32(data + BANK_PROGRAMS);
    uint32_t curves = afx_read32(data + BANK_CURVE_COUNT), splits = 0;
    if (count > PROGRAMS_MOST || !within(table, count * 4u, size) || curves > CURVES_MOST ||
        (curves && !within(afx_read32(data + BANK_CURVES), curves * CURVE, size))) return -1;
    for (uint32_t pass = 0; pass < 2; ++pass) {
        uint32_t s = 0;
        for (uint32_t p = 0; p < count; ++p) {
            uint32_t program = afx_read32(data + table + 4u * p);
            if (!program) continue;
            if (!within(program, LAYERS * 4u, size)) goto failed;
            for (uint32_t l = 0; l < LAYERS; ++l) {
                uint32_t head = afx_read32(data + program + 4u * l);
                if (!head) continue;
                if (!within(head, LAYER_HEAD, size)) goto failed;
                uint32_t n = afx_read32(data + head), first = afx_read32(data + head + LAYER_SPLITS);
                if (n > SPLITS_IN_LAYER_MOST || !within(first, n * SPLIT, size)) goto failed;
                if (pass) {
                    layer_t *layer = &out->layers[p * LAYERS + l];
                    layer->first = s; layer->count = n;
                    layer->bend_up = data[head + LAYER_BEND_UP] ? data[head + LAYER_BEND_UP] : BEND_DEFAULT;
                    layer->bend_down = data[head + LAYER_BEND_DOWN] ? data[head + LAYER_BEND_DOWN] : BEND_DEFAULT;
                    for (uint32_t i = 0; i < n; ++i) {
                        const uint8_t *r = data + first + i * SPLIT;
                        split_t *split = &out->splits[s + i];
                        split->offset = first + i * SPLIT;
                        split->control = afx_read16(r);
                        split->loop_start = afx_read16(r + 2 * AFX_FIELD_LOOP_START);
                        split->loop_end = afx_read16(r + 2 * AFX_FIELD_LOOP_END);
                        split->env_dr = afx_read16(r + 2 * AFX_FIELD_ENV_DR);
                        split->pitch = afx_read16(r + 2 * AFX_FIELD_PITCH);
                        split->direct = driver_direct(afx_read16(r + 2 * AFX_FIELD_DIRECT));
                        split->mix = afx_read16(r + 2 * AFX_FIELD_MIX);
                        split->key_low = r[SPLIT_KEY_LOW]; split->key_high = r[SPLIT_KEY_HIGH];
                        split->velocity_low = r[SPLIT_VELOCITY_LOW]; split->velocity_high = r[SPLIT_VELOCITY_HIGH];
                        split->base = r[SPLIT_BASE]; split->fine = (int8_t)r[SPLIT_FINE]; split->curve = r[SPLIT_CURVE];
                        out->zones[s + i] = NONE;
                    }
                }
                s += n;
            }
        }
        if (!pass) {
            splits = s;
            out->layers = calloc(count * LAYERS + 1u, sizeof(*out->layers));
            out->splits = calloc(splits + 1u, sizeof(*out->splits));
            out->zones = calloc(splits + 1u, sizeof(*out->zones));
            if (!out->layers || !out->splits || !out->zones) goto failed;
        }
    }
    out->program_count = count; out->split_count = splits; out->curve_count = curves;
    out->curves = curves ? data + afx_read32(data + BANK_CURVES) : NULL;
    return 0;
failed:
    programs_free(out);
    return -1;
}

/* Levels, pitches and times, as the driver sets them. */

static uint32_t midi(int32_t x) { return x < 0 ? 0u : x > MIDI_MAX ? (uint32_t)MIDI_MAX : (uint32_t)x; }

/* the MIX word as the driver writes it at a note's start and as CC7 or CC11
 * moves it: linear in volume times expression, in the velocity by the
 * split's curve, and in the room the split's own total level leaves, looked
 * up in the driver's table, at a port's middle volume. A bank without
 * curves has the identity */
static uint16_t mix_word(const programs_t *programs, const voice_t *voice, const channel_t *channel) {
    const split_t *split = voice->split;
    uint32_t velocity = midi(voice->velocity), curve = split->curve < programs->curve_count ? split->curve : 0;
    uint32_t level = programs->curve_count ? programs->curves[curve * CURVE + velocity] : velocity;
    uint32_t ve = ((midi(channel->volume) + 1u) * (midi(channel->expression) + 1u) - 1u) >> 7;
    /* the driver keeps the low byte, which a curve past 127 wraps */
    uint32_t linear = (((level + 1u) * (ve + 1u) * (256u - (split->mix >> MIX_TOTAL_SHIFT)) - 1u) >> 14) & 255u;
    return (uint16_t)((uint32_t)driver_totals[linear] << MIX_TOTAL_SHIFT | (split->mix & MIX_LOW));
}

/* The MIDI pan the driver reads a split's own pan as: the middle of its run. */
static int split_pan(uint16_t direct) {
    int steps = direct & PAN_STEP_MASK, pan = PAN_MIDDLE + PAN_HELD;
    if (!steps) return PAN_MIDDLE;
    for (int i = 0; i < steps - 1; ++i) pan += pan_runs[i];
    pan += pan_runs[steps - 1] / 2;
    return direct & PAN_LEFT ? MIDI_MAX - pan : pan;
}

/* DIRECT's pan for a MIDI pan, which the driver keeps within 0 to 127. */
static uint16_t chip_pan(int pan) {
    pan = pan < 0 ? 0 : pan > MIDI_MAX ? MIDI_MAX : pan;
    int away = pan >= PAN_MIDDLE ? pan - (PAN_MIDDLE + PAN_HELD) : PAN_MIDDLE - PAN_HELD - 1 - pan, steps = 0;
    while (steps < PAN_STEPS && away >= 0) away -= pan_runs[steps++];
    return (uint16_t)(pan >= PAN_MIDDLE || !steps ? steps : PAN_LEFT | steps);
}

static uint16_t direct_word(const voice_t *voice, const channel_t *channel) {
    uint16_t direct = voice->split->direct;
    return (uint16_t)((direct & DIRECT_LEVEL) | chip_pan(split_pan(direct) + channel->pan - PAN_MIDDLE));
}

static int32_t pitch_cents(uint16_t word) {
    int32_t octave = (word >> PITCH_OCTAVE_SHIFT) & PITCH_OCTAVE, i = 0;
    uint32_t ratio = ONE + ((uint32_t)(word & PITCH_FNS) << 6);
    if (octave > 7) octave -= 16;
    while (i < 47 && octave_steps[i + 1] <= ratio) ++i;
    return octave * CENTS_OCTAVE + i * CENTS_STEP +
           (int32_t)((ratio - octave_steps[i]) * CENTS_STEP / (octave_steps[i + 1] - octave_steps[i]));
}

static uint32_t cents_ratio(int32_t cents, int32_t *octave) {
    int32_t whole = cents >= 0 ? cents / CENTS_OCTAVE : -((CENTS_OCTAVE - 1 - cents) / CENTS_OCTAVE);
    int32_t rest = cents - whole * CENTS_OCTAVE, i = rest / CENTS_STEP, part = rest % CENTS_STEP;
    *octave = whole;
    return octave_steps[i] + (octave_steps[i + 1] - octave_steps[i]) * (uint32_t)part / CENTS_STEP;
}

static uint16_t pitch_word(int32_t cents) {
    int32_t octave;
    uint32_t fns = (cents_ratio(cents, &octave) - ONE + 32u) >> 6;
    if (octave < -8) return (uint16_t)(8 << PITCH_OCTAVE_SHIFT);
    if (octave > 7) return (uint16_t)(7 << PITCH_OCTAVE_SHIFT | PITCH_FNS);
    if (fns > PITCH_FNS) fns = PITCH_FNS;
    return (uint16_t)(((uint32_t)octave & PITCH_OCTAVE) << PITCH_OCTAVE_SHIFT | fns);
}

static int32_t voice_cents(const voice_t *voice, const channel_t *channel) {
    int32_t bend = (int32_t)channel->bend - BEND_MIDDLE;
    int32_t range = bend >= 0 ? voice->bend_up : voice->bend_down;
    return pitch_cents(voice->split->pitch) + CENTS_SEMITONE * ((int32_t)voice->key - voice->split->base) +
           voice->split->fine + bend * range * CENTS_SEMITONE / BEND_MIDDLE;
}

/* how long a release at the split's rate takes over the AICA's whole range:
 * the rate doubled, with the key's scaling, halves the time each four from
 * about 118 s at 2; with half again for slack. A rate of 0 never ends. */
static uint32_t release_ms(const split_t *split, int32_t cents) {
    int32_t rate = split->env_dr & ENV_RATE, krs = (split->env_dr >> ENV_KRS_SHIFT) & ENV_KRS, octave;
    if (!rate) return RELEASE_MOST_MS;
    (void)cents_ratio(cents, &octave);
    rate = 2 * rate + (krs != ENV_KRS ? 2 * (octave + krs) : 0);
    if (rate < 2) return RELEASE_MOST_MS;
    if (rate > 63) rate = 63;
    uint32_t ms = (118200u >> ((rate - 2) / 4)) * rate_quarters[(rate - 2) % 4] / 1000u;
    ms = ms * 3u / 2u + 1u;
    return ms < RELEASE_MOST_MS ? ms : RELEASE_MOST_MS;
}

/* how long the split's sample plays once at a pitch of cents, with slack */
static uint32_t sample_ms(const split_t *split, int32_t cents) {
    int32_t octave;
    uint64_t rate = (uint64_t)RATE * cents_ratio(cents, &octave);
    if (octave < -8) { rate = (uint64_t)RATE * ONE; octave = -8; }
    else if (octave > 7) { rate = (uint64_t)RATE * 2u * ONE; octave = 7; }
    rate = octave >= 0 ? rate << octave : rate >> -octave;
    return (uint32_t)(((uint64_t)split->loop_end << 16) * 1000u / rate) + ONE_SHOT_SLACK_MS;
}

/* The flow. */

static int emit(builder_t *b, uint32_t tick, uint8_t opcode, uint8_t channel, uint16_t setup,
                uint32_t mask, const uint16_t fields[AFX_FIELD_COUNT]) {
    if (grow((void **)&b->events, &b->capacity, b->count, sizeof(*b->events))) return -1;
    afx_c_event_t *event = &b->events[b->count++];
    *event = (afx_c_event_t){.tick = tick, .order = b->order++, .mask = mask, .setup = setup,
                             .opcode = opcode, .channel = channel};
    for (uint32_t f = 0; fields && f < AFX_FIELD_COUNT; ++f)
        if (mask & (1u << f)) event->fields[f] = fields[f];
    return 0;
}

/* the zone that plays split: its registers as the setup, over its sample.
 * Splits of the same registers share one */
static int zone_of(builder_t *b, programs_t *programs, uint32_t s, uint32_t *zone) {
    const split_t *split = &programs->splits[s];
    if (programs->zones[s] != NONE) { *zone = (uint32_t)programs->zones[s]; return 0; }
    const uint8_t *bank = programs->unit->data, *r = bank + split->offset;
    for (uint32_t z = 0; z < b->zone_count; ++z)
        if (b->zone_sources[z].programs == programs && !memcmp(bank + b->zone_sources[z].offset, r, AFX_SETUP_BYTES)) {
            programs->zones[s] = (int32_t)z;
            *zone = z;
            return 0;
        }
    uint32_t address = (uint32_t)(split->control & CONTROL_ADDRESS) << 16 | afx_read16(r + 2 * AFX_FIELD_SAMPLE_LOW);
    uint32_t format = (split->control >> CONTROL_FORMAT_SHIFT) & CONTROL_FORMAT;
    if (format > AFX_ADPCM || address >= programs->unit->bytes) return -1;
    /* the sample runs to its loop's end, which it plays; what passes the
     * bank's end, or the 65535 frames a zone may hold, is cut */
    uint32_t frames = split->loop_end + 1u, room = programs->unit->bytes - address;
    uint32_t most = format == AFX_PCM16 ? room / 2u : format == AFX_PCM8 ? room : room * 2u;
    if (frames > 65535u) frames = 65535u;
    if (frames > most) frames = most;
    if (!frames) return -1;
    uint32_t loop_end = split->loop_end < frames ? split->loop_end : frames - 1u;
    uint32_t loop_start = split->loop_start <= loop_end ? split->loop_start : loop_end;
    if (grow((void **)&b->zones, &b->zone_capacity, b->zone_count, sizeof(*b->zones)) ||
        grow((void **)&b->zone_sources, &b->sources_capacity, b->zone_count, sizeof(*b->zone_sources)))
        return -1;
    b->zone_sources[b->zone_count] = (zone_source_t){programs, split->offset};
    afx_c_zone_t *z = &b->zones[b->zone_count];
    *z = (afx_c_zone_t){.key_max = MIDI_MAX, .velocity_max = MIDI_MAX};
    z->sample.data = bank + address; z->sample.frames = frames; z->sample.format = (uint8_t)format;
    z->sample.bytes = format == AFX_PCM16 ? frames * 2u : format == AFX_PCM8 ? frames : (frames + 1u) / 2u;
    z->sample.loop = (split->control & CONTROL_LOOP) != 0;
    z->sample.loop_start = (uint16_t)loop_start; z->sample.loop_end = (uint16_t)loop_end;
    for (uint32_t f = AFX_FIELD_ENV_AD; f < AFX_FIELD_COUNT; ++f) {
        z->setup_mask |= 1u << f;
        z->setup[f] = afx_read16(r + 2 * f);
    }
    /* the levels as the driver plays them; zones are shared by their
     * registers, which give the same levels */
    z->setup[AFX_FIELD_DSP_SEND] = driver_send(z->setup[AFX_FIELD_DSP_SEND]);
    z->setup[AFX_FIELD_DIRECT] = driver_direct(z->setup[AFX_FIELD_DIRECT]);
    z->dsp_send = (uint8_t)z->setup[AFX_FIELD_DSP_SEND];
    programs->zones[s] = (int32_t)b->zone_count;
    *zone = b->zone_count++;
    return 0;
}

/* whether voice v holds its channel and sounds at tick */
static int sounding(const builder_t *b, uint32_t v, uint32_t tick) {
    const voice_t *voice = &b->voices[v];
    return b->owner[voice->channel] == (int32_t)v && voice->busy > tick;
}

static uint32_t voice_busy(const voice_t *voice) {
    uint32_t end = voice->keyoff > UINT32_MAX - voice->release ? UINT32_MAX : voice->keyoff + voice->release;
    return voice->sample_end < end ? voice->sample_end : end;
}

/* key voice v off at tick, sooner than its gate */
static void key_off(builder_t *b, uint32_t v, uint32_t tick) {
    voice_t *voice = &b->voices[v];
    if (voice->keyoff <= tick) return;
    voice->keyoff = tick;
    voice->busy = voice_busy(voice);
    if (voice->keyoff_event != NONE) b->events[voice->keyoff_event].tick = tick;
}

/* hold voice v, whose key is down at tick, until the pedal comes up */
static void hold(builder_t *b, uint32_t v, uint32_t tick) {
    voice_t *voice = &b->voices[v];
    if (voice->keyoff <= tick || voice->keyoff == HELD) return;
    voice->keyoff = HELD;
    voice->busy = voice_busy(voice);
    if (voice->keyoff_event != NONE) b->events[voice->keyoff_event].tick = HELD;
}

/* a channel for a voice at tick: a free one, else the one whose voice ends
 * soonest. The voice it takes keys off no more, and a held one ends there */
static uint8_t channel_take(builder_t *b, uint32_t tick) {
    int chosen = -1;
    for (int c = 0; c < AFX_MAX_FLOW_CHANNELS; ++c) {
        if (b->owner[c] == NONE || b->voices[b->owner[c]].busy <= tick) { chosen = c; break; }
        if (chosen < 0 || b->voices[b->owner[c]].busy < b->voices[b->owner[chosen]].busy) chosen = c;
    }
    int32_t previous = b->owner[chosen];
    if (previous != NONE) {
        voice_t *voice = &b->voices[previous];
        if (voice->busy > tick) ++b->report.steals;
        if (voice->keyoff > tick && voice->keyoff_event != NONE) b->events[voice->keyoff_event].opcode = DEAD;
        if (voice->keyoff == HELD) { voice->keyoff = tick; voice->busy = voice_busy(voice); }
    }
    if ((uint32_t)chosen + 1u > b->report.channels) b->report.channels = (uint32_t)chosen + 1u;
    return (uint8_t)chosen;
}

/* patch the fields in mask of the channel's voices that sound at tick */
static int channel_patch(builder_t *b, uint8_t source, uint32_t tick, uint32_t mask) {
    const channel_t *channel = &b->channels[source];
    for (uint32_t v = 0; v < b->voice_count; ++v) {
        const voice_t *voice = &b->voices[v];
        if (voice->source != source || !sounding(b, v, tick)) continue;
        uint16_t fields[AFX_FIELD_COUNT] = {0};
        fields[AFX_FIELD_PITCH] = pitch_word(voice_cents(voice, channel));
        fields[AFX_FIELD_DIRECT] = direct_word(voice, channel);
        fields[AFX_FIELD_MIX] = mix_word(voice->programs, voice, channel);
        if (emit(b, tick, AFX_OP_PATCH, voice->channel, 0, mask, fields)) return -1;
    }
    return 0;
}

static programs_t *programs_for(programs_t *cache, const afx_mlt_unit_t *banks, uint32_t bank_count, int bank) {
    for (uint32_t i = 0; i < bank_count; ++i) {
        if (strcmp(banks[i].type, "SMPB") || banks[i].bank != bank) continue;
        if (!cache[i].unit && programs_read(&cache[i], &banks[i])) return NULL;
        return &cache[i];
    }
    return NULL;
}

static int note_on(builder_t *b, programs_t *cache, const afx_mlt_unit_t *banks, uint32_t bank_count,
                   const message_t *m, uint32_t tick, uint32_t keyoff) {
    channel_t *channel = &b->channels[m->channel];
    /* a key that sounds on the channel already is keyed off first */
    for (uint32_t v = 0; v < b->voice_count; ++v)
        if (b->voices[v].source == m->channel && b->voices[v].key == m->first && sounding(b, v, tick))
            key_off(b, v, tick);
    programs_t *programs = programs_for(cache, banks, bank_count, channel->bank);
    uint32_t slot = 0;
    while (slot < b->bank_count && b->banks[slot] != programs) ++slot;
    if (!m->second || !programs || channel->program >= programs->program_count || slot == AFX_MAX_FLOW_BANKS) {
        ++b->report.unplayed;
        return 0;
    }
    int played = 0;
    for (uint32_t l = 0; l < LAYERS; ++l) {
        const layer_t *layer = &programs->layers[channel->program * LAYERS + l];
        for (uint32_t s = layer->first; s < layer->first + layer->count; ++s) {
            const split_t *split = &programs->splits[s];
            if (m->first < split->key_low || m->first > split->key_high ||
                (split->velocity_high && (m->second < split->velocity_low || m->second > split->velocity_high)))
                continue;
            if (split->control & CONTROL_NOISE) { ++b->report.noise; break; }
            uint32_t zone;
            if (zone_of(b, programs, s, &zone)) return -1;
            if (slot == b->bank_count) b->banks[b->bank_count++] = programs;
            if (grow((void **)&b->voices, &b->voice_capacity, b->voice_count, sizeof(*b->voices))) return -1;
            uint32_t v = b->voice_count++;
            voice_t *voice = &b->voices[v];
            *voice = (voice_t){.programs = programs, .split = split, .zone = zone, .start = tick,
                               .keyoff = channel->hold ? HELD : keyoff, .key_up = keyoff, .source = m->channel,
                               .key = m->first, .velocity = m->second, .bend_up = layer->bend_up,
                               .bend_down = layer->bend_down};
            int32_t cents = voice_cents(voice, channel);
            voice->release = release_ms(split, cents);
            voice->sample_end = (split->control & CONTROL_LOOP) ? UINT32_MAX : tick + sample_ms(split, cents);
            voice->busy = voice_busy(voice);
            voice->channel = channel_take(b, tick);
            b->owner[voice->channel] = (int32_t)v;
            uint16_t fields[AFX_FIELD_COUNT] = {0};
            fields[AFX_FIELD_PITCH] = pitch_word(cents);
            fields[AFX_FIELD_DIRECT] = direct_word(voice, channel);
            fields[AFX_FIELD_MIX] = mix_word(programs, voice, channel);
            if (emit(b, tick, AFX_OP_NOTE, voice->channel, (uint16_t)zone,
                     (1u << AFX_FIELD_PITCH) | (1u << AFX_FIELD_DIRECT) | (1u << AFX_FIELD_MIX), fields))
                return -1;
            voice->keyoff_event = (int32_t)b->count;
            if (emit(b, voice->keyoff, AFX_OP_KEYOFF, voice->channel, 0, 0, NULL)) return -1;
            ++b->report.voices;
            played = 1;
            break;
        }
    }
    if (played) ++b->report.notes; else ++b->report.unplayed;
    return 0;
}

static int control(builder_t *b, const message_t *m, uint32_t tick) {
    channel_t *channel = &b->channels[m->channel];
    switch (m->first) {
    case CONTROL_BANK: case CONTROL_BANK_LOW: channel->bank = m->second; return 0;
    case CONTROL_VOLUME: channel->volume = m->second; return channel_patch(b, m->channel, tick, 1u << AFX_FIELD_MIX);
    case CONTROL_EXPRESSION: channel->expression = m->second; return channel_patch(b, m->channel, tick, 1u << AFX_FIELD_MIX);
    case CONTROL_PAN: channel->pan = m->second; return channel_patch(b, m->channel, tick, 1u << AFX_FIELD_DIRECT);
    case CONTROL_HOLD:
        /* the pedal: down, it holds the voices whose keys are down and those
         * to come; up, it keys off those whose keys have come up */
        channel->hold = (m->second & HOLD_DOWN) != 0;
        for (uint32_t v = 0; v < b->voice_count; ++v) {
            voice_t *voice = &b->voices[v];
            if (voice->source != m->channel || b->owner[voice->channel] != (int32_t)v) continue;
            if (channel->hold) hold(b, v, tick);
            else if (voice->keyoff == HELD) key_off(b, v, voice->key_up > tick ? voice->key_up : tick);
        }
        return 0;
    case CONTROL_SOUND_OFF: case CONTROL_NOTES_OFF:
        /* all notes off lets a held voice sound on; all sound off doesn't */
        for (uint32_t v = 0; v < b->voice_count; ++v) {
            voice_t *voice = &b->voices[v];
            if (voice->source != m->channel || !sounding(b, v, tick)) continue;
            if (voice->key_up > tick) voice->key_up = tick;
            if (m->first == CONTROL_SOUND_OFF || voice->keyoff != HELD) key_off(b, v, tick);
        }
        return 0;
    case CONTROL_RESET:
        /* the pedal comes up for the notes to come; the held ones stay held */
        channel->hold = 0;
        channel->expression = MIDI_MAX; channel->bend = BEND_MIDDLE;
        return channel_patch(b, m->channel, tick, (1u << AFX_FIELD_MIX) | (1u << AFX_FIELD_PITCH));
    default:
        ++b->report.ignored;
        return 0;
    }
}

/* play m, its steps moved later by shift, at the clock's times; end gets the
 * latest tick */
static int play(builder_t *b, programs_t *cache, const afx_mlt_unit_t *banks, uint32_t bank_count,
                const loop_clock_t *clock, const message_t *source, uint32_t shift, uint32_t *end) {
    message_t m = *source;
    m.step += shift;
    uint32_t tick = clock_tick(clock, m.step);
    if (tick > *end) *end = tick;
    switch (m.kind) {
    case MSG_NOTE:
        return note_on(b, cache, banks, bank_count, &m, tick, clock_tick(clock, m.step + m.gate));
    case MSG_CONTROL:
        return control(b, &m, tick);
    case MSG_PROGRAM:
        b->channels[m.channel].program = m.first;
        return 0;
    case MSG_BEND:
        b->channels[m.channel].bend = (uint16_t)(m.first << BEND_SHIFT);
        return channel_patch(b, m.channel, tick, 1u << AFX_FIELD_PITCH);
    default:
        return 0;
    }
}

/* What plays on from tick, a pass's start at tempo: the tempo, the events
 * at tick already (in any order), each channel's controls, and each AICA
 * channel's voice, with its times from tick. Two passes that start alike
 * play alike. */
enum { STATE_CHANNEL = 7, STATE_VOICE = 13,
       STATE_WORDS = 3 + CHANNELS * STATE_CHANNEL + AFX_MAX_FLOW_CHANNELS * STATE_VOICE, PASSES_MOST = 64 };

static void state_at(const builder_t *b, uint32_t tick, uint32_t tempo, uint32_t *s) {
    *s++ = tempo;
    uint32_t events = 0, sum = 0;
    for (uint32_t i = 0; i < b->count; ++i) {
        const afx_c_event_t *event = &b->events[i];
        if (event->tick != tick || event->opcode == DEAD) continue;
        /* FNV-1a of the event, summed */
        uint32_t hash = 2166136261u;
        uint32_t words[4 + AFX_FIELD_COUNT] = {event->opcode, event->channel, event->setup, event->mask};
        for (uint32_t f = 0; f < AFX_FIELD_COUNT; ++f)
            if (event->mask & (1u << f)) words[4 + f] = event->fields[f];
        for (uint32_t w = 0; w < 4 + AFX_FIELD_COUNT; ++w) hash = (hash ^ words[w]) * 16777619u;
        ++events; sum += hash;
    }
    *s++ = events; *s++ = sum;
    for (int c = 0; c < CHANNELS; ++c) {
        const channel_t *channel = &b->channels[c];
        *s++ = channel->bank; *s++ = channel->program; *s++ = channel->volume;
        *s++ = channel->expression; *s++ = channel->pan; *s++ = channel->bend; *s++ = channel->hold;
    }
    for (int c = 0; c < AFX_MAX_FLOW_CHANNELS; ++c) {
        const voice_t *voice = b->owner[c] == NONE ? NULL : &b->voices[b->owner[c]];
        /* a voice silent already may have its key-off yet to come; one at
         * tick is among the events there */
        if (!voice || (voice->busy <= tick && voice->keyoff <= tick)) {
            memset(s, 0, STATE_VOICE * sizeof(*s)); s += STATE_VOICE;
            continue;
        }
        uint32_t slot = 0;
        while (b->banks[slot] != voice->programs) ++slot;
        *s++ = slot + 1u; *s++ = (uint32_t)(voice->split - voice->programs->splits); *s++ = voice->zone;
        /* a held voice's times to come are the same from any tick */
        *s++ = voice->keyoff == HELD ? HELD : voice->keyoff > tick ? voice->keyoff - tick : 0;
        *s++ = voice->busy == UINT32_MAX ? UINT32_MAX : voice->busy > tick ? voice->busy - tick : 0;
        *s++ = voice->key_up > tick ? voice->key_up - tick : 0;
        *s++ = voice->sample_end == UINT32_MAX ? UINT32_MAX : voice->sample_end > tick ? voice->sample_end - tick : 0;
        *s++ = voice->release; *s++ = voice->source; *s++ = voice->key; *s++ = voice->velocity;
        *s++ = voice->bend_up; *s++ = voice->bend_down;
    }
}

/* The flow of messages, or where the clock has a loop that plays forever,
 * the song of the messages before loop_from, then the loop's, from loop_from
 * to loop_to, pass after pass, until a pass starts as an earlier one did:
 * the song plays up to that earlier pass, then the passes from it again and
 * again. Returns as afx_mlt_compile_sequence does, or 2 where none of the
 * first PASSES_MOST passes ends so. report comes with the parser's ignored
 * events. */
static int compile(const message_t *messages, uint32_t count, uint32_t loop_from, uint32_t loop_to,
                   const loop_clock_t *clock, const afx_mlt_unit_t *banks, uint32_t bank_count,
                   afx_c_output_t *out, afx_mlt_report_t *report) {
    builder_t b = {.report = *report};
    programs_t *cache = calloc(bank_count + 1u, sizeof(*cache));
    afx_c_event_t *live = NULL;
    uint32_t *states = NULL;
    int result = -1;
    b.report.failure = "a bank, a split or memory failed";
    if (!cache) goto done;
    for (int c = 0; c < AFX_MAX_FLOW_CHANNELS; ++c) b.owner[c] = NONE;
    for (int c = 0; c < CHANNELS; ++c)
        b.channels[c] = (channel_t){.volume = 100, .expression = MIDI_MAX, .pan = PAN_MIDDLE, .bend = BEND_MIDDLE};
    uint32_t end = 0, repeat = UINT32_MAX, passes = 0, from = 0, to = 0;
    for (uint32_t i = 0; i < (clock->length ? loop_from : count); ++i)
        if (play(&b, cache, banks, bank_count, clock, &messages[i], 0, &end)) goto done;
    if (clock->length) {
        /* pass after pass, until one starts as an earlier one did */
        states = malloc((PASSES_MOST + 1u) * STATE_WORDS * sizeof(*states));
        if (!states) goto done;
        state_at(&b, pass_tick(clock, 0), clock->first_tempo, states);
        while (repeat == UINT32_MAX && passes < PASSES_MOST) {
            for (uint32_t i = loop_from; i < loop_to; ++i)
                if (play(&b, cache, banks, bank_count, clock, &messages[i], passes * clock->length, &end)) goto done;
            uint32_t *now = states + ++passes * STATE_WORDS;
            state_at(&b, pass_tick(clock, passes), clock->later_tempo, now);
            for (uint32_t earlier = 0; earlier < passes && repeat == UINT32_MAX; ++earlier)
                if (!memcmp(states + earlier * STATE_WORDS, now, STATE_WORDS * sizeof(*states))) repeat = earlier;
        }
        if (repeat == UINT32_MAX) { result = 2; goto done; }
        from = pass_tick(clock, repeat); to = pass_tick(clock, passes);
        end = to;
    } else {
        /* a flow ends with its sequence: the voices the pedal still holds
         * key off there, or when their keys come up after it */
        for (uint32_t v = 0; v < b.voice_count; ++v)
            if (b.voices[v].keyoff == HELD) key_off(&b, v, b.voices[v].key_up > end ? b.voices[v].key_up : end);
        for (uint32_t v = 0; v < b.voice_count; ++v)
            if (b.voices[v].busy > end) end = b.voices[v].busy;
    }
    if (!b.zone_count) { b.report.failure = "no note plays"; result = 1; goto done; }
    b.report.failure = "past AICAflow's limits";
    /* the events kept: a flow's all, or a song's before the pass that
     * repeats, then that pass's */
    uint32_t kept = 0, before_loop = 0;
    live = malloc((b.count ? b.count : 1u) * sizeof(*live));
    if (!live) goto done;
    for (uint32_t i = 0; i < b.count; ++i) {
        if (b.events[i].opcode == DEAD || (clock->length && b.events[i].tick >= from)) continue;
        /* a one-shot's key-off may come after its sample has ended */
        if (!clock->length && b.events[i].tick > end) end = b.events[i].tick;
        live[kept++] = b.events[i];
    }
    before_loop = kept;
    for (uint32_t i = 0; clock->length && i < b.count; ++i) {
        if (b.events[i].opcode == DEAD || b.events[i].tick < from || b.events[i].tick >= to) continue;
        live[kept] = b.events[i];
        live[kept++].tick -= from;
    }
    /* the slots: its banks in the order of banks */
    afx_c_payload_t payloads[AFX_MAX_FLOW_BANKS];
    uint32_t slots = 0;
    for (uint32_t i = 0; i < bank_count; ++i)
        for (uint32_t n = 0; n < b.bank_count; ++n)
            if (b.banks[n]->unit == &banks[i]) {
                b.report.banks[slots] = banks[i].bank; b.report.bank_indexes[slots] = (int)i;
                payloads[slots++] = (afx_c_payload_t){.data = banks[i].data, .bytes = banks[i].bytes};
            }
    b.report.bank_count = slots;
    b.report.duration_ms = end;
    /* one lane for all of it, which a player moves as Manatee moves a port's
     * pan and pitch */
    static const uint8_t lanes[AFX_MAX_FLOW_CHANNELS];
    if (!clock->length) {
        if (afx_c_compile_events_payload_lanes(live, kept, end, TICK_RATE, b.zones, b.zone_count, payloads, slots,
                                               lanes, AFX_MAX_FLOW_CHANNELS, out))
            goto done;
    } else {
        /* continue joins: the voices play on from section to section */
        afx_c_section_t sections[2] = {
            {.events = live, .count = before_loop, .body_ticks = from, .end_ticks = from, .join = AFX_JOIN_CONTINUE},
            {.events = live + before_loop, .count = kept - before_loop, .body_ticks = to - from, .end_ticks = to - from,
             .join = AFX_JOIN_CONTINUE}};
        static const uint16_t order[2] = {0, 1};
        uint32_t first = from ? 0u : 1u;
        if (to <= from || afx_c_compile_song_payload_lanes(sections + first, 2u - first, order, 2u - first, 1u - first,
                                                           TICK_RATE, b.zones, b.zone_count, payloads, slots, lanes,
                                                           AFX_MAX_FLOW_CHANNELS, out))
            goto done;
        b.report.loop_start_ms = from; b.report.loop_ms = to - from;
    }
    result = 0;
    b.report.failure = NULL;
done:
    *report = b.report;
    for (uint32_t i = 0; cache && i < bank_count; ++i) programs_free(&cache[i]);
    free(cache); free(live); free(states); free(b.events); free(b.voices); free(b.zones); free(b.zone_sources);
    return result;
}

int afx_mlt_compile_sequence(const uint8_t *smsb, uint32_t bytes, uint32_t number,
                             const afx_mlt_unit_t *banks, uint32_t bank_count,
                             afx_c_output_t *out, afx_mlt_report_t *report) {
    parser_t parser = {0};
    message_t *unrolled = NULL;
    afx_mlt_report_t r = {.failure = "no such sequence"};
    int result = -1;
    if (out) *out = (afx_c_output_t){0};
    int count = afx_mlt_sequence_count(smsb, bytes);
    if (!out || count < 0 || number >= (uint32_t)count) goto done;
    uint32_t at = afx_read32(smsb + SMSB_HEADER + 4u * number);
    if (!within(at, SMSD_HEADER, bytes) || memcmp(smsb + at, "SMSD", 4)) goto done;
    r.failure = "malformed events";
    timing_t timing = {.tpqn = afx_read32(smsb + at + SMSD_TPQN), .tempo = afx_read32(smsb + at + SMSD_TEMPO)};
    if (!timing.tpqn || !timing.tempo || timing.tempo > UINT16_MAX || parse(&parser, smsb + at, bytes - at)) goto done;
    timing.messages = parser.messages; timing.count = parser.count;
    r.ignored = parser.ignored;
    loop_clock_t plain = {.timing = timing};
    uint32_t length = parser.loop_to_step - parser.loop_from_step;
    if (parser.marks < 2 || !length || length > (UINT32_MAX - parser.loop_to_step) / PASSES_MOST) {
        /* no loop: marks that make none are ignored */
        r.ignored += parser.marks;
        result = compile(parser.messages, parser.count, 0, 0, &plain, banks, bank_count, out, &r);
    } else if (parser.loop_count) {
        /* a loop that plays so many times more, as many copies of it */
        uint32_t body = parser.loop_to - parser.loop_from, total = parser.count;
        r.failure = "a bank, a split or memory failed";
        if (body > (MESSAGES_MOST - total) / parser.loop_count) goto done;
        total += body * parser.loop_count;
        unrolled = malloc((total ? total : 1u) * sizeof(*unrolled));
        if (!unrolled) goto done;
        uint32_t n = 0;
        for (uint32_t i = 0; i < parser.loop_to; ++i) unrolled[n++] = parser.messages[i];
        for (uint32_t again = 1; again <= parser.loop_count; ++again)
            for (uint32_t i = parser.loop_from; i < parser.loop_to; ++i) {
                unrolled[n] = parser.messages[i];
                unrolled[n++].step += again * length;
            }
        for (uint32_t i = parser.loop_to; i < parser.count; ++i) {
            unrolled[n] = parser.messages[i];
            unrolled[n++].step += parser.loop_count * length;
        }
        plain.timing.messages = unrolled; plain.timing.count = total;
        result = compile(unrolled, total, 0, 0, &plain, banks, bank_count, out, &r);
    } else {
        /* a loop that plays forever: a song, or where its passes don't
         * settle, a flow that plays it once */
        loop_clock_t clock;
        clock_loop(&clock, &timing, &parser);
        result = clock.first_ticks && clock.later_ticks
                     ? compile(parser.messages, parser.count, parser.loop_from, parser.loop_to, &clock, banks,
                               bank_count, out, &r)
                     : 2;
        if (result == 2) {
            r = (afx_mlt_report_t){.ignored = parser.ignored + parser.marks};
            result = compile(parser.messages, parser.count, 0, 0, &plain, banks, bank_count, out, &r);
        }
    }
done:
    if (report) *report = r;
    free(parser.messages); free(unrolled);
    return result;
}
