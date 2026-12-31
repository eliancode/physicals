// The foundation every component uses: memory, strings, lists, errors.
//
// Memory. An Arena owns everything allocated in it and is freed at once. A function that returns data takes the arena
// it should allocate from as its first argument. Nothing is freed one by one. An arena belongs to one thread at a time.
// Out of memory ends the process, so allocation never returns null; sizes that come from outside must be checked first.
//
// Strings. `Str` is a pointer and a length, not NUL-terminated, never owned. Text is UTF-8 and may contain NUL bytes.
//
// Errors. A function that can fail returns bool: true is success. On failure it fills `Err` (when not null) and leaves
// its outputs unspecified. Messages are written for the person or agent who reads them.
#pragma once
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// ---- memory ---------------------------------------------------------------------------------------------------------
typedef struct Arena Arena;

Arena *arena_new(void);
void arena_free(Arena *a);  // null is fine
void arena_reset(Arena *a); // frees everything, keeps the arena usable
[[gnu::malloc, gnu::alloc_size(2)]] void *arena_alloc(Arena *a, size_t size); // zeroed, aligned to 16
void *arena_array(Arena *a, size_t count, size_t size);                       // zeroed; ends the process on overflow
void *arena_copy(Arena *a, const void *data, size_t size);
size_t arena_used(const Arena *a);
// Runs fn(ptr) when the arena is freed or reset, newest first.
void arena_defer(Arena *a, void (*fn)(void *), void *ptr);

#define NEW(arena, T) ((T *)arena_alloc((arena), sizeof(T)))
#define NEW_N(arena, T, n) ((T *)arena_array((arena), (n), sizeof(T)))

// malloc that ends the process when memory runs out. For long-lived objects with their own free function.
void *xmalloc(size_t size); // zeroed
void *xrealloc(void *p, size_t size);
[[noreturn, gnu::format(printf, 1, 2)]] void die(const char *fmt, ...);

#define COUNT_OF(array) (sizeof(array) / sizeof((array)[0]))
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MAX(a, b) ((a) > (b) ? (a) : (b))

// ---- strings --------------------------------------------------------------------------------------------------------
typedef struct Str {
    const char *ptr;
    size_t len;
} Str;

#define S(literal) ((Str){(literal), sizeof(literal) - 1})
#define STR_NONE ((Str){nullptr, 0})     // an absent optional string; an empty string has a non-null ptr
#define STR_ARG(s) (int)(s).len, (s).ptr // for "%.*s"

static inline bool str_is_some(Str s) { return s.ptr != nullptr; }
static inline bool str_eq(Str a, Str b) { return a.len == b.len && (a.len == 0 || memcmp(a.ptr, b.ptr, a.len) == 0); }
Str str_from(const char *cstr);   // borrows; null gives STR_NONE
int str_cmp(Str a, Str b);        // by bytes, like memcmp then length
bool str_eq_nocase(Str a, Str b); // ASCII only
bool str_starts(Str s, Str prefix);
bool str_ends(Str s, Str suffix);
ptrdiff_t str_find(Str s, Str needle); // byte offset, or -1
ptrdiff_t str_find_char(Str s, char c);
ptrdiff_t str_rfind_char(Str s, char c);
static inline bool str_has(Str s, Str needle) { return str_find(s, needle) >= 0; }
Str str_sub(Str s, size_t from, size_t to); // clamped to the string
Str str_from_pos(Str s, size_t from);       // the rest from `from`
Str str_trim(Str s);                        // Unicode white space, as Rust's str::trim
Str str_trim_ascii(Str s);
// Splits at the first `sep`. False (and *before = s, *after = none) when it is absent.
bool str_cut(Str s, Str sep, Str *before, Str *after);
// Iterates: while (str_next_line(&rest, &line)). Splits at \n, drops a \r before it, no empty last line (Rust's
// lines()).
bool str_next_line(Str *rest, Str *line);
bool str_next_split(Str *rest, char sep, Str *part); // every part, empty ones too. Start with rest = the text
bool str_next_word(Str *rest, Str *word);            // white-space separated, no empty words

Str str_dup(Arena *a, Str s);   // the copy is NUL-terminated (the NUL is not counted); none stays none
char *str_c(Arena *a, Str s);   // a NUL-terminated copy
Str str_lower(Arena *a, Str s); // ASCII only
Str str_replace(Arena *a, Str s, Str from, Str to);
Str str_join(Arena *a, const Str *items, size_t count, Str sep);
[[gnu::format(printf, 2, 3)]] Str str_fmt(Arena *a, const char *fmt, ...);
Str str_vfmt(Arena *a, const char *fmt, va_list args);

// UTF-8. `utf8_next` reads one code point and moves *pos; invalid input gives U+FFFD per maximal invalid prefix.
bool utf8_valid(Str s);
uint32_t utf8_next(Str s, size_t *pos);
size_t utf8_count(Str s);            // code points
Str utf8_lossy(Arena *a, Str bytes); // as Rust's String::from_utf8_lossy; returns the input itself when it is valid
size_t utf8_encode(uint32_t cp, char out[4]);
size_t utf8_floor(Str s, size_t at);             // the largest character boundary <= at
Str str_chars(Str s, size_t from, size_t count); // a slice counted in characters

// Numbers as Rust's str::parse reads them: the whole string or nothing. No white space, no hex.
bool str_to_i64(Str s, int64_t *out);
bool str_to_u64(Str s, uint64_t *out);
bool str_to_f64(Str s, double *out); // correctly rounded; accepts inf, infinity, nan in any case
bool str_to_f32(Str s, float *out);  // rounded once, straight to float

// ---- a growing byte buffer (heap, not arena) ----------------------------------------------------------------------
typedef struct Buf {
    char *ptr;
    size_t len, cap;
} Buf;

void buf_free(Buf *b);
void buf_reserve(Buf *b, size_t extra);
void buf_add(Buf *b, const void *data, size_t len);
void buf_str(Buf *b, Str s);
void buf_char(Buf *b, char c);
[[gnu::format(printf, 2, 3)]] void buf_fmt(Buf *b, const char *fmt, ...);
void buf_f64(Buf *b, double v); // Rust's `{}`: shortest digits, never an exponent, `1` for 1.0, `NaN`, `inf`
void buf_f32(Buf *b, float v);
// The digits of |v| as JSON writes them: the shortest that read back as v, of those the nearest, ties to even.
// (buf_f64 and buf_f32 are Rust's `Display`, which differs in that it rounds an exact tie up.)
// Returns how many (at most 17) and writes them without a NUL; |v| = d[0].d[1]d[2]... * 10^*exp10. Zero is "0".
// NaN and infinities give 0. With `is_f32`, v is a float widened to double.
int float_digits(double v, bool is_f32, char digits[24], int *exp10);
static inline Str buf_view(const Buf *b) { return (Str){b->ptr ? b->ptr : "", b->len}; }
Str buf_take(Buf *b, Arena *a); // copies into the arena and frees the buffer

// ---- lists ----------------------------------------------------------------------------------------------------------
// LIST(T) is { T *items; size_t len; size_t cap; }. Name it with a typedef. Items live in the arena given to push.
#define LIST(T)                                                                                                        \
    struct {                                                                                                           \
        T *items;                                                                                                      \
        size_t len, cap;                                                                                               \
    }
#define list_push(arena, list, ...)                                                                                    \
    do {                                                                                                               \
        if ((list)->len == (list)->cap)                                                                                \
            (list)->items = list_grow_((arena), (list)->items, &(list)->cap, sizeof(*(list)->items));                  \
        (list)->items[(list)->len++] = (__VA_ARGS__);                                                                  \
    } while (0)
#define list_for(T, it, list) for (T *it = (list)->items; it < (list)->items + (list)->len; it++)
void *list_grow_(Arena *a, void *items, size_t *cap, size_t item_size);
void list_remove_(void *items, size_t *len, size_t at, size_t item_size);
#define list_remove(list, at) list_remove_((list)->items, &(list)->len, (at), sizeof(*(list)->items))

typedef LIST(Str) StrList;
typedef LIST(uint8_t) Bytes; // owned bytes; also used as { items, len } for views
bool strlist_has(const StrList *l, Str s);

// ---- optional values ------------------------------------------------------------------------------------------------
// An optional string is a Str that may be STR_NONE. An optional struct is a pointer that may be null.
typedef struct {
    bool has;
    bool v;
} OptBool;
typedef struct {
    bool has;
    int32_t v;
} OptI32;
typedef struct {
    bool has;
    uint32_t v;
} OptU32;
typedef struct {
    bool has;
    int64_t v;
} OptI64;
typedef struct {
    bool has;
    uint64_t v;
} OptU64;
typedef struct {
    bool has;
    float v;
} OptF32;
typedef struct {
    bool has;
    double v;
} OptF64;
#define SOME(T, value) ((T){true, (value)})

// ---- a map from strings, sorted by key bytes (Rust's BTreeMap<String, String>) --------------------------------------
typedef struct StrPair {
    Str key, value;
} StrPair;
typedef LIST(StrPair) StrMap;
void strmap_set(Arena *a, StrMap *m, Str key, Str value); // keeps it sorted, replaces an equal key
Str strmap_get(const StrMap *m, Str key);                 // STR_NONE when absent

// ---- a hash table from strings to indices, for lookups in big lists -------------------------------------------------
typedef struct Index Index;
Index *index_new(Arena *a, size_t expected);
bool index_put(Index *ix, Str key, size_t value); // false when the key was already there (value is not changed)
bool index_get(const Index *ix, Str key, size_t *value);

// ---- errors ---------------------------------------------------------------------------------------------------------
typedef struct Err {
    int kind; // each component defines its own enum; 0 is "other"
    Str msg;  // lives in the arena given to fail()
} Err;

// Fills err (when not null) and returns false, so a function can `return fail(a, err, KIND, "...", ...)`.
[[gnu::format(printf, 4, 5)]] bool fail(Arena *a, Err *err, int kind, const char *fmt, ...);
// " (os error N)" text like Rust's std::io::Error: "No such file or directory (os error 2)".
// A stable sort; `ctx` goes to `compare`. qsort_r has another order of arguments on each system.
void sort_with(void *items, size_t count, size_t size, int (*compare)(const void *, const void *, void *), void *ctx);
Str os_error(Arena *a, int errnum);
