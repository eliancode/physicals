// Zstandard decompression (RFC 8878), everything but dictionaries, as a Reader.
//
// Decoded blocks go into a ring of window + 2 blocks. When it wraps, matches that reach behind its start read from the
// end of the previous round, which the current round cannot have overwritten yet.
//
// Bytes are copied in chunks of 16 that may run past the end of a copy, so every buffer read or written has slack.
#include "base/hash.h"
#include "codec/codec.h"

enum {
    BLOCK_LIMIT = 128 * 1024,
    WINDOW_LIMIT = 128 * 1024 * 1024,
    SLACK = 64,
    IN_CAP = BLOCK_LIMIT + 64 * 1024,
    HUF_BITS = 11,
    LL_LOG = 9,
    ML_LOG = 9,
    OF_LOG = 8,
    WEIGHT_LOG = 6,
    LL_SYMBOLS = 36,
    ML_SYMBOLS = 53,
    OF_SYMBOLS = 32,
};

// One state of a sequence table: the value this code stands for, and how to reach the next state.
typedef struct SeqEntry {
    uint16_t next;
    uint8_t state_bits, extra_bits;
    uint32_t base;
} SeqEntry;

typedef struct SeqTable {
    const SeqEntry *entries; // null: no table yet, so "repeat" is an error
    unsigned log;
    SeqEntry own[1 << LL_LOG];
} SeqTable;

typedef struct FseEntry {
    uint16_t next;
    uint8_t symbol, bits;
} FseEntry;
typedef struct HufEntry {
    uint8_t symbol, bits;
} HufEntry;

typedef struct Xxh64 {
    uint64_t v[4], total;
    uint8_t mem[32];
    size_t fill;
} Xxh64;

typedef enum Stage { STAGE_FRAME, STAGE_BLOCK, STAGE_END, STAGE_FAILED } Stage;

typedef struct Zstd {
    Reader r;
    Reader *in;
    Arena *arena;
    Stage stage;
    bool any_frame;

    uint8_t *ibuf; // IN_CAP + SLACK
    size_t ipos, iend;

    uint8_t *win;
    size_t win_alloc, cap, pos, ext_end, out_pos;

    // The current frame.
    uint64_t window, content, produced;
    size_t block_max;
    bool has_content, has_checksum;
    Xxh64 sum;
    uint32_t rep[3];
    bool has_huf;
    unsigned huf_bits;

    const uint8_t *lit;
    size_t lit_len;

    HufEntry huf[1 << HUF_BITS];
    SeqTable ll, of, ml;
    SeqEntry ll_default[1 << 6], of_default[1 << 5], ml_default[1 << 6];
    uint8_t lit_buf[BLOCK_LIMIT + SLACK];
} Zstd;

static inline uint32_t le32(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, 4);
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    v = __builtin_bswap32(v);
#endif
    return v;
}
static inline uint64_t le64(const uint8_t *p) {
    uint64_t v;
    memcpy(&v, p, 8);
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    v = __builtin_bswap64(v);
#endif
    return v;
}
static inline unsigned high_bit(uint32_t v) { return 31 - (unsigned)__builtin_clz(v); } // v != 0

static bool damaged(Zstd *z, const char *what) {
    fail(z->arena, &z->r.err, CODEC_DAMAGED, "damaged zstd data: %s", what);
    return false; // said here, so that the analyzers know it
}

// ---- xxh64, in pieces -----------------------------------------------------------------------------------------------
static const uint64_t P1 = 0x9E3779B185EBCA87ULL, P2 = 0xC2B2AE3D27D4EB4FULL, P3 = 0x165667B19E3779F9ULL,
                      P4 = 0x85EBCA77C2B2AE63ULL, P5 = 0x27D4EB2F165667C5ULL;

static inline uint64_t rotl(uint64_t v, int n) { return (v << n) | (v >> (64 - n)); }
static inline uint64_t xxh_round(uint64_t acc, uint64_t in) { return rotl(acc + in * P2, 31) * P1; }

static void xxh_init(Xxh64 *s) { *s = (Xxh64){.v = {P1 + P2, P2, 0, -P1}}; }

static void xxh_stripe(Xxh64 *s, const uint8_t *p) {
    for (int i = 0; i < 4; i++) s->v[i] = xxh_round(s->v[i], le64(p + 8 * i));
}

static void xxh_add(Xxh64 *s, const uint8_t *p, size_t len) {
    s->total += len;
    if (s->fill) {
        size_t n = MIN(32 - s->fill, len);
        memcpy(s->mem + s->fill, p, n);
        s->fill += n, p += n, len -= n;
        if (s->fill < 32) return;
        xxh_stripe(s, s->mem);
        s->fill = 0;
    }
    for (; len >= 32; p += 32, len -= 32) xxh_stripe(s, p);
    memcpy(s->mem, p, len);
    s->fill = len;
}

static uint64_t xxh_end(const Xxh64 *s) {
    uint64_t h = P5;
    if (s->total >= 32) {
        h = rotl(s->v[0], 1) + rotl(s->v[1], 7) + rotl(s->v[2], 12) + rotl(s->v[3], 18);
        for (int i = 0; i < 4; i++) h = (h ^ xxh_round(0, s->v[i])) * P1 + P4;
    }
    h += s->total;
    const uint8_t *p = s->mem;
    size_t len = s->fill;
    for (; len >= 8; p += 8, len -= 8) h = rotl(h ^ xxh_round(0, le64(p)), 27) * P1 + P4;
    if (len >= 4) h = rotl(h ^ le32(p) * P1, 23) * P2 + P3, p += 4, len -= 4;
    for (; len; p++, len--) h = rotl(h ^ *p * P5, 11) * P1;
    h = (h ^ (h >> 33)) * P2;
    h = (h ^ (h >> 29)) * P3;
    return h ^ (h >> 32);
}

// ---- input ----------------------------------------------------------------------------------------------------------
// Makes `n` bytes (at most IN_CAP) available at ibuf + ipos. 1: they are, 0: the input ends first, -1: it failed.
static int need(Zstd *z, size_t n) {
    if (z->iend - z->ipos >= n) return 1;
    memmove(z->ibuf, z->ibuf + z->ipos, z->iend - z->ipos);
    z->iend -= z->ipos;
    z->ipos = 0;
    while (z->iend < n) {
        ptrdiff_t got = z->in->read(z->in, z->ibuf + z->iend, IN_CAP - z->iend);
        if (got < 0) {
            z->r.err = z->in->err;
            return -1;
        }
        if (got == 0) return 0;
        z->iend += (size_t)got;
    }
    return 1;
}

// The next `n` bytes, consumed; null on failure. Valid until the next call.
static const uint8_t *take(Zstd *z, size_t n) {
    int got = need(z, n);
    if (got == 0) damaged(z, "it ends too early");
    if (got != 1) return nullptr;
    const uint8_t *p = z->ibuf + z->ipos;
    z->ipos += n;
    return p;
}

// ---- the backward bit stream ----------------------------------------------------------------------------------------
typedef struct Bits {
    uint64_t c;    // 8 bytes of the stream, the next bit at the top after `used` bits
    unsigned used; // more than 64 once more was read than there is
    const uint8_t *ptr, *start;
} Bits;

static bool bits_init(Bits *b, const uint8_t *src, size_t size) {
    if (size == 0 || src[size - 1] == 0) return false;
    b->start = src;
    b->used = 8 - high_bit(src[size - 1]); // the marker bit and the zeros above it
    if (size >= 8) {
        b->ptr = src + size - 8;
        b->c = le64(b->ptr);
    } else {
        b->ptr = src;
        b->c = 0;
        for (size_t i = 0; i < size; i++) b->c |= (uint64_t)src[i] << (8 * i);
        b->used += (unsigned)(8 - size) * 8;
    }
    return true;
}

// Afterwards at least 57 bits can be read, unless the stream is near its start.
static inline void bits_refill(Bits *b) {
    size_t bytes = b->used >> 3, left = (size_t)(b->ptr - b->start);
    if (bytes > left) bytes = left;
    if (bytes == 0) return;
    b->ptr -= bytes;
    b->used -= (unsigned)bytes * 8;
    b->c = le64(b->ptr);
}

static inline uint32_t bits_read(Bits *b, unsigned n) { // n <= 32
    uint64_t v = ((b->c << (b->used & 63)) >> 1) >> (63 - n);
    b->used += n;
    return (uint32_t)v;
}

static inline bool bits_done(const Bits *b) { return b->ptr == b->start && b->used == 64; }

// ---- FSE ------------------------------------------------------------------------------------------------------------
// Up to 32 bits from a forward stream; zeros past its end.
static uint32_t forward_peek(const uint8_t *src, size_t size, size_t bit) {
    uint64_t v = 0;
    for (size_t i = 0; i < 5 && (bit >> 3) + i < size; i++) v |= (uint64_t)src[(bit >> 3) + i] << (8 * i);
    return (uint32_t)(v >> (bit & 7));
}

// Reads a table description. `norm` gets one probability per symbol (-1: "less than 1").
static bool fse_read_counts(const uint8_t *src, size_t size, int16_t *norm, unsigned max_symbols, unsigned max_log,
                            unsigned *symbols, unsigned *log, size_t *used) {
    if (size == 0) return false;
    unsigned al = (src[0] & 15) + 5;
    if (al > max_log) return false;
    size_t bit = 4;
    int remaining = (1 << al) + 1, threshold = 1 << al;
    unsigned nbits = al + 1, n = 0;
    bool after_zero = false;
    while (remaining > 1) {
        if (after_zero) {
            unsigned repeat;
            do {
                repeat = forward_peek(src, size, bit) & 3;
                bit += 2;
                if (n + repeat > max_symbols) return false;
                for (unsigned i = 0; i < repeat; i++) norm[n++] = 0;
            } while (repeat == 3);
        }
        if (n >= max_symbols || bit > size * 8) return false;
        uint32_t v = forward_peek(src, size, bit);
        int max = 2 * threshold - 1 - remaining;
        int count = (int)(v & (uint32_t)(threshold - 1));
        if (count < max) {
            bit += nbits - 1;
        } else {
            count = (int)(v & (uint32_t)(2 * threshold - 1));
            if (count >= threshold) count -= max;
            bit += nbits;
        }
        count--;
        remaining -= count < 0 ? -count : count;
        norm[n++] = (int16_t)count;
        after_zero = count == 0;
        while (remaining < threshold) nbits--, threshold >>= 1;
    }
    if (remaining != 1 || bit > size * 8) return false;
    *symbols = n;
    *log = al;
    *used = (bit + 7) / 8;
    return true;
}

// The counts add up to the table size: fse_read_counts and the predefined distributions see to that.
static void fse_build(FseEntry *table, const int16_t *norm, unsigned symbols, unsigned log) {
    unsigned size = 1u << log, high = size - 1, mask = size - 1;
    uint16_t next[256];
    for (unsigned s = 0; s < symbols; s++) {
        if (norm[s] == -1) {
            table[high--].symbol = (uint8_t)s;
            next[s] = 1;
        } else {
            next[s] = (uint16_t)norm[s];
        }
    }
    unsigned step = (size >> 1) + (size >> 3) + 3, pos = 0;
    for (unsigned s = 0; s < symbols; s++) {
        for (int i = 0; i < norm[s]; i++) {
            table[pos].symbol = (uint8_t)s;
            do pos = (pos + step) & mask;
            while (pos > high);
        }
    }
    for (unsigned u = 0; u < size; u++) {
        unsigned x = next[table[u].symbol]++;
        table[u].bits = (uint8_t)(log - high_bit(x));
        table[u].next = (uint16_t)((x << table[u].bits) - size);
    }
}

// ---- sequence tables ------------------------------------------------------------------------------------------------
static const uint32_t LL_BASE[LL_SYMBOLS] = {0,  1,  2,   3,   4,   5,    6,    7,    8,    9,     10,    11,
                                             12, 13, 14,  15,  16,  18,   20,   22,   24,   28,    32,    40,
                                             48, 64, 128, 256, 512, 1024, 2048, 4096, 8192, 16384, 32768, 65536};
static const uint8_t LL_EXTRA[LL_SYMBOLS] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,  0,  0,  0,  0,  1,  1,
                                             1, 1, 2, 2, 3, 3, 4, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
static const uint32_t ML_BASE[ML_SYMBOLS] = {3,  4,   5,   6,   7,    8,    9,    10,   11,    12,    13,   14, 15, 16,
                                             17, 18,  19,  20,  21,   22,   23,   24,   25,    26,    27,   28, 29, 30,
                                             31, 32,  33,  34,  35,   37,   39,   41,   43,    47,    51,   59, 67, 83,
                                             99, 131, 259, 515, 1027, 2051, 4099, 8195, 16387, 32771, 65539};
static const uint8_t ML_EXTRA[ML_SYMBOLS] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,  0,  0,  0,  0,  0,  0, 0,
                                             0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,  0,  0,  0,  1,  1,  1, 1,
                                             2, 2, 3, 3, 4, 4, 5, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
static const int16_t LL_NORM[LL_SYMBOLS] = {4, 3, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 1, 1,  1,  2,  2,
                                            2, 2, 2, 2, 2, 2, 2, 3, 2, 1, 1, 1, 1, 1, -1, -1, -1, -1};
static const int16_t ML_NORM[ML_SYMBOLS] = {1, 4, 3, 2, 2, 2, 2, 2, 2, 1, 1,  1,  1,  1,  1,  1,  1, 1,
                                            1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,  1,  1,  1,  1,  1,  1, 1,
                                            1, 1, 1, 1, 1, 1, 1, 1, 1, 1, -1, -1, -1, -1, -1, -1, -1};
static const int16_t OF_NORM[29] = {1, 1, 1, 1, 1, 1, 2, 2, 2, 1,  1,  1,  1,  1, 1,
                                    1, 1, 1, 1, 1, 1, 1, 1, 1, -1, -1, -1, -1, -1};

// Which of the three codes a table is for. A null `base` is the offset code: the value of code n is 1 << n.
typedef struct SeqKind {
    const uint32_t *base;
    const uint8_t *extra;
    unsigned symbols, max_log;
} SeqKind;
static const SeqKind LL_KIND = {LL_BASE, LL_EXTRA, LL_SYMBOLS, LL_LOG};
static const SeqKind ML_KIND = {ML_BASE, ML_EXTRA, ML_SYMBOLS, ML_LOG};
static const SeqKind OF_KIND = {nullptr, nullptr, OF_SYMBOLS, OF_LOG};

static SeqEntry seq_entry(const SeqKind *k, unsigned symbol) {
    if (!k->base) return (SeqEntry){.extra_bits = (uint8_t)symbol, .base = (uint32_t)1 << symbol};
    return (SeqEntry){.extra_bits = k->extra[symbol], .base = k->base[symbol]};
}

static void seq_build(SeqEntry *out, const SeqKind *k, const int16_t *norm, unsigned symbols, unsigned log) {
    FseEntry fse[1 << LL_LOG];
    fse_build(fse, norm, symbols, log);
    for (unsigned u = 0; u < 1u << log; u++) {
        out[u] = seq_entry(k, fse[u].symbol);
        out[u].next = fse[u].next;
        out[u].state_bits = fse[u].bits;
    }
}

// Sets up the table of one code from the block, according to its mode. Advances *src.
static bool seq_table(Zstd *z, SeqTable *t, const SeqKind *k, unsigned mode, const SeqEntry *predefined,
                      unsigned predefined_log, const uint8_t **src, const uint8_t *end) {
    switch (mode) {
    case 0:
        t->entries = predefined;
        t->log = predefined_log;
        return true;
    case 1:
        if (*src >= end || **src >= k->symbols) return damaged(z, "bad single-code table");
        t->own[0] = seq_entry(k, *(*src)++);
        t->entries = t->own;
        t->log = 0;
        return true;
    case 2: {
        int16_t norm[ML_SYMBOLS];
        unsigned symbols, log;
        size_t used;
        if (!fse_read_counts(*src, (size_t)(end - *src), norm, k->symbols, k->max_log, &symbols, &log, &used))
            return damaged(z, "bad sequence table");
        seq_build(t->own, k, norm, symbols, log);
        t->entries = t->own;
        t->log = log;
        *src += used;
        return true;
    }
    default:
        if (!t->entries) return damaged(z, "no sequence table to repeat");
        return true;
    }
}

// ---- Huffman --------------------------------------------------------------------------------------------------------
// The weights of a tree, stored as an FSE stream read by two states in turns.
static bool huf_fse_weights(const uint8_t *src, size_t size, uint8_t *weights, unsigned *count) {
    int16_t norm[13];
    unsigned symbols, log;
    size_t used;
    if (!fse_read_counts(src, size, norm, COUNT_OF(norm), WEIGHT_LOG, &symbols, &log, &used)) return false;
    FseEntry table[1 << WEIGHT_LOG];
    fse_build(table, norm, symbols, log);
    Bits b;
    if (!bits_init(&b, src + used, size - used)) return false;
    unsigned state[2];
    state[0] = bits_read(&b, log);
    state[1] = bits_read(&b, log);
    if (b.used > 64) return false;
    unsigned n = 0;
    for (unsigned turn = 0;; turn ^= 1) {
        if (n >= 254) return false;
        weights[n++] = table[state[turn]].symbol;
        bits_refill(&b);
        state[turn] = table[state[turn]].next + bits_read(&b, table[state[turn]].bits);
        if (b.used > 64) { // the stream is used up: the other state still holds one symbol
            weights[n++] = table[state[turn ^ 1]].symbol;
            break;
        }
    }
    *count = n;
    return true;
}

// Reads a tree description and builds the decoding table. *used: the bytes it took.
static bool huf_read_table(Zstd *z, const uint8_t *src, size_t size, size_t *used) {
    uint8_t weights[256];
    unsigned n = 0;
    if (size == 0) return damaged(z, "no Huffman tree");
    unsigned head = src[0];
    if (head >= 128) {
        n = head - 127;
        size_t bytes = (n + 1) / 2;
        if (1 + bytes > size) return damaged(z, "Huffman tree cut off");
        for (unsigned i = 0; i < n; i++) weights[i] = i & 1 ? src[1 + i / 2] & 15 : src[1 + i / 2] >> 4;
        *used = 1 + bytes;
    } else {
        if (head == 0 || 1 + (size_t)head > size) return damaged(z, "Huffman tree cut off");
        if (!huf_fse_weights(src + 1, head, weights, &n)) return damaged(z, "bad Huffman weights");
        *used = 1 + head;
    }
    // The last weight is not stored: it completes the sum to a power of two.
    uint32_t sum = 0, count[HUF_BITS + 1] = {0};
    for (unsigned i = 0; i < n; i++) {
        if (weights[i] > HUF_BITS) return damaged(z, "Huffman weight too large");
        count[weights[i]]++;
        sum += (1u << weights[i]) >> 1;
    }
    if (sum == 0) return damaged(z, "empty Huffman tree");
    unsigned bits = high_bit(sum) + 1;
    if (bits > HUF_BITS) return damaged(z, "Huffman codes too long");
    uint32_t rest = (1u << bits) - sum;
    if (rest & (rest - 1)) return damaged(z, "Huffman weights do not add up");
    weights[n] = (uint8_t)(high_bit(rest) + 1);
    count[weights[n]]++;
    n++;
    uint32_t start[HUF_BITS + 1], at = 0;
    for (unsigned w = 1; w <= bits; w++) {
        start[w] = at;
        at += count[w] << (w - 1);
    }
    for (unsigned s = 0; s < n; s++) {
        unsigned w = weights[s];
        if (!w) continue;
        HufEntry e = {(uint8_t)s, (uint8_t)(bits + 1 - w)};
        for (uint32_t i = 0; i < 1u << (w - 1); i++) z->huf[start[w] + i] = e;
        start[w] += 1u << (w - 1);
    }
    z->huf_bits = bits;
    z->has_huf = true;
    return true;
}

static inline uint8_t huf_symbol(const HufEntry *table, unsigned shift, Bits *b) {
    HufEntry e = table[(b->c << (b->used & 63)) >> shift];
    b->used += e.bits;
    return e.symbol;
}

static bool huf_finish(const HufEntry *table, unsigned shift, Bits *b, uint8_t *out, uint8_t *end) {
    while (out < end) {
        bits_refill(b);
        *out++ = huf_symbol(table, shift, b);
    }
    return bits_done(b);
}

static bool huf_one_stream(Zstd *z, const uint8_t *src, size_t size, uint8_t *out, size_t len) {
    Bits b;
    if (!bits_init(&b, src, size)) return damaged(z, "bad literal stream");
    if (!huf_finish(z->huf, 64 - z->huf_bits, &b, out, out + len)) return damaged(z, "literal stream length is wrong");
    return true;
}

static bool huf_four_streams(Zstd *z, const uint8_t *src, size_t size, uint8_t *out, size_t len) {
    if (size < 10) return damaged(z, "literal streams cut off");
    size_t sizes[4], total = 6, seg = (len + 3) / 4;
    for (int i = 0; i < 3; i++) {
        sizes[i] = (size_t)src[2 * i] | (size_t)src[2 * i + 1] << 8;
        total += sizes[i];
    }
    if (total >= size || 3 * seg > len) return damaged(z, "bad literal stream sizes");
    sizes[3] = size - total;
    Bits b[4];
    uint8_t *op[4], *end[4];
    const uint8_t *p = src + 6;
    for (int i = 0; i < 4; i++) {
        if (!bits_init(&b[i], p, sizes[i])) return damaged(z, "bad literal stream");
        p += sizes[i];
        op[i] = out + seg * (size_t)i;
        end[i] = i == 3 ? out + len : op[i] + seg;
    }
    const HufEntry *table = z->huf;
    unsigned shift = 64 - z->huf_bits;
    // The fast loop: 5 symbols of at most 11 bits from each stream per refill. The last stream is the shortest.
    Bits a0 = b[0], a1 = b[1], a2 = b[2], a3 = b[3];
    uint8_t *o0 = op[0], *o1 = op[1], *o2 = op[2], *o3 = op[3];
    while (end[3] - o3 >= 5 && a0.ptr - a0.start >= 8 && a1.ptr - a1.start >= 8 && a2.ptr - a2.start >= 8 &&
           a3.ptr - a3.start >= 8) {
        bits_refill(&a0);
        bits_refill(&a1);
        bits_refill(&a2);
        bits_refill(&a3);
        for (int i = 0; i < 5; i++) {
            o0[i] = huf_symbol(table, shift, &a0);
            o1[i] = huf_symbol(table, shift, &a1);
            o2[i] = huf_symbol(table, shift, &a2);
            o3[i] = huf_symbol(table, shift, &a3);
        }
        o0 += 5, o1 += 5, o2 += 5, o3 += 5;
    }
    bool ok = huf_finish(table, shift, &a0, o0, end[0]);
    ok &= huf_finish(table, shift, &a1, o1, end[1]);
    ok &= huf_finish(table, shift, &a2, o2, end[2]);
    ok &= huf_finish(table, shift, &a3, o3, end[3]);
    if (!ok) return damaged(z, "literal stream length is wrong");
    return true;
}

// ---- literals -------------------------------------------------------------------------------------------------------
static bool literals(Zstd *z, const uint8_t *src, size_t size, size_t *used) {
    if (size < 1) return damaged(z, "no literals section");
    unsigned type = src[0] & 3, format = (src[0] >> 2) & 3;
    if (type < 2) { // raw or one repeated byte
        size_t head = format == 1 ? 2 : format == 3 ? 3 : 1;
        if (head > size) return damaged(z, "literals header cut off");
        size_t len = src[0] >> 3;
        if (head > 1) len = (size_t)(src[0] >> 4) | (size_t)src[1] << 4;
        if (head > 2) len |= (size_t)src[2] << 12;
        if (len > z->block_max) return damaged(z, "too many literals");
        z->lit_len = len;
        if (type == 0) {
            if (len > size - head) return damaged(z, "literals cut off");
            z->lit = src + head;
            *used = head + len;
        } else {
            if (head + 1 > size) return damaged(z, "literals cut off");
            memset(z->lit_buf, src[head], len + SLACK);
            z->lit = z->lit_buf;
            *used = head + 1;
        }
        return true;
    }
    size_t head = format < 2 ? 3 : format == 2 ? 4 : 5;
    unsigned width = format < 2 ? 10 : format == 2 ? 14 : 18;
    if (head > size) return damaged(z, "literals header cut off");
    uint64_t v = 0;
    for (size_t i = 0; i < head; i++) v |= (uint64_t)src[i] << (8 * i);
    size_t len = (v >> 4) & ((1u << width) - 1), packed = (v >> (4 + width)) & ((1u << width) - 1);
    if (len > z->block_max || packed > size - head) return damaged(z, "bad literals sizes");
    const uint8_t *p = src + head;
    size_t left = packed;
    if (type == 2) {
        size_t tree = 0;
        if (!huf_read_table(z, p, left, &tree)) return false;
        p += tree, left -= tree;
    } else if (!z->has_huf) {
        return damaged(z, "no Huffman tree to reuse");
    }
    bool ok = format == 0 ? huf_one_stream(z, p, left, z->lit_buf, len) : huf_four_streams(z, p, left, z->lit_buf, len);
    z->lit = z->lit_buf;
    z->lit_len = len;
    *used = head + packed;
    return ok;
}

// ---- sequences ------------------------------------------------------------------------------------------------------
static inline void copy16(uint8_t *dst, const uint8_t *src) { memcpy(dst, src, 16); }

static inline void wild_copy(uint8_t *dst, const uint8_t *src, size_t len) { // writes up to 32 bytes even when len is 0
    uint8_t *end = dst + len;
    copy16(dst, src);
    copy16(dst + 16, src + 16);
    while ((dst += 32) < end) {
        src += 32;
        copy16(dst, src);
        copy16(dst + 16, src + 16);
    }
}

// A match inside this round of the ring: it may overlap what it writes.
static inline void match_copy(uint8_t *dst, size_t offset, size_t len) {
    const uint8_t *src = dst - offset;
    uint8_t *end = dst + len;
    if (offset >= 16) {
        do {
            copy16(dst, src);
            dst += 16, src += 16;
        } while (dst < end);
    } else if (offset == 1) {
        memset(dst, *src, len);
    } else {
        for (size_t i = 0; i < 16; i++) dst[i] = src[i];
        dst += 16;
        // From here on copy from a whole number of periods back, at least 16 bytes.
        size_t back = offset * ((15 + offset) / offset);
        while (dst < end) {
            copy16(dst, dst - back);
            dst += 16;
        }
    }
}

// Decodes and executes the sequences, then appends the remaining literals. *out_len: the size of the block.
static bool sequences(Zstd *z, const uint8_t *src, const uint8_t *end, size_t *out_len) {
    if (src >= end) return damaged(z, "no sequences section");
    size_t count = *src++;
    if (count >= 128) {
        size_t more = count == 255 ? 2 : 1;
        if ((size_t)(end - src) < more) return damaged(z, "sequences header cut off");
        count = count == 255 ? (size_t)src[0] + ((size_t)src[1] << 8) + 0x7F00 : ((count - 128) << 8) + src[0];
        src += more;
    }
    uint8_t *base = z->win, *op = base + z->pos, *block = op, *limit = op + z->block_max;
    const uint8_t *lit = z->lit, *lit_end = lit + z->lit_len;

    if (count) {
        if (src >= end) return damaged(z, "sequences cut off");
        unsigned modes = *src++;
        if (modes & 3) return damaged(z, "reserved bits are set");
        if (!seq_table(z, &z->ll, &LL_KIND, modes >> 6, z->ll_default, 6, &src, end)) return false;
        if (!seq_table(z, &z->of, &OF_KIND, (modes >> 4) & 3, z->of_default, 5, &src, end)) return false;
        if (!seq_table(z, &z->ml, &ML_KIND, (modes >> 2) & 3, z->ml_default, 6, &src, end)) return false;
        Bits b;
        if (!bits_init(&b, src, (size_t)(end - src))) return damaged(z, "bad sequence stream");
        const SeqEntry *lt = z->ll.entries, *ot = z->of.entries, *mt = z->ml.entries;
        unsigned ls = bits_read(&b, z->ll.log), os = bits_read(&b, z->of.log);
        bits_refill(&b);
        unsigned ms = bits_read(&b, z->ml.log);
        size_t r1 = z->rep[0], r2 = z->rep[1], r3 = z->rep[2];
        // How far back the first byte of the block may reach.
        uint64_t history = z->produced;
        size_t window = (size_t)z->window;

        for (size_t i = count; i; i--) {
            SeqEntry l = lt[ls], o = ot[os], m = mt[ms];
            bits_refill(&b);
            size_t value = (size_t)o.base + bits_read(&b, o.extra_bits);
            size_t ml = m.base + bits_read(&b, m.extra_bits);
            bits_refill(&b);
            size_t ll = l.base + bits_read(&b, l.extra_bits);

            size_t offset;
            if (o.extra_bits > 1) { // the value is above 3: a new offset
                offset = value - 3;
                r3 = r2, r2 = r1, r1 = offset;
            } else {
                size_t which = value - 1 + (ll == 0);
                if (which == 0) {
                    offset = r1;
                } else {
                    offset = which == 1 ? r2 : which == 2 ? r3 : r1 - 1;
                    if (which != 1) r3 = r2;
                    r2 = r1, r1 = offset;
                }
            }
            if (i != 1) {
                ls = l.next + bits_read(&b, l.state_bits);
                ms = m.next + bits_read(&b, m.state_bits);
                os = o.next + bits_read(&b, o.state_bits);
            }

            if (ll > (size_t)(lit_end - lit) || ll + ml > (size_t)(limit - op)) return damaged(z, "sequence too long");
            wild_copy(op, lit, ll);
            op += ll, lit += ll;

            uint64_t reach = history + (uint64_t)(op - block);
            if (offset == 0 || offset > window || offset > reach) return damaged(z, "match offset out of range");
            size_t here = (size_t)(op - base);
            if (offset > here) { // starts in the previous round
                size_t behind = offset - here, first = MIN(behind, ml);
                memmove(op, base + z->ext_end - behind, first);
                for (size_t k = first; k < ml; k++) op[k] = *(op + k - offset);
            } else {
                match_copy(op, offset, ml);
            }
            op += ml;
        }
        if (!bits_done(&b)) return damaged(z, "sequence stream length is wrong");
        z->rep[0] = (uint32_t)r1, z->rep[1] = (uint32_t)r2, z->rep[2] = (uint32_t)r3;
    } else if (src != end) {
        return damaged(z, "data after an empty sequences section");
    }
    size_t rest = (size_t)(lit_end - lit);
    if (rest > (size_t)(limit - op)) return damaged(z, "block too long");
    memcpy(op, lit, rest);
    *out_len = (size_t)(op + rest - block);
    return true;
}

// ---- frames and blocks ----------------------------------------------------------------------------------------------
static bool skip(Zstd *z, uint64_t n) {
    while (n) {
        size_t step = (size_t)MIN(n, (uint64_t)BLOCK_LIMIT);
        if (!take(z, step)) return false;
        n -= step;
    }
    return true;
}

static bool frame_header(Zstd *z) {
    int got = need(z, 4);
    if (got < 0) return false;
    if (got == 0) {
        if (z->iend != z->ipos || !z->any_frame) return damaged(z, "it ends too early");
        z->stage = STAGE_END;
        return true;
    }
    uint32_t magic = le32(take(z, 4));
    if ((magic & 0xFFFFFFF0u) == 0x184D2A50u) {
        const uint8_t *p = take(z, 4);
        if (!p || !skip(z, le32(p))) return false;
        z->any_frame = true;
        return true;
    }
    if (magic != 0xFD2FB528u) return damaged(z, "not a zstd frame");

    const uint8_t *p = take(z, 1);
    if (!p) return false;
    unsigned d = p[0], fcs_flag = d >> 6, single = (d >> 5) & 1, dict_flag = d & 3;
    if (d & 8) return damaged(z, "reserved bit is set");
    uint64_t window = 0;
    if (!single) {
        if (!(p = take(z, 1))) return false;
        uint64_t unit = (uint64_t)1 << (10 + (p[0] >> 3));
        window = unit + unit / 8 * (p[0] & 7);
    }
    unsigned dict_bytes = dict_flag == 3 ? 4 : dict_flag;
    unsigned fcs_bytes = fcs_flag == 0 ? single : 1u << fcs_flag;
    if (!(p = take(z, dict_bytes + fcs_bytes))) return false;
    uint32_t dict = 0;
    for (unsigned i = 0; i < dict_bytes; i++) dict |= (uint32_t)p[i] << (8 * i);
    if (dict) return fail(z->arena, &z->r.err, CODEC_UNSUPPORTED, "zstd data needs a dictionary");
    uint64_t content = 0;
    for (unsigned i = 0; i < fcs_bytes; i++) content |= (uint64_t)p[dict_bytes + i] << (8 * i);
    if (fcs_bytes == 2) content += 256;
    if (single) window = content;
    if (window > WINDOW_LIMIT)
        return fail(z->arena, &z->r.err, CODEC_UNSUPPORTED, "zstd data needs a window larger than 128 MiB");

    z->window = window;
    z->content = content;
    z->has_content = fcs_bytes != 0;
    z->has_checksum = (d >> 2) & 1;
    z->block_max = (size_t)MIN(window, (uint64_t)BLOCK_LIMIT);
    z->produced = 0;

    // A frame that says it is smaller than its window never needs more history than its size.
    size_t history = (size_t)(z->has_content ? MIN(window, content) : window);
    z->cap = history + 2 * (size_t)BLOCK_LIMIT + 2 * SLACK;
    if (z->cap > z->win_alloc) {
        free(z->win);
        z->win = xmalloc(z->cap);
        z->win_alloc = z->cap;
    }
    z->pos = z->out_pos = z->ext_end = 0;
    z->rep[0] = 1, z->rep[1] = 4, z->rep[2] = 8;
    z->has_huf = false;
    z->ll.entries = z->of.entries = z->ml.entries = nullptr;
    xxh_init(&z->sum);
    z->stage = STAGE_BLOCK;
    z->any_frame = true;
    return true;
}

// Decodes one block into win[out_pos .. pos) and, after the last one, checks the frame.
static bool block(Zstd *z) {
    const uint8_t *p = take(z, 3);
    if (!p) return false;
    uint32_t head = (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16;
    bool last = head & 1;
    unsigned type = (head >> 1) & 3;
    size_t size = head >> 3, len = 0;
    if (type == 3) return damaged(z, "reserved block type");
    if (size > (type == 2 ? (size_t)BLOCK_LIMIT : z->block_max)) return damaged(z, "block too long");

    if (z->pos + z->block_max + SLACK > z->cap) {
        z->ext_end = z->pos;
        z->pos = 0;
    }
    z->out_pos = z->pos;
    if (type == 0) {
        if (!(p = take(z, size))) return false;
        memcpy(z->win + z->pos, p, size);
        len = size;
    } else if (type == 1) {
        if (!(p = take(z, 1))) return false;
        memset(z->win + z->pos, p[0], size);
        len = size;
    } else {
        if (!(p = take(z, size))) return false;
        size_t used = 0;
        if (!literals(z, p, size, &used)) return false;
        if (!sequences(z, p + used, p + size, &len)) return false;
    }
    z->pos += len;
    z->produced += len;
    if (z->has_content && z->produced > z->content) return damaged(z, "more data than the frame declares");
    if (z->has_checksum) xxh_add(&z->sum, z->win + z->out_pos, len);
    if (!last) return true;

    if (z->has_content && z->produced != z->content) return damaged(z, "less data than the frame declares");
    if (z->has_checksum) {
        if (!(p = take(z, 4))) return false;
        if (le32(p) != (uint32_t)xxh_end(&z->sum)) return damaged(z, "checksum does not match");
    }
    z->stage = STAGE_FRAME;
    return true;
}

static ptrdiff_t zstd_read(Reader *r, void *buf, size_t len) {
    Zstd *z = (Zstd *)r;
    if (z->stage == STAGE_FAILED) return -1;
    while (z->out_pos == z->pos) {
        if (z->stage == STAGE_END || len == 0) return 0;
        bool ok = z->stage == STAGE_FRAME ? frame_header(z) : block(z);
        if (!ok) {
            z->stage = STAGE_FAILED;
            return -1;
        }
    }
    size_t n = MIN(len, z->pos - z->out_pos);
    memcpy(buf, z->win + z->out_pos, n);
    z->out_pos += n;
    return (ptrdiff_t)n;
}

static void zstd_free(void *p) { free(((Zstd *)p)->win); }

Reader *reader_zstd(Arena *a, Reader *in) {
    Zstd *z = NEW(a, Zstd);
    z->r.read = zstd_read;
    z->in = in;
    z->arena = a;
    z->ibuf = arena_alloc(a, IN_CAP + SLACK);
    seq_build(z->ll_default, &LL_KIND, LL_NORM, LL_SYMBOLS, 6);
    seq_build(z->of_default, &OF_KIND, OF_NORM, COUNT_OF(OF_NORM), 5);
    seq_build(z->ml_default, &ML_KIND, ML_NORM, ML_SYMBOLS, 6);
    arena_defer(a, zstd_free, z);
    return &z->r;
}
