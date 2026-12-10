#include "afx_compile_c.h"

#include <aicaflow/codec.h>

#include <math.h>
#include <stdlib.h>
#include <string.h>

enum { AFB_HEADER = AFX_BANK_HEADER_BYTES, AFC_HEADER = AFX_SEEK_HEADER_BYTES,
       AFX_HEADER = 80, RELOCATION_BYTES = 12,
       SINE_FRAMES = 128, VISUAL_HEADER = 12, VISUAL_BANDS = 32, VISUAL_RATE = 60,
       NOTE_WRITES = 19 };

typedef struct { uint32_t tick; uint8_t kind, channel, key, velocity; uint16_t setup, mix; int16_t pitch_bend; } event_t;
typedef struct {
    uint16_t source_setup, setup;
    uint16_t words[AFX_FIELD_COUNT];
    uint32_t uses;
    uint8_t retained;
} setup_variant_t;

static uint32_t hash32(const uint8_t *p, uint32_t bytes) {
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < bytes; ++i) h = (h ^ p[i]) * 16777619u;
    return h ? h : 1;
}

static uint32_t hash32_alt(const uint8_t *p, uint32_t bytes) {
    uint32_t h = 2166136261u ^ 0x9e3779b9u;
    for (uint32_t i = 0; i < bytes; ++i) h = (h ^ p[i]) * 16777619u;
    return h ? h : 1;
}

static int compare_note(const void *left, const void *right) {
    const afx_c_note_t *a = left, *b = right;
    if (a->start_tick != b->start_tick) return a->start_tick < b->start_tick ? -1 : 1;
    /* Preserve the score's order through voice allocation.  Sorting a chord
       by its end time makes the generated channel identity depend on release
       tails, which in turn detaches AFP note lanes from their intended tone. */
    if (a->source_track != b->source_track) return a->source_track < b->source_track ? -1 : 1;
    if (a->source_order != b->source_order) return a->source_order < b->source_order ? -1 : 1;
    if (a->source_id != b->source_id) return a->source_id < b->source_id ? -1 : 1;
    if (a->end_tick != b->end_tick) return a->end_tick < b->end_tick ? -1 : 1;
    if (a->key != b->key) return a->key < b->key ? -1 : 1;
    return a->velocity < b->velocity ? -1 : a->velocity > b->velocity;
}

static int compare_event(const void *left, const void *right) {
    const event_t *a = left, *b = right;
    if (a->tick != b->tick) return a->tick < b->tick ? -1 : 1;
    if (a->kind != b->kind) return (int)a->kind - (int)b->kind; /* KEYOFF first. */
    return (int)a->channel - (int)b->channel;
}

/* AICA can start at most nine fully configured voices in one 1 ms executor
 * pass (9 * 19 register writes). Preserve every note's duration, but spread
 * a denser MIDI chord across the next few milliseconds before it reaches the
 * ARM7. This is below the visualizer's 60 Hz resolution and avoids an
 * otherwise unplayable flow. */
int afx_c_schedule_notes(afx_c_note_t *notes, uint32_t count, uint8_t cluster_limit) {
    uint32_t final_tick = 0;
    if (!notes || !count || !cluster_limit || cluster_limit > AFX_EXECUTION_BUDGET_COMMANDS) return -1;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t keyoff = notes[i].release_tick ? notes[i].release_tick : notes[i].end_tick;
        if (!notes[i].velocity || keyoff <= notes[i].start_tick || notes[i].end_tick < keyoff)
            return -1;
        if (notes[i].end_tick > final_tick) final_tick = notes[i].end_tick;
    }
    if (final_tick > UINT32_MAX - count - 1u) return -1;
    uint32_t slots = final_tick + count + 1u;
    uint8_t *commands = calloc(slots, 1), *writes = calloc(slots, 1);
    if (!commands || !writes) { free(commands); free(writes); return -1; }
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t duration = notes[i].end_tick - notes[i].start_tick;
        uint32_t keyoff_offset = (notes[i].release_tick ? notes[i].release_tick : notes[i].end_tick) - notes[i].start_tick;
        uint32_t tick = notes[i].start_tick;
        while (tick <= final_tick + count - duration) {
            uint32_t end = tick + duration, keyoff = tick + keyoff_offset;
            if (commands[tick] < cluster_limit &&
                writes[tick] <= AFX_EXECUTION_BUDGET_WRITES - NOTE_WRITES &&
                commands[keyoff] < AFX_EXECUTION_BUDGET_COMMANDS &&
                writes[keyoff] < AFX_EXECUTION_BUDGET_WRITES) {
                ++commands[tick]; writes[tick] += NOTE_WRITES;
                ++commands[keyoff]; ++writes[keyoff];
                notes[i].start_tick = tick;
                notes[i].end_tick = end;
                notes[i].release_tick = keyoff;
                break;
            }
            ++tick;
        }
        if (tick > final_tick + count - duration) { free(commands); free(writes); return -1; }
    }
    free(commands); free(writes);
    return 0;
}

int afx_c_assign_channels(const afx_c_note_t *notes, uint32_t count,
                          uint8_t *out_channels, uint32_t *out_channel_count) {
    uint32_t ends[64] = {0}, channels = 0;
    if (!notes || !count || !out_channels || !out_channel_count) return -1;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t keyoff = notes[i].release_tick ? notes[i].release_tick : notes[i].end_tick;
        if (!notes[i].velocity || keyoff <= notes[i].start_tick || notes[i].end_tick < keyoff) return -1;
        uint32_t channel = 0;
        while (channel < channels && ends[channel] > notes[i].start_tick) ++channel;
        if (channel == channels) { if (channels == 64) return -1; ++channels; }
        ends[channel] = notes[i].end_tick;
        out_channels[i] = (uint8_t)channel;
    }
    *out_channel_count = channels;
    return 0;
}

static uint16_t pitch(uint8_t key, uint8_t root_key, int tuning_cents, uint32_t sample_rate) {
    /* AICA reads samples at its 44.1 kHz base rate. A downsampled source must
     * therefore lower FNS by log2(source_rate / 44100), in addition to the
     * SF2 root-key/pitch-correction and MIDI bend. */
    if (!sample_rate) sample_rate = 44100;
    /* Keep the rate correction on the same whole-cent grid as the former
       authoring path.  Carrying the fractional value looks more precise, but
       it changes an occasional AICA FNS unit and prevents reproducible C/Python
       source lowering. */
    int rate_cents = (int)lround(1200.0 * log2((double)sample_rate / 44100.0));
    double ratio = pow(2.0, (((int)key - root_key) * 100.0 + tuning_cents + rate_cents) / 1200.0);
    int octave = (int)floor(log2(ratio));
    int fraction = (int)(1024.0 * (ratio / pow(2.0, octave) - 1.0));
    if (octave < -8) octave = -8;
    if (octave > 7) octave = 7;
    if (fraction < 0) fraction = 0;
    if (fraction > 1023) fraction = 1023;
    return (uint16_t)(((octave & 15) << 11) | fraction);
}

static uint16_t level(uint8_t velocity) {
    uint32_t attenuation = (127u - velocity) * 2u;
    return (uint16_t)((attenuation > 255 ? 255 : attenuation) << 8 | 0x24u);
}

static uint32_t encode_wait(uint8_t *out, uint32_t ticks) {
    if (!ticks) return 0;
    if (ticks <= 255) { out[0] = AFX_OP_WAIT8; out[1] = (uint8_t)ticks; return 2; }
    if (ticks <= 65535) { out[0] = AFX_OP_WAIT16; afx_write16(out + 1, (uint16_t)ticks); return 3; }
    out[0] = AFX_OP_WAIT32; afx_write32(out + 1, ticks); return 5;
}

static uint32_t align32(uint32_t value) { return (value + 31u) & ~31u; }

static int same_sample(const afx_c_sample_t *a, const afx_c_sample_t *b) {
    return a->data == b->data && a->bytes == b->bytes && a->frames == b->frames &&
           a->format == b->format && a->root_key == b->root_key && a->loop == b->loop &&
           a->loop_start == b->loop_start && a->loop_end == b->loop_end &&
           a->tuning_cents == b->tuning_cents && a->sample_rate == b->sample_rate;
}

/* Pitch and MIX are supplied by every generated NOTE.  The remaining setup
 * words can be shared greedily and, when necessary, overridden in that NOTE.
 * This is the same trade-off as the VGM compiler: a 36-byte setup only wins
 * when its saved NOTE bytes pay for it. */
static uint16_t zone_word(const afx_c_zone_t *zone, uint32_t field) {
    uint16_t value = 0;
    if (field == AFX_FIELD_ENV_AD || field == AFX_FIELD_ENV_DR) value = 0x001f;
    else if (field == AFX_FIELD_DSP_SEND) value = zone->dsp_send;
    else if (field == AFX_FIELD_DIRECT) value = 0x0f10;
    else if (field == AFX_FIELD_MIX) value = 0x0024;
    else if (field >= AFX_FIELD_FILTER_LEVEL0 && field <= AFX_FIELD_FILTER_LEVEL4) value = 0x1fffu;
    if (zone->setup_mask & (1u << field)) value = zone->setup[field];
    return value;
}

static int compare_variant(const uint16_t a[AFX_FIELD_COUNT], const uint16_t b[AFX_FIELD_COUNT]) {
    for (uint32_t field = AFX_FIELD_ENV_AD; field < AFX_FIELD_COUNT; ++field) {
        if (field == AFX_FIELD_PITCH || field == AFX_FIELD_MIX) continue;
        uint16_t av = a[field], bv = b[field];
        if (av != bv) return av < bv ? -1 : 1;
    }
    return 0;
}

static uint32_t variant_differences(const uint16_t a[AFX_FIELD_COUNT], const uint16_t b[AFX_FIELD_COUNT]) {
    uint32_t differences = 0;
    for (uint32_t field = AFX_FIELD_ENV_AD; field < AFX_FIELD_COUNT; ++field)
        if (field != AFX_FIELD_PITCH && field != AFX_FIELD_MIX && a[field] != b[field])
            ++differences;
    return differences;
}

static int same_variant(const setup_variant_t *a, const setup_variant_t *b,
                        const afx_c_zone_t *zones) {
    return same_sample(&zones[a->source_setup].sample, &zones[b->source_setup].sample) &&
           !compare_variant(a->words, b->words);
}

int afx_c_optimize_events(const afx_c_event_t *input, uint32_t event_count,
                          const afx_c_zone_t *zones, uint32_t zone_count,
                          afx_c_event_t **out_events, afx_c_zone_t **out_zones,
                          uint32_t *out_zone_count) {
    afx_c_event_t *events = NULL;
    afx_c_zone_t *templates = NULL;
    setup_variant_t *variants = NULL;
    uint32_t variant_count = 0, template_count = 0;
    if (!input || !event_count || !zones || !zone_count || zone_count > UINT16_MAX ||
        !out_events || !out_zones || !out_zone_count) return -1;
    events = malloc(event_count * sizeof(*events));
    variants = calloc(event_count, sizeof(*variants));
    if (!events || !variants) goto failed;
    for (uint32_t event = 0; event < event_count; ++event) {
        const afx_c_event_t *source = input + event;
        if (source->opcode != AFX_OP_NOTE) continue;
        if (source->setup >= zone_count || (source->mask & AFX_NOTE_PL_MASK) != AFX_NOTE_PL_MASK ||
            source->mask & ((1u << AFX_FIELD_ENV_AD) - 1u) || source->mask & ~AFX_FIELD_MASK) goto failed;
        setup_variant_t candidate = {.source_setup = source->setup, .setup = UINT16_MAX, .uses = 1};
        for (uint32_t field = AFX_FIELD_ENV_AD; field < AFX_FIELD_COUNT; ++field)
            candidate.words[field] = source->mask & (1u << field) ? source->fields[field] : zone_word(zones + source->setup, field);
        uint32_t found = 0;
        while (found < variant_count && !same_variant(variants + found, &candidate, zones)) ++found;
        if (found == variant_count) variants[variant_count++] = candidate;
        else ++variants[found].uses;
    }
    if (!variant_count) goto failed;
    /* A variant gets at most one template, and one zone can have many variants. */
    templates = malloc(variant_count * sizeof(*templates));
    if (!templates) goto failed;
    for (uint32_t first = 0; first < variant_count; ++first) {
        if (variants[first].setup != UINT16_MAX) continue;
        for (;;) {
            uint32_t choice = UINT32_MAX, reference = UINT32_MAX, cost = UINT32_MAX;
            for (uint32_t i = first; i < variant_count; ++i) {
                if (variants[i].setup != UINT16_MAX ||
                    !same_sample(&zones[variants[first].source_setup].sample, &zones[variants[i].source_setup].sample)) continue;
                if (choice == UINT32_MAX || variants[i].uses > variants[choice].uses ||
                    (variants[i].uses == variants[choice].uses &&
                     compare_variant(variants[i].words, variants[choice].words) < 0)) choice = i;
            }
            if (choice == UINT32_MAX) break;
            for (uint32_t i = first; i < variant_count; ++i) {
                if (!variants[i].retained ||
                    !same_sample(&zones[variants[first].source_setup].sample, &zones[variants[i].source_setup].sample)) continue;
                uint32_t candidate_cost = variants[choice].uses *
                    (4u + 2u * variant_differences(variants[choice].words, variants[i].words));
                if (candidate_cost < cost || (candidate_cost == cost && i < reference)) {
                    cost = candidate_cost; reference = i;
                }
            }
            if (reference != UINT32_MAX && cost < AFX_SETUP_BYTES) variants[choice].setup = variants[reference].setup;
            else {
                if (template_count == UINT16_MAX) goto failed;
                templates[template_count] = zones[variants[choice].source_setup];
                for (uint32_t field = AFX_FIELD_ENV_AD; field < AFX_FIELD_COUNT; ++field) {
                    if (field == AFX_FIELD_PITCH || field == AFX_FIELD_MIX) continue;
                    templates[template_count].setup_mask |= 1u << field;
                    templates[template_count].setup[field] = variants[choice].words[field];
                }
                templates[template_count].dsp_send = (uint8_t)variants[choice].words[AFX_FIELD_DSP_SEND];
                variants[choice].setup = (uint16_t)template_count++;
                variants[choice].retained = 1;
            }
        }
    }
    memcpy(events, input, event_count * sizeof(*events));
    for (uint32_t event = 0; event < event_count; ++event) if (events[event].opcode == AFX_OP_NOTE) {
        setup_variant_t candidate = {.source_setup = events[event].setup};
        for (uint32_t field = AFX_FIELD_ENV_AD; field < AFX_FIELD_COUNT; ++field)
            candidate.words[field] = events[event].mask & (1u << field) ? events[event].fields[field] : zone_word(zones + events[event].setup, field);
        uint32_t variant = 0;
        while (variant < variant_count && !same_variant(variants + variant, &candidate, zones)) ++variant;
        if (variant == variant_count) goto failed;
        const afx_c_zone_t *base = templates + variants[variant].setup;
        events[event].setup = variants[variant].setup;
        for (uint32_t field = AFX_FIELD_ENV_AD; field < AFX_FIELD_COUNT; ++field) {
            if (field == AFX_FIELD_PITCH || field == AFX_FIELD_MIX) continue;
            events[event].mask &= ~(1u << field);
            if (candidate.words[field] != zone_word(base, field)) {
                events[event].mask |= 1u << field;
                events[event].fields[field] = candidate.words[field];
            }
        }
    }
    free(variants); *out_events = events; *out_zones = templates; *out_zone_count = template_count;
    return 0;
failed:
    free(events); free(templates); free(variants); return -1;
}

static int valid_sample(const afx_c_sample_t *sample) {
    uint32_t minimum;
    if (!sample || !sample->data || !sample->frames || sample->frames > 65535 ||
        sample->format > AFX_ADPCM || sample->loop_start > sample->loop_end ||
        sample->loop_end >= sample->frames) return 0;
    minimum = sample->format == AFX_PCM16 ? sample->frames * 2u :
              sample->format == AFX_PCM8 ? sample->frames : (sample->frames + 1u) / 2u;
    return sample->bytes == minimum;
}

void afx_c_output_free(afx_c_output_t *out) {
    if (!out) return;
    free(out->afb); free(out->afx); free(out->afc); free(out->afv); free(out->afm);
    *out = (afx_c_output_t){0};
}

static int seek_grow(uint8_t **data, uint32_t *capacity, uint32_t used, uint32_t add) {
    if (add > UINT32_MAX - used) return -1;
    if (used + add <= *capacity) return 0;
    uint32_t next = *capacity ? *capacity : 256;
    while (next < used + add) {
        if (next > UINT32_MAX / 2u) { next = used + add; break; }
        next *= 2u;
    }
    uint8_t *grown = realloc(*data, next);
    if (!grown) return -1;
    *data = grown; *capacity = next;
    return 0;
}

static int seek_append(uint8_t **data, uint32_t *used, uint32_t *capacity,
                       uint32_t tick, uint32_t position, uint32_t remaining,
                       const afx_checkpoint_channel_t active[AFX_MAX_FLOW_CHANNELS],
                       const uint8_t present[AFX_MAX_FLOW_CHANNELS], uint32_t channels) {
    uint32_t count = 0;
    for (uint32_t i = 0; i < channels; ++i) count += present[i] != 0;
    uint32_t bytes = 16u + count * (uint32_t)sizeof(afx_checkpoint_channel_t);
    if (seek_grow(data, capacity, *used, bytes)) return -1;
    uint8_t *at = *data + *used;
    afx_write32(at, tick); afx_write32(at + 4, position);
    afx_write32(at + 8, remaining); afx_write32(at + 12, count);
    at += 16;
    for (uint32_t i = 0; i < channels; ++i) if (present[i]) {
        afx_write32(at, i);
        for (uint32_t field = 0; field < AFX_FIELD_COUNT; ++field)
            afx_write16(at + 4 + 2 * field, active[i].fields[field]);
        at += sizeof(afx_checkpoint_channel_t);
    }
    *used += bytes;
    return 0;
}

/* The driver rebuilds from a point immediately after the next WAIT.  Build
 * that same representation from the final AFX stream so note compilers and
 * trace importers cannot drift into different AFC semantics. */
int afx_c_build_seek(afx_c_output_t *out, uint32_t seconds) {
    afx_file_header_t header;
    uint64_t duration64;
    uint32_t rate_num, rate_den, at, end, tick = 0, target = 0, used = 16, capacity = 0;
    uint8_t *payload = NULL;
    uint8_t present[AFX_MAX_FLOW_CHANNELS] = {0};
    afx_checkpoint_channel_t active[AFX_MAX_FLOW_CHANNELS] = {{0}};
    if (!out || out->afc || !seconds || afx_file_validate(out->afx, out->afx_bytes, &header) ||
        afx_flow_duration(out->afx, out->afx_bytes, &duration64, &rate_num, &rate_den) ||
        !rate_num || !rate_den || duration64 > UINT32_MAX) return -1;
    uint64_t interval = ((uint64_t)seconds * rate_num + rate_den - 1u) / rate_den;
    if (seek_grow(&payload, &capacity, 0, used)) return -1;
    afx_write32(payload, AFX_CHECKPOINT_MAGIC); afx_write32(payload + 4, AFX_CHECKPOINT_VERSION);
    afx_write32(payload + 12, 0); /* Reserved header word must be deterministic. */
    at = header.stream_offset; end = at + header.stream_size;
    for (;;) {
        uint32_t position = 0, remaining = 0;
        for (;;) {
            afx_event_t event;
            if (at >= end || afx_decode_event(out->afx + header.image_offset + at, end - at, &event)) goto failed;
            if (event.opcode >= AFX_OP_WAIT8 && event.opcode <= AFX_OP_WAIT32) {
                if (event.wait > UINT32_MAX - tick) goto failed;
                if (event.wait > target - tick) {
                    position = at + event.bytes; remaining = tick + event.wait - target;
                    break;
                }
                tick += event.wait; at += event.bytes; continue;
            }
            at += event.bytes;
            if (event.opcode == AFX_OP_NOTE) {
                if (event.setup >= header.setup_count ||
                    afx_apply_setup_fields(active[event.channel].fields,
                        out->afx + header.image_offset + event.setup * AFX_SETUP_BYTES,
                        event.mask, event.values, afx_field_value_bytes(event.mask))) goto failed;
                active[event.channel].local_channel = event.channel; present[event.channel] = 1;
            } else if (event.opcode == AFX_OP_PATCH) {
                if (present[event.channel] && afx_apply_fields(active[event.channel].fields, NULL,
                    event.mask, event.values, afx_field_value_bytes(event.mask))) goto failed;
            } else if (event.opcode == AFX_OP_KEYOFF) present[event.channel] = 0;
            else if (event.opcode == AFX_OP_END || event.opcode == AFX_OP_PARK) goto failed;
            else goto failed;
        }
        if (seek_append(&payload, &used, &capacity, target, position, remaining,
                        active, present, header.required_channels)) goto failed;
        if (target >= duration64 || duration64 - target <= interval) break;
        target += interval;
    }
    afx_write32(payload + 8, 0); /* Count is written after the final entry. */
    uint32_t cursor = 16, count = 0;
    while (cursor < used) {
        uint32_t states = afx_read32(payload + cursor + 12);
        cursor += 16u + states * (uint32_t)sizeof(afx_checkpoint_channel_t); ++count;
    }
    afx_write32(payload + 8, count);
    if (used > UINT32_MAX - AFC_HEADER) goto failed;
    out->afc_bytes = AFC_HEADER + used;
    out->afc = calloc(1, out->afc_bytes);
    if (!out->afc) goto failed;
    afx_write32(out->afc, AFX_SEEK_MAGIC); afx_write32(out->afc + 4, AFX_SEEK_VERSION);
    afx_write32(out->afc + 8, header.control_id); afx_write32(out->afc + 12, header.bank_id_low);
    afx_write32(out->afc + 16, header.bank_id_high); afx_write32(out->afc + 20, AFC_HEADER);
    afx_write32(out->afc + 24, used); afx_write32(out->afc + 28, out->afc_bytes);
    memcpy(out->afc + AFC_HEADER, payload, used); free(payload);
    return 0;
failed:
    free(payload); return -1;
}

static uint32_t visual_band(double frequency, double low, double high) {
    if (high <= low) return VISUAL_BANDS / 2u;
    int band = (int)lround((log2(frequency) - log2(low)) * (VISUAL_BANDS - 1u) /
                           (log2(high) - log2(low)));
    if (band < 0) return 0;
    return band >= VISUAL_BANDS ? VISUAL_BANDS - 1u : (uint32_t)band;
}

static double visual_frequency(uint16_t pitch_word) {
    int octave = pitch_word >> 11;
    if (octave & 8) octave -= 16;
    return 261.6256 * (1.0 + (pitch_word & 1023u) / 1024.0) * pow(2.0, octave);
}

static int visual_bounds(const uint8_t *image, const afx_file_header_t *header,
                         double *low, double *high) {
    uint32_t at = header->stream_offset, end = at + header->stream_size;
    int seen = 0;
    for (; at < end;) {
        afx_event_t event;
        uint16_t state[AFX_FIELD_COUNT];
        if (afx_decode_event(image + at, end - at, &event)) return -1;
        at += event.bytes;
        if (event.opcode != AFX_OP_NOTE) continue;
        if (event.setup >= header->setup_count ||
            afx_apply_setup_fields(state, image + event.setup * AFX_SETUP_BYTES,
                                   event.mask, event.values, afx_field_value_bytes(event.mask))) return -1;
        double frequency = visual_frequency(state[AFX_FIELD_PITCH]);
        if (!seen) { *low = *high = frequency; seen = 1; }
        else { if (frequency < *low) *low = frequency; if (frequency > *high) *high = frequency; }
    }
    return seen ? 0 : -1;
}

static int visual_pass(const uint8_t *image, const afx_file_header_t *header,
                       uint32_t frames, double low, double high,
                       double *ceiling, uint8_t *out) {
    uint16_t state[AFX_MAX_FLOW_CHANNELS][AFX_FIELD_COUNT] = {{0}};
    uint32_t started[AFX_MAX_FLOW_CHANNELS] = {0}, at = header->stream_offset;
    uint32_t end = at + header->stream_size, tick = 0;
    uint8_t active[AFX_MAX_FLOW_CHANNELS] = {0};
    for (uint32_t frame = 0; frame < frames; ++frame) {
        uint64_t target64 = (uint64_t)frame * header->tick_rate_num /
                          ((uint64_t)VISUAL_RATE * header->tick_rate_den);
        if (target64 > UINT32_MAX) return -1;
        uint32_t target = (uint32_t)target64;
        while (at < end) {
            afx_event_t event;
            if (afx_decode_event(image + at, end - at, &event)) return -1;
            if (event.opcode >= AFX_OP_WAIT8 && event.opcode <= AFX_OP_WAIT32) {
                if (event.wait > UINT32_MAX - tick || tick + event.wait > target) break;
                tick += event.wait; at += event.bytes; continue;
            }
            at += event.bytes;
            if (event.opcode == AFX_OP_NOTE) {
                if (event.setup >= header->setup_count ||
                    afx_apply_setup_fields(state[event.channel], image + event.setup * AFX_SETUP_BYTES,
                                           event.mask, event.values, afx_field_value_bytes(event.mask))) return -1;
                active[event.channel] = 1; started[event.channel] = tick;
            } else if (event.opcode == AFX_OP_PATCH) {
                if (active[event.channel] && afx_apply_fields(state[event.channel], NULL, event.mask,
                                                               event.values, afx_field_value_bytes(event.mask))) return -1;
            } else if (event.opcode == AFX_OP_KEYOFF) active[event.channel] = 0;
        }
        double levels[VISUAL_BANDS] = {0};
        for (uint32_t channel = 0; channel < AFX_MAX_FLOW_CHANNELS; ++channel) if (active[channel]) {
            uint32_t attenuation = state[channel][AFX_FIELD_TOTAL_LEVEL] >> 8;
            double age = ((uint64_t)(target - started[channel]) * header->tick_rate_den) /
                         (double)header->tick_rate_num;
            double level = pow(10.0, -(double)attenuation / 25.0) * pow(2.0, -2.0 * age / 0.6);
            levels[visual_band(visual_frequency(state[channel][AFX_FIELD_PITCH]), low, high)] += level;
        }
        for (uint32_t band = 0; band < VISUAL_BANDS; ++band) {
            if (levels[band] > *ceiling) *ceiling = levels[band];
            if (out) out[frame * VISUAL_BANDS + band] =
                (uint8_t)lround(255.0 * sqrt(levels[band] / *ceiling));
        }
    }
    return 0;
}

int afx_c_visualize(const uint8_t *afx, uint32_t bytes, uint8_t **out_visual, uint32_t *out_bytes) {
    afx_file_header_t header;
    uint64_t duration, frames64;
    uint32_t rate_num, rate_den;
    uint8_t *visual = NULL;
    double low, high, ceiling = 0;
    if (!afx || !out_visual || !out_bytes || afx_file_validate(afx, bytes, &header) ||
        !header.tick_rate_num || !header.tick_rate_den ||
        afx_flow_duration(afx, bytes, &duration, &rate_num, &rate_den) ||
        rate_num != header.tick_rate_num || rate_den != header.tick_rate_den) return -1;
    frames64 = (duration * VISUAL_RATE * header.tick_rate_den + header.tick_rate_num - 1u) /
               header.tick_rate_num;
    if (!frames64 || frames64 > (UINT32_MAX - VISUAL_HEADER) / VISUAL_BANDS ||
        visual_bounds(afx + header.image_offset, &header, &low, &high)) return -1;
    uint32_t frames = (uint32_t)frames64, visual_bytes = VISUAL_HEADER + frames * VISUAL_BANDS;
    visual = calloc(1, visual_bytes);
    if (!visual || visual_pass(afx + header.image_offset, &header, frames, low, high, &ceiling, NULL) || !ceiling ||
        visual_pass(afx + header.image_offset, &header, frames, low, high, &ceiling, visual + VISUAL_HEADER)) {
        free(visual); return -1;
    }
    memcpy(visual, "VIZ1", 4); visual[4] = 1; visual[5] = VISUAL_BANDS;
    visual[6] = VISUAL_RATE; afx_write32(visual + 8, frames);
    *out_visual = visual; *out_bytes = visual_bytes;
    return 0;
}

int afx_c_set_work_profile(uint8_t *afx, uint32_t bytes) {
    afx_file_header_t header;
    afx_validation_profile_t work;
    if (afx_file_validate_profile(afx, bytes, &header, &work) || !work.peak_commands ||
        work.peak_commands > AFX_EXECUTION_BUDGET_COMMANDS ||
        work.peak_register_writes > AFX_EXECUTION_BUDGET_WRITES) return -1;
    header.work_profile = AFX_WORK_PROFILE(work.peak_commands, work.peak_register_writes);
    afx_encode_header(afx, &header);
    return 0;
}

void afx_c_payload_identity(const afx_c_payload_t *payload, uint32_t *low, uint32_t *high) {
    *low = hash32(payload->data, payload->bytes); *high = hash32_alt(payload->data, payload->bytes);
}

/* The header of an AFB of afb_bytes whose sample_bytes follow it. */
static void bank_header(uint8_t *afb, uint32_t sample_bytes, uint32_t afb_bytes) {
    afx_write32(afb, AFX_BANK_MAGIC); afx_write32(afb + 4, AFX_BANK_VERSION);
    afx_write32(afb + 8, hash32(afb + AFB_HEADER, sample_bytes));
    afx_write32(afb + 12, hash32_alt(afb + AFB_HEADER, sample_bytes));
    afx_write32(afb + 16, AFB_HEADER); afx_write32(afb + 20, sample_bytes);
    afx_write32(afb + 24, afb_bytes);
}

int afx_c_payload_bank(const afx_c_payload_t *payload, uint8_t **afb, uint32_t *afb_bytes) {
    if (!payload || !payload->data || !payload->bytes || payload->bytes > UINT32_MAX - AFB_HEADER ||
        !afb || !afb_bytes) return -1;
    uint8_t *bank = calloc(1, AFB_HEADER + payload->bytes);
    if (!bank) return -1;
    memcpy(bank + AFB_HEADER, payload->data, payload->bytes);
    bank_header(bank, payload->bytes, AFB_HEADER + payload->bytes);
    *afb = bank; *afb_bytes = AFB_HEADER + payload->bytes;
    return 0;
}

/* The payloads a flow binds, payloads[0] in its AFB (afx_c_compile_events_payload). */
typedef struct {
    const afx_c_payload_t *list;
    uint32_t count;
} payloads_t;

/* Whether sample lies within payload, and its offset there. */
static int payload_holds(const afx_c_payload_t *payload, const afx_c_sample_t *sample, uint32_t *offset) {
    uintptr_t start = (uintptr_t)payload->data, data = (uintptr_t)sample->data;
    if (data < start || data - start > payload->bytes || sample->bytes > payload->bytes - (data - start)) return 0;
    *offset = (uint32_t)(data - start);
    return 1;
}

/* The AFB of bank_zones, in source-zone order, 32-byte aligned, identical
 * data shared; offsets gets each zone's byte offset in it. With payloads, the
 * AFB holds the first as it is, and each zone's sample stays where it lies in
 * its payload; with more than one, the payload's slot is in the offset's bits
 * from AFX_BANK_SLOT_SHIFT. */
static int assemble_bank(const afx_c_zone_t *bank_zones, uint32_t bank_zone_count,
                         const payloads_t *payloads,
                         afx_c_output_t *out, uint32_t **offsets_out) {
    uint32_t *offsets = NULL, sample_bytes = 0;
    if (!bank_zones || !bank_zone_count || bank_zone_count > UINT16_MAX) return -1;
    if (payloads) {
        uint8_t used[AFX_MAX_FLOW_BANKS] = {0};
        if (!payloads->list || !payloads->count || payloads->count > AFX_MAX_FLOW_BANKS) return -1;
        for (uint32_t n = 0; n < payloads->count; ++n)
            if (!payloads->list[n].data || !payloads->list[n].bytes ||
                payloads->list[n].bytes > UINT32_MAX - AFB_HEADER) return -1;
        offsets = malloc(bank_zone_count * sizeof(*offsets));
        if (!offsets) return -1;
        for (uint32_t i = 0; i < bank_zone_count; ++i) {
            uint32_t slot = 0, offset = 0;
            if (bank_zones[i].key_min > bank_zones[i].key_max ||
                bank_zones[i].velocity_min > bank_zones[i].velocity_max ||
                !valid_sample(&bank_zones[i].sample)) goto failed;
            while (slot < payloads->count && !payload_holds(&payloads->list[slot], &bank_zones[i].sample, &offset)) ++slot;
            if (slot == payloads->count) goto failed;
            if (payloads->count > 1) {
                if (offset > AFX_BANK_SLOT_OFFSET_MASK) goto failed;
                offset |= slot << AFX_BANK_SLOT_SHIFT;
            }
            used[slot] = 1; offsets[i] = offset;
        }
        for (uint32_t n = 0; n < payloads->count; ++n)
            if (!used[n]) goto failed;
        if (afx_c_payload_bank(&payloads->list[0], &out->afb, &out->afb_bytes)) goto failed;
        *offsets_out = offsets;
        return 0;
    }
    /* AFB/AFI layout follows the source zones, independently of the optimized
       setup dictionary. Songs sharing these zones must get identical banks. */
    offsets = malloc(bank_zone_count * sizeof(*offsets));
    if (!offsets) return -1;
    for (uint32_t i = 0; i < bank_zone_count; ++i) {
        if (bank_zones[i].key_min > bank_zones[i].key_max ||
            bank_zones[i].velocity_min > bank_zones[i].velocity_max ||
            !valid_sample(&bank_zones[i].sample)) goto failed;
        for (uint32_t prior = 0; prior < i; ++prior)
            if (bank_zones[i].sample.data == bank_zones[prior].sample.data &&
                bank_zones[i].sample.bytes == bank_zones[prior].sample.bytes) {
                offsets[i] = offsets[prior]; goto sample_known;
            }
        sample_bytes = align32(sample_bytes); offsets[i] = sample_bytes;
        if (bank_zones[i].sample.bytes > UINT32_MAX - sample_bytes) goto failed;
        sample_bytes += bank_zones[i].sample.bytes;
sample_known:;
    }
    if (sample_bytes > UINT32_MAX - AFB_HEADER) goto failed;
    out->afb_bytes = AFB_HEADER + sample_bytes; out->afb = calloc(1, out->afb_bytes);
    if (!out->afb) goto failed;
    for (uint32_t i = 0; i < bank_zone_count; ++i) {
        int first = 1;
        for (uint32_t prior = 0; prior < i; ++prior)
            if (offsets[prior] == offsets[i]) { first = 0; break; }
        if (first) memcpy(out->afb + AFB_HEADER + offsets[i], bank_zones[i].sample.data, bank_zones[i].sample.bytes);
    }
    bank_header(out->afb, sample_bytes, out->afb_bytes);
    *offsets_out = offsets;
    return 0;
failed:
    free(offsets); return -1;
}
/* The setups of zones, as register templates whose samples are at their bank
 * zone's offset, and a relocation for each; setup_at is their image offset. */
static int write_setups(const afx_c_zone_t *zones, uint32_t zone_count,
                        const afx_c_zone_t *bank_zones, uint32_t bank_zone_count,
                        const uint32_t *offsets, uint8_t *image, uint32_t setup_at, uint8_t *relocations) {
    uint8_t *setup = image + setup_at;
    for (uint32_t i = 0; i < zone_count; ++i) {
        uint32_t sample = 0;
        while (sample < bank_zone_count &&
               (zones[i].sample.data != bank_zones[sample].sample.data ||
                zones[i].sample.bytes != bank_zones[sample].sample.bytes)) ++sample;
        if (sample == bank_zone_count) return -1;
        uint8_t *state = setup + i * AFX_SETUP_BYTES;
        uint32_t address = offsets[sample];
        if (address > 0x7fffffu) return -1;
        afx_write16(state, (zones[i].sample.loop ? 0x0200 : 0) |
                    ((uint16_t)zones[i].sample.format << 7) | (address >> 16));
        afx_write16(state + 2, address);
        afx_write16(state + 4, zones[i].sample.loop_start); afx_write16(state + 6, zones[i].sample.loop_end);
        afx_write16(state + 8, 0x001f); afx_write16(state + 10, 0x001f);
        afx_write16(state + 16, zones[i].dsp_send); afx_write16(state + 18, 0x0f10);
        afx_write16(state + 20, 0x0024);
        for (uint32_t field = 11; field < 16; ++field) afx_write16(state + 2 * field, 0x1fffu);
        for (uint32_t field = 4; field < AFX_FIELD_COUNT; ++field)
            if (zones[i].setup_mask & (1u << field)) afx_write16(state + 2 * field, zones[i].setup[field]);
        uint8_t *relocation = relocations + i * RELOCATION_BYTES;
        afx_write32(relocation, setup_at + i * AFX_SETUP_BYTES); afx_write32(relocation + 4, address);
        afx_write32(relocation + 8, zones[i].sample.bytes);
    }
    return 0;
}
static int assemble_output(const afx_c_zone_t *zones, uint32_t zone_count,
                           const afx_c_zone_t *bank_zones, uint32_t bank_zone_count,
                           const payloads_t *payloads,
                           const uint8_t *stream, uint32_t stream_bytes,
                           const uint8_t *lanes, uint32_t lane_channels,
                           uint32_t channels, uint32_t tick_rate, int controlled,
                           afx_c_output_t *out) {
    uint32_t *offsets = NULL;
    if (!zones || !zone_count || zone_count > UINT16_MAX ||
        !bank_zones || !bank_zone_count || bank_zone_count > UINT16_MAX || !stream || !stream_bytes ||
        !channels || channels > AFX_MAX_FLOW_CHANNELS || !tick_rate || !out ||
        (lanes && lane_channels < channels)) return -1;
    if (assemble_bank(bank_zones, bank_zone_count, payloads, out, &offsets)) goto failed;
    /* With more than one bank, the bank list follows the relocations, and the
     * bank table the loader fills follows the stream (AFX_FLAG_BANKS). With
     * lanes, the lane map lies between the setups and the stream
     * (AFX_FLAG_LANES). */
    uint32_t slots = payloads ? payloads->count : 1u, list = AFX_HEADER + zone_count * RELOCATION_BYTES;
    uint32_t image_at = align32(slots > 1u ? list + 4u + 8u * (slots - 1u) : list);
    uint32_t stream_at = zone_count * AFX_SETUP_BYTES + (lanes ? (channels + 3u) & ~3u : 0u);
    if (stream_bytes > UINT32_MAX - stream_at - 3u - AFX_BANK_TABLE_BYTES) goto failed;
    uint32_t stream_end = stream_at + stream_bytes;
    uint32_t image_bytes = slots > 1u ? AFX_BANK_TABLE_OFFSET(stream_end) + AFX_BANK_TABLE_BYTES : stream_end;
    if (image_bytes > UINT32_MAX - image_at) goto failed;
    out->afx_bytes = image_at + image_bytes; out->afx = calloc(1, out->afx_bytes);
    if (!out->afx) goto failed;
    uint8_t *afx = out->afx, *setup = afx + image_at;
    if (write_setups(zones, zone_count, bank_zones, bank_zone_count, offsets, setup, 0, afx + AFX_HEADER))
        goto failed;
    if (lanes) memcpy(setup + zone_count * AFX_SETUP_BYTES, lanes, channels);
    memcpy(setup + stream_at, stream, stream_bytes);
    if (slots > 1u) {
        afx_write32(afx + list, slots - 1u);
        for (uint32_t slot = 1; slot < slots; ++slot) {
            uint32_t low, high;
            afx_c_payload_identity(&payloads->list[slot], &low, &high);
            afx_write32(afx + list + slot * 8u - 4u, low); afx_write32(afx + list + slot * 8u, high);
        }
    }
    uint32_t control_id = afx_control_id(setup, image_bytes);
    afx_write32(afx, AFX_FILE_MAGIC); afx_write32(afx + 4, AFX_FILE_VERSION); afx_write32(afx + 8, out->afx_bytes);
    afx_write32(afx + 12, (controlled ? AFX_FLAG_CONTROLLED : AFX_FLAG_MUSIC) | (slots > 1u ? AFX_FLAG_BANKS : 0u) |
                          (lanes ? AFX_FLAG_LANES : 0u));
    afx_write32(afx + 16, image_at); afx_write32(afx + 20, image_bytes);
    afx_write32(afx + 24, stream_at); afx_write32(afx + 28, stream_bytes); afx_write32(afx + 32, control_id);
    afx_write32(afx + 36, zone_count); afx_write32(afx + 40, afx_read32(out->afb + 8)); afx_write32(afx + 44, afx_read32(out->afb + 12));
    afx_write32(afx + 48, AFX_HEADER); afx_write32(afx + 52, zone_count);
    if (slots > 1u) afx_write32(afx + 60, list);
    afx_write32(afx + 64, channels);
    afx_write32(afx + 68, tick_rate); afx_write32(afx + 72, 1);
    if (afx_c_set_work_profile(afx, out->afx_bytes)) goto failed;
    if (!controlled && (afx_c_build_seek(out, AFX_C_CHECKPOINT_SECONDS) || afx_c_visualize(out->afx, out->afx_bytes, &out->afv, &out->afv_bytes))) goto failed;
    free(offsets); return 0;
failed:
    free(offsets); afx_c_output_free(out); return -1;
}

static int compile_events(const afx_c_event_t *input, uint32_t count,
                          uint32_t duration_ticks, uint32_t tick_rate,
                          const afx_c_zone_t *zones, uint32_t zone_count,
                          const afx_c_zone_t *bank_zones, uint32_t bank_zone_count,
                          const payloads_t *payloads, const uint8_t *lanes, uint32_t lane_channels,
                          afx_c_output_t *out);
static int compile_song(const afx_c_section_t *sections, uint32_t section_count,
                        const uint16_t *order, uint32_t order_count, uint32_t loop_index,
                        const uint8_t *lanes, uint32_t lane_channels, uint32_t tick_rate,
                        const afx_c_zone_t *zones, uint32_t zone_count,
                        const afx_c_zone_t *bank_zones, uint32_t bank_zone_count,
                        const payloads_t *payloads, afx_c_output_t *out);

int afx_c_compile_zones(const afx_c_note_t *input, uint32_t count,
                        uint32_t tick_rate, const afx_c_zone_t *zones,
                        uint32_t zone_count, afx_c_output_t *out) {
    return afx_c_compile_zones_song(input, count, tick_rate, AFX_C_NO_LOOP, zones, zone_count, out);
}
/* A flow of the notes, or with a loop tick a song of an intro and a body
 * joined by continue joins (see afx_c_compile_zones_song). */
int afx_c_note_events(const afx_c_note_t *input, uint32_t count, const afx_c_zone_t *zones, uint32_t zone_count,
                      afx_c_event_t **out_events, uint32_t *out_end_tick) {
    if (!out_events || !out_end_tick || !input || !count || !zones || !zone_count || zone_count > UINT16_MAX)
        return -1;
    *out_events = NULL;
    afx_c_note_t *notes = malloc(count * sizeof(*notes));
    event_t *events = malloc(2u * count * sizeof(*events));
    afx_c_event_t *raw = NULL;
    uint8_t *channels = NULL;
    uint32_t channel_count = 0;
    if (!notes || !events || count > UINT32_MAX / 2u) goto failed;
    raw = calloc(2u * count, sizeof(*raw));
    if (!raw) goto failed;
    memcpy(notes, input, count * sizeof(*notes)); qsort(notes, count, sizeof(*notes), compare_note);
    if (afx_c_schedule_notes(notes, count, AFX_EXECUTION_BUDGET_COMMANDS)) goto failed;
    channels = malloc(count);
    if (!channels || afx_c_assign_channels(notes, count, channels, &channel_count)) goto failed;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t keyoff = notes[i].release_tick ? notes[i].release_tick : notes[i].end_tick;
        if (!notes[i].velocity || keyoff <= notes[i].start_tick || notes[i].end_tick < keyoff) goto failed;
        uint32_t setup = zone_count;
        if (notes[i].setup_index) {
            if (notes[i].setup_index > zone_count) goto failed;
            setup = notes[i].setup_index - 1u;
        } else for (uint32_t scan = 0; scan < zone_count; ++scan)
            if (zones[scan].bank_msb == notes[i].bank_msb &&
                zones[scan].bank_lsb == notes[i].bank_lsb &&
                zones[scan].program == notes[i].program &&
                zones[scan].key_min <= notes[i].key && notes[i].key <= zones[scan].key_max) {
                if (notes[i].velocity < zones[scan].velocity_min ||
                    notes[i].velocity > zones[scan].velocity_max) continue;
                if (setup != zone_count) goto failed;
                setup = scan;
            }
        if (setup == zone_count) goto failed;
        /* Bend in cents: the full wheel covers the channel's RPN 0 range. */
        int bend = notes[i].controller_state >> 39 ?
                   (int)((notes[i].controller_state >> 25) & 16383u) - 8192 : 0;
        events[2 * i] = (event_t){notes[i].start_tick, 1, channels[i], notes[i].key, notes[i].velocity,
                                  (uint16_t)setup, notes[i].mix,
                                  (int16_t)lround((double)bend * notes[i].pitch_sensitivity * 100.0 / 8192.0)};
        events[2 * i + 1] = (event_t){keyoff, 0, channels[i], 0, 0, 0, 0, 0};
    }
    qsort(events, 2u * count, sizeof(*events), compare_event);
    uint32_t final_end = 0;
    for (uint32_t i = 0; i < count; ++i)
        if (notes[i].end_tick > final_end) final_end = notes[i].end_tick;
    for (uint32_t i = 0; i < 2u * count; ++i) {
        raw[i] = (afx_c_event_t){.tick = events[i].tick, .order = i,
                                  .channel = events[i].channel,
                                  .opcode = events[i].kind ? AFX_OP_NOTE : AFX_OP_KEYOFF};
        if (events[i].kind) {
            raw[i].setup = events[i].setup; raw[i].mask = AFX_NOTE_PL_MASK;
            int tuning = zones[events[i].setup].sample.tuning_cents;
            /* Both SF2 pitch correction and positive bend raise the playback ratio. */
            tuning += events[i].pitch_bend;
            raw[i].fields[AFX_FIELD_PITCH] = pitch(events[i].key, zones[events[i].setup].sample.root_key,
                                                    tuning, zones[events[i].setup].sample.sample_rate);
            raw[i].fields[AFX_FIELD_MIX] = events[i].mix ? events[i].mix : level(events[i].velocity);
        }
    }
    free(channels); free(notes); free(events);
    *out_events = raw; *out_end_tick = final_end; return 0;
failed:
    free(channels); free(notes); free(events); free(raw); return -1;
}

int afx_c_compile_zones_song(const afx_c_note_t *input, uint32_t count,
                             uint32_t tick_rate, uint32_t loop_tick, const afx_c_zone_t *zones,
                             uint32_t zone_count, afx_c_output_t *out) {
    if (!out || !input || !count || !tick_rate || !zones || !zone_count || zone_count > UINT16_MAX)
        return -1;
    *out = (afx_c_output_t){0};
    afx_c_event_t *raw = NULL, *optimized = NULL;
    afx_c_zone_t *templates = NULL;
    uint32_t template_count = 0, final_end = 0;
    if (count > UINT32_MAX / 2u || afx_c_note_events(input, count, zones, zone_count, &raw, &final_end)) goto failed;
    if (afx_c_optimize_events(raw, 2u * count, zones, zone_count, &optimized, &templates, &template_count))
        goto failed;
    if (loop_tick == AFX_C_NO_LOOP) {
        if (compile_events(optimized, 2u * count, final_end, tick_rate, templates, template_count,
                           zones, zone_count, NULL, NULL, 0, out)) goto failed;
    } else {
        /* The intro before the loop tick, the body from it, both continuing:
         * the body's events in ticks from the loop tick. */
        if (loop_tick >= final_end) goto failed;
        uint32_t intro = 0;
        while (intro < 2u * count && optimized[intro].tick < loop_tick) ++intro;
        for (uint32_t i = intro; i < 2u * count; ++i) optimized[i].tick -= loop_tick;
        afx_c_section_t sections[2] = {
            {optimized, intro, loop_tick, loop_tick, AFX_JOIN_CONTINUE},
            {optimized + intro, 2u * count - intro, final_end - loop_tick, final_end - loop_tick,
             AFX_JOIN_CONTINUE},
        };
        static const uint16_t order[2] = {0, 1};
        int first = loop_tick ? 0 : 1;
        if (compile_song(sections + first, 2u - first, order, 2u - first, 1u - first, NULL, 0, tick_rate,
                         templates, template_count, zones, zone_count, NULL, out)) goto failed;
    }
    free(raw); free(optimized); free(templates); return 0;
failed:
    free(raw); free(optimized); free(templates);
    afx_c_output_free(out); return -1;
}

static int compare_control_event(const void *left, const void *right) {
    const afx_c_event_t *a = left, *b = right;
    if (a->tick != b->tick) return a->tick < b->tick ? -1 : 1;
    return a->order < b->order ? -1 : a->order > b->order;
}

static int signed_pan(uint16_t direct) {
    return direct & 0x10u ? -(int)(direct & 0x0Fu) : (int)(direct & 0x0Fu);
}

int afx_c_simplify_events(afx_c_event_t *events, uint32_t *count, const afx_c_simplify_t *options) {
    /* Per channel: the DIRECT and MIX values the AICA holds, and whether they are known. */
    uint16_t direct[AFX_MAX_FLOW_CHANNELS] = {0}, mix[AFX_MAX_FLOW_CHANNELS] = {0};
    uint8_t known_direct[AFX_MAX_FLOW_CHANNELS] = {0}, known_mix[AFX_MAX_FLOW_CHANNELS] = {0};
    uint32_t kept = 0;
    if (!events || !count || !options) return -1;
    qsort(events, *count, sizeof(*events), compare_control_event);
    if (!options->pan_tolerance && !options->level_tolerance) return 0;
    int before_loop = options->loop_tick != AFX_C_NO_LOOP;
    for (uint32_t i = 0; i < *count; ++i) {
        afx_c_event_t event = events[i];
        uint8_t ch = event.channel;
        if (ch >= AFX_MAX_FLOW_CHANNELS) return -1;
        if (before_loop && event.tick >= options->loop_tick) {
            memset(known_direct, 0, sizeof(known_direct));
            memset(known_mix, 0, sizeof(known_mix));
            before_loop = 0;
        }
        if (event.opcode == AFX_OP_NOTE) {
            known_direct[ch] = (event.mask >> AFX_FIELD_DIRECT) & 1u;
            known_mix[ch] = (event.mask >> AFX_FIELD_MIX) & 1u;
            direct[ch] = event.fields[AFX_FIELD_DIRECT];
            mix[ch] = event.fields[AFX_FIELD_MIX];
        } else if (event.opcode == AFX_OP_PATCH) {
            if (event.mask & (1u << AFX_FIELD_DIRECT)) {
                uint16_t value = event.fields[AFX_FIELD_DIRECT];
                int pan_step = abs(signed_pan(value) - signed_pan(direct[ch]));
                if (known_direct[ch] && (value & ~0x1Fu) == (direct[ch] & ~0x1Fu) &&
                    pan_step <= options->pan_tolerance)
                    event.mask &= ~(1u << AFX_FIELD_DIRECT);
                else { direct[ch] = value; known_direct[ch] = 1; }
            }
            if (event.mask & (1u << AFX_FIELD_MIX)) {
                uint16_t value = event.fields[AFX_FIELD_MIX];
                int level_step = abs((int)(value >> 8) - (int)(mix[ch] >> 8));
                if (known_mix[ch] && (value & 0xFFu) == (mix[ch] & 0xFFu) && (value >> 8) != 0xFFu &&
                    level_step <= options->level_tolerance)
                    event.mask &= ~(1u << AFX_FIELD_MIX);
                else { mix[ch] = value; known_mix[ch] = 1; }
            }
            if (!event.mask) continue;
        }
        events[kept++] = event;
    }
    *count = kept;
    return 0;
}

static int compile_events(const afx_c_event_t *input, uint32_t count,
                          uint32_t duration_ticks, uint32_t tick_rate,
                          const afx_c_zone_t *zones, uint32_t zone_count,
                          const afx_c_zone_t *bank_zones, uint32_t bank_zone_count,
                          const payloads_t *payloads, const uint8_t *lanes, uint32_t lane_channels,
                          afx_c_output_t *out) {
    afx_c_event_t *events = NULL;
    uint8_t *stream = NULL;
    uint32_t cursor = 0, previous = 0, channels = 0, commands = 0, writes = 0;
    if (!out || !input || !count || !tick_rate || !zones || !zone_count ||
        count > (UINT32_MAX - 16u) / 49u) return -1;
    *out = (afx_c_output_t){0};
    /* Per event at most 5 wait bytes + 44 event bytes; then the boundary wait,
     * the final wait and the LOOP at the end. */
    events = malloc(count * sizeof(*events)); stream = malloc(count * 49u + 16u);
    if (!events || !stream) goto failed;
    memcpy(events, input, count * sizeof(*events)); qsort(events, count, sizeof(*events), compare_control_event);
    for (uint32_t i = 0; i < count; ++i) {
        afx_c_event_t *source = &events[i];
        uint32_t cost = 0;
        if (source->tick > duration_ticks || (i && source->tick == events[i - 1].tick &&
                                               source->order == events[i - 1].order) ||
            source->channel >= AFX_MAX_FLOW_CHANNELS || (source->mask & ~AFX_FIELD_MASK)) goto failed;
        if (source->opcode == AFX_OP_NOTE) {
            if (source->setup >= zone_count) goto failed;
            cost = NOTE_WRITES;
        } else if (source->opcode == AFX_OP_PATCH) {
            if (!source->mask) goto failed;
            cost = afx_field_value_bytes(source->mask) / 2u;
        } else if (source->opcode == AFX_OP_KEYOFF) {
            if (source->mask) goto failed;
            cost = 1;
        } else if (source->opcode == AFX_OP_PARK) {
            if (source->mask || !i || i + 1u != count || source->tick != duration_ticks) goto failed;
        } else goto failed;
        /* Work beyond one executor pass continues in the next tick. Events keep
         * their order, so everything behind a moved event moves with it. */
        uint32_t tick = source->tick > previous ? source->tick : previous;
        if (tick != previous) commands = writes = 0;
        if (commands == AFX_EXECUTION_BUDGET_COMMANDS || cost > AFX_EXECUTION_BUDGET_WRITES - writes) {
            if (tick == UINT32_MAX) goto failed;
            ++tick; commands = writes = 0;
        }
        ++commands; writes += cost;
        cursor += encode_wait(stream + cursor, tick - previous); previous = tick;
        afx_event_t wire = {.opcode = source->opcode, .channel = source->channel,
                            .setup = source->setup, .mask = source->mask};
        wire.opcode = afx_compact_opcode(wire.opcode, wire.mask);
        uint16_t values[AFX_FIELD_COUNT]; uint32_t selected = 0, written = 0;
        for (uint32_t field = 0; field < AFX_FIELD_COUNT; ++field)
            if (source->mask & (1u << field)) values[selected++] = source->fields[field];
        if (afx_encode_event(stream + cursor, count * 49u + 6u - cursor, &wire, values, &written)) goto failed;
        cursor += written;
        if (source->channel + 1u > channels) channels = source->channel + 1u;
    }
    int controlled = events[count - 1u].opcode == AFX_OP_PARK;
    if (!controlled) {
        /* A burst moved past the authored end still plays before END or LOOP. */
        if (duration_ticks > previous) cursor += encode_wait(stream + cursor, duration_ticks - previous);
        stream[cursor++] = AFX_OP_END;
    }
    if (assemble_output(zones, zone_count, bank_zones, bank_zone_count, payloads,
                        stream, cursor, lanes, lane_channels, channels, tick_rate, controlled, out)) goto failed;
    free(events); free(stream); return 0;
failed:
    free(events); free(stream); afx_c_output_free(out); return -1;
}

/* Songs. A section's events, sorted and scheduled: sched holds each event's
 * tick after budget moves. head lists the work of the ticks its body events
 * use, for the tails of the sections a new-play join leads from. */
typedef struct { uint32_t tick, commands, writes; } tick_work_t;
typedef struct {
    afx_c_event_t *events;
    uint32_t *sched;
    uint32_t count, body_count; /* Events before the NEXT, then the tail. */
    tick_work_t *head;
    uint32_t head_count;
} song_section_t;

static uint32_t event_cost(const afx_c_event_t *event) {
    if (event->opcode == AFX_OP_NOTE) return NOTE_WRITES;
    if (event->opcode == AFX_OP_PATCH) return afx_field_value_bytes(event->mask) / 2u;
    return 1; /* KEYOFF, FREE */
}
/* The work at tick in a section's head (zero where it has none). */
static void head_work(const song_section_t *section, uint32_t tick, uint32_t *commands, uint32_t *writes) {
    uint32_t low = 0, high = section->head_count;
    *commands = *writes = 0;
    while (low < high) {
        uint32_t mid = (low + high) / 2u;
        if (section->head[mid].tick < tick) low = mid + 1u; else high = mid;
    }
    if (low < section->head_count && section->head[low].tick == tick) {
        *commands = section->head[low].commands;
        *writes = section->head[low].writes;
    }
}
/* Sorts and checks a section's events and schedules its body: events before
 * body_ticks (through it, for a continue join) at the per-tick budget, none
 * moved past it. */
static int song_section_body(const afx_c_section_t *source, uint32_t zone_count, song_section_t *section) {
    int keep_join_tick = source->join == AFX_JOIN_CONTINUE;
    if (!source->body_ticks || source->end_ticks < source->body_ticks || source->join > AFX_JOIN_CONTINUE ||
        (source->count && !source->events) || source->count > (UINT32_MAX - 64u) / 49u ||
        (keep_join_tick && source->end_ticks != source->body_ticks)) return -1;
    section->count = source->count;
    section->events = malloc((source->count ? source->count : 1u) * sizeof(*section->events));
    section->sched = malloc((source->count ? source->count : 1u) * sizeof(*section->sched));
    section->head = malloc((source->count ? source->count : 1u) * sizeof(*section->head));
    if (!section->events || !section->sched || !section->head) return -1;
    if (source->count) memcpy(section->events, source->events, source->count * sizeof(*section->events));
    qsort(section->events, source->count, sizeof(*section->events), compare_control_event);
    uint32_t previous = 0, commands = 0, writes = 0;
    section->body_count = 0;
    for (uint32_t i = 0; i < source->count; ++i) {
        const afx_c_event_t *event = &section->events[i];
        if ((i && event->tick == section->events[i - 1].tick && event->order == section->events[i - 1].order) ||
            event->channel >= AFX_MAX_FLOW_CHANNELS || (event->mask & ~AFX_FIELD_MASK)) return -1;
        if (event->opcode == AFX_OP_NOTE) { if (event->setup >= zone_count) return -1; }
        else if (event->opcode == AFX_OP_PATCH) { if (!event->mask) return -1; }
        else if (event->opcode == AFX_OP_KEYOFF || event->opcode == AFX_OP_FREE) { if (event->mask) return -1; }
        else return -1;
        int body = keep_join_tick ? event->tick <= source->body_ticks : event->tick < source->body_ticks;
        if (keep_join_tick && !body) return -1; /* A continue join has no tail. */
        if (!body) continue;
        uint32_t cost = event_cost(event);
        uint32_t tick = event->tick > previous ? event->tick : previous;
        if (tick != previous) commands = writes = 0;
        if (commands == AFX_EXECUTION_BUDGET_COMMANDS || cost > AFX_EXECUTION_BUDGET_WRITES - writes) {
            ++tick; commands = writes = 0;
        }
        /* Moved across the join, the body would change how the sections meet. */
        if (keep_join_tick ? tick > source->body_ticks : tick >= source->body_ticks) return -1;
        ++commands; writes += cost; previous = tick;
        section->sched[i] = tick;
        section->body_count = i + 1u;
        if (section->head_count && section->head[section->head_count - 1u].tick == tick) {
            section->head[section->head_count - 1u].commands = commands;
            section->head[section->head_count - 1u].writes = writes;
        } else section->head[section->head_count++] = (tick_work_t){tick, commands, writes};
    }
    return 0;
}
/* Schedules a new-play section's tail: wherever its events and the first
 * events of a section it leads to would together pass the budget, they move
 * later by whole ticks. */
static int song_section_tail(const afx_c_section_t *source, song_section_t *section,
                             const song_section_t *sections, const uint8_t *next, uint32_t section_count,
                             afx_c_output_t *out) {
    uint32_t previous = 0, commands = 0, writes = 0;
    for (uint32_t i = section->body_count; i < section->count; ++i) {
        const afx_c_event_t *event = &section->events[i];
        uint32_t cost = event_cost(event);
        uint32_t tick = event->tick > previous ? event->tick : previous;
        if (tick != previous) commands = writes = 0;
        for (;;) {
            /* This tick's tail work so far, with the busiest head it meets. */
            uint32_t head_commands = 0, head_writes = 0;
            for (uint32_t t = 0; t < section_count; ++t) {
                if (!next[t]) continue;
                uint32_t c, w;
                head_work(&sections[t], tick - source->body_ticks, &c, &w);
                if (c > head_commands) head_commands = c;
                if (w > head_writes) head_writes = w;
            }
            uint32_t used_commands = commands + head_commands, used_writes = writes + head_writes;
            if (used_commands < AFX_EXECUTION_BUDGET_COMMANDS && used_writes <= AFX_EXECUTION_BUDGET_WRITES &&
                cost <= AFX_EXECUTION_BUDGET_WRITES - used_writes)
                break;
            if (tick == UINT32_MAX) return -1;
            ++tick; commands = writes = 0;
        }
        if (tick > event->tick) { ++out->moved_events; out->moved_ticks += tick - event->tick; }
        ++commands; writes += cost; previous = tick;
        section->sched[i] = tick;
    }
    return 0;
}
/* The stream: the body, NEXT at body_ticks, the tail, END. */
static uint32_t song_section_stream(const afx_c_section_t *source, const song_section_t *section, uint8_t *stream) {
    uint32_t cursor = 0, previous = 0;
    for (uint32_t i = 0; i < section->count; ++i) {
        if (i == section->body_count) {
            cursor += encode_wait(stream + cursor, source->body_ticks - previous); previous = source->body_ticks;
            stream[cursor++] = AFX_OP_NEXT; stream[cursor++] = (uint8_t)source->join;
        }
        const afx_c_event_t *event = &section->events[i];
        cursor += encode_wait(stream + cursor, section->sched[i] - previous); previous = section->sched[i];
        afx_event_t wire = {.opcode = afx_compact_opcode(event->opcode, event->mask), .channel = event->channel,
                            .setup = event->setup, .mask = event->mask};
        uint16_t values[AFX_FIELD_COUNT]; uint32_t selected = 0, written = 0;
        for (uint32_t field = 0; field < AFX_FIELD_COUNT; ++field)
            if (event->mask & (1u << field)) values[selected++] = event->fields[field];
        if (afx_encode_event(stream + cursor, 64u, &wire, values, &written)) return 0;
        cursor += written;
    }
    if (section->body_count == section->count) {
        cursor += encode_wait(stream + cursor, source->body_ticks - previous); previous = source->body_ticks;
        stream[cursor++] = AFX_OP_NEXT; stream[cursor++] = (uint8_t)source->join;
    }
    if (source->end_ticks > previous) cursor += encode_wait(stream + cursor, source->end_ticks - previous);
    stream[cursor++] = AFX_OP_END;
    return cursor;
}

static int compile_song(const afx_c_section_t *sections, uint32_t section_count,
                        const uint16_t *order, uint32_t order_count, uint32_t loop_index,
                        const uint8_t *lanes, uint32_t lane_channels, uint32_t tick_rate,
                        const afx_c_zone_t *zones, uint32_t zone_count,
                        const afx_c_zone_t *bank_zones, uint32_t bank_zone_count,
                        const payloads_t *payloads, afx_c_output_t *out) {
    song_section_t *parts = NULL;
    uint8_t *next = NULL, *streams = NULL;
    uint32_t *offsets = NULL, *stream_at = NULL, *stream_bytes = NULL, capacity = 0, channels = 1;
    if (!out) return -1;
    *out = (afx_c_output_t){0};
    if (!sections || !section_count || section_count > UINT16_MAX || !order || !order_count ||
        order_count > AFX_SONG_MAX_ORDER || (loop_index != AFX_C_SONG_ENDS && loop_index >= order_count) ||
        !tick_rate || !zones || !zone_count || zone_count > UINT16_MAX || (lanes && !lane_channels)) return -1;
    for (uint32_t i = 0; i < order_count; ++i) if (order[i] >= section_count) return -1;
    parts = calloc(section_count, sizeof(*parts));
    next = calloc(section_count, 1);
    stream_at = calloc(section_count, sizeof(*stream_at));
    stream_bytes = calloc(section_count, sizeof(*stream_bytes));
    if (!parts || !next || !stream_at || !stream_bytes) goto failed;
    for (uint32_t i = 0; i < section_count; ++i) {
        if (song_section_body(&sections[i], zone_count, &parts[i])) goto failed;
        for (uint32_t e = 0; e < parts[i].count; ++e)
            if (parts[i].events[e].channel + 1u > channels) channels = parts[i].events[e].channel + 1u;
        if (sections[i].count > (UINT32_MAX - capacity - 64u) / 49u) goto failed;
        capacity += sections[i].count * 49u + 64u;
    }
    if (lanes && lane_channels < channels) goto failed;
    /* Each new-play section's tail meets the heads of the sections it leads to. */
    for (uint32_t i = 0; i < section_count; ++i) {
        if (sections[i].join != AFX_JOIN_NEW) continue;
        memset(next, 0, section_count);
        for (uint32_t position = 0; position < order_count; ++position) {
            if (order[position] != i) continue;
            uint32_t following = position + 1u == order_count ? loop_index : position + 1u;
            if (following != AFX_C_SONG_ENDS) next[order[following]] = 1;
        }
        if (song_section_tail(&sections[i], &parts[i], parts, next, section_count, out)) goto failed;
    }
    streams = malloc(capacity);
    if (!streams) goto failed;
    uint32_t used = 0;
    for (uint32_t i = 0; i < section_count; ++i) {
        stream_at[i] = used;
        stream_bytes[i] = song_section_stream(&sections[i], &parts[i], streams + used);
        if (!stream_bytes[i]) goto failed;
        used += stream_bytes[i];
    }
    /* The AFM: header, relocations, the bank list where there is more than
     * one bank (AFX_FLAG_BANKS), then the image, which ends with the bank
     * table the loader fills, as in an AFX. */
    if (assemble_bank(bank_zones, bank_zone_count, payloads, out, &offsets)) goto failed;
    uint32_t slots = payloads ? payloads->count : 1u, list = AFX_SONG_HEADER_BYTES + zone_count * RELOCATION_BYTES;
    uint32_t setups = AFX_SONG_IMAGE_HEADER_BYTES, lanes_at = setups + zone_count * AFX_SETUP_BYTES;
    uint32_t table = lanes_at + (lanes ? (channels + 3u) & ~3u : 0);
    uint32_t order_at = table + section_count * AFX_SONG_SECTION_BYTES;
    uint32_t streams_at = (order_at + order_count * 2u + 3u) & ~3u;
    uint32_t image_bytes = slots > 1u ? AFX_BANK_TABLE_OFFSET(streams_at + used) + AFX_BANK_TABLE_BYTES
                                      : streams_at + used;
    uint32_t image_at = align32(slots > 1u ? list + 4u + 8u * (slots - 1u) : list);
    out->afm_bytes = image_at + image_bytes;
    out->afm = calloc(1, out->afm_bytes);
    if (!out->afm) goto failed;
    uint8_t *afm = out->afm, *image = afm + image_at;
    if (write_setups(zones, zone_count, bank_zones, bank_zone_count, offsets, image, setups,
                     afm + AFX_SONG_HEADER_BYTES)) goto failed;
    if (lanes) memcpy(image + lanes_at, lanes, channels);
    for (uint32_t i = 0; i < section_count; ++i) {
        afx_write32(image + table + i * 12u, streams_at + stream_at[i]);
        afx_write32(image + table + i * 12u + 4u, stream_bytes[i]);
        afx_write32(image + table + i * 12u + 8u, sections[i].body_ticks);
    }
    for (uint32_t i = 0; i < order_count; ++i) afx_write16(image + order_at + i * 2u, order[i]);
    memcpy(image + streams_at, streams, used);
    afx_write32(image, section_count); afx_write32(image + 4, order_count);
    afx_write32(image + 8, loop_index == AFX_C_SONG_ENDS ? AFX_SONG_NO_LOOP : loop_index);
    afx_write32(image + 12, table); afx_write32(image + 16, order_at);
    afx_write32(image + 20, streams_at); afx_write32(image + 24, used); afx_write32(image + 28, channels);
    afx_write32(afm, AFX_SONG_MAGIC); afx_write32(afm + 4, AFX_SONG_VERSION);
    afx_write32(afm + 8, out->afm_bytes);
    afx_write32(afm + 12, AFX_FLAG_MUSIC | (lanes ? AFX_FLAG_LANES : 0) | (slots > 1u ? AFX_FLAG_BANKS : 0));
    afx_write32(afm + 16, image_at); afx_write32(afm + 20, image_bytes);
    afx_write32(afm + 24, zone_count); afx_write32(afm + 28, AFX_SONG_HEADER_BYTES);
    if (slots > 1u) {
        afx_write32(afm + 32, list); afx_write32(afm + list, slots - 1u);
        for (uint32_t slot = 1; slot < slots; ++slot) {
            uint32_t low, high;
            afx_c_payload_identity(&payloads->list[slot], &low, &high);
            afx_write32(afm + list + slot * 8u - 4u, low); afx_write32(afm + list + slot * 8u, high);
        }
    }
    afx_write32(afm + 36, afx_read32(out->afb + 8)); afx_write32(afm + 40, afx_read32(out->afb + 12));
    afx_write32(afm + 44, channels);
    afx_write32(afm + 52, tick_rate); afx_write32(afm + 56, 1);
    afx_write32(afm + 64, afx_control_id(image, image_bytes));
    /* AICAflow plays it through: the pool and the work of both executors in a tick. */
    afx_validation_profile_t work;
    uint32_t measured_channels, voices;
    if (afx_song_measure(afm, out->afm_bytes, &work, &measured_channels, &voices) ||
        measured_channels != channels || !work.peak_commands) goto failed;
    afx_write32(afm + 48, voices);
    afx_write32(afm + 60, AFX_WORK_PROFILE(work.peak_commands, work.peak_register_writes));
    if (afx_song_validate(afm, out->afm_bytes, NULL)) goto failed;
    for (uint32_t i = 0; i < section_count; ++i) { free(parts[i].events); free(parts[i].sched); free(parts[i].head); }
    free(parts); free(next); free(streams); free(offsets); free(stream_at); free(stream_bytes);
    return 0;
failed:
    for (uint32_t i = 0; parts && i < section_count; ++i) {
        free(parts[i].events); free(parts[i].sched); free(parts[i].head);
    }
    free(parts); free(next); free(streams); free(offsets); free(stream_at); free(stream_bytes);
    afx_c_output_free(out);
    return -1;
}
int afx_c_compile_song(const afx_c_section_t *sections, uint32_t section_count,
                       const uint16_t *order, uint32_t order_count, uint32_t loop_index,
                       uint32_t tick_rate, const afx_c_zone_t *zones, uint32_t zone_count,
                       afx_c_output_t *out) {
    return compile_song(sections, section_count, order, order_count, loop_index, NULL, 0, tick_rate,
                        zones, zone_count, zones, zone_count, NULL, out);
}
int afx_c_compile_song_lanes(const afx_c_section_t *sections, uint32_t section_count,
                             const uint16_t *order, uint32_t order_count, uint32_t loop_index,
                             const uint8_t *lanes, uint32_t lane_channels,
                             uint32_t tick_rate, const afx_c_zone_t *zones, uint32_t zone_count,
                             afx_c_output_t *out) {
    if (!lanes) return -1;
    return compile_song(sections, section_count, order, order_count, loop_index, lanes, lane_channels,
                        tick_rate, zones, zone_count, zones, zone_count, NULL, out);
}
int afx_c_compile_song_payload_lanes(const afx_c_section_t *sections, uint32_t section_count,
                                     const uint16_t *order, uint32_t order_count, uint32_t loop_index,
                                     uint32_t tick_rate, const afx_c_zone_t *zones, uint32_t zone_count,
                                     const afx_c_payload_t *payloads, uint32_t payload_count,
                                     const uint8_t *lanes, uint32_t lane_channels, afx_c_output_t *out) {
    if (out) *out = (afx_c_output_t){0};
    if (!payloads || !payload_count || !lanes) return -1;
    for (uint32_t i = 0; i < lane_channels; ++i)
        if (lanes[i] >= AFX_MAX_FLOW_CHANNELS) return -1;
    const payloads_t list = {payloads, payload_count};
    return compile_song(sections, section_count, order, order_count, loop_index, lanes, lane_channels,
                        tick_rate, zones, zone_count, zones, zone_count, &list, out);
}

int afx_c_compile_events(const afx_c_event_t *input, uint32_t count,
                         uint32_t duration_ticks, uint32_t tick_rate,
                         const afx_c_zone_t *zones, uint32_t zone_count,
                         afx_c_output_t *out) {
    return compile_events(input, count, duration_ticks, tick_rate, zones, zone_count,
                          zones, zone_count, NULL, NULL, 0, out);
}

int afx_c_compile_events_payload(const afx_c_event_t *input, uint32_t count,
                                 uint32_t duration_ticks, uint32_t tick_rate,
                                 const afx_c_zone_t *zones, uint32_t zone_count,
                                 const afx_c_payload_t *payloads, uint32_t payload_count,
                                 afx_c_output_t *out) {
    if (!payloads || !payload_count) return -1;
    const payloads_t list = {payloads, payload_count};
    return compile_events(input, count, duration_ticks, tick_rate, zones, zone_count,
                          zones, zone_count, &list, NULL, 0, out);
}

int afx_c_compile_events_payload_lanes(const afx_c_event_t *input, uint32_t count,
                                       uint32_t duration_ticks, uint32_t tick_rate,
                                       const afx_c_zone_t *zones, uint32_t zone_count,
                                       const afx_c_payload_t *payloads, uint32_t payload_count,
                                       const uint8_t *lanes, uint32_t lane_channels,
                                       afx_c_output_t *out) {
    if (!payloads || !payload_count || !lanes) return -1;
    for (uint32_t i = 0; i < lane_channels; ++i)
        if (lanes[i] >= AFX_MAX_FLOW_CHANNELS) return -1;
    const payloads_t list = {payloads, payload_count};
    return compile_events(input, count, duration_ticks, tick_rate, zones, zone_count,
                          zones, zone_count, &list, lanes, lane_channels, out);
}

int afx_c_compile_sample(const afx_c_note_t *notes, uint32_t count,
                         uint32_t tick_rate, const afx_c_sample_t *sample,
                         afx_c_output_t *out) {
    if (!sample) return -1;
    const afx_c_zone_t zone = {.sample = *sample, .key_max = 127, .velocity_max = 127};
    return afx_c_compile_zones(notes, count, tick_rate, &zone, 1, out);
}

int afx_c_compile_sine(const afx_c_note_t *notes, uint32_t count,
                       uint32_t tick_rate, afx_c_output_t *out) {
    uint8_t pcm[SINE_FRAMES * 2];
    for (uint32_t i = 0; i < SINE_FRAMES; ++i) {
        int16_t value = (int16_t)(sin(6.28318530717958647692 * i / SINE_FRAMES) * 28000.0);
        afx_write16(pcm + 2 * i, (uint16_t)value);
    }
    const afx_c_sample_t sample = {pcm, sizeof(pcm), SINE_FRAMES, AFX_PCM16, 69, 1,
                                   0, SINE_FRAMES - 1, 0, 44100};
    return afx_c_compile_sample(notes, count, tick_rate, &sample, out);
}

/* ---------------------------------------------------------------- sample reach
 * AICA envelope timing (ms for a full 0..1023 sweep at an effective rate), as the
 * AICA documents it: attack, then decay and release. */
static const double reach_attack_ms[64] = {100000,100000,8100,6900,6000,4800,4000,3400,3000,
    2400,2000,1700,1500,1200,1000,860,760,600,500,430,380,300,250,220,190,150,130,
    110,95,76,63,55,47,38,31,27,24,19,15,13,12,9.4,7.9,6.8,6,4.7,3.8,3.4,3,2.4,2,
    1.8,1.6,1.3,1.1,.93,.85,.65,.53,.44,.4,.35,0,0};
static const double reach_decay_ms[64] = {100000,100000,118200,101300,88600,70900,59100,50700,
    44300,35500,29600,25300,22200,17700,14800,12700,11100,8900,7400,6300,5500,4400,
    3700,3200,2800,2200,1800,1600,1400,1100,920,790,690,550,460,390,340,270,230,200,
    170,140,110,98,85,68,57,49,43,34,28,25,22,18,14,12,11,8.5,7.1,6.1,5.4,4.3,3.6,3.1};
static const double reach_plfo_cents[8] = {0, 7, 13.5, 27, 55, 112, 230, 494};

static int reach_rate(uint16_t dr, uint16_t pitch, uint32_t rate) {
    if (!rate) return 0;
    int base = 0, krs = (dr >> 10) & 15;
    if (krs != 15) { int octave = (pitch >> 11) & 15; if (octave & 8) octave -= 16; base = octave + 2 * krs + ((pitch >> 9) & 1); }
    int r = base + 2 * (int)rate; return r < 0 ? 0 : r > 63 ? 63 : r;
}

/* Milliseconds from key-on (or from key-off, with keyed_off) until the envelope
 * is fully down, each stage taken from full level so never early; < 0: it holds. */
static double reach_life_ms(uint16_t ad, uint16_t dr, uint16_t pitch, int keyed_off) {
    if (keyed_off) { int rr = reach_rate(dr, pitch, dr & 31); return rr < 2 ? -1.0 : reach_decay_ms[rr]; }
    int ar = reach_rate(dr, pitch, ad & 31), d1 = reach_rate(dr, pitch, (ad >> 6) & 31), d2 = reach_rate(dr, pitch, (ad >> 11) & 31);
    double level = ((dr >> 5) & 31) * 32.0, ms = ar < 2 ? 0 : reach_attack_ms[ar];
    if (level > 0) { if (d1 < 2) return -1.0; ms += reach_decay_ms[d1] * level / 1024.0; }
    if (level < 1023.0) { if (d2 < 2) return -1.0; ms += reach_decay_ms[d2] * (1023.0 - level) / 1024.0; }
    return ms;
}

static double reach_ratio(uint16_t pitch, uint16_t lfo) {
    int octave = (pitch >> 11) & 15; if (octave & 8) octave -= 16;
    return ldexp(1.0 + (pitch & 1023) / 1024.0, octave) * pow(2.0, reach_plfo_cents[(lfo >> 5) & 7] / 1200.0);
}

typedef struct { uint32_t zone, start; double ratio; uint16_t ad, dr, pitch, lfo; uint8_t whole; } reach_voice_t;

static void reach_close(const reach_voice_t *v, uint32_t until, int has_until, uint32_t keyoff, int keyed_off,
                        uint32_t tick_rate, const afx_c_zone_t *zones, uint32_t *reach) {
    const afx_c_sample_t *sample = &zones[v->zone].sample;
    double ms = -1.0;
    double life = reach_life_ms(v->ad, v->dr, v->pitch, keyed_off);
    if (life >= 0) ms = ((keyed_off ? keyoff : v->start) - v->start) * 1000.0 / tick_rate + life;
    if (has_until) { double cut = (until - v->start) * 1000.0 / tick_rate; if (ms < 0 || cut < ms) ms = cut; }
    uint32_t frames = sample->frames;
    if (ms >= 0 && !v->whole) {
        double rate = sample->sample_rate ? sample->sample_rate : 44100.0;
        double read = ceil(v->ratio * rate * (ms + 1.0) / 1000.0) + 4.0; /* the interpolator's next frame, and a tick's rounding */
        if (read < frames && (!sample->loop || read < sample->loop_start)) frames = (uint32_t)read;
    }
    if (frames > reach[v->zone]) reach[v->zone] = frames;
}

int afx_c_sample_reach(const afx_c_event_t *events, uint32_t count, const afx_c_zone_t *zones, uint32_t zone_count,
                       uint32_t tick_rate, uint32_t *reach) {
    if ((!events && count) || !zones || !reach || !tick_rate) return -1;
    reach_voice_t voice[AFX_MAX_FLOW_CHANNELS]; uint8_t live[AFX_MAX_FLOW_CHANNELS] = {0}, off[AFX_MAX_FLOW_CHANNELS] = {0};
    uint32_t keyoff[AFX_MAX_FLOW_CHANNELS] = {0};
    for (uint32_t i = 0; i < count; ++i) {
        const afx_c_event_t *e = &events[i]; uint8_t c = e->channel;
        if (c >= AFX_MAX_FLOW_CHANNELS) return -1;
        if (e->opcode == AFX_OP_NOTE) {
            if (e->setup >= zone_count) return -1;
            if (live[c]) reach_close(&voice[c], e->tick, 1, keyoff[c], off[c], tick_rate, zones, reach);
            /* The AICA ignores a key-on for a voice still keyed on: such a NOTE does not restart its sample but
             * goes on reading from where the voice was, so it may read anywhere in it. */
            const uint8_t held = live[c] && !off[c];
            const afx_c_zone_t *z = &zones[e->setup];
            uint16_t word[AFX_FIELD_COUNT];
            for (int f = 0; f < AFX_FIELD_COUNT; ++f)
                word[f] = (e->mask & (1u << f)) ? e->fields[f] : (z->setup_mask & (1u << f)) ? z->setup[f] : e->fields[f];
            voice[c] = (reach_voice_t){e->setup, e->tick, 0, word[AFX_FIELD_ENV_AD], word[AFX_FIELD_ENV_DR], word[AFX_FIELD_PITCH], word[AFX_FIELD_LFO], held};
            voice[c].ratio = reach_ratio(voice[c].pitch, voice[c].lfo);
            live[c] = 1; off[c] = 0;
        } else if (live[c] && e->opcode == AFX_OP_PATCH) {
            reach_voice_t *v = &voice[c];
            if (e->mask & (1u << AFX_FIELD_ENV_AD)) v->ad = e->fields[AFX_FIELD_ENV_AD];
            if (e->mask & (1u << AFX_FIELD_ENV_DR)) v->dr = e->fields[AFX_FIELD_ENV_DR];
            if (e->mask & (1u << AFX_FIELD_LFO)) v->lfo = e->fields[AFX_FIELD_LFO];
            if (e->mask & (1u << AFX_FIELD_PITCH)) v->pitch = e->fields[AFX_FIELD_PITCH];
            double r = reach_ratio(v->pitch, v->lfo); if (r > v->ratio) v->ratio = r;
        } else if (live[c] && e->opcode == AFX_OP_KEYOFF && !off[c]) { off[c] = 1; keyoff[c] = e->tick; }
    }
    for (uint32_t c = 0; c < AFX_MAX_FLOW_CHANNELS; ++c)
        if (live[c]) reach_close(&voice[c], 0, 0, keyoff[c], off[c], tick_rate, zones, reach);
    return 0;
}

uint32_t afx_c_trim_zones(afx_c_zone_t *zones, uint32_t zone_count, const uint32_t *reach) {
    uint32_t saved = 0;
    for (uint32_t i = 0; i < zone_count; ++i) {
        afx_c_sample_t *s = &zones[i].sample;
        uint32_t keep = 0, first = 1;
        for (uint32_t j = 0; j < zone_count; ++j) /* every zone on this sample: the furthest of them */
            if (zones[j].sample.data == s->data) { if (j < i) first = 0; if (reach[j] > keep) keep = reach[j]; }
        if (!keep || keep >= s->frames || s->format == AFX_ADPCM) continue;
        keep = (keep + 3u) & ~3u; if (keep >= s->frames) continue;
        if (first) saved += s->frames - keep;
    }
    for (uint32_t i = 0; i < zone_count; ++i) { /* apply after measuring, so shared samples measure alike */
        afx_c_sample_t *s = &zones[i].sample; uint32_t keep = 0;
        for (uint32_t j = 0; j < zone_count; ++j) if (zones[j].sample.data == s->data && reach[j] > keep) keep = reach[j];
        if (!keep || keep >= s->frames || s->format == AFX_ADPCM) continue;
        keep = (keep + 3u) & ~3u; if (keep >= s->frames) continue;
        s->frames = keep; s->bytes = s->format == AFX_PCM16 ? keep * 2u : keep;
        if (s->loop_end >= keep) s->loop_end = (uint16_t)(keep - 1u);
        if (s->loop_start > s->loop_end) s->loop_start = s->loop_end;
    }
    return saved;
}

/* ---------------------------------------------------------------- sections from a timeline */
typedef struct {
    uint32_t start, last, cut, keyoff, first; /* ticks; cut/keyoff UINT32_MAX for none; first: its NOTE */
    uint16_t ad, dr, pitch; uint8_t channel;
} split_voice_t;

/* When the voice's envelope is 60 dB down, each stage taken from full level; UINT32_MAX when it holds. */
static uint32_t split_quiet(const split_voice_t *v, uint32_t keyoff) {
    const double quiet = 640.0;
    if (keyoff != UINT32_MAX) {
        int rr = reach_rate(v->dr, v->pitch, v->dr & 31);
        if (rr < 2) return UINT32_MAX;
        return keyoff + (uint32_t)ceil(reach_decay_ms[rr] * quiet / 1024.0) + 1u;
    }
    int ar = reach_rate(v->dr, v->pitch, v->ad & 31), d1 = reach_rate(v->dr, v->pitch, (v->ad >> 6) & 31);
    int d2 = reach_rate(v->dr, v->pitch, (v->ad >> 11) & 31);
    double level = ((v->dr >> 5) & 31) * 32.0, ms = ar < 2 ? 0 : reach_attack_ms[ar];
    if (level >= quiet) { if (d1 < 2) return UINT32_MAX; ms += reach_decay_ms[d1] * quiet / 1024.0; }
    else {
        if (level > 0) { if (d1 < 2) return UINT32_MAX; ms += reach_decay_ms[d1] * level / 1024.0; }
        if (d2 < 2) return UINT32_MAX;
        ms += reach_decay_ms[d2] * (quiet - level) / 1024.0;
    }
    return v->start + (uint32_t)ceil(ms) + 1u;
}

typedef struct { uint32_t index, tick; uint8_t opcode, channel; } split_item_t; /* index UINT32_MAX: made here */

static int compare_split_items(const void *a, const void *b) {
    const split_item_t *x = a, *y = b;
    if (x->tick != y->tick) return x->tick < y->tick ? -1 : 1;
    uint32_t xi = x->index == UINT32_MAX ? UINT32_MAX - 1u : x->index, yi = y->index == UINT32_MAX ? UINT32_MAX - 1u : y->index;
    if (xi != yi) return xi < yi ? -1 : 1;
    return (x->opcode > y->opcode) - (x->opcode < y->opcode); /* KEYOFF before FREE */
}

/* The section the order goes on to after window w (-1: none or several). */
static int split_next(uint32_t w, const uint16_t *order, uint32_t order_count, uint32_t loop_index) {
    int next = -1;
    for (uint32_t k = 0; k < order_count; ++k) {
        if (order[k] != w) continue;
        int after = k + 1u < order_count ? order[k + 1u] : loop_index != AFX_C_SONG_ENDS ? order[loop_index] : -2;
        if (after == -2 || (next >= 0 && after != next)) return -1;
        next = after;
    }
    return next;
}

int afx_c_split_sections(const afx_c_event_t *events, uint32_t count, uint32_t end_tick,
                         const afx_c_zone_t *zones, uint32_t zone_count,
                         const afx_c_window_t *windows, uint32_t window_count,
                         const uint16_t *order, uint32_t order_count, uint32_t loop_index,
                         afx_c_event_t **out_events, afx_c_section_t *out_sections, afx_c_split_report_t *report) {
    if (!events || !count || !zones || !windows || !window_count || window_count > AFX_C_MAX_SECTIONS || !order ||
        !order_count || !out_events || !out_sections || (loop_index != AFX_C_SONG_ENDS && loop_index >= order_count))
        return -1;
    *out_events = NULL;
    if (report) *report = (afx_c_split_report_t){0};
    for (uint32_t k = 0; k < order_count; ++k) if (order[k] >= window_count) return -1;
    for (uint32_t w = 0; w < window_count; ++w) {
        const afx_c_window_t *a = &windows[w];
        if (a->end <= a->start || (a->overlap && a->overlap <= a->end) || a->join > AFX_JOIN_CONTINUE ||
            (a->join == AFX_JOIN_CONTINUE && a->overlap)) return -1;
        for (uint32_t v = 0; v < w; ++v) if (a->start < windows[v].end && windows[v].start < a->end) return -1;
    }
    int status = -1;
    split_voice_t *voices = calloc(count + 1u, sizeof(*voices));
    uint32_t *owner = malloc((count + 1u) * sizeof(*owner)), voice_count = 0, current[AFX_MAX_FLOW_CHANNELS];
    uint8_t *section_of = NULL, continued[AFX_C_MAX_SECTIONS] = {0};
    split_item_t *items = NULL; afx_c_event_t *all = NULL;
    for (uint32_t c = 0; c < AFX_MAX_FLOW_CHANNELS; ++c) current[c] = UINT32_MAX;
    if (!voices || !owner) goto done;
    for (uint32_t e = 0; e < count; ++e) {
        const afx_c_event_t *event = &events[e]; uint8_t c = event->channel; owner[e] = UINT32_MAX;
        if (c >= AFX_MAX_FLOW_CHANNELS || (e && event->tick < events[e - 1u].tick)) goto done;
        if (event->opcode == AFX_OP_NOTE) {
            if (event->setup >= zone_count) goto done;
            const afx_c_zone_t *z = &zones[event->setup]; uint16_t word[AFX_FIELD_COUNT];
            for (int f = 0; f < AFX_FIELD_COUNT; ++f)
                word[f] = (event->mask & (1u << f)) ? event->fields[f] : (z->setup_mask & (1u << f)) ? z->setup[f] : event->fields[f];
            if (current[c] != UINT32_MAX) voices[current[c]].cut = event->tick;
            current[c] = voice_count;
            voices[voice_count++] = (split_voice_t){event->tick, event->tick, UINT32_MAX, UINT32_MAX, e,
                word[AFX_FIELD_ENV_AD], word[AFX_FIELD_ENV_DR], word[AFX_FIELD_PITCH], c};
        }
        if (current[c] == UINT32_MAX) continue;
        split_voice_t *v = &voices[current[c]]; owner[e] = current[c]; v->last = event->tick;
        if (event->opcode == AFX_OP_KEYOFF && v->keyoff == UINT32_MAX) v->keyoff = event->tick;
        if (event->opcode == AFX_OP_PATCH) {
            if (event->mask & (1u << AFX_FIELD_ENV_AD)) v->ad = event->fields[AFX_FIELD_ENV_AD];
            if (event->mask & (1u << AFX_FIELD_ENV_DR)) v->dr = event->fields[AFX_FIELD_ENV_DR];
            if (event->mask & (1u << AFX_FIELD_PITCH)) v->pitch = event->fields[AFX_FIELD_PITCH];
        }
    }
    /* Which window each voice belongs to: the one its NOTE starts in, or, in an overlap, the window before it
     * when the note is no copy of one at the same place in the opening of the window the order goes on to. */
    section_of = malloc(voice_count + 1u);
    if (!section_of) goto done;
    /* A window entered by a continue join plays on with the voices before it: it also takes their events. */
    for (uint32_t k = 0; k < order_count; ++k) {
        if (k && windows[order[k - 1u]].join == AFX_JOIN_CONTINUE) continued[order[k]] = 1;
        if (k == loop_index && windows[order[order_count - 1u]].join == AFX_JOIN_CONTINUE) continued[order[k]] = 1;
    }
    for (uint32_t i = 0; i < voice_count; ++i) {
        split_voice_t *v = &voices[i]; section_of[i] = 0xff;
        for (uint32_t w = 0; w < window_count; ++w) if (v->start >= windows[w].start && v->start < windows[w].end) section_of[i] = (uint8_t)w;
        for (uint32_t w = 0; w < window_count && section_of[i] == 0xff; ++w) {
            const afx_c_window_t *a = &windows[w];
            if (!a->overlap || v->start < a->end || v->start >= a->overlap) continue;
            int next = split_next(w, order, order_count, loop_index);
            if (next < 0) goto done;
            const afx_c_event_t *note = &events[v->first]; int copy = 0;
            uint32_t span = a->overlap - a->end, base = windows[next].start;
            for (uint32_t j = 0; j < voice_count && !copy; ++j) {
                const split_voice_t *x = &voices[j]; const afx_c_event_t *other = &events[x->first];
                if (x->start < base || x->start >= base + span) continue;
                uint32_t at = x->start - base + a->end;
                copy = at + 15u >= v->start && at <= v->start + 15u && other->setup == note->setup &&
                       !memcmp(other->fields, note->fields, sizeof(note->fields));
            }
            if (!copy) section_of[i] = (uint8_t)w;
        }
    }
    uint32_t capacity = count * 2u + 4096u, n = 0, first[AFX_C_MAX_SECTIONS + 1], body[AFX_C_MAX_SECTIONS], last[AFX_C_MAX_SECTIONS];
    items = malloc(capacity * sizeof(*items));
    if (!items) goto done;
    for (uint32_t w = 0; w < window_count; ++w) {
        const afx_c_window_t *a = &windows[w];
        first[w] = n; body[w] = a->end - a->start; last[w] = body[w];
        uint32_t last_voice[AFX_MAX_FLOW_CHANNELS]; for (uint32_t c = 0; c < AFX_MAX_FLOW_CHANNELS; ++c) last_voice[c] = UINT32_MAX;
        for (uint32_t e = 0; e < count; ++e) {
            if (owner[e] == UINT32_MAX) continue;
            uint32_t t = events[e].tick, s = section_of[owner[e]];
            int mine = a->join == AFX_JOIN_CONTINUE ? t >= a->start && t < a->end
                     : s == w || (continued[w] && t >= a->start && t < a->end && voices[owner[e]].start < a->start);
            if (!mine) continue;
            if (n + 2u >= capacity) goto done;
            items[n++] = (split_item_t){e, t - a->start, events[e].opcode, events[e].channel};
            if (events[e].opcode == AFX_OP_NOTE && s == w) last_voice[events[e].channel] = owner[e];
        }
        if (a->join == AFX_JOIN_NEW)
            for (uint32_t i = 0; i < voice_count; ++i) {
                if (section_of[i] != w) continue;
                split_voice_t *v = &voices[i];
                /* Taken after the body by another play's note (or never): key it off there if it still sounds. */
                uint32_t cut = v->cut != UINT32_MAX ? v->cut : end_tick, keyoff = v->keyoff;
                if (keyoff == UINT32_MAX && cut >= a->end && split_quiet(v, UINT32_MAX) > cut) {
                    if (n + 2u >= capacity || cut < a->start) goto done;
                    items[n++] = (split_item_t){UINT32_MAX, cut - a->start, AFX_OP_KEYOFF, v->channel}; keyoff = cut;
                    if (report) ++report->keyoffs;
                }
                if (last_voice[v->channel] == i) {
                    uint32_t quiet = split_quiet(v, keyoff);
                    if (quiet == UINT32_MAX) goto done; /* a voice that never ends cannot be given back */
                    if (quiet < v->last + 1u) quiet = v->last + 1u;
                    items[n++] = (split_item_t){UINT32_MAX, quiet - a->start, AFX_OP_FREE, v->channel};
                    if (report) ++report->frees;
                }
            }
        qsort(items + first[w], n - first[w], sizeof(*items), compare_split_items);
        for (uint32_t k = first[w]; k < n; ++k) if (items[k].tick + 1u > last[w]) last[w] = items[k].tick + 1u;
        if (a->join == AFX_JOIN_CONTINUE && last[w] != body[w]) goto done;
    }
    first[window_count] = n;
    all = calloc(n + 1u, sizeof(*all));
    if (!all) goto done;
    for (uint32_t k = 0; k < n; ++k) {
        if (items[k].index != UINT32_MAX) all[k] = events[items[k].index];
        else { all[k].opcode = items[k].opcode; all[k].channel = items[k].channel; }
        all[k].tick = items[k].tick; all[k].order = k;
    }
    for (uint32_t w = 0; w < window_count; ++w) {
        out_sections[w] = (afx_c_section_t){all + first[w], first[w + 1] - first[w], body[w], last[w], windows[w].join};
        if (report) report->tail_ticks[w] = last[w] - body[w];
    }
    *out_events = all; all = NULL; status = 0;
done:
    free(voices); free(owner); free(section_of); free(items); free(all);
    return status;
}

int afx_c_compile_windows(const afx_c_event_t *events, uint32_t count, uint32_t end_tick,
                          afx_c_zone_t *zones, uint32_t zone_count,
                          const afx_c_window_t *windows, uint32_t window_count,
                          const uint16_t *order, uint32_t order_count, uint32_t loop_index, int trim,
                          int (*prepare)(afx_c_zone_t *templates, uint32_t template_count, void *user), void *user,
                          const afx_c_zone_t *bank_zones, uint32_t bank_zone_count,
                          uint32_t tick_rate, afx_c_output_t *out, afx_c_split_report_t *report) {
    afx_c_event_t *split = NULL, *optimized = NULL; afx_c_zone_t *templates = NULL; uint32_t template_count = 0, total = 0;
    afx_c_section_t sections[AFX_C_MAX_SECTIONS]; afx_c_split_report_t local; int status = -1;
    if (!out) return -1;
    *out = (afx_c_output_t){0};
    if (!report) report = &local;
    if (afx_c_split_sections(events, count, end_tick, zones, zone_count, windows, window_count, order, order_count,
                             loop_index, &split, sections, report)) return -1;
    for (uint32_t w = 0; w < window_count; ++w) total += sections[w].count;
    if (trim) { /* each section on its own channels: what it reads of each sample */
        uint32_t *reach = calloc(zone_count, sizeof(*reach));
        if (!reach) goto done;
        for (uint32_t w = 0; w < window_count; ++w)
            if (afx_c_sample_reach(sections[w].events, sections[w].count, zones, zone_count, tick_rate, reach)) { free(reach); goto done; }
        report->trimmed = afx_c_trim_zones(zones, zone_count, reach); free(reach);
    }
    if (afx_c_optimize_events(split, total, zones, zone_count, &optimized, &templates, &template_count)) goto done;
    if (prepare && prepare(templates, template_count, user)) goto done;
    for (uint32_t w = 0, at = 0; w < window_count; at += sections[w++].count) sections[w].events = optimized + at;
    if (compile_song(sections, window_count, order, order_count, loop_index, NULL, 0, tick_rate, templates, template_count,
                     bank_zones ? bank_zones : templates, bank_zones ? bank_zone_count : template_count, NULL,
                     out)) goto done;
    status = 0;
done:
    free(split); free(optimized); free(templates);
    if (status) afx_c_output_free(out);
    return status;
}
