// Time stretching of the sound (core/audio/h64_stretch.cpp): untouched at 1.0,
// the right length, the same pitch and no clicks above it.
#include <math.h>
#include <string.h>

#include "../../core/audio/h64_stretch.h"
#include "../../core/common/h64_test.h"

static H64Stretch s_st;
static s16 s_in[H64_STRETCH_CHUNK * 2], s_out[H64_STRETCH_MAX_OUT * 2];

struct ToneResult { u32 inFrames, outFrames, rises, repeats; int maxStep, maxOut; };

// One second of a tone at 32 kHz in blocks of block frames.
static ToneResult tone(double hz, int block, double stretch)
{
    ToneResult r;
    int prev = 0, i, n;
    u32 t = 0;
    memset(&r, 0, sizeof(r));
    h64_stretch_reset(&s_st, 32000);
    while (t < 32000)
    {
        for (i = 0; i < block; i++, t++)
        {
            s_in[i * 2] = (s16)(10000.0 * sin(6.283185307179586 * hz * t / 32000.0));
            s_in[i * 2 + 1] = s_in[i * 2];
        }
        n = h64_stretch_run(&s_st, s_in, block, stretch, s_out);
        if (n > r.maxOut) r.maxOut = n;
        for (i = 0; i < n; i++)
        {
            int v = s_out[i * 2], d = v > prev ? v - prev : prev - v;
            if (d > r.maxStep) r.maxStep = d;
            if (prev < 0 && v >= 0) r.rises++;
            prev = v;
        }
        r.outFrames += (u32)n;
    }
    r.inFrames = t;
    r.repeats = s_st.repeats;
    return r;
}

void test_stretch(H64TestContext *ctx)
{
    static const int blocks[] = { 100, 368, 736, 2048 };
    static const double stretches[] = { 1.05, 1.3, 1.6, 2.0 };
    u32 seed = 1;
    int b, k, i, same = 1;

    // 1.0: the input itself.
    h64_stretch_reset(&s_st, 22047);
    for (k = 0; k < 20; k++)
    {
        for (i = 0; i < 700 * 2; i++) { seed = seed * 1664525u + 1013904223u; s_in[i] = (s16)(seed >> 16); }
        if (h64_stretch_run(&s_st, s_in, 700, 1.0, s_out) != 700 || memcmp(s_in, s_out, 700 * 4)) same = 0;
    }
    H64_CHECK(ctx, same);

    for (b = 0; b < 4; b++)
        for (k = 0; k < 4; k++)
        {
            ToneResult r = tone(440.0, blocks[b], stretches[k]);
            double len = (double)r.outFrames / r.inFrames, hz = r.rises * 32000.0 / r.outFrames;
            H64_CHECK(ctx, len > stretches[k] - 0.08 && len < stretches[k] + 0.01);
            H64_CHECK(ctx, hz > 436.0 && hz < 444.0);
            H64_CHECK(ctx, r.maxStep < 1000);   // the tone's own steepest step is 864
            H64_CHECK(ctx, r.repeats > 0);
            H64_CHECK(ctx, r.maxOut <= H64_STRETCH_MAX_OUT);
        }

    // Noise at the highest rate and stretch stays within the output buffer.
    h64_stretch_reset(&s_st, 96000);
    for (k = 0; k < 60; k++)
    {
        for (i = 0; i < H64_STRETCH_CHUNK * 2; i++) { seed = seed * 1664525u + 1013904223u; s_in[i] = (s16)(seed >> 16); }
        i = h64_stretch_run(&s_st, s_in, H64_STRETCH_CHUNK, 2.0, s_out);
        H64_CHECK(ctx, i >= 0 && i <= H64_STRETCH_MAX_OUT);
        H64_CHECK(ctx, s_st.pos > s_st.maxLag * 2 + s_st.match && s_st.pos <= H64_STRETCH_HIST);
    }
}
