// VTK's XML files: unstructured grids (.vtu) and poly data (.vtp), and the XML of .pvd collections.
//
// The whole file is first parsed into a tree (whose text points into the file), then interpreted. Binary arrays are
// decoded from the tree's text or from the AppendedData section, which is cut off before the XML is parsed.
#include "base/text.h"
#include "simres/vtk.h"

// What the arrays of one file may add up to. A small file can name the same data again and again, or unpack to far
// more than it is.
#define MAX_UNPACKED ((size_t)4 << 30) // bytes out of the decompressor
#define MAX_VALUES ((size_t)1 << 29)   // numbers decoded from binary arrays (4 GiB as doubles)

// ---- the tree -------------------------------------------------------------------------------------------------------

typedef struct Segment {
    Str text;
    struct Segment *next;
} Segment;

typedef struct Node Node;
struct Node {
    Str name;
    XmlAttr *attrs;
    size_t attr_count;
    Str text; // the character data directly inside a DataArray
    Segment *more, *last_more;
    Node *first_child, *last_child, *next;
};

static Str attr(const Node *n, const char *name) {
    Str wanted = str_from(name);
    for (size_t i = 0; i < n->attr_count; i++)
        if (str_eq(n->attrs[i].name, wanted)) return n->attrs[i].value;
    return STR_NONE;
}

static const Node *child(const Node *n, const char *name) {
    Str wanted = str_from(name);
    for (const Node *c = n->first_child; c; c = c->next)
        if (str_eq(c->name, wanted)) return c;
    return nullptr;
}

static void add_child(Node *parent, Node *c) {
    if (parent->last_child)
        parent->last_child->next = c;
    else
        parent->first_child = c;
    parent->last_child = c;
}

static void append_text(Arena *a, Node *n, Str text) {
    if (!text.len) return;
    if (!n->text.len) {
        n->text = text;
        return;
    }
    Segment *s = NEW(a, Segment);
    s->text = text;
    if (n->last_more)
        n->last_more->next = s;
    else
        n->more = s;
    n->last_more = s;
}

static void join_text(Arena *a, Node *n) {
    if (!n->more) return;
    size_t len = n->text.len;
    for (const Segment *s = n->more; s; s = s->next) len += s->text.len;
    char *all = arena_alloc(a, len);
    memcpy(all, n->text.ptr, n->text.len);
    size_t at = n->text.len;
    for (const Segment *s = n->more; s; s = s->next) {
        memcpy(all + at, s->text.ptr, s->text.len);
        at += s->text.len;
    }
    n->text = (Str){all, len};
    n->more = n->last_more = nullptr;
}

// Where the text event that xml_next returned begins in the source: after what it skipped on the way.
static size_t text_start(Str src, size_t at) {
    for (;;) {
        Str rest = str_from_pos(src, at);
        Str end;
        if (str_starts(rest, S("<!--")))
            end = S("-->");
        else if (str_starts(rest, S("<?")))
            end = S("?>");
        else
            return at;
        ptrdiff_t found = str_find(str_from_pos(rest, 2), end);
        if (found < 0) return at;
        at += 2 + (size_t)found + end.len;
    }
}

// The Rust reader never put what an entity stands for into an element's text, so neither do we.
static Str without_entities(Arena *a, Str raw) {
    char *out = arena_alloc(a, raw.len);
    size_t len = 0, at = 0;
    while (at < raw.len) {
        const char *amp = memchr(raw.ptr + at, '&', raw.len - at);
        size_t end = amp ? (size_t)(amp - raw.ptr) : raw.len;
        memcpy(out + len, raw.ptr + at, end - at);
        len += end - at;
        if (!amp) break;
        const char *semi = memchr(amp, ';', raw.len - end);
        at = semi ? (size_t)(semi - raw.ptr) + 1 : raw.len;
    }
    return (Str){out, len};
}

// The name of the attribute whose value holds byte `at`: the last `name =` quote before it.
static Str attribute_name(Str src, size_t at) {
    for (size_t q = MIN(at, src.len); q > 0; q--) {
        char c = src.ptr[q - 1];
        if (c != '"' && c != '\'') continue;
        size_t e = q - 1;
        while (e > 0 && strchr(" \t\r\n", src.ptr[e - 1])) e--;
        if (e == 0 || src.ptr[e - 1] != '=') continue;
        e--;
        while (e > 0 && strchr(" \t\r\n", src.ptr[e - 1])) e--;
        size_t from = e;
        while (from > 0 && !strchr(" \t\r\n<\"'", src.ptr[from - 1])) from--;
        return str_sub(src, from, e);
    }
    return S("");
}

// Whether the tag that starts at `from` has its `>`, quoted ones aside.
static bool tag_is_closed(Str src, size_t from) {
    char quote = 0;
    for (size_t i = from; i < src.len; i++) {
        char c = src.ptr[i];
        if (quote)
            quote = c == quote ? 0 : quote;
        else if (c == '"' || c == '\'')
            quote = c;
        else if (c == '>')
            return true;
    }
    return false;
}

// The Rust reader told a bad attribute from broken XML. `at` is where the failing call started.
static bool xml_broken(Arena *a, const Xml *x, size_t at, Err *err) {
    Str msg = x->err.msg, name = x->name;
    size_t start = text_start(x->src, at);
    bool in_tag = start + 1 < x->src.len && x->src.ptr[start] == '<' && !strchr("/!?", x->src.ptr[start + 1]) &&
                  tag_is_closed(x->src, start);
    if (in_tag && (str_starts(msg, S("an unknown entity")) || str_starts(msg, S("an entity without")))) {
        ptrdiff_t space = str_rfind_char(msg, ' ');
        uint64_t byte = 0;
        str_to_u64(str_from_pos(msg, (size_t)(space + 1)), &byte);
        Str key = attribute_name(x->src, (size_t)byte);
        return VTK_FAIL(a, err, 0, "<%.*s %.*s> has a bad value: %.*s", STR_ARG(name), STR_ARG(key), STR_ARG(msg));
    }
    if (in_tag && (str_starts(msg, S("an attribute appears")) || str_starts(msg, S("an attribute without")) ||
                   str_starts(msg, S("an attribute value without")) || str_starts(msg, S("a bad attribute"))))
        return VTK_FAIL(a, err, 0, "<%.*s> has a bad attribute: %.*s", STR_ARG(name), STR_ARG(msg));
    return VTK_FAIL(a, err, 0, "the XML is broken: %.*s", STR_ARG(msg));
}

// A tree under a made-up root. Elements still open at the end are closed, so a file cut short still parses; the
// readers then fail on whatever is missing.
static bool parse_tree(Arena *a, Str xml, Node **out, Err *err) {
    if (!utf8_valid(xml)) return VTK_FAIL(a, err, 0, "the XML is not UTF-8");
    Xml *x = NEW(a, Xml);
    xml_open(x, a, xml);
    Node *stack[COUNT_OF(x->stack) + 2];
    size_t depth = 1;
    stack[0] = NEW(a, Node);
    for (;;) {
        size_t at = x->pos;
        XmlEvent event = xml_next(x);
        if (event == XML_EOF) break;
        if (event == XML_ERROR) return xml_broken(a, x, at, err);
        Node *top = stack[depth - 1];
        if (event == XML_START || event == XML_EMPTY) {
            Node *n = NEW(a, Node);
            n->name = x->name;
            n->text = S("");
            n->attr_count = x->attrs.len;
            n->attrs = NEW_N(a, XmlAttr, x->attrs.len);
            if (x->attrs.len) memcpy(n->attrs, x->attrs.items, x->attrs.len * sizeof(XmlAttr));
            add_child(top, n);
            if (event == XML_START) stack[depth++] = n;
        } else if (event == XML_END) {
            join_text(a, top);
            depth--;
        } else if (str_eq(top->name, S("DataArray"))) {
            size_t start = text_start(x->src, at);
            Str text = x->text;
            bool cdata = start < x->src.len && x->src.ptr[start] == '<';
            if (!cdata && text.ptr != x->src.ptr + start) text = without_entities(a, str_sub(x->src, start, x->pos));
            append_text(a, top, text);
        }
    }
    while (depth > 1) join_text(a, stack[--depth]);
    *out = stack[0];
    return true;
}

// ---- .pvd
// -------------------------------------------------------------------------------------------------------------

static void each_dataset(const Node *n, VtkDataSetFn *each, void *ctx) {
    for (const Node *c = n->first_child; c; c = c->next) {
        if (str_eq(c->name, S("DataSet"))) each(ctx, attr(c, "file"), attr(c, "timestep"), attr(c, "part"));
        each_dataset(c, each, ctx); // the XML reader limits the depth
    }
}

bool vtk_pvd_datasets(Arena *a, Str xml, VtkDataSetFn *each, void *ctx, Err *err) {
    Node *doc;
    if (!parse_tree(a, xml, &doc, err)) return false;
    const Node *root = child(doc, "VTKFile");
    if (!root) return VTK_FAIL(a, err, 0, "it has no VTKFile element");
    if (!str_eq(attr(root, "type"), S("Collection"))) return VTK_FAIL(a, err, 0, "it is not a ParaView Collection");
    each_dataset(root, each, ctx);
    return true;
}

// ---- binary layout ------------------------------------------------------------------------------------------------

// The bytes that array offsets point into: raw bytes, or base64 text with its white space removed.
typedef struct Store {
    bool base64;
    const uint8_t *data;
    size_t len;
} Store;

typedef struct Ctx {
    Arena *s;    // temporaries, and where failures are written
    Arena *data; // where the values of the arrays being read go
    bool has_appended;
    Store appended;
    size_t header; // bytes of a header word: 4 or 8
    bool big_endian, zlib;
    size_t unpacked, values; // used of MAX_UNPACKED and MAX_VALUES
} Ctx;

static bool is_space(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\f' || c == '\r'; }

static Str strip_space(Arena *a, Str text) {
    size_t i = 0;
    while (i < text.len && !is_space(text.ptr[i])) i++;
    if (i == text.len) return text;
    char *out = arena_alloc(a, text.len);
    memcpy(out, text.ptr, i);
    size_t len = i;
    for (; i < text.len; i++)
        if (!is_space(text.ptr[i])) out[len++] = text.ptr[i];
    return (Str){out, len};
}

// 0..63, or 64 for anything else.
static uint8_t b64_value[256];
[[gnu::constructor]] static void b64_table(void) {
    static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    memset(b64_value, 64, sizeof(b64_value));
    for (int i = 0; i < 64; i++) b64_value[(uint8_t)alphabet[i]] = (uint8_t)i;
}

// Lenient as the Rust reader: padding and trailing bits are not checked, because writers differ. '=' may only end the
// last group, after at least two characters.
static bool b64_decode(Ctx *ctx, const uint8_t *t, size_t n, Str *out, Err *err) {
    uint8_t *d = arena_alloc(ctx->s, n / 4 * 3 + 3);
    size_t len = 0, i = 0;
    for (; i + 4 < n; i += 4) {
        uint32_t a = b64_value[t[i]], b = b64_value[t[i + 1]], c = b64_value[t[i + 2]], e = b64_value[t[i + 3]];
        if ((a | b | c | e) & 64) goto bad;
        uint32_t v = a << 18 | b << 12 | c << 6 | e;
        d[len++] = (uint8_t)(v >> 16);
        d[len++] = (uint8_t)(v >> 8);
        d[len++] = (uint8_t)v;
    }
    uint32_t v = 0, symbols = 0, padding = 0;
    for (size_t k = i; k < n; k++) {
        if (t[k] == '=') {
            if (k - i < 2) goto bad;
            padding++;
            continue;
        }
        if (padding || b64_value[t[k]] == 64) goto bad;
        v |= (uint32_t)b64_value[t[k]] << (18 - 6 * symbols++);
    }
    if (n && symbols < 2) goto bad;
    for (uint32_t k = 0; k < symbols * 6 / 8; k++) d[len++] = (uint8_t)(v >> (16 - 8 * k));
    *out = (Str){(const char *)d, len};
    return true;
bad:
    return VTK_FAIL(ctx->s, err, 0, "the base64 is bad: an invalid character or length");
}

// Base64 length of `bytes` bytes: whole groups of four characters. SIZE_MAX when that does not fit.
static size_t b64_len(size_t bytes) {
    size_t groups = bytes / 3 + (bytes % 3 != 0), chars;
    return __builtin_mul_overflow(groups, (size_t)4, &chars) ? SIZE_MAX : chars;
}

// Decodes the `chars` characters of base64 text at `start`.
static bool b64_at(Ctx *ctx, Store store, size_t start, size_t chars, Str *out, Err *err) {
    return vtk_within(ctx->s, store.len, start, chars, err) && b64_decode(ctx, store.data + start, chars, out, err);
}

static uint64_t read_uint(const uint8_t *p, size_t size, bool big) {
    uint64_t v = 0;
    for (size_t i = 0; i < size; i++) v = v << 8 | p[big ? i : size - 1 - i];
    return v;
}

// The header word at `at`, which must be there.
static bool header_word(Ctx *ctx, const uint8_t *p, size_t len, size_t at, size_t *out, Err *err) {
    if (!vtk_within(ctx->s, len, at, ctx->header, err)) return false;
    *out = read_uint(p + at, ctx->header, ctx->big_endian);
    return true;
}

static const uint8_t *bytes_of(Str s) { return (const uint8_t *)s.ptr; }

// An uncompressed array: a header holding the byte count, then the data. Base64 text holds either both as one stream,
// or two groups that are each padded on their own.
static bool plain_bytes(Ctx *ctx, Store store, size_t start, Str *out, Err *err) {
    size_t hs = ctx->header, n, data_at;
    if (!store.base64) {
        if (!header_word(ctx, store.data, store.len, start, &n, err)) return false;
        if (!vtk_add(ctx->s, start, hs, &data_at, err) || !vtk_within(ctx->s, store.len, data_at, n, err)) return false;
        *out = (Str){(const char *)store.data + data_at, n};
        return true;
    }
    size_t head_chars = b64_len(hs);
    Str first;
    if (!b64_at(ctx, store, start, head_chars, &first, err)) return false;
    if (first.len == hs) {
        // Separate groups: the header decodes to exactly its own size.
        n = read_uint(bytes_of(first), hs, ctx->big_endian);
        if (!vtk_add(ctx->s, start, head_chars, &data_at, err) || !b64_at(ctx, store, data_at, b64_len(n), out, err))
            return false;
        if (out->len != n)
            return VTK_FAIL(ctx->s, err, 0, "the data is %zu bytes, but its header says %zu", out->len, n);
        return true;
    }
    // One stream: the first group holds the start of the header and the data.
    size_t total;
    Str all;
    if (!header_word(ctx, bytes_of(first), first.len, 0, &n, err)) return false;
    if (!vtk_add(ctx->s, hs, n, &total, err) || !b64_at(ctx, store, start, b64_len(total), &all, err)) return false;
    if (!vtk_within(ctx->s, all.len, hs, n, err)) return false;
    *out = str_sub(all, hs, hs + n);
    return true;
}

// Bytes of a compression header with `nb` blocks: three words, then one word per block.
static bool head_size(Ctx *ctx, size_t nb, size_t *out, Err *err) {
    size_t words;
    if (__builtin_add_overflow(nb, (size_t)3, &words) || __builtin_mul_overflow(words, ctx->header, out))
        return VTK_FAIL(ctx->s, err, 0, "the block count is too large");
    return true;
}

static bool too_much(Ctx *ctx, Err *err) {
    return VTK_FAIL(ctx->s, err, 0, "the arrays of the file unpack to more than %zu bytes, which is too much",
                    MAX_UNPACKED);
}

// Unpacks the blocks, none to more than its header says.
static bool unpack_blocks(Ctx *ctx, Str blocks, const uint8_t *head, size_t nb, Buf *out, Arena *block, Err *err) {
    size_t hs = ctx->header;
    size_t block_size = read_uint(head + hs, hs, ctx->big_endian);
    size_t last = read_uint(head + 2 * hs, hs, ctx->big_endian);
    size_t at = 0;
    for (size_t i = 0; i < nb; i++) {
        size_t size = read_uint(head + (3 + i) * hs, hs, ctx->big_endian);
        size_t want = i + 1 == nb && last != 0 ? last : block_size;
        if (!vtk_within(ctx->s, blocks.len, at, size, err)) return false;
        size_t cap = want < SIZE_MAX ? want + 1 : SIZE_MAX;
        size_t left = MAX_UNPACKED - ctx->unpacked;
        arena_reset(block);
        Str unpacked;
        Err e = {};
        if (!inflate_zlib(block, str_sub(blocks, at, at + size), MIN(cap, left), &unpacked, &e)) {
            if (e.kind != CODEC_TOO_BIG)
                return VTK_FAIL(ctx->s, err, 0, "block %zu does not decompress: %.*s", i + 1, STR_ARG(e.msg));
            if (cap > left) return too_much(ctx, err);
            unpacked.len = cap;
        }
        if (unpacked.len != want)
            return VTK_FAIL(ctx->s, err, 0, "block %zu decompresses to %zu bytes, need %zu", i + 1, unpacked.len, want);
        buf_add(out, unpacked.ptr, unpacked.len);
        ctx->unpacked += unpacked.len;
        at += size;
    }
    return true;
}

// A compressed array: a header (block count, block size, size of the last block, then each block's compressed size),
// then the blocks. A last block size of 0 means the last block is full.
static bool zlib_bytes(Ctx *ctx, Store store, size_t start, Str *out, Err *err) {
    size_t hs = ctx->header, nb = 0, head_len = 0, blocks_at;
    Str head;
    if (!store.base64) {
        if (!header_word(ctx, store.data, store.len, start, &nb, err) || !head_size(ctx, nb, &head_len, err))
            return false;
        if (!vtk_within(ctx->s, store.len, start, head_len, err)) return false;
        head = (Str){(const char *)store.data + start, head_len};
        blocks_at = start + head_len;
    } else {
        Str first;
        if (!b64_at(ctx, store, start, b64_len(3 * hs), &first, err)) return false;
        if (!header_word(ctx, bytes_of(first), first.len, 0, &nb, err) || !head_size(ctx, nb, &head_len, err))
            return false;
        if (!b64_at(ctx, store, start, b64_len(head_len), &head, err)) return false;
        if (head.len != head_len) return VTK_FAIL(ctx->s, err, 0, "the compression header is cut short");
        blocks_at = start + b64_len(head_len);
    }
    size_t total = 0;
    for (size_t i = 0; i < nb; i++) {
        size_t size = read_uint(bytes_of(head) + (3 + i) * hs, hs, ctx->big_endian);
        if (__builtin_add_overflow(total, size, &total))
            return VTK_FAIL(ctx->s, err, 0, "the block sizes are too large");
    }
    Str blocks;
    if (!store.base64) {
        if (!vtk_within(ctx->s, store.len, blocks_at, total, err)) return false;
        blocks = (Str){(const char *)store.data + blocks_at, total};
    } else {
        Str decoded;
        if (!b64_at(ctx, store, blocks_at, b64_len(total), &decoded, err)) return false;
        if (!vtk_within(ctx->s, decoded.len, 0, total, err)) return false;
        blocks = str_sub(decoded, 0, total);
    }
    Buf all = {};
    Arena *block = arena_new();
    bool ok = unpack_blocks(ctx, blocks, bytes_of(head), nb, &all, block, err);
    arena_free(block);
    if (!ok) {
        buf_free(&all);
        return false;
    }
    if (all.ptr) arena_defer(ctx->s, free, all.ptr);
    *out = buf_view(&all);
    return true;
}

// ---- arrays ---------------------------------------------------------------------------------------------------------

typedef struct XArray {
    Str name;
    size_t comps;
    double *values;
    size_t len;
} XArray;
typedef LIST(XArray) XArrayList;

static bool ascii_values(Ctx *ctx, Str text, XArray *out, Err *err) {
    const char *p = text.ptr, *end = p + text.len;
    size_t count = 0;
    bool in_word = false;
    for (const char *c = p; c < end; c++) {
        bool space = is_space(*c);
        count += !space && !in_word;
        in_word = !space;
    }
    out->values = NEW_N(ctx->data, double, count);
    out->len = count;
    for (size_t i = 0; i < count; i++) {
        while (is_space(*p)) p++;
        const char *from = p;
        while (p < end && !is_space(*p)) p++;
        if (!vtk_number(from, (size_t)(p - from), &out->values[i]))
            return VTK_FAIL(ctx->s, err, 0, "`%.*s` is not a number", (int)(p - from), from);
    }
    return true;
}

static bool binary_values(Ctx *ctx, Store store, size_t start, VtkNum num, XArray *out, Err *err) {
    Str bytes;
    if (!(ctx->zlib ? zlib_bytes(ctx, store, start, &bytes, err) : plain_bytes(ctx, store, start, &bytes, err)))
        return false;
    size_t size = vtk_num_size(num);
    if (bytes.len % size)
        return VTK_FAIL(ctx->s, err, 0, "%zu bytes are not a whole number of %zu-byte values", bytes.len, size);
    size_t count = bytes.len / size;
    if (count > MAX_VALUES - ctx->values) return too_much(ctx, err);
    ctx->values += count;
    out->values = NEW_N(ctx->data, double, count);
    out->len = count;
    vtk_decode(bytes.ptr, count, num, ctx->big_endian, out->values);
    return true;
}

// Puts "`name`: " in front of a failure.
static bool in_array(Ctx *ctx, Str name, const Err *e, Err *err) {
    return VTK_FAIL(ctx->s, err, 0, "`%.*s`: %.*s", STR_ARG(name), STR_ARG(e->msg));
}

static bool array_values(Ctx *ctx, const Node *node, VtkNum num, XArray *out, Err *err) {
    Str format = attr(node, "format");
    Str name = out->name;
    Err e = {};
    if (!format.ptr || str_eq(format, S("ascii")))
        return ascii_values(ctx, node->text, out, &e) || in_array(ctx, name, &e, err);
    if (str_eq(format, S("binary"))) {
        Str text = strip_space(ctx->s, node->text);
        Store store = {true, bytes_of(text), text.len};
        return binary_values(ctx, store, 0, num, out, &e) || in_array(ctx, name, &e, err);
    }
    if (str_eq(format, S("appended"))) {
        if (!ctx->has_appended)
            return VTK_FAIL(ctx->s, err, 0, "`%.*s` is appended, but the file has no AppendedData", STR_ARG(name));
        Str text = attr(node, "offset");
        uint64_t offset;
        if (!text.ptr || !str_to_u64(str_trim(text), &offset))
            return VTK_FAIL(ctx->s, err, 0, "`%.*s` has no valid offset", STR_ARG(name));
        return binary_values(ctx, ctx->appended, offset, num, out, &e) || in_array(ctx, name, &e, err);
    }
    return VTK_FAIL(ctx->s, err, 0, "`%.*s` has the format `%.*s`, which is not ascii, binary or appended",
                    STR_ARG(name), STR_ARG(format));
}

// Every numeric DataArray directly inside `node`, in order. Arrays without a name are array1, array2, ...
static bool read_arrays(Ctx *ctx, const Node *node, XArrayList *out, Err *err) {
    size_t unnamed = 0;
    for (const Node *c = node->first_child; c; c = c->next) {
        if (!str_eq(c->name, S("DataArray"))) continue;
        VtkNum num = vtk_num_xml(attr(c, "type"));
        if (num == VTK_NONE) continue;
        XArray array = {.name = attr(c, "Name"), .comps = 1};
        if (!array.name.ptr) array.name = str_fmt(ctx->s, "array%zu", ++unnamed);
        Str comps = attr(c, "NumberOfComponents");
        if (comps.ptr) {
            uint64_t n;
            if (!str_to_u64(str_trim(comps), &n) || n == 0)
                return VTK_FAIL(ctx->s, err, 0, "`%.*s` has a bad NumberOfComponents `%.*s`", STR_ARG(array.name),
                                STR_ARG(comps));
            array.comps = n;
        }
        if (!array_values(ctx, c, num, &array, err)) return false;
        if (array.len % array.comps)
            return VTK_FAIL(ctx->s, err, 0, "`%.*s` has %zu values, which is not a multiple of its %zu components",
                            STR_ARG(array.name), array.len, array.comps);
        list_push(ctx->s, out, array);
    }
    return true;
}

static const XArray *find_array(const XArrayList *arrays, const char *name) {
    Str wanted = str_from(name);
    list_for(const XArray, array, arrays) {
        if (str_eq(array->name, wanted)) return array;
    }
    return nullptr;
}

static const XArray *need(Ctx *ctx, const XArrayList *arrays, const char *element, const char *name, Err *err) {
    const XArray *found = find_array(arrays, name);
    if (!found) fail(ctx->s, err, 0, "%s has no `%s` array", element, name);
    return found;
}

static bool index_list(Ctx *ctx, const XArray *array, const char *what, size_t **out, Err *err) {
    size_t *list = NEW_N(ctx->s, size_t, array->len);
    for (size_t i = 0; i < array->len; i++)
        if (!vtk_index(ctx->s, array->values[i], what, &list[i], err)) return false;
    *out = list;
    return true;
}

// ---- pieces ---------------------------------------------------------------------------------------------------------

// One Piece, its cells numbered from its own points.
typedef struct Piece {
    XArray points;
    LIST(uint8_t) types;
    LIST(size_t) ends; // where cell i ends in `connectivity`
    U32List connectivity;
    LIST(Polyhedron) polyhedra; // `cell` is the index within the piece; the faces are in the caller's arena
    XArrayList point_data, cell_data;
} Piece;

static bool push_cell(Ctx *ctx, Piece *p, const size_t *ids, size_t count, uint8_t kind, Err *err) {
    for (size_t i = 0; i < count; i++) {
        uint32_t id;
        if (!vtk_point_id(ctx->s, ids[i], &id, err)) return false;
        list_push(ctx->s, &p->connectivity, id);
    }
    list_push(ctx->s, &p->types, kind);
    list_push(ctx->s, &p->ends, p->connectivity.len);
    return true;
}

static int by_value(const void *x, const void *y) {
    size_t a = *(const size_t *)x, b = *(const size_t *)y;
    return a < b ? -1 : a > b;
}

// One polyhedron's faces: a face count, then for each face its point count and its point ids. Every face point must be
// one of the cell's points.
static bool parse_faces(Ctx *ctx, Arena *a, const size_t *f, size_t len, const size_t *cell_ids, size_t cell_len,
                        U32Lists *out, Err *err) {
    if (len == 0) return VTK_FAIL(ctx->s, err, 0, "a polyhedron has no faces");
    size_t *sorted = NEW_N(ctx->s, size_t, cell_len);
    if (cell_len) {
        memcpy(sorted, cell_ids, cell_len * sizeof(size_t));
        qsort(sorted, cell_len, sizeof(size_t), by_value);
    }
    size_t at = 1;
    for (size_t k = 0; k < f[0]; k++) {
        if (at >= len) return VTK_FAIL(ctx->s, err, 0, "the faces of a polyhedron end early");
        size_t n = f[at], start = at + 1, end;
        if (!vtk_add(ctx->s, start, n, &end, err)) return false;
        if (end > len) return VTK_FAIL(ctx->s, err, 0, "the faces of a polyhedron end early");
        for (size_t i = start; i < end; i++)
            if (!cell_len || !bsearch(&f[i], sorted, cell_len, sizeof(size_t), by_value))
                return VTK_FAIL(ctx->s, err, 0, "a face uses point %zu, which is not one of the cell's points", f[i]);
        U32List face = {NEW_N(a, uint32_t, n), n, n};
        for (size_t i = 0; i < n; i++)
            if (!vtk_point_id(ctx->s, f[start + i], &face.items[i], err)) return false;
        list_push(a, out, face);
        at = end;
    }
    if (at != len) return VTK_FAIL(ctx->s, err, 0, "the faces take %zu entries, but the range has %zu", at, len);
    return true;
}

typedef struct Faces {
    const size_t *list; // null when the piece has no faces array
    size_t len, at;
    const XArray *ends;
} Faces;

static bool read_polyhedron(Ctx *ctx, Arena *a, Faces *faces, size_t i, const size_t *ids, size_t count, Piece *p,
                            Err *err) {
    if (!faces->list) return VTK_FAIL(ctx->s, err, 0, "a polyhedron cell has no faces array");
    if (!faces->ends) return VTK_FAIL(ctx->s, err, 0, "a polyhedron cell has no faceoffsets array");
    if (i >= faces->ends->len) return VTK_FAIL(ctx->s, err, 0, "the faceoffsets array is too short");
    size_t end;
    if (!vtk_index(ctx->s, faces->ends->values[i], "faceoffsets", &end, err)) return false;
    if (faces->at > end || end > faces->len)
        return VTK_FAIL(ctx->s, err, 0, "cell %zu: its faces end at %zu, but the faces array has %zu entries", i, end,
                        faces->len);
    Polyhedron poly = {};
    Err e = {};
    if (!parse_faces(ctx, a, faces->list + faces->at, end - faces->at, ids, count, &poly.faces, &e))
        return VTK_FAIL(ctx->s, err, 0, "cell %zu: %.*s", i, STR_ARG(e.msg));
    uint32_t cell;
    if (!vtk_point_id(ctx->s, i, &cell, err)) return false;
    poly.cell = cell;
    list_push(ctx->s, &p->polyhedra, poly);
    faces->at = end;
    return true;
}

// The cells of a .vtu piece: connectivity, offsets and types, with polyhedron faces where the file has them.
static bool grid_cells(Ctx *ctx, Arena *a, const Node *piece, Piece *p, Err *err) {
    const Node *cells = child(piece, "Cells");
    if (!cells) return VTK_FAIL(ctx->s, err, 0, "it has no Cells");
    XArrayList arrays = {};
    if (!read_arrays(ctx, cells, &arrays, err)) return false;
    const XArray *conn_array, *offset_array, *types;
    size_t *conn, *offsets;
    if (!(conn_array = need(ctx, &arrays, "Cells", "connectivity", err))) return false;
    if (!index_list(ctx, conn_array, "connectivity", &conn, err)) return false;
    if (!(offset_array = need(ctx, &arrays, "Cells", "offsets", err))) return false;
    if (!index_list(ctx, offset_array, "offsets", &offsets, err)) return false;
    if (!(types = need(ctx, &arrays, "Cells", "types", err))) return false;
    if (types->len != offset_array->len)
        return VTK_FAIL(ctx->s, err, 0, "Cells has %zu types but %zu offsets", types->len, offset_array->len);
    Faces faces = {.ends = find_array(&arrays, "faceoffsets")};
    const XArray *face_array = find_array(&arrays, "faces");
    if (face_array) {
        size_t *list;
        if (!index_list(ctx, face_array, "faces", &list, err)) return false;
        faces.list = list;
        faces.len = face_array->len;
    }
    size_t prev = 0;
    for (size_t i = 0; i < offset_array->len; i++) {
        size_t end = offsets[i];
        if (prev > end || end > conn_array->len)
            return VTK_FAIL(ctx->s, err, 0, "cell %zu uses connectivity %zu..%zu, but the connectivity has %zu entries",
                            i, prev, end, conn_array->len);
        uint8_t kind;
        if (!vtk_type_byte(ctx->s, types->values[i], &kind, err)) return false;
        if (kind == CELL_POLYHEDRON && !read_polyhedron(ctx, a, &faces, i, conn + prev, end - prev, p, err))
            return false;
        if (!push_cell(ctx, p, conn + prev, end - prev, kind, err)) return false;
        prev = end;
    }
    return true;
}

// The cells of a .vtp piece: vertices, lines, polygons, then strips.
static bool poly_cells(Ctx *ctx, const Node *piece, Piece *p, Err *err) {
    static const char *const sections[] = {"Verts", "Lines", "Polys", "Strips"};
    for (size_t s = 0; s < COUNT_OF(sections); s++) {
        const char *name = sections[s];
        const Node *node = child(piece, name);
        if (!node) continue;
        XArrayList arrays = {};
        if (!read_arrays(ctx, node, &arrays, err)) return false;
        if (arrays.len == 0) continue;
        const XArray *conn_array, *offset_array;
        size_t *conn, *offsets;
        if (!(conn_array = need(ctx, &arrays, name, "connectivity", err))) return false;
        if (!index_list(ctx, conn_array, name, &conn, err)) return false;
        if (!(offset_array = need(ctx, &arrays, name, "offsets", err))) return false;
        if (!index_list(ctx, offset_array, name, &offsets, err)) return false;
        size_t prev = 0;
        for (size_t i = 0; i < offset_array->len; i++) {
            size_t end = offsets[i];
            if (prev > end || end > conn_array->len)
                return VTK_FAIL(ctx->s, err, 0, "%s cell %zu ends at %zu, but its connectivity has %zu entries", name,
                                i, end, conn_array->len);
            uint8_t kind;
            if (!vtk_poly_type(ctx->s, (VtkPolyKind)s, end - prev, &kind, err)) return false;
            if (!push_cell(ctx, p, conn + prev, end - prev, kind, err)) return false;
            prev = end;
        }
    }
    return true;
}

// The arrays of a PointData or CellData element: one tuple for each of the `count` points or cells.
static bool data_arrays(Ctx *ctx, const Node *piece, const char *element, size_t count, XArrayList *out, Err *err) {
    const Node *node = child(piece, element);
    if (!node) return true;
    if (!read_arrays(ctx, node, out, err)) return false;
    list_for(const XArray, array, out) {
        size_t want;
        if (!vtk_mul(ctx->s, count, array->comps, &want, err)) return false;
        if (array->len != want)
            return VTK_FAIL(ctx->s, err, 0, "DataArray `%.*s` has %zu values, need %zu (%zu tuples of %zu components)",
                            STR_ARG(array->name), array->len, want, count, array->comps);
    }
    return true;
}

// `a` is the caller's arena. `keep` is where values that need no joining can go straight away.
static bool read_piece(Ctx *ctx, Arena *a, Arena *keep, const Node *piece, bool grid, Piece *p, Err *err) {
    const Node *points = child(piece, "Points");
    if (!points) return VTK_FAIL(ctx->s, err, 0, "it has no Points");
    XArrayList arrays = {};
    ctx->data = keep;
    if (!read_arrays(ctx, points, &arrays, err)) return false;
    ctx->data = ctx->s;
    if (arrays.len == 0) return VTK_FAIL(ctx->s, err, 0, "the Points element has no numeric array");
    p->points = arrays.items[0];
    if (p->points.comps != 3)
        return VTK_FAIL(ctx->s, err, 0, "the Points array has %zu components, need 3", p->points.comps);
    if (!(grid ? grid_cells(ctx, a, piece, p, err) : poly_cells(ctx, piece, p, err))) return false;
    ctx->data = keep;
    bool ok = data_arrays(ctx, piece, "PointData", p->points.len / 3, &p->point_data, err) &&
              data_arrays(ctx, piece, "CellData", p->types.len, &p->cell_data, err);
    ctx->data = ctx->s;
    return ok;
}

// ---- joining the pieces ---------------------------------------------------------------------------------------------

// One array across the pieces.
typedef struct Joined {
    Str name;
    size_t comps, len;
    LIST(XArray) chunks;
} Joined;
typedef LIST(Joined) JoinedList;

// Adds the arrays of piece `piece` (0-based) to those of the pieces before it. Every piece needs the same arrays.
static bool join_arrays(Ctx *ctx, JoinedList *all, const XArrayList *next, size_t piece, Err *err) {
    if (piece == 0) {
        list_for(const XArray, array, next) {
            Joined j = {array->name, array->comps, array->len, {}};
            list_push(ctx->s, &j.chunks, *array);
            list_push(ctx->s, all, j);
        }
        return true;
    }
    if (next->len != all->len)
        return VTK_FAIL(ctx->s, err, 0, "piece %zu has %zu data arrays, but piece 1 has %zu", piece + 1, next->len,
                        all->len);
    // Looked up by name; the index keeps a file with very many arrays from taking quadratic time.
    Index *names = index_new(ctx->s, all->len);
    for (size_t i = 0; i < all->len; i++) index_put(names, all->items[i].name, i);
    list_for(const XArray, array, next) {
        size_t at;
        if (!index_get(names, array->name, &at))
            return VTK_FAIL(ctx->s, err, 0, "piece %zu has no array `%.*s`", piece + 1, STR_ARG(array->name));
        Joined *target = &all->items[at];
        if (target->comps != array->comps)
            return VTK_FAIL(ctx->s, err, 0, "array `%.*s` has %zu components in piece %zu, but %zu in piece 1",
                            STR_ARG(array->name), array->comps, piece + 1, target->comps);
        target->len += array->len;
        list_push(ctx->s, &target->chunks, *array);
    }
    return true;
}

// The values of the chunks as one list in `a`. A single chunk was read into `a` already.
static double *join_values(Arena *a, const XArray *chunks, size_t count, size_t len) {
    if (count == 1) return chunks[0].values;
    double *out = NEW_N(a, double, len);
    size_t at = 0;
    for (size_t i = 0; i < count; i++) {
        if (chunks[i].len) memcpy(out + at, chunks[i].values, chunks[i].len * sizeof(double));
        at += chunks[i].len;
    }
    return out;
}

static ArrayList finish_arrays(Arena *a, const JoinedList *all) {
    ArrayList out = {};
    list_for(const Joined, j, all) {
        double *values = join_values(a, j->chunks.items, j->chunks.len, j->len);
        Array array = {str_dup(a, j->name), j->comps, {values, j->len, j->len}};
        list_push(a, &out, array);
    }
    return out;
}

static bool merge_pieces(Ctx *ctx, Arena *a, Piece *pieces, size_t count, Dataset *out, Err *err) {
    size_t points = 0, cells = 0, links = 0;
    for (size_t k = 0; k < count; k++) {
        points += pieces[k].points.len / 3;
        cells += pieces[k].types.len;
        links += pieces[k].connectivity.len;
    }
    Dataset d = {};
    d.cell_types.items = NEW_N(a, uint8_t, cells);
    d.cell_offsets.items = NEW_N(a, size_t, cells + 1);
    d.connectivity.items = NEW_N(a, uint32_t, links);
    d.cell_offsets.len = d.cell_offsets.cap = 1;
    XArray *chunks = NEW_N(ctx->s, XArray, count);
    JoinedList point_data = {}, cell_data = {};
    size_t point_base = 0;
    for (size_t k = 0; k < count; k++) {
        Piece *p = &pieces[k];
        size_t cell_base = d.cell_types.len, link_base = d.connectivity.len;
        list_for(const uint32_t, id, &p->connectivity) {
            uint32_t shifted;
            if (!vtk_point_id(ctx->s, point_base + *id, &shifted, err)) return false;
            d.connectivity.items[d.connectivity.len++] = shifted;
        }
        list_for(const size_t, end, &p->ends) { d.cell_offsets.items[d.cell_offsets.len++] = link_base + *end; }
        list_for(const uint8_t, type, &p->types) { d.cell_types.items[d.cell_types.len++] = *type; }
        chunks[k] = p->points;
        chunks[k].len -= p->points.len % 3;
        list_for(const Polyhedron, poly, &p->polyhedra) {
            list_for(const U32List, face, &poly->faces) {
                list_for(uint32_t, id, face) {
                    if (!vtk_point_id(ctx->s, point_base + *id, id, err)) return false;
                }
            }
            Polyhedron moved = *poly;
            if (!vtk_point_id(ctx->s, cell_base + poly->cell, &moved.cell, err)) return false;
            list_push(a, &d.polyhedra, moved);
        }
        if (!join_arrays(ctx, &point_data, &p->point_data, k, err)) return false;
        if (!join_arrays(ctx, &cell_data, &p->cell_data, k, err)) return false;
        point_base += p->points.len / 3;
    }
    d.cell_types.cap = d.cell_types.len;
    d.cell_offsets.cap = d.cell_offsets.len;
    d.connectivity.cap = d.connectivity.len;
    d.points.items = (P3 *)join_values(a, chunks, count, points * 3); // a P3 is three doubles
    d.points.len = d.points.cap = points;
    Step step = {0, finish_arrays(a, &point_data), finish_arrays(a, &cell_data)};
    list_push(a, &d.steps, step);
    *out = d;
    return true;
}

// ---- the file -------------------------------------------------------------------------------------------------------

// Cuts off the AppendedData section, because raw binary is not XML. The data starts after the first `_` past the tag.
static bool split_appended(Ctx *ctx, Str bytes, Str *xml, Err *err) {
    *xml = bytes;
    ptrdiff_t start = str_find(bytes, S("<AppendedData"));
    if (start < 0) return true;
    Str rest = str_from_pos(bytes, (size_t)start);
    ptrdiff_t tag_len = str_find_char(rest, '>');
    if (tag_len < 0) return VTK_FAIL(ctx->s, err, 0, "the AppendedData tag is not closed");
    bool base64 = str_has(str_sub(rest, 0, (size_t)tag_len), S("base64"));
    size_t tag_end = (size_t)(start + tag_len);
    ptrdiff_t marker_at = str_find_char(str_from_pos(bytes, tag_end + 1), '_');
    if (marker_at < 0) return VTK_FAIL(ctx->s, err, 0, "the AppendedData section has no `_` before its data");
    size_t marker = tag_end + 1 + (size_t)marker_at;
    Str close = S("</AppendedData>");
    size_t end = bytes.len;
    for (size_t at = bytes.len; at > marker + 1;) {
        const char *lt = memrchr(bytes.ptr + marker + 1, '<', at - marker - 1);
        if (!lt) break;
        at = (size_t)(lt - bytes.ptr);
        if (str_starts(str_from_pos(bytes, at), close)) {
            end = at;
            break;
        }
    }
    Str data = str_sub(bytes, marker + 1, end);
    if (base64) data = strip_space(ctx->s, data);
    ctx->has_appended = true;
    ctx->appended = (Store){base64, bytes_of(data), data.len};
    *xml = str_sub(bytes, 0, (size_t)start);
    return true;
}

static bool file_layout(Ctx *ctx, const Node *vtk, bool *grid, Err *err) {
    Str type = attr(vtk, "type");
    if (!type.ptr) return VTK_FAIL(ctx->s, err, 0, "the VTKFile element has no type");
    *grid = str_eq(type, S("UnstructuredGrid"));
    if (!*grid && !str_eq(type, S("PolyData")))
        return VTK_FAIL(ctx->s, err, 0,
                        "it is a VTK `%.*s` file, and only UnstructuredGrid (.vtu) and PolyData (.vtp) are read",
                        STR_ARG(type));
    Str order = attr(vtk, "byte_order");
    ctx->big_endian = str_eq(order, S("BigEndian"));
    if (order.ptr && !ctx->big_endian && !str_eq(order, S("LittleEndian")))
        return VTK_FAIL(ctx->s, err, 0, "byte_order `%.*s` is not LittleEndian or BigEndian", STR_ARG(order));
    Str header = attr(vtk, "header_type");
    ctx->header = str_eq(header, S("UInt64")) ? 8 : 4;
    if (header.ptr && ctx->header == 4 && !str_eq(header, S("UInt32")))
        return VTK_FAIL(ctx->s, err, 0, "header_type `%.*s` is not UInt32 or UInt64", STR_ARG(header));
    Str compressor = attr(vtk, "compressor");
    ctx->zlib = str_eq(compressor, S("vtkZLibDataCompressor"));
    if (compressor.ptr && !ctx->zlib)
        return VTK_FAIL(ctx->s, err, 0,
                        "it is compressed with %.*s, which is not supported; write it uncompressed or with zlib",
                        STR_ARG(compressor));
    return true;
}

static bool parse_file(Ctx *ctx, Arena *a, Str bytes, Dataset *out, Err *err) {
    Str xml;
    Node *doc = nullptr;
    bool grid = false;
    if (!split_appended(ctx, bytes, &xml, err) || !parse_tree(ctx->s, xml, &doc, err)) return false;
    const Node *vtk = child(doc, "VTKFile");
    if (!vtk) return VTK_FAIL(ctx->s, err, 0, "it has no VTKFile element");
    if (!file_layout(ctx, vtk, &grid, err)) return false;
    const char *grid_name = grid ? "UnstructuredGrid" : "PolyData";
    const Node *mesh = child(vtk, grid_name);
    if (!mesh) return VTK_FAIL(ctx->s, err, 0, "it has no %s element", grid_name);
    size_t count = 0;
    for (const Node *c = mesh->first_child; c; c = c->next) count += str_eq(c->name, S("Piece"));
    if (count == 0) return VTK_FAIL(ctx->s, err, 0, "it has no Piece");
    Piece *pieces = NEW_N(ctx->s, Piece, count);
    size_t k = 0;
    for (const Node *c = mesh->first_child; c; c = c->next) {
        if (!str_eq(c->name, S("Piece"))) continue;
        Err e = {};
        if (!read_piece(ctx, a, count == 1 ? a : ctx->s, c, grid, &pieces[k], &e))
            return VTK_FAIL(ctx->s, err, 0, "piece %zu: %.*s", k + 1, STR_ARG(e.msg));
        k++;
    }
    return merge_pieces(ctx, a, pieces, count, out, err);
}

bool read_vtk_xml(Arena *a, Str path, Dataset *out, Err *err) {
    Arena *scratch = arena_new();
    Str bytes;
    bool ok = vtk_read_file(scratch, a, path, &bytes, err);
    if (ok) {
        Ctx ctx = {.s = scratch, .data = scratch};
        Err e = {};
        ok = parse_file(&ctx, a, bytes, out, &e);
        if (!ok) vtk_bad_file(a, path, e.msg, err);
    }
    arena_free(scratch);
    return ok && dataset_validate(a, out, err);
}
