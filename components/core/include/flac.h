// A small FLAC decoder that works on one frame in memory at a time and never waits for data, which
// is what the player needs. Mono and stereo, 8 to 24 bits, up to 48 kHz and 4608 samples a frame:
// everything CD-like. For the rest the server is asked to make an MP3.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define FLAC_MAX_BLOCK 4608
// More than the largest possible frame: 4608 uncompressed samples of 24 and 25 bits.
#define FLAC_MAX_FRAME (32 * 1024)
#define FLAC_HEAD 42                    // "fLaC" and the STREAMINFO block at the start of every file

typedef struct {
    int rate, channels, bits, max_block;
    bool fixed;                         // all frames but the last have max_block samples, and frames are numbered
    int64_t samples;                    // in the whole file, 0 = not known
} flac_info;

typedef struct {
    int64_t first;                      // number of its first sample, counted from the start of the file
    int samples;
    int assignment;                     // 0 mono, 1 stereo, 8 left/side, 9 side/right, 10 mid/side
} flac_header;

// Reads the first FLAC_HEAD bytes of a file. False when they are not FLAC.
bool flac_open(const uint8_t *head, flac_info *out);
bool flac_supported(const flac_info *f);

// Results below 1: FLAC_MORE = the data ends too early, FLAC_BAD = this is not a (whole) frame.
enum { FLAC_MORE = 0, FLAC_BAD = -1 };
// Reads the header of a frame. Returns its length.
int flac_frame_header(const uint8_t *d, int len, const flac_info *f, flac_header *h);
// Decodes a whole frame into out[0] and out[1] (the same for mono), FLAC_MAX_BLOCK samples each.
// Returns the length of the frame. out is filled with rubbish when that is not positive.
int flac_decode(const uint8_t *d, int len, const flac_info *f, flac_header *h, int32_t *const out[2]);
// Position of the next thing that looks like a frame, or -1. Needs 16 bytes after it to be sure.
int flac_find(const uint8_t *d, int len, const flac_info *f, flac_header *h);
