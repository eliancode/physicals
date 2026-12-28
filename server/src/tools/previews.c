// `preview_data`: the pages of a design, model, G-code or simulation result that the viewer app (apps/viewer.html)
// draws. Only the app calls it (`_meta.ui.visibility = ["app"]`): it asks its host to call this tool, one page at a
// time. The host refuses once the thread that made the view has stopped, so the app then fetches the same pages from
// `GET /viewer/data` (mcp.c).
//
// A file is read once into all its pages and the last few files are kept, so paging through a large G-code does not
// read it again for each page. The cache is this component's only global state: `cache` below, guarded by
// `cache_mutex`.
#include "gcode/gcode.h"
#include "tools/internal.h"

enum { CACHE_FILES = 4 };
// A page of a design in bytes; the MCP result limit is about 200 KB, and its quotes are escaped once more.
enum { DESIGN_PAGE_BYTES = 120000 };

typedef struct Entry {
    struct Entry *next;
    Arena *arena; // holds the entry, its key and its pages
    Str key;
    StrList pages; // compact JSON, one per page
    bool building; // one thread is reading the file; the others wait for it
} Entry;

static Mutex cache_mutex = MUTEX_INIT;
static Cond cache_built = PTHREAD_COND_INITIALIZER; // only waited on without a time limit
static Entry *cache;                                // most recently used first

// Whether a stored file is the design card's data, as the CAD worker writes it: an object with `format` and `version`.
// The rest, which can be large, is only skipped over.
bool is_design(Str data) {
    Arena *a = arena_new();
    JsonParser p;
    jp_init(&p, a, data);
    bool format = false, version = false, first = true, more = false;
    bool ok = jp_peek(&p) == '{' && jp_enter(&p);
    while (ok) {
        ok = jp_map_next(&p, &first, &more);
        if (!ok || !more) break;
        Str key, text;
        Json number;
        ok = jp_string(&p, &key) && jp_colon(&p);
        if (!ok) break;
        if (str_eq(key, S("format"))) {
            ok = !format && jp_peek(&p) == '"' && jp_string(&p, &text) && str_eq(text, S("physical-design"));
            format = true;
        } else if (str_eq(key, S("version"))) {
            ok = !version && jp_value(&p, &number) && number.type == J_INT && number.i == 1;
            version = true;
        } else {
            ok = jp_ignore(&p);
        }
    }
    ok = ok && jp_end_map(&p) && jp_peek(&p) < 0 && format && version;
    jp_free(&p);
    arena_free(a);
    return ok;
}

// A design is one JSON document, cut into pieces of text that the app joins again.
static bool design_pages(Arena *a, Str data, StrList *out, Err *err) {
    if (!is_design(data)) return fail(a, err, TOOL_INVALID, "the stored file is not a design");
    StrList pieces = {};
    for (Str rest = data; rest.len;) {
        size_t cut = rest.len <= DESIGN_PAGE_BYTES ? rest.len : utf8_floor(rest, DESIGN_PAGE_BYTES);
        list_push(a, &pieces, str_sub(rest, 0, cut));
        rest = str_from_pos(rest, cut);
    }
    for (size_t n = 0; n < pieces.len; n++) {
        Buf page = {};
        JsonWriter w = jw_text(&page);
        jw_obj(&w);
        jw_key(&w, S("kind"));
        jw_str(&w, S("design"));
        jw_key(&w, S("page"));
        jw_u64(&w, n);
        jw_key(&w, S("next_page"));
        if (n + 1 < pieces.len)
            jw_u64(&w, n + 1);
        else
            jw_null(&w);
        jw_key(&w, S("page_count"));
        jw_u64(&w, pieces.len);
        jw_key(&w, S("text"));
        jw_str(&w, pieces.items[n]);
        jw_obj_end(&w);
        list_push(a, out, buf_take(&page, a));
    }
    return true;
}

// Every page of the stored file, in `a`.
static bool build_pages(Arena *a, BlobStore *blobs, Str kind, Str sha256, StrList *out, Err *err) {
    Str data;
    Err cause = {};
    if (!blob_get(a, blobs, sha256, &data, &cause))
        return fail(a, err, TOOL_INVALID, "No stored file with sha256 `%.*s`: %.*s", STR_ARG(sha256),
                    STR_ARG(cause.msg));
    if (str_eq(kind, S("gcode"))) {
        PageList pages = {};
        gcode_pages(a, utf8_lossy(a, data), &pages);
        list_for(const Str, page, &pages) list_push(a, out, *page);
        return true;
    }
    if (str_eq(kind, S("design"))) return design_pages(a, data, out, err);
    if (str_eq(kind, S("simulation"))) {
        SimResult result = {};
        Json any;
        if (!simres_read(a, data, &result, &cause)) {
            // What is not JSON at all is reported by where it stops being JSON, as serde did.
            Str text = str_trim(data);
            Err syntax = {};
            if (!str_starts(text, S("{")) && !str_starts(text, S("[")) && !json_parse(a, data, &any, &syntax))
                cause = syntax;
            return fail(a, err, TOOL_INVALID, "the stored file is not a simulation result: %.*s", STR_ARG(cause.msg));
        }
        simres_pages(a, &result, out);
        return true;
    }
    PageList pages = {};
    if (!stl_pages(a, data, &pages, &cause)) return fail(a, err, TOOL_INVALID, "%.*s", STR_ARG(cause.msg));
    list_for(const Str, page, &pages) list_push(a, out, *page);
    return true;
}

// The link that points at the entry with this key, or null. Callers hold the mutex.
static Entry **find(Str key) {
    for (Entry **link = &cache; *link; link = &(*link)->next)
        if (str_eq((*link)->key, key)) return link;
    return nullptr;
}

static void to_front(Entry **link) {
    Entry *e = *link;
    *link = e->next;
    e->next = cache;
    cache = e;
}

// Keeps the most recent CACHE_FILES that are ready. Callers hold the mutex.
static void evict(void) {
    int ready = 0;
    for (Entry **link = &cache; *link;) {
        Entry *e = *link;
        if (!e->building && ++ready > CACHE_FILES) {
            *link = e->next;
            arena_free(e->arena);
        } else {
            link = &e->next;
        }
    }
}

// Copies page `page` of a ready entry into `a`, or says how many there are. Callers hold the mutex.
static bool copy_page(Arena *a, const Entry *e, size_t page, Str *out, Err *err) {
    if (page >= e->pages.len)
        return fail(a, err, TOOL_INVALID, "page %zu does not exist (there are %zu)", page, e->pages.len);
    *out = str_dup(a, e->pages.items[page]);
    return true;
}

// Fills a new entry: reads the file into a scratch arena and keeps only the pages.
static bool fill(Arena *a, Entry *e, BlobStore *blobs, Str kind, Str sha256, Err *err) {
    Arena *scratch = arena_new();
    StrList pages = {};
    Err cause = {};
    bool ok = build_pages(scratch, blobs, kind, sha256, &pages, &cause);
    if (ok)
        list_for(const Str, page, &pages) list_push(e->arena, &e->pages, str_dup(e->arena, *page));
    else
        fail(a, err, cause.kind, "%.*s", STR_ARG(cause.msg));
    arena_free(scratch);
    return ok;
}

bool preview_page(const ToolContext *ctx, Arena *a, Str kind, Str sha256, size_t page, Json *out, Err *err) {
    BlobStore *blobs = ctx->deps->blobs;
    // The store is part of the key so that two servers in one process (tests) do not share files.
    Str key = str_fmt(a, "%p:%.*s:%.*s", (void *)blobs, STR_ARG(kind), STR_ARG(sha256));
    Str text = {};
    bool ok;

    lock(&cache_mutex);
    Entry **link;
    for (;;) {
        link = find(key);
        if (!link || !(*link)->building) break;
        pthread_cond_wait(&cache_built, &cache_mutex);
    }
    if (link) {
        to_front(link);
        ok = copy_page(a, cache, page, &text, err);
        unlock(&cache_mutex);
    } else {
        Arena *own = arena_new();
        Entry *e = NEW(own, Entry);
        e->arena = own;
        e->key = str_dup(own, key);
        e->building = true;
        e->next = cache;
        cache = e;
        unlock(&cache_mutex);

        ok = fill(a, e, blobs, kind, sha256, err);

        lock(&cache_mutex);
        if (ok) {
            e->building = false;
            to_front(find(key));
            ok = copy_page(a, e, page, &text, err);
            evict();
        } else {
            // Whoever waited for it reads the file again and gets the same answer.
            link = find(key);
            *link = e->next;
            arena_free(own);
        }
        pthread_cond_broadcast(&cache_built);
        unlock(&cache_mutex);
    }
    if (!ok) return false;
    Err cause = {};
    if (!json_parse(a, text, out, &cause)) return fail(a, err, TOOL_FAILED, "page %zu could not be read", page);
    return true;
}

// ---- the tool
// --------------------------------------------------------------------------------------------------------

typedef struct PreviewInput {
    Str kind, sha256;
    size_t page;
} PreviewInput;

static const Field preview_fields[] = {
    FIELD(PreviewInput, kind, T_STR),
    FIELD(PreviewInput, sha256, T_STR),
    FIELD_F(PreviewInput, page, T_USIZE, F_DEFAULT),
    FIELDS_END,
};
static const Type T_PREVIEW_INPUT = TYPE_STRUCT(PreviewInput, preview_fields);

static bool preview_data(const ToolContext *ctx, Arena *a, const Json *input, Json *out, Err *err) {
    PreviewInput in = {};
    if (!tool_input(a, "preview_data", &T_PREVIEW_INPUT, input, &in, err)) return false;
    return preview_page(ctx, a, in.kind, in.sha256, in.page, out, err);
}

void add_preview_tools(ToolRegistry *r, const ToolDeps *d) {
    Tool tool = {
        .name = "preview_data",
        .capability = CAP_READ_WORKSPACE,
        .description =
            "Used by the 3D viewer app, not by agents: one page of a stored model (`kind: model`, an STL), "
            "design (`kind: design`), sliced print (`kind: gcode`) or simulation result (`kind: simulation`) "
            "for drawing. Pages start at 0; follow `next_page` until it is null.",
        .input_schema = "{\"type\":\"object\",\"properties\":{"
                        "\"kind\":{\"type\":\"string\",\"enum\":[\"model\",\"design\",\"gcode\",\"simulation\"]},"
                        "\"sha256\":{\"type\":\"string\",\"description\":\"The stored file's sha256.\"},"
                        "\"page\":{\"type\":\"integer\",\"minimum\":0,\"description\":\"Page number, from 0.\"}},"
                        "\"required\":[\"kind\",\"sha256\"],\"additionalProperties\":false}",
        .annotations = READ_ONLY,
        .meta = "{\"ui\":{\"resourceUri\":\"" VIEWER_URI "\",\"visibility\":[\"app\"]}}",
        .call = preview_data,
    };
    Err err = {};
    if (!tools_add(r, &tool, &err)) die("%.*s", STR_ARG(err.msg));
}
