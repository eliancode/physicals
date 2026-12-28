// DEFLATE compression: hash chains with lazy matching, as zlib's level 6, and for every block the cheapest of dynamic
// codes, the fixed codes and stored bytes.
#include "base/hash.h"
#include "codec/codec.h"

enum {
    WINDOW = 32768,
    HASH_BITS = 15,
    MAX_CHAIN = 128,
    GOOD_MATCH = 8,   // with a match this long waiting, search less
    MAX_LAZY = 16,    // with a match this long waiting, do not search
    NICE_MATCH = 128, // stop searching
    MAX_MATCH = 258,
    BLOCK_TOKENS = 32768,
    LITS = 286,
    DISTS = 30,
    PRES = 19,
};

typedef struct Writer {
    Buf *out;
    uint64_t bits;
    unsigned count;
} Writer;

typedef struct Deflate {
    Writer w;
    const uint8_t *in;
    size_t len;
    uint32_t head4[1 << HASH_BITS], head3[1 << HASH_BITS], prev[WINDOW];
    uint32_t tokens[BLOCK_TOKENS]; // a literal, or (length << 16) | distance
    size_t count, block_start;
    uint32_t lit_freq[LITS], dist_freq[DISTS];
    uint8_t length_code[MAX_MATCH + 1];
} Deflate;

static const uint16_t length_base[29] = {3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
                                         31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
static const uint8_t length_extra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                                         2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
static const uint16_t dist_base[30] = {1,    2,    3,    4,    5,    7,    9,    13,    17,    25,
                                       33,   49,   65,   97,   129,  193,  257,  385,   513,   769,
                                       1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
static const uint8_t dist_extra[30] = {0, 0, 0, 0, 1, 1, 2, 2,  3,  3,  4,  4,  5,  5,  6,
                                       6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

// ---- bits -----------------------------------------------------------------------------------------------------------
// At most 32 bits at a time.
static void put(Writer *w, uint32_t value, unsigned n) {
    w->bits |= (uint64_t)value << w->count;
    w->count += n;
    if (w->count >= 32) {
        uint8_t four[4] = {(uint8_t)w->bits, (uint8_t)(w->bits >> 8), (uint8_t)(w->bits >> 16),
                           (uint8_t)(w->bits >> 24)};
        buf_add(w->out, four, 4);
        w->bits >>= 32;
        w->count -= 32;
    }
}

static void put_flush(Writer *w) { // pads to a whole byte
    while (w->count) {
        buf_char(w->out, (char)(w->bits & 255));
        w->bits >>= 8;
        w->count -= MIN(w->count, 8);
    }
}

// ---- Huffman codes --------------------------------------------------------------------------------------------------
typedef struct Leaf {
    uint32_t freq;
    uint16_t symbol;
} Leaf;

static int by_freq(const void *a, const void *b) {
    const Leaf *x = a, *y = b;
    return x->freq != y->freq ? (x->freq < y->freq ? -1 : 1) : (int)x->symbol - (int)y->symbol;
}

// Code lengths of at most `limit` bits for these frequencies. At least two symbols get a code, so that it is complete.
static void code_lengths(const uint32_t *freq, unsigned symbols, unsigned limit, uint8_t *lens) {
    Leaf leaf[LITS];
    unsigned n = 0;
    memset(lens, 0, symbols);
    for (unsigned i = 0; i < symbols; i++)
        if (freq[i]) leaf[n++] = (Leaf){freq[i], (uint16_t)i};
    for (unsigned i = 0; n < 2; i++)
        if (!freq[i]) leaf[n++] = (Leaf){1, (uint16_t)i};
    qsort(leaf, n, sizeof *leaf, by_freq);

    // Two queues: the sorted leaves and the nodes made from them, which come out in order too.
    uint32_t weight[2 * LITS];
    uint16_t parent[2 * LITS], depth[2 * LITS];
    for (unsigned i = 0; i < n; i++) weight[i] = leaf[i].freq;
    unsigned next_leaf = 0, next_node = n, made = n;
    while (made < 2 * n - 1) {
        uint32_t sum = 0;
        for (int k = 0; k < 2; k++) {
            bool take_leaf = next_leaf < n && (next_node >= made || weight[next_leaf] <= weight[next_node]);
            unsigned pick = take_leaf ? next_leaf++ : next_node++;
            sum += weight[pick];
            parent[pick] = (uint16_t)made;
        }
        weight[made++] = sum;
    }
    unsigned bl_count[32] = {};
    int overflow = 0;
    depth[2 * n - 2] = 0;
    for (unsigned i = 2 * n - 2; i-- > 0;) {
        unsigned d = depth[parent[i]] + 1U;
        if (d > limit) {
            d = limit;
            overflow += i < n;
        }
        depth[i] = (uint16_t)d;
        if (i < n) bl_count[d]++;
    }
    if (overflow) {
        // Too deep leaves were cut to `limit`, which over-fills the code. Push shallower ones down until it fits.
        uint32_t kraft = 0;
        for (unsigned d = 1; d <= limit; d++) kraft += bl_count[d] << (limit - d);
        while (kraft > (1U << limit)) {
            unsigned d = limit - 1;
            while (!bl_count[d]) d--;
            bl_count[d]--;
            bl_count[d + 1] += 2;
            bl_count[limit]--;
            kraft--;
        }
    }
    // The rarest symbols get the longest codes.
    unsigned at = 0;
    for (unsigned d = limit; d >= 1; d--)
        for (unsigned k = 0; k < bl_count[d]; k++) lens[leaf[at++].symbol] = (uint8_t)d;
}

// Canonical codes, bit-reversed as they go on the wire.
static void codes_for(const uint8_t *lens, unsigned symbols, uint16_t *codes) {
    unsigned count[16] = {}, next[16] = {}, code = 0;
    for (unsigned i = 0; i < symbols; i++) count[lens[i]]++;
    count[0] = 0;
    for (unsigned len = 1; len <= 15; len++) {
        code = (code + count[len - 1]) << 1;
        next[len] = code;
    }
    for (unsigned i = 0; i < symbols; i++) {
        unsigned c = lens[i] ? next[lens[i]]++ : 0, out = 0;
        for (unsigned b = 0; b < lens[i]; b++, c >>= 1) out = (out << 1) | (c & 1);
        codes[i] = (uint16_t)out;
    }
}

// ---- blocks ---------------------------------------------------------------------------------------------------------
static unsigned dist_code(unsigned dist) {
    unsigned d = dist - 1;
    if (d < 4) return d;
    unsigned top = 31 - (unsigned)__builtin_clz(d);
    return 2 * top + ((d >> (top - 1)) & 1);
}

// The code lengths of a dynamic header, run-length coded: symbol in the low byte, extra bits above.
static unsigned run_lengths(const uint8_t *lens, unsigned n, uint16_t *out, uint32_t *freq) {
    unsigned made = 0;
    for (unsigned i = 0; i < n;) {
        unsigned run = 1;
        while (i + run < n && lens[i + run] == lens[i]) run++;
        i += run;
        uint8_t value = lens[i - 1];
        if (value == 0) {
            while (run >= 11) {
                unsigned k = MIN(run, 138);
                out[made++] = (uint16_t)(18 | ((k - 11) << 8));
                run -= k;
            }
            if (run >= 3) {
                out[made++] = (uint16_t)(17 | ((run - 3) << 8));
                run = 0;
            }
        } else {
            out[made++] = value;
            run--;
            while (run >= 3) {
                unsigned k = MIN(run, 6);
                out[made++] = (uint16_t)(16 | ((k - 3) << 8));
                run -= k;
            }
        }
        while (run--) out[made++] = value;
    }
    for (unsigned i = 0; i < made; i++) freq[out[i] & 255]++;
    return made;
}

static void put_tokens(Deflate *d, const uint8_t *lit_lens, const uint16_t *lit_codes, const uint8_t *dist_lens,
                       const uint16_t *dist_codes) {
    for (size_t i = 0; i < d->count; i++) {
        uint32_t t = d->tokens[i];
        if (t < 256) {
            put(&d->w, lit_codes[t], lit_lens[t]);
            continue;
        }
        unsigned len = t >> 16, dist = t & 0xffff, lc = d->length_code[len], dc = dist_code(dist);
        put(&d->w, lit_codes[257 + lc], lit_lens[257 + lc]);
        put(&d->w, len - length_base[lc], length_extra[lc]);
        put(&d->w, dist_codes[dc], dist_lens[dc]);
        put(&d->w, dist - dist_base[dc], dist_extra[dc]);
    }
    put(&d->w, lit_codes[256], lit_lens[256]);
}

static void put_stored(Deflate *d, size_t from, size_t to, bool last) {
    do {
        size_t n = MIN(to - from, 65535);
        put(&d->w, last && from + n == to, 1);
        put(&d->w, 0, 2);
        put_flush(&d->w);
        uint8_t head[4] = {(uint8_t)n, (uint8_t)(n >> 8), (uint8_t)~n, (uint8_t)(~n >> 8)};
        buf_add(d->w.out, head, 4);
        if (n) buf_add(d->w.out, d->in + from, n);
        from += n;
    } while (from < to);
}

// Writes the tokens collected so far, which stand for the input up to `end`.
static void flush_block(Deflate *d, size_t end, bool last) {
    static const uint8_t order[PRES] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
    d->lit_freq[256]++;
    uint8_t lit_lens[288], dist_lens[DISTS], pre_lens[PRES];
    code_lengths(d->lit_freq, LITS, 15, lit_lens);
    code_lengths(d->dist_freq, DISTS, 15, dist_lens);

    unsigned lits = LITS, dists = DISTS, pres = PRES;
    while (lits > 257 && !lit_lens[lits - 1]) lits--;
    while (dists > 1 && !dist_lens[dists - 1]) dists--;
    uint8_t all[LITS + DISTS];
    memcpy(all, lit_lens, lits);
    memcpy(all + lits, dist_lens, dists);
    uint16_t runs[LITS + DISTS];
    uint32_t pre_freq[PRES] = {};
    unsigned run_count = run_lengths(all, lits + dists, runs, pre_freq);
    code_lengths(pre_freq, PRES, 7, pre_lens);
    while (pres > 4 && !pre_lens[order[pres - 1]]) pres--;

    uint64_t dynamic = 14 + 3 * (uint64_t)pres, fixed = 0, extra = 0;
    for (unsigned i = 0; i < PRES; i++) dynamic += (uint64_t)pre_freq[i] * pre_lens[i];
    dynamic += 2 * (uint64_t)pre_freq[16] + 3 * (uint64_t)pre_freq[17] + 7 * (uint64_t)pre_freq[18];
    for (unsigned i = 0; i < LITS; i++) {
        dynamic += (uint64_t)d->lit_freq[i] * lit_lens[i];
        fixed += (uint64_t)d->lit_freq[i] * (i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8);
        if (i > 256) extra += (uint64_t)d->lit_freq[i] * length_extra[i - 257];
    }
    for (unsigned i = 0; i < DISTS; i++) {
        dynamic += (uint64_t)d->dist_freq[i] * dist_lens[i];
        fixed += (uint64_t)d->dist_freq[i] * 5;
        extra += (uint64_t)d->dist_freq[i] * dist_extra[i];
    }
    size_t raw = end - d->block_start;
    uint64_t stored = 8 * (uint64_t)raw + 40 * (uint64_t)(raw / 65535 + 1);

    uint16_t lit_codes[288], dist_codes[DISTS];
    if (stored < MIN(dynamic, fixed) + extra) {
        put_stored(d, d->block_start, end, last);
    } else if (fixed <= dynamic) {
        uint8_t fl[288], fd[DISTS];
        memset(fl, 8, 144);
        memset(fl + 144, 9, 112);
        memset(fl + 256, 7, 24);
        memset(fl + 280, 8, 8);
        memset(fd, 5, sizeof fd);
        codes_for(fl, 288, lit_codes);
        codes_for(fd, DISTS, dist_codes);
        put(&d->w, last, 1);
        put(&d->w, 1, 2);
        put_tokens(d, fl, lit_codes, fd, dist_codes);
    } else {
        uint16_t pre_codes[PRES];
        codes_for(lit_lens, LITS, lit_codes);
        codes_for(dist_lens, DISTS, dist_codes);
        codes_for(pre_lens, PRES, pre_codes);
        put(&d->w, last, 1);
        put(&d->w, 2, 2);
        put(&d->w, lits - 257, 5);
        put(&d->w, dists - 1, 5);
        put(&d->w, pres - 4, 4);
        for (unsigned i = 0; i < pres; i++) put(&d->w, pre_lens[order[i]], 3);
        for (unsigned i = 0; i < run_count; i++) {
            unsigned sym = runs[i] & 255;
            put(&d->w, pre_codes[sym], pre_lens[sym]);
            if (sym >= 16) put(&d->w, runs[i] >> 8, sym == 16 ? 2 : sym == 17 ? 3 : 7);
        }
        put_tokens(d, lit_lens, lit_codes, dist_lens, dist_codes);
    }
    d->count = 0;
    d->block_start = end;
    memset(d->lit_freq, 0, sizeof d->lit_freq);
    memset(d->dist_freq, 0, sizeof d->dist_freq);
}

// Adds a token that brings the input up to `end`.
static void token(Deflate *d, uint32_t t, size_t end) {
    d->tokens[d->count++] = t;
    if (t < 256) {
        d->lit_freq[t]++;
    } else {
        d->lit_freq[257 + d->length_code[t >> 16]]++;
        d->dist_freq[dist_code(t & 0xffff)]++;
    }
    if (d->count == BLOCK_TOKENS) flush_block(d, end, false);
}

// ---- matching -------------------------------------------------------------------------------------------------------
static uint32_t read32(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

static unsigned match_length(const uint8_t *a, const uint8_t *b, unsigned max) {
    unsigned n = 0;
    while (n + 8 <= max) {
        uint64_t x, y;
        memcpy(&x, a + n, 8);
        memcpy(&y, b + n, 8);
        if (x != y) {
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
            return n + (unsigned)__builtin_clzll(x ^ y) / 8;
#else
            return n + (unsigned)__builtin_ctzll(x ^ y) / 8;
#endif
        }
        n += 8;
    }
    while (n < max && a[n] == b[n]) n++;
    return n;
}

static unsigned hash_of(uint32_t v) { return (v * 0x9E3779B1U) >> (32 - HASH_BITS); }

// Adds `pos` to the tables and, when `chain` is not 0, returns the longest match before it that beats `best`.
// Positions are kept modulo 2^32: a stale or wrapped entry only gives a candidate that the bytes then rule out.
static unsigned find(Deflate *d, size_t pos, unsigned best, unsigned chain, unsigned *match_dist) {
    size_t left = d->len - pos;
    if (left < 4) return 0;
    const uint8_t *here = d->in + pos;
    uint32_t four = read32(here);
    unsigned h4 = hash_of(four), h3 = hash_of((uint32_t)here[0] | (uint32_t)here[1] << 8 | (uint32_t)here[2] << 16);
    uint32_t at = (uint32_t)pos, cand = d->head4[h4], cand3 = d->head3[h3];
    d->prev[pos % WINDOW] = cand;
    d->head4[h4] = at;
    d->head3[h3] = at;
    if (!chain) return 0;

    unsigned max = (unsigned)MIN(left, MAX_MATCH), found = 0, last = 0;
    if (best < 3) { // the nearest place with these three bytes
        unsigned dist = at - cand3;
        if (dist - 1 < 4096 && dist <= pos && !memcmp(here - dist, here, 3)) {
            found = best = 3;
            *match_dist = dist;
        }
    }
    if (best >= max) return found;
    while (chain--) {
        unsigned dist = at - cand;
        if (dist <= last || dist > WINDOW || dist > pos) break;
        const uint8_t *there = here - dist;
        if (there[best] == here[best] && read32(there) == four) {
            unsigned len = match_length(there, here, max);
            if (len > best) {
                found = best = len;
                *match_dist = dist;
                if (len >= NICE_MATCH || len >= max) break;
            }
        }
        last = dist;
        cand = d->prev[(pos - dist) % WINDOW];
    }
    return found;
}

static void compress(Deflate *d) {
    unsigned prev_len = 0, prev_dist = 0;
    bool waiting = false; // whether in[pos - 1] is not yet written
    size_t pos = 0;
    while (pos < d->len) {
        unsigned chain = prev_len >= MAX_LAZY ? 0 : prev_len >= GOOD_MATCH ? MAX_CHAIN / 4 : MAX_CHAIN;
        unsigned dist = 0;
        unsigned len = find(d, pos, prev_len > 2 ? prev_len : 2, chain, &dist);
        if (prev_len >= 3 && len <= prev_len) { // the match one byte back wins
            size_t end = pos - 1 + prev_len;
            token(d, (prev_len << 16) | prev_dist, end);
            for (size_t i = pos + 1; i < end; i++) find(d, i, 0, 0, &dist);
            pos = end;
            waiting = false;
            prev_len = 0;
        } else {
            if (waiting) token(d, d->in[pos - 1], pos);
            waiting = true;
            prev_len = len;
            prev_dist = dist;
            pos++;
        }
    }
    if (waiting) token(d, d->in[pos - 1], pos);
    flush_block(d, d->len, true);
    put_flush(&d->w);
}

static void deflate_into(Buf *out, Str in) {
    Deflate *d = xmalloc(sizeof *d);
    d->w.out = out;
    d->in = (const uint8_t *)in.ptr;
    d->len = in.len;
    for (unsigned code = 0; code < 29; code++)
        for (unsigned len = length_base[code]; len <= MAX_MATCH && len < length_base[code] + (1U << length_extra[code]);
             len++)
            d->length_code[len] = (uint8_t)code;
    d->length_code[MAX_MATCH] = 28;
    for (size_t i = 0; i < COUNT_OF(d->head4); i++) d->head4[i] = d->head3[i] = 0x80000000U;
    compress(d);
    free(d);
}

static Str owned_by(Arena *a, Buf *b) {
    buf_reserve(b, 1);
    b->ptr[b->len] = 0;
    arena_defer(a, free, b->ptr);
    return (Str){b->ptr, b->len};
}

Str deflate_raw(Arena *a, Str in) {
    Buf out = {};
    deflate_into(&out, in);
    return owned_by(a, &out);
}

Str deflate_zlib(Arena *a, Str in) {
    Buf out = {};
    buf_add(&out, "\x78\x9c", 2);
    deflate_into(&out, in);
    uint32_t sum = adler32(1, in.ptr, in.len);
    uint8_t tail[4] = {(uint8_t)(sum >> 24), (uint8_t)(sum >> 16), (uint8_t)(sum >> 8), (uint8_t)sum};
    buf_add(&out, tail, 4);
    return owned_by(a, &out);
}
