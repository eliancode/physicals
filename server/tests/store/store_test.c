// The event log and the blob store against the goldens of tests/golden/store, which the Rust server wrote.
#include <sqlite3.h>
#include <sys/stat.h>
#include <unistd.h>

#include "base/hash.h"
#include "store/store.h"
#include "test.h"

static Str field(const Json *v, const char *key) { return json_str(json_get(v, key)); }

static int64_t number(const Json *v, const char *key) {
    int64_t n = 0;
    if (!json_i64(json_get(v, key), &n)) die("golden: no number %s", key);
    return n;
}

// Opening writes -wal and -shm files beside a database, so every test works on a copy.
static Str copy_of(Arena *a, Str tmp, const char *name) {
    static int copies;
    Str data = golden_read(a, str_c(a, str_fmt(a, "store/%s", name)));
    Str to = path_join(a, tmp, str_fmt(a, "%d-%s", copies++, name));
    Err err = {};
    if (!file_write(a, to, data, 0600, &err)) die("copy: %.*s", STR_ARG(err.msg));
    return to;
}

static EventStore *open_log(Arena *a, Str path) {
    Err err = {};
    EventStore *s = events_open(a, path, &err);
    if (!s) die("open: %.*s", STR_ARG(err.msg));
    return s;
}

static void drop_temp(Arena *a, Str tmp) {
    Err err = {};
    if (!remove_tree(a, tmp, &err)) CHECK_FAILED("%.*s", STR_ARG(err.msg));
}

static Str event_json(Arena *a, const StoredEvent *e) {
    Buf b = {};
    JsonWriter w = jw_text(&b);
    if (!stored_event_write(&w, e)) return STR_NONE;
    return buf_take(&b, a);
}

static void check_row(Arena *a, const StoredEvent *e, const Json *want) {
    CHECK_INT(e->seq, number(want, "seq"));
    CHECK_INT(e->ts, number(want, "ts"));
    CHECK_STR(stream_key(a, e->stream), field(want, "stream"));
    CHECK_STR(event_type_name(&e->event), field(want, "type_name"));
    int64_t unknown_v = 0;
    bool unknown = json_i64(json_get(want, "unknown_v"), &unknown_v);
    CHECK_INT(e->event.type == EVENT_UNKNOWN, unknown);
    if (unknown && e->event.type == EVENT_UNKNOWN) CHECK_INT(e->event.unknown.v, unknown_v);
    CHECK_STR(event_stored_text(a, &e->event), field(want, "body"));
    CHECK_STR(event_json(a, e), field(want, "json"));
}

typedef struct Columns {
    int64_t seq, ts, v;
    Str stream, type, data;
} Columns;
typedef LIST(Columns) ColumnList;

static Str column(Arena *a, sqlite3_stmt *stmt, int i) {
    return str_dup(a, (Str){(const char *)sqlite3_column_text(stmt, i), (size_t)sqlite3_column_bytes(stmt, i)});
}

// The rows as they are in the file, read past the store.
static ColumnList columns_of(Arena *a, Str path) {
    ColumnList rows = {};
    sqlite3 *db = nullptr;
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_open(str_c(a, path), &db) != SQLITE_OK ||
        sqlite3_prepare_v2(db, "SELECT seq, ts, stream, type, v, data FROM events ORDER BY seq", -1, &stmt, nullptr) !=
            SQLITE_OK)
        die("%s", sqlite3_errmsg(db));
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        Columns c = {sqlite3_column_int64(stmt, 0),
                     sqlite3_column_int64(stmt, 1),
                     sqlite3_column_int64(stmt, 4),
                     column(a, stmt, 2),
                     column(a, stmt, 3),
                     column(a, stmt, 5)};
        list_push(a, &rows, c);
    }
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    return rows;
}

static void run_sql(Arena *a, Str path, const char *sql) {
    sqlite3 *db = nullptr;
    char *message = nullptr;
    if (sqlite3_open(str_c(a, path), &db) != SQLITE_OK ||
        sqlite3_exec(db, sql, nullptr, nullptr, &message) != SQLITE_OK)
        die("%s: %s", sql, message);
    sqlite3_close(db);
}

TEST(events_read_jsonl) {
    Arena *a = arena_new();
    Str tmp = temp_dir(a, "store");
    EventStore *s = open_log(a, copy_of(a, tmp, "events.sqlite"));
    StoredEventList events = {};
    Err err = {};
    REQUIRE(events_read_all(a, s, 0, UINT64_MAX, &events, &err));
    events_close(s); // what was read must not depend on the store
    size_t i = 0;
    Json line;
    for (Str rest = golden_read(a, "store/events_read.jsonl"); golden_line(a, &rest, &line); i++) {
        test_context = str_c(a, str_fmt(a, "events_read row %zu", i));
        REQUIRE(i < events.len);
        check_row(a, &events.items[i], &line);
    }
    CHECK_INT(i, 420);
    CHECK_INT(events.len, 420);
    drop_temp(a, tmp);
    arena_free(a);
}

// Appends what was read to an empty log, batch by batch: the columns must be those Rust wrote.
TEST(events_raw_jsonl) {
    Arena *a = arena_new();
    Str tmp = temp_dir(a, "store");
    EventStore *from = open_log(a, copy_of(a, tmp, "events.sqlite"));
    StoredEventList events = {};
    Err err = {};
    REQUIRE(events_read_all(a, from, 0, UINT64_MAX, &events, &err));
    events_close(from);

    Str path = path_join(a, tmp, S("new.sqlite"));
    EventStore *s = open_log(a, path);
    for (size_t i = 0, n; i < events.len; i += n) {
        for (n = 1; i + n < events.len && events.items[i + n].ts == events.items[i].ts; n++) {}
        Event *batch = NEW_N(a, Event, n);
        for (size_t k = 0; k < n; k++) batch[k] = events.items[i + k].event;
        clock_set_for_test(true, events.items[i].ts);
        StoredEventList out = {};
        REQUIRE(events_append(a, s, events.items[i].stream, batch, n, &out, &err));
        CHECK_INT(out.len, n);
        CHECK_INT(out.items[0].seq, events.items[i].seq);
    }
    clock_set_for_test(false, 0);
    events_close(s);

    ColumnList rows = columns_of(a, path);
    size_t i = 0;
    Json line;
    for (Str rest = golden_read(a, "store/events_raw.jsonl"); golden_line(a, &rest, &line); i++) {
        test_context = str_c(a, str_fmt(a, "events_raw row %zu", i));
        REQUIRE(i < rows.len);
        const Columns *c = &rows.items[i];
        CHECK_INT(c->seq, number(&line, "seq"));
        CHECK_INT(c->ts, number(&line, "ts"));
        CHECK_INT(c->v, number(&line, "v"));
        CHECK_STR(c->stream, field(&line, "stream"));
        CHECK_STR(c->type, field(&line, "type"));
        CHECK_STR(c->data, field(&line, "data"));
    }
    CHECK_INT(i, 420);
    CHECK_INT(rows.len, 420);
    drop_temp(a, tmp);
    arena_free(a);
}

TEST(queries_jsonl) {
    Arena *a = arena_new();
    Str tmp = temp_dir(a, "store");
    EventStore *s = open_log(a, copy_of(a, tmp, "events.sqlite"));
    int lines = 0;
    Json line;
    for (Str rest = golden_read(a, "store/queries.jsonl"); golden_line(a, &rest, &line); lines++) {
        test_context = str_c(a, json_text(a, &line));
        Str fn = field(&line, "fn");
        StoredEventList got = {};
        Err err = {};
        if (str_eq(fn, S("read_all"))) {
            uint64_t limit = 0;
            REQUIRE(str_to_u64(field(&line, "limit"), &limit));
            REQUIRE(events_read_all(a, s, number(&line, "after"), limit, &got, &err));
            CHECK_INT(got.len, number(&line, "count"));
            if (got.len) {
                CHECK_INT(got.items[0].seq, number(&line, "first"));
                CHECK_INT(got.items[got.len - 1].seq, number(&line, "last"));
                CHECK_INT(got.items[got.len - 1].seq - got.items[0].seq + 1, got.len);
            }
        } else if (str_eq(fn, S("read_stream"))) {
            StreamId stream;
            REQUIRE(stream_from_key(field(&line, "stream"), &stream));
            REQUIRE(events_read_stream(a, s, stream, number(&line, "after"), &got, &err));
            const Json *seqs = json_get(&line, "seqs");
            REQUIRE(got.len == json_len(seqs));
            for (size_t i = 0; i < got.len; i++) {
                int64_t want = 0;
                CHECK(json_i64(json_at(seqs, i), &want));
                CHECK_INT(got.items[i].seq, want);
            }
        } else {
            int64_t head = -1;
            REQUIRE(events_head(a, s, &head, &err));
            CHECK_INT(head, number(&line, "result"));
        }
    }
    CHECK_INT(lines, 99);
    events_close(s);
    drop_temp(a, tmp);
    arena_free(a);
}

TEST(odd_read_jsonl) {
    Arena *a = arena_new();
    Str tmp = temp_dir(a, "store");
    Str path = copy_of(a, tmp, "odd.sqlite");
    EventStore *s = open_log(a, path);
    StoredEventList all = {};
    Err err = {};
    REQUIRE(events_read_all(a, s, 0, 100, &all, &err));
    size_t row = 0, unknown = 0;
    int lines = 0;
    Json line;
    for (Str rest = golden_read(a, "store/odd_read.jsonl"); golden_line(a, &rest, &line); lines++) {
        test_context = str_c(a, json_text(a, &line));
        Str fn = field(&line, "fn");
        if (str_eq(fn, S("row"))) {
            REQUIRE(row < all.len);
            check_row(a, &all.items[row++], json_get(&line, "row"));
        } else if (str_eq(fn, S("read_all"))) {
            StoredEventList got = {};
            REQUIRE(events_read_all(a, s, number(&line, "after"), (uint64_t)number(&line, "limit"), &got, &err));
            const Json *seqs = json_get(&line, "seqs");
            REQUIRE(got.len == json_len(seqs));
            for (size_t i = 0; i < got.len; i++) {
                int64_t want = 0;
                CHECK(json_i64(json_at(seqs, i), &want));
                CHECK_INT(got.items[i].seq, want);
            }
        } else if (str_eq(fn, S("head_seq"))) {
            int64_t head = -1;
            REQUIRE(events_head(a, s, &head, &err));
            CHECK_INT(head, number(&line, "result"));
        } else if (str_eq(fn, S("reappend"))) {
            while (unknown < all.len && all.items[unknown].event.type != EVENT_UNKNOWN) unknown++;
            REQUIRE(unknown < all.len);
            StoredEventList out = {};
            StreamId server = {STREAM_SERVER, STR_NONE};
            REQUIRE(events_append(a, s, server, &all.items[unknown++].event, 1, &out, &err));
            ColumnList rows = columns_of(a, path);
            const Columns *last = &rows.items[rows.len - 1];
            CHECK_STR(last->type, field(&line, "type"));
            CHECK_INT(last->v, number(&line, "v"));
            CHECK_STR(last->data, field(&line, "data"));
        } else if (str_eq(fn, S("append_empty_type_name"))) {
            Event empty = {.type = EVENT_UNKNOWN, .unknown = {S(""), 1, json_obj()}};
            CHECK(!events_append(a, s, (StreamId){STREAM_SERVER, STR_NONE}, &empty, 1, nullptr, &err));
            CHECK_STR(err.msg, field(&line, "error"));
        } else {
            CHECK_FAILED("unknown line");
        }
    }
    CHECK_INT(row, all.len);
    CHECK_INT(lines, 38);
    events_close(s);
    drop_temp(a, tmp);
    arena_free(a);
}

TEST(open_and_read_errors_jsonl) {
    Arena *a = arena_new();
    Str tmp = temp_dir(a, "store");
    int lines = 0;
    Json line;
    for (Str rest = golden_read(a, "store/open_and_read_errors.jsonl"); golden_line(a, &rest, &line); lines++) {
        Str db = field(&line, "db");
        test_context = str_c(a, db);
        Err err = {};
        EventStore *s = events_open(a, copy_of(a, tmp, str_c(a, db)), &err);
        if (json_get(&line, "open_error")) {
            CHECK(!s);
            CHECK_STR(err.msg, field(&line, "open_error"));
            events_close(s);
            continue;
        }
        REQUIRE(s);
        StoredEventList got = {};
        CHECK(!events_read_all(a, s, 0, 100, &got, &err));
        CHECK_INT(err.kind, STORE_OTHER);
        CHECK_STR(err.msg, json_str(json_path(&line, "read_all_0_100.error")));
        REQUIRE(events_read_all(a, s, 0, 1, &got, &err));
        CHECK_INT(got.len, json_len(json_path(&line, "read_all_0_1.seqs")));
        CHECK_INT(got.items[0].seq, 1);
        int64_t head = 0;
        REQUIRE(events_head(a, s, &head, &err));
        CHECK_INT(head, number(&line, "head_seq"));
        events_close(s);
    }
    CHECK_INT(lines, 7);
    drop_temp(a, tmp);
    arena_free(a);
}

TEST(schema_json) {
    Arena *a = arena_new();
    Str tmp = temp_dir(a, "store");
    Str path = path_join(a, tmp, S("e.sqlite"));
    events_close(open_log(a, path));
    Json want;
    Err err = {};
    REQUIRE(json_parse(a, golden_read(a, "store/schema.json"), &want, &err));
    sqlite3 *db = nullptr;
    REQUIRE(sqlite3_open(str_c(a, path), &db) == SQLITE_OK);
    sqlite3_stmt *stmt = nullptr;
    const char *const pragmas[] = {"user_version", "journal_mode", "page_size"};
    for (size_t i = 0; i < 3; i++) {
        REQUIRE(sqlite3_prepare_v2(db, str_c(a, str_fmt(a, "PRAGMA %s", pragmas[i])), -1, &stmt, nullptr) == SQLITE_OK);
        REQUIRE(sqlite3_step(stmt) == SQLITE_ROW);
        const Json *value = json_get(&want, pragmas[i]);
        CHECK_STR(column(a, stmt, 0), json_is(value, J_STR) ? json_str(value) : json_text(a, value));
        sqlite3_finalize(stmt);
    }
    const Json *objects = json_get(&want, "objects");
    REQUIRE(sqlite3_prepare_v2(db, "SELECT type, name, sql FROM sqlite_master ORDER BY rowid", -1, &stmt, nullptr) ==
            SQLITE_OK);
    size_t n = 0;
    for (; sqlite3_step(stmt) == SQLITE_ROW; n++) {
        REQUIRE(n < json_len(objects));
        CHECK_STR(column(a, stmt, 0), field(json_at(objects, n), "type"));
        CHECK_STR(column(a, stmt, 1), field(json_at(objects, n), "name"));
        CHECK_STR(column(a, stmt, 2), field(json_at(objects, n), "sql"));
    }
    sqlite3_finalize(stmt);
    CHECK_INT(n, json_len(objects));
    REQUIRE(sqlite3_exec(db,
                         "INSERT INTO events (ts, stream, type, v, data) VALUES (1,'server','x',1,'{}'),"
                         "(1,'server','x',1,'{}')",
                         nullptr, nullptr, nullptr) == SQLITE_OK);
    const Json *attempts = json_get(&want, "append_only");
    for (size_t i = 0; i < json_len(attempts); i++) {
        CHECK(sqlite3_exec(db, str_c(a, field(json_at(attempts, i), "sql")), nullptr, nullptr, nullptr) != SQLITE_OK);
        CHECK_STR(str_from(sqlite3_errmsg(db)), field(json_at(attempts, i), "error"));
    }
    CHECK_INT(json_len(attempts), 4);
    sqlite3_close(db);
    drop_temp(a, tmp);
    arena_free(a);
}

// ---- blobs ----------------------------------------------------------------------------------------------------------
static Str in_data(Arena *a, Str text, Str data) { return str_replace(a, text, S("<DATA>"), data); }

static void check_tree(Arena *a, Str blobs, const Json *want) {
    for (size_t i = 0; i < json_len(want); i++) {
        const Json *entry = json_at(want, i);
        struct stat st;
        Str path = path_join(a, blobs, field(entry, "path"));
        REQUIRE(stat(str_c(a, path), &st) == 0);
        CHECK_INT(S_ISDIR(st.st_mode), json_bool(json_get(entry, "dir"), false));
        unsigned mode = 0;
        for (Str left = field(entry, "mode"); left.len; left = str_from_pos(left, 1))
            mode = mode * 8 + (unsigned)(left.ptr[0] - '0');
        CHECK_MODE(st.st_mode, mode);
        if (json_get(entry, "size")) CHECK_INT(st.st_size, number(entry, "size"));
    }
}

static size_t count_entries(Arena *a, Str dir) {
    StrList names = {};
    Err err = {};
    if (!list_dir(a, dir, &names, &err)) return 0;
    size_t n = names.len;
    list_for(Str, name, &names) n += count_entries(a, path_join(a, dir, *name));
    return n;
}

TEST(blobs_json) {
    Arena *a = arena_new();
    umask(022); // the folder modes in the golden depend on it
    Str data = path_join(a, temp_dir(a, "blobs"), S("data"));
    Str blobs = path_join(a, data, S("blobs"));
    Json want;
    Err err = {};
    REQUIRE(json_parse(a, golden_read(a, "store/blobs.json"), &want, &err));
    BlobStore *b = blobs_open(a, blobs, &err);
    REQUIRE(b);
    check_tree(a, blobs, json_get(&want, "blob_dir_after_open"));
    CHECK_INT(count_entries(a, blobs), json_len(json_get(&want, "blob_dir_after_open")));

    const Json *puts = json_get(&want, "puts");
    for (size_t i = 0; i < json_len(puts); i++) {
        const Json *put = json_at(puts, i);
        test_context = str_c(a, field(put, "what"));
        BlobRef expected = {};
        REQUIRE(type_parse(a, &T_BLOB_REF, field(put, "ref"), &expected, &err));
        Str content = STR_NONE;
        if (str_is_some(field(put, "content_hex"))) {
            REQUIRE(hex_decode(a, field(put, "content_hex"), &content));
        } else {
            char *big = arena_alloc(a, 100000);
            for (int k = 0; k < 100000; k++) big[k] = (char)(k % 251);
            content = (Str){big, 100000};
        }
        BlobRef ref = {};
        REQUIRE(blob_put(a, b, content, expected.name, expected.media_type, &ref, &err));
        CHECK_STR(type_to_text(a, &T_BLOB_REF, &ref), field(put, "ref"));
        Str path = STR_NONE, back = STR_NONE;
        REQUIRE(blob_path(a, b, ref.sha256, &path, &err));
        CHECK_STR(path, in_data(a, field(put, "local_path"), data));
        REQUIRE(blob_get(a, b, ref.sha256, &back, &err));
        CHECK(str_eq(back, content));
        CHECK(blob_exists(b, ref.sha256));
    }
    check_tree(a, blobs, json_get(&want, "blob_dir_after_puts"));
    CHECK_INT(count_entries(a, blobs), json_len(json_get(&want, "blob_dir_after_puts")));

    const Json *cases = json_get(&want, "cases");
    Str precious = S("precious"), path = STR_NONE;
    int seen = 0;
    for (size_t i = 0; i < json_len(cases); i++, seen++) {
        const Json *c = json_at(cases, i);
        Str name = field(c, "case"), hash = field(c, "hash"), got = STR_NONE;
        test_context = str_c(a, name);
        BlobRef ref = {};
        err = (Err){};
        if (str_starts(name, S("content of 'precious'"))) {
            REQUIRE(blob_put(a, b, precious, STR_NONE, STR_NONE, &ref, &err));
            CHECK_STR(ref.sha256, hash);
            REQUIRE(blob_path(a, b, hash, &path, &err));
            REQUIRE(file_write(a, path, S("tampered!"), 0600, &err));
            CHECK(!blob_get(a, b, hash, &got, &err));
            CHECK_STR(err.msg, field(c, "get_error"));
            CHECK(blob_path(a, b, hash, &got, &err));
            CHECK(blob_exists(b, hash));
        } else if (str_starts(name, S("put 'precious' again"))) {
            CHECK(blob_put(a, b, precious, STR_NONE, STR_NONE, &ref, &err));
            CHECK(blob_get(a, b, hash, &got, &err));
            CHECK_STR(got, precious);
        } else if (str_eq(name, S("a directory at the blob's path"))) {
            REQUIRE(unlink(str_c(a, path)) == 0);
            REQUIRE(mkdir(str_c(a, path), 0755) == 0);
            CHECK(!blob_get(a, b, hash, &got, &err));
            CHECK_STR(err.msg, in_data(a, field(c, "get_error"), data));
            CHECK(!blob_path(a, b, hash, &got, &err));
            CHECK_STR(err.msg, field(c, "local_path_error"));
            CHECK(!blob_exists(b, hash));
            CHECK(!blob_put(a, b, precious, STR_NONE, STR_NONE, &ref, &err));
            CHECK_STR(err.msg, in_data(a, field(c, "put_error"), data));
            CHECK_INT(count_entries(a, path_join(a, blobs, S(".tmp"))), 0);
        } else if (str_eq(name, S("put after .tmp was removed"))) {
            REQUIRE(remove_tree(a, path_join(a, blobs, S(".tmp")), &err));
            CHECK(blob_put(a, b, S("new"), STR_NONE, STR_NONE, &ref, &err));
        } else if (str_eq(name, S("open a blob store under a regular file"))) {
            REQUIRE(file_write(a, path_join(a, data, S("file")), S(""), 0600, &err));
            CHECK(!blobs_open(a, path_join(a, data, S("file/blobs")), &err));
            CHECK_STR(err.msg, in_data(a, field(c, "error"), data));
        } else if (str_eq(name, S("Store::open on a regular file"))) {
            // store.h has no call that opens both stores: whoever does makes the folder first. Its reason is this one.
            CHECK(!make_dirs(a, path_join(a, data, S("file")), 0777, &err));
            CHECK(str_ends(field(c, "error"), os_error(a, err.kind)));
        } else {
            CHECK(!blob_get(a, b, hash, &got, &err));
            CHECK_INT(err.kind, STORE_NOT_FOUND);
            CHECK_STR(err.msg, field(c, "get_error"));
            CHECK(!blob_path(a, b, hash, &got, &err));
            CHECK_STR(err.msg, field(c, "local_path_error"));
            CHECK_INT(blob_exists(b, hash), json_bool(json_get(c, "exists"), true));
        }
    }
    CHECK_INT(seen, 16);
    blobs_close(b);
    drop_temp(a, path_dir(data));
    arena_free(a);
}

// ---- behaviour the goldens do not record ----------------------------------------------------------------------------
static Event tagged(Str text) { return (Event){.type = EVENT_SPOOL_REMOVED, .spool_removed = {text}}; }

#define WRITERS 24
#define APPENDS 20

typedef struct Writer {
    EventStore *store;
    int index;
    int64_t seqs[APPENDS];
    int failures;
} Writer;

static void write_rows(void *arg) {
    Writer *w = arg;
    Arena *a = arena_new();
    StreamId stream = {STREAM_DEVICE, str_fmt(a, "dev_%d", w->index)};
    for (int i = 0; i < APPENDS; i++) {
        Event events[2] = {tagged(str_fmt(a, "%d", i)), tagged(S("second"))};
        StoredEventList out = {}, read = {};
        Err err = {};
        if (!events_append(a, w->store, stream, events, 2, &out, &err) || out.len != 2 ||
            out.items[1].seq != out.items[0].seq + 1 || !events_read_stream(a, w->store, stream, 0, &read, &err) ||
            read.len != (size_t)(i + 1) * 2)
            w->failures++;
        else
            w->seqs[i] = out.items[0].seq;
    }
    arena_free(a);
}

static void concurrent(Arena *a, EventStore *s) {
    Sub *sub = events_subscribe(s);
    static Writer writers[WRITERS];
    Thread *threads[WRITERS];
    for (int i = 0; i < WRITERS; i++) {
        writers[i] = (Writer){.store = s, .index = i};
        threads[i] = thread_start("writer", write_rows, &writers[i]);
    }
    const int total = WRITERS * APPENDS * 2;
    for (int64_t expected = 1; expected <= total; expected++) {
        Msg *m = nullptr;
        uint64_t missed = 0;
        REQUIRE(sub_recv(sub, 20000, &m, &missed) == SUB_OK);
        CHECK_INT(((const StoredEvent *)msg_data(m))->seq, expected);
        msg_unref(m);
    }
    for (int i = 0; i < WRITERS; i++) {
        thread_join(threads[i]);
        CHECK_INT(writers[i].failures, 0);
        for (int k = 1; k < APPENDS; k++) CHECK(writers[i].seqs[k] > writers[i].seqs[k - 1]);
    }
    int64_t head = 0;
    Err err = {};
    REQUIRE(events_head(a, s, &head, &err));
    CHECK_INT(head, total);
    sub_free(sub);
}

TEST(threads_append_at_once_to_a_file) {
    Arena *a = arena_new();
    Str tmp = temp_dir(a, "store");
    Str path = path_join(a, tmp, S("e.sqlite"));
    EventStore *s = open_log(a, path);
    concurrent(a, s);
    events_close(s);
    s = open_log(a, path);
    StoredEventList all = {};
    Err err = {};
    REQUIRE(events_read_all(a, s, 0, UINT64_MAX, &all, &err));
    CHECK_INT(all.len, WRITERS * APPENDS * 2);
    events_close(s);
    drop_temp(a, tmp);
    arena_free(a);
}

TEST(threads_append_at_once_in_memory) {
    Arena *a = arena_new();
    EventStore *s = events_open_memory();
    concurrent(a, s);
    events_close(s);
    arena_free(a);
}

TEST(append_is_atomic_and_tells_only_of_what_was_written) {
    Arena *a = arena_new();
    Str tmp = temp_dir(a, "store");
    Str path = path_join(a, tmp, S("e.sqlite"));
    EventStore *s = open_log(a, path);
    run_sql(a, path,
            "CREATE TRIGGER reject BEFORE INSERT ON events WHEN NEW.type = 'device_removed' "
            "BEGIN SELECT RAISE(ABORT, 'rejected'); END");
    Sub *sub = events_subscribe(s);
    StreamId server = {STREAM_SERVER, STR_NONE};
    Event batch[2] = {tagged(S("a")), {.type = EVENT_DEVICE_REMOVED, .device_removed = {S("dev_1")}}};
    StoredEventList out = {};
    Err err = {};
    CHECK(!events_append(a, s, server, batch, 2, &out, &err));
    CHECK_STR(err.msg, S("storage error: sqlite: rejected"));
    CHECK_INT(out.len, 0);
    int64_t head = -1;
    REQUIRE(events_head(a, s, &head, &err));
    CHECK_INT(head, 0);

    events_fail_for_test(s, "disk full");
    CHECK(!events_append(a, s, server, batch, 1, nullptr, &err));
    CHECK_STR(err.msg, S("storage error: disk full"));
    events_fail_for_test(s, nullptr);

    CHECK(events_append(a, s, server, batch, 0, &out, &err));
    Arena *short_lived = arena_new();
    Event owned = tagged(str_dup(short_lived, S("kept")));
    REQUIRE(events_append(a, s, server, &owned, 1, &out, &err));
    arena_free(short_lived); // neither `out` nor the message may point into the caller's memory
    CHECK_INT(out.items[0].seq, 1);
    CHECK_STR(out.items[0].event.spool_removed.spool_id, S("kept"));
    Msg *m = nullptr;
    uint64_t missed = 0;
    REQUIRE(sub_recv(sub, 1000, &m, &missed) == SUB_OK);
    CHECK_STR(((const StoredEvent *)msg_data(m))->event.spool_removed.spool_id, S("kept"));
    msg_unref(m);
    CHECK_INT(sub_recv(sub, 0, &m, &missed), SUB_TIMEOUT);
    events_close(s);
    CHECK_INT(sub_recv(sub, 0, &m, &missed), SUB_CLOSED);
    sub_free(sub);
    drop_temp(a, tmp);
    arena_free(a);
}

TEST(a_folder_that_is_not_there) {
    Arena *a = arena_new();
    Err err = {};
    CHECK(!events_open(a, S("/nonexistent/folder/e.sqlite"), &err));
    CHECK(str_starts(err.msg, S("storage error: sqlite: ")));
    arena_free(a);
}

TEST(text_that_is_not_utf8) {
    Arena *a = arena_new();
    Str tmp = temp_dir(a, "store");
    const struct {
        const char *value, *message;
    } cases[] = {
        {"X'6162FF'", "invalid utf-8 sequence of 1 bytes from index 2"},
        {"X'C3'", "incomplete utf-8 byte sequence from index 0"},
        {"X'EFBFBDE228'", "invalid utf-8 sequence of 1 bytes from index 3"},
        {"X'F09F9641'", "invalid utf-8 sequence of 3 bytes from index 0"},
    };
    for (size_t i = 0; i < COUNT_OF(cases); i++) {
        Str path = path_join(a, tmp, str_fmt(a, "%zu.sqlite", i));
        EventStore *s = open_log(a, path);
        run_sql(a, path,
                str_c(a, str_fmt(a,
                                 "INSERT INTO events (ts, stream, type, v, data) VALUES (1,'server','x',1,"
                                 "CAST(%s AS TEXT))",
                                 cases[i].value)));
        StoredEventList got = {};
        Err err = {};
        CHECK(!events_read_all(a, s, 0, 10, &got, &err));
        CHECK_STR(err.msg, str_fmt(a, "storage error: sqlite: Conversion error from type Text at index: 5, %s",
                                   cases[i].message));
        events_close(s);
    }
    drop_temp(a, tmp);
    arena_free(a);
}

// Bodies and stream keys cut short or damaged: a read gives rows or a storage error, never anything worse.
TEST(damaged_rows) {
    Arena *a = arena_new();
    Str tmp = temp_dir(a, "store");
    Str path = path_join(a, tmp, S("e.sqlite"));
    EventStore *s = open_log(a, path);
    sqlite3 *db = nullptr;
    sqlite3_stmt *insert = nullptr;
    REQUIRE(sqlite3_open(str_c(a, path), &db) == SQLITE_OK);
    REQUIRE(sqlite3_prepare_v2(db, "INSERT INTO events (ts, stream, type, v, data) VALUES (1,?1,'x',1,?2)", -1, &insert,
                               nullptr) == SQLITE_OK);
    static const char bytes[] = "{}[]\",:0123456789eE.+-\\untrfals \n\x00\x01\x7f\x80\xc3\xff";
    uint64_t seed = 7;
    int64_t seq = 0;
    int read = 0, refused = 0;
    Arena *work = arena_new();
    Json line;
    for (Str rest = golden_read(a, "store/events_raw.jsonl"); golden_line(a, &rest, &line) && seq < 1500;) {
        for (int round = 0; round < 12; round++) {
            arena_reset(work);
            Str data = field(&line, "data"), stream = field(&line, "stream");
            char *damaged = arena_copy(work, data.ptr, data.len);
            char *key = arena_copy(work, stream.ptr, stream.len);
            size_t len = data.len;
            seed = seed * 6364136223846793005u + 1442695040888963407u;
            if (round % 3 == 0)
                len = (seed >> 33) % (len + 1);
            else
                damaged[(seed >> 33) % len] = bytes[(seed >> 17) % (sizeof bytes - 1)];
            if (round % 4 == 3) key[(seed >> 40) % stream.len] = bytes[(seed >> 9) % (sizeof bytes - 1)];
            sqlite3_bind_text(insert, 1, key, (int)stream.len, SQLITE_STATIC);
            sqlite3_bind_text(insert, 2, damaged, (int)len, SQLITE_STATIC);
            REQUIRE(sqlite3_step(insert) == SQLITE_DONE);
            sqlite3_reset(insert);
            StoredEventList got = {};
            Err err = {};
            if (events_read_all(work, s, seq, 1, &got, &err)) {
                read++;
                if (got.len) CHECK(event_stored_text(work, &got.items[0].event).len > 0);
            } else {
                refused++;
                CHECK(str_starts(err.msg, S("storage error: ")));
            }
            seq++;
        }
    }
    printf("     %d damaged rows read, %d refused\n", read, refused);
    CHECK_INT(read + refused, seq);
    sqlite3_finalize(insert);
    sqlite3_close(db);
    events_close(s);
    arena_free(work);
    drop_temp(a, tmp);
    arena_free(a);
}

TEST_MAIN
