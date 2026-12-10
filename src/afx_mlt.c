/* afx_mlt: the sequences of Manatee MLT files as AICAflow flows.
 *
 *   afx_mlt [--list] OUTPUT_DIR INPUT.MLT [MORE.MLT ...]
 *
 * Each sequence of each input's sequence banks becomes OUTPUT_DIR/STEM_B_N.afx,
 * or STEM_B_N.afm, a song, where it loops forever, STEM the input's name
 * without its extension, B the sequence bank and N the sequence, bound to the
 * program banks its channels select: for each number, the input's own bank,
 * else the next input's that has one, from the input on and round. A flow
 * binds up to four, in that order. Each goes to OUTPUT_DIR/STEM_smpbB.afb, byte
 * for byte, STEM being the name of the input that holds it. --list writes
 * nothing and only reports. */
#include "afx_mlt_c.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { UNITS_MOST = 256, NAME_MOST = 4096 };

typedef struct {
    const char *path;
    char stem[256];
    uint8_t *data;
    uint32_t bytes;
    afx_mlt_unit_t units[UNITS_MOST];
    uint32_t unit_count;
} input_t;

static int read_file(const char *path, uint8_t **data, uint32_t *bytes) {
    FILE *file = fopen(path, "rb");
    long size;
    if (!file) return -1;
    if (fseek(file, 0, SEEK_END) || (size = ftell(file)) < 0 || size > (long)UINT32_MAX ||
        fseek(file, 0, SEEK_SET)) { fclose(file); return -1; }
    *data = malloc((size_t)size + 1u);
    *bytes = (uint32_t)size;
    int ok = *data && fread(*data, 1, (size_t)size, file) == (size_t)size;
    fclose(file);
    return ok ? 0 : -1;
}

static int write_file(const char *path, const uint8_t *data, uint32_t bytes) {
    FILE *file = fopen(path, "wb");
    if (!file) return -1;
    int ok = fwrite(data, 1, bytes, file) == bytes;
    return fclose(file) == 0 && ok ? 0 : -1;
}

static void stem_of(const char *path, char *stem, size_t room) {
    const char *name = strrchr(path, '/');
    name = name ? name + 1 : path;
    snprintf(stem, room, "%s", name);
    char *dot = strrchr(stem, '.');
    if (dot && dot != stem) *dot = 0;
}

int main(int argc, char **argv) {
    int list = argc > 1 && !strcmp(argv[1], "--list");
    int first = list ? 2 : 1, status = 0;
    if (argc - first < 2) {
        fprintf(stderr, "usage: afx_mlt [--list] OUTPUT_DIR INPUT.MLT [MORE.MLT ...]\n");
        return 2;
    }
    const char *output = argv[first];
    int count = argc - first - 1;
    input_t *inputs = calloc((size_t)count, sizeof(*inputs));
    afx_mlt_unit_t *banks = calloc((size_t)count * UNITS_MOST, sizeof(*banks));
    /* the input that holds each of banks */
    int *owners = calloc((size_t)count * UNITS_MOST, sizeof(*owners));
    /* each program bank written: by input and bank number */
    uint8_t *written = calloc((size_t)count * 256u, 1);
    if (!inputs || !banks || !owners || !written) return 1;
    for (int i = 0; i < count; ++i) {
        input_t *in = &inputs[i];
        in->path = argv[first + 1 + i];
        stem_of(in->path, in->stem, sizeof(in->stem));
        int units;
        if (read_file(in->path, &in->data, &in->bytes) ||
            (units = afx_mlt_units(in->data, in->bytes, in->units, UNITS_MOST)) < 0 || units > UNITS_MOST) {
            fprintf(stderr, "afx_mlt: %s is no MLT\n", in->path);
            return 1;
        }
        in->unit_count = (uint32_t)units;
    }
    for (int i = 0; i < count; ++i) {
        input_t *in = &inputs[i];
        /* the input's own program banks first, then the next inputs', round */
        uint32_t bank_count = 0;
        for (int j = 0; j < count; ++j) {
            int from = (i + j) % count;
            for (uint32_t u = 0; u < inputs[from].unit_count; ++u)
                if (!strcmp(inputs[from].units[u].type, "SMPB")) {
                    owners[bank_count] = from;
                    banks[bank_count++] = inputs[from].units[u];
                }
        }
        for (uint32_t u = 0; u < in->unit_count; ++u) {
            const afx_mlt_unit_t *unit = &in->units[u];
            if (list) printf("%s: %s %d, %u bytes\n", in->stem, unit->type, unit->bank, unit->bytes);
            if (strcmp(unit->type, "SMSB")) continue;
            int sequences = afx_mlt_sequence_count(unit->data, unit->bytes);
            if (sequences < 0) {
                fprintf(stderr, "afx_mlt: %s: sequence bank %d is malformed\n", in->stem, unit->bank);
                status = 1;
                continue;
            }
            for (int n = 0; n < sequences; ++n) {
                afx_c_output_t out = {0};
                afx_mlt_report_t report = {0};
                int result = afx_mlt_compile_sequence(unit->data, unit->bytes, (uint32_t)n, banks, bank_count,
                                                      &out, &report);
                char name[NAME_MOST];
                if (result < 0) {
                    fprintf(stderr, "afx_mlt: %s: sequence %d of bank %d can't be a flow: %s\n", in->stem, n,
                            unit->bank, report.failure ? report.failure : "unknown");
                    status = 1;
                    continue;
                }
                printf("%s: sequence %d of bank %d: %u notes, %u voices, %u unplayed, %u noise, "
                       "%u channels, %u steals, %u ignored, %.1f s", in->stem, n, unit->bank, report.notes,
                       report.voices, report.unplayed, report.noise, report.channels, report.steals,
                       report.ignored, report.duration_ms / 1000.0);
                if (result > 0) { printf(", no flow\n"); continue; }
                if (report.loop_ms)
                    printf(", then from %.3f s a loop of %.3f s", report.loop_start_ms / 1000.0,
                           report.loop_ms / 1000.0);
                printf(", program bank%s", report.bank_count > 1 ? "s" : "");
                for (uint32_t slot = 0; slot < report.bank_count; ++slot)
                    printf("%s %s %d", slot ? "," : "", inputs[owners[report.bank_indexes[slot]]].stem,
                           report.banks[slot]);
                printf("\n");
                /* a song where the sequence loops forever, else a flow */
                snprintf(name, sizeof(name), "%s/%s_%d_%d.%s", output, in->stem, unit->bank, n,
                         out.afm ? "afm" : "afx");
                if (!list && write_file(name, out.afm ? out.afm : out.afx, out.afm ? out.afm_bytes : out.afx_bytes)) {
                    fprintf(stderr, "afx_mlt: can't write %s\n", name);
                    status = 1;
                }
                for (uint32_t slot = 0; !list && slot < report.bank_count; ++slot) {
                    const afx_mlt_unit_t *bank = &banks[report.bank_indexes[slot]];
                    int holder = owners[report.bank_indexes[slot]];
                    uint8_t *done = &written[holder * 256 + (bank->bank & 0xff)];
                    if (*done) continue;
                    char bank_name[NAME_MOST];
                    snprintf(bank_name, sizeof(bank_name), "%s/%s_smpb%d.afb", output, inputs[holder].stem,
                             bank->bank);
                    afx_c_payload_t payload = {.data = bank->data, .bytes = bank->bytes};
                    uint8_t *afb = NULL;
                    uint32_t afb_bytes = 0;
                    if (afx_c_payload_bank(&payload, &afb, &afb_bytes) || write_file(bank_name, afb, afb_bytes)) {
                        fprintf(stderr, "afx_mlt: can't write %s\n", bank_name);
                        status = 1;
                    }
                    free(afb);
                    *done = 1;
                }
                afx_c_output_free(&out);
            }
        }
    }
    return status;
}
