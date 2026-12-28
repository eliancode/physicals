// SHA-256, MD5, SHA-1, CRC-32, Adler-32, FNV-1a, XXH64, hex and base64.
// NOLINTBEGIN(bugprone-signed-bitwise): the signed operands here are small non-negative constants and counters.
#include "base/hash.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <unistd.h>
#ifdef __x86_64__
#include <cpuid.h>
#include <immintrin.h>
#endif

static uint32_t rotl32(uint32_t x, int n) { return (x << n) | (x >> (32 - n)); }
static uint32_t rotr32(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
static uint64_t rotl64(uint64_t x, int n) { return (x << n) | (x >> (64 - n)); }

static uint32_t load_be32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
static uint32_t load_le32(const uint8_t *p) {
    return (uint32_t)p[3] << 24 | (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0];
}
static uint64_t load_le64(const uint8_t *p) { return (uint64_t)load_le32(p + 4) << 32 | load_le32(p); }
static void store_be32(uint8_t *p, uint32_t v) {
    for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (24 - 8 * i));
}

// ---- the 64-byte block framing MD5, SHA-1 and SHA-256 share ---------------------------------------------------------
typedef void (*Blocks)(uint32_t *h, const uint8_t *data, size_t blocks);

static void md_add(uint32_t *h, uint64_t *total, uint8_t block[64], size_t *fill, Blocks blocks, const void *data,
                   size_t len) {
    if (!len) return;
    const uint8_t *p = data;
    *total += len;
    if (*fill) {
        size_t take = MIN(len, 64 - *fill);
        memcpy(block + *fill, p, take);
        *fill += take;
        p += take;
        len -= take;
        if (*fill < 64) return;
        blocks(h, block, 1);
        *fill = 0;
    }
    if (len >= 64) {
        blocks(h, p, len / 64);
        p += len - len % 64;
        len %= 64;
    }
    memcpy(block, p, len);
    *fill = len;
}

// Appends the 0x80, the zeros and the length in bits.
static void md_pad(uint32_t *h, uint64_t total, const uint8_t block[64], size_t fill, Blocks blocks, bool big_endian) {
    uint8_t tail[128] = {0};
    memcpy(tail, block, fill);
    tail[fill] = 0x80;
    size_t n = fill < 56 ? 64 : 128;
    uint64_t bits = total * 8;
    for (int i = 0; i < 8; i++) tail[n - 8 + i] = (uint8_t)(bits >> (8 * (big_endian ? 7 - i : i)));
    blocks(h, tail, n / 64);
}

// ---- SHA-256 --------------------------------------------------------------------------------------------------------
static const uint32_t K256[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

void sha256_blocks_portable(uint32_t h[8], const uint8_t *data, size_t blocks) {
    for (; blocks; blocks--, data += 64) {
        uint32_t w[64];
        for (int i = 0; i < 16; i++) w[i] = load_be32(data + 4 * i);
        for (int i = 16; i < 64; i++) {
            uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], k = h[7];
        for (int i = 0; i < 64; i++) {
            uint32_t t1 = k + (rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25)) + ((e & f) ^ (~e & g)) + K256[i] + w[i];
            uint32_t t2 = (rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
            k = g, g = f, f = e, e = d + t1;
            d = c, c = b, b = a, a = t1 + t2;
        }
        h[0] += a, h[1] += b, h[2] += c, h[3] += d, h[4] += e, h[5] += f, h[6] += g, h[7] += k;
    }
}

#ifdef __x86_64__
// The instructions keep the state as ABEF and CDGH and do two rounds at a time.
[[gnu::target("sha,sse4.1,ssse3")]] static void sha_ni(uint32_t h[8], const uint8_t *data, size_t blocks) {
    const __m128i swap = _mm_set_epi64x(0x0c0d0e0f08090a0bULL, 0x0405060700010203ULL);
    __m128i cdab = _mm_shuffle_epi32(_mm_loadu_si128((const __m128i *)h), 0xB1);
    __m128i efgh = _mm_shuffle_epi32(_mm_loadu_si128((const __m128i *)(h + 4)), 0x1B);
    __m128i abef = _mm_alignr_epi8(cdab, efgh, 8);
    __m128i cdgh = _mm_blend_epi16(efgh, cdab, 0xF0);
    for (; blocks; blocks--, data += 64) {
        __m128i abef_in = abef, cdgh_in = cdgh, w[4];
        for (int i = 0; i < 16; i++) { // four rounds each
            __m128i *now = &w[i & 3];
            if (i < 4) {
                *now = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i *)(data + 16 * i)), swap);
            } else {
                __m128i x = _mm_sha256msg1_epu32(*now, w[(i + 1) & 3]);
                x = _mm_add_epi32(x, _mm_alignr_epi8(w[(i + 3) & 3], w[(i + 2) & 3], 4));
                *now = _mm_sha256msg2_epu32(x, w[(i + 3) & 3]);
            }
            __m128i sum = _mm_add_epi32(*now, _mm_loadu_si128((const __m128i *)(K256 + 4 * i)));
            cdgh = _mm_sha256rnds2_epu32(cdgh, abef, sum);
            abef = _mm_sha256rnds2_epu32(abef, cdgh, _mm_shuffle_epi32(sum, 0x0E));
        }
        abef = _mm_add_epi32(abef, abef_in);
        cdgh = _mm_add_epi32(cdgh, cdgh_in);
    }
    __m128i feba = _mm_shuffle_epi32(abef, 0x1B);
    __m128i dchg = _mm_shuffle_epi32(cdgh, 0xB1);
    _mm_storeu_si128((__m128i *)h, _mm_blend_epi16(feba, dchg, 0xF0));
    _mm_storeu_si128((__m128i *)(h + 4), _mm_alignr_epi8(dchg, feba, 8));
}

static bool has_sha;
static pthread_once_t cpu_once = PTHREAD_ONCE_INIT;
static void cpu_check(void) {
    unsigned a, b, c, d;
    if (!__get_cpuid(1, &a, &b, &c, &d) || !(c & bit_SSSE3) || !(c & bit_SSE4_1)) return;
    has_sha = __get_cpuid_count(7, 0, &a, &b, &c, &d) && (b & bit_SHA);
}

bool sha256_blocks_native(uint32_t h[8], const uint8_t *data, size_t blocks) {
    pthread_once(&cpu_once, cpu_check);
    if (has_sha) sha_ni(h, data, blocks);
    return has_sha;
}
#else
bool sha256_blocks_native(uint32_t h[8], const uint8_t *data, size_t blocks) { return false; }
#endif

static void sha256_blocks(uint32_t *h, const uint8_t *data, size_t blocks) {
    if (!sha256_blocks_native(h, data, blocks)) sha256_blocks_portable(h, data, blocks);
}

void sha256_init(Sha256 *s) {
    *s =
        (Sha256){.h = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19}};
}

void sha256_add(Sha256 *s, const void *data, size_t len) {
    md_add(s->h, &s->len, s->block, &s->fill, sha256_blocks, data, len);
}

void sha256_end(Sha256 *s, uint8_t out[32]) {
    md_pad(s->h, s->len, s->block, s->fill, sha256_blocks, true);
    for (int i = 0; i < 8; i++) store_be32(out + 4 * i, s->h[i]);
}

Str sha256_hex(Arena *a, Str data) {
    Sha256 s;
    sha256_init(&s);
    sha256_add(&s, data.ptr, data.len);
    uint8_t out[32];
    sha256_end(&s, out);
    return hex_encode(a, out, sizeof(out));
}

bool sha256_file(Arena *a, Str path, Str *hex, Err *err) {
    int fd = open(str_c(a, path), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        int e = errno;
        return fail(a, err, e, "cannot read `%.*s`: %.*s", STR_ARG(path), STR_ARG(os_error(a, e)));
    }
    enum { CHUNK = 1 << 18 };
    uint8_t *chunk = xmalloc(CHUNK);
    Sha256 s;
    sha256_init(&s);
    ssize_t n;
    do {
        n = read(fd, chunk, CHUNK);
        if (n > 0) sha256_add(&s, chunk, (size_t)n);
    } while (n > 0 || (n < 0 && errno == EINTR));
    int e = errno;
    free(chunk);
    close(fd);
    if (n < 0) return fail(a, err, e, "cannot read `%.*s`: %.*s", STR_ARG(path), STR_ARG(os_error(a, e)));
    uint8_t out[32];
    sha256_end(&s, out);
    *hex = hex_encode(a, out, sizeof(out));
    return true;
}

// ---- MD5 ------------------------------------------------------------------------------------------------------------
static void md5_blocks(uint32_t *h, const uint8_t *data, size_t blocks) {
    static const uint32_t k[64] = {
        0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
        0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
        0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
        0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
        0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
        0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
        0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
        0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391};
    static const int shift[4][4] = {{7, 12, 17, 22}, {5, 9, 14, 20}, {4, 11, 16, 23}, {6, 10, 15, 21}};
    for (; blocks; blocks--, data += 64) {
        uint32_t w[16];
        for (int i = 0; i < 16; i++) w[i] = load_le32(data + 4 * i);
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
        for (int i = 0; i < 64; i++) {
            uint32_t f;
            int g;
            if (i < 16)
                f = (b & c) | (~b & d), g = i;
            else if (i < 32)
                f = (d & b) | (~d & c), g = (5 * i + 1) % 16;
            else if (i < 48)
                f = b ^ c ^ d, g = (3 * i + 5) % 16;
            else
                f = c ^ (b | ~d), g = (7 * i) % 16;
            uint32_t next = b + rotl32(a + f + k[i] + w[g], shift[i / 16][i % 4]);
            a = d, d = c, c = b, b = next;
        }
        h[0] += a, h[1] += b, h[2] += c, h[3] += d;
    }
}

void md5_init(Md5 *s) { *s = (Md5){.h = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476}}; }

void md5_add(Md5 *s, const void *data, size_t len) { md_add(s->h, &s->len, s->block, &s->fill, md5_blocks, data, len); }

void md5_end(Md5 *s, uint8_t out[16]) {
    md_pad(s->h, s->len, s->block, s->fill, md5_blocks, false);
    for (int i = 0; i < 16; i++) out[i] = (uint8_t)(s->h[i / 4] >> (8 * (i % 4)));
}

Str md5_hex(Arena *a, Str data) {
    Md5 s;
    md5_init(&s);
    md5_add(&s, data.ptr, data.len);
    uint8_t out[16];
    md5_end(&s, out);
    return hex_encode(a, out, sizeof(out));
}

// ---- SHA-1 ----------------------------------------------------------------------------------------------------------
static void sha1_blocks(uint32_t *h, const uint8_t *data, size_t blocks) {
    for (; blocks; blocks--, data += 64) {
        uint32_t w[80];
        for (int i = 0; i < 16; i++) w[i] = load_be32(data + 4 * i);
        for (int i = 16; i < 80; i++) w[i] = rotl32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; i++) {
            uint32_t f, k;
            if (i < 20)
                f = (b & c) | (~b & d), k = 0x5a827999;
            else if (i < 40)
                f = b ^ c ^ d, k = 0x6ed9eba1;
            else if (i < 60)
                f = (b & c) | (b & d) | (c & d), k = 0x8f1bbcdc;
            else
                f = b ^ c ^ d, k = 0xca62c1d6;
            uint32_t next = rotl32(a, 5) + f + e + k + w[i];
            e = d, d = c, c = rotl32(b, 30), b = a, a = next;
        }
        h[0] += a, h[1] += b, h[2] += c, h[3] += d, h[4] += e;
    }
}

void sha1(Str data, uint8_t out[20]) {
    uint32_t h[5] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476, 0xc3d2e1f0};
    uint64_t total = 0;
    uint8_t block[64];
    size_t fill = 0;
    md_add(h, &total, block, &fill, sha1_blocks, data.ptr, data.len);
    md_pad(h, total, block, fill, sha1_blocks, true);
    for (int i = 0; i < 5; i++) store_be32(out + 4 * i, h[i]);
}

// ---- checksums ------------------------------------------------------------------------------------------------------
static uint32_t crc_table[8][256];
static pthread_once_t crc_once = PTHREAD_ONCE_INIT;
static void crc_make(void) {
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int bit = 0; bit < 8; bit++) c = (c >> 1) ^ (c & 1 ? 0xEDB88320u : 0);
        crc_table[0][i] = c;
    }
    for (int t = 1; t < 8; t++)
        for (int i = 0; i < 256; i++)
            crc_table[t][i] = (crc_table[t - 1][i] >> 8) ^ crc_table[0][crc_table[t - 1][i] & 0xFF];
}

uint32_t crc32(uint32_t crc, const void *data, size_t len) {
    pthread_once(&crc_once, crc_make);
    const uint8_t *p = data;
    crc = ~crc;
    for (; len >= 8; len -= 8, p += 8) { // eight bytes at a time
        uint32_t lo = load_le32(p) ^ crc, hi = load_le32(p + 4);
        crc = crc_table[7][lo & 0xFF] ^ crc_table[6][(lo >> 8) & 0xFF] ^ crc_table[5][(lo >> 16) & 0xFF] ^
              crc_table[4][lo >> 24] ^ crc_table[3][hi & 0xFF] ^ crc_table[2][(hi >> 8) & 0xFF] ^
              crc_table[1][(hi >> 16) & 0xFF] ^ crc_table[0][hi >> 24];
    }
    for (; len; len--) crc = (crc >> 8) ^ crc_table[0][(crc ^ *p++) & 0xFF];
    return ~crc;
}

uint32_t adler32(uint32_t adler, const void *data, size_t len) {
    enum { MOD = 65521, RUN = 5552 }; // the most bytes before the sums can overflow
    const uint8_t *p = data;
    uint32_t a = adler & 0xFFFF, b = adler >> 16;
    while (len) {
        size_t n = MIN(len, RUN);
        len -= n;
        while (n--) a += *p++, b += a;
        a %= MOD;
        b %= MOD;
    }
    return b << 16 | a;
}

uint64_t fnv1a64(const void *data, size_t len) {
    const uint8_t *p = data;
    uint64_t h = 0xcbf29ce484222325u;
    for (size_t i = 0; i < len; i++) h = (h ^ p[i]) * 0x100000001b3u;
    return h;
}

#define XX1 0x9E3779B185EBCA87u
#define XX2 0xC2B2AE3D27D4EB4Fu
#define XX3 0x165667B19E3779F9u
#define XX4 0x85EBCA77C2B2AE63u
#define XX5 0x27D4EB2F165667C5u

static uint64_t xx_round(uint64_t acc, uint64_t input) { return rotl64(acc + input * XX2, 31) * XX1; }

uint64_t xxh64(const void *data, size_t len, uint64_t seed) {
    const uint8_t *p = data;
    size_t left = len;
    uint64_t h;
    if (left >= 32) {
        uint64_t v[4] = {seed + XX1 + XX2, seed + XX2, seed, seed - XX1};
        for (; left >= 32; left -= 32, p += 32)
            for (int i = 0; i < 4; i++) v[i] = xx_round(v[i], load_le64(p + 8 * i));
        h = rotl64(v[0], 1) + rotl64(v[1], 7) + rotl64(v[2], 12) + rotl64(v[3], 18);
        for (int i = 0; i < 4; i++) h = (h ^ xx_round(0, v[i])) * XX1 + XX4;
    } else {
        h = seed + XX5;
    }
    h += len;
    for (; left >= 8; left -= 8, p += 8) h = rotl64(h ^ xx_round(0, load_le64(p)), 27) * XX1 + XX4;
    if (left >= 4) {
        h = rotl64(h ^ (load_le32(p) * XX1), 23) * XX2 + XX3;
        left -= 4, p += 4;
    }
    for (; left; left--) h = rotl64(h ^ (*p++ * XX5), 11) * XX1;
    h = (h ^ (h >> 33)) * XX2;
    h = (h ^ (h >> 29)) * XX3;
    return h ^ (h >> 32);
}

// ---- hex and base64 -------------------------------------------------------------------------------------------------
Str hex_encode(Arena *a, const void *data, size_t len) {
    static const char digits[] = "0123456789abcdef";
    const uint8_t *p = data;
    char *out = arena_array(a, len + 1, 2);
    for (size_t i = 0; i < len; i++) {
        out[2 * i] = digits[p[i] >> 4];
        out[2 * i + 1] = digits[p[i] & 15];
    }
    return (Str){out, 2 * len};
}

static int hex_value(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool hex_decode(Arena *a, Str hex, Str *out) {
    if (hex.len % 2) return false;
    char *p = arena_alloc(a, hex.len / 2 + 1);
    for (size_t i = 0; i < hex.len; i += 2) {
        int hi = hex_value(hex.ptr[i]), lo = hex_value(hex.ptr[i + 1]);
        if (hi < 0 || lo < 0) return false;
        p[i / 2] = (char)(hi << 4 | lo);
    }
    *out = (Str){p, hex.len / 2};
    return true;
}

bool is_hex(Str s, size_t len) {
    if (s.len != len) return false;
    for (size_t i = 0; i < len; i++)
        if (hex_value(s.ptr[i]) < 0) return false;
    return true;
}

static const char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

Str base64_encode(Arena *a, Str data) {
    const uint8_t *p = (const uint8_t *)data.ptr;
    size_t len = data.len / 3 * 4 + (data.len % 3 ? 4 : 0);
    char *out = arena_alloc(a, len + 1), *q = out;
    for (size_t i = 0; i < data.len; i += 3) {
        size_t n = MIN(data.len - i, 3);
        uint32_t v = (uint32_t)p[i] << 16 | (n > 1 ? (uint32_t)p[i + 1] << 8 : 0) | (n > 2 ? p[i + 2] : 0);
        *q++ = B64[v >> 18];
        *q++ = B64[(v >> 12) & 63];
        *q++ = n > 1 ? B64[(v >> 6) & 63] : '=';
        *q++ = n > 2 ? B64[v & 63] : '=';
    }
    return (Str){out, len};
}

static int b64_value(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    return c == '+' ? 62 : c == '/' ? 63 : -1;
}

bool base64_decode(Arena *a, Str text, Str *out) {
    if (text.len % 4) return false;
    size_t pad = 0;
    while (pad < 2 && pad < text.len && text.ptr[text.len - 1 - pad] == '=') pad++;
    size_t chars = text.len - pad, len = text.len / 4 * 3 - pad;
    char *p = arena_alloc(a, len + 1);
    uint32_t v = 0;
    int bits = 0;
    size_t n = 0;
    for (size_t i = 0; i < chars; i++) {
        int d = b64_value(text.ptr[i]);
        if (d < 0) return false;
        v = (v << 6 | (uint32_t)d) & 0xFFFFFF;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            p[n++] = (char)(v >> bits);
        }
    }
    if (v & ((1u << bits) - 1)) return false; // bits that would be lost, as Rust's engine refuses them
    *out = (Str){p, len};
    return true;
}
// NOLINTEND(bugprone-signed-bitwise)
