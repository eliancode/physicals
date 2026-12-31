// What the install, link and wheel tests share: the golden scratch folder, the fixed host environment, trees of
// files in the goldens' shape, the fixture packages and a small web server that misbehaves on request.
#include "_install_support.h"
#include "codec/codec.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

Str it_scratch(Arena *a, const char *name) {
#ifdef _WIN32 // where no golden holds the path
    return temp_dir(a, name);
#endif
    Str dir = path_join(a, S(IT_SCRATCH), str_from(name));
    Err err = {};
    if (!remove_tree(a, dir, &err) || !make_dirs(a, dir, 0755, &err)) die("scratch: %.*s", STR_ARG(err.msg));
    return dir;
}

void it_fix_env(void) {
    const char *golden_dir = getenv("GOLDEN");
    char *kept = golden_dir ? strdup(golden_dir) : nullptr;
    clear_env();
    setenv("PATH", "/usr/bin:/bin", 1);
    setenv("HOME", "/home/golden", 1);
    setenv("LANG", "C.UTF-8", 1);
    setenv("TERM", "dumb", 1);
    if (kept) setenv("GOLDEN", kept, 1);
    free(kept);
    umask(022);
    signal(SIGPIPE, SIG_IGN);
}

// ---- trees ----------------------------------------------------------------------------------------------------------

static Str inode_key(Arena *a, const struct stat *st) {
    return str_fmt(a, "%llu:%llu", (unsigned long long)st->st_dev, (unsigned long long)st->st_ino);
}

static void walk_inodes(Arena *a, Str root, Str rel, StrMap *out) {
    Str dir = rel.len ? path_join(a, root, rel) : root;
    StrList names = {};
    if (!list_dir(a, dir, &names, nullptr)) return;
    list_for(Str, name, &names) {
        Str child = rel.len ? str_fmt(a, "%.*s/%.*s", STR_ARG(rel), STR_ARG(*name)) : *name;
        struct stat st;
        if (lstat(str_c(a, path_join(a, root, child)), &st) != 0) continue;
        if (S_ISDIR(st.st_mode))
            walk_inodes(a, root, child, out);
        else
            strmap_set(a, out, inode_key(a, &st), child);
    }
}

void it_inodes(Arena *a, Str root, StrMap *out) {
    *out = (StrMap){};
    walk_inodes(a, root, STR_NONE, out);
}

static void walk(Arena *a, Str root, Str rel, const StrMap *cache, int flags, Json *out) {
    Str dir = rel.len ? path_join(a, root, rel) : root;
    StrList names = {};
    if (!list_dir(a, dir, &names, nullptr)) return;
    list_for(Str, name, &names) {
        Str child = rel.len ? str_fmt(a, "%.*s/%.*s", STR_ARG(rel), STR_ARG(*name)) : *name;
        const char *full = str_c(a, path_join(a, root, child));
        struct stat st;
        if (lstat(full, &st) != 0) continue;
        Json e = json_obj();
        json_set(a, &e, "path", json_from_str(child));
        Str mode = str_fmt(a, "%o", (unsigned)(st.st_mode & 07777));
        if (S_ISLNK(st.st_mode)) {
            char target[4096];
            ssize_t n = readlink(full, target, sizeof target);
            json_set(a, &e, "type", json_lit("symlink"));
            json_set(a, &e, "target", json_from_str(str_dup(a, (Str){target, n < 0 ? 0 : (size_t)n})));
        } else if (S_ISDIR(st.st_mode)) {
            json_set(a, &e, "type", json_lit("dir"));
            json_set(a, &e, "mode", json_from_str(mode));
        } else {
            Str bytes = S("");
            Err err = {};
            if (!file_read(a, str_from(full), SIZE_MAX, &bytes, &err)) die("tree: %.*s", STR_ARG(err.msg));
            json_set(a, &e, "type", json_lit("file"));
            json_set(a, &e, "mode", json_from_str(mode));
            json_set(a, &e, "size", json_from_u64((uint64_t)st.st_size));
            json_set(a, &e, "sha256", json_from_str(sha256_hex(a, bytes)));
            bool content = (flags & IT_CONTENT) && !str_starts(child, S("conda-meta/"));
            bool lock_file = (flags & IT_LOCKS) && str_ends(child, S(".lock"));
            if (content || lock_file)
                json_set(a, &e, "content_hex", json_from_str(hex_encode(a, bytes.ptr, bytes.len)));
        }
        if (!S_ISDIR(st.st_mode)) {
            Str source = cache ? strmap_get(cache, inode_key(a, &st)) : STR_NONE;
            if (str_is_some(source)) json_set(a, &e, "hardlink_of_pkgs", json_from_str(source));
            if (flags & IT_CONTENT)
                json_set(a, &e, "mtime",
                         st.st_mtim.tv_sec > 1700000000 ? json_lit("now") : json_from_i64(st.st_mtim.tv_sec));
        }
        json_push(a, out, e);
        if (S_ISDIR(st.st_mode)) walk(a, root, child, cache, flags, out);
    }
}

Json it_tree(Arena *a, Str root, const StrMap *cache, int flags) {
    Json out = json_arr();
    walk(a, root, STR_NONE, cache, flags, &out);
    return out;
}

// Both trees as path -> entry, so that a difference names its file.
void it_same_tree(Arena *a, const char *what, const Json *got, const Json *want) {
    Index *ix = index_new(a, json_len(got));
    bool *used = NEW_N(a, bool, json_len(got) + 1);
    for (size_t i = 0; i < json_len(got); i++) index_put(ix, json_str(json_get(json_at(got, i), "path")), i);
    for (size_t i = 0; i < json_len(want); i++) {
        const Json *w = json_at(want, i);
        size_t at;
        test_checks++;
        if (!index_get(ix, json_str(json_get(w, "path")), &at)) {
            Str text = json_text(a, w);
            CHECK_FAILED("%s: missing %.*s", what, (int)MIN(text.len, 600), text.ptr);
            continue;
        }
        used[at] = true;
        it_same_json(a, what, json_at(got, at), w);
    }
    for (size_t i = 0; i < json_len(got); i++)
        if (!used[i]) {
            Str text = json_text(a, json_at(got, i));
            CHECK_FAILED("%s: not in the golden: %.*s", what, (int)MIN(text.len, 600), text.ptr);
        }
}

void it_same_json(Arena *a, const char *what, const Json *got, const Json *want) {
    test_checks++;
    if (json_eq(got, want)) return;
    Str g = json_text(a, got), w = json_text(a, want);
    size_t at = 0;
    while (at < MIN(g.len, w.len) && g.ptr[at] == w.ptr[at]) at++;
    size_t from = at > 120 ? at - 120 : 0;
    CHECK_FAILED("%s differs at byte %zu:\n   got  %.*s\n   want %.*s", what, at, (int)MIN(g.len - from, 400),
                 g.ptr + from, (int)MIN(w.len - from, 400), w.ptr + from);
}

Json it_scrubbed(Arena *a, const Json *v) {
    Str text = str_replace(a, json_text(a, v), S(IT_SCRATCH), S("{SCRATCH}"));
    Json out;
    Err err = {};
    if (!json_parse(a, text, &out, &err)) die("scrub: %.*s", STR_ARG(err.msg));
    return out;
}

Str it_unscrubbed(Arena *a, Str text) { return str_replace(a, text, S("{SCRATCH}"), S(IT_SCRATCH)); }

Json it_golden_json(Arena *a, const char *path) {
    Json out;
    Err err = {};
    if (!json_parse(a, golden_read(a, path), &out, &err)) die("golden %s: %.*s", path, STR_ARG(err.msg));
    return out;
}

// ---- the fixture packages -------------------------------------------------------------------------------------------

Str it_fixtures(Arena *a) {
    Str dir = path_join(a, S(IT_SCRATCH), S("link/packages"));
    Err err = {};
    if (!make_dirs(a, dir, 0755, &err)) die("fixtures: %.*s", STR_ARG(err.msg));
    StrList names = {};
    Str from = golden(a, "sims/link/packages");
    if (!list_dir(a, from, &names, &err)) die("fixtures: %.*s", STR_ARG(err.msg));
    list_for(Str, name, &names) {
        Str bytes, to = path_join(a, dir, *name);
        uint64_t size = 0;
        if (file_size(to, &size)) continue;
        if (!file_read(a, path_join(a, from, *name), SIZE_MAX, &bytes, &err) ||
            !file_write_atomic(a, to, bytes, 0644, &err))
            die("fixtures: %.*s", STR_ARG(err.msg));
    }
    return dir;
}

void it_package(Arena *a, const char *stem, const char *base_url, Package *out) {
    Str name = str_from(stem);
    bool legacy = str_starts(name, S("fix-legacy")), noarch = str_starts(name, S("fix-noarch"));
    Str file = str_fmt(a, "%s.%s", stem, legacy ? "tar.bz2" : "conda"), bytes;
    Err err = {};
    if (!file_read(a, path_join(a, it_fixtures(a), file), SIZE_MAX, &bytes, &err)) die("%.*s", STR_ARG(err.msg));
    ptrdiff_t second = str_rfind_char(name, '-');
    Str build = str_from_pos(name, (size_t)second + 1), rest = str_sub(name, 0, (size_t)second);
    ptrdiff_t first = str_rfind_char(rest, '-');
    Str version = str_from_pos(rest, (size_t)first + 1), bare = str_sub(rest, 0, (size_t)first);
    Json *record = NEW(a, Json);
    *record = json_obj();
    json_set(a, record, "build", json_from_str(build));
    json_set(a, record, "build_number", json_from_u64(0));
    Json depends = json_arr();
    if (noarch) json_push(a, &depends, json_lit("python"));
    if (str_eq(bare, S("fix-clash-b"))) json_push(a, &depends, json_lit("fix-clash-a"));
    json_set(a, record, "depends", depends);
    json_set(a, record, "name", json_from_str(bare));
    if (noarch) json_set(a, record, "noarch", json_lit("python"));
    json_set(a, record, "sha256", json_from_str(sha256_hex(a, bytes)));
    json_set(a, record, "size", json_from_u64(bytes.len));
    json_set(a, record, "subdir", json_lit(noarch ? "noarch" : "linux-64"));
    json_set(a, record, "version", json_from_str(version));
    json_set(a, record, "fn", json_from_str(file));
    json_set(a, record, "url", json_from_str(str_fmt(a, "%s/%.*s", base_url, STR_ARG(file))));
    json_set(a, record, "channel", json_lit("https://example.invalid/fixture/"));
    if (!package_from_record(a, record, out, &err)) die("record %s: %.*s", stem, STR_ARG(err.msg));
}

// ---- archives -------------------------------------------------------------------------------------------------------

static void le(Buf *b, uint64_t value, int bytes) {
    for (int i = 0; i < bytes; i++) buf_char(b, (char)(value >> (8 * i)));
}

Str it_zip(Arena *a, const ItFile *files, size_t count) {
    Buf out = {}, central = {};
    for (size_t i = 0; i < count; i++) {
        Str name = str_from(files[i].name), data = files[i].content;
        uint32_t crc = crc32(0, data.ptr, data.len), at = (uint32_t)out.len;
        le(&out, 0x04034b50, 4), le(&out, 20, 2), le(&out, 0, 8), le(&out, crc, 4);
        le(&out, (uint32_t)data.len, 4), le(&out, (uint32_t)data.len, 4), le(&out, (uint32_t)name.len, 2),
            le(&out, 0, 2);
        buf_str(&out, name);
        buf_str(&out, data);
        le(&central, 0x02014b50, 4), le(&central, 3 << 8 | 20, 2), le(&central, 20, 2), le(&central, 0, 8);
        le(&central, crc, 4), le(&central, (uint32_t)data.len, 4), le(&central, (uint32_t)data.len, 4);
        le(&central, (uint32_t)name.len, 2), le(&central, 0, 8), le(&central, (0100000 | files[i].mode) << 16, 4);
        le(&central, at, 4);
        buf_str(&central, name);
    }
    uint32_t at = (uint32_t)out.len, size = (uint32_t)central.len;
    buf_str(&out, buf_view(&central));
    le(&out, 0x06054b50, 4), le(&out, 0, 4), le(&out, (uint32_t)count, 2), le(&out, (uint32_t)count, 2);
    le(&out, size, 4), le(&out, at, 4), le(&out, 0, 2);
    buf_free(&central);
    return buf_take(&out, a);
}

Str it_tar(Arena *a, const ItFile *files, size_t count) {
    Buf out = {};
    for (size_t i = 0; i < count; i++) {
        const ItFile *f = &files[i];
        char h[512] = {};
        size_t size = f->type ? 0 : f->content.len;
        snprintf(h, 100, "%s", f->name);
        snprintf(h + 100, 8, "%07o", f->mode);
        snprintf(h + 108, 8, "%07o", 0);
        snprintf(h + 116, 8, "%07o", 0);
        snprintf(h + 124, 12, "%011zo", size);
        snprintf(h + 136, 12, "%011o", 1600000000u);
        h[156] = f->type ? f->type : '0';
        if (f->link) snprintf(h + 157, 100, "%s", f->link);
        memcpy(h + 257, "ustar", 6);
        h[263] = h[264] = '0'; // the version, two digits without a NUL
        memset(h + 148, ' ', 8);
        unsigned sum = 0;
        for (size_t k = 0; k < sizeof h; k++) sum += (unsigned char)h[k];
        snprintf(h + 148, 7, "%06o", sum);
        buf_add(&out, h, sizeof h);
        if (size) buf_add(&out, f->content.ptr, size);
        while (out.len % 512) buf_char(&out, 0);
    }
    for (int i = 0; i < 1024; i++) buf_char(&out, 0);
    return buf_take(&out, a);
}

Str it_gzip(Arena *a, Str data) {
    Buf out = {};
    buf_add(&out, "\x1f\x8b\x08\x00\x00\x00\x00\x00\x00\x03", 10);
    buf_str(&out, deflate_raw(a, data));
    le(&out, crc32(0, data.ptr, data.len), 4);
    le(&out, (uint32_t)data.len, 4);
    return buf_take(&out, a);
}

Str it_zstd(Arena *a, Str data) {
    Buf out = {};
    le(&out, 0xfd2fb528, 4);
    le(&out, 0x00, 1);   // no content size, no checksum
    le(&out, 7 << 3, 1); // a window of 128 KiB
    size_t at = 0;
    do {
        size_t n = MIN(data.len - at, (size_t)1 << 17);
        le(&out, (uint32_t)(n << 3 | (at + n == data.len)), 3);
        buf_str(&out, str_sub(data, at, at + n));
        at += n;
    } while (at < data.len);
    return buf_take(&out, a);
}

void it_write(Arena *a, Str path, Str data) {
    Err err = {};
    if (!make_dirs(a, path_dir(path), 0755, &err) || !file_write(a, path, data, 0644, &err))
        die("write: %.*s", STR_ARG(err.msg));
}

// ---- the web server -------------------------------------------------------------------------------------------------

struct ItServer {
    int fd;
    uint16_t port;
    Str root;
    Thread *thread;
    _Atomic int requests;
    _Atomic bool stop;
};

static void send_all(int fd, const char *data, size_t len) {
    while (len) {
        ssize_t n = send(fd, data, len, MSG_NOSIGNAL);
        if (n <= 0) return;
        data += n;
        len -= (size_t)n;
    }
}

static void send_head(int fd, int status, size_t length) {
    char head[256];
    int n = snprintf(head, sizeof head, "HTTP/1.1 %d X\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n", status,
                     length);
    send_all(fd, head, (size_t)n);
}

// The path says what goes wrong: /<how>/<file>. The first request of "break" and "busy" fails, later ones do not.
static void answer(ItServer *s, int fd, Str path, StrList *seen, Arena *a) {
    Str how, name;
    if (!str_cut(str_from_pos(path, 1), S("/"), &how, &name)) how = S("ok"), name = str_from_pos(path, 1);
    bool first = !strlist_has(seen, path);
    if (first) list_push(a, seen, str_dup(a, path));
    Str body = S("");
    bool found = rel_is_safe(name) && file_read(a, path_join(a, s->root, name), SIZE_MAX, &body, nullptr);
    if (str_eq(how, S("busy")) && first) {
        send_head(fd, 503, 4);
        send_all(fd, "busy", 4);
    } else if (!found || str_eq(how, S("missing"))) {
        send_head(fd, 404, 2);
        send_all(fd, "no", 2);
    } else if (str_eq(how, S("break")) && first) {
        send_head(fd, 200, body.len);
        send_all(fd, body.ptr, body.len / 2);
    } else if (str_eq(how, S("always-break"))) {
        send_head(fd, 200, body.len);
        send_all(fd, body.ptr, body.len / 2);
    } else if (str_eq(how, S("short"))) { // says less than the lock does, honestly
        send_head(fd, 200, body.len / 2);
        send_all(fd, body.ptr, body.len / 2);
    } else if (str_eq(how, S("long"))) {
        size_t extra = 200 * 1024;
        send_head(fd, 200, body.len + extra);
        send_all(fd, body.ptr, body.len);
        char *zeros = arena_alloc(a, extra);
        send_all(fd, zeros, extra);
    } else if (str_eq(how, S("wrong"))) {
        char *changed = str_c(a, body);
        if (body.len) changed[body.len / 2] ^= 1;
        send_head(fd, 200, body.len);
        send_all(fd, changed, body.len);
    } else if (str_eq(how, S("stall"))) {
        send_head(fd, 200, body.len);
        send_all(fd, body.ptr, body.len / 2);
        for (int i = 0; i < 200 && !s->stop; i++) sleep_ms(50);
    } else {
        send_head(fd, 200, body.len);
        send_all(fd, body.ptr, body.len);
    }
}

typedef struct Client {
    ItServer *s;
    int fd;
    Str path;
} Client;

static void serve(void *arg) {
    ItServer *s = arg;
    Arena *a = arena_new();
    StrList seen = {};
    while (!s->stop) {
        int fd = accept4(s->fd, nullptr, nullptr, SOCK_CLOEXEC);
        if (fd < 0) continue;
        char head[4096];
        size_t len = 0;
        ssize_t n;
        while (len < sizeof head - 1 && (n = recv(fd, head + len, sizeof head - 1 - len, 0)) > 0) {
            len += (size_t)n;
            head[len] = 0;
            if (strstr(head, "\r\n\r\n")) break;
        }
        Str line = {head, len}, method, rest, path, version;
        if (!s->stop && str_cut(line, S(" "), &method, &rest) && str_cut(rest, S(" "), &path, &version)) {
            s->requests++;
            answer(s, fd, str_dup(a, path), &seen, a);
        }
        shutdown(fd, SHUT_RDWR);
        close(fd);
    }
    arena_free(a);
}

ItServer *it_serve(Arena *a, Str root) {
    ItServer *s = NEW(a, ItServer);
    Err err = {};
    s->fd = tcp_listen(a, S("127.0.0.1"), 0, &err);
    if (s->fd < 0) die("listen: %.*s", STR_ARG(err.msg));
    int flags = fcntl(s->fd, F_GETFL);
    fcntl(s->fd, F_SETFL, flags & ~O_NONBLOCK);
    s->port = socket_port(s->fd);
    s->root = root;
    s->thread = thread_start("it-server", serve, s);
    return s;
}

const char *it_url(Arena *a, const ItServer *s, const char *how) {
    return str_c(a, str_fmt(a, "http://127.0.0.1:%u/%s", s->port, how));
}

int it_requests(const ItServer *s) { return s->requests; }

void it_stop(ItServer *s) {
    s->stop = true;
    Arena *a = arena_new();
    Err err = {};
    Conn *wake = conn_dial(a, S("127.0.0.1"), s->port, false, 1000, nullptr, &err);
    if (wake) conn_close(wake);
    thread_join(s->thread);
    close(s->fd);
    arena_free(a);
}
