// Installing wheels into an environment without pip: the files go where the environment's own Python says, scripts
// get its interpreter and entry points become scripts, as the wheel specification has it.
#include "codec/codec.h"
#include "sims/parts.h"

#include <errno.h>
#include <fcntl.h>
#include <locale.h>
#include <unistd.h>
#include <wctype.h>

#define INSPECT_TIMEOUT_MS (60 * 1000)
#define MAX_FILE_BYTES ((size_t)1 << 30) // of one file in a wheel

static const char INSPECT[] =
    "import json, sysconfig\n"
    "p = sysconfig.get_paths()\n"
    "print(json.dumps({k: p[k] for k in ('purelib', 'platlib', 'scripts', 'include', 'data')}))\n";

bool python_schemes(Arena *a, Str prefix, const StrMap *env, Cancel *cancel, Schemes *out, Err *err) {
    Str python = path_join(a, prefix, S("bin/python"));
    if (!file_exists(python))
        return err_pypi(a, err, S("the environment has no `bin/python`; add `python` to the entry's `specs`"));
    ProcSpec spec = {
        .env = env, .in = FD_NULL, .out = FD_PIPE, .err = FD_PIPE, .die_with_parent = true, .own_group = true};
    list_push(a, &spec.argv, python);
    list_push(a, &spec.argv, S("-c"));
    list_push(a, &spec.argv, str_from(INSPECT));
    ProcResult r = {};
    Err why = {};
    if (!proc_run(a, spec, (ProcLimits){.timeout_ms = INSPECT_TIMEOUT_MS, .cancel = cancel}, &r, &why))
        return err_pypi(a, err, str_fmt(a, "cannot run the environment's Python: %.*s", STR_ARG(why.msg)));
    if (r.timed_out) return err_pypi(a, err, S("the environment's Python did not answer within 60 s"));
    if (r.cancelled) return err_pypi(a, err, S("asking the environment's Python was cancelled"));
    if (r.exit_code != 0)
        return err_pypi(a, err,
                        str_fmt(a, "the environment's Python failed: %.*s", STR_ARG(str_trim(utf8_lossy(a, r.err)))));
    Json v;
    if (!json_parse(a, r.out, &v, &why))
        return err_pypi(a, err,
                        str_fmt(a, "the environment's Python gave an unexpected answer: %.*s", STR_ARG(why.msg)));
    struct {
        const char *name;
        Str *path;
    } paths[] = {{"purelib", &out->purelib},
                 {"platlib", &out->platlib},
                 {"scripts", &out->scripts},
                 {"include", &out->include},
                 {"data", &out->data}};
    for (size_t i = 0; i < COUNT_OF(paths); i++) {
        *paths[i].path = json_str(json_get(&v, paths[i].name));
        if (!str_is_some(*paths[i].path))
            return err_pypi(a, err, S("the environment's Python gave an unexpected answer: a path is missing"));
    }
    return true;
}

// ---- entry points ---------------------------------------------------------------------------------------------------

// Dot-separated words of letters, digits and "_", in any language.
static bool dotted_name(Str s, locale_t utf8) {
    if (!s.len) return false;
    size_t part = 0;
    for (size_t pos = 0; pos < s.len;) {
        uint32_t c = utf8_next(s, &pos);
        if (c == '.') {
            if (!part) return false;
            part = 0;
        } else if (c == '_' || (utf8 ? iswalnum_l((wint_t)c, utf8) : c < 128 && iswalnum((wint_t)c))) {
            part++;
        } else {
            return false;
        }
    }
    return part > 0;
}

Str console_script_text(Arena *a, Str python, Str target) {
    Str module, attribute;
    ptrdiff_t bracket = str_find_char(target, '[');
    if (bracket >= 0) target = str_sub(target, 0, (size_t)bracket);
    if (!str_cut(str_trim(target), S(":"), &module, &attribute)) return STR_NONE;
    module = str_trim(module);
    attribute = str_trim(attribute);
    locale_t utf8 = newlocale(LC_CTYPE_MASK, "C.UTF-8", (locale_t)0);
    bool valid = dotted_name(module, utf8) && dotted_name(attribute, utf8);
    if (utf8) freelocale(utf8);
    if (!valid) return STR_NONE;
    Str head, rest;
    str_cut(attribute, S("."), &head, &rest);
    return str_fmt(a, "#!%.*s\nimport sys\nfrom %.*s import %.*s\nif __name__ == \"__main__\":\n    sys.exit(%.*s())\n",
                   STR_ARG(python), STR_ARG(module), STR_ARG(head), STR_ARG(attribute));
}

void console_scripts(Arena *a, Str text, ConsoleScripts *out) {
    *out = (ConsoleScripts){};
    Str line, name, target;
    bool in_scripts = false;
    while (str_next_line(&text, &line)) {
        line = str_trim(line);
        if (str_starts(line, S("["))) {
            in_scripts = str_eq(line, S("[console_scripts]")) || str_eq(line, S("[gui_scripts]"));
            continue;
        }
        if (!in_scripts || !line.len || line.ptr[0] == '#' || line.ptr[0] == ';') continue;
        if (!str_cut(line, S("="), &name, &target)) continue;
        name = str_trim(name);
        if (name.len && str_find_char(name, '/') < 0) list_push(a, out, (ConsoleScript){name, str_trim(target)});
    }
}

// ---- unpacking ------------------------------------------------------------------------------------------------------

typedef struct Unpack {
    Arena *a;
    Str wheel, prefix;
    int root;
} Unpack;

static bool bad(Unpack *u, Err *err, const char *what, Str detail) {
    return err_pypi(
        u->a, err,
        str_fmt(u->a, "the wheel %.*s %s%.*s%s", STR_ARG(u->wheel), what, STR_ARG(detail), detail.len ? "`" : ""));
}

// A relative path without "." parts; false when it climbs, starts at the root or holds a NUL.
static bool clean(Arena *a, Str path, Str *out) {
    if (!path.len || path.ptr[0] == '/' || memchr(path.ptr, 0, path.len)) return false;
    Buf b = {};
    Str rest = path, part;
    bool ok = true;
    while (ok && str_next_split(&rest, '/', &part)) {
        if (!part.len || str_eq(part, S("."))) continue;
        ok = !str_eq(part, S(".."));
        if (b.len) buf_char(&b, '/');
        buf_str(&b, part);
    }
    ok = ok && b.len > 0;
    if (ok)
        *out = buf_take(&b, a);
    else
        buf_free(&b);
    return ok;
}

// Writes a file of the environment; nothing outside of it, whatever the folders the interpreter named.
static bool write_file(Unpack *u, Str path, Str data, mode_t mode, Err *err) {
    Str inside = str_fmt(u->a, "%.*s/", STR_ARG(u->prefix)), rel;
    if (!str_starts(path, inside) || !clean(u->a, str_from_pos(path, inside.len), &rel))
        return err_pypi(u->a, err,
                        str_fmt(u->a, "the wheel %.*s would write `%.*s`, outside the environment", STR_ARG(u->wheel),
                                STR_ARG(path)));
    int fd = beneath_create(u->a, u->root, rel, mode);
    bool ok = fd >= 0 && write_all(fd, data.ptr, data.len);
    ok = ok || err_io_at(u->a, err, path, errno);
    if (fd >= 0) close(fd);
    return ok;
}

// "#!python" and "#!pythonw" first lines get the environment's Python.
static Str with_python(Arena *a, Str data, Str python) {
    if (!str_starts(data, S("#!python"))) return data;
    ptrdiff_t end = str_find_char(data, '\n');
    Str rest = str_from_pos(data, end < 0 ? data.len : (size_t)end);
    return str_fmt(a, "#!%.*s%.*s", STR_ARG(python), STR_ARG(rest));
}

typedef struct Layout {
    const Schemes *schemes;
    Str name, root, data_dir, python;
} Layout;

// Where one member of the wheel goes, and whether it is a script.
static bool destination(Unpack *u, const Layout *l, Str entry, Str *target, bool *script, Err *err) {
    Str rel;
    *script = false;
    if (!clean(u->a, entry, &rel)) {
        return err_pypi(u->a, err,
                        str_fmt(u->a, "the wheel %.*s has an unsafe path `%.*s`", STR_ARG(u->wheel), STR_ARG(entry)));
    }
    if (!str_starts(rel, l->data_dir)) {
        *target = path_join(u->a, l->root, rel);
        return true;
    }
    Str scheme, path;
    if (!str_cut(str_from_pos(rel, l->data_dir.len), S("/"), &scheme, &path))
        return bad(u, err, "has a stray file `", rel);
    Str base;
    if (str_eq(scheme, S("purelib")))
        base = l->schemes->purelib;
    else if (str_eq(scheme, S("platlib")))
        base = l->schemes->platlib;
    else if (str_eq(scheme, S("scripts")))
        base = l->schemes->scripts, *script = true;
    else if (str_eq(scheme, S("headers")))
        base = path_join(u->a, l->schemes->include, l->name);
    else if (str_eq(scheme, S("data")))
        base = l->schemes->data;
    else
        return bad(u, err, "uses an unknown scheme `", scheme);
    *target = path_join(u->a, base, path);
    return true;
}

static bool member_text(Unpack *u, Arena *a, const Zip *zip, const ZipEntry *e, Str *out, Err *err) {
    Err why = {};
    if (zip_read(a, zip, e, MAX_FILE_BYTES, out, &why)) return true;
    return err_pypi(u->a, err,
                    str_fmt(u->a, "the wheel %.*s is damaged at `%.*s`: %.*s", STR_ARG(u->wheel), STR_ARG(e->name),
                            STR_ARG(why.msg)));
}

static bool unpack_member(Unpack *u, const Layout *l, const Zip *zip, const ZipEntry *e, Err *err) {
    if (str_ends(e->name, S("/"))) return true;
    Str target = STR_NONE;
    bool script = false;
    if (!destination(u, l, e->name, &target, &script, err)) return false;
    Arena *scratch = arena_new();
    Str data;
    bool ok = member_text(u, scratch, zip, e, &data, err);
    mode_t mode = e->mode ? e->mode & 0777 : 0644;
    if (ok && script) {
        data = with_python(scratch, data, l->python);
        mode = 0755;
    }
    ok = ok && write_file(u, target, data, mode, err);
    arena_free(scratch);
    return ok;
}

// The scripts of dist-info/entry_points.txt.
static bool scripts_of(Unpack *u, const Layout *l, Str dist_info, Err *err) {
    Str path = path_join(u->a, path_join(u->a, l->root, dist_info), S("entry_points.txt")), text;
    if (!file_read(u->a, path, 1 << 22, &text, nullptr)) return true;
    ConsoleScripts scripts;
    console_scripts(u->a, text, &scripts);
    list_for(ConsoleScript, s, &scripts) {
        Str body = console_script_text(u->a, l->python, s->target);
        if (!str_is_some(body) || !rel_is_safe(s->name))
            return err_pypi(u->a, err,
                            str_fmt(u->a, "the wheel %.*s has a bad entry point `%.*s = %.*s`", STR_ARG(u->wheel),
                                    STR_ARG(s->name), STR_ARG(s->target)));
        if (!write_file(u, path_join(u->a, l->schemes->scripts, s->name), body, 0755, err)) return false;
    }
    return true;
}

// The .dist-info folder holds the WHEEL file; its stem names the .data folder too.
static bool unpack_wheel(Unpack *u, const Zip *zip, Str name, const Schemes *schemes, Err *err) {
    Str dist_info = STR_NONE;
    const ZipEntry *meta = nullptr;
    list_for(ZipEntry, e, &zip->entries) {
        Str dir, file;
        if (str_cut(e->name, S("/"), &dir, &file) && str_ends(dir, S(".dist-info")) && str_eq(file, S("WHEEL"))) {
            dist_info = dir;
            meta = e;
            break;
        }
    }
    if (!meta) return bad(u, err, "has no .dist-info/WHEEL", S(""));
    Str text, line;
    if (!member_text(u, u->a, zip, meta, &text, err)) return false;
    bool pure = false;
    while (str_next_line(&text, &line)) pure = pure || str_eq_nocase(str_trim(line), S("Root-Is-Purelib: true"));
    Layout l = {.schemes = schemes,
                .name = name,
                .root = pure ? schemes->purelib : schemes->platlib,
                .data_dir = str_fmt(u->a, "%.*s.data/", STR_ARG(str_sub(dist_info, 0, dist_info.len - 10))),
                .python = path_join(u->a, u->prefix, S("bin/python"))};
    list_for(ZipEntry, e, &zip->entries) if (!unpack_member(u, &l, zip, e, err)) return false;
    Str installer = path_join(u->a, path_join(u->a, l.root, dist_info), S("INSTALLER"));
    return write_file(u, installer, S("physical-server\n"), 0644, err) && scripts_of(u, &l, dist_info, err);
}

bool wheel_install(Arena *a, Str wheel, Str name, const Schemes *s, Str prefix, Err *err) {
    Unpack u = {.a = a, .wheel = wheel, .prefix = prefix, .root = -1};
    Err why = {};
    if (!make_dirs(a, prefix, 0777, &why)) return err_io_at(a, err, prefix, why.kind);
    int file = open(str_c(a, wheel), O_RDONLY | O_CLOEXEC);
    if (file < 0) return err_io_at(a, err, wheel, errno);
    Zip zip;
    bool ok = zip_open_fd(a, file, &zip, &why) ||
              err_pypi(a, err, str_fmt(a, "the wheel %.*s cannot be opened: %.*s", STR_ARG(wheel), STR_ARG(why.msg)));
    if (ok) {
        u.root = open(str_c(a, prefix), O_PATH | O_DIRECTORY | O_CLOEXEC);
        ok = (u.root >= 0 || err_io_at(a, err, prefix, errno)) && unpack_wheel(&u, &zip, name, s, err);
    }
    if (u.root >= 0) close(u.root);
    close(file);
    return ok;
}
