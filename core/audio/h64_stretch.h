// Harissa64 V2 - makes sound last longer without changing its pitch.
//
// When the emulation runs late, the front end needs a little more sound than
// the game made. Playing it slower bends the music; this repeats short slices
// (5-20 ms) instead, each one chosen so that it continues the waveform, with a
// cross-fade: the overlap-add idea of SOLA/WSOLA time stretching (as SoundTouch,
// which PCSX2 uses for the same purpose; written here, no code taken).
//
// With stretch = 1 the output is the input, sample for sample. No sample is
// held back: the matching only looks at sound already played.
#ifndef H64_STRETCH_H
#define H64_STRETCH_H

#include "../common/h64_types.h"

#define H64_STRETCH_CHUNK 2048                 // most frames taken by one call
#define H64_STRETCH_HIST 5120                  // frames of past sound kept
#define H64_STRETCH_MAX_OUT 12288              // most frames one call can give

struct H64Stretch
{
    s16 buf[(H64_STRETCH_HIST + H64_STRETCH_CHUNK) * 2];   // past sound, then the new chunk (stereo, host order)
    s32 mono[2700];   // the search's working copy (28 ms at 96 kHz)
    int pos;          // next frame to play, in buf (frames)
    int fadeLen, fade;   // cross-fade length; frames of it left (0: none)
    int lag;          // the slice being repeated by the current fade
    int hold;         // frames to play before the next repeat may start
    int minLag, maxLag, match;   // slice lengths tried and length compared (frames)
    int step;         // the first search takes one frame in step
    double debt;      // frames still to add
    u32 repeats;      // slices repeated since the reset
};

void h64_stretch_reset(H64Stretch *s, u32 rate);
// Takes frames (<= H64_STRETCH_CHUNK) stereo frames and writes them, about
// stretch times longer (1.0 to 2.0), to out (room for H64_STRETCH_MAX_OUT
// frames). Returns the frames written.
int h64_stretch_run(H64Stretch *s, const s16 *in, int frames, double stretch, s16 *out);

#endif
