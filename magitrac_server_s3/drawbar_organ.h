#pragma once
#include <stdint.h>

// Polyphonic additive ("drawbar") organ synth for the CoreS3 server.
//
// Nine partials per held note at the classic Hammond footage ratios
// (16' 5 1/3' 8' 4' 2 2/3' 2' 1 3/5' 1 1/3' 1'), each weighted by its
// drawbar setting 0..8.  A dedicated FreeRTOS task renders 16-bit stereo
// blocks straight into the shared ES8388 codec via audioCodecPlay() — it
// only touches the codec while organActive() is true.  There is no mixer, so
// whoever activates it (the organ screen / client organ page, or the sequencer
// for a song with an ORGAN column) stops SamplePlayer first, and SFX columns
// stay silent while the organ is active.
//
// Live MIDI drives it through a lock-free queue: the MIDI task (Core 1)
// calls organNoteOn/organNoteOff, the synth task (Core 0) drains the queue
// at the top of each block.  Latency is one block (~4 ms).

#define ORGAN_DRAWBARS 9
#define ORGAN_TYPE_COUNT 5   // 0 DRAWBAR, 1 TONEWHEEL, 2 CLAUDE, 3 NEBULA, 4 PROC (procedural sounds)

// Footage labels for the UI, low harmonic → high (matches the panel order).
extern const char* const ORGAN_FOOTAGE[ORGAN_DRAWBARS];

// Create the sine table + spawn the synth task.  Call once in setup() after
// audioCodecInit().  Idle (no codec writes) until organSetActive(true).
void organInit();

// Gate the audio task.  true → start rendering and own the codec; false →
// release all voices and stop writing.  Call samplePlayerStop() before
// enabling so the WAV task isn't mid-write.
void organSetActive(bool on);
bool organActive();
// The VOCODER sound is reading the mic.  The codec's mic side has one stream,
// so any other reader (the mic task) must stand aside meanwhile, or each gets
// fragments of it.
bool organMicInUse();

// Live note events — safe to call from the MIDI task.  Enqueued, applied by
// the synth task.  velocity 0 on note-on is treated as note-off.  pan 0..127
// (64 = centre) places the note; only the drum machines honour it.
void organNoteOn(uint8_t note, uint8_t velocity, uint8_t pan = 64);
void organNoteOff(uint8_t note);

// Drawbar registration, 0..8 per bar (index 0 = 16', 8 = 1').
int  organGetDrawbar(int i);
void organSetDrawbar(int i, int value);

// Number of currently sounding voices (for the header readout).
int  organVoiceCount();

// Voice model (organ type).  DRAWBAR = ideal additive; TONEWHEEL = Hammond
// physics (tempered/beating partials, octave foldback, key click).  A type
// change applies to notes played after it.
void organSetType(int t);
int  organGetType();

// Global effects (apply to either type).
// vibChorus: 0=off, 1..3 = V1/V2/V3 (vibrato), 4..6 = C1/C2/C3 (chorus)
// leslie:    0=stop, 1=slow (chorale), 2=fast (tremolo)
// drive:     0=off, 1=on (tube-style soft-clip warmth)
// reverb:    0=off, 1=room, 2=hall (stereo freeverb-lite, last in the chain)
void organSetVibChorus(int v);
void organSetLeslie(int v);
void organSetDrive(int v);
void organSetReverb(int v);
int  organGetVibChorus();

// Damper pedal (MIDI CC64): while on, note-offs sustain until the pedal lifts.
void organSetSustain(bool on);
int  organGetLeslie();
int  organGetDrive();
int  organGetReverb();

// (The mic vocoder is a procedural sound — PROC_IDX_VOC in proc_sounds.h —
// selected like any other with organSetType(PROC) + organSetProcSound.)

// Per-type knob params (0..8).  Meaning depends on the active type:
// TONEWHEEL [0]=click;  NEBULA [0]=detune, [1]=glide, [2]=bright;
// PROC = the selected sound's sliders, up to 5 (see PROC_SOUNDS in
// proc_sounds.h — index range is PROC_MAX_PARAMS there).
void organSetParam(int idx, int value);
int  organGetParam(int idx);

// PROC type — which procedural sound the voices play (0..PROC_SOUND_COUNT-1).
// A change applies to notes played after it.
void organSetProcSound(int i);

// The performer swapping sound: the sliders belong to the song, but each
// type / PROC sound's last settings are kept here (and in NVS) so a swap
// brings them back.  `stash`: put the playing sound's away first (a SWAP; a
// RECALL doesn't).  Begin after organInit; tick from the loop (it writes NVS
// only while stopped).
void organSwapSound(int type, int procSel, bool stash);
void organStoreBegin();
void organStoreTick(bool playing);
void organStoreCurrent(uint8_t* out);         // the live settings, ORGAN_SOUND_VALUES bytes
int  organGetProcSound();

// SYNTH (PROC_IDX_SYNTH) — its 14 settings, OrganSynthParam order and ranges
// (OrganSynth.h).  Live: they apply to sounding notes from the next block.
void organSetSynthParam(int idx, int value);
// A drum machine's settings, 0..ORGAN_DRUM_PARAMS-1 (OrganSynth.h): the
// sliders, then the drawbars, then the rest.  0..8.
void organSetDrumParam(int idx, int value);
int  organGetDrumParam(int idx);
int  organGetSynthParam(int idx);
