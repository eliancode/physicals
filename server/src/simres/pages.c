// SimResult as JSON: the stored form (simres_write) and the pages the card fetches one by one (simres_pages), so that a
// large result stays usable. Both write the same header parts with the same functions.
//
// Page 0 is the header: everything except the bulk arrays. Every page has `kind: "simulation"` and `next_page` (null on
// the last). The later pages carry `chunks`, each one a slice of one bulk array:
//
//   what          keys                          data
//   positions     object, start                 x, y, z per vertex, from vertex start / 3
//   triangles     object, start                 vertex indices, three per triangle
//   strips        object, start                 for line objects: the first vertex of each polyline, then the count
//   displacement  object, step, start           x, y, z per vertex
//   values        object, field, step, start    one value per vertex
//   poses         body, start                   x, y, z, qw, qx, qy, qz per step, from step start / 7
//   particles     set, step, start              x, y, z per particle
//
// `start` is the index in the full array where `data` begins. Geometry comes first, then displacements, then values and
// poses, so the card can draw the shape before the values arrive.
#include "simres/simres.h"

static const char *const ROLE_NAMES[] = {"part", "section", "streamlines", "lines", "context", "body"};
static const char *const SHAPE_NAMES[] = {"box", "sphere", "capsule", "cylinder", "mesh"};

// ---- writing --------------------------------------------------------------------------------------------------------
static void key(JsonWriter *w, const char *name) { jw_key(w, str_from(name)); }

// An unset string is an empty one here: the format has no optional strings.
static void text(JsonWriter *w, const char *name, Str value) {
    key(w, name);
    jw_str(w, str_is_some(value) ? value : S(""));
}

static void number(JsonWriter *w, const char *name, double value) {
    key(w, name);
    jw_f64(w, value);
}

static void count(JsonWriter *w, const char *name, size_t value) {
    key(w, name);
    jw_u64(w, value);
}

static void doubles(JsonWriter *w, const double *v, size_t n) {
    jw_arr(w);
    for (size_t i = 0; i < n; i++) jw_f64(w, v[i]);
    jw_arr_end(w);
}

static void floats(JsonWriter *w, const float *v, size_t n) {
    jw_arr(w);
    for (size_t i = 0; i < n; i++) jw_f32(w, v[i]);
    jw_arr_end(w);
}

static void integers(JsonWriter *w, const uint32_t *v, size_t n) {
    jw_arr(w);
    for (size_t i = 0; i < n; i++) jw_u64(w, v[i]);
    jw_arr_end(w);
}

static void float_steps(JsonWriter *w, const F32Steps *steps) {
    jw_arr(w);
    list_for(F32List, s, steps) floats(w, s->items, s->len);
    jw_arr_end(w);
}

static void write_times_and_box(JsonWriter *w, const SimResult *r) {
    key(w, "times");
    doubles(w, r->times.items, r->times.len);
    text(w, "time_unit", r->time_unit);
    key(w, "bbox");
    jw_obj(w);
    key(w, "min");
    doubles(w, r->bbox.min.v, 3);
    key(w, "max");
    doubles(w, r->bbox.max.v, 3);
    jw_obj_end(w);
}

static void write_fields(JsonWriter *w, const SimResult *r) {
    key(w, "fields");
    jw_arr(w);
    list_for(FieldInfo, f, &r->fields) {
        jw_obj(w);
        text(w, "name", f->name);
        text(w, "label", f->label);
        text(w, "unit", f->unit);
        key(w, "range");
        doubles(w, f->range.v, 2);
        key(w, "step_ranges");
        jw_arr(w);
        list_for(Range, range, &f->step_ranges) doubles(w, range->v, 2);
        jw_arr_end(w);
        jw_obj_end(w);
    }
    jw_arr_end(w);
}

static void write_shape(JsonWriter *w, const BodyShape *s) {
    key(w, "shape");
    jw_obj(w);
    text(w, "type", str_from(SHAPE_NAMES[s->kind]));
    switch (s->kind) {
    case SHAPE_BOX:
        key(w, "size");
        doubles(w, s->size, 3);
        break;
    case SHAPE_SPHERE: number(w, "radius", s->radius); break;
    case SHAPE_CAPSULE:
    case SHAPE_CYLINDER:
        number(w, "radius", s->radius);
        number(w, "length", s->length);
        break;
    case SHAPE_MESH: count(w, "object", s->object); break;
    }
    jw_obj_end(w);
}

static void write_series_and_notes(JsonWriter *w, const SimResult *r) {
    key(w, "series");
    jw_arr(w);
    list_for(Plot, s, &r->series) {
        jw_obj(w);
        text(w, "name", s->name);
        text(w, "x_label", s->x_label);
        text(w, "x_unit", s->x_unit);
        text(w, "y_label", s->y_label);
        text(w, "y_unit", s->y_unit);
        key(w, "x");
        doubles(w, s->x.items, s->x.len);
        key(w, "y");
        doubles(w, s->y.items, s->y.len);
        jw_obj_end(w);
    }
    jw_arr_end(w);
    key(w, "notes");
    jw_arr(w);
    list_for(Str, note, &r->notes) jw_str(w, *note);
    jw_arr_end(w);
}

static void write_object(JsonWriter *w, const Object *o) {
    jw_obj(w);
    text(w, "name", o->name);
    text(w, "role", str_from(ROLE_NAMES[o->role]));
    key(w, "positions");
    floats(w, o->positions.items, o->positions.len);
    key(w, "triangles");
    integers(w, o->triangles.items, o->triangles.len);
    key(w, "strips");
    integers(w, o->strips.items, o->strips.len);
    key(w, "values");
    jw_obj(w);
    list_for(FieldValues, f, &o->values) {
        jw_key(w, f->key);
        float_steps(w, &f->steps);
    }
    jw_obj_end(w);
    key(w, "displacement");
    float_steps(w, &o->displacement);
    jw_obj_end(w);
}

void simres_write(JsonWriter *w, const SimResult *r) {
    jw_obj(w);
    text(w, "format", r->format);
    count(w, "version", r->version);
    write_times_and_box(w, r);
    key(w, "objects");
    jw_arr(w);
    list_for(Object, o, &r->objects) write_object(w, o);
    jw_arr_end(w);
    write_fields(w, r);
    key(w, "bodies");
    jw_arr(w);
    list_for(Body, b, &r->bodies) {
        jw_obj(w);
        text(w, "name", b->name);
        write_shape(w, &b->shape);
        key(w, "poses");
        floats(w, b->poses.items, b->poses.len);
        jw_obj_end(w);
    }
    jw_arr_end(w);
    key(w, "particles");
    jw_arr(w);
    list_for(ParticleSet, p, &r->particles) {
        jw_obj(w);
        text(w, "name", p->name);
        number(w, "radius", p->radius);
        key(w, "positions");
        float_steps(w, &p->positions);
        jw_obj_end(w);
    }
    jw_arr_end(w);
    write_series_and_notes(w, r);
    jw_obj_end(w);
}

// ---- pages ----------------------------------------------------------------------------------------------------------
// One slice of a bulk array: `floats` or `ints`.
typedef struct Chunk {
    const char *what, *owner; // owner: the key of the index, "object", "body" or "set"
    size_t index, step, start, len;
    bool has_step;
    Str field; // STR_NONE: no "field" key
    const float *floats;
    const uint32_t *ints;
} Chunk;
typedef LIST(Chunk) ChunkList;

// Long arrays are split so that no chunk is bigger than a page. An empty array still gets its chunk.
static void add(Arena *a, ChunkList *out, Chunk whole) {
    size_t total = whole.len, start = 0;
    do {
        Chunk c = whole;
        c.start = start;
        c.len = MIN(total - start, PAGE_NUMBERS);
        if (c.floats && start) c.floats += start;
        if (c.ints && start) c.ints += start;
        list_push(a, out, c);
        start += c.len;
    } while (start < total);
}

static void add_steps(Arena *a, ChunkList *out, Chunk head, const F32Steps *steps) {
    head.has_step = true;
    for (size_t s = 0; s < steps->len; s++) {
        head.step = s;
        head.floats = steps->items[s].items;
        head.len = steps->items[s].len;
        add(a, out, head);
    }
}

static void collect(Arena *a, const SimResult *r, ChunkList *out) {
    for (size_t i = 0; i < r->objects.len; i++) {
        const Object *o = &r->objects.items[i];
        Chunk head = {.owner = "object", .index = i};
        Chunk c = head;
        c.what = "positions", c.floats = o->positions.items, c.len = o->positions.len;
        add(a, out, c);
        if (o->triangles.len) {
            c = head;
            c.what = "triangles", c.ints = o->triangles.items, c.len = o->triangles.len;
            add(a, out, c);
        }
        if (o->strips.len) {
            c = head;
            c.what = "strips", c.ints = o->strips.items, c.len = o->strips.len;
            add(a, out, c);
        }
    }
    for (size_t i = 0; i < r->objects.len; i++)
        add_steps(a, out, (Chunk){.what = "displacement", .owner = "object", .index = i},
                  &r->objects.items[i].displacement);
    list_for(FieldInfo, f, &r->fields) {
        for (size_t i = 0; i < r->objects.len; i++) {
            list_for(FieldValues, v, &r->objects.items[i].values) {
                if (!str_eq(v->key, f->name)) continue;
                Str field = str_is_some(f->name) ? f->name : S("");
                add_steps(a, out, (Chunk){.what = "values", .owner = "object", .index = i, .field = field}, &v->steps);
                break;
            }
        }
    }
    for (size_t i = 0; i < r->bodies.len; i++) {
        const F32List *poses = &r->bodies.items[i].poses;
        add(a, out, (Chunk){.what = "poses", .owner = "body", .index = i, .floats = poses->items, .len = poses->len});
    }
    for (size_t i = 0; i < r->particles.len; i++)
        add_steps(a, out, (Chunk){.what = "particles", .owner = "set", .index = i}, &r->particles.items[i].positions);
}

static void write_chunk(JsonWriter *w, const Chunk *c) {
    jw_obj(w);
    text(w, "what", str_from(c->what));
    count(w, c->owner, c->index);
    if (str_is_some(c->field)) text(w, "field", c->field);
    if (c->has_step) count(w, "step", c->step);
    count(w, "start", c->start);
    key(w, "data");
    jw_arr(w);
    // Floats are written as the doubles they widen to.
    for (size_t i = 0; i < c->len; i++) {
        if (c->ints)
            jw_u64(w, c->ints[i]);
        else
            jw_f64(w, (double)c->floats[i]);
    }
    jw_arr_end(w);
    jw_obj_end(w);
}

static void next_page(JsonWriter *w, size_t page, size_t total) {
    key(w, "next_page");
    if (page + 1 < total)
        jw_u64(w, page + 1);
    else
        jw_null(w);
}

static void write_objects(JsonWriter *w, const SimResult *r) {
    key(w, "objects");
    jw_arr(w);
    list_for(Object, o, &r->objects) {
        jw_obj(w);
        text(w, "name", o->name);
        text(w, "role", str_from(ROLE_NAMES[o->role]));
        count(w, "vertex_count", o->positions.len / 3);
        count(w, "triangle_count", o->triangles.len / 3);
        count(w, "strip_count", o->strips.len ? o->strips.len - 1 : 0);
        key(w, "fields");
        jw_arr(w);
        list_for(FieldValues, f, &o->values) jw_str(w, f->key);
        jw_arr_end(w);
        key(w, "has_displacement");
        jw_bool(w, o->displacement.len != 0);
        jw_obj_end(w);
    }
    jw_arr_end(w);
}

static Str header_page(Arena *a, const SimResult *r, size_t total) {
    Buf b = {};
    JsonWriter w = jw_text(&b);
    jw_obj(&w);
    text(&w, "kind", S("simulation"));
    text(&w, "format", r->format);
    count(&w, "version", r->version);
    count(&w, "page_count", total);
    write_times_and_box(&w, r);
    write_objects(&w, r);
    write_fields(&w, r);
    key(&w, "bodies");
    jw_arr(&w);
    list_for(Body, body, &r->bodies) {
        jw_obj(&w);
        text(&w, "name", body->name);
        write_shape(&w, &body->shape);
        jw_obj_end(&w);
    }
    jw_arr_end(&w);
    key(&w, "particles");
    jw_arr(&w);
    list_for(ParticleSet, p, &r->particles) {
        jw_obj(&w);
        text(&w, "name", p->name);
        number(&w, "radius", p->radius);
        count(&w, "count", p->positions.len ? p->positions.items[0].len / 3 : 0);
        jw_obj_end(&w);
    }
    jw_arr_end(&w);
    write_series_and_notes(&w, r);
    next_page(&w, 0, total);
    jw_obj_end(&w);
    return buf_take(&b, a);
}

void simres_pages(Arena *a, const SimResult *r, StrList *out) {
    Arena *tmp = arena_new();
    ChunkList chunks = {};
    collect(tmp, r, &chunks);

    // Chunks are packed onto pages up to the budget. firsts[p] is the first chunk of page p + 1.
    SizeList firsts = {};
    size_t used = 0;
    for (size_t i = 0; i < chunks.len; i++) {
        size_t n = MAX(chunks.items[i].len, 1);
        if (i == 0 || used + n > PAGE_NUMBERS) {
            list_push(tmp, &firsts, i);
            used = 0;
        }
        used += n;
    }

    size_t total = firsts.len + 1;
    *out = (StrList){};
    list_push(a, out, str_dup(a, header_page(tmp, r, total)));
    for (size_t p = 0; p < firsts.len; p++) {
        size_t end = p + 1 < firsts.len ? firsts.items[p + 1] : chunks.len;
        Buf b = {};
        JsonWriter w = jw_text(&b);
        jw_obj(&w);
        text(&w, "kind", S("simulation"));
        key(&w, "chunks");
        jw_arr(&w);
        for (size_t i = firsts.items[p]; i < end; i++) write_chunk(&w, &chunks.items[i]);
        jw_arr_end(&w);
        next_page(&w, p + 1, total);
        jw_obj_end(&w);
        list_push(a, out, buf_take(&b, a));
    }
    arena_free(tmp);
}
