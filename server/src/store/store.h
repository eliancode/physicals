// The append-only event log (SQLite) and the content-addressed blob store. Safe to use from any thread.
//
// Rows are only ever added. The schema is versioned, a newer database is refused, and SQLite triggers refuse updates
// and deletes. The files are those of the Rust server: <data>/events.sqlite and <data>/blobs/<2 hex>/<62 hex>.
#pragma once
#include "types/types.h"

typedef enum StoreErr { STORE_OTHER, STORE_NOT_FOUND } StoreErr; // messages: "not found: ...", "storage error: ..."

typedef struct EventStore EventStore;
EventStore *events_open(Arena *a, Str path, Err *err); // creates it; WAL mode; the folder must exist
EventStore *events_open_memory(void);                  // private, for tests and the demo
void events_close(EventStore *s);
// One transaction and one time stamp for all rows. `out` may be null. Subscribers see rows in the order of `seq`.
bool events_append(Arena *a, EventStore *s, StreamId stream, const Event *events, size_t count, StoredEventList *out,
                   Err *err);
bool events_read_stream(Arena *a, EventStore *s, StreamId stream, int64_t after_seq, StoredEventList *out, Err *err);
bool events_read_all(Arena *a, EventStore *s, int64_t after_seq, uint64_t limit, StoredEventList *out, Err *err);
bool events_head(Arena *a, EventStore *s, int64_t *seq, Err *err); // 0 when empty
Sub *events_subscribe(EventStore *s);                              // messages hold a StoredEvent; 1024 may be pending
void events_fail_for_test(EventStore *s, const char *message);     // appends fail with this until null is set

typedef struct BlobStore BlobStore;
BlobStore *blobs_open(Arena *a, Str dir, Err *err); // creates it
void blobs_close(BlobStore *b);
bool blob_put(Arena *a, BlobStore *b, Str data, Str name, Str media_type, BlobRef *out, Err *err);
bool blob_get(Arena *a, BlobStore *b, Str sha256, Str *out, Err *err); // checks the content against the hash
bool blob_exists(BlobStore *b, Str sha256);
bool blob_path(Arena *a, BlobStore *b, Str sha256, Str *out, Err *err); // a real file, for the slicer
