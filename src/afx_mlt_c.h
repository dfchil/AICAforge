/* Sega's Dreamcast sound driver (Manatee) data: MLT files, their program
 * banks (SMPB) and their sequences (SMSB/SMSD), lowered to AICAflow flows.
 *
 * A program bank is already an AICA RAM image: each split begins with the
 * channel registers that play it, over a sample at an offset in the bank. A
 * sequence becomes a flow bound to the banks it plays as they are, so each AFB
 * this writes is a bank byte for byte, and a game that loads the banks itself
 * can bind the flow to its own copies. */
#ifndef AICAFORGE_MLT_C_H
#define AICAFORGE_MLT_C_H

#include <stdint.h>

#include "afx_compile_c.h"

/* One unit of an MLT that carries data in the file. */
typedef struct {
    char type[5]; /* "SMPB", "SMSB", "SFPB", ... */
    int bank;
    const uint8_t *data;
    uint32_t bytes;
} afx_mlt_unit_t;

/* The units of the MLT at data that carry data, in file order: up to room of
 * them in units. Returns how many there are, or -1 where data is no MLT or a
 * unit lies outside it. */
int afx_mlt_units(const uint8_t *data, uint32_t bytes, afx_mlt_unit_t *units, uint32_t room);

/* The sequences of a sequence bank (SMSB), or -1 where it is none. */
int afx_mlt_sequence_count(const uint8_t *smsb, uint32_t bytes);

typedef struct {
    /* the program banks the flow plays from, its slots: each one's number and
     * index in banks, in the order of banks */
    uint32_t bank_count;
    int banks[AFX_MAX_FLOW_BANKS];
    int bank_indexes[AFX_MAX_FLOW_BANKS];
    uint32_t notes; /* notes the flow plays, or the song before it repeats */
    uint32_t voices; /* voices they start: a note starts one for each layer */
    uint32_t unplayed; /* notes of no bank, program or split, or of a fifth bank */
    uint32_t noise; /* voices of noise splits, which a flow can't play */
    uint32_t channels; /* AICA channels the flow uses */
    uint32_t steals; /* voices that took a channel still sounding */
    uint32_t ignored; /* events it has no use for: sysex, pressure, loop marks that make no loop */
    uint32_t duration_ms; /* until the last voice's release ends, or a song's first repeat */
    /* a song's repeat: from loop_start_ms, loop_ms long; 0 for a flow */
    uint32_t loop_start_ms, loop_ms;
    const char *failure; /* why there is no flow, where there is none */
} afx_mlt_report_t;

/* Sequence number of the sequence bank smsb as a flow (out's afx) bound to the
 * program banks among banks (SMPB units) its channels select, up to
 * AFX_MAX_FLOW_BANKS of them: out's afb holds the first byte for byte, and
 * with more the flow has AFX_FLAG_BANKS, its slots in the order of banks
 * (afx_c_payload_bank makes the others' AFBs). A channel no bank select has
 * reached plays bank 0. Times follow the sequence's tempo, 1000 ticks a second.
 * The flow has AFX_FLAG_LANES with every channel on lane 0, so a player can
 * move its pan and pitch as a whole, as Manatee does a port's.
 * A loop the sequence's first two marks make plays as Manatee plays it: one
 * that plays so many times more, as copies in the flow; one that plays
 * forever, as a song (out's afm in place of its afx, AICAflow's AFM, firmware
 * ABI 14) of continue joins, which plays the sequence until a pass of the loop
 * that starts as a later one does, then the passes from it to that one again
 * and again. Its voices play on across each join as the driver's do across
 * the loop's end. Where none of the first 64 passes repeats so, the loop
 * plays once in a flow.
 * Returns 0, 1 where the sequence plays no note and out stays empty, or -1
 * where it is malformed or the flow would pass AICAflow's limits; report may
 * be NULL. */
int afx_mlt_compile_sequence(const uint8_t *smsb, uint32_t bytes, uint32_t number,
                             const afx_mlt_unit_t *banks, uint32_t bank_count,
                             afx_c_output_t *out, afx_mlt_report_t *report);

#endif
