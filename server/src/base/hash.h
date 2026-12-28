// Hashes and text encodings of bytes.
#pragma once
#include "base/base.h"

typedef struct Sha256 {
    uint32_t h[8];
    uint64_t len;
    uint8_t block[64];
    size_t fill;
} Sha256;
void sha256_init(Sha256 *s);
void sha256_add(Sha256 *s, const void *data, size_t len); // uses the CPU's SHA instructions when it has them
void sha256_end(Sha256 *s, uint8_t out[32]);
// The two ways to hash whole 64-byte blocks, so a test can hold them against each other. The native one returns false,
// having done nothing, when the CPU has no SHA instructions.
void sha256_blocks_portable(uint32_t h[8], const uint8_t *data, size_t blocks);
bool sha256_blocks_native(uint32_t h[8], const uint8_t *data, size_t blocks);
Str sha256_hex(Arena *a, Str data);
bool sha256_file(Arena *a, Str path, Str *hex, Err *err);

typedef struct Md5 {
    uint32_t h[4];
    uint64_t len;
    uint8_t block[64];
    size_t fill;
} Md5;
void md5_init(Md5 *s);
void md5_add(Md5 *s, const void *data, size_t len);
void md5_end(Md5 *s, uint8_t out[16]);
Str md5_hex(Arena *a, Str data);

void sha1(Str data, uint8_t out[20]);                           // only for the WebSocket handshake
uint32_t crc32(uint32_t crc, const void *data, size_t len);     // zip, png, gzip; start with 0
uint32_t adler32(uint32_t adler, const void *data, size_t len); // zlib; start with 1
uint64_t fnv1a64(const void *data, size_t len);
uint64_t xxh64(const void *data, size_t len, uint64_t seed); // zstd's checksum

Str hex_encode(Arena *a, const void *data, size_t len);
bool hex_decode(Arena *a, Str hex, Str *out);
bool is_hex(Str s, size_t len); // exactly len hex digits
Str base64_encode(Arena *a, Str data);
bool base64_decode(Arena *a, Str text, Str *out); // standard alphabet, padding required, no white space
