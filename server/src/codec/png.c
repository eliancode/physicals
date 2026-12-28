// PNG reading and writing, palette reduction by median cut, and the size of a JPEG.
#include "base/hash.h"
#include "codec/codec.h"

static const uint8_t SIGNATURE[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};

static uint32_t be32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

// ---- decoding -------------------------------------------------------------------------------------------------------
typedef struct Header {
    uint32_t width, height;
    unsigned depth, colour, interlace, samples; // samples per pixel in the file
    uint8_t palette[256][4];
    unsigned palette_len;
    bool has_key;    // tRNS for grey or RGB: this colour is transparent
    uint16_t key[3]; // at the file's depth
    bool alpha;      // the result has a fourth channel
} Header;

typedef struct Pass {
    uint32_t x0, y0, dx, dy;
} Pass;
static const Pass adam7[7] = {{0, 0, 8, 8}, {4, 0, 8, 8}, {0, 4, 4, 8}, {2, 0, 4, 4},
                              {0, 2, 2, 4}, {1, 0, 2, 2}, {0, 1, 1, 2}};
static const Pass whole = {0, 0, 1, 1};

static uint32_t pass_size(uint32_t total, uint32_t from, uint32_t step) {
    return total > from ? (total - from - 1) / step + 1 : 0;
}

static size_t row_bytes(const Header *h, uint32_t width) {
    return (size_t)(((uint64_t)width * h->samples * h->depth + 7) / 8);
}

static uint8_t paeth(int a, int b, int c) {
    int p = a + b - c, pa = abs(p - a), pb = abs(p - b), pc = abs(p - c);
    return (uint8_t)(pa <= pb && pa <= pc ? a : pb <= pc ? b : c);
}

static bool unfilter(uint8_t *row, const uint8_t *above, size_t len, size_t bpp, unsigned filter) {
    switch (filter) {
    case 0: return true;
    case 1:
        for (size_t i = bpp; i < len; i++) row[i] = (uint8_t)(row[i] + row[i - bpp]);
        return true;
    case 2:
        for (size_t i = 0; above && i < len; i++) row[i] = (uint8_t)(row[i] + above[i]);
        return true;
    case 3:
        for (size_t i = 0; i < len; i++) {
            unsigned left = i >= bpp ? row[i - bpp] : 0, up = above ? above[i] : 0;
            row[i] = (uint8_t)(row[i] + (left + up) / 2);
        }
        return true;
    case 4:
        for (size_t i = 0; i < len; i++) {
            int left = i >= bpp ? row[i - bpp] : 0, up = above ? above[i] : 0;
            int corner = above && i >= bpp ? above[i - bpp] : 0;
            row[i] = (uint8_t)(row[i] + paeth(left, up, corner));
        }
        return true;
    default: return false;
    }
}

static unsigned sample(const uint8_t *row, size_t index, unsigned depth) {
    if (depth == 8) return row[index];
    if (depth == 16) return (unsigned)row[2 * index] << 8 | row[2 * index + 1];
    size_t bit = index * depth;
    return (row[bit / 8] >> (8 - depth - bit % 8)) & ((1U << depth) - 1);
}

// One unfiltered row of a pass, spread over its pixels in the picture.
static bool place_row(const Header *h, const uint8_t *row, uint32_t width, uint8_t *out, size_t step) {
    unsigned channels = h->alpha ? 4 : 3;
    if (h->depth == 8 && h->samples == channels && h->colour != 3 && step == channels) {
        memcpy(out, row, (size_t)width * channels);
        return true;
    }
    unsigned max = (1U << h->depth) - 1;
    for (uint32_t x = 0; x < width; x++, out += step) {
        unsigned v[4] = {};
        for (unsigned s = 0; s < h->samples; s++) v[s] = sample(row, (size_t)x * h->samples + s, h->depth);
        if (h->colour == 3) {
            if (v[0] >= h->palette_len) return false;
            memcpy(out, h->palette[v[0]], channels);
            continue;
        }
        bool clear = h->has_key && v[0] == h->key[0] && (h->colour == 0 || (v[1] == h->key[1] && v[2] == h->key[2]));
        // To 8 bits, rounded.
        for (unsigned s = 0; s < h->samples; s++) v[s] = (v[s] * 255 + max / 2) / max;
        if (h->colour == 0 || h->colour == 4) {
            out[0] = out[1] = out[2] = (uint8_t)v[0];
            if (h->alpha) out[3] = h->colour == 4 ? (uint8_t)v[1] : clear ? 0 : 255;
        } else {
            out[0] = (uint8_t)v[0];
            out[1] = (uint8_t)v[1];
            out[2] = (uint8_t)v[2];
            if (h->alpha) out[3] = h->colour == 6 ? (uint8_t)v[3] : clear ? 0 : 255;
        }
    }
    return true;
}

static bool parse_header(const uint8_t *p, Header *h) {
    h->width = be32(p);
    h->height = be32(p + 4);
    h->depth = p[8];
    h->colour = p[9];
    h->interlace = p[12];
    if (!h->width || !h->height || h->width > INT32_MAX || h->height > INT32_MAX || p[10] || p[11] || h->interlace > 1)
        return false;
    static const uint8_t samples[7] = {1, 0, 3, 1, 2, 0, 4};
    if (h->colour > 6 || !samples[h->colour]) return false;
    h->samples = samples[h->colour];
    h->alpha = h->colour == 4 || h->colour == 6;
    unsigned d = h->depth;
    bool small = d == 1 || d == 2 || d == 4;
    if (h->colour == 0) return small || d == 8 || d == 16;
    if (h->colour == 3) return small || d == 8;
    return d == 8 || d == 16;
}

static bool parse_transparency(Header *h, const uint8_t *p, size_t len) {
    if (h->colour == 3) {
        if (len > h->palette_len) return false;
        for (size_t i = 0; i < len; i++) h->palette[i][3] = p[i];
    } else if (h->colour == 0 || h->colour == 2) {
        if (len != 2 * (size_t)h->samples) return false;
        h->has_key = true;
        for (unsigned s = 0; s < h->samples; s++) h->key[s] = (uint16_t)(p[2 * s] << 8 | p[2 * s + 1]);
    } else {
        return false;
    }
    h->alpha = true;
    return true;
}

#define DAMAGED(why) fail(a, err, CODEC_DAMAGED, "not a readable PNG: %s", why)

// Walks the chunks: the header into h, the picture data into idat.
static bool read_chunks(Arena *a, Str data, size_t max_pixels, Header *h, Buf *idat, Err *err) {
    if (data.len < 8 || memcmp(data.ptr, SIGNATURE, 8) != 0) return DAMAGED("the signature is missing");
    const uint8_t *p = (const uint8_t *)data.ptr + 8;
    size_t left = data.len - 8;
    bool have_header = false, data_ended = false;
    for (;;) {
        if (left < 12) return DAMAGED("it ends too early");
        size_t len = be32(p);
        if (len > left - 12) return DAMAGED("a chunk ends too early");
        const uint8_t *type = p + 4, *body = p + 8;
        if (crc32(0, type, len + 4) != be32(body + len)) return DAMAGED("a chunk checksum does not match");
        if (!have_header) {
            if (memcmp(type, "IHDR", 4) != 0 || len != 13 || !parse_header(body, h))
                return DAMAGED("the header is wrong");
            have_header = true;
            if ((uint64_t)h->width * h->height > max_pixels || (uint64_t)h->width * h->height > SIZE_MAX / 16)
                return fail(a, err, CODEC_TOO_BIG, "the picture is %u by %u, more than the limit of %zu pixels",
                            h->width, h->height, max_pixels);
        } else if (memcmp(type, "IDAT", 4) == 0) {
            if (data_ended) return DAMAGED("the picture data is split up");
            if (len) buf_add(idat, body, len);
        } else {
            data_ended = idat->len > 0;
            if (memcmp(type, "IEND", 4) == 0) break;
            if (memcmp(type, "PLTE", 4) == 0) {
                if (len % 3 || !len || len > 768 || h->palette_len || idat->len) return DAMAGED("the palette is wrong");
                h->palette_len = (unsigned)(len / 3);
                for (unsigned i = 0; i < h->palette_len; i++) {
                    memcpy(h->palette[i], body + 3 * i, 3);
                    h->palette[i][3] = 255;
                }
            } else if (memcmp(type, "tRNS", 4) == 0) {
                if (idat->len || !parse_transparency(h, body, len)) return DAMAGED("the transparency is wrong");
            } else if (!(type[0] & 32)) {
                return fail(a, err, CODEC_UNSUPPORTED, "the PNG needs a chunk that is not known");
            }
        }
        p += len + 12;
        left -= len + 12;
    }
    if (h->colour == 3 && !h->palette_len) return DAMAGED("the palette is missing");
    return true;
}

bool png_decode(Arena *a, Str data, size_t max_pixels, Image *out, Err *err) {
    Header h = {};
    Buf idat = {};
    bool ok = read_chunks(a, data, max_pixels, &h, &idat, err);
    Arena *scratch = arena_new();
    const Pass *passes = h.interlace ? adam7 : &whole;
    int pass_count = h.interlace ? 7 : 1;
    size_t expected = 0;
    Str raw = {};
    if (ok) {
        for (int i = 0; i < pass_count; i++) {
            uint32_t w = pass_size(h.width, passes[i].x0, passes[i].dx);
            uint32_t rows = pass_size(h.height, passes[i].y0, passes[i].dy);
            if (w) expected += (size_t)rows * (1 + row_bytes(&h, w));
        }
        Err why = {};
        if (!inflate_zlib(scratch, buf_view(&idat), expected, &raw, &why))
            ok = DAMAGED("the picture data is damaged");
        else if (raw.len != expected)
            ok = DAMAGED("the picture data is too short");
    }
    buf_free(&idat);
    if (ok) {
        unsigned channels = h.alpha ? 4 : 3;
        size_t bpp = MAX(1, h.samples * h.depth / 8), stride = (size_t)h.width * channels;
        uint8_t *pixels = arena_array(a, stride, h.height);
        uint8_t *row = (uint8_t *)raw.ptr;
        for (int i = 0; ok && i < pass_count; i++) {
            Pass p = passes[i];
            uint32_t w = pass_size(h.width, p.x0, p.dx), rows = pass_size(h.height, p.y0, p.dy);
            if (!w) continue;
            size_t len = row_bytes(&h, w);
            const uint8_t *above = nullptr;
            for (uint32_t y = 0; ok && y < rows; y++, row += len + 1) {
                if (!unfilter(row + 1, above, len, bpp, row[0]))
                    ok = DAMAGED("a row has an unknown filter");
                else if (!place_row(&h, row + 1, w,
                                    pixels + (p.y0 + (size_t)y * p.dy) * stride + (size_t)p.x0 * channels,
                                    (size_t)p.dx * channels))
                    ok = DAMAGED("a pixel is outside the palette");
                above = row + 1;
            }
        }
        if (ok) *out = (Image){h.width, h.height, (int)channels, pixels};
    }
    arena_free(scratch);
    return ok;
}

// ---- encoding -------------------------------------------------------------------------------------------------------
static void add_be32(Buf *b, uint32_t v) {
    char p[4] = {(char)(v >> 24), (char)(v >> 16), (char)(v >> 8), (char)v};
    buf_add(b, p, 4);
}

static void add_chunk(Buf *b, const char *type, const void *data, size_t len) {
    add_be32(b, (uint32_t)len);
    size_t from = b->len;
    buf_add(b, type, 4);
    if (len) buf_add(b, data, len);
    add_be32(b, crc32(0, b->ptr + from, len + 4));
}

static void add_start(Buf *b, const Image *img, unsigned depth, unsigned colour) {
    buf_add(b, SIGNATURE, 8);
    uint8_t ihdr[13] = {(uint8_t)(img->width >> 24),
                        (uint8_t)(img->width >> 16),
                        (uint8_t)(img->width >> 8),
                        (uint8_t)img->width,
                        (uint8_t)(img->height >> 24),
                        (uint8_t)(img->height >> 16),
                        (uint8_t)(img->height >> 8),
                        (uint8_t)img->height,
                        (uint8_t)depth,
                        (uint8_t)colour};
    add_chunk(b, "IHDR", ihdr, sizeof ihdr);
}

static Str add_end(Arena *a, Buf *b, Str filtered) {
    Arena *scratch = arena_new();
    Str packed = deflate_zlib(scratch, filtered);
    // The length of a chunk is limited, so very large data is split.
    for (size_t at = 0; at < packed.len; at += 1U << 30)
        add_chunk(b, "IDAT", packed.ptr + at, MIN(packed.len - at, 1U << 30));
    arena_free(scratch);
    add_chunk(b, "IEND", "", 0);
    return buf_take(b, a);
}

static void filter_row(uint8_t *out, const uint8_t *row, const uint8_t *above, size_t len, size_t bpp,
                       unsigned filter) {
    for (size_t i = 0; i < len; i++) {
        int left = i >= bpp ? row[i - bpp] : 0, up = above ? above[i] : 0;
        int corner = above && i >= bpp ? above[i - bpp] : 0;
        int guess = filter == 1   ? left
                    : filter == 2 ? up
                    : filter == 3 ? (left + up) / 2
                    : filter == 4 ? paeth(left, up, corner)
                                  : 0;
        out[i] = (uint8_t)(row[i] - guess);
    }
}

Str png_encode(Arena *a, const Image *img) {
    size_t bpp = (size_t)img->channels, len = (size_t)img->width * bpp;
    uint8_t *filtered = xmalloc((len + 1) * img->height + 1), *trial = xmalloc(len + 1);
    uint8_t *at = filtered;
    for (uint32_t y = 0; y < img->height; y++, at += len + 1) {
        const uint8_t *row = img->pixels + y * len, *above = y ? row - len : nullptr;
        uint64_t best = UINT64_MAX;
        for (unsigned f = 0; f < 5; f++) { // the filter whose output is closest to zero compresses best, as a rule
            filter_row(trial, row, above, len, bpp, f);
            uint64_t sum = 0;
            for (size_t i = 0; i < len; i++) sum += trial[i] < 128 ? trial[i] : 256 - trial[i];
            if (sum < best) {
                best = sum;
                at[0] = (uint8_t)f;
                memcpy(at + 1, trial, len);
            }
        }
    }
    Buf out = {};
    add_start(&out, img, 8, img->channels == 1 ? 0 : img->channels == 3 ? 2 : 6);
    Str png = add_end(a, &out, (Str){(char *)filtered, (len + 1) * img->height});
    free(trial);
    free(filtered);
    return png;
}

// ---- palettes -------------------------------------------------------------------------------------------------------
typedef struct Colour {
    uint32_t rgba; // the key: r in the lowest byte
    uint32_t count;
    uint8_t index; // its palette entry
    bool used;
} Colour;

typedef struct Histogram {
    Colour *slots;
    size_t cap, len;
} Histogram;

static Colour *slot_of(const Histogram *h, uint32_t rgba) {
    size_t i = (rgba * 0x9E3779B1U) & (h->cap - 1);
    i = (i ^ (rgba >> 13)) & (h->cap - 1);
    while (h->slots[i].used && h->slots[i].rgba != rgba) i = (i + 1) & (h->cap - 1);
    return &h->slots[i];
}

static void count_colour(Histogram *h, uint32_t rgba) {
    if (h->len * 2 >= h->cap) { // at most half full
        Histogram bigger = {xmalloc(h->cap * 2 * sizeof(Colour)), h->cap * 2, h->len};
        for (size_t i = 0; i < h->cap; i++)
            if (h->slots[i].used) *slot_of(&bigger, h->slots[i].rgba) = h->slots[i];
        free(h->slots);
        *h = bigger;
    }
    Colour *c = slot_of(h, rgba);
    if (!c->used) {
        *c = (Colour){.rgba = rgba, .used = true};
        h->len++;
    }
    c->count++;
}

static uint32_t pixel_at(const Image *img, size_t i) {
    const uint8_t *p = img->pixels + i * (size_t)img->channels;
    if (img->channels == 1) return p[0] * 0x010101U | 0xff000000U;
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
           (img->channels == 4 ? (uint32_t)p[3] << 24 : 0xff000000U);
}

typedef struct Box {
    size_t from, to; // a range of the colour list
    double spread;   // the weighted squared error along its widest channel
    int channel;
} Box;

static unsigned part(const Colour *c, int channel) { return (c->rgba >> (8 * channel)) & 255; }

static void measure(Box *box, Colour *const *list) {
    double sum[4] = {}, squares[4] = {}, weight = 0;
    for (size_t i = box->from; i < box->to; i++) {
        double n = list[i]->count;
        weight += n;
        for (int k = 0; k < 4; k++) {
            double v = part(list[i], k);
            sum[k] += n * v;
            squares[k] += n * v * v;
        }
    }
    box->spread = 0;
    box->channel = 0;
    for (int k = 0; k < 4; k++) {
        double spread = squares[k] - sum[k] * sum[k] / weight;
        if (spread > box->spread) {
            box->spread = spread;
            box->channel = k;
        }
    }
    if (box->to - box->from < 2) box->spread = 0;
}

// Cuts a box at the mean of its widest channel: both halves get at least one colour.
static size_t cut(const Box *box, Colour **list) {
    double sum = 0, weight = 0;
    for (size_t i = box->from; i < box->to; i++) {
        sum += (double)list[i]->count * part(list[i], box->channel);
        weight += list[i]->count;
    }
    double mean = sum / weight;
    size_t lo = box->from, hi = box->to;
    while (lo < hi) {
        if (part(list[lo], box->channel) <= mean) {
            lo++;
        } else {
            Colour *t = list[lo];
            list[lo] = list[--hi];
            list[hi] = t;
        }
    }
    return lo;
}

static unsigned median_cut(Histogram *h, unsigned colours, uint32_t *palette) {
    Colour **list = xmalloc(h->len * sizeof *list);
    size_t n = 0;
    for (size_t i = 0; i < h->cap; i++)
        if (h->slots[i].used) list[n++] = &h->slots[i];
    Box boxes[256] = {{.from = 0, .to = n}};
    unsigned made = 1;
    measure(&boxes[0], list);
    while (made < colours) {
        unsigned widest = 0;
        for (unsigned i = 1; i < made; i++)
            if (boxes[i].spread > boxes[widest].spread) widest = i;
        if (boxes[widest].spread <= 0) break;
        size_t middle = cut(&boxes[widest], list);
        boxes[made] = (Box){.from = middle, .to = boxes[widest].to};
        boxes[widest].to = middle;
        measure(&boxes[widest], list);
        measure(&boxes[made], list);
        made++;
    }
    for (unsigned b = 0; b < made; b++) {
        uint64_t sum[4] = {}, weight = 0;
        for (size_t i = boxes[b].from; i < boxes[b].to; i++) {
            weight += list[i]->count;
            for (int k = 0; k < 4; k++) sum[k] += (uint64_t)list[i]->count * part(list[i], k);
        }
        palette[b] = 0;
        for (int k = 0; k < 4; k++) palette[b] |= (uint32_t)((sum[k] + weight / 2) / weight) << (8 * k);
    }
    // A colour may be nearer to the mean of another box than to its own.
    for (size_t i = 0; i < n; i++) {
        unsigned best = 0, best_error = UINT32_MAX;
        for (unsigned b = 0; b < made; b++) {
            unsigned error = 0;
            for (int k = 0; k < 4; k++) {
                int d = (int)part(list[i], k) - (int)((palette[b] >> (8 * k)) & 255);
                error += (unsigned)(d * d);
            }
            if (error < best_error) {
                best_error = error;
                best = b;
            }
        }
        list[i]->index = (uint8_t)best;
    }
    free(list);
    return made;
}

Str png_encode_palette(Arena *a, const Image *img, int colors) {
    size_t pixels = (size_t)img->width * img->height;
    Histogram h = {xmalloc(1024 * sizeof(Colour)), 1024, 0};
    for (size_t i = 0; i < pixels; i++) count_colour(&h, pixel_at(img, i));
    uint32_t palette[256] = {};
    unsigned wanted = colors < 1 ? 1 : colors > 256 ? 256 : (unsigned)colors;
    unsigned made = 0;
    if (h.len <= wanted) { // every colour fits as it is
        for (size_t i = 0; i < h.cap; i++) {
            if (!h.slots[i].used) continue;
            h.slots[i].index = (uint8_t)made;
            palette[made++] = h.slots[i].rgba;
        }
    } else {
        made = median_cut(&h, wanted, palette);
    }

    unsigned depth = made <= 2 ? 1 : made <= 4 ? 2 : made <= 16 ? 4 : 8;
    size_t len = ((size_t)img->width * depth + 7) / 8;
    uint8_t *rows = xmalloc((len + 1) * img->height + 1); // filter 0 everywhere: indices do not predict each other
    for (uint32_t y = 0; y < img->height; y++) {
        uint8_t *row = rows + y * (len + 1) + 1;
        for (uint32_t x = 0; x < img->width; x++) {
            unsigned index = slot_of(&h, pixel_at(img, (size_t)y * img->width + x))->index;
            row[(size_t)x * depth / 8] |= (uint8_t)(index << (8 - depth - (size_t)x * depth % 8));
        }
    }

    uint8_t plte[768], alpha[256];
    bool opaque = true;
    for (unsigned i = 0; i < made; i++) {
        for (int k = 0; k < 3; k++) plte[3 * i + k] = (uint8_t)(palette[i] >> (8 * k));
        alpha[i] = (uint8_t)(palette[i] >> 24);
        opaque = opaque && alpha[i] == 255;
    }
    Buf out = {};
    add_start(&out, img, depth, 3);
    add_chunk(&out, "PLTE", plte, 3 * (size_t)made);
    if (!opaque) add_chunk(&out, "tRNS", alpha, made);
    Str png = add_end(a, &out, (Str){(char *)rows, (len + 1) * img->height});
    free(rows);
    free(h.slots);
    return png;
}

// ---- JPEG -----------------------------------------------------------------------------------------------------------
bool jpeg_size(Str data, uint32_t *width, uint32_t *height) {
    const uint8_t *p = (const uint8_t *)data.ptr;
    if (data.len < 2 || p[0] != 0xff || p[1] != 0xd8) return false;
    size_t at = 2;
    while (at + 1 < data.len) {
        if (p[at] != 0xff) return false;
        unsigned marker = p[at + 1];
        if (marker == 0xff) { // fill byte
            at++;
            continue;
        }
        at += 2;
        if (marker == 0x01 || (marker >= 0xd0 && marker <= 0xd7)) continue; // no length
        if (marker == 0xd9 || marker == 0xda || data.len - at < 2) return false;
        size_t len = (size_t)p[at] << 8 | p[at + 1];
        if (len < 2 || len > data.len - at) return false;
        bool frame = marker >= 0xc0 && marker <= 0xcf && marker != 0xc4 && marker != 0xc8 && marker != 0xcc;
        if (frame) {
            if (len < 7) return false;
            *height = (uint32_t)p[at + 3] << 8 | p[at + 4];
            *width = (uint32_t)p[at + 5] << 8 | p[at + 6];
            return *width && *height;
        }
        at += len;
    }
    return false;
}
