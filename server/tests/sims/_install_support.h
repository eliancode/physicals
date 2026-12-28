// Shared by tests/sims/install_*.c, link_*.c and wheel_*.c.
#pragma once
#include "sims/parts.h"
#include "test.h"

#include <sys/stat.h>

#define IT_SCRATCH "/tmp/physical-golden-sims" // the goldens' bytes hold this path

Str it_scratch(Arena *a, const char *name); // an empty folder below IT_SCRATCH
void it_fix_env(void);                      // the environment the goldens were made with

enum { IT_CONTENT = 1, IT_LOCKS = 2 };           // of it_tree: contents and times; contents of .lock files only
void it_inodes(Arena *a, Str root, StrMap *out); // "dev:ino" -> path below root
Json it_tree(Arena *a, Str root, const StrMap *cache, int flags);
void it_same_tree(Arena *a, const char *what, const Json *got, const Json *want);
void it_same_json(Arena *a, const char *what, const Json *got, const Json *want);
Json it_scrubbed(Arena *a, const Json *v); // IT_SCRATCH written as {SCRATCH}
Str it_unscrubbed(Arena *a, Str text);
Json it_golden_json(Arena *a, const char *path);

Str it_fixtures(Arena *a); // the fixture packages, copied below IT_SCRATCH
void it_package(Arena *a, const char *stem, const char *base_url, Package *out); // the record of one of them

// Archives written by hand, so that a test can put anything in them.
typedef struct ItFile {
    const char *name;
    Str content;
    uint32_t mode;    // of the zip entry or tar member
    char type;        // of a tar member: 0 a file, '1' a hard link, '2' a symbolic link, '5' a folder
    const char *link; // the target of a link
} ItFile;
typedef LIST(ItFile) ItFiles;
Str it_zip(Arena *a, const ItFile *files, size_t count); // stored, with Unix modes
Str it_tar(Arena *a, const ItFile *files, size_t count);
Str it_gzip(Arena *a, Str data);
Str it_zstd(Arena *a, Str data); // one frame of raw blocks
void it_write(Arena *a, Str path, Str data);

typedef struct ItServer ItServer;
ItServer *it_serve(Arena *a, Str root);
const char *it_url(Arena *a, const ItServer *s, const char *how); // "http://127.0.0.1:port/<how>"
int it_requests(const ItServer *s);
void it_stop(ItServer *s);
