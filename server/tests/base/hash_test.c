// Known vectors (FIPS 180, RFC 1321, RFC 4648, the xxHash and zlib references).
// NOLINTBEGIN(bugprone-signed-bitwise): the signed operands here are small non-negative constants and counters.
#include "base/hash.h"
#include "test.h"
#include <fcntl.h>
#include <unistd.h>

static Str sha1_hex(Arena *a, Str data) {
    uint8_t out[20];
    sha1(data, out);
    return hex_encode(a, out, sizeof(out));
}

static Str repeated(Arena *a, char c, size_t n) {
    char *p = arena_alloc(a, n);
    memset(p, c, n);
    return (Str){p, n};
}

static Str noise(Arena *a, size_t n) {
    char *p = arena_alloc(a, n);
    uint32_t x = 2463534242u;
    for (size_t i = 0; i < n; i++) x ^= x << 13, x ^= x >> 17, x ^= x << 5, p[i] = (char)x;
    return (Str){p, n};
}

TEST(sha256) {
    Arena *a = arena_new();
    CHECK_STR(sha256_hex(a, S("")), S("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
    CHECK_STR(sha256_hex(a, S("abc")), S("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    CHECK_STR(sha256_hex(a, S("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq")),
              S("248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"));
    CHECK_STR(sha256_hex(a, repeated(a, 'a', 1000000)),
              S("cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"));
    arena_free(a);
}

TEST(sha256_native_equals_portable) {
    Arena *a = arena_new();
    Str data = noise(a, 64 * 300 + 1);
    const uint8_t *p = (const uint8_t *)data.ptr + 1; // unaligned
    for (size_t blocks = 0; blocks <= 300; blocks += blocks < 20 ? 1 : 35) {
        uint32_t one[8] = {1, 2, 3, 4, 5, 6, 7, 8}, two[8] = {1, 2, 3, 4, 5, 6, 7, 8};
        sha256_blocks_portable(one, p, blocks);
        if (!sha256_blocks_native(two, p, blocks)) {
            puts("this CPU has no SHA instructions: the native path is not tested");
            break;
        }
        CHECK(memcmp(one, two, sizeof(one)) == 0);
    }
    arena_free(a);
}

TEST(in_pieces) {
    Arena *a = arena_new();
    Str data = noise(a, 1000);
    Str sha = sha256_hex(a, data), md = md5_hex(a, data);
    for (size_t step = 1; step < 200; step += 7) {
        Sha256 s;
        Md5 m;
        sha256_init(&s);
        md5_init(&m);
        for (size_t at = 0; at < data.len; at += step) {
            sha256_add(&s, data.ptr + at, MIN(step, data.len - at));
            md5_add(&m, data.ptr + at, MIN(step, data.len - at));
        }
        sha256_add(&s, nullptr, 0);
        uint8_t out[32], out5[16];
        sha256_end(&s, out);
        md5_end(&m, out5);
        CHECK_STR(hex_encode(a, out, 32), sha);
        CHECK_STR(hex_encode(a, out5, 16), md);
    }
    arena_free(a);
}

TEST(files) {
    Arena *a = arena_new();
    Str dir = temp_dir(a, "hash-test-");
    char *path = str_c(a, path_join(a, dir, S("f")));
    int fd = open(path, O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
    REQUIRE(fd >= 0);
    Str data = noise(a, 700000);
    REQUIRE(write(fd, data.ptr, data.len) == (ssize_t)data.len);
    close(fd);
    Str hex;
    Err err = {};
    CHECK(sha256_file(a, str_from(path), &hex, &err));
    CHECK_STR(hex, sha256_hex(a, data));
    unlink(path);
    CHECK(!sha256_file(a, str_from(path), &hex, &err));
    CHECK_INT(err.kind, 2);
    CHECK(str_ends(err.msg, S("No such file or directory (os error 2)")));
    CHECK(!sha256_file(a, dir, &hex, &err));
    CHECK(remove_tree(a, dir, &err));
    arena_free(a);
}

TEST(md5_and_sha1) {
    Arena *a = arena_new();
    CHECK_STR(md5_hex(a, S("")), S("d41d8cd98f00b204e9800998ecf8427e"));
    CHECK_STR(md5_hex(a, S("abc")), S("900150983cd24fb0d6963f7d28e17f72"));
    CHECK_STR(md5_hex(a, S("12345678901234567890123456789012345678901234567890123456789012345678901234567890")),
              S("57edf4a22be3c955ac49da2e2107b67a"));
    CHECK_STR(sha1_hex(a, S("")), S("da39a3ee5e6b4b0d3255bfef95601890afd80709"));
    CHECK_STR(sha1_hex(a, S("abc")), S("a9993e364706816aba3e25717850c26c9cd0d89d"));
    CHECK_STR(sha1_hex(a, S("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq")),
              S("84983e441c3bd26ebaae4aa1f95129e5e54670f1"));
    arena_free(a);
}

TEST(checksums) {
    Arena *a = arena_new();
    CHECK_INT(crc32(0, "", 0), 0);
    CHECK_INT(crc32(0, "123456789", 9), 0xCBF43926u);
    CHECK_INT(crc32(0, "The quick brown fox jumps over the lazy dog", 43), 0x414FA339u);
    CHECK_INT(crc32(crc32(0, "The quick brown ", 16), "fox jumps over the lazy dog", 27), 0x414FA339u);
    CHECK_INT(adler32(1, "", 0), 1);
    CHECK_INT(adler32(1, "Wikipedia", 9), 0x11E60398u);
    Str big = repeated(a, (char)0xFF, 100000);
    CHECK_INT(adler32(1, big.ptr, big.len), 0x149A302Cu);
    CHECK(fnv1a64("", 0) == 0xcbf29ce484222325u);
    CHECK(fnv1a64("a", 1) == 0xaf63dc4c8601ec8cu);
    CHECK(fnv1a64("foobar", 6) == 0x85944171f73967e8u);
    CHECK(xxh64("", 0, 0) == 0xEF46DB3751D8E999u);
    CHECK(xxh64("a", 1, 0) == 0xD24EC4F1A98C6E5Bu);
    CHECK(xxh64("abc", 3, 0) == 0x44BC2CF5AD770999u);
    Str fox = S("Nobody inspects the spammish repetition");
    CHECK(xxh64(fox.ptr, fox.len, 0) == 0xFBCEA83C8A378BF1u);
    arena_free(a);
}

TEST(hex_and_base64) {
    Arena *a = arena_new();
    Str out;
    CHECK(hex_decode(a, S("00fFa0"), &out));
    CHECK_STR(out, S("\x00\xff\xa0"));
    CHECK_STR(hex_encode(a, out.ptr, out.len), S("00ffa0"));
    CHECK(!hex_decode(a, S("0"), &out) && !hex_decode(a, S("0g"), &out));
    CHECK(is_hex(S("aF09"), 4) && !is_hex(S("aF09"), 3) && !is_hex(S("x"), 1));

    const char *plain[] = {"", "f", "fo", "foo", "foob", "fooba", "foobar"};
    const char *coded[] = {"", "Zg==", "Zm8=", "Zm9v", "Zm9vYg==", "Zm9vYmE=", "Zm9vYmFy"};
    for (size_t i = 0; i < COUNT_OF(plain); i++) {
        CHECK_STR(base64_encode(a, str_from(plain[i])), str_from(coded[i]));
        CHECK(base64_decode(a, str_from(coded[i]), &out));
        CHECK_STR(out, str_from(plain[i]));
    }
    const char *bad[] = {"Zg", "Zg=", "Zh==", "Zm9=", "====", "Z===", "Zg==Zg==", "Zm9v\n", "Zm-_", "=m9v"};
    for (size_t i = 0; i < COUNT_OF(bad); i++) CHECK(!base64_decode(a, str_from(bad[i]), &out));
    for (size_t n = 0; n < 100; n++) {
        Str data = noise(a, n), coded_text = base64_encode(a, data);
        CHECK(base64_decode(a, coded_text, &out));
        CHECK_STR(out, data);
        // Damaged and cut input is refused or decoded, never read past.
        for (size_t cut = 0; cut < coded_text.len; cut += 3) {
            Str piece = {arena_copy(a, coded_text.ptr, cut), cut};
            base64_decode(a, piece, &out);
            hex_decode(a, piece, &out);
        }
    }
    arena_free(a);
}

TEST_MAIN
// NOLINTEND(bugprone-signed-bitwise)
