// Reads the meshes on the plate from a project 3MF, a zip of XML files. It can come from any model an agent sliced, so
// every size and index in it is checked and what it may unpack to is limited.
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <unistd.h>

#include "base/os.h"
#include "base/text.h"
#include "workers/internal.h"

#define ROOT_MODEL "3D/3dmodel.model"
// Components may nest; a file that nests deeper (or in a circle) is refused.
#define MAX_DEPTH 8
// Limits on what a project may unpack to, so a hostile model cannot exhaust the server's memory or time.
#define MAX_XML_BYTES ((size_t)2 << 30)       // one file
#define MAX_TOTAL_XML_BYTES ((size_t)4 << 30) // all files
#define MAX_TRIANGLES 20000000
#define MAX_PLACEMENTS 1000000

// An object placed somewhere: a component of another object, or an item on the plate.
typedef struct Placed {
    Str path; // the file the object is in; none: the same one
    Str id;
    float transform[12]; // three rows of the linear part, then the translation
} Placed;
typedef LIST(Placed) PlacedList;

typedef struct V {
    float v[3];
} V;
typedef struct T {
    uint32_t v[3];
} T;

typedef struct Object {
    Str id;
    bool solid; // false for modifiers and support blockers, which do not print
    LIST(V) vertices;
    LIST(T) triangles;
    PlacedList components;
} Object;

typedef struct ModelFile {
    Str path;
    LIST(Object) objects;
    Index *by_id;
    PlacedList items;
} ModelFile;

typedef struct Project {
    Arena *a;    // where the error goes
    Arena *keep; // the parsed meshes
    Err *err;
    Zip zip;
    LIST(ModelFile) files;
    size_t xml_bytes, vertices, triangles, placements;
    Buf out; // Triangle
} Project;

static bool too_many_triangles(Project *p) {
    return fail(p->a, p->err, WORKER_OTHER, "the model has over %d triangles", MAX_TRIANGLES);
}

static Str local_name(Str name) {
    ptrdiff_t colon = str_find_char(name, ':');
    return colon < 0 ? name : str_from_pos(name, (size_t)colon + 1);
}

// The first attribute whose name, without its prefix, is `name`.
static Str attr(const Xml *x, const char *name) {
    Str wanted = str_from(name);
    list_for(const XmlAttr, at, &x->attrs) if (str_eq(local_name(at->name), wanted)) return at->value;
    return STR_NONE;
}

// Three numeric attributes, in one pass: a model has millions of these.
static bool three(const Xml *x, const char *const names[3], Str out[3]) {
    out[0] = out[1] = out[2] = STR_NONE;
    list_for(const XmlAttr, at, &x->attrs) {
        for (int i = 0; i < 3; i++)
            if (str_eq(at->name, str_from(names[i]))) out[i] = str_trim(at->value);
    }
    return str_is_some(out[0]) && str_is_some(out[1]) && str_is_some(out[2]);
}

static bool read_vertex(const Xml *x, V *out) {
    static const char *const names[3] = {"x", "y", "z"};
    Str text[3];
    return three(x, names, text) && str_to_f32(text[0], &out->v[0]) && str_to_f32(text[1], &out->v[1]) &&
           str_to_f32(text[2], &out->v[2]);
}

static bool read_triangle(const Xml *x, T *out) {
    static const char *const names[3] = {"v1", "v2", "v3"};
    Str text[3];
    if (!three(x, names, text)) return false;
    for (int i = 0; i < 3; i++) {
        uint64_t v;
        if (!str_to_u64(text[i], &v) || v > UINT32_MAX) return false;
        out->v[i] = (uint32_t)v;
    }
    return true;
}

static bool read_placed(Project *p, const Xml *x, Placed *out) {
    static const float identity[12] = {1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0};
    memcpy(out->transform, identity, sizeof identity);
    Str text = attr(x, "transform");
    if (str_is_some(text)) {
        Str rest = text, word;
        size_t n = 0;
        while (str_next_word(&rest, &word)) {
            if (n == 12 || !str_to_f32(word, &out->transform[n])) return false;
            n++;
        }
        if (n != 12) return false;
    }
    Str path = attr(x, "path");
    while (str_is_some(path) && str_starts(path, S("/"))) path = str_from_pos(path, 1);
    out->path = str_is_some(path) ? str_dup(p->keep, path) : STR_NONE;
    Str id = attr(x, "objectid");
    if (!str_is_some(id)) return false;
    out->id = str_dup(p->keep, id);
    return true;
}

static void add_object(Project *p, ModelFile *m, const Object *object) {
    size_t at;
    if (index_get(m->by_id, object->id, &at)) {
        m->objects.items[at] = *object; // the last of equal ids wins
        return;
    }
    index_put(m->by_id, object->id, m->objects.len);
    list_push(p->keep, &m->objects, *object);
}

static bool parse_model(Project *p, Str xml_text, Arena *scratch, ModelFile *m) {
    Xml *x = NEW(scratch, Xml);
    xml_open(x, scratch, xml_text);
    Object current = {};
    bool open = false;
    const char *bad = nullptr;
    while (!bad) {
        XmlEvent event = xml_next(x);
        if (event == XML_EOF) return true;
        if (event == XML_ERROR)
            return fail(p->a, p->err, WORKER_OTHER, "%.*s in the project 3MF is malformed: %.*s", STR_ARG(m->path),
                        STR_ARG(x->err.msg));
        if (event == XML_TEXT) continue;
        Str name = local_name(x->name);
        if (event == XML_END) {
            if (open && str_eq(name, S("object"))) add_object(p, m, &current);
            if (str_eq(name, S("object"))) open = false;
        } else if (str_eq(name, S("object")) && event == XML_START) {
            Str kind = attr(x, "type"), id = attr(x, "id");
            current = (Object){.solid = !str_is_some(kind) || str_eq(kind, S("model"))};
            current.id = str_dup(p->keep, id);
            open = true;
            if (!str_is_some(id)) bad = "object";
        } else if (str_eq(name, S("vertex")) && open) {
            V v;
            if (!read_vertex(x, &v))
                bad = "vertex";
            else if (++p->vertices > 3 * (size_t)MAX_TRIANGLES)
                return too_many_triangles(p);
            else
                list_push(p->keep, &current.vertices, v);
        } else if (str_eq(name, S("triangle")) && open) {
            T t;
            if (!read_triangle(x, &t))
                bad = "triangle";
            else if (++p->triangles > MAX_TRIANGLES)
                return too_many_triangles(p);
            else
                list_push(p->keep, &current.triangles, t);
        } else if (str_eq(name, S("component")) && open) {
            Placed placed;
            if (!read_placed(p, x, &placed))
                bad = "component";
            else
                list_push(p->keep, &current.components, placed);
        } else if (str_eq(name, S("item")) && !str_eq(attr(x, "printable"), S("0"))) {
            Placed placed;
            if (!read_placed(p, x, &placed))
                bad = "item";
            else
                list_push(p->keep, &m->items, placed);
        }
    }
    return fail(p->a, p->err, WORKER_OTHER, "%.*s in the project 3MF is malformed: %s", STR_ARG(m->path), bad);
}

static const ModelFile *find_file(const Project *p, Str path) {
    list_for(const ModelFile, f, &p->files) if (str_eq(f->path, path)) return f;
    return nullptr;
}

static bool parse_file(Project *p, Str path) {
    const ZipEntry *entry = zip_find(&p->zip, path);
    Arena *scratch = arena_new(); // the XML text and what parsing it needs
    Str text;
    Err err = {};
    size_t left = MAX_TOTAL_XML_BYTES - p->xml_bytes;
    if (entry && entry->size > MIN(left, MAX_XML_BYTES)) {
        arena_free(scratch);
        return fail(p->a, p->err, WORKER_OTHER, "%.*s in the project 3MF is too large", STR_ARG(path));
    }
    if (!entry) {
        arena_free(scratch);
        return fail(p->a, p->err, WORKER_OTHER, "the project 3MF has no %.*s", STR_ARG(path));
    }
    if (!zip_read(scratch, &p->zip, entry, MAX_XML_BYTES, &text, &err)) {
        fail(p->a, p->err, WORKER_OTHER, "%.*s in the project 3MF is malformed: %.*s", STR_ARG(path), STR_ARG(err.msg));
        arena_free(scratch);
        return false;
    }
    p->xml_bytes += text.len;
    ModelFile m = {.path = str_dup(p->keep, path), .by_id = index_new(p->keep, 16)};
    bool ok = parse_model(p, text, scratch, &m);
    arena_free(scratch);
    if (ok) list_push(p->keep, &p->files, m);
    return ok;
}

// The files a model names: components say where their meshes are.
static void want(Project *p, StrList *wanted, const ModelFile *m) {
    list_for(const Object, o, &m->objects) {
        list_for(const Placed, c, &o->components) if (str_is_some(c->path)) list_push(p->keep, wanted, c->path);
    }
    list_for(const Placed, item, &m->items) if (str_is_some(item->path)) list_push(p->keep, wanted, item->path);
}

static void apply(const float t[12], float v[3]) {
    float out[3];
    for (int i = 0; i < 3; i++) out[i] = v[0] * t[i] + v[1] * t[3 + i] + v[2] * t[6 + i] + t[9 + i];
    memcpy(v, out, sizeof out);
}

// The transforms around an object, outermost first.
typedef struct Chain {
    const float *items[MAX_DEPTH];
    int len;
} Chain;

static bool place(Project *p, Str file, const Placed *placed, Chain *outer) {
    if (outer->len >= MAX_DEPTH)
        return fail(p->a, p->err, WORKER_OTHER, "the project 3MF nests its objects too deeply");
    if (str_is_some(placed->path)) file = placed->path;
    const ModelFile *m = find_file(p, file);
    size_t at;
    if (!m || !index_get(m->by_id, placed->id, &at))
        return fail(p->a, p->err, WORKER_OTHER, "the project 3MF has no object %.*s in %.*s", STR_ARG(placed->id),
                    STR_ARG(file));
    const Object *object = &m->objects.items[at];
    if (++p->placements > MAX_PLACEMENTS)
        return fail(p->a, p->err, WORKER_OTHER, "the project 3MF places too many objects");
    if (!object->solid) return true;
    // Placed triangles count against the limit whether or not they end up finite, so the work is bounded.
    if (object->triangles.len > MAX_TRIANGLES - p->triangles) return too_many_triangles(p);
    p->triangles += object->triangles.len;
    outer->items[outer->len++] = placed->transform;
    list_for(const T, t, &object->triangles) {
        Triangle corners;
        bool finite = true;
        for (int k = 0; k < 3; k++) {
            if (t->v[k] >= object->vertices.len)
                return fail(p->a, p->err, WORKER_OTHER, "a triangle of the project 3MF has no such vertex");
            memcpy(corners.v[k], object->vertices.items[t->v[k]].v, sizeof corners.v[k]);
            // Innermost first.
            for (int i = outer->len; i-- > 0;) apply(outer->items[i], corners.v[k]);
            for (int i = 0; i < 3; i++) finite = finite && isfinite(corners.v[k][i]);
        }
        if (finite) buf_add(&p->out, &corners, sizeof corners);
    }
    list_for(const Placed, c, &object->components) if (!place(p, file, c, outer)) return false;
    outer->len--;
    return true;
}

static bool read_project(Project *p) {
    if (!parse_file(p, S(ROOT_MODEL))) return false;
    StrList wanted = {};
    want(p, &wanted, &p->files.items[0]);
    while (wanted.len) {
        Str path = wanted.items[--wanted.len];
        if (find_file(p, path)) continue;
        // Each entry of the zip is read at most once, which bounds the number of files.
        if (!parse_file(p, path)) return false;
        want(p, &wanted, &p->files.items[p->files.len - 1]);
    }
    p->triangles = 0; // from here: the triangles placed on the plate
    PlacedList items = p->files.items[0].items;
    list_for(const Placed, item, &items) {
        Chain chain = {};
        if (!place(p, S(ROOT_MODEL), item, &chain)) return false;
    }
    if (p->out.len == 0) return fail(p->a, p->err, WORKER_OTHER, "the project 3MF has no mesh on the plate");
    return true;
}

bool project_triangles(Arena *a, Str path, Triangles *out, Err *err) {
    int fd = open(str_c(a, path), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        Str why = os_error(a, errno);
        return fail(a, err, WORKER_OTHER, "no project 3MF: %.*s", STR_ARG(why));
    }
    Project p = {.a = a, .keep = arena_new(), .err = err};
    Err zip_err = {};
    bool ok = zip_open_fd(p.keep, fd, &p.zip, &zip_err);
    if (!ok) fail(a, err, WORKER_OTHER, "the project 3MF is unreadable: %.*s", STR_ARG(zip_err.msg));
    ok = ok && read_project(&p);
    if (ok) {
        out->len = p.out.len / sizeof(Triangle);
        out->items = arena_copy(a, p.out.ptr, p.out.len);
    }
    buf_free(&p.out);
    arena_free(p.keep);
    close(fd);
    return ok;
}
