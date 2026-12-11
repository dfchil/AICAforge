# Authoring

[Documentation](README.md)

The supported offline authoring tools are native C. Choose an importer for the
actual source: MIDI/SF2 or raw PCM, N64 CSeq/ALBank, Sega MultiPCM VGM/VGZ,
or Sega Manatee MLT sequences.
All lower into the same AICA register/event representation and emit the same
bank-bound playback model. A game integration can separately group its SFX
with an [AFSFX residency map](specs/afsfx.md).

AFX exports include the peak command/register-write work profile required by
AICAflow's trusted loader. Profile application and bank merging also regenerate
this field when processing older AFX inputs. The profile occupies an existing
header field; file size and format version are unchanged.

Mappings select source samples and their explicit AICA sample coding
(`pcm16`, `pcm8`, `adpcm`, or `auto`). A `.afp` performance profile is an offline-only description of
register-level changes and DSP use: it produces a new AFX but never changes NOTE or KEYOFF
timing. Use the music source for timing and use `.afp` for timbre,
articulation and room treatment. See [authoring formats and AFV](specs/authoring-formats.md)
for the input schemas and visualisation layout, and the
[runtime asset contract](../dependencies/AICAflow/driver/format/docs/assets.md)
for AFB/AFX/AFC/AFI. This guide is the human workflow for creating them.

## What to edit

| Desired change | Edit |
| --- | --- |
| Score, rhythm, NOTE/KEYOFF placement | MIDI or the original sequence source |
| Source SoundFont, preset, sample quality/rate, loop trimming, SF2 lowering | AFBM |
| Shared/per-note AICA timbre, sustained PATCH expression, DSP send or overall pace | AFP |
| Which game SFX banks are preloaded together | Application AFSFX map |
| Runtime interaction (engine pitch, position, intensity, STOP) | SH4 code |

Edit source inputs, maps and profiles; regenerate AFB/AFX/AFC/AFV/AFI outputs.
A rebuilt bank needs matching AFX bindings. A changed AFX needs a matching
AFC and updated AFP source binding.

```mermaid
flowchart LR
  midi["MIDI + SF2/PCM policy"] --> ir["Resolved samples/setups + NOTE/PATCH/KEYOFF events"]
  n64["B1 ALBank + S1 CSeq / SFX chain"] --> ir
  vgm["MultiPCM VGM/VGZ"] --> ir
  ir --> optimize["Shared template optimizer"] --> emit["Shared validated emitter"]
  emit --> bank["AFB: encoded samples"]
  emit --> flow["AFX: control image"]
  emit --> sidecars["AFC + AFV for finite music"]
  flow --> profile["Offline AFP rewrite"] --> derived["Derived AFX + matching AFC"]
```

AFP reuses the AFB unchanged. AFI catalogs are additional outputs of map-based
`afx_bank` builds; not every importer produces them. Controlled SFX emit only
AFB/AFX, without song-only seek/visual sidecars.

## Single MIDI and raw PCM

`make` builds the host tools. `afx_compile` reads the note and tempo subset of a
Standard MIDI file and emits strict AFB/AFX/AFC/AFV assets. For example:

```sh
make
build/afx_compile song.mid song.afb song.afx
# Or use one raw, little-endian PCM16 source (root key 69):
build/afx_compile song.mid instrument.pcm song.afb song.afx
```

Every native importer follows one pipeline: source parsing produces an
unoptimized list of PCM zones plus `NOTE`, `PATCH`, and `KEYOFF` events; the
shared optimizer chooses reusable setup templates; the shared emitter writes
AFB/AFX and the applicable sidecars. The optimizer shares repeated register
setups and uses compact NOTE_PL/PATCH_LEVEL encodings without changing
register state or event timing.

Raw PCM input is little-endian PCM16 at 44.1 kHz, with MIDI key 69 as its root.
The short form plays one-shot samples. Use SF2/AFBM for sample-rate and instrument
policies below, and AFP for derived register articulation.

The C compiler also accepts a small text zone map for key-split instruments:

```text
# key_min key_max root_key loop_start loop_end format pcm_path
0 65 48 -1 -1 pcm8 bass.pcm
66 127 72 0 1023 auto lead_cycle.pcm
```

`-1 -1` means one-shot; other loop bounds are inclusive PCM frame indices.
Every MIDI note must match exactly one zone. The compiler emits one 32-byte
aligned AFB payload. It greedily shares same-sample setup templates and moves
only differing static register words onto the affected NOTE, so a zone split
does not automatically cost another 36-byte setup.

The AICA loop-end register reaches frame index 65,535, but that is not the
authoring limit: a one-shot reserves a 256-frame silent safety tail and is
therefore capped at 65,279 frames; a looped sample is capped at 65,500 frames
to retain rounding room around its inclusive loop end.

```sh
build/afx_compile song.mid --zones instrument.zones song.afb song.afx
```

## SoundFonts and bank maps

For SoundFont input, the reader uses each
note's MIDI bank/program to select SF2 preset and instrument zones. The
requested encoding is explicit; `auto` chooses the smallest format passing the
same deterministic quality gate as zone maps: ADPCM requires 30 dB whole-sample
and 24 dB attack SNR; otherwise PCM8 is used. Looped sources use PCM8.
Select PCM16 explicitly for higher sample precision:

```sh
build/afx_compile song.mid --sf2 auto GeneralUser.sf2 song.afb song.afx
```

The native reader lowers the common SF2 instrument controls offline: volume
attack/decay/sustain/release, initial attenuation, pan, optional source reverb
send, static filter and filter-envelope controls, plus the standard
velocity-to-level curve. They become ordinary AICA setup words and NOTE mix
values; neither the SH4 nor ARM7 parses SF2 data.

Several songs can share one AFB. An `.afbm` text map declares any number of
SoundFont sources, optionally selects `stereo`, `left`, or `right` from linked
stereo samples, and routes each MIDI bank/program pair to a source preset.
Each route has named conversion options. A song can combine several SoundFonts
in one bank:

```text
source gm        soundfonts/GeneralUser.sf2
source orchestra soundfonts/orchestra.sf2 stereo
map * 0 0  gm        0 0  auto rate=22050
map * 0 42 orchestra 0 42 pcm16 rate=44100 filter=static gain=fluidsynth2
song title_theme midi/title_theme.mid 1000 750
song field_theme midi/field_theme.mid
```

```sh
build/afx_bank library.afbm output music.afb
```

The result is one `music.afb`, plus `title_theme.afx/.afc/.afv` and
`field_theme.afx/.afc/.afv`. AFX remains sample-free; every flow is bound to
the generated bank identity at load time.
The builder also writes `music.afi` and `music.names.afi` for optional SH4
one-shot sample access. The first has compact records; the second adds source
sample names. Repeated setups using the same sample produce one catalog record.
`--per-song library.afbm output` instead writes one
bank plus sidecars per song, useful when only one piece is resident and each
needs its own quality budget.

To create an editable initial map from MIDI program usage:

```sh
build/afx_bank --create-map library.afbm GeneralUser.sf2 \
  title_theme midi/title_theme.mid field_theme midi/field_theme.mid
```

Review source presets, coding and rates before building. AFBM sources are SF2
files; standalone PCM uses `afx_compile` or its zone-map mode.

Map options control sample rate, loop trimming, envelope, filter, gain, pan,
LFO, DSP send and SF2 modulators. Defaults use SF2 envelope/filter, standard
gain, source pan and modulators, with source reverb ignored. Supported linear
modulators are sampled at NOTE-on; use AFP lanes for sustained changes.
See the [AFBM reference](specs/authoring-formats.md#afbm-reference) for values and defaults.

`midi_channel` is an optional source selector, not an AICA output channel.
It is useful when a score reuses a MIDI program number for separate parts,
such as melodic strings and percussion. A channel-specific map wins over the
generic rule for the same song and program; a song-specific generic rule wins
over `*`.

The optional `humanize <song> <seed> <level-centibels>
<shorten-ms> <lfo-rate-steps>` may follow its `song` line in the AFBM. It is a
deterministic offline lowering step: it modifies NOTE level and KEYOFF timing,
but adds no SH4 or ARM7 feature. `lfo-rate-steps` must be `0`; rate variation
is not implemented. Put deliberate rhythmic edits in the MIDI source.

## Songs

A song (AICAflow's AFM, firmware ABI 14) is sections played in an order.
`afx_c_compile_song()` takes each section's events (in ticks from its start,
on its own local channels), its body length and its join:

- `AFX_JOIN_CONTINUE`: at the body's end the same executor goes on into the
  next section with its voices, so a note sounding there keeps sounding. A
  looping song with an intro is an intro section and a body, both continuing,
  the order looping to the body. Such a section has no tail.
- `AFX_JOIN_NEW`: the next section starts on the song's other executor with
  voices of its own, while this one plays its tail, the events after the body
  (its voices' key-offs and releases), to its end. A section played twice in a
  row, such as A in intro, A, A, B, is stored once.

Events may include `AFX_OP_FREE`, which gives a voice back to the song's pool
after its last release. At a new-play join, the tail's events move later by
whole ticks wherever they and the next section's first events would together
pass the per-tick budget; `moved_events` and `moved_ticks` in the output say
how many and how far. The compiler plays the result through with AICAflow's
`afx_song_measure()` for its pool and work profile, and refuses a song
AICAflow would refuse, such as one whose tail still plays at the next new-play
join. `afx_c_compile_song_lanes()` adds a lane per local channel.

`afx_compile --loop-tick N` (with `--zones` or `--sf2`) writes such a
continue-only song from a MIDI file: an intro before tick N and a body from
it, as an AFM in place of the AFX. AICAflow cannot seek a song, so it gets no
AFC, and no AFV; `afx_profile` does not take songs. `LOOP`, which a looping
flow ended with, is gone with AICAflow format API 6.

## Performance profiles

`build/afx_profile init` creates an editable JSON `.afp` file from an
AFX and binds it to that file with SHA-256. It creates defaults and empty
template/override/lane collections. `inventory` lists
`{tick, ordinal, channel}` selectors and their source setups when needed.

```sh
build/afx_profile init song.afx song.afp room 112
build/afx_profile inventory song.afx
# edit song.afp offline
build/afx_profile apply song.afx song.afc song.afp song-performance.afx song-performance.afc
build/afx_compile --visual song-performance.afx song-performance.afv
build/afx_profile describe song.afx song.afp
```

Use `defaults` for all notes, `setup_templates` for all uses of one source
setup, and `overrides` only for selected exceptions. Resolution is base setup,
defaults, setup template, note template, then note parameters. A lane at offset
zero folds into NOTE; a positive offset creates PATCH on that running voice.
The same raw AICA word parameters apply at all levels. There is no need to
list every note merely to enable DSP. See the
[AFP reference](specs/authoring-formats.md#afp--performance-profile) for the complete
schema, selectors, precedence and validation.

Applying register changes rewrites the AFX and creates a matching AFC with a
checkpoint every 10 authored seconds by default. AICAflow seeks to the preceding checkpoint
without replaying intervening events.
With no register changes, AFX is copied byte-for-byte and AFC is regenerated
at the selected interval. AFB and AFI are
unchanged. Regenerate AFV from the derived AFX to update the visualization.

`describe` prints `preset default-send tempo_q8_8` for the build to place in
its player metadata. Presets are `dry`, `room`, `room_warm` and `room_large`.
The SH4 player installs the DSP scene and calls `afx_instance_tempo()` using
that metadata. The derived AFX carries channel DSP-send words.
`tempo_q8_8=256` is authored speed; scaling it preserves the file's individual
NOTE/KEYOFF positions. AICA has one scene DSP program shared by all voices.

If the base AFX changes, inspect its new inventory and recreate the profile.
`apply` requires both an AFX and a matching AFC. Controlled SFX has no AFC and
cannot use this command.

The optional fourth `song` field reserves a release tail in milliseconds. It
keeps that AICA channel unavailable after its musical `KEYOFF`, so an SF2
release can fade naturally while a following note is scheduled onto another
channel. It is entirely offline: the emitted AFX still contains only ordinary
`NOTE` and `KEYOFF` commands.

## Direct N64 music and SFX

```sh
build/afx_n64 audio_control.bin audio_table.bin sequences.bin 7 song.afx
# Select another ALBank entry when the control file contains several:
build/afx_n64 audio_control.bin audio_table.bin sequences.bin 7 song.afx 1
build/afx_n64 --sfx sfx_control.bin sfx_table.bin 563 collect_item.afx
# Keep the source rate and store one-shot samples as 4-bit ADPCM:
build/afx_n64 --sfx-adpcm sfx_control.bin sfx_table.bin 563 collect_item.afx
```

The music mode reads B1 ALBank + S1 CSeq directly, never through MIDI. It
lowers key/velocity splits, source envelopes, tuning, pan, VADPCM/RAW16 and
supported live CC7/CC10/CC91/pitch-bend changes to ordinary NOTE/PATCH/KEYOFF.
An infinite source loop is cut at its first boundary to produce a finite
audition flow. The optional last argument is a zero-based ALBank index.

Each SFX sample is stored in the smallest encoding and rate that passes the
SNR test. ADPCM rarely passes it, though it often sounds as good as PCM8;
`--sfx-adpcm` stores one-shot samples as ADPCM at the source rate instead, at
half PCM8's size. Looped samples keep the normal choice.

SFX IDs are one-based raw ALInstrument roots, **not game `SOUND_*` enums**.
SFX chain interpretation follows DKR's ALBank/key-map policy.
Finite components receive KEYOFF; sustained source components use controlled
PARK so SH4 owns STOP. Finite components still receive KEYOFF in a parked
chain. Negative source decay disables amplitude decay. Each component's setup
keeps its NOTE pitch and mix as the base for live SH4 scaling.
Sample looping alone does not decide lifetime. SFX
emit AFB/AFX, not song seek/visual sidecars. See
[SFX bank maps](specs/afsfx.md) for grouping and the logical/raw-ID distinction.

To share an already-authored bank across music or SFX flows:

```sh
mkdir -p controls
build/afx_bank --merge music.afb controls raw/sequence_*.afx
```

Each input AFX needs its sibling AFB; an optional sibling AFC is relocated
along with it. Merging preserves sample bytes, coding and playback parameters,
deduplicates equal samples and rewrites bindings. It does not re-encode for
`auto`, merge AFV playlists or emit AFI. Several outputs can then use one
resident music bank.

To keep samples that a resident bank already holds out of a scene's bank, name
that bank with `--shared` (up to three):

```sh
build/afx_bank --merge --shared core.afb scene.afb controls raw/level_*.afx
```

A sample whose exact bytes lie in a shared bank, at a 32-byte boundary, stays
there; `scene.afb` holds only the rest. A flow that plays from more than one
bank gets AICAflow's `AFX_FLAG_BANKS`. Its slots are the banks it uses, in this
order: `scene.afb`, then the shared banks in `--shared` order. Upload it with
`afx_flow_upload()` and those banks; `afx_file_bank_identity()` names each slot (see
AICAflow's [Several banks](https://github.com/dfchil/AICAflow/blob/main/driver/format/docs/assets.md#several-banks)).
A flow whose samples all lie in one bank binds that bank alone. When every
sample is shared, `scene.afb` is not written. Such flows need AICAflow
firmware ABI 13.

## Scenes and the fit check

`afx_scene` turns a manifest of scenes into AICAflow AFS files, each holding
the banks and flows of one scene and where each goes in the one AICA block the
loader allocates for it. It also checks that the permanent scene and each
level scene fit the arena together:

```sh
build/afx_scene game.afsm
```

```text
# Paths are relative to this file; entries belong to the scene above them.
firmware ../dependencies/AICAflow/firmware/aicaflow.drv
overlap                      # the next level loads before the last is released
permanent core out/core.afs
  bank core core.afb
  flow jingle jingle.afx
  ring 3                     # the DSP delay ring, 16 KiB << RBL
level forest out/forest.afs
  bank forest forest.afb
  flow theme controls/theme.afx
  song race race.afm         # an AFM song, placed as a flow is
  slot song 131072           # bytes for a bank and a flow loaded later
```

- A flow's bank slots must find their banks by identity in its scene or, for
  a level, in the permanent scene; `afx_bank --merge --shared core.afb` makes
  such flows. The program passes the permanent scene as the level's parent.
- Each block is laid out with the runtime's rounding: the ring first, on a
  2 KiB boundary, then each entry at 32 bytes in manifest order. The files are
  checked with the loader's own `afx_scene_validate()`.
- The arena runs from the firmware image's size, rounded up to 32 bytes, to
  the asset ceiling. The report gives each scene's bytes and the headroom of
  the permanent scene plus each level, plus the two largest levels with
  `overlap`. A level is charged the padding its alignment may cost.
- When something does not fit, or the loader would refuse a scene, the tool
  writes nothing and exits non-zero.

Load the files with `afx_scene_load()` (AICAflow's
[Scenes](https://github.com/dfchil/AICAflow/blob/main/docs/integration.md#scenes)).

## MultiPCM VGM/VGZ

```sh
build/afx_vgm soundtrack.vgz track.afx
build/afx_vgm soundtrack.vgz track.afx --gain-db -6.4 --adpcm
```

This tool lowers Sega MultiPCM registers and source sample ROM data to the
same event pipeline and emits AFB/AFX/AFC/AFV. PCM8 is the default; `--adpcm`
explicitly selects encoding. Default gain is -6.4 dB. It is not a general VGM
chip emulator: YM2612, PSG and arbitrary chips are not supported by this tool.

```sh
build/afx_vgm race.vgz t04.afm --map music.afbm
build/afx_vgm race.vgz t04.afm --map music.afbm --name t04 --adpcm
```

`--map` reads a bank map's `trim`, `song`, `section`, `order` and `coding` lines
([AFBM](specs/authoring-formats.md#afbm-reference)) for the song named by
`--name`, or by the output's file name. With sections and an order the
recording becomes a song (AFM and AFB): for one that plays an intro, a part A
twice and a part B and loops back into A, A is one section listed twice. Each
section keeps the recording's own voice allocation and lets its voices ring
out; a voice the source stopped only by taking its channel is keyed off
there, and each channel's last voice is given back (`FREE`) once its envelope
is 60 dB down. `trim` keeps only the sample frames the notes read. `coding <song> adpcm
<rom-start>…` codes chosen samples as ADPCM (or, with `pcm8`, keeps them PCM8
under `--adpcm`), so the samples whose ADPCM noise the song hides can shrink
while exposed ones stay PCM8. A map names no `source` or `map` lines for a VGM:
the recording carries its samples. `afx_c_split_sections`, `afx_c_compile_windows`,
`afx_c_sample_reach` and `afx_c_trim_zones` do the same for any importer.

## Manatee MLT sequences

```sh
build/afx_mlt out E0006.MLT E_TEST.MLT
build/afx_mlt --list out E0006.MLT
```

Sega's Dreamcast sound driver (Manatee) keeps a game's sound in MLT files. A
program bank (SMPB) there is already the image the AICA plays: each split
begins with the channel registers that play it, over a sample at an offset in
the bank. `afx_mlt` turns each sequence of a sequence bank (SMSB) into a music
AFX bound to the program banks as they are. Each AFB it writes is a bank byte
for byte, so a game that loads the bank itself binds the flow to its own copy
through the AFB identity.

Sequence N of sequence bank B in `STEM.MLT` becomes `out/STEM_B_N.afx`, or
`out/STEM_B_N.afm` where it loops forever (see below), and each program bank a
flow plays becomes `out/HOLDER_smpbB.afb`, where HOLDER is the MLT that holds
the bank. Each sequence gets a report line: notes, voices, unplayed notes,
noise voices, AICA channels, steals, ignored events, length, the loop of a
song, and banks. `--list` also lists the units and writes nothing.

A channel selects its program bank with CC0 or CC32; a channel with no select
plays bank 0. The bank comes from the sequence's own MLT, else from the next
input that holds a bank of that number. Give every MLT the game holds while
the sequence plays: for a Sonic Adventure 2 cutscene, that is the event's MLT
and `E_TEST.MLT`, which the game loads first. A flow plays from up to four
banks. With more than one, it has `AFX_FLAG_BANKS`, with the sequence's own
bank in slot 0, and needs firmware ABI 13 (see
[Several banks](https://github.com/dfchil/AICAflow/blob/main/driver/format/docs/assets.md#several-banks)).

Each layer of a note's program plays the first split that matches the key and
velocity. The pitch follows the split's base key and fine tune and the
channel's bend, with each layer's bend range. The level is Manatee's: the
product of the velocity through the split's curve, volume (CC7), expression
(CC11) and the room the split's own total level leaves, through the driver's
table of total levels, so a split's total level of 20 plays at 7 and CC7 100
at 17, at a port's middle volume (`sdMidiSetVol` isn't in the flow). The
pan is the split's own moved by CC10, as Manatee's table gives it. CC64 is
the driver's hold pedal: with bit 0x40 in its value it holds the voices whose
keys are down and those to come, and their key-offs wait until it comes up.
CC123 keys off the voices it doesn't hold and CC120 all of them. CC121 resets
expression and bend and lets the pedal up for the notes to come, while the
voices it holds stay held. A flow keys off what the pedal still holds where
its sequence ends. A split's DSP send (IMXL) and direct level (DISDL) go
through the driver's level table as at a port's level of 0, so a level of 1
to 14 plays 3 to 9 dB louder than the split's registers hold. A port's effect
level (`sdMidiSetFxLev`) and CC91 aren't in the flow; a game can move the
flow's DSP-send lane instead. Tempo changes, references
and step and gate extensions are followed, at 1000 ticks per second. A voice
takes a free AICA channel, else the one that falls silent soonest (a steal).
It holds the channel until its release ends, or until a one-shot sample ends.
Envelopes, LFO and filter run as the split's registers set them.

Every flow has `AFX_FLAG_LANES`, with all its channels on lane 0. Manatee
moves the pan and pitch of all a port plays (`sdMidiSetPan`,
`sdMidiSetPitch`); a player does the same with AICAflow's
`afx_instance_lanes_set()` on lane 0.

A sequence's first two loop marks make a loop. The first gives the number of
times the loop plays again, 0 for forever, and at the second the driver goes
back to the first; notes still sounding play on. A loop that plays so many
times more becomes that many copies in the flow. A loop that plays forever
makes the sequence a song (AFM, firmware ABI 14) of continue joins, with the
same lane and banks: `afx_mlt` plays the loop pass after pass until a pass
starts as an earlier one did, with the same voices on the same channels at
the same times to come, and the song plays up to that earlier pass, then the
passes from it to the repeat again and again. A loop whose passes don't repeat
so within 64 plays once in a flow. Such a song never ends by itself: a player
stops it, as a game stops the port (`sdMidiStop`). Sonic Adventure 2 holds a
port this way: the pedal down, a sound, then a loop with nothing in it, so
that the sound plays on, without a key-off, until the game stops it.

## Output and resource budgets

The shared emitter generates AFC checkpoints at tick zero and every 10 authored
seconds before the end of finite music, rounded up to a whole tick. Runtime
tempo changes the wall-clock interval. Profile rewrites regenerate checkpoints
from the final stream, including active channel state.

Append `--checkpoint-seconds N` to `afx_compile` or `afx_profile apply` to
change the interval. `N` must be a positive whole number of seconds. Longer
intervals reduce AFC size but make checkpoint-only seeking coarser.

Regenerate AFC for any existing AFX, including bank-compiler output, without
rebuilding samples:

```sh
build/afx_compile --seek song.afx song.afc --checkpoint-seconds 10
build/afx_profile apply base.afx base.afc song.afp song.afx song.afc --checkpoint-seconds 5
```

Budget the assets that will be resident together, not the total files on disk:

- Count aligned AFB payloads and AFX upload images. Reserve space for other
  live sounds, runtime allocations and the application's DSP delay buffer.
- To reduce sample storage, select fewer SF2 zones, one side of linked stereo,
  a lower `rate`, or PCM8/`auto`. Shorter `loop_ms` trades sustain detail for space.
- Use `--per-song` when only one song is resident. Use a shared bank or merge
  when several flows need the same samples together.
- `afx_scene` totals the scenes that are resident together and fails the
  build when they do not fit.
- Release tails keep channels occupied after KEYOFF. If voice allocation fails,
  reduce overlapping notes, stereo layers or the authored release-tail reservation.
- One tick holds at most 38 commands and 171 register writes (nine full
  notes). The compilers move a denser burst, in order, into the following
  ticks, so the last event of a very dense chord starts a few milliseconds
  late. `afx_profile apply` still rejects a lane that overflows its tick.
  Sample compression does not reduce this work.

AFI, AFC and AFV remain host/player data; AFP is an offline input. Their file
sizes are not AICA sample-memory costs. A valid individual asset can still fail
to fit alongside other active assets.

The SDK defines [acceptance limits](../dependencies/AICAflow/driver/format/include/aicaflow/limits.h),
[memory layout](../dependencies/AICAflow/docs/memory.md) and
[runtime admission](../dependencies/AICAflow/docs/integration.md).
See [Testing](testing.md) for output validation and troubleshooting.

## Known boundaries

- MIDI timing, running status, bank/program, note-off, sustain and all-notes-off
  are parsed offline. Controllers/pressure are captured at NOTE-on for SF2
  lowering; subsequent controller changes are not emitted as PATCH.
  Use AFP lanes for sustained changes.
- SF2 supports static envelope/filter/pan/gain and supported linear modulator
  inputs sampled at NOTE-on. Curved/time-varying graphs are not a generic
  runtime modulator engine. `auto` is a deterministic signal-quality heuristic,
  not a guarantee that no human can hear the encoding difference.
- N64 CSeq and OoT AudioSeq use different parsers. AudioSeq has only an
  experimental reader. Other N64 SFX chain conventions need source-specific
  lowering; B1 alone does not guarantee DKR-compatible SFX.
- Manatee MLT: noise splits are counted, not played: an AICAflow setup takes
  no noise. Sysex, pressure, controllers other than those above and loop marks
  in references or after the first two are counted as ignored. Effect banks
  (SFPB/SFOB), the DSP's program and returns, are not read: a game installs
  them itself, and a flow carries each voice's send.

The public validator and shared emitter enforce the output contract described
in the [format reference](../dependencies/AICAflow/driver/format/docs/assets.md).
