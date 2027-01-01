// Shared by the tests of the readers and the result: walking golden cases and comparing what came back.
#include "simres/simres.h"
#include "test.h"

#include <unistd.h>

// The absolute folder of the cases, found once, because every case is run from inside its own folder.
Str cases_root(void);
Str cases_root(void) {
    static Str root;
    if (!root.ptr) {
        static Arena *keep;
        keep = arena_new();
        root = path_real(keep, golden(keep, "sim-results/cases"));
        if (!root.ptr) die("golden cases not found");
    }
    return root;
}

// Enters a case and returns its args.
Json enter_case(Arena *a, Str dir);
Json enter_case(Arena *a, Str dir) {
    if (chdir(str_c(a, dir)) != 0) die("cannot enter %.*s", STR_ARG(dir));
    Str text;
    Err err = {};
    Json args = json_null();
    if (!file_read(a, S("args.json"), SIZE_MAX, &text, &err) || !json_parse(a, text, &args, &err))
        die("args: %.*s", STR_ARG(err.msg));
    return args;
}

// Writes the input of a case that is too large to store into `dir`.
void write_generated(Arena *a, const Json *args, Str dir);
void write_generated(Arena *a, const Json *args, Str dir) {
    const Json *parts = json_path(args, "generate.parts");
    Buf b = {};
    for (size_t i = 0; i < json_len(parts); i++) {
        const Json *part = json_at(parts, i);
        Str piece = json_str(json_at(part, 0));
        uint64_t times = 0;
        json_u64(json_at(part, 1), &times);
        for (uint64_t k = 0; k < times; k++) buf_str(&b, piece);
    }
    Err err = {};
    Str path = path_join(a, dir, json_str(json_path(args, "generate.file")));
    if (!file_write(a, path, buf_view(&b), 0600, &err)) die("%.*s", STR_ARG(err.msg));
    buf_free(&b);
}

// Checks an error against {"kind", "message", "stable_prefix"?}.
void check_error(const Json *want, const Err *err);
void check_error(const Json *want, const Err *err) {
    static const char *const KINDS[] = {"other", "io", "format", "invalid", "request"};
    CHECK(err->kind >= 0 && err->kind < 5);
    CHECK_STR(str_from(KINDS[err->kind >= 0 && err->kind < 5 ? err->kind : 0]), json_str(json_get(want, "kind")));
    Str prefix = json_str(json_get(want, "stable_prefix"));
    if (str_is_some(prefix))
        CHECK_STR(str_sub(err->msg, 0, prefix.len), prefix);
    else
        CHECK_STR(err->msg, json_str(json_get(want, "message")));
}

// Where two long texts first differ.
void check_same(const char *what, Str got, Str want);
void check_same(const char *what, Str got, Str want) {
    test_checks++;
    if (str_eq(got, want)) return;
    size_t at = 0;
    while (at < got.len && at < want.len && got.ptr[at] == want.ptr[at]) at++;
    Str g = str_sub(got, at > 60 ? at - 60 : 0, at + 80), w = str_sub(want, at > 60 ? at - 60 : 0, at + 80);
    CHECK_FAILED("%s differs at byte %zu (%zu and %zu bytes)\n   got  %.*s\n   want %.*s", what, at, got.len, want.len,
                 STR_ARG(g), STR_ARG(w));
}

// A deterministic damaged copy of `data`: cut, or with a few bytes changed, removed or repeated.
Str damaged(Arena *a, Str data, uint64_t seed);
Str damaged(Arena *a, Str data, uint64_t seed) {
    uint64_t x = seed * 0x9e3779b97f4a7c15ULL + 1;
#define NEXT() (x ^= x << 13, x ^= x >> 7, x ^= x << 17, x)
    char *copy = arena_alloc(a, data.len * 2 + 16);
    if (data.len) memcpy(copy, data.ptr, data.len);
    size_t len = data.len;
    unsigned changes = 1 + NEXT() % 4;
    for (unsigned i = 0; i < changes && len; i++) {
        size_t at = NEXT() % len, n = 1 + NEXT() % 16;
        static const char ALPHABET[] = "0123456789-+.eE[]{},\": \n\t\"nul\xff\0x";
        switch (NEXT() % 6) {
        case 0: len = at; break;
        case 1: copy[at] = ALPHABET[NEXT() % (sizeof(ALPHABET) - 1)]; break;
        case 2: copy[at] = (char)NEXT(); break;
        case 3:
            n = MIN(n, len - at);
            memmove(copy + at, copy + at + n, len - at - n);
            len -= n;
            break;
        case 4:
            n = MIN(n, len - at);
            if (len + n <= data.len * 2) {
                memmove(copy + at + n, copy + at, len - at);
                len += n;
            }
            break;
        default:
            for (size_t k = at; k < MIN(len, at + n); k++) copy[k] = '9';
        }
    }
#undef NEXT
    return (Str){copy, len};
}
