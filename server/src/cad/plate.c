// What a design of several parts leaves to print: an STL and the numbers of each different part as it lies on the bed,
// one plate with every piece side by side, and the answer that says so.
#include "base/os.h"
#include "cad/internal.h"
#include <math.h>
#include <stdint.h>
#include <stdlib.h>

constexpr double PLATE_GAP_MM = 6;
enum { STL_HEADER = 80, STL_START = 84, STL_RECORD = 50 };

// ---- rows on the bed ------------------------------------------------------------------------------------------------

typedef struct Box {
    double across, deep;
    int index;
} Box;

static int deepest_first(const void *x, const void *y) {
    const Box *a = x, *b = y;
    if (a->deep != b->deep) return a->deep > b->deep ? -1 : 1;
    if (a->across != b->across) return a->across > b->across ? -1 : 1;
    return a->index - b->index;
}

bool plate_lay_out(Arena *a, const double (*sizes)[2], int count, double (*corners)[2]) {
    const double bed = CAD_BED_MM - 2 * PLATE_GAP_MM;
    Box *order = NEW_N(a, Box, (size_t)MAX(count, 0));
    for (int i = 0; i < count; i++) order[i] = (Box){sizes[i][0], sizes[i][1], i};
    if (count > 0) qsort(order, (size_t)count, sizeof *order, deepest_first);
    double x = 0, y = 0, row = 0;
    for (int i = 0; i < count; i++) {
        double across = order[i].across, deep = order[i].deep;
        if (x > 0 && x + across > bed) x = 0, y += row + PLATE_GAP_MM, row = 0;
        if (x + across > bed || y + deep > bed) return false;
        corners[order[i].index][0] = x;
        corners[order[i].index][1] = y;
        x += across + PLATE_GAP_MM;
        row = MAX(row, deep);
    }
    return true;
}

// ---- the parts ------------------------------------------------------------------------------------------------------

typedef struct Part {
    Json json;
    Str stl; // the path written, STR_NONE for a part that is bought
    int count;
    double across, deep;
} Part;
typedef LIST(Part) Parts;

// The label in lower-case words joined by hyphens.
static Str file_name(Arena *a, Str name) {
    Buf out = {};
    bool between = false;
    for (size_t i = 0; i < name.len; i++) {
        char c = name.ptr[i];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))) {
            between = true;
            continue;
        }
        if (between && out.len) buf_char(&out, '-');
        between = false;
        buf_char(&out, c);
    }
    return buf_take(&out, a);
}

static bool is_bought(const CheckedPlans *plans, Str name) {
    for (size_t i = 0; i < json_len(&plans->buy); i++) {
        if (str_eq(json_str(json_get(json_at(&plans->buy, i), "name")), name)) return true;
    }
    return false;
}

static double number_at(const Json *object, const char *key) {
    double value = 0;
    json_f64(json_get(object, key), &value);
    return value;
}

// The same fields in the same order, without the lists that say nothing, and with `warnings` false without those at
// all. (json_remove would move the last field into the gap.)
static Json trimmed(Arena *a, const Json *part, bool warnings) {
    Json out = json_obj();
    for (size_t i = 0; i < part->obj.len; i++) {
        const JsonField *field = &part->obj.fields[i];
        bool warning = str_eq(field->key, S("warnings"));
        bool list = warning || str_eq(field->key, S("holes")) || str_eq(field->key, S("cylinders"));
        if ((list && !json_len(&field->value)) || (warning && !warnings)) continue;
        json_set_str(a, &out, field->key, field->value);
    }
    return out;
}

static const CadNode *node_of(const Assembly *of, const CadKind *kind) {
    list_for(CadInstance, one, &of->instances) {
        if (&of->kinds.items[one->kind] == kind) return cad_node(one->node);
    }
    return cad_node((Shape){0});
}

static bool export_part(Arena *a, Occ shape, Str file, Str folder, const Part *part, Json *json, Str *stl, Err *err) {
    *stl = path_join(a, folder, str_fmt(a, "%.*s.stl", STR_ARG(file)));
    if (!stl_write(shape, *stl, err)) return false;
    Json numbers;
    if (!measure_json(a, shape, *stl, file, *stl, &numbers, err)) return false;
    json_set(a, json, "volume_mm3", json_from_f64(round_to(number_at(&numbers, "volume_mm3"), 2)));
    json_set(a, json, "solid_mass_pla_g", json_from_f64(round_to(number_at(&numbers, "solid_mass_pla_g"), 2)));
    const Json *measured = json_get(&numbers, "warnings");
    json_set(a, json, "warnings", measured ? *measured : json_arr());
    return true;
}

static bool export_parts(Arena *a, const Assembly *of, const CadPlans *plans, const CheckedPlans *checked, Str folder,
                         Parts *parts, Err *err) {
    Index *files = index_new(a, of->kinds.len);
    StrList names = assembly_labels(a, of), taken = {};
    list_for(Str, name, &names) {
        const CadKind *first = nullptr;
        Part part = {.json = json_obj(), .stl = STR_NONE};
        list_for(CadKind, kind, &of->kinds) {
            if (!str_eq(kind->name, *name)) continue;
            if (!first) first = kind;
            part.count += kind->count;
        }
        if (!first) continue; // every label is some kind's
        Occ shape = first->shape;
        const CadPrintAs *turned = nullptr;
        list_for(CadPrintAs, one, &plans->print_as) {
            if (str_eq(one->name, *name)) turned = one; // the last one counts
        }
        if (turned) shape = occ_moved(shape, mat_place((Place){{0, 0, 0}, turned->turn}));
        Bounds box;
        if (!shape || !occ_bounds(shape, &box)) return fail(a, err, 0, "%s", occ_error());
        V size = box.size;
        part.across = round_to(size.x, 3), part.deep = round_to(size.y, 3);
        json_set(a, &part.json, "name", json_from_str(*name));
        json_set(a, &part.json, "count", json_from_i64(part.count));
        json_set(a, &part.json, "size", point_json(a, size, 3));
        if (is_bought(checked, *name)) {
            json_set(a, &part.json, "bought", json_from_bool(true));
            list_push(a, parts, part);
            continue;
        }

        Str file = file_name(a, *name);
        size_t other = 0;
        if (!file.len || index_get(files, file, &other)) {
            Str before = file.len && taken.items ? taken.items[other] : S("");
            return plan_fail(a, err, node_of(of, first)->at,
                             "the labels %.*s and %.*s make the same file name; rename one",
                             STR_ARG(repr_text(a, *name)), STR_ARG(repr_text(a, before)));
        }
        index_put(files, file, taken.len);
        list_push(a, &taken, *name);
        if (!export_part(a, shape, file, folder, &part, &part.json, &part.stl, err)) return false;

        if (size.z > 8 * fmin(size.x, size.y)) {
            Json warnings = *json_get(&part.json, "warnings");
            Str warning = str_fmt(a,
                                  "it would print standing up, %.*s mm tall on %.*s x %.*s mm; lay it down with "
                                  "`print_as(\"%.*s\", 0, 90, 0);`",
                                  STR_ARG(num_text(a, size.z, 1)), STR_ARG(num_text(a, size.x, 1)),
                                  STR_ARG(num_text(a, size.y, 1)), STR_ARG(*name));
            json_push(a, &warnings, json_from_str(warning));
            json_set(a, &part.json, "warnings", warnings);
        }
        Err unread = {};
        if (!describe_json(a, shape, &part.json, &unread)) // extra detail must not fail a build that worked
            json_set(a, &part.json, "note",
                     json_from_str(str_fmt(a, "holes and walls could not be read (%.*s)", STR_ARG(unread.msg))));
        part.json = trimmed(a, &part.json, true);
        json_set(a, &part.json, "stl", json_from_str(path_name(part.stl)));
        list_push(a, parts, part);
    }
    return true;
}

// ---- the plate ------------------------------------------------------------------------------------------------------

// All the printed parts side by side in one STL, so that they are one print. *entry stays null with fewer than two.
static bool export_plate(Arena *a, const Parts *parts, Str stl, Json *entry, Err *err) {
    *entry = json_null();
    size_t pieces = 0;
    list_for(Part, part, parts) {
        if (str_is_some(part->stl)) pieces += (size_t)part->count;
    }
    if (pieces < 2) return true;
    double (*sizes)[2] = arena_array(a, pieces, sizeof *sizes), (*corners)[2] = arena_array(a, pieces, sizeof *corners);
    size_t at = 0;
    list_for(Part, part, parts) {
        for (int i = 0; str_is_some(part->stl) && i < part->count; i++, at++)
            sizes[at][0] = part->across, sizes[at][1] = part->deep;
    }
    if (!plate_lay_out(a, sizes, (int)pieces, corners)) {
        *entry = json_obj();
        json_set(a, entry, "note",
                 json_from_str(str_fmt(a, "%zu printed pieces do not fit on one %g mm bed: print them in groups",
                                       pieces, CAD_BED_MM)));
        return true;
    }

    Buf out = {};
    const char header[STL_START] = {};
    buf_add(&out, header, sizeof header);
    float lowest[3] = {INFINITY, INFINITY, INFINITY}, highest[3] = {-INFINITY, -INFINITY, -INFINITY};
    size_t triangles = 0;
    at = 0;
    list_for(Part, part, parts) {
        if (!str_is_some(part->stl)) continue;
        Str data;
        if (!file_read(a, part->stl, SIZE_MAX, &data, err)) {
            buf_free(&out);
            return false;
        }
        size_t count = data.len >= STL_START ? (data.len - STL_START) / STL_RECORD : 0;
        float low[3] = {INFINITY, INFINITY, INFINITY};
        for (size_t t = 0; t < count; t++) {
            float corner[9];
            memcpy(corner, data.ptr + STL_START + t * STL_RECORD + 12, sizeof corner);
            for (int i = 0; i < 9; i++) low[i % 3] = fminf(low[i % 3], corner[i]);
        }
        for (int copy = 0; copy < part->count; copy++, at++) {
            const float shift[3] = {(float)corners[at][0] - low[0], (float)corners[at][1] - low[1], 0.0F - low[2]};
            for (size_t t = 0; t < count; t++) {
                char record[STL_RECORD];
                memcpy(record, data.ptr + STL_START + t * STL_RECORD, sizeof record);
                float corner[9];
                memcpy(corner, record + 12, sizeof corner);
                for (int i = 0; i < 9; i++) {
                    corner[i] += shift[i % 3];
                    lowest[i % 3] = fminf(lowest[i % 3], corner[i]);
                    highest[i % 3] = fmaxf(highest[i % 3], corner[i]);
                }
                memcpy(record + 12, corner, sizeof corner);
                buf_add(&out, record, sizeof record);
            }
            triangles += count;
        }
    }
    bool written = false;
    if (!triangles || triangles > UINT32_MAX) {
        written = fail(a, err, 0, "the plate cannot be written: it would hold %zu triangles", triangles);
    } else {
        uint32_t count = (uint32_t)triangles;
        memcpy(out.ptr + STL_HEADER, &count, sizeof count);
        written = file_write(a, stl, buf_view(&out), 0644, err);
    }
    buf_free(&out);
    if (!written) return false;
    *entry = json_obj();
    json_set(a, entry, "stl", json_from_str(path_name(stl)));
    json_set(a, entry, "pieces", json_from_u64(pieces));
    V size = {highest[0] - lowest[0], highest[1] - lowest[1], highest[2] - lowest[2]};
    json_set(a, entry, "size", point_json(a, size, 2));
    return true;
}

// ---- the answer -----------------------------------------------------------------------------------------------------

bool assembly_export(Arena *a, const Assembly *of, const CadPlans *plans, const CheckedPlans *checked, Str name,
                     Str step, Str staging, Json *report, Err *err) {
    Str folder = path_join(a, staging, S("parts"));
    if (!make_dirs(a, folder, 0755, err)) return false;
    Parts parts = {};
    if (!export_parts(a, of, plans, checked, folder, &parts, err)) return false;

    Bounds box;
    if (!of->whole || !occ_bounds(of->whole, &box)) return fail(a, err, 0, "%s", occ_error());
    double volume = 0, mass = 0;
    Json warnings = json_arr(), listed = json_arr();
    list_for(Part, part, &parts) {
        if (str_is_some(part->stl)) {
            volume += number_at(&part->json, "volume_mm3") * part->count;
            mass += number_at(&part->json, "solid_mass_pla_g") * part->count;
            // A printed part's warnings are the design's, under its name.
            const Json *own = json_get(&part->json, "warnings");
            Str label = json_str(json_get(&part->json, "name"));
            for (size_t i = 0; i < json_len(own); i++) {
                Str warning = json_str(json_at(own, i));
                json_push(a, &warnings, json_from_str(str_fmt(a, "%.*s: %.*s", STR_ARG(label), STR_ARG(warning))));
            }
            part->json = trimmed(a, &part->json, false);
        }
        json_push(a, &listed, part->json);
    }
    Json bbox = json_obj();
    json_set(a, &bbox, "min", point_json(a, box.min, 4));
    json_set(a, &bbox, "max", point_json(a, box.max, 4));
    json_set(a, &bbox, "size", point_json(a, box.size, 4));
    *report = json_obj();
    json_set(a, report, "ok", json_from_bool(true));
    json_set(a, report, "name", json_from_str(name));
    json_set(a, report, "step", json_from_str(step));
    json_set(a, report, "bbox", bbox);
    json_set(a, report, "volume_mm3", json_from_f64(round_to(volume, 2)));
    json_set(a, report, "solid_mass_pla_g", json_from_f64(round_to(mass, 2)));
    json_set(a, report, "warnings", warnings);
    json_set(a, report, "parts", listed);

    Json plate;
    Str plate_path = path_join(a, staging, str_fmt(a, "%.*s-plate.stl", STR_ARG(name)));
    if (!export_plate(a, &parts, plate_path, &plate, err)) return false;
    if (plate.type != J_NULL) json_set(a, report, "plate", plate);
    return true;
}
