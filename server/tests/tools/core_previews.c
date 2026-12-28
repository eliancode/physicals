// preview_data: the pages of a stored file, kept for the last four files, also under several threads.
#include "test.h"
#include "tools/_core_kit.h"

#include <unistd.h>

static Str store(Kit *k, Str data) {
    BlobRef out;
    Err err = {};
    if (!blob_put(k->a, k->blobs, data, STR_NONE, STR_NONE, &out, &err)) die("%.*s", STR_ARG(err.msg));
    return out.sha256;
}

// Makes the stored file unreadable, so only the cache can still answer.
static void forget(Kit *k, Str sha256) {
    Str path;
    Err err = {};
    if (!blob_path(k->a, k->blobs, sha256, &path, &err)) die("%.*s", STR_ARG(err.msg));
    if (unlink(str_c(k->a, path)) != 0) die("cannot remove the blob");
}

static bool page_of(Kit *k, Arena *a, const char *kind, Str sha256, size_t page, Json *out) {
    Err err = {};
    return preview_page(&k->ctx, a, str_from(kind), sha256, page, out, &err);
}

static Str design(Kit *k, const char *name, size_t pad) {
    Buf b = {};
    buf_fmt(&b, "{\"format\":\"physical-design\",\"version\":1,\"name\":\"%s\",\"pad\":\"", name);
    for (size_t i = 0; i < pad; i++) buf_str(&b, S("é"));
    buf_str(&b, S("\"}"));
    return buf_take(&b, k->a);
}

TEST(a_design_is_recognised_by_its_format_and_version) {
    CHECK(is_design(S("{\"format\":\"physical-design\",\"version\":1}")));
    CHECK(is_design(S(" {\"a\":[{\"format\":2}],\"version\":1,\"format\":\"physical-design\"} \n")));
    static const char *const not_designs[] = {
        "",
        "{}",
        "[]",
        "\"physical-design\"",
        "{\"format\":\"physical-design\"}",
        "{\"version\":1}",
        "{\"format\":\"physical-design\",\"version\":2}",
        "{\"format\":\"physical-design\",\"version\":1.0}",
        "{\"format\":\"physical-design\",\"version\":\"1\"}",
        "{\"format\":\"other\",\"version\":1}",
        "{\"format\":\"physical-design\",\"version\":1} {}",
        "{\"format\":\"physical-design\",\"version\":1,}",
        "{\"format\":\"physical-design\",\"version\":1,\"format\":\"physical-design\"}",
        "{\"a\":{\"format\":\"physical-design\",\"version\":1}}",
    };
    for (size_t i = 0; i < COUNT_OF(not_designs); i++) {
        test_context = not_designs[i];
        CHECK(!is_design(str_from(not_designs[i])));
    }
}

TEST(a_long_design_is_cut_between_characters_and_joins_again) {
    Kit *k = kit_new();
    Str data = design(k, "long", 150000);
    Str sha256 = store(k, data);
    Buf joined = {};
    size_t pages = 0;
    for (size_t page = 0;; page++) {
        Json out;
        REQUIRE(page_of(k, k->a, "design", sha256, page, &out));
        buf_str(&joined, json_str(json_get(&out, "text")));
        pages++;
        if (json_is(json_get(&out, "next_page"), J_NULL)) break;
        REQUIRE(pages < 10);
    }
    CHECK(pages >= 3);
    CHECK(str_eq(buf_view(&joined), data));
    buf_free(&joined);
    Json out;
    Err err = {};
    CHECK(!preview_page(&k->ctx, k->a, S("design"), sha256, pages, &out, &err));
    CHECK(str_starts(err.msg, S("page ")));
    CHECK_INT(err.kind, TOOL_INVALID);
    CHECK(!preview_page(&k->ctx, k->a, S("design"), sha256, SIZE_MAX, &out, &err));
    kit_free(k);
}

TEST(the_last_four_files_are_kept) {
    Kit *k = kit_new();
    Str sha[6];
    Json out;
    for (int i = 0; i < 6; i++) sha[i] = store(k, design(k, str_c(k->a, str_fmt(k->a, "d%d", i)), 10));
    for (int i = 0; i < 4; i++) REQUIRE(page_of(k, k->a, "design", sha[i], 0, &out));
    for (int i = 0; i < 4; i++) forget(k, sha[i]);
    // All four are still served. Reading 0 last makes 1 the oldest.
    for (int i = 1; i < 4; i++) CHECK(page_of(k, k->a, "design", sha[i], 0, &out));
    CHECK(page_of(k, k->a, "design", sha[0], 0, &out));
    REQUIRE(page_of(k, k->a, "design", sha[4], 0, &out));
    CHECK(!page_of(k, k->a, "design", sha[1], 0, &out));
    CHECK(page_of(k, k->a, "design", sha[0], 0, &out));
    CHECK(page_of(k, k->a, "design", sha[2], 0, &out));
    // The same file read as another kind is another entry, and a failure takes no place.
    CHECK(!page_of(k, k->a, "simulation", sha[5], 0, &out));
    CHECK(page_of(k, k->a, "design", sha[3], 0, &out));
    CHECK(page_of(k, k->a, "design", sha[4], 0, &out));
    kit_free(k);
}

typedef struct Pager {
    Kit *k;
    const Str *sha;
    int offset, failures;
} Pager;

static void read_many(void *arg) {
    Pager *r = arg;
    for (int i = 0; i < 60; i++) {
        Arena *a = arena_new();
        Json out;
        // Every third file is missing, so waiting on a build that fails is exercised too.
        int which = (i * 7 + r->offset) % 9;
        bool ok = page_of(r->k, a, "design", r->sha[which], 0, &out);
        if (ok != (which % 3 != 0)) r->failures++;
        if (ok && !str_has(json_str(json_get(&out, "text")), str_fmt(a, "\"t%d\"", which))) r->failures++;
        arena_free(a);
    }
}

TEST(several_threads_page_at_once) {
    Kit *k = kit_new();
    Str sha[9];
    for (int i = 0; i < 9; i++) sha[i] = store(k, design(k, str_c(k->a, str_fmt(k->a, "t%d", i)), 2000));
    for (int i = 0; i < 9; i += 3) forget(k, sha[i]);
    Pager readers[8];
    Thread *threads[8];
    for (int i = 0; i < 8; i++) {
        readers[i] = (Pager){.k = k, .sha = sha, .offset = i / 2};
        threads[i] = thread_start("reader", read_many, &readers[i]);
    }
    for (int i = 0; i < 8; i++) {
        thread_join(threads[i]);
        CHECK_INT(readers[i].failures, 0);
    }
    kit_free(k);
}

// Stored files come from anywhere: cut off or changed, every kind answers or refuses.
TEST(broken_files_are_refused_or_read) {
    Kit *k = kit_new();
    static const char *const kinds[] = {"design", "model", "gcode", "simulation"};
    const Str samples[] = {
        design(k, "x", 3),
        S("solid p\n facet normal 0 0 1\n  outer loop\n   vertex 0 0 0\n   vertex 10 0 0\n   vertex 0 10 5\n"
          "  endloop\n endfacet\nendsolid p\n"),
        S("G28\n;LAYER_CHANGE\nG1 Z0.2 F1200\nG1 X10 Y0 E0.4\nG2 X0 Y10 I-10 J0 E1\n"),
    };
    static const char marks[] = "{}\":,-9e. \n\0\xff";
    for (size_t s = 0; s < COUNT_OF(samples); s++)
        for (size_t at = 0; at < samples[s].len; at++) {
            Arena *a = arena_new();
            Str changed = str_dup(a, samples[s]);
            ((char *)changed.ptr)[at] = marks[at % (sizeof marks - 1)];
            const Str both[] = {str_sub(samples[s], 0, at), changed};
            for (size_t v = 0; v < 2; v++) {
                Str sha256 = store(k, both[v]);
                for (size_t kind = 0; kind < COUNT_OF(kinds); kind++) {
                    Json out;
                    Err err = {};
                    bool ok = preview_page(&k->ctx, a, str_from(kinds[kind]), sha256, 0, &out, &err);
                    CHECK(ok ? out.type == J_OBJ : err.msg.len > 0);
                }
            }
            arena_free(a);
        }
    kit_free(k);
}

TEST_MAIN
