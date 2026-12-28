// DEFLATE, zlib and gzip decoding. One core (inflate_run) writes into a linear buffer whose start is the history a
// match may reach back into, and stops between symbols when the buffer is nearly full: the whole-buffer functions then
// grow it, the streaming reader hands it out and slides the window to the front.
#include "base/hash.h"
#include "codec/codec.h"

enum {
    LIT_BITS = 11,
    DIST_BITS = 8,
    PRE_BITS = 7,
    LIT_TABLE = 2400, // enough for 288 symbols with an 11 bit first level and codes up to 15 bits
    DIST_TABLE = 600,
    MARGIN = 274,    // one iteration writes at most 3 literals or one match of 258, copied 8 bytes at a time
    FAST_INPUT = 32, // bytes that one iteration of the fast loop can never exceed
    WINDOW = 32768,
    STREAM_OUT = 262144,
    CHUNK = 65536,
};

// A table entry: bits 0-4 how many bits to drop, bits 8-11 the code length (the extra bits sit above it), bits 12-15
// what it is, bits 16-31 the literal, base value or start of the second level.
enum { F_LIT = 1 << 12, F_END = 1 << 13, F_SUB = 1 << 14, F_BAD = 1 << 15 };

typedef enum Alphabet { ALPHA_PRE, ALPHA_LIT, ALPHA_DIST } Alphabet;
typedef enum State { ST_HEADER, ST_STORED, ST_HUFF, ST_DONE } State;
typedef enum Result { INF_DONE, INF_ROOM, INF_FAIL } Result;

typedef struct Inflate {
    const uint8_t *in, *in_end;
    Reader *src; // null: all input is at `in`, or the source has ended
    uint8_t *chunk;
    uint64_t bits;
    unsigned count, fake; // bits held, and how many zero bytes were made up past the end
    State state;
    bool last;
    size_t stored_left;
    const char *why; // set on INF_FAIL, unless the source failed (then src_err)
    const Err *src_err;
    uint32_t lit[LIT_TABLE];
    uint32_t dist[DIST_TABLE];
} Inflate;

static const uint16_t length_base[29] = {3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
                                         31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
static const uint8_t length_extra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                                         2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
static const uint16_t dist_base[30] = {1,    2,    3,    4,    5,    7,    9,    13,    17,    25,
                                       33,   49,   65,   97,   129,  193,  257,  385,   513,   769,
                                       1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
static const uint8_t dist_extra[30] = {0, 0, 0, 0, 1, 1, 2, 2,  3,  3,  4,  4,  5,  5,  6,
                                       6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

static uint32_t entry_for(Alphabet alpha, unsigned sym, unsigned codelen) {
    uint32_t e = codelen << 8;
    unsigned extra = 0;
    uint32_t value = sym;
    if (alpha == ALPHA_LIT) {
        if (sym < 256) {
            e |= F_LIT;
        } else if (sym == 256) {
            e |= F_END;
        } else if (sym < 286) {
            value = length_base[sym - 257];
            extra = length_extra[sym - 257];
        } else {
            e |= F_BAD;
        }
    } else if (alpha == ALPHA_DIST) {
        if (sym < 30) {
            value = dist_base[sym];
            extra = dist_extra[sym];
        } else {
            e |= F_BAD;
        }
    }
    return e | (value << 16) | (codelen + extra);
}

static unsigned reverse_bits(unsigned code, unsigned len) {
    unsigned out = 0;
    for (unsigned i = 0; i < len; i++, code >>= 1) out = (out << 1) | (code & 1);
    return out;
}

// Builds a two-level decoding table from code lengths, refusing codes zlib refuses.
static bool build_table(uint32_t *table, size_t table_size, unsigned first, Alphabet alpha, const uint8_t *lens,
                        unsigned symbols) {
    unsigned count[16] = {}, next[16];
    for (unsigned i = 0; i < symbols; i++) count[lens[i]]++;
    count[0] = 0;
    int left = 1;
    unsigned max = 0, used = 0, code = 0;
    for (unsigned len = 1; len <= 15; len++) {
        left = (left << 1) - (int)count[len];
        if (left < 0) return false;
        if (count[len]) max = len;
        used += count[len];
        code = (code + count[len - 1]) << 1;
        next[len] = code;
    }
    // Incomplete is fine only for a single one-bit code, or no distance code at all.
    if (left > 0 && (alpha == ALPHA_PRE || !(used == 0 ? alpha == ALPHA_DIST : used == 1 && max == 1))) return false;

    size_t size = (size_t)1 << first;
    for (size_t i = 0; i < size; i++) table[i] = F_BAD | 1;

    unsigned codes[288];
    uint8_t deepest[1 << LIT_BITS];
    memset(deepest, 0, size);
    for (unsigned sym = 0; sym < symbols; sym++) {
        unsigned len = lens[sym];
        if (!len) continue;
        codes[sym] = reverse_bits(next[len]++, len);
        if (len > first) {
            unsigned prefix = codes[sym] & (size - 1);
            if (len > deepest[prefix]) deepest[prefix] = (uint8_t)len;
        }
    }
    size_t end = size;
    for (size_t prefix = 0; prefix < size; prefix++) {
        if (!deepest[prefix]) continue;
        unsigned sub = deepest[prefix] - first;
        if (end + ((size_t)1 << sub) > table_size) return false;
        table[prefix] = F_SUB | ((uint32_t)end << 16) | (sub << 8) | first;
        for (size_t i = 0; i < ((size_t)1 << sub); i++) table[end + i] = F_BAD | 1;
        end += (size_t)1 << sub;
    }
    for (unsigned sym = 0; sym < symbols; sym++) {
        unsigned len = lens[sym];
        if (!len) continue;
        if (len <= first) {
            uint32_t e = entry_for(alpha, sym, len);
            for (size_t i = codes[sym]; i < size; i += (size_t)1 << len) table[i] = e;
        } else {
            uint32_t head = table[codes[sym] & (size - 1)];
            size_t start = head >> 16, sub_size = (size_t)1 << ((head >> 8) & 15);
            uint32_t e = entry_for(alpha, sym, len - first);
            for (size_t i = codes[sym] >> first; i < sub_size; i += (size_t)1 << (len - first)) table[start + i] = e;
        }
    }
    return true;
}

// ---- input ----------------------------------------------------------------------------------------------------------
static bool input_more(Inflate *z) {
    if (z->in < z->in_end) return true;
    if (!z->src) return false;
    ptrdiff_t n = z->src->read(z->src, z->chunk, CHUNK);
    if (n <= 0) {
        if (n < 0) z->src_err = &z->src->err;
        z->src = nullptr;
        return false;
    }
    z->in = z->chunk;
    z->in_end = z->chunk + n;
    return true;
}

static void need(Inflate *z, unsigned n) {
    while (z->count < n) {
        if (input_more(z))
            z->bits |= (uint64_t)*z->in++ << z->count;
        else
            z->fake++;
        z->count += 8;
    }
}

static void drop(Inflate *z, unsigned n) {
    z->bits >>= n;
    z->count -= n;
}

static uint32_t get(Inflate *z, unsigned n) {
    need(z, n);
    uint32_t v = (uint32_t)(z->bits & (((uint64_t)1 << n) - 1));
    drop(z, n);
    return v;
}

static bool overran(const Inflate *z) { return (uint64_t)z->fake * 8 > z->count; }

// The next byte after align_input, or -1 at the end of the input.
static int get_byte(Inflate *z) {
    if (z->count >= 8 && z->count / 8 > z->fake) return (int)get(z, 8);
    if (z->fake) return -1;
    z->bits = 0;
    return input_more(z) ? *z->in++ : -1;
}

static void align_input(Inflate *z) { drop(z, z->count & 7); }

static Result broken(Inflate *z, const char *why) {
    z->why = overran(z) || (z->fake && !z->src) ? "the compressed data ends too early" : why;
    return INF_FAIL;
}

// ---- block headers --------------------------------------------------------------------------------------------------
static bool fixed_tables(Inflate *z) {
    uint8_t lens[288];
    memset(lens, 8, 144);
    memset(lens + 144, 9, 112);
    memset(lens + 256, 7, 24);
    memset(lens + 280, 8, 8);
    uint8_t dists[32];
    memset(dists, 5, sizeof dists);
    return build_table(z->lit, LIT_TABLE, LIT_BITS, ALPHA_LIT, lens, 288) &&
           build_table(z->dist, DIST_TABLE, DIST_BITS, ALPHA_DIST, dists, 32);
}

static bool dynamic_tables(Inflate *z) {
    static const uint8_t order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
    unsigned lits = get(z, 5) + 257, dists = get(z, 5) + 1, pres = get(z, 4) + 4;
    if (lits > 286 || dists > 30) return false;
    uint8_t pre_lens[19] = {};
    for (unsigned i = 0; i < pres; i++) pre_lens[order[i]] = (uint8_t)get(z, 3);
    uint32_t pre[1 << PRE_BITS];
    if (!build_table(pre, 1 << PRE_BITS, PRE_BITS, ALPHA_PRE, pre_lens, 19)) return false;

    uint8_t lens[286 + 30];
    for (unsigned i = 0; i < lits + dists;) {
        need(z, PRE_BITS);
        uint32_t e = pre[z->bits & ((1 << PRE_BITS) - 1)];
        if (e & F_BAD) return false;
        drop(z, e & 31);
        unsigned sym = e >> 16, repeat = 1;
        uint8_t value = (uint8_t)sym;
        if (sym == 16) {
            if (i == 0) return false;
            value = lens[i - 1];
            repeat = 3 + get(z, 2);
        } else if (sym == 17) {
            value = 0;
            repeat = 3 + get(z, 3);
        } else if (sym == 18) {
            value = 0;
            repeat = 11 + get(z, 7);
        }
        if (repeat > lits + dists - i || overran(z)) return false;
        memset(lens + i, value, repeat);
        i += repeat;
    }
    if (lens[256] == 0) return false;
    return build_table(z->lit, LIT_TABLE, LIT_BITS, ALPHA_LIT, lens, lits) &&
           build_table(z->dist, DIST_TABLE, DIST_BITS, ALPHA_DIST, lens + lits, dists);
}

static bool block_header(Inflate *z) {
    z->last = get(z, 1);
    unsigned type = get(z, 2);
    if (type == 0) {
        align_input(z);
        unsigned len = get(z, 16), check = get(z, 16);
        if (overran(z) || (len ^ 0xffff) != check) return false;
        z->stored_left = len;
        z->state = ST_STORED;
        return true;
    }
    if (type == 3 || !(type == 1 ? fixed_tables(z) : dynamic_tables(z))) return false;
    z->state = ST_HUFF;
    return !overran(z);
}

// ---- symbols --------------------------------------------------------------------------------------------------------
[[gnu::always_inline]] static inline uint64_t load64(const uint8_t *p) {
    uint64_t v;
    memcpy(&v, p, 8);
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    v = __builtin_bswap64(v);
#endif
    return v;
}

// May write up to 7 bytes past `len`, which MARGIN allows for.
[[gnu::always_inline]] static inline void copy_match(uint8_t *out, size_t dist, size_t len) {
    const uint8_t *from = out - dist;
    if (dist >= 8) {
        uint8_t *end = out + len;
        do {
            memcpy(out, from, 8);
            out += 8;
            from += 8;
        } while (out < end);
    } else if (dist == 1) {
        memset(out, *from, len);
    } else {
        for (size_t i = 0; i < len; i++) out[i] = from[i];
    }
}

typedef enum Step { STEP_OK, STEP_END, STEP_BAD } Step;

// The loop that does nearly all the work: enough input and output are known to be there, so nothing is checked per bit.
static Step decode_fast(Inflate *z, uint8_t *base, size_t *pos, size_t cap) {
    const uint8_t *in = z->in, *in_limit = z->in_end - FAST_INPUT;
    uint8_t *out = base + *pos, *out_limit = base + cap - MARGIN;
    uint64_t bits = z->bits;
    unsigned count = z->count;
    const uint32_t *lit = z->lit, *dt = z->dist;
    Step step = STEP_OK;

#define REFILL()                                                                                                       \
    do {                                                                                                               \
        bits |= load64(in) << count;                                                                                   \
        in += (63 - count) >> 3;                                                                                       \
        count |= 56;                                                                                                   \
    } while (0)
#define DROP(n)                                                                                                        \
    do {                                                                                                               \
        bits >>= (n);                                                                                                  \
        count -= (n);                                                                                                  \
    } while (0)

    while (in <= in_limit && out <= out_limit) {
        REFILL();
        uint32_t e = lit[bits & ((1 << LIT_BITS) - 1)];
        if (e & F_LIT) {
            DROP(e & 31);
            *out++ = (uint8_t)(e >> 16);
            e = lit[bits & ((1 << LIT_BITS) - 1)];
            if (e & F_LIT) {
                DROP(e & 31);
                *out++ = (uint8_t)(e >> 16);
                e = lit[bits & ((1 << LIT_BITS) - 1)];
                if (e & F_LIT) {
                    DROP(e & 31);
                    *out++ = (uint8_t)(e >> 16);
                    continue;
                }
            }
            REFILL();
        }
        if (e & F_SUB) {
            DROP(LIT_BITS);
            e = lit[(e >> 16) + (bits & ((1U << ((e >> 8) & 15)) - 1))];
            if (e & F_LIT) {
                DROP(e & 31);
                *out++ = (uint8_t)(e >> 16);
                continue;
            }
        }
        if (e & (F_END | F_BAD)) {
            DROP(e & 31);
            step = e & F_END ? STEP_END : STEP_BAD;
            break;
        }
        uint64_t saved = bits;
        DROP(e & 31);
        size_t len = (e >> 16) + ((saved & (((uint64_t)1 << (e & 31)) - 1)) >> ((e >> 8) & 15));
        REFILL();
        uint32_t d = dt[bits & ((1 << DIST_BITS) - 1)];
        if (d & F_SUB) {
            DROP(DIST_BITS);
            d = dt[(d >> 16) + (bits & ((1U << ((d >> 8) & 15)) - 1))];
        }
        saved = bits;
        DROP(d & 31);
        size_t dist = (d >> 16) + ((saved & (((uint64_t)1 << (d & 31)) - 1)) >> ((d >> 8) & 15));
        if ((d & F_BAD) || dist > (size_t)(out - base)) {
            step = STEP_BAD;
            break;
        }
        copy_match(out, dist, len);
        out += len;
    }
#undef REFILL
#undef DROP
    z->in = in;
    z->bits = bits;
    z->count = count;
    *pos = (size_t)(out - base);
    return step;
}

// One symbol with every read checked, for the ends of the input.
static Step decode_one(Inflate *z, uint8_t *base, size_t *pos) {
    need(z, 15);
    uint32_t e = z->lit[z->bits & ((1 << LIT_BITS) - 1)];
    if (e & F_SUB) {
        drop(z, LIT_BITS);
        e = z->lit[(e >> 16) + (z->bits & ((1U << ((e >> 8) & 15)) - 1))];
    }
    if (e & F_BAD) return STEP_BAD;
    need(z, e & 31);
    uint32_t extra = (uint32_t)(z->bits & (((uint64_t)1 << (e & 31)) - 1)) >> ((e >> 8) & 15);
    drop(z, e & 31);
    if (overran(z)) return STEP_BAD;
    if (e & F_LIT) {
        base[(*pos)++] = (uint8_t)(e >> 16);
        return STEP_OK;
    }
    if (e & F_END) return STEP_END;
    size_t len = (e >> 16) + extra;

    need(z, 15);
    uint32_t d = z->dist[z->bits & ((1 << DIST_BITS) - 1)];
    if (d & F_SUB) {
        drop(z, DIST_BITS);
        d = z->dist[(d >> 16) + (z->bits & ((1U << ((d >> 8) & 15)) - 1))];
    }
    if (d & F_BAD) return STEP_BAD;
    need(z, d & 31);
    size_t dist = (d >> 16) + ((uint32_t)(z->bits & (((uint64_t)1 << (d & 31)) - 1)) >> ((d >> 8) & 15));
    drop(z, d & 31);
    if (overran(z) || dist > *pos) return STEP_BAD;
    copy_match(base + *pos, dist, len);
    *pos += len;
    return STEP_OK;
}

static Result stored(Inflate *z, uint8_t *base, size_t *pos, size_t cap) {
    while (z->stored_left) {
        if (*pos >= cap) return INF_ROOM;
        if (z->count >= 8) { // bytes already taken into the bit buffer
            base[(*pos)++] = (uint8_t)get(z, 8);
            z->stored_left--;
            if (overran(z)) return broken(z, "the compressed data ends too early");
            continue;
        }
        z->bits = 0;
        if (!input_more(z)) return broken(z, "the compressed data ends too early");
        size_t n = MIN(MIN(z->stored_left, cap - *pos), (size_t)(z->in_end - z->in));
        memcpy(base + *pos, z->in, n);
        z->in += n;
        *pos += n;
        z->stored_left -= n;
    }
    return INF_DONE;
}

// Decodes into base[*pos..cap). INF_ROOM: call again with room for at least MARGIN bytes, keeping 32 KiB of history.
static Result inflate_run(Inflate *z, uint8_t *base, size_t *pos, size_t cap) {
    for (;;) {
        if (z->state == ST_DONE) return INF_DONE;
        if (z->state == ST_HEADER) {
            if (!block_header(z)) return broken(z, "the compressed data has a bad block header");
        } else if (z->state == ST_STORED) {
            Result r = stored(z, base, pos, cap);
            if (r != INF_DONE) return r;
            z->state = z->last ? ST_DONE : ST_HEADER;
        } else {
            if (*pos + MARGIN > cap) return INF_ROOM;
            Step step = STEP_OK;
            if (z->in_end - z->in >= FAST_INPUT) step = decode_fast(z, base, pos, cap);
            if (step == STEP_OK && z->in_end - z->in < FAST_INPUT && *pos + MARGIN <= cap)
                step = decode_one(z, base, pos);
            if (step == STEP_BAD) return broken(z, "the compressed data is damaged");
            if (step == STEP_END) z->state = z->last ? ST_DONE : ST_HEADER;
        }
    }
}

// ---- whole buffers --------------------------------------------------------------------------------------------------
// Inflates everything z has into a new buffer the arena owns, with a NUL past the end.
static bool inflate_all(Arena *a, Inflate *z, size_t max_out, Str *out, Err *err) {
    size_t limit = max_out < SIZE_MAX / 2 ? max_out + MARGIN + 1 : SIZE_MAX / 2;
    size_t have = (size_t)(z->in_end - z->in);
    size_t cap = MIN(limit, have < SIZE_MAX / 8 ? have * 4 + 4096 : limit);
    uint8_t *data = xmalloc(cap + 1);
    size_t pos = 0;
    for (;;) {
        Result r = inflate_run(z, data, &pos, cap);
        if (r == INF_FAIL) {
            free(data);
            return fail(a, err, CODEC_DAMAGED, "%s", z->why);
        }
        if (pos > max_out || (r == INF_ROOM && cap == limit)) {
            free(data);
            return fail(a, err, CODEC_TOO_BIG, "the data unpacks to more than the limit of %zu bytes", max_out);
        }
        if (r == INF_DONE) break;
        cap = cap > limit / 2 ? limit : cap * 2;
        data = xrealloc(data, cap + 1);
    }
    if (cap - pos > 65536) data = xrealloc(data, pos + 1);
    data[pos] = 0;
    arena_defer(a, free, data);
    *out = (Str){(char *)data, pos};
    return true;
}

static Inflate *inflate_over(Str in) {
    Inflate *z = xmalloc(sizeof *z);
    z->in = (const uint8_t *)(in.ptr ? in.ptr : "");
    z->in_end = z->in + in.len;
    return z;
}

bool inflate_raw(Arena *a, Str in, size_t max_out, Str *out, Err *err) {
    Inflate *z = inflate_over(in);
    bool ok = inflate_all(a, z, max_out, out, err);
    free(z);
    return ok;
}

bool inflate_zlib(Arena *a, Str in, size_t max_out, Str *out, Err *err) {
    const uint8_t *p = (const uint8_t *)in.ptr;
    if (in.len < 6 || (p[0] & 15) != 8 || (p[0] >> 4) > 7 || (p[0] * 256 + p[1]) % 31 != 0)
        return fail(a, err, CODEC_DAMAGED, "this is not zlib data");
    if (p[1] & 32) return fail(a, err, CODEC_UNSUPPORTED, "zlib data with a preset dictionary is not supported");
    Inflate *z = inflate_over((Str){in.ptr + 2, in.len - 2});
    bool ok = inflate_all(a, z, max_out, out, err);
    if (ok) {
        align_input(z);
        uint32_t want = 0;
        for (int i = 0; i < 4 && ok; i++) {
            int byte = get_byte(z);
            if (byte < 0) ok = fail(a, err, CODEC_DAMAGED, "the compressed data ends too early");
            want = (want << 8) | (uint32_t)(byte & 255);
        }
        if (ok && want != adler32(1, out->ptr, out->len))
            ok = fail(a, err, CODEC_DAMAGED, "the zlib checksum does not match");
    }
    free(z);
    return ok;
}

// ---- streams --------------------------------------------------------------------------------------------------------
typedef struct InflateReader {
    Reader r;
    Arena *a;
    Inflate *z;
    uint8_t *out;
    size_t given, filled; // out[given..filled) is waiting to be read
    bool gzip, in_member, finished, failed;
    uint32_t crc, size;
} InflateReader;

static bool stream_fail(InflateReader *s, const char *why) {
    s->failed = true;
    if (s->z->src_err) return fail(s->a, &s->r.err, s->z->src_err->kind, "%.*s", STR_ARG(s->z->src_err->msg));
    return fail(s->a, &s->r.err, CODEC_DAMAGED, "%s", why);
}

static bool skip_bytes(Inflate *z, size_t n) {
    while (n--)
        if (get_byte(z) < 0) return false;
    return true;
}

static bool skip_text(Inflate *z) {
    for (size_t i = 0; i < 65536; i++) {
        int byte = get_byte(z);
        if (byte <= 0) return byte == 0;
    }
    return false;
}

// Reads the header of the next gzip member. At the end of the input (also zero padding) `finished` is set.
static bool gzip_header(InflateReader *s) {
    Inflate *z = s->z;
    int id = get_byte(z);
    if (s->in_member) { // after a member: the end, another member, or zero padding
        while (id == 0) {
            id = get_byte(z);
            if (id > 0) return stream_fail(s, "there is unknown data after the gzip stream");
        }
        if (id < 0) {
            if (z->src_err) return stream_fail(s, "");
            s->finished = true;
            return true;
        }
    }
    int id2 = get_byte(z), method = get_byte(z), flags = get_byte(z);
    if (id != 0x1f || id2 != 0x8b || method != 8 || flags < 0 || (flags & 0xe0))
        return stream_fail(s, s->in_member ? "there is unknown data after the gzip stream" : "this is not gzip data");
    bool ok = skip_bytes(z, 6);
    if (ok && (flags & 4)) {
        int lo = get_byte(z), hi = get_byte(z);
        ok = lo >= 0 && hi >= 0 && skip_bytes(z, (size_t)lo | ((size_t)hi << 8));
    }
    if (ok && (flags & 8)) ok = skip_text(z);
    if (ok && (flags & 16)) ok = skip_text(z);
    if (ok && (flags & 2)) ok = skip_bytes(z, 2);
    if (!ok) return stream_fail(s, "the gzip header ends too early");
    s->in_member = true;
    s->crc = 0;
    s->size = 0;
    z->state = ST_HEADER;
    return true;
}

static bool gzip_trailer(InflateReader *s) {
    align_input(s->z);
    uint32_t want[2] = {};
    for (int i = 0; i < 8; i++) {
        int byte = get_byte(s->z);
        if (byte < 0) return stream_fail(s, "the gzip data ends too early");
        want[i / 4] |= (uint32_t)byte << (8 * (i % 4));
    }
    if (want[0] != s->crc || want[1] != s->size) return stream_fail(s, "the gzip checksum does not match");
    return gzip_header(s);
}

static bool stream_fill(InflateReader *s) {
    if (s->filled > WINDOW) { // keep what matches may still reach
        memmove(s->out, s->out + s->filled - WINDOW, WINDOW);
        s->filled = s->given = WINDOW;
    }
    size_t start = s->filled;
    Result r = inflate_run(s->z, s->out, &s->filled, WINDOW + STREAM_OUT + MARGIN);
    if (r == INF_FAIL) return stream_fail(s, s->z->why);
    if (!s->gzip) {
        s->finished = r == INF_DONE;
        return true;
    }
    s->crc = crc32(s->crc, s->out + start, s->filled - start);
    s->size += (uint32_t)(s->filled - start);
    return r != INF_DONE || gzip_trailer(s);
}

static ptrdiff_t stream_read(Reader *r, void *buf, size_t len) {
    InflateReader *s = (InflateReader *)r;
    if (s->failed) return -1;
    if (len == 0) return 0;
    while (s->given == s->filled) {
        if (s->finished) return 0;
        if (s->gzip && !s->in_member && !gzip_header(s)) return -1;
        if (!stream_fill(s)) return -1;
    }
    size_t n = MIN(len, s->filled - s->given);
    memcpy(buf, s->out + s->given, n);
    s->given += n;
    return (ptrdiff_t)n;
}

static Reader *stream_new(Arena *a, Reader *in, bool gzip) {
    InflateReader *s = NEW(a, InflateReader);
    s->r.read = stream_read;
    s->a = a;
    s->gzip = gzip;
    s->z = xmalloc(sizeof *s->z);
    s->z->src = in;
    s->z->chunk = xmalloc(CHUNK);
    s->z->in = s->z->in_end = s->z->chunk;
    s->out = xmalloc(WINDOW + STREAM_OUT + MARGIN);
    arena_defer(a, free, s->z->chunk);
    arena_defer(a, free, s->z);
    arena_defer(a, free, s->out);
    return &s->r;
}

Reader *reader_inflate(Arena *a, Reader *in) { return stream_new(a, in, false); }
Reader *reader_gzip(Arena *a, Reader *in) { return stream_new(a, in, true); }
