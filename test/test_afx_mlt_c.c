/* afx_mlt_c on an MLT built here: a program bank of four programs and two
 * velocity curves, a sequence bank of nine sequences, four of them with
 * loops, and a second program bank, without curves. */
#include "afx_mlt_c.h"

#include <aicaflow/codec.h>

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    BANK_BYTES = 0x500, SPLIT_A = 0x100, SPLIT_B = 0x130, SPLIT_NOISE = 0x160, SPLIT_C = 0x190, SPLIT_D = 0x1c0,
    SAMPLE_A = 0x200, SAMPLE_B = 0x300, CURVES = 0x400
};

static uint8_t bank[BANK_BYTES], bank5[BANK_BYTES];
enum { SEQUENCES = 9 };
static uint8_t sequences[0x240];
static uint8_t mlt[0x20 + 2 * 0x20 + BANK_BYTES + sizeof(sequences)];

static void split(uint32_t at, uint16_t control, uint16_t sample, uint16_t loop_start, uint16_t loop_end,
                  uint8_t key_high, uint16_t mix) {
    uint8_t *r = bank + at;
    afx_write16(r + 2 * AFX_FIELD_CONTROL, control);
    afx_write16(r + 2 * AFX_FIELD_SAMPLE_LOW, sample);
    afx_write16(r + 2 * AFX_FIELD_LOOP_START, loop_start);
    afx_write16(r + 2 * AFX_FIELD_LOOP_END, loop_end);
    afx_write16(r + 2 * AFX_FIELD_ENV_AD, 0x001f);
    /* a release rate of 16, without key scaling */
    afx_write16(r + 2 * AFX_FIELD_ENV_DR, 15u << 10 | 16u);
    afx_write16(r + 2 * AFX_FIELD_DSP_SEND, 0x0040);
    afx_write16(r + 2 * AFX_FIELD_DIRECT, 0x0f00);
    afx_write16(r + 2 * AFX_FIELD_MIX, mix);
    afx_write16(r + 2 * AFX_FIELD_FILTER_LEVEL0, 0x1ff8);
    r[0x24] = 0; r[0x25] = key_high; r[0x26] = 60;
}

static void layer(uint32_t at, uint32_t splits) {
    afx_write32(bank + at, 1); afx_write32(bank + at + 4, splits);
}

static void build(void) {
    memcpy(bank, "SMPB", 4); afx_write32(bank + 4, 2); afx_write32(bank + 8, BANK_BYTES);
    afx_write32(bank + 0x10, 0x30); afx_write32(bank + 0x14, 4);
    afx_write32(bank + 0x18, CURVES); afx_write32(bank + 0x1c, 2);
    afx_write32(bank + 0x30, 0x40); afx_write32(bank + 0x34, 0x60);
    afx_write32(bank + 0x38, 0x50); afx_write32(bank + 0x3c, 0x70);
    /* program 0: split A; program 1: A, then B below key 60, then noise;
     * program 2: C; program 3: D */
    afx_write32(bank + 0x40, 0x80);
    afx_write32(bank + 0x60, 0x90); afx_write32(bank + 0x64, 0xa0); afx_write32(bank + 0x68, 0xb0);
    afx_write32(bank + 0x50, 0xc0); afx_write32(bank + 0x70, 0xd0);
    layer(0x80, SPLIT_A); layer(0x90, SPLIT_A); layer(0xa0, SPLIT_B); layer(0xb0, SPLIT_NOISE);
    layer(0xc0, SPLIT_C); layer(0xd0, SPLIT_D);
    /* curve 0 the identity, as in Sonic Adventure 2's banks; curve 1 halves */
    for (uint32_t x = 0; x < 128; ++x) { bank[CURVES + x] = (uint8_t)x; bank[CURVES + 128 + x] = (uint8_t)(x / 2); }
    split(SPLIT_A, 0x0000, SAMPLE_A, 0, 99, 127, 0x0020);
    split(SPLIT_B, 0x0200, SAMPLE_B, 10, 49, 59, 0x1020);
    /* B's own pan: 5 steps right, which the driver reads as a MIDI pan of 110;
     * its direct level 8 and its send of 7 to mixer input 3, which the
     * driver's table plays at 10 */
    afx_write16(bank + SPLIT_B + 2 * AFX_FIELD_DIRECT, 0x0805);
    afx_write16(bank + SPLIT_B + 2 * AFX_FIELD_DSP_SEND, 0x0073);
    split(SPLIT_NOISE, 0x0400, SAMPLE_A, 0, 99, 127, 0x0020);
    /* C: B's looping sample at a total level of 20; D: A's by curve 1 */
    split(SPLIT_C, 0x0200, SAMPLE_B, 10, 49, 127, 0x1420);
    split(SPLIT_D, 0x0000, SAMPLE_A, 0, 99, 127, 0x0020);
    bank[SPLIT_D + 0x2a] = 1;
    for (uint32_t i = 0; i < 150; ++i) afx_write16(bank + SAMPLE_A + 2 * i, (uint16_t)(i * 300));

    static const uint8_t first[] = {
        0xb0, 0x20, 0x04, 0x00,             /* channel 0: bank 4 */
        0xc0, 0x00, 0x00,                   /* program 0 */
        0xb0, 0x07, 0x7f, 0x00,             /* full volume */
        0x00, 0x3c, 0x7f, 0x10, 0x20,       /* step 0: key 60, gate 16, step 32 */
        0xe0, 0x7f, 0x00,                   /* step 32: bend up all the way */
        0xb1, 0x20, 0x04, 0x00,             /* channel 1: bank 4, program 1 */
        0xc1, 0x01, 0x00,
        0xb1, 0x0a, 0x28, 0x00,             /* pan 40 */
        0x11, 0x30, 0x40, 0x05, 0x00, 0x10, /* step 32: key 48, two-byte step 16 */
        0x8c,                               /* the next step 0x100 longer */
        0x00, 0x3c, 0x40, 0x01, 0x00,       /* step 48: key 60 again */
        0x81, 0x00, 0x60, 0x01,             /* step 304: one event at 0x60 */
        0xb2, 0x20, 0x05, 0x00,             /* channel 2: bank 5, which isn't there */
        0x02, 0x3c, 0x7f, 0x01, 0x00,
        0x84, 0x01, 0xf4, 0x00,             /* the same tempo again */
        0x83};
    static const uint8_t referenced[] = {0x00, 0x3e, 0x64, 0x02, 0x04};
    /* a lone loop mark, which makes no loop */
    static const uint8_t quiet[] = {0xb0, 0x07, 0x64, 0x00, 0x82, 0x00, 0x00, 0x83};
    static const uint8_t broken[] = {0x90, 0x3c, 0x7f, 0x83};
    /* a loop that plays forever, after a note of bank 5: in it, program 1's
     * key 48 sounds B's looping sample on past each pass's end, until the
     * next pass's keys it off */
    static const uint8_t looping[] = {
        0xb2, 0x20, 0x05, 0x00,             /* channel 2: bank 5 */
        0x02, 0x3c, 0x7f, 0x08, 0x10,       /* step 0: key 60, gate 8, step 16 */
        0xb0, 0x20, 0x04, 0x00,             /* channel 0: bank 4, program 1 */
        0xc0, 0x01, 0x00,
        0x82, 0x00, 0x00,                   /* step 16: the loop, forever */
        0x00, 0x30, 0x7f, 0x64, 0x40,       /* key 48, gate 100, step 64 */
        0x82, 0x00, 0x00,                   /* step 80: back to step 16 */
        0x00, 0x3e, 0x7f, 0x08, 0x00,       /* never played */
        0x83};
    /* a note, then a loop with nothing in it, which keeps the port playing
     * until the game stops it. The note's key-off comes as the loop starts,
     * after its sample has ended */
    static const uint8_t held[] = {
        0xb0, 0x20, 0x04, 0x00,
        0x00, 0x3c, 0x7f, 0x40, 0x40,       /* key 60, gate 64, step 64 */
        0x82, 0x00, 0x10,                   /* step 64: the loop, step 16 */
        0x82, 0x00, 0x00,                   /* step 80: back */
        0x83};
    /* a loop that plays twice more, then goes on */
    static const uint8_t twice[] = {
        0xb0, 0x20, 0x04, 0x00,
        0x82, 0x02, 0x00,                   /* step 0: the loop, twice more */
        0x00, 0x3c, 0x7f, 0x08, 0x10,       /* key 60, gate 8, step 16 */
        0x82, 0x00, 0x00,                   /* step 16: back */
        0x00, 0x3e, 0x7f, 0x08, 0x10,       /* then key 62 */
        0x83};
    /* as Sonic Adventure 2's: the pedal down, a note, then a loop with
     * nothing in it. The note sounds on until the game stops it */
    static const uint8_t pedal[] = {
        0xb0, 0x20, 0x04, 0x00,
        0xc0, 0x01, 0x00,                   /* program 1 */
        0xb0, 0x40, 0x7f, 0x00,             /* the pedal down */
        0x00, 0x30, 0x7f, 0x40, 0x40,       /* key 48, gate 64, step 64 */
        0x82, 0x00, 0x10,                   /* step 64: the loop, step 16 */
        0x82, 0x00, 0x00,                   /* step 80: back */
        0x83};
    /* the pedal, up and down, and the controls that meet it */
    static const uint8_t pedalled[] = {
        0xb0, 0x20, 0x04, 0x00,
        0xc0, 0x01, 0x00,                   /* program 1 */
        0xb0, 0x40, 0x7f, 0x00,             /* step 0: the pedal down */
        0x00, 0x30, 0x7f, 0x08, 0x10,       /* key 48, gate 8, step 16: held */
        0xb0, 0x40, 0x3f, 0x00,             /* step 16: up, as a value without 0x40 is */
        0x00, 0x32, 0x7f, 0x20, 0x08,       /* key 50, gate 32, step 8 */
        0xb0, 0x40, 0x40, 0x08,             /* step 24: down, holding key 50 */
        0xb0, 0x7b, 0x00, 0x08,             /* step 32: all notes off, which the pedal holds */
        0xb0, 0x78, 0x00, 0x00,             /* step 40: all sound off, which it doesn't */
        0x00, 0x34, 0x7f, 0x04, 0x08,       /* key 52, gate 4, step 8: held */
        0xb0, 0x79, 0x00, 0x00,             /* step 48: reset, the pedal up for the notes to come */
        0x00, 0x35, 0x7f, 0x08, 0x10,       /* key 53, gate 8, step 16 */
        0xb0, 0x07, 0x7f, 0x00,             /* step 64: the sequence's last event */
        0x83};
    /* levels: C's total level, volume, expression and the reset, then A and D */
    static const uint8_t levels[] = {
        0xb0, 0x20, 0x04, 0x00,             /* channel 0: bank 4, program 2, full volume */
        0xc0, 0x02, 0x00,
        0xb0, 0x07, 0x7f, 0x00,
        0x00, 0x3c, 0x7f, 0x20, 0x08,       /* step 0: key 60, gate 32, step 8 */
        0xb0, 0x07, 0x64, 0x08,             /* step 8: volume 100 */
        0xb0, 0x0b, 0x40, 0x00,             /* step 16: expression 64 */
        0xb1, 0x20, 0x04, 0x00,             /* channel 1: bank 4, program 0, volume 100 */
        0xc1, 0x00, 0x00,
        0xb1, 0x07, 0x64, 0x00,
        0x01, 0x3c, 0x7f, 0x08, 0x00,       /* key 60 */
        0xb2, 0x20, 0x04, 0x00,             /* channel 2: bank 4, program 3, full volume */
        0xc2, 0x03, 0x00,
        0xb2, 0x07, 0x7f, 0x00,
        0x02, 0x3c, 0x7f, 0x08, 0x08,       /* key 60, step 8 */
        0xb0, 0x79, 0x00, 0x08,             /* step 24: reset, expression back to 127 */
        0x83};
    memcpy(sequences, "SMSB", 4); afx_write32(sequences + 4, 2); afx_write32(sequences + 8, sizeof(sequences));
    afx_write32(sequences + 0x0c, SEQUENCES);
    uint32_t at[SEQUENCES] = {0x34, 0xa0, 0xc0, 0xe0, 0x120, 0x140, 0x170, 0x1a0, 0x1f0};
    const uint8_t *events[SEQUENCES] = {first, quiet, broken, looping, held, twice, pedal, pedalled, levels};
    uint32_t sizes[SEQUENCES] = {sizeof(first), sizeof(quiet), sizeof(broken), sizeof(looping), sizeof(held),
                                 sizeof(twice), sizeof(pedal), sizeof(pedalled), sizeof(levels)};
    for (uint32_t i = 0; i < SEQUENCES; ++i) {
        assert(at[i] + 12 + sizes[i] <= (i + 1 < SEQUENCES ? at[i + 1] : sizeof(sequences)));
        afx_write32(sequences + 0x10 + 4 * i, at[i]);
        memcpy(sequences + at[i], "SMSD", 4); afx_write32(sequences + at[i] + 4, 136);
        afx_write32(sequences + at[i] + 8, 500);
        memcpy(sequences + at[i] + 12, events[i], sizes[i]);
    }
    assert(12 + sizeof(first) <= 0x60 && at[0] + 0x60 + 5 <= at[1]);
    memcpy(sequences + at[0] + 0x60, referenced, sizeof(referenced));

    memcpy(mlt, "SMLT", 4); afx_write32(mlt + 4, 2); afx_write32(mlt + 8, 2);
    const char *types[2] = {"SMPB", "SMSB"};
    uint32_t offsets[2] = {0x60, 0x60 + BANK_BYTES}, bytes[2] = {BANK_BYTES, sizeof(sequences)};
    for (uint32_t i = 0; i < 2; ++i) {
        uint8_t *record = mlt + 0x20 + 0x20 * i;
        memcpy(record, types[i], 4); record[4] = 4;
        afx_write32(record + 0x10, offsets[i]); afx_write32(record + 0x14, bytes[i]);
    }
    memcpy(mlt + offsets[0], bank, BANK_BYTES);
    memcpy(mlt + offsets[1], sequences, sizeof(sequences));
    /* bank 5: the same programs over other samples, without curves */
    memcpy(bank5, bank, BANK_BYTES);
    afx_write32(bank5 + 0x1c, 0);
    for (uint32_t i = 0; i < 150; ++i) afx_write16(bank5 + SAMPLE_A + 2 * i, (uint16_t)(i * 200));
}

typedef struct { uint32_t tick; afx_event_t event; uint16_t values[AFX_FIELD_COUNT]; } played_t;

/* the flow's NOTE, PATCH and KEYOFF events, with their ticks */
static uint32_t decode(const uint8_t *afx, uint32_t bytes, played_t *out, uint32_t room, afx_file_header_t *header) {
    assert(afx_file_validate(afx, bytes, header) == AFX_OK);
    const uint8_t *stream = afx + header->image_offset + header->stream_offset;
    uint32_t at = 0, tick = 0, count = 0;
    for (;;) {
        afx_event_t e;
        assert(afx_decode_event(stream + at, header->stream_size - at, &e) == AFX_OK);
        at += e.bytes;
        if (e.opcode == AFX_OP_END) return count;
        if (e.opcode == AFX_OP_WAIT8 || e.opcode == AFX_OP_WAIT16 || e.opcode == AFX_OP_WAIT32) { tick += e.wait; continue; }
        assert(count < room);
        out[count] = (played_t){.tick = tick, .event = e};
        for (uint32_t f = 0, v = 0; f < AFX_FIELD_COUNT; ++f)
            if (e.mask & (1u << f)) out[count].values[f] = afx_read16(e.values + 2 * v++);
        ++count;
    }
}

/* a song's section: its events up to its NEXT, with their ticks */
static uint32_t decode_section(const uint8_t *afm, uint32_t index, played_t *out, uint32_t room, uint32_t *body_ticks) {
    afx_song_header_t header;
    afx_song_image_header_t image_header;
    assert(afx_song_validate_layout(afm, afx_read32(afm + 8), &header, &image_header) == AFX_OK);
    const uint8_t *image = afm + header.image_offset;
    afx_song_section_t section = afx_song_section(image, &image_header, index);
    const uint8_t *stream = image + section.stream_offset;
    uint32_t at = 0, tick = 0, count = 0;
    *body_ticks = section.body_ticks;
    for (;;) {
        afx_event_t e;
        assert(afx_decode_event(stream + at, section.stream_size - at, &e) == AFX_OK);
        at += e.bytes;
        if (e.opcode == AFX_OP_NEXT) {
            assert(e.join == AFX_JOIN_CONTINUE && tick == section.body_ticks);
            return count;
        }
        assert(e.opcode != AFX_OP_END);
        if (e.opcode == AFX_OP_WAIT8 || e.opcode == AFX_OP_WAIT16 || e.opcode == AFX_OP_WAIT32) {
            tick += e.wait;
            continue;
        }
        assert(count < room);
        out[count] = (played_t){.tick = tick, .event = e};
        ++count;
    }
}

static uint32_t count_of(const played_t *played, uint32_t count, uint8_t opcode) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < count; ++i) n += played[i].event.opcode == opcode;
    return n;
}

static const played_t *find(const played_t *played, uint32_t count, uint8_t opcode, uint32_t tick, uint32_t which) {
    for (uint32_t i = 0; i < count; ++i)
        if (played[i].event.opcode == opcode && played[i].tick == tick && !which--) return &played[i];
    return NULL;
}

/* the tick of note's key-off, or UINT32_MAX where its channel has none
 * before its next note */
static uint32_t keyoff_tick(const played_t *played, uint32_t count, const played_t *note) {
    for (const played_t *p = note + 1; p < played + count; ++p) {
        if (p->event.channel != note->event.channel) continue;
        if (p->event.opcode == AFX_OP_KEYOFF) return p->tick;
        if (p->event.opcode == AFX_OP_NOTE) break;
    }
    return UINT32_MAX;
}

int main(void) {
    build();
    afx_mlt_unit_t units[4];
    assert(afx_mlt_units(mlt, sizeof(mlt), units, 4) == 2);
    assert(!strcmp(units[0].type, "SMPB") && units[0].bank == 4 && units[0].bytes == BANK_BYTES);
    assert(!strcmp(units[1].type, "SMSB") && units[1].data == mlt + 0x60 + BANK_BYTES);
    assert(afx_mlt_units(mlt, 0x30, units, 4) < 0);
    assert(afx_mlt_sequence_count(units[1].data, units[1].bytes) == SEQUENCES);

    afx_c_output_t out;
    afx_mlt_report_t report;
    assert(afx_mlt_compile_sequence(units[1].data, units[1].bytes, 0, units, 1, &out, &report) == 0);
    /* notes at 0, 32, 48 and 304, one of bank 5; program 1's note starts A
     * and B and meets the noise split */
    assert(report.bank_count == 1 && report.banks[0] == 4 && report.bank_indexes[0] == 0);
    assert(report.notes == 4 && report.unplayed == 1 && report.voices == 5 && report.noise == 1);
    assert(report.steals == 0 && report.failure == NULL);

    /* the bank as it is, and the flow bound to it */
    assert(out.afb_bytes == 32u + BANK_BYTES && !memcmp(out.afb + 32, bank, BANK_BYTES));
    assert(afx_read32(out.afx + 40) == afx_read32(out.afb + 8) && afx_read32(out.afx + 44) == afx_read32(out.afb + 12));

    played_t played[64];
    afx_file_header_t header;
    uint32_t count = decode(out.afx, out.afx_bytes, played, 64, &header);
    assert(header.setup_count == 2 && header.tick_rate_num == 1000 && header.tick_rate_den == 1);
    /* one lane: every channel on lane 0, between the setups and the stream */
    assert((header.flags & AFX_FLAG_LANES) && header.required_channels == report.channels);
    assert(header.stream_offset == 2u * AFX_SETUP_BYTES + ((report.channels + 3u) & ~3u));
    for (uint32_t c = 0; c < header.required_channels; ++c)
        assert(out.afx[header.image_offset + 2u * AFX_SETUP_BYTES + c] == 0);
    /* each split's registers as a setup, its sample where it lies in the bank;
     * its send and direct levels through the driver's table: A's send of 4
     * plays at 6 and its direct level of 15 at 15, B's 7 and 8 at 10 */
    const uint8_t *setups = out.afx + header.image_offset, *relocations = out.afx + header.relocations_offset;
    uint32_t offsets[2] = {SPLIT_A, SPLIT_B}, samples[2] = {SAMPLE_A, SAMPLE_B}, sample_bytes[2] = {200, 100};
    const uint16_t sends[2] = {0x0060, 0x00a3}, directs[2] = {0x0f00, 0x0a05};
    for (uint32_t s = 0; s < 2; ++s) {
        const uint8_t *setup = setups + s * AFX_SETUP_BYTES;
        for (uint32_t f = AFX_FIELD_LOOP_START; f < AFX_FIELD_COUNT; ++f)
            assert(afx_read16(setup + 2 * f) == (f == AFX_FIELD_DSP_SEND ? sends[s] : f == AFX_FIELD_DIRECT ? directs[s] :
                                                 afx_read16(bank + offsets[s] + 2 * f)));
        assert((afx_read16(setup) & 0x0200) == (afx_read16(bank + offsets[s]) & 0x0200));
        assert(afx_read32(relocations + 12 * s + 4) == samples[s] && afx_read32(relocations + 12 * s + 8) == sample_bytes[s]);
    }

    /* step 0: key 60 at its split's pitch, full level, in the middle. A
     * level is the driver's: velocity v by the split's curve, volume and
     * expression ve = ((cc7 + 1) * (cc11 + 1) - 1) >> 7 and the split's total
     * level tl make ((v + 1) * (ve + 1) * (256 - tl) - 1) >> 14, 255 here,
     * which the driver's table plays at a total level of 0 */
    const played_t *note = find(played, count, AFX_OP_NOTE, 0, 0);
    assert(note && note->event.setup == 0);
    assert(note->values[AFX_FIELD_PITCH] == 0 && note->values[AFX_FIELD_MIX] == 0x0020 &&
           note->values[AFX_FIELD_DIRECT] == 0x0f00);
    /* its gate of 16 steps, 500 * 136 / 65536 ms each */
    const played_t *keyoff = find(played, count, AFX_OP_KEYOFF, 17, 0);
    assert(keyoff && keyoff->event.channel == note->event.channel);
    /* step 32: the bend reaches the voice in its release: 196 cents up */
    const played_t *bend = find(played, count, AFX_OP_PATCH, 33, 0);
    assert(bend && bend->event.mask == 1u << AFX_FIELD_PITCH && bend->event.channel == note->event.channel);
    assert(bend->values[AFX_FIELD_PITCH] >= 120 && bend->values[AFX_FIELD_PITCH] <= 124);
    /* and program 1's note: A and B on two more channels, an octave down */
    const played_t *a = find(played, count, AFX_OP_NOTE, 33, 0), *b = find(played, count, AFX_OP_NOTE, 33, 1);
    assert(a && b && a->event.setup == 0 && b->event.setup == 1);
    assert(a->event.channel != note->event.channel && b->event.channel != a->event.channel);
    assert(a->values[AFX_FIELD_PITCH] == (uint16_t)(15u << 11));
    /* velocity 64 at the volume of 100: A makes 102, which plays at 61, and
     * B, with its total level of 16, 96, which plays at 65 */
    assert(a->values[AFX_FIELD_MIX] == 0x3d20 && b->values[AFX_FIELD_MIX] == 0x4120);
    /* at the channel's pan of 40: A a step left, and B's 110 moved to 86, a
     * step right, at B's direct level of 8 as the driver plays it, 10 */
    assert(a->values[AFX_FIELD_DIRECT] == 0x0f11 && b->values[AFX_FIELD_DIRECT] == 0x0a01);
    assert(!(b->event.mask & (1u << AFX_FIELD_DSP_SEND)) || b->values[AFX_FIELD_DSP_SEND] == 0x00a3);
    /* step 48 and the referenced note at 304 */
    assert(find(played, count, AFX_OP_NOTE, 50, 0) && find(played, count, AFX_OP_NOTE, 315, 0));
    assert(!find(played, count, AFX_OP_NOTE, 315, 1));
    afx_c_output_free(&out);

    /* a sequence of no note makes no flow; an unknown event, none either */
    assert(afx_mlt_compile_sequence(units[1].data, units[1].bytes, 1, units, 1, &out, &report) == 1);
    assert(report.notes == 0 && report.ignored == 1 && !out.afx);
    assert(afx_mlt_compile_sequence(units[1].data, units[1].bytes, 2, units, 1, &out, &report) < 0);
    assert(afx_mlt_compile_sequence(units[1].data, units[1].bytes, SEQUENCES, units, 1, &out, &report) < 0);
    /* without its bank, nothing plays */
    assert(afx_mlt_compile_sequence(units[1].data, units[1].bytes, 0, units + 1, 1, &out, &report) == 1);
    assert(report.unplayed == 5);

    /* with bank 5 too, channel 2's note plays from it: the flow's slot 1 */
    afx_mlt_unit_t banks[2] = {units[0], {.type = "SMPB", .bank = 5, .data = bank5, .bytes = BANK_BYTES}};
    assert(afx_mlt_compile_sequence(units[1].data, units[1].bytes, 0, banks, 2, &out, &report) == 0);
    assert(report.bank_count == 2 && report.banks[0] == 4 && report.banks[1] == 5 && report.bank_indexes[1] == 1);
    assert(report.notes == 5 && report.unplayed == 0 && report.voices == 6);
    assert(out.afb_bytes == 32u + BANK_BYTES && !memcmp(out.afb + 32, bank, BANK_BYTES));
    count = decode(out.afx, out.afx_bytes, played, 64, &header);
    assert((header.flags & AFX_FLAG_BANKS) && header.setup_count == 3);
    uint8_t *afb5 = NULL;
    uint32_t afb5_bytes = 0;
    const afx_c_payload_t payload5 = {bank5, BANK_BYTES};
    assert(afx_c_payload_bank(&payload5, &afb5, &afb5_bytes) == 0 && afb5_bytes == 32u + BANK_BYTES);
    assert(afx_read32(out.afx + header.banks_offset) == 1 &&
           afx_read32(out.afx + header.banks_offset + 4) == afx_read32(afb5 + 8) &&
           afx_read32(out.afx + header.banks_offset + 8) == afx_read32(afb5 + 12));
    free(afb5);
    relocations = out.afx + header.relocations_offset;
    assert(afx_read32(relocations + 12 * 2 + 4) == (1u << AFX_BANK_SLOT_SHIFT | SAMPLE_A));
    /* after the referenced note's 4 steps */
    const played_t *fifth = NULL;
    for (uint32_t i = 0; i < count; ++i)
        if (played[i].event.opcode == AFX_OP_NOTE && played[i].event.setup == 2) fifth = &played[i];
    assert(fifth && fifth->tick == 320);
    /* bank 5 has no curves: the velocity is its own level, as curve 0's is,
     * and the volume of 100 makes 201, which plays at 17 */
    assert(fifth->values[AFX_FIELD_MIX] == 0x1120);
    afx_c_output_free(&out);

    /* Loops. A step is 500 * 136 / 65536 ms, about 1.04: each pass of 64
     * steps lasts 66 ms, of 16 steps 17 ms. */
    afx_song_header_t song;
    afx_song_image_header_t image;
    uint32_t body = 0;
    /* forever, with a note: a song of two sections, bound to both banks, that
     * plays on into the passes it repeats, each 66 ms from 17 ms on */
    assert(afx_mlt_compile_sequence(units[1].data, units[1].bytes, 3, banks, 2, &out, &report) == 0);
    assert(out.afm && !out.afx && report.bank_count == 2);
    assert(afx_song_validate(out.afm, out.afm_bytes, &song) == AFX_OK);
    assert(afx_song_validate_layout(out.afm, out.afm_bytes, &song, &image) == AFX_OK);
    assert((song.flags & AFX_FLAG_LANES) && (song.flags & AFX_FLAG_BANKS) && song.voices == 0);
    assert(afx_read32(out.afm + song.banks_offset) == 1);
    assert(image.section_count == 2 && image.order_count == 2 && image.loop_index == 1);
    assert(report.loop_start_ms >= 17 && (report.loop_start_ms - 17) % 66 == 0);
    assert(report.loop_ms && report.loop_ms % 66 == 0 && report.duration_ms == report.loop_start_ms + report.loop_ms);
    count = decode_section(out.afm, 0, played, 64, &body);
    assert(body == report.loop_start_ms && find(played, count, AFX_OP_NOTE, 0, 0));
    count = decode_section(out.afm, 1, played, 64, &body);
    assert(body == report.loop_ms);
    /* each pass: A and B for key 48, B's from the pass before keyed off as
     * the key comes again; the repeat starts as the first pass after it does */
    uint32_t passes = report.loop_ms / 66;
    assert(count_of(played, count, AFX_OP_NOTE) == 2 * passes);
    for (uint32_t pass = 0; pass < passes; ++pass)
        assert(find(played, count, AFX_OP_NOTE, pass * 66, 0) && find(played, count, AFX_OP_KEYOFF, pass * 66, 0));
    /* the key-off at its start is of a voice that started before it */
    const played_t *first_keyoff = find(played, count, AFX_OP_KEYOFF, 0, 0);
    for (uint32_t i = 0; i < count && played[i].tick == 0; ++i)
        assert(played[i].event.opcode != AFX_OP_NOTE || played[i].event.channel != first_keyoff->event.channel ||
               &played[i] > first_keyoff);
    afx_c_output_free(&out);

    /* a note, then the loop with nothing in it, from 66 ms: the note and its
     * key-off, then 17 ms of nothing, again and again. Its one-shot sample of
     * 2 ms holds the channel 50 ms more, to 52 ms, and the key-off comes at
     * 66 ms, as the first pass starts: the passes repeat from the second */
    assert(afx_mlt_compile_sequence(units[1].data, units[1].bytes, 4, units, 1, &out, &report) == 0);
    assert(out.afm && afx_song_validate(out.afm, out.afm_bytes, &song) == AFX_OK && !(song.flags & AFX_FLAG_BANKS));
    assert(report.loop_start_ms == 83 && report.loop_ms == 17 && report.duration_ms == 100 && report.notes == 1);
    count = decode_section(out.afm, 0, played, 64, &body);
    assert(body == 83 && count == 2 && find(played, count, AFX_OP_NOTE, 0, 0) &&
           find(played, count, AFX_OP_KEYOFF, 66, 0));
    assert(decode_section(out.afm, 1, played, 64, &body) == 0 && body == 17);
    afx_c_output_free(&out);

    /* twice more: a flow of key 60 at steps 0, 16 and 32, then key 62 */
    assert(afx_mlt_compile_sequence(units[1].data, units[1].bytes, 5, units, 1, &out, &report) == 0);
    assert(out.afx && !out.afm && report.loop_ms == 0 && report.notes == 4 && report.ignored == 0);
    count = decode(out.afx, out.afx_bytes, played, 64, &header);
    assert(count_of(played, count, AFX_OP_NOTE) == 4);
    assert(find(played, count, AFX_OP_NOTE, 0, 0) && find(played, count, AFX_OP_NOTE, 17, 0) &&
           find(played, count, AFX_OP_NOTE, 33, 0) && find(played, count, AFX_OP_NOTE, 50, 0));
    /* key 62 after the copies */
    assert(find(played, count, AFX_OP_NOTE, 50, 0)->values[AFX_FIELD_PITCH] !=
           find(played, count, AFX_OP_NOTE, 0, 0)->values[AFX_FIELD_PITCH]);
    afx_c_output_free(&out);

    /* the pedal down: key 48's A and B sound on through the loop with
     * nothing in it, without a key-off, and the passes repeat from the
     * first, at 66 ms */
    assert(afx_mlt_compile_sequence(units[1].data, units[1].bytes, 6, units, 1, &out, &report) == 0);
    assert(out.afm && report.ignored == 0 && report.voices == 2);
    assert(report.loop_start_ms == 66 && report.loop_ms == 17 && report.duration_ms == 83);
    count = decode_section(out.afm, 0, played, 64, &body);
    assert(body == 66 && count == 2 && count_of(played, count, AFX_OP_NOTE) == 2);
    assert(decode_section(out.afm, 1, played, 64, &body) == 0 && body == 17);
    afx_c_output_free(&out);

    /* the pedal, up and down: B's voice of each key keys off as the pedal
     * comes up at 17 ms; all notes off leaves key 50 held, all sound off
     * at 42 ms cuts it; key 52, held from 42 ms, stays held past the reset
     * and keys off as the sequence ends, at 66 ms; key 53 comes after the
     * reset, which lets it key off at its gate's end */
    assert(afx_mlt_compile_sequence(units[1].data, units[1].bytes, 7, units, 1, &out, &report) == 0);
    assert(out.afx && report.ignored == 0 && report.notes == 4 && report.voices == 8 && report.steals == 0);
    count = decode(out.afx, out.afx_bytes, played, 64, &header);
    static const uint32_t starts[4] = {0, 17, 42, 50}, keyoffs[4] = {17, 42, 66, 58};
    for (uint32_t n = 0; n < 4; ++n) {
        const played_t *voice_b = find(played, count, AFX_OP_NOTE, starts[n], 1);
        assert(voice_b && voice_b->event.setup == 1 && keyoff_tick(played, count, voice_b) == keyoffs[n]);
    }
    afx_c_output_free(&out);

    /* levels: C's total level of 20 at full velocity and volume makes 235,
     * which plays at 7; volume 100 makes 186, at 22; expression 64 then
     * makes ve 51 and 95, at 66; the reset brings back 186. A at volume 100
     * makes 201, at 17, and D's velocity by curve 1, 63, makes 127, at 48 */
    assert(afx_mlt_compile_sequence(units[1].data, units[1].bytes, 8, units, 1, &out, &report) == 0);
    assert(out.afx && report.notes == 3 && report.voices == 3 && report.ignored == 0);
    count = decode(out.afx, out.afx_bytes, played, 64, &header);
    const played_t *c = find(played, count, AFX_OP_NOTE, 0, 0), *a_note = find(played, count, AFX_OP_NOTE, 17, 0),
                   *d = find(played, count, AFX_OP_NOTE, 17, 1);
    assert(c && a_note && d && c->values[AFX_FIELD_MIX] == 0x0720);
    assert(a_note->values[AFX_FIELD_MIX] == 0x1120 && d->values[AFX_FIELD_MIX] == 0x3020);
    static const uint16_t patched[3] = {0x1620, 0x4220, 0x1620};
    uint32_t patches = 0;
    for (uint32_t i = 0; i < count; ++i) {
        if (played[i].event.opcode != AFX_OP_PATCH || !(played[i].event.mask & (1u << AFX_FIELD_MIX))) continue;
        assert(patches < 3 && played[i].event.channel == c->event.channel &&
               played[i].values[AFX_FIELD_MIX] == patched[patches]);
        ++patches;
    }
    assert(patches == 3);
    afx_c_output_free(&out);
    puts("afx_mlt_c: passed");
    return 0;
}
