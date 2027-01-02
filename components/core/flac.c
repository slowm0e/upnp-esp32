// FLAC as described in RFC 9639. Every frame is checked against its own checksum before it is played.
#include "flac.h"
#include <string.h>

// ---------------------------------------------------------------- bits

typedef struct {
    const uint8_t *p, *end;
    uint32_t cache;     // the next bits, from the top
    int n;              // how many of them are valid
    int over;           // bytes read past the end, as zeros
} bits;

static inline void fill(bits *b) {
    while (b->n <= 24) {
        uint32_t v = 0;
        if (b->p < b->end) v = *b->p++;
        else b->over++;
        b->cache |= v << (24 - b->n);
        b->n += 8;
    }
}

static inline uint32_t get(bits *b, int n) {    // 0 to 25 bits
    if (!n) return 0;
    if (b->n < n) fill(b);
    uint32_t v = b->cache >> (32 - n);
    b->cache <<= n;
    b->n -= n;
    return v;
}

static inline uint32_t get_long(bits *b, int n) {   // 0 to 32 bits
    if (n <= 16) return get(b, n);
    uint32_t hi = get(b, n - 16);
    return hi << 16 | get(b, 16);
}

static inline int32_t sign(uint32_t v, int n) { return n ? (int32_t)(v << (32 - n)) >> (32 - n) : 0; }
static inline int32_t get_signed(bits *b, int n) { return sign(get_long(b, n), n); }

static inline uint32_t unary(bits *b) {     // zeros before the next one
    uint32_t n = 0;
    while (!b->cache) {
        n += (uint32_t)b->n;
        b->n = 0;
        if (b->over > 8) return n;          // the data has ended, the caller notices
        fill(b);
    }
    int z = __builtin_clz(b->cache);        // never beyond the valid bits, the rest is zero
    b->cache <<= z;
    b->cache <<= 1;
    b->n -= z + 1;
    return n + (uint32_t)z;
}

static int consumed(const bits *b, const uint8_t *start) { return (int)(b->p - start) + b->over - b->n / 8; }

// ---------------------------------------------------------------- checksums

static uint8_t crc8(const uint8_t *d, int n) {
    unsigned c = 0;
    while (n--) {
        c ^= *d++;
        for (int i = 0; i < 8; i++) c = c & 0x80 ? (c << 1 ^ 7) & 255 : c << 1;
    }
    return (uint8_t)c;
}

static uint16_t crc16(const uint8_t *d, int n) {
    static const uint16_t t[16] = {     // polynomial 0x8005, half a byte at a time
        0x0000, 0x8005, 0x800F, 0x000A, 0x801B, 0x001E, 0x0014, 0x8011,
        0x8033, 0x0036, 0x003C, 0x8039, 0x0028, 0x802D, 0x8027, 0x0022};
    unsigned c = 0;
    while (n--) {
        unsigned v = *d++;
        c = (c << 4 & 0xFFFF) ^ t[(c >> 12) ^ (v >> 4)];
        c = (c << 4 & 0xFFFF) ^ t[(c >> 12) ^ (v & 15)];
    }
    return (uint16_t)c;
}

// ---------------------------------------------------------------- file and frame headers

bool flac_open(const uint8_t *h, flac_info *f) {
    memset(f, 0, sizeof *f);
    if (memcmp(h, "fLaC", 4) || (h[4] & 127) || (h[5] << 16 | h[6] << 8 | h[7]) != 34) return false;
    const uint8_t *s = h + 8;
    int min = s[0] << 8 | s[1];
    f->max_block = s[2] << 8 | s[3];
    f->fixed = min == f->max_block;
    f->rate = s[10] << 12 | s[11] << 4 | s[12] >> 4;
    f->channels = (s[12] >> 1 & 7) + 1;
    f->bits = ((s[12] & 1) << 4 | s[13] >> 4) + 1;
    f->samples = (int64_t)(s[13] & 15) << 32 | (int64_t)s[14] << 24 | s[15] << 16 | s[16] << 8 | s[17];
    return f->rate > 0 && f->max_block >= 16;
}

bool flac_supported(const flac_info *f) {
    return f->rate >= 16000 && f->rate <= 48000 && f->channels <= 2 && f->bits >= 8 && f->bits <= 24 && f->max_block <= FLAC_MAX_BLOCK;
}

int flac_frame_header(const uint8_t *in, int len, const flac_info *f, flac_header *h) {
    const uint8_t *d = in;
    static const uint16_t rates[12] = {0, 882, 1764, 1920, 80, 160, 2205, 240, 320, 441, 480, 960};     // × 100 Hz, but for 22050
    static const uint8_t sizes[8] = {0, 8, 12, 255, 16, 20, 24, 32};
    if (len < 2) return len < 1 || d[0] == 0xFF ? FLAC_MORE : FLAC_BAD;
    if (d[0] != 0xFF || (d[1] & 0xFE) != 0xF8) return FLAC_BAD;
    uint8_t end[16] = {0};
    if (len < 16) { memcpy(end, d, (size_t)len); d = end; }     // the last frame can be shorter than the longest header
    int bs = d[2] >> 4, sr = d[2] & 15, n = 4;
    h->assignment = d[3] >> 4;
    int size = sizes[d[3] >> 1 & 7];
    if (!bs || sr == 15 || (d[3] & 1) || (size && size != f->bits)) return FLAC_BAD;
    if (f->channels == 1 ? h->assignment != 0 : h->assignment != 1 && (h->assignment < 8 || h->assignment > 10)) return FLAC_BAD;

    // The number of the frame or the sample, written like a UTF-8 character of up to 7 bytes.
    int more = 0;
    int64_t number = d[n++];
    if (number >= 0x80) {
        while (more < 7 && number & (0x80 >> (more + 1))) more++;
        if (!more || more > 6) return FLAC_BAD;
        number &= 0x3F >> more;
        for (int i = 0; i < more; i++, n++) {
            if ((d[n] & 0xC0) != 0x80) return FLAC_BAD;
            number = number << 6 | (d[n] & 0x3F);
        }
    }
    if (bs == 1) h->samples = 192;
    else if (bs <= 5) h->samples = 576 << (bs - 2);
    else if (bs == 6) h->samples = d[n++] + 1;
    else if (bs == 7) { h->samples = (d[n] << 8 | d[n + 1]) + 1; n += 2; }
    else h->samples = 256 << (bs - 8);
    int rate = f->rate;
    if (sr == 6) rate = 22050;
    else if (sr && sr < 12) rate = rates[sr] * 100;
    else if (sr == 12) rate = d[n++] * 1000;
    else if (sr >= 13) { rate = (d[n] << 8 | d[n + 1]) * (sr == 14 ? 10 : 1); n += 2; }
    if (rate != f->rate || h->samples > f->max_block || h->samples > FLAC_MAX_BLOCK) return FLAC_BAD;
    if (n >= len) return FLAC_MORE;
    if (crc8(d, n) != d[n]) return FLAC_BAD;
    h->first = d[1] & 1 || !f->fixed ? number : number * f->max_block;
    return n + 1;
}

int flac_find(const uint8_t *d, int len, const flac_info *f, flac_header *h) {
    for (int i = 0; i + 16 <= len; i++) {
        const uint8_t *s = memchr(d + i, 0xFF, (size_t)(len - 15 - i));
        if (!s) return -1;
        i = (int)(s - d);
        if (flac_frame_header(s, len - i, f, h) > 0) return i;
    }
    return -1;
}

// ---------------------------------------------------------------- one channel of a frame

// What the prediction was off by, in Rice code. out[order…] is filled.
static bool residual(bits *b, int32_t *out, int count, int order) {
    int method = (int)get(b, 2), parts = (int)get(b, 4);
    int each = count >> parts, width = method ? 5 : 4, escape = method ? 31 : 15;
    if (method > 1 || each << parts != count || each < order) return false;
    int32_t *o = out + order;
    for (int part = 0; part < 1 << parts; part++) {
        int n = part ? each : each - order, k = (int)get(b, width);
        if (k == escape) {
            int raw = (int)get(b, 5);
            while (n--) *o++ = get_signed(b, raw);
        } else {
            while (n--) {
                uint32_t u = unary(b) << k;
                if (b->n < k) fill(b);
                if (k > 24) u |= get_long(b, k);
                else if (k) { u |= b->cache >> (32 - k); b->cache <<= k; b->n -= k; }
                *o++ = (int32_t)(u >> 1 ^ -(u & 1));
            }
        }
        if (b->over > 8) return false;
    }
    return true;
}

// Damaged data may overflow, so the sums are done without a sign. The checksum finds it afterwards.
static void fixed(int32_t *s, int n, int order) {
#define S(k) (uint32_t)s[i - k]
    switch (order) {
    case 1: for (int i = 1; i < n; i++) s[i] = (int32_t)(S(0) + S(1)); break;
    case 2: for (int i = 2; i < n; i++) s[i] = (int32_t)(S(0) + 2 * S(1) - S(2)); break;
    case 3: for (int i = 3; i < n; i++) s[i] = (int32_t)(S(0) + 3 * S(1) - 3 * S(2) + S(3)); break;
    case 4: for (int i = 4; i < n; i++) s[i] = (int32_t)(S(0) + 4 * S(1) - 6 * S(2) + 4 * S(3) - S(4)); break;
    default: break;
    }
#undef S
}

static void predict_short(int32_t *s, int n, const int32_t *c, int order, int shift) {
    for (int i = order; i < n; i++) {
        const int32_t *h = s + i;
        uint32_t sum = 0;
        int k = 0;
        for (; k + 4 <= order; k += 4)
            sum += (uint32_t)c[k] * (uint32_t)h[-k - 1] + (uint32_t)c[k + 1] * (uint32_t)h[-k - 2] +
                   (uint32_t)c[k + 2] * (uint32_t)h[-k - 3] + (uint32_t)c[k + 3] * (uint32_t)h[-k - 4];
        for (; k < order; k++) sum += (uint32_t)c[k] * (uint32_t)h[-k - 1];
        s[i] = (int32_t)((uint32_t)s[i] + (uint32_t)((int32_t)sum >> shift));
    }
}

static void predict_long(int32_t *s, int n, const int32_t *c, int order, int shift) {
    for (int i = order; i < n; i++) {
        const int32_t *h = s + i;
        int64_t sum = 0;
        for (int k = 0; k < order; k++) sum += (int64_t)c[k] * h[-k - 1];
        s[i] = (int32_t)((uint32_t)s[i] + (uint32_t)(sum >> shift));
    }
}

static bool channel(bits *b, int32_t *s, int n, int size) {
    if (get(b, 1)) return false;
    int type = (int)get(b, 6), wasted = 0;
    if (get(b, 1)) wasted = (int)unary(b) + 1;
    size -= wasted;
    if (size < 1) return false;
    if (type == 0) {
        int32_t v = get_signed(b, size);
        for (int i = 0; i < n; i++) s[i] = v;
    } else if (type == 1) {
        for (int i = 0; i < n; i++) s[i] = get_signed(b, size);
    } else if (type >= 8 && type <= 12) {
        int order = type - 8;
        if (order > n) return false;
        for (int i = 0; i < order; i++) s[i] = get_signed(b, size);
        if (!residual(b, s, n, order)) return false;
        fixed(s, n, order);
    } else if (type >= 32) {
        int order = type - 31;
        int32_t c[32];
        if (order > n) return false;
        for (int i = 0; i < order; i++) s[i] = get_signed(b, size);
        int precision = (int)get(b, 4) + 1, shift = (int)get(b, 5);
        if (precision == 16 || shift > 15) return false;
        for (int i = 0; i < order; i++) c[i] = get_signed(b, precision);
        if (!residual(b, s, n, order)) return false;
        int sum_bits = size + precision + (order > 1 ? 32 - __builtin_clz((unsigned)order - 1) : 0);
        if (sum_bits <= 32) predict_short(s, n, c, order, shift);
        else predict_long(s, n, c, order, shift);
    } else return false;
    if (wasted) for (int i = 0; i < n; i++) s[i] = (int32_t)((uint32_t)s[i] << wasted);
    return true;
}

int flac_decode(const uint8_t *d, int len, const flac_info *f, flac_header *h, int32_t *const out[2]) {
    int head = flac_frame_header(d, len, f, h);
    if (head <= 0) return head;
    bits b = {.p = d + head, .end = d + len};
    int32_t *l = out[0], *r = out[1];
    int n = h->samples, a = h->assignment;
    bool ok = channel(&b, l, n, f->bits + (a == 9)) && (a == 0 || channel(&b, r, n, f->bits + (a == 8 || a == 10)));
    int used = consumed(&b, d);
    if (used + 2 > len) return FLAC_MORE;
    if (!ok || crc16(d, used) != (d[used] << 8 | d[used + 1])) return FLAC_BAD;
    switch (a) {
    case 0: memcpy(r, l, (size_t)n * sizeof *l); break;
    case 8: for (int i = 0; i < n; i++) r[i] = l[i] - r[i]; break;
    case 9: for (int i = 0; i < n; i++) l[i] += r[i]; break;
    case 10:
        for (int i = 0; i < n; i++) {
            int32_t side = r[i], mid = l[i] * 2 | (side & 1);
            l[i] = (mid + side) >> 1;
            r[i] = (mid - side) >> 1;
        }
        break;
    default: break;
    }
    return used + 2;
}
