// Memory, errors, the byte buffer, lists, the sorted map and the hash table.
// NOLINTBEGIN(bugprone-signed-bitwise): the signed operands here are small non-negative constants and counters.
#include "base/base.h"
#include "base/hash.h"
#include <errno.h>
#include <stdio.h>

#if defined(__SANITIZE_ADDRESS__)
#define ARENA_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define ARENA_ASAN 1
#endif
#endif

#ifdef ARENA_ASAN
#include <sanitizer/asan_interface.h>
#define POISON(p, n) __asan_poison_memory_region((p), (n))
#define UNPOISON(p, n) __asan_unpoison_memory_region((p), (n))
enum { RED_ZONE = 16 };
#else
#define POISON(p, n) ((void)(p), (void)(n))
#define UNPOISON(p, n) ((void)(p), (void)(n))
enum { RED_ZONE = 0 };
#endif

enum { ALIGN = 16, FIRST_BLOCK = 4096, LAST_BLOCK = 1 << 20 };

typedef struct Block {
    struct Block *next;
    size_t cap, used;
    alignas(ALIGN) unsigned char data[];
} Block;

typedef struct Defer {
    struct Defer *next;
    void (*fn)(void *);
    void *ptr;
} Defer;

struct Arena {
    Block *blocks; // the head is the one being filled
    Defer *defers;
    size_t next_size, used;
};

// ---- memory ---------------------------------------------------------------------------------------------------------
void die(const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    fputs("fatal: ", stderr);
    vfprintf(stderr, fmt, args);
    fputc('\n', stderr);
    va_end(args);
    abort();
}

void *xmalloc(size_t size) {
    void *p = calloc(1, size ? size : 1);
    if (!p) die("out of memory (%zu bytes)", size);
    return p;
}

void *xrealloc(void *p, size_t size) {
    void *q = realloc(p, size ? size : 1);
    if (!q) die("out of memory (%zu bytes)", size);
    return q;
}

Arena *arena_new(void) {
    Arena *a = xmalloc(sizeof(Arena));
    a->next_size = FIRST_BLOCK;
    return a;
}

void arena_reset(Arena *a) {
    while (a->defers) { // popped one at a time: a callback may add another
        Defer *d = a->defers;
        a->defers = d->next;
        d->fn(d->ptr);
    }
    for (Block *b = a->blocks, *next; b; b = next) {
        next = b->next;
        UNPOISON(b->data, b->cap);
        free(b);
    }
    a->blocks = nullptr;
    a->next_size = FIRST_BLOCK;
    a->used = 0;
}

void arena_free(Arena *a) {
    if (!a) return;
    arena_reset(a);
    free(a);
}

static Block *block_new(size_t cap) {
    Block *b = calloc(1, sizeof(Block) + cap);
    if (!b) die("out of memory (%zu bytes)", cap);
    b->cap = cap;
    POISON(b->data, cap);
    return b;
}

void *arena_alloc(Arena *a, size_t size) {
    if (size > SIZE_MAX / 2) die("allocation too large (%zu bytes)", size);
    size_t need = ((size ? size : 1) + RED_ZONE + (ALIGN - 1)) & ~(size_t)(ALIGN - 1);
    Block *b = a->blocks;
    if (!b || b->cap - b->used < need) {
        if (need > a->next_size / 4) {
            // Its own block, behind the head, so the head's free space is not lost.
            b = block_new(need);
            if (a->blocks) {
                b->next = a->blocks->next;
                a->blocks->next = b;
            } else {
                a->blocks = b;
            }
        } else {
            b = block_new(a->next_size);
            b->next = a->blocks;
            a->blocks = b;
            if (a->next_size < LAST_BLOCK) a->next_size *= 2;
        }
    }
    void *p = b->data + b->used;
    b->used += need;
    a->used += size;
    UNPOISON(p, size);
    return p;
}

void *arena_array(Arena *a, size_t count, size_t size) {
    size_t total;
    if (__builtin_mul_overflow(count, size, &total)) die("allocation too large (%zu times %zu)", count, size);
    return arena_alloc(a, total);
}

void *arena_copy(Arena *a, const void *data, size_t size) {
    void *p = arena_alloc(a, size);
    if (size) memcpy(p, data, size);
    return p;
}

size_t arena_used(const Arena *a) { return a->used; }

void arena_defer(Arena *a, void (*fn)(void *), void *ptr) {
    Defer *d = NEW(a, Defer);
    *d = (Defer){a->defers, fn, ptr};
    a->defers = d;
}

// ---- errors ---------------------------------------------------------------------------------------------------------
bool fail(Arena *a, Err *err, int kind, const char *fmt, ...) {
    if (!err) return false;
    va_list args;
    va_start(args, fmt);
    Str msg = str_vfmt(a, fmt, args); // before writing err: an argument may point into the old message
    va_end(args);
    *err = (Err){kind, msg};
    return false;
}

void sort_with(void *items, size_t count, size_t size, int (*compare)(const void *, const void *, void *), void *ctx) {
    if (count < 2) return;
    // Runs of 1, 2, 4... items are merged from one half of the memory into the other.
    char *from = items, *spare = xmalloc(count * size), *to = spare;
    for (size_t run = 1; run < count; run *= 2) {
        for (size_t start = 0; start < count; start += 2 * run) {
            size_t i = start, mid = MIN(start + run, count), j = mid, end = MIN(start + 2 * run, count);
            for (size_t k = start; k < end; k++) {
                bool left = i < mid && (j == end || compare(from + i * size, from + j * size, ctx) <= 0);
                memcpy(to + k * size, from + (left ? i++ : j++) * size, size);
            }
        }
        char *swap = from;
        from = to;
        to = swap;
    }
    if (from != items) memcpy(items, from, count * size);
    free(spare);
}

// Linux's text and number on every system. Agents, tests and stored records read the same words everywhere, and only
// some of the numbers are the same elsewhere.
Str os_error(Arena *a, int errnum) {
    static const struct {
        int errnum, linux_number;
        const char *text;
    } known[] = {
        {EPERM, 1, "Operation not permitted"},
        {ENOENT, 2, "No such file or directory"},
        {EINTR, 4, "Interrupted system call"},
        {EIO, 5, "Input/output error"},
        {ENOEXEC, 8, "Exec format error"},
        {EBADF, 9, "Bad file descriptor"},
        {EAGAIN, 11, "Resource temporarily unavailable"},
        {ENOMEM, 12, "Cannot allocate memory"},
        {EACCES, 13, "Permission denied"},
        {EBUSY, 16, "Device or resource busy"},
        {EEXIST, 17, "File exists"},
        {EXDEV, 18, "Invalid cross-device link"},
        {ENOTDIR, 20, "Not a directory"},
        {EISDIR, 21, "Is a directory"},
        {EINVAL, 22, "Invalid argument"},
        {EMFILE, 24, "Too many open files"},
        {EFBIG, 27, "File too large"},
        {ENOSPC, 28, "No space left on device"},
        {EROFS, 30, "Read-only file system"},
        {EPIPE, 32, "Broken pipe"},
        {ENAMETOOLONG, 36, "File name too long"},
        {ENOTEMPTY, 39, "Directory not empty"},
        {ELOOP, 40, "Too many levels of symbolic links"},
        {EILSEQ, 84, "Invalid or incomplete multibyte or wide character"},
        {EADDRINUSE, 98, "Address already in use"},
        {EADDRNOTAVAIL, 99, "Cannot assign requested address"},
        {ENETDOWN, 100, "Network is down"},
        {ENETUNREACH, 101, "Network is unreachable"},
        {ECONNABORTED, 103, "Software caused connection abort"},
        {ECONNRESET, 104, "Connection reset by peer"},
        {ENOTCONN, 107, "Transport endpoint is not connected"},
        {ETIMEDOUT, 110, "Connection timed out"},
        {ECONNREFUSED, 111, "Connection refused"},
        {EHOSTUNREACH, 113, "No route to host"},
    };
    for (size_t i = 0; i < COUNT_OF(known); i++)
        if (known[i].errnum == errnum) return str_fmt(a, "%s (os error %d)", known[i].text, known[i].linux_number);
    return str_fmt(a, "%s (os error %d)", strerror(errnum), errnum);
}

// ---- the byte buffer ------------------------------------------------------------------------------------------------
void buf_free(Buf *b) {
    free(b->ptr);
    *b = (Buf){};
}

void buf_reserve(Buf *b, size_t extra) {
    if (extra <= b->cap - b->len) return;
    if (extra > SIZE_MAX / 2 - b->len) die("buffer too large");
    size_t need = b->len + extra;
    size_t cap = b->cap ? b->cap : 64;
    while (cap < need) cap *= 2;
    b->ptr = xrealloc(b->ptr, cap);
    b->cap = cap;
}

void buf_add(Buf *b, const void *data, size_t len) {
    if (!len) return;
    buf_reserve(b, len);
    memcpy(b->ptr + b->len, data, len);
    b->len += len;
}

void buf_str(Buf *b, Str s) { buf_add(b, s.ptr, s.len); }

void buf_char(Buf *b, char c) {
    buf_reserve(b, 1);
    b->ptr[b->len++] = c;
}

void buf_fmt(Buf *b, const char *fmt, ...) {
    va_list args, again;
    va_start(args, fmt);
    va_copy(again, args);
    int n = vsnprintf(nullptr, 0, fmt, args);
    if (n < 0) die("bad format: %s", fmt);
    buf_reserve(b, (size_t)n + 1);
    vsnprintf(b->ptr + b->len, (size_t)n + 1, fmt, again);
    b->len += (size_t)n;
    va_end(again);
    va_end(args);
}

Str buf_take(Buf *b, Arena *a) {
    Str out = str_dup(a, buf_view(b));
    buf_free(b);
    return out;
}

// ---- lists ----------------------------------------------------------------------------------------------------------
void *list_grow_(Arena *a, void *items, size_t *cap, size_t item_size) {
    size_t old = *cap;
    if (old > SIZE_MAX / 4) die("list too long");
    size_t next = old ? old * 2 : 8;
    void *out = arena_array(a, next, item_size);
    if (old) memcpy(out, items, old * item_size);
    *cap = next;
    return out;
}

void list_remove_(void *items, size_t *len, size_t at, size_t item_size) {
    if (at >= *len) return;
    char *p = items;
    memmove(p + at * item_size, p + (at + 1) * item_size, (*len - at - 1) * item_size);
    --*len;
}

bool strlist_has(const StrList *l, Str s) {
    for (size_t i = 0; i < l->len; i++)
        if (str_eq(l->items[i], s)) return true;
    return false;
}

// ---- the sorted map -------------------------------------------------------------------------------------------------
// The position of `key`, or where it belongs.
static size_t strmap_at(const StrMap *m, Str key, bool *found) {
    size_t lo = 0, hi = m->len;
    *found = false;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        int c = str_cmp(m->items[mid].key, key);
        if (c == 0) {
            *found = true;
            return mid;
        }
        if (c < 0)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

void strmap_set(Arena *a, StrMap *m, Str key, Str value) {
    bool found;
    size_t at = strmap_at(m, key, &found);
    Str v = str_dup(a, value);
    if (found) {
        m->items[at].value = v;
        return;
    }
    StrPair pair = {str_dup(a, key), v};
    list_push(a, m, pair);
    memmove(m->items + at + 1, m->items + at, (m->len - 1 - at) * sizeof(*m->items));
    m->items[at] = pair;
}

Str strmap_get(const StrMap *m, Str key) {
    bool found;
    size_t at = strmap_at(m, key, &found);
    return found ? m->items[at].value : STR_NONE;
}

// ---- the hash table -------------------------------------------------------------------------------------------------
typedef struct Slot {
    Str key; // none marks a free slot
    uint64_t hash;
    size_t value;
} Slot;

struct Index {
    Arena *arena;
    Slot *slots;
    size_t mask, len;
};

// Seeded FNV is enough: the keys are a workshop's own names.
static uint64_t key_hash(Str key) { return fnv1a64(key.ptr, key.len); }

static Slot *index_slot(const Index *ix, Str key, uint64_t hash) {
    size_t i = (size_t)(hash ^ (hash >> 32)) & ix->mask;
    for (;;) {
        Slot *s = &ix->slots[i];
        if (!s->key.ptr || (s->hash == hash && str_eq(s->key, key))) return s;
        i = (i + 1) & ix->mask;
    }
}

Index *index_new(Arena *a, size_t expected) {
    Index *ix = NEW(a, Index);
    size_t n = 16;
    while (n / 2 < expected && n < SIZE_MAX / 4) n *= 2;
    *ix = (Index){a, NEW_N(a, Slot, n), n - 1, 0};
    return ix;
}

bool index_put(Index *ix, Str key, size_t value) {
    if (!key.ptr) key = S("");
    uint64_t hash = key_hash(key);
    Slot *s = index_slot(ix, key, hash);
    if (s->key.ptr) return false;
    *s = (Slot){str_dup(ix->arena, key), hash, value};
    if (++ix->len > ix->mask / 2) {
        Slot *old = ix->slots;
        size_t n = ix->mask + 1;
        ix->slots = NEW_N(ix->arena, Slot, n * 2);
        ix->mask = n * 2 - 1;
        for (size_t i = 0; i < n; i++)
            if (old[i].key.ptr) *index_slot(ix, old[i].key, old[i].hash) = old[i];
    }
    return true;
}

bool index_get(const Index *ix, Str key, size_t *value) {
    if (!key.ptr) key = S("");
    Slot *s = index_slot(ix, key, key_hash(key));
    if (!s->key.ptr) return false;
    if (value) *value = s->value;
    return true;
}
// NOLINTEND(bugprone-signed-bitwise)
