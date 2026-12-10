/* afx_mlt_c on an MLT built here: a program bank of two programs and a
 * sequence bank of three sequences, and a second program bank. */
#include "afx_mlt_c.h"

#include <aicaflow/codec.h>

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { BANK_BYTES = 0x400, SPLIT_A = 0x100, SPLIT_B = 0x130, SPLIT_NOISE = 0x160, SAMPLE_A = 0x200, SAMPLE_B = 0x300 };

static uint8_t bank[BANK_BYTES], bank5[BANK_BYTES];
static uint8_t sequences[0x100];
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
    afx_write32(bank + 0x10, 0x30); afx_write32(bank + 0x14, 2);
    afx_write32(bank + 0x30, 0x40); afx_write32(bank + 0x34, 0x60);
    /* program 0: split A; program 1: A, then B below key 60, then noise */
    afx_write32(bank + 0x40, 0x80);
    afx_write32(bank + 0x60, 0x90); afx_write32(bank + 0x64, 0xa0); afx_write32(bank + 0x68, 0xb0);
    layer(0x80, SPLIT_A); layer(0x90, SPLIT_A); layer(0xa0, SPLIT_B); layer(0xb0, SPLIT_NOISE);
    split(SPLIT_A, 0x0000, SAMPLE_A, 0, 99, 127, 0x0020);
    split(SPLIT_B, 0x0200, SAMPLE_B, 10, 49, 59, 0x1020);
    /* B's own pan: 5 steps right, which the driver reads as a MIDI pan of 110 */
    afx_write16(bank + SPLIT_B + 2 * AFX_FIELD_DIRECT, 0x0f05);
    split(SPLIT_NOISE, 0x0400, SAMPLE_A, 0, 99, 127, 0x0020);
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
    static const uint8_t quiet[] = {0xb0, 0x07, 0x64, 0x00, 0x83};
    static const uint8_t broken[] = {0x90, 0x3c, 0x7f, 0x83};
    memcpy(sequences, "SMSB", 4); afx_write32(sequences + 4, 2); afx_write32(sequences + 8, sizeof(sequences));
    afx_write32(sequences + 0x0c, 3);
    uint32_t at[3] = {0x20, 0xa0, 0xc0};
    const uint8_t *events[3] = {first, quiet, broken};
    uint32_t sizes[3] = {sizeof(first), sizeof(quiet), sizeof(broken)};
    for (uint32_t i = 0; i < 3; ++i) {
        afx_write32(sequences + 0x10 + 4 * i, at[i]);
        memcpy(sequences + at[i], "SMSD", 4); afx_write32(sequences + at[i] + 4, 136);
        afx_write32(sequences + at[i] + 8, 500);
        memcpy(sequences + at[i] + 12, events[i], sizes[i]);
    }
    assert(12 + sizeof(first) <= 0x60);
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
    /* bank 5: the same programs over other samples */
    memcpy(bank5, bank, BANK_BYTES);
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

static const played_t *find(const played_t *played, uint32_t count, uint8_t opcode, uint32_t tick, uint32_t which) {
    for (uint32_t i = 0; i < count; ++i)
        if (played[i].event.opcode == opcode && played[i].tick == tick && !which--) return &played[i];
    return NULL;
}

int main(void) {
    build();
    afx_mlt_unit_t units[4];
    assert(afx_mlt_units(mlt, sizeof(mlt), units, 4) == 2);
    assert(!strcmp(units[0].type, "SMPB") && units[0].bank == 4 && units[0].bytes == BANK_BYTES);
    assert(!strcmp(units[1].type, "SMSB") && units[1].data == mlt + 0x60 + BANK_BYTES);
    assert(afx_mlt_units(mlt, 0x30, units, 4) < 0);
    assert(afx_mlt_sequence_count(units[1].data, units[1].bytes) == 3);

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
    /* each split's registers as a setup, its sample where it lies in the bank */
    const uint8_t *setups = out.afx + header.image_offset, *relocations = out.afx + header.relocations_offset;
    uint32_t offsets[2] = {SPLIT_A, SPLIT_B}, samples[2] = {SAMPLE_A, SAMPLE_B}, sample_bytes[2] = {200, 100};
    for (uint32_t s = 0; s < 2; ++s) {
        const uint8_t *setup = setups + s * AFX_SETUP_BYTES;
        for (uint32_t f = AFX_FIELD_LOOP_START; f < AFX_FIELD_COUNT; ++f)
            assert(afx_read16(setup + 2 * f) == afx_read16(bank + offsets[s] + 2 * f));
        assert((afx_read16(setup) & 0x0200) == (afx_read16(bank + offsets[s]) & 0x0200));
        assert(afx_read32(relocations + 12 * s + 4) == samples[s] && afx_read32(relocations + 12 * s + 8) == sample_bytes[s]);
    }

    /* step 0: key 60 at its split's pitch, full level, in the middle */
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
    assert(a->values[AFX_FIELD_PITCH] == (uint16_t)(15u << 11) && (b->values[AFX_FIELD_MIX] >> 8) > 0x10);
    /* at the channel's pan of 40: A a step left, and B's 110 moved to 86, a step right */
    assert(a->values[AFX_FIELD_DIRECT] == 0x0f11 && b->values[AFX_FIELD_DIRECT] == 0x0f01);
    /* step 48 and the referenced note at 304 */
    assert(find(played, count, AFX_OP_NOTE, 50, 0) && find(played, count, AFX_OP_NOTE, 315, 0));
    assert(!find(played, count, AFX_OP_NOTE, 315, 1));
    afx_c_output_free(&out);

    /* a sequence of no note makes no flow; an unknown event, none either */
    assert(afx_mlt_compile_sequence(units[1].data, units[1].bytes, 1, units, 1, &out, &report) == 1);
    assert(report.notes == 0 && !out.afx);
    assert(afx_mlt_compile_sequence(units[1].data, units[1].bytes, 2, units, 1, &out, &report) < 0);
    assert(afx_mlt_compile_sequence(units[1].data, units[1].bytes, 3, units, 1, &out, &report) < 0);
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
    afx_c_output_free(&out);
    puts("afx_mlt_c: passed");
    return 0;
}
