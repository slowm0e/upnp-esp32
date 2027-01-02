// More bass and treble, as two shelf filters: +6 dB below 100 Hz and +3 dB above 8 kHz.
#pragma once

// Room for both boosts together. The music is never louder than this while loudness is on, so the
// bass cannot clip.
#define LOUDNESS_HEADROOM_DB 9

typedef struct { float a1, a2, a3, m0, m1, m2, s[2][2]; } shelf;

typedef struct {
    shelf bass, treble;
    int rate;
    float mix;                  // 0 = off, 1 = on, glides in between
} loudness;

void loudness_reset(loudness *l);               // forgets the sound so far
// n samples of interleaved stereo. Mono sound only needs the work once.
void loudness_run(loudness *l, float *pcm, int n, int rate, int mono, int on);
