// The event log in a SQLite file. One writer connection (SQLite has one writer anyway) and, for a file, one reader
// connection, so reads do not wait for appends (WAL lets them run side by side). A database in memory is private to its
// connection and uses the writer for both.
//
// Durability is SQLite's default, as it was in the Rust server: synchronous=FULL, so a commit is on disk.
#include <sqlite3.h>

#include "store/store.h"

#define COMPONENT "physical_store"

// PRAGMA user_version. A higher number was written by a newer build and is refused. There are no migrations.
#define SCHEMA_VERSION 1
#define BUSY_TIMEOUT_MS 5000
#define SUBSCRIBER_BACKLOG 1024

// The text is what SQLite keeps in sqlite_master: it must stay as the Rust server wrote it.
static const char create_schema[] = "BEGIN; \n"
                                    "CREATE TABLE IF NOT EXISTS events (\n"
                                    "    seq    INTEGER PRIMARY KEY AUTOINCREMENT,\n"
                                    "    ts     INTEGER NOT NULL,\n"
                                    "    stream TEXT    NOT NULL,\n"
                                    "    type   TEXT    NOT NULL,\n"
                                    "    v      INTEGER NOT NULL,\n"
                                    "    data   TEXT    NOT NULL\n"
                                    ");\n"
                                    "CREATE INDEX IF NOT EXISTS events_stream_seq ON events (stream, seq);\n"
                                    "CREATE TRIGGER IF NOT EXISTS events_no_update BEFORE UPDATE ON events\n"
                                    "BEGIN SELECT RAISE(ABORT, 'the event log is append-only'); END;\n"
                                    "CREATE TRIGGER IF NOT EXISTS events_no_delete BEFORE DELETE ON events\n"
                                    "BEGIN SELECT RAISE(ABORT, 'the event log is append-only'); END;\n"
                                    " PRAGMA user_version = 1; COMMIT;";

#define SELECT_COLUMNS "SELECT seq, ts, stream, type, v, data FROM events"
static const char *const column_names[] = {"seq", "ts", "stream", "type", "v", "data"};
static const int column_types[] = {SQLITE_INTEGER, SQLITE_INTEGER, SQLITE_TEXT,
                                   SQLITE_TEXT,    SQLITE_INTEGER, SQLITE_TEXT};
enum { COL_SEQ, COL_TS, COL_STREAM, COL_TYPE, COL_V, COL_DATA, COL_COUNT };

struct EventStore {
    Mutex writer_mutex; // guards writer and fail_message; held while rows are sent, so their order is that of seq
    Mutex reader_mutex; // guards reader
    sqlite3 *writer;
    sqlite3 *reader; // null for a database in memory
    Topic *topic;
    char *fail_message; // set by events_fail_for_test
};

static bool storage_failed(Arena *a, Err *err, const char *message) {
    return fail(a, err, STORE_OTHER, "storage error: %s", message);
}

static bool db_failed(Arena *a, Err *err, sqlite3 *db) {
    return fail(a, err, STORE_OTHER, "storage error: sqlite: %s", sqlite3_errmsg(db));
}

// ---- opening --------------------------------------------------------------------------------------------------------
static bool run(Arena *a, sqlite3 *db, const char *sql, Err *err) {
    return sqlite3_exec(db, sql, nullptr, nullptr, nullptr) == SQLITE_OK || db_failed(a, err, db);
}

static bool open_db(Arena *a, const char *path, int flags, sqlite3 **db, Err *err) {
    if (sqlite3_open_v2(path, db, flags | SQLITE_OPEN_NOMUTEX, nullptr) != SQLITE_OK) return db_failed(a, err, *db);
    sqlite3_busy_timeout(*db, BUSY_TIMEOUT_MS);
    return true;
}

// The first column of the first row, as text or as a number.
static bool query_one(Arena *a, sqlite3 *db, const char *sql, int64_t *number, Str *text, Err *err) {
    sqlite3_stmt *stmt = nullptr;
    bool ok = sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) == SQLITE_OK && sqlite3_step(stmt) == SQLITE_ROW;
    if (!ok) db_failed(a, err, db);
    if (ok && number) *number = sqlite3_column_int64(stmt, 0);
    if (ok && text) *text = str_dup(a, str_from((const char *)sqlite3_column_text(stmt, 0)));
    sqlite3_finalize(stmt);
    return ok;
}

static bool init_schema(Arena *a, sqlite3 *db, Err *err) {
    int64_t found = 0;
    if (!query_one(a, db, "PRAGMA user_version", &found, nullptr, err)) return false;
    if (found > SCHEMA_VERSION)
        return fail(a, err, STORE_OTHER,
                    "storage error: database schema version %lld is newer than this build supports (%d)",
                    (long long)found, SCHEMA_VERSION);
    if (found == SCHEMA_VERSION) return true;
    if (run(a, db, create_schema, err)) return true; // only ever creates; nothing existing is altered
    sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
    return false;
}

static EventStore *store_new(void) {
    EventStore *s = xmalloc(sizeof(*s));
    mutex_init(&s->writer_mutex);
    mutex_init(&s->reader_mutex);
    s->topic = topic_new(SUBSCRIBER_BACKLOG);
    return s;
}

static bool open_file(Arena *a, EventStore *s, const char *path, Err *err) {
    if (!open_db(a, path, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, &s->writer, err)) return false;
    Str mode = STR_NONE;
    if (!query_one(a, s->writer, "PRAGMA journal_mode = WAL", nullptr, &mode, err)) return false;
    if (!str_eq_nocase(mode, S("wal")))
        return fail(a, err, STORE_OTHER, "storage error: could not enable WAL mode (got \"%.*s\")", STR_ARG(mode));
    return init_schema(a, s->writer, err) && open_db(a, path, SQLITE_OPEN_READONLY, &s->reader, err);
}

EventStore *events_open(Arena *a, Str path, Err *err) {
    EventStore *s = store_new();
    if (open_file(a, s, str_c(a, path), err)) return s;
    events_close(s);
    return nullptr;
}

EventStore *events_open_memory(void) {
    EventStore *s = store_new();
    Arena *a = arena_new();
    Err err = {};
    if (!open_db(a, ":memory:", SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, &s->writer, &err) ||
        !init_schema(a, s->writer, &err))
        die("event log in memory: %.*s", STR_ARG(err.msg));
    arena_free(a);
    return s;
}

void events_close(EventStore *s) {
    if (!s) return;
    sqlite3_close(s->reader);
    sqlite3_close(s->writer);
    topic_free(s->topic);
    pthread_mutex_destroy(&s->writer_mutex);
    pthread_mutex_destroy(&s->reader_mutex);
    free(s->fail_message);
    free(s);
}

Sub *events_subscribe(EventStore *s) { return topic_subscribe(s->topic); }

void events_fail_for_test(EventStore *s, const char *message) {
    lock(&s->writer_mutex);
    free(s->fail_message);
    s->fail_message = nullptr;
    if (message) {
        size_t size = strlen(message) + 1;
        s->fail_message = xmalloc(size);
        memcpy(s->fail_message, message, size);
    }
    unlock(&s->writer_mutex);
}

// ---- appending ------------------------------------------------------------------------------------------------------
typedef struct NewRow {
    Str type_name, data;
    uint32_t v;
} NewRow;

static void bind_text(sqlite3_stmt *stmt, int at, Str s) {
    sqlite3_bind_text64(stmt, at, s.ptr ? s.ptr : "", s.len, SQLITE_STATIC, SQLITE_UTF8);
}

// Inserts the rows in one transaction and fills `seqs`. The writer mutex is held.
static bool insert_rows(Arena *a, sqlite3 *db, Str key, Ts ts, const NewRow *rows, size_t count, int64_t *seqs,
                        Err *err) {
    if (!run(a, db, "BEGIN IMMEDIATE", err)) return false;
    sqlite3_stmt *insert = nullptr;
    bool ok = sqlite3_prepare_v2(db, "INSERT INTO events (ts, stream, type, v, data) VALUES (?1, ?2, ?3, ?4, ?5)", -1,
                                 &insert, nullptr) == SQLITE_OK;
    for (size_t i = 0; ok && i < count; i++) {
        sqlite3_bind_int64(insert, 1, ts);
        bind_text(insert, 2, key);
        bind_text(insert, 3, rows[i].type_name);
        sqlite3_bind_int64(insert, 4, rows[i].v);
        bind_text(insert, 5, rows[i].data);
        ok = sqlite3_step(insert) == SQLITE_DONE;
        if (ok) seqs[i] = sqlite3_last_insert_rowid(db);
        if (ok) sqlite3_reset(insert);
    }
    if (!ok) db_failed(a, err, db); // before finalize and rollback replace the message
    sqlite3_finalize(insert);
    if (ok) ok = run(a, db, "COMMIT", err);
    if (!ok) sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
    return ok;
}

static void publish(EventStore *s, const StoredEvent *e) {
    Arena *owned = arena_new();
    StoredEvent *copy = NEW(owned, StoredEvent);
    stored_event_copy(owned, copy, e);
    topic_send(s->topic, msg_new(owned, copy));
}

bool events_append(Arena *a, EventStore *s, StreamId stream, const Event *events, size_t count, StoredEventList *out,
                   Err *err) {
    if (out) *out = (StoredEventList){};
    if (count == 0) return true;
    NewRow *rows = NEW_N(a, NewRow, count);
    for (size_t i = 0; i < count; i++) {
        const Event *e = &events[i];
        rows[i].type_name = event_type_name(e);
        if (rows[i].type_name.len == 0) return storage_failed(a, err, "event has no type name");
        // Everything this build writes is version 1; an unknown event keeps the version it was read with.
        rows[i].v = e->type == EVENT_UNKNOWN ? e->unknown.v : 1;
        rows[i].data = event_stored_text(a, e);
    }
    Str key = stream_key(a, stream);
    int64_t *seqs = NEW_N(a, int64_t, count);
    Ts ts = now_ms();

    lock(&s->writer_mutex);
    bool ok = s->fail_message ? storage_failed(a, err, s->fail_message)
                              : insert_rows(a, s->writer, key, ts, rows, count, seqs, err);
    for (size_t i = 0; ok && i < count; i++) {
        StoredEvent stored = {.seq = seqs[i], .ts = ts, .stream = stream, .event = events[i]};
        publish(s, &stored);
        if (out) {
            StoredEvent copy;
            stored_event_copy(a, &copy, &stored);
            list_push(a, out, copy);
        }
    }
    unlock(&s->writer_mutex);
    return ok;
}

// ---- reading --------------------------------------------------------------------------------------------------------
static bool is_continuation(unsigned char c) { return (c & 0xc0) == 0x80; }

// What Rust's Utf8Error says about the first bad byte.
static bool bad_utf8(Arena *a, Err *err, int column, Str text) {
    size_t at = 0;
    while (at < text.len) {
        size_t next = at;
        if (utf8_next(text, &next) == 0xfffd && !(next - at == 3 && memcmp(text.ptr + at, "\xef\xbf\xbd", 3) == 0))
            break;
        at = next;
    }
    size_t end = at;
    utf8_next(text, &end);
    unsigned char lead = (unsigned char)text.ptr[at];
    size_t wanted = lead >= 0xf0 && lead <= 0xf4   ? 4
                    : lead >= 0xe0 && lead <= 0xef ? 3
                    : lead >= 0xc2 && lead <= 0xdf ? 2
                                                   : 0;
    bool cut_off = wanted && end == text.len && end - at < wanted &&
                   (end - at == 1 || is_continuation((unsigned char)text.ptr[end - 1]));
    if (cut_off)
        return fail(a, err, STORE_OTHER,
                    "storage error: sqlite: Conversion error from type Text at index: %d, "
                    "incomplete utf-8 byte sequence from index %zu",
                    column, at);
    return fail(a, err, STORE_OTHER,
                "storage error: sqlite: Conversion error from type Text at index: %d, "
                "invalid utf-8 sequence of %zu bytes from index %zu",
                column, end - at, at);
}

// The column's text, copied: SQLite's buffer lives only until the next row.
static bool column_text(Arena *a, sqlite3_stmt *stmt, int column, Str *out, Err *err) {
    const char *ptr = (const char *)sqlite3_column_text(stmt, column);
    Str text = {ptr ? ptr : "", (size_t)sqlite3_column_bytes(stmt, column)};
    *out = str_dup(a, text);
    return utf8_valid(*out) || bad_utf8(a, err, column, *out);
}

static bool check_types(Arena *a, sqlite3_stmt *stmt, Err *err) {
    static const char *const type_names[] = {[SQLITE_INTEGER] = "Integer",
                                             [SQLITE_FLOAT] = "Real",
                                             [SQLITE_TEXT] = "Text",
                                             [SQLITE_BLOB] = "Blob",
                                             [SQLITE_NULL] = "Null"};
    for (int i = 0; i < COL_COUNT; i++) {
        int type = sqlite3_column_type(stmt, i);
        if (type != column_types[i])
            return fail(a, err, STORE_OTHER, "storage error: sqlite: Invalid column type %s at index: %d, name: %s",
                        type_names[type], i, column_names[i]);
    }
    return true;
}

typedef struct RawRow {
    int64_t seq, ts, v;
    Str stream, type_name, data;
} RawRow;

typedef LIST(RawRow) RawRows;

// A page is fetched whole before any of it is decoded: a column of the wrong type anywhere in it is what is reported.
static bool fetch(Arena *a, sqlite3 *db, sqlite3_stmt *stmt, RawRows *rows, Err *err) {
    int status;
    while ((status = sqlite3_step(stmt)) == SQLITE_ROW) {
        if (!check_types(a, stmt, err)) return false;
        RawRow row = {.seq = sqlite3_column_int64(stmt, COL_SEQ),
                      .ts = sqlite3_column_int64(stmt, COL_TS),
                      .v = sqlite3_column_int64(stmt, COL_V)};
        if (!column_text(a, stmt, COL_STREAM, &row.stream, err) ||
            !column_text(a, stmt, COL_TYPE, &row.type_name, err) || !column_text(a, stmt, COL_DATA, &row.data, err))
            return false;
        list_push(a, rows, row);
    }
    return status == SQLITE_DONE || db_failed(a, err, db);
}

// A row of a stream this build does not know cannot be represented: it is skipped, and stays in the log.
static bool decode(Arena *a, const RawRows *rows, StoredEventList *out, Err *err) {
    list_for(RawRow, row, rows) {
        StoredEvent e = {.seq = row->seq, .ts = row->ts};
        if (!stream_from_key(row->stream, &e.stream)) {
            log_warn("skipping event with unknown stream key seq=%lld stream=%.*s", (long long)row->seq,
                     STR_ARG(row->stream));
            continue;
        }
        if (row->v < 0 || row->v > UINT32_MAX)
            return fail(a, err, STORE_OTHER, "storage error: row %lld: bad version %lld", (long long)row->seq,
                        (long long)row->v);
        Json data;
        Err parse = {};
        if (!json_parse(a, row->data, &data, &parse))
            return fail(a, err, STORE_OTHER, "storage error: row %lld: invalid JSON body: %.*s", (long long)row->seq,
                        STR_ARG(parse.msg));
        event_decode(a, row->type_name, (uint32_t)row->v, data, &e.event);
        list_push(a, out, e);
    }
    return true;
}

static sqlite3 *lock_reader(EventStore *s) {
    lock(s->reader ? &s->reader_mutex : &s->writer_mutex);
    return s->reader ? s->reader : s->writer;
}

static void unlock_reader(EventStore *s) { unlock(s->reader ? &s->reader_mutex : &s->writer_mutex); }

bool events_read_stream(Arena *a, EventStore *s, StreamId stream, int64_t after_seq, StoredEventList *out, Err *err) {
    *out = (StoredEventList){};
    Str key = stream_key(a, stream);
    RawRows rows = {};
    sqlite3 *db = lock_reader(s);
    sqlite3_stmt *stmt = nullptr;
    bool ok = sqlite3_prepare_v2(db, SELECT_COLUMNS " WHERE stream = ?1 AND seq > ?2 ORDER BY seq", -1, &stmt,
                                 nullptr) == SQLITE_OK;
    if (ok) {
        bind_text(stmt, 1, key);
        sqlite3_bind_int64(stmt, 2, after_seq);
        ok = fetch(a, db, stmt, &rows, err);
    } else {
        db_failed(a, err, db);
    }
    sqlite3_finalize(stmt);
    unlock_reader(s);
    return ok && decode(a, &rows, out, err);
}

bool events_read_all(Arena *a, EventStore *s, int64_t after_seq, uint64_t limit, StoredEventList *out, Err *err) {
    *out = (StoredEventList){};
    if (limit == 0) return true;
    sqlite3 *db = lock_reader(s);
    sqlite3_stmt *stmt = nullptr;
    bool ok =
        sqlite3_prepare_v2(db, SELECT_COLUMNS " WHERE seq > ?1 ORDER BY seq LIMIT ?2", -1, &stmt, nullptr) == SQLITE_OK;
    if (!ok) db_failed(a, err, db);
    int64_t cursor = after_seq;
    while (ok) {
        uint64_t remaining = limit - out->len;
        int64_t batch = remaining > INT64_MAX ? INT64_MAX : (int64_t)remaining;
        sqlite3_reset(stmt);
        sqlite3_bind_int64(stmt, 1, cursor);
        sqlite3_bind_int64(stmt, 2, batch);
        RawRows rows = {};
        ok = fetch(a, db, stmt, &rows, err) && decode(a, &rows, out, err);
        // A page made only of skipped rows must not look like the end of the log.
        if (!ok || out->len >= limit || (int64_t)rows.len < batch) break;
        cursor = rows.items[rows.len - 1].seq;
    }
    sqlite3_finalize(stmt);
    unlock_reader(s);
    return ok;
}

bool events_head(Arena *a, EventStore *s, int64_t *seq, Err *err) {
    sqlite3 *db = lock_reader(s);
    bool ok = query_one(a, db, "SELECT COALESCE(MAX(seq), 0) FROM events", seq, nullptr, err);
    unlock_reader(s);
    return ok;
}
