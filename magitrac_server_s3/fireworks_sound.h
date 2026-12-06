#pragma once
#include <stdint.h>

// Sound for the PixelPost Fireworks effect: the mortar's pop as each rocket
// goes up and a bang as it bursts, on the same ticks the posts draw them (both
// work from pp_fireworks.h), out through the sample player's RAM voices.
// Plays only while Fireworks is showing on lit posts, no song is playing and
// the organ isn't holding the codec; the moment that stops, what's still
// ringing fades out.  Other effects make no sound at all.  The sounds are
// synthesised into PSRAM (~710 KB) the first time Fireworks shows, one per
// loop pass.

void fireworksSoundTick();                       // loop task, every pass
void fireworksSoundTap(uint8_t x, uint8_t y);    // any task: the pad went down on Fireworks
