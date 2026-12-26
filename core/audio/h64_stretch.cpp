// Harissa64 V2 - time stretching (see h64_stretch.h).
#include "h64_stretch.h"

#include <string.h>

void h64_stretch_reset(H64Stretch *s, u32 rate)
{
    memset(s, 0, sizeof(*s));
    if (rate < 4000) rate = 4000;
    if (rate > 96000) rate = 96000;
    s->minLag = (int)(rate / 200);     // 5 ms
    s->maxLag = (int)(rate / 50);      // 20 ms
    s->match = (int)(rate / 125);      // 8 ms
    s->fadeLen = (int)(rate / 200);    // 5 ms
    s->step = rate > 11000 ? (int)(rate / 5500) : 2;
    s->pos = H64_STRETCH_HIST;
}

// Sum of the products of n values, one in step. The values are 12-bit
// (s->mono), so 32 bits hold the 384 terms of the longest match (96 kHz, one in 2).
static s32 dot(const s32 *p, const s32 *q, int n, int step)
{
    s32 sum = 0;
    int i;
    for (i = 0; i < n; i += step) sum += p[i] * q[i];
    return sum;
}

// The slice length whose start best continues the sound before pos. A search
// at about 5.5 kHz, then around its best at half the rate; on a 12-bit mono
// copy: the first version (64-bit sums on the stereo samples) cost the
// console 0.9 ms a frame at 34 frames a second.
static int find_lag(H64Stretch *s, float *score)
{
    const int n = s->match, total = s->maxLag + n;
    const s16 *in = s->buf + (s->pos - total) * 2;
    const s32 *now = s->mono + s->maxLag;   // the n frames before pos
    int pass, i, best = s->maxLag, from = s->minLag, to = s->maxLag;
    float bestScore = -2.0f;
    for (i = 0; i < total; i++) s->mono[i] = (in[i * 2] + in[i * 2 + 1]) >> 5;
    for (pass = 0; pass < 2; pass++)
    {
        const int step = pass ? 2 : s->step, lagStep = pass ? 1 : s->step;
        const float pp = (float)dot(now, now, n, step);
        int lag;
        bestScore = -2.0f;
        for (lag = from; lag <= to; lag += lagStep)
        {
            // 2pq / (pp + qq): 1 the same, 0 or less unrelated; also prefers slices as loud as each other.
            const s32 *then = now - lag;
            float e = pp + (float)dot(then, then, n, step);
            float v = e < 1.0f ? 1.0f : 2.0f * (float)dot(now, then, n, step) / e;
            if (v > bestScore) { bestScore = v; best = lag; }
        }
        from = best - s->step + 1 < s->minLag ? s->minLag : best - s->step + 1;
        to = best + s->step - 1 > s->maxLag ? s->maxLag : best + s->step - 1;
    }
    *score = bestScore;
    return best;
}

int h64_stretch_run(H64Stretch *s, const s16 *in, int frames, double stretch, s16 *out)
{
    const int end = H64_STRETCH_HIST + frames;
    int n = 0;
    if (frames <= 0 || frames > H64_STRETCH_CHUNK) return 0;
    if (!(stretch > 1.0)) { stretch = 1.0; s->debt = 0; }
    if (stretch > 2.0) stretch = 2.0;
    memcpy(s->buf + H64_STRETCH_HIST * 2, in, frames * 4);
    s->debt += frames * (stretch - 1.0);
    if (s->debt > s->maxLag * 4.0) s->debt = s->maxLag * 4.0;

    while (s->pos < end)
    {
        int run = end - s->pos;
        if (s->fade)
        {
            // From the sound at pos to the same moment one slice earlier.
            const s16 *a = s->buf + s->pos * 2, *b = a - s->lag * 2;
            int i;
            if (run > s->fade) run = s->fade;
            for (i = 0; i < run; i++)
            {
                s32 w = (s->fade - i) * 4096 / s->fadeLen;   // weight of the sound left behind
                out[(n + i) * 2] = (s16)((a[i * 2] * w + b[i * 2] * (4096 - w)) >> 12);
                out[(n + i) * 2 + 1] = (s16)((a[i * 2 + 1] * w + b[i * 2 + 1] * (4096 - w)) >> 12);
            }
            n += run;
            s->pos += run;
            s->fade -= run;
            if (!s->fade) s->pos -= s->lag;   // the slice plays again from here
            continue;
        }
        if (s->hold <= 0 && s->debt >= s->maxLag)
        {
            float score;
            int lag = find_lag(s, &score);
            // A poor match (an attack, noise): a better place may come within a few ms.
            if (score >= 0.6f || s->debt >= s->maxLag * 2.5)
            {
                s->lag = lag;
                s->fade = s->fadeLen;
                s->hold = lag;
                s->debt -= lag;
                s->repeats++;
                continue;
            }
            s->hold = s->fadeLen * 2;
        }
        if (s->hold > 0 && run > s->hold) run = s->hold;
        memcpy(out + n * 2, s->buf + s->pos * 2, run * 4);
        n += run;
        s->pos += run;
        if (s->hold > 0) s->hold -= run;
    }
    memmove(s->buf, s->buf + frames * 2, H64_STRETCH_HIST * 4);
    s->pos -= frames;
    return n;
}
