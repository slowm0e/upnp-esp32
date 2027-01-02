// State variable filters after Andrew Simper (Cytomic). They give the same curve as the usual biquad
// shelves, but stay precise at low frequencies with the single-precision numbers this chip is fast at.
#include "loudness.h"
#include <math.h>
#include <string.h>

static void design(shelf *f, float hz, float db, float q, int rate, int high) {
    float a = powf(10.f, db / 40.f), k = 1.f / q, w = tanf((float)M_PI * hz / (float)rate);
    float g = high ? w * sqrtf(a) : w / sqrtf(a);
    f->a1 = 1.f / (1.f + g * (g + k));
    f->a2 = g * f->a1;
    f->a3 = g * f->a2;
    f->m0 = high ? a * a : 1.f;
    f->m1 = high ? k * (1.f - a) * a : k * (a - 1.f);
    f->m2 = high ? 1.f - a * a : a * a - 1.f;
}

static inline float step(shelf *f, int ch, float x) {
    float *s = f->s[ch], v3 = x - s[1];
    float v1 = f->a1 * s[0] + f->a2 * v3, v2 = s[1] + f->a2 * s[0] + f->a3 * v3;
    s[0] = 2.f * v1 - s[0];
    s[1] = 2.f * v2 - s[1];
    return f->m0 * x + f->m1 * v1 + f->m2 * v2;
}

void loudness_reset(loudness *l) {
    memset(l->bass.s, 0, sizeof l->bass.s);
    memset(l->treble.s, 0, sizeof l->treble.s);
}

void loudness_run(loudness *l, float *pcm, int n, int rate, int mono, int on) {
    if (!on && l->mix == 0) return;
    if (l->rate != rate) {
        design(&l->bass, 100, 6, 0.7f, rate, 0);
        design(&l->treble, 8000, 3, 0.7f, rate, 1);
        l->rate = rate;
    }
    if (l->mix == 0) loudness_reset(l);
    float end = on ? 1.f : 0.f, slope = (end - l->mix) / (float)n;
    for (int ch = 0; ch < (mono ? 1 : 2); ch++) {
        float mix = l->mix;
        for (int i = 0; i < n; i++) {
            float x = pcm[2 * i + ch], y = step(&l->treble, ch, step(&l->bass, ch, x));
            mix += slope;
            pcm[2 * i + ch] = x + mix * (y - x);
        }
    }
    if (mono) {
        for (int i = 0; i < n; i++) pcm[2 * i + 1] = pcm[2 * i];
        memcpy(l->bass.s[1], l->bass.s[0], sizeof l->bass.s[0]);
        memcpy(l->treble.s[1], l->treble.s[0], sizeof l->treble.s[0]);
    }
    l->mix = end;
}
