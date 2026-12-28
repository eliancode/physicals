// bzip2 decompression as a Reader. Several streams in a row are read; randomised blocks, which no compressor has
// written since 0.9.5, are refused.
//
// A block is decoded whole (Huffman codes, move-to-front, zero runs), then turned back with the inverse Burrows-Wheeler
// transform while its bytes are handed out.
#include "codec/codec.h"

enum {
    IN_CAP = 64 * 1024,
    BLOCK_UNIT = 100000,
    GROUPS = 6,
    SYMBOLS = 258,
    SELECTORS = 18002,
    CODE_BITS = 20,
    FAST_BITS = 10,
    GROUP_RUN = 50,
};

typedef struct Code {
    uint16_t fast[1 << FAST_BITS]; // symbol | length << 9; 0: longer than FAST_BITS, or no code
    uint32_t limit[CODE_BITS + 1], first[CODE_BITS + 1];
    uint16_t offset[CODE_BITS + 1], perm[SYMBOLS];
} Code;

typedef enum Stage { STAGE_STREAM, STAGE_HEADER, STAGE_BLOCK, STAGE_END, STAGE_FAILED } Stage;

typedef struct Bzip2 {
    Reader r;
    Reader *in;
    Arena *arena;
    Stage stage;
    bool any_stream;

    uint8_t ibuf[IN_CAP];
    size_t ipos, iend;
    uint64_t bits; // the next bit is the top one
    unsigned nbits;

    uint32_t *tt; // the block: the byte in the low 8 bits, then the link of the inverse transform
    size_t tt_cap, block_max;
    uint32_t stream_crc, block_crc, crc;

    // Where the output of the current block stands.
    uint32_t link;
    size_t left;     // bytes of the block not yet taken from tt
    unsigned run;    // how many equal bytes in a row, up to 4
    unsigned repeat; // copies of `last` still to hand out
    uint8_t last;

    uint32_t crc_table[8][256];
    Code codes[GROUPS];
    uint8_t selectors[SELECTORS];
} Bzip2;

static bool damaged(Bzip2 *z, const char *what) {
    fail(z->arena, &z->r.err, CODEC_DAMAGED, "damaged bzip2 data: %s", what);
    return false; // said here, so that the analyzers know it
}

// ---- bits -----------------------------------------------------------------------------------------------------------
// 1: there is more input in ibuf, 0: the input ended, -1: it failed.
static int more_input(Bzip2 *z) {
    if (z->ipos < z->iend) return 1;
    ptrdiff_t got = z->in->read(z->in, z->ibuf, IN_CAP);
    if (got < 0) {
        z->r.err = z->in->err;
        return -1;
    }
    z->ipos = 0;
    z->iend = (size_t)got;
    return got > 0;
}

// Fills the bit buffer to at least `n` (<= 57) bits. False only when reading the input failed: at its end there are
// simply fewer bits.
static bool fill(Bzip2 *z, unsigned n) {
    while (z->nbits < n) {
        int got = more_input(z);
        if (got <= 0) return got == 0;
        while (z->nbits <= 56 && z->ipos < z->iend) {
            z->bits |= (uint64_t)z->ibuf[z->ipos++] << (56 - z->nbits);
            z->nbits += 8;
        }
    }
    return true;
}

static inline void consume(Bzip2 *z, unsigned n) {
    z->bits <<= n;
    z->nbits -= n;
}

static bool get(Bzip2 *z, unsigned n, uint32_t *out) { // 1 <= n <= 32
    if (!fill(z, n)) return false;
    if (z->nbits < n) return damaged(z, "it ends too early");
    *out = (uint32_t)(z->bits >> (64 - n));
    consume(z, n);
    return true;
}

// ---- Huffman codes --------------------------------------------------------------------------------------------------
static bool build_code(Code *c, const uint8_t *lengths, unsigned symbols) {
    uint32_t count[CODE_BITS + 1] = {0};
    for (unsigned s = 0; s < symbols; s++) count[lengths[s]]++;
    uint32_t code = 0, at = 0;
    for (unsigned len = 1; len <= CODE_BITS; len++) {
        c->first[len] = code;
        c->offset[len] = (uint16_t)at;
        code += count[len];
        at += count[len];
        if (code > 1u << len) return false; // more codes than bits can tell apart
        c->limit[len] = code;
        code <<= 1;
    }
    uint16_t next[CODE_BITS + 1];
    memcpy(next, c->offset, sizeof next);
    memset(c->fast, 0, sizeof c->fast);
    for (unsigned s = 0; s < symbols; s++) {
        unsigned len = lengths[s], index = next[len]++;
        c->perm[index] = (uint16_t)s;
        if (len > FAST_BITS) continue;
        uint32_t from = (c->first[len] + index - c->offset[len]) << (FAST_BITS - len);
        for (uint32_t i = 0; i < 1u << (FAST_BITS - len); i++) c->fast[from + i] = (uint16_t)(s | len << 9);
    }
    return true;
}

static inline bool decode(Bzip2 *z, const Code *c, unsigned *symbol) {
    if (z->nbits < CODE_BITS && !fill(z, CODE_BITS)) return false;
    unsigned entry = c->fast[z->bits >> (64 - FAST_BITS)], len = entry >> 9;
    if (len) {
        *symbol = entry & 511;
    } else {
        uint32_t v = 0;
        for (len = FAST_BITS + 1; len <= CODE_BITS; len++) {
            v = (uint32_t)(z->bits >> (64 - len));
            if (v < c->limit[len]) break;
        }
        if (len > CODE_BITS) return damaged(z, "unknown Huffman code");
        *symbol = c->perm[c->offset[len] + (v - c->first[len])];
    }
    if (len > z->nbits) return damaged(z, "it ends too early");
    consume(z, len);
    return true;
}

// ---- a block --------------------------------------------------------------------------------------------------------
static bool read_tables(Bzip2 *z, uint8_t *bytes, unsigned *in_use, size_t *selector_count) {
    uint32_t used16, v;
    if (!get(z, 16, &used16)) return false;
    unsigned n = 0;
    for (unsigned i = 0; i < 16; i++) {
        if (!(used16 & 0x8000u >> i)) continue;
        if (!get(z, 16, &v)) return false;
        for (unsigned j = 0; j < 16; j++)
            if (v & 0x8000u >> j) bytes[n++] = (uint8_t)(16 * i + j);
    }
    if (n == 0) return damaged(z, "a block uses no bytes");
    *in_use = n;

    uint32_t groups, selectors;
    if (!get(z, 3, &groups) || !get(z, 15, &selectors)) return false;
    if (groups < 2 || groups > GROUPS || selectors < 1) return damaged(z, "bad number of Huffman tables");
    uint8_t order[GROUPS] = {0, 1, 2, 3, 4, 5};
    for (uint32_t i = 0; i < selectors; i++) {
        unsigned j = 0;
        for (;; j++) {
            if (!get(z, 1, &v)) return false;
            if (!v) break;
            if (j + 1 >= groups) return damaged(z, "bad table selector");
        }
        uint8_t table = order[j];
        for (; j; j--) order[j] = order[j - 1];
        order[0] = table;
        if (i < SELECTORS) z->selectors[i] = table; // more than a block can use: read and ignored, as bzip2 does
    }
    *selector_count = MIN(selectors, (uint32_t)SELECTORS);

    unsigned symbols = n + 2;
    for (unsigned g = 0; g < groups; g++) {
        uint8_t lengths[SYMBOLS];
        uint32_t len;
        if (!get(z, 5, &len)) return false;
        for (unsigned s = 0; s < symbols; s++) {
            for (;;) {
                if (len < 1 || len > CODE_BITS) return damaged(z, "bad code length");
                if (!get(z, 1, &v)) return false;
                if (!v) break;
                if (!get(z, 1, &v)) return false;
                len = v ? len - 1 : len + 1;
            }
            lengths[s] = (uint8_t)len;
        }
        if (!build_code(&z->codes[g], lengths, symbols)) return damaged(z, "bad Huffman table");
    }
    return true;
}

// Huffman codes to the block in tt: move-to-front and runs of zeros undone. *count: the bytes of the block.
static bool read_symbols(Bzip2 *z, uint8_t *mtf, unsigned in_use, size_t selectors, uint32_t *histogram,
                         size_t *count) {
    unsigned end = in_use + 1, symbol = 0;
    size_t n = 0, group = 0, run = 0, weight = 1, in_group = 0;
    const Code *code = nullptr;
    for (;;) {
        if (in_group == 0) {
            if (group >= selectors) return damaged(z, "too few table selectors");
            code = &z->codes[z->selectors[group++]];
            in_group = GROUP_RUN;
        }
        in_group--;
        if (!decode(z, code, &symbol)) return false;
        if (symbol < 2) { // a digit of the run length: RUNA is 1, RUNB is 2, in the place's weight
            if (weight > z->block_max) return damaged(z, "run too long");
            run += weight << symbol;
            weight <<= 1;
            continue;
        }
        if (run) {
            if (run > z->block_max - n) return damaged(z, "block too long");
            uint8_t byte = mtf[0];
            histogram[byte] += (uint32_t)run;
            for (size_t i = 0; i < run; i++) z->tt[n++] = byte;
            run = 0, weight = 1;
        }
        if (symbol == end) break;
        if (n >= z->block_max) return damaged(z, "block too long");
        unsigned at = symbol - 1;
        uint8_t byte = mtf[at];
        memmove(mtf + 1, mtf, at);
        mtf[0] = byte;
        histogram[byte]++;
        z->tt[n++] = byte;
    }
    *count = n;
    return true;
}

static bool read_block(Bzip2 *z) {
    uint32_t randomised, origin;
    if (!get(z, 32, &z->block_crc) || !get(z, 1, &randomised) || !get(z, 24, &origin)) return false;
    if (randomised)
        return fail(z->arena, &z->r.err, CODEC_UNSUPPORTED, "bzip2 data with a randomised block is not supported");
    uint8_t mtf[256];
    unsigned in_use = 0;
    size_t selectors = 0, count = 0;
    uint32_t histogram[256] = {0};
    if (!read_tables(z, mtf, &in_use, &selectors)) return false;
    if (!read_symbols(z, mtf, in_use, selectors, histogram, &count)) return false;
    if (origin >= count) return damaged(z, "bad block start");

    // The inverse transform: link every byte to the one that follows it.
    uint32_t at[256], sum = 0;
    for (unsigned i = 0; i < 256; i++) {
        at[i] = sum;
        sum += histogram[i];
    }
    for (size_t i = 0; i < count; i++) z->tt[at[z->tt[i] & 255]++] |= (uint32_t)i << 8;
    z->link = z->tt[origin] >> 8;
    z->left = count;
    z->run = z->repeat = 0;
    z->crc = 0xFFFFFFFFu;
    z->stage = STAGE_BLOCK;
    return true;
}

// ---- output ---------------------------------------------------------------------------------------------------------
// bzip2's CRC-32 takes the high bit first, unlike the one of zip and png.
static void crc_init(Bzip2 *z) {
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i << 24;
        for (int k = 0; k < 8; k++) c = c << 1 ^ (c & 0x80000000u ? 0x04C11DB7u : 0);
        z->crc_table[0][i] = c;
    }
    for (int t = 1; t < 8; t++)
        for (int i = 0; i < 256; i++) {
            uint32_t c = z->crc_table[t - 1][i];
            z->crc_table[t][i] = c << 8 ^ z->crc_table[0][c >> 24];
        }
}

static uint32_t crc_add(const Bzip2 *z, uint32_t crc, const uint8_t *p, size_t len) {
    const uint32_t (*t)[256] = z->crc_table;
    for (; len >= 8; p += 8, len -= 8) {
        uint32_t a = crc ^ ((uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]);
        crc = t[7][a >> 24] ^ t[6][(a >> 16) & 255] ^ t[5][(a >> 8) & 255] ^ t[4][a & 255] ^ t[3][p[4]] ^ t[2][p[5]] ^
              t[1][p[6]] ^ t[0][p[7]];
    }
    for (; len; p++, len--) crc = crc << 8 ^ t[0][(crc >> 24) ^ *p];
    return crc;
}

// Hands out bytes of the block, undoing the run-length step: after four equal bytes comes a count of more.
static size_t produce(Bzip2 *z, uint8_t *out, size_t len) {
    const uint32_t *tt = z->tt;
    uint32_t link = z->link;
    size_t n = 0, left = z->left;
    unsigned run = z->run, repeat = z->repeat;
    uint8_t last = z->last;
    while (n < len) {
        if (repeat) {
            size_t k = MIN((size_t)repeat, len - n);
            memset(out + n, last, k);
            n += k, repeat -= (unsigned)k;
            continue;
        }
        if (!left) break;
        uint32_t entry = tt[link];
        uint8_t byte = (uint8_t)entry;
        link = entry >> 8;
        left--;
        if (run == 4) {
            repeat = byte;
            run = 0;
            continue;
        }
        run = run && byte == last ? run + 1 : 1;
        last = byte;
        out[n++] = byte;
    }
    z->link = link;
    z->left = left;
    z->run = run;
    z->repeat = repeat;
    z->last = last;
    return n;
}

// ---- streams --------------------------------------------------------------------------------------------------------
static bool stream_header(Bzip2 *z) {
    if (!fill(z, 32)) return false;
    if (z->nbits == 0 && z->any_stream) {
        z->stage = STAGE_END;
        return true;
    }
    uint32_t magic;
    if (!get(z, 32, &magic)) return false;
    if (magic >> 8 != 0x425A68 || (magic & 255) < '1' || (magic & 255) > '9') return damaged(z, "not a bzip2 stream");
    z->block_max = (size_t)((magic & 255) - '0') * BLOCK_UNIT;
    if (z->block_max > z->tt_cap) {
        free(z->tt);
        z->tt = xmalloc(z->block_max * sizeof *z->tt);
        z->tt_cap = z->block_max;
    }
    z->stream_crc = 0;
    z->any_stream = true;
    z->stage = STAGE_HEADER;
    return true;
}

// The 48 bits before a block, or before the end of a stream.
static bool block_header(Bzip2 *z) {
    uint32_t high, low;
    if (!get(z, 24, &high) || !get(z, 24, &low)) return false;
    if (high == 0x314159 && low == 0x265359) return read_block(z);
    if (high != 0x177245 || low != 0x385090) return damaged(z, "no block where one should be");
    uint32_t crc;
    if (!get(z, 32, &crc)) return false;
    if (crc != z->stream_crc) return damaged(z, "stream CRC does not match");
    consume(z, z->nbits % 8); // the next stream starts at a byte
    z->stage = STAGE_STREAM;
    return true;
}

static ptrdiff_t bzip2_read(Reader *r, void *buf, size_t len) {
    Bzip2 *z = (Bzip2 *)r;
    size_t n = 0;
    bool ok = z->stage != STAGE_FAILED;
    while (ok && n == 0 && len && z->stage != STAGE_END) {
        if (z->stage == STAGE_STREAM) {
            ok = stream_header(z);
        } else if (z->stage == STAGE_HEADER) {
            ok = block_header(z);
        } else {
            n = produce(z, buf, len);
            z->crc = crc_add(z, z->crc, buf, n);
            if (!z->left && !z->repeat) { // the block is out: check it before its last bytes are returned
                uint32_t crc = ~z->crc;
                if (crc != z->block_crc) ok = damaged(z, "block CRC does not match");
                z->stream_crc = (z->stream_crc << 1 | z->stream_crc >> 31) ^ crc;
                z->stage = STAGE_HEADER;
            }
        }
    }
    if (!ok) {
        z->stage = STAGE_FAILED;
        return -1;
    }
    return (ptrdiff_t)n;
}

static void bzip2_free(void *p) { free(((Bzip2 *)p)->tt); }

Reader *reader_bzip2(Arena *a, Reader *in) {
    Bzip2 *z = NEW(a, Bzip2);
    z->r.read = bzip2_read;
    z->in = in;
    z->arena = a;
    crc_init(z);
    arena_defer(a, bzip2_free, z);
    return &z->r;
}
