// The printers' OrcaSlicer presets (server/presets/, flattened from SoftFever/OrcaSlicer v2.5.2, see SOURCE there),
// embedded in the program, and what a slice request turns them into. Every slice starts from the printer's own presets,
// so the start sequence, first layer and end sequence belong to that machine. For elegoo-cc2, the tested hardware
// tuning goes on top.
#include <math.h>
#include <pthread.h>

#include "base/text.h"
#include "workers/internal.h"

typedef struct PresetFile {
    const char *name;
    const unsigned char *data;
    size_t len;
} PresetFile;
typedef struct FamilyFiles {
    const char *family;
    const PresetFile *files;
    size_t count;
} FamilyFiles;
#include "workers/presets_files.h"

typedef struct Setting {
    const char *key, *value;
} Setting;

// Fine is for parts someone keeps: the visible walls are slowed, and supports get the gaps that released cleanly on
// the car's helmet (2026-11-26/27).
static const Setting CC2_FINE_TUNING[] = {
    {"outer_wall_speed", "60"},
    {"outer_wall_acceleration", "2000"},
    {"inner_wall_speed", "120"},
    {"top_surface_speed", "80"},
    {"support_top_z_distance", "0.24"},
    {"support_bottom_z_distance", "0.24"},
    {"support_interface_top_layers", "2"},
    {"support_object_xy_distance", "0.5"},
};
// Brim keys some stock presets leave out. Without a brim_type Orca runs auto_brim, which ignores the width.
static const Setting BRIM_DEFAULTS[] = {
    {"brim_type", "auto_brim"},
    {"brim_use_efc_outline", "0"},
    {"brim_ears_max_angle", "125"},
    {"brim_ears_detection_length", "1"},
};

static const char *const QUALITY_NAMES[] = {"fine", "optimal", "standard", "strength", "draft", "extra_draft"};
static const char *const MATERIAL_ORDER[] = {"PLA", "PETG", "ABS", "ASA", "TPU", "PLA-CF", "PETG-CF", "PA-CF"};

const char *quality_name(Quality q) { return (size_t)q < COUNT_OF(QUALITY_NAMES) ? QUALITY_NAMES[q] : "standard"; }

// ---- messages -------------------------------------------------------------------------------------------------------
static bool is_invisible(uint32_t c) {
    return c < 0x20 || (c >= 0x7f && c < 0xa0) || (c >= 0x200b && c <= 0x200f) || (c >= 0x2028 && c <= 0x202e) ||
           (c >= 0x2060 && c <= 0x2064) || c == 0xfeff;
}

Str rust_quoted(Arena *a, Str s) {
    Buf b = {};
    buf_char(&b, '"');
    for (size_t pos = 0; pos < s.len;) {
        uint32_t c = utf8_next(s, &pos);
        if (c == '"' || c == '\\') {
            buf_char(&b, '\\');
            buf_char(&b, (char)c);
        } else if (c == '\n') {
            buf_str(&b, S("\\n"));
        } else if (c == '\r') {
            buf_str(&b, S("\\r"));
        } else if (c == '\t') {
            buf_str(&b, S("\\t"));
        } else if (c == 0) {
            buf_str(&b, S("\\0"));
        } else if (is_invisible(c)) {
            buf_fmt(&b, "\\u{%x}", (unsigned)c);
        } else {
            char bytes[4];
            buf_add(&b, bytes, utf8_encode(c, bytes));
        }
    }
    buf_char(&b, '"');
    return buf_take(&b, a);
}

// ---- what a family's files say --------------------------------------------------------------------------------------
typedef struct FamilyInfo {
    const FamilyFiles *files;
    Str model;
    float bed_mm[3], bed_origin[2], nozzle_mm;
    size_t extruder_count;
    Str bed_type;
    StrList materials;
    QualityList qualities;
    Json machine;
} FamilyInfo;

static const PresetFile *file_of(const FamilyFiles *f, Str name) {
    for (size_t i = 0; i < f->count; i++)
        if (str_eq(str_from(f->files[i].name), name)) return &f->files[i];
    return nullptr;
}

// The embedded files are part of the program: one that is not a JSON object is a bug in it.
static Json preset_object(Arena *a, const unsigned char *data, size_t len, const char *what) {
    Json v;
    Err err = {};
    if (!json_parse(a, (Str){(const char *)data, len}, &v, &err) || v.type != J_OBJ)
        die("the embedded %s preset is not a JSON object", what);
    return v;
}

// A number that may be written as a string.
static bool preset_number(const Json *v, float *out) {
    double d;
    if (json_is(v, J_STR)) return str_to_f32(json_str(v), out);
    if (!json_f64(v, &d)) return false;
    *out = (float)d;
    return true;
}

static void parse_bed(FamilyInfo *info) {
    const Json *area = json_get(&info->machine, "printable_area");
    float min_x = INFINITY, max_x = -INFINITY, min_y = INFINITY, max_y = -INFINITY;
    for (size_t i = 0; json_is(area, J_ARR) && i < area->arr.len; i++) {
        Str point = json_str(&area->arr.items[i]), xs, ys;
        float x, y;
        if (!str_cut(point, S("x"), &xs, &ys) || !str_to_f32(xs, &x) || !str_to_f32(ys, &y)) continue;
        min_x = fminf(min_x, x);
        max_x = fmaxf(max_x, x);
        min_y = fminf(min_y, y);
        max_y = fmaxf(max_y, y);
    }
    float z;
    if (!isfinite(min_x) || !isfinite(min_y) || !preset_number(json_get(&info->machine, "printable_height"), &z))
        die("%s: the embedded machine preset has no printable area", info->files->family);
    info->bed_origin[0] = min_x;
    info->bed_origin[1] = min_y;
    info->bed_mm[0] = max_x - min_x;
    info->bed_mm[1] = max_y - min_y;
    info->bed_mm[2] = z;
}

static void parse_nozzle(FamilyInfo *info) {
    const Json *v = json_get(&info->machine, "nozzle_diameter");
    info->extruder_count = 1;
    if (json_is(v, J_ARR)) {
        info->extruder_count = MAX(v->arr.len, (size_t)1);
        v = json_at(v, 0);
    }
    if (!preset_number(v, &info->nozzle_mm)) info->nozzle_mm = 0.4f;
}

static Str bed_type_of(Arena *a, Str family) {
    Json manifest = preset_object(a, manifest_json, sizeof manifest_json, "manifest");
    const Json *printers = json_get(&manifest, "printers");
    Str found = S("Textured PEI Plate");
    for (size_t i = 0; i < json_len(printers); i++) {
        const Json *p = json_at(printers, i);
        Str type = json_str(json_get(p, "bed_type"));
        if (str_eq(json_str(json_get(p, "family")), family) && str_is_some(type)) found = type;
    }
    return found;
}

// The material a file name stands for (`filament_PLA-CF.json`), or none.
static Str material_of(const PresetFile *f) {
    Str name = str_from(f->name);
    if (!str_starts(name, S("filament_")) || !str_ends(name, S(".json"))) return STR_NONE;
    return str_sub(name, strlen("filament_"), name.len - strlen(".json"));
}

static void family_materials(Arena *a, FamilyInfo *info) {
    for (size_t i = 0; i < COUNT_OF(MATERIAL_ORDER); i++) {
        for (size_t j = 0; j < info->files->count; j++)
            if (str_eq(material_of(&info->files->files[j]), str_from(MATERIAL_ORDER[i])))
                list_push(a, &info->materials, str_from(MATERIAL_ORDER[i]));
    }
    // Others follow, in the order of their names.
    for (size_t j = 0; j < info->files->count; j++) {
        Str m = material_of(&info->files->files[j]);
        if (str_is_some(m) && !strlist_has(&info->materials, m)) list_push(a, &info->materials, str_dup(a, m));
    }
}

static void family_info(Arena *a, const FamilyFiles *files, FamilyInfo *info) {
    *info = (FamilyInfo){.files = files};
    const PresetFile *machine = file_of(files, S("machine.json"));
    if (!machine) die("%s: no machine.json is embedded", files->family);
    info->machine = preset_object(a, machine->data, machine->len, "machine");
    Str model = json_str(json_get(&info->machine, "printer_model"));
    if (model.len == 0) model = json_str(json_get(&info->machine, "name"));
    info->model = str_is_some(model) ? model : str_from(files->family);
    parse_bed(info);
    parse_nozzle(info);
    info->bed_type = bed_type_of(a, str_from(files->family));
    family_materials(a, info);
    for (size_t q = 0; q < COUNT_OF(QUALITY_NAMES); q++) {
        Str name = str_fmt(a, "process_%s.json", QUALITY_NAMES[q]);
        if (file_of(files, name)) list_push(a, &info->qualities, (Quality)q);
    }
}

// The presets are part of the program, so what they offer is worked out once and kept.
static PresetFamilyList all_families;
static pthread_once_t families_once = PTHREAD_ONCE_INIT;

static void make_families(void) {
    Arena *keep = arena_new();
    for (size_t i = 0; i < COUNT_OF(FAMILY_FILES); i++) {
        Arena *work = arena_new(); // holds the parsed files
        FamilyInfo info;
        family_info(work, &FAMILY_FILES[i], &info);
        PresetFamily f = {
            .family = str_from(FAMILY_FILES[i].family),
            .model = str_dup(keep, info.model),
            .bed_mm = {true, {info.bed_mm[0], info.bed_mm[1], info.bed_mm[2]}},
            .bed_origin = {true, {info.bed_origin[0], info.bed_origin[1]}},
            .nozzle_mm = SOME(OptF32, info.nozzle_mm),
        };
        list_for(Str, m, &info.materials) list_push(keep, &f.materials, str_dup(keep, *m));
        list_for(Quality, q, &info.qualities) list_push(keep, &f.qualities, *q);
        list_push(keep, &all_families, f);
        arena_free(work);
    }
}

void preset_families(Arena *a, PresetFamilyList *out) {
    pthread_once(&families_once, make_families);
    *out = (PresetFamilyList){};
    list_for(PresetFamily, f, &all_families) list_push(a, out, *f);
}

// ---- building a slice's settings ------------------------------------------------------------------------------------
static void set_string(Arena *a, Json *object, const char *key, Str value) {
    json_set(a, object, key, json_from_str(value));
}

// A list of `count` times the value.
static Json repeated(Arena *a, Str value, size_t count) {
    Json out = json_arr();
    for (size_t i = 0; i < count; i++) json_push(a, &out, json_from_str(value));
    return out;
}

// The first element of a list value, or the string itself.
static Str first_string(const Json *v) { return json_str(json_is(v, J_ARR) ? json_at(v, 0) : v); }

// The filament temperature key Orca reads for a given `curr_bed_type`.
static const char *plate_temp_key(Str bed_type) {
    if (str_eq(bed_type, S("High Temp Plate")) || str_eq(bed_type, S("Smooth PEI Plate"))) return "hot_plate_temp";
    if (str_eq(bed_type, S("Cool Plate"))) return "cool_plate_temp";
    if (str_eq(bed_type, S("Engineering Plate"))) return "eng_plate_temp";
    if (str_eq(bed_type, S("Supertack Plate"))) return "supertack_plate_temp";
    return "textured_plate_temp";
}

static bool unknown_family(Arena *a, const SliceRequest *r, Err *err) {
    Buf known = {};
    for (size_t i = 0; i < COUNT_OF(FAMILY_FILES); i++) {
        if (i) buf_str(&known, S(", "));
        buf_str(&known, str_from(FAMILY_FILES[i].family));
    }
    Str list = buf_take(&known, a), wanted = rust_quoted(a, r->preset_family);
    return fail(a, err, WORKER_REPORTED, "worker reported: no preset family %.*s; known: %.*s", STR_ARG(wanted),
                STR_ARG(list));
}

// An override is a key of the process or the filament preset; any other key is refused, since Orca would ignore it
// without a word. The shape of the value is kept: most filament values are lists (one entry per nozzle variant).
static bool apply_overrides(Arena *a, const SliceRequest *r, Json *process, Json *filament, Str material, Err *err) {
    list_for(const StrPair, o, &r->overrides) {
        const Json *existing = json_get_str(process, o->key);
        if (existing) {
            bool is_list = existing->type == J_ARR && existing->arr.len;
            Json value = is_list ? repeated(a, o->value, existing->arr.len) : json_from_str(o->value);
            json_set_str(a, process, o->key, value);
            continue;
        }
        existing = json_get_str(filament, o->key);
        if (existing) {
            bool is_list = existing->type == J_ARR;
            Json value = is_list ? repeated(a, o->value, MAX(existing->arr.len, (size_t)1)) : json_from_str(o->value);
            json_set_str(a, filament, o->key, value);
            continue;
        }
        Str key = rust_quoted(a, o->key);
        return fail(a, err, WORKER_REPORTED,
                    "worker reported: override %.*s is not a setting of the %s process or %.*s filament preset "
                    "(Orca would ignore it without a word)",
                    STR_ARG(key), quality_name(r->quality), STR_ARG(material));
    }
    return true;
}

bool slice_plan(Arena *a, const SliceRequest *r, SlicePlan *out, Err *err) {
    const FamilyFiles *files = nullptr;
    for (size_t i = 0; i < COUNT_OF(FAMILY_FILES) && !files; i++)
        if (str_eq_nocase(str_trim(r->preset_family), str_from(FAMILY_FILES[i].family))) files = &FAMILY_FILES[i];
    if (!files) return unknown_family(a, r, err);
    FamilyInfo info;
    family_info(a, files, &info);

    Str material = STR_NONE;
    list_for(Str, m, &info.materials) {
        if (str_eq_nocase(*m, str_trim(r->material))) {
            material = *m;
            break;
        }
    }
    if (!str_is_some(material)) {
        Str wanted = rust_quoted(a, r->material);
        Str known = str_join(a, info.materials.items, info.materials.len, S(", "));
        return fail(a, err, WORKER_REPORTED,
                    "worker reported: no filament preset for %.*s on the %s printer; known: %.*s", STR_ARG(wanted),
                    files->family, STR_ARG(known));
    }
    bool has_quality = false;
    Buf known = {};
    list_for(Quality, q, &info.qualities) {
        if (*q == r->quality) has_quality = true;
        if (known.len) buf_str(&known, S(", "));
        buf_str(&known, str_from(quality_name(*q)));
    }
    Str qualities = buf_take(&known, a);
    if (!has_quality)
        return fail(a, err, WORKER_REPORTED, "worker reported: no \"%s\" quality preset on the %s printer; known: %.*s",
                    quality_name(r->quality), files->family, STR_ARG(qualities));
    bool cc2 = str_eq(str_from(files->family), S(ELEGOO_CC2));

    const PresetFile *f = file_of(files, str_fmt(a, "filament_%.*s.json", STR_ARG(material)));
    const PresetFile *p = file_of(files, str_fmt(a, "process_%s.json", quality_name(r->quality)));
    if (!f || !p)
        return fail(a, err, WORKER_REPORTED, "worker reported: the %s preset is missing from the build",
                    f ? "process" : "filament");

    Json filament = preset_object(a, f->data, f->len, "filament");
    if (cc2) {
        // The CC2 firmware keeps its own pressure advance; the stock filament preset would override it.
        json_set(a, &filament, "enable_pressure_advance", repeated(a, S("0"), 1));
        if (str_eq(material, S("PLA"))) set_string(a, &filament, "filament_id", S("EPLAB00"));
    }
    set_string(a, &filament, "from", S("User"));

    Json process = preset_object(a, p->data, p->len, "process");
    for (size_t i = 0; i < COUNT_OF(BRIM_DEFAULTS); i++)
        if (!json_get(&process, BRIM_DEFAULTS[i].key))
            set_string(a, &process, BRIM_DEFAULTS[i].key, str_from(BRIM_DEFAULTS[i].value));
    if (cc2 && r->quality == QUALITY_FINE)
        for (size_t i = 0; i < COUNT_OF(CC2_FINE_TUNING); i++)
            set_string(a, &process, CC2_FINE_TUNING[i].key, str_from(CC2_FINE_TUNING[i].value));
    set_string(a, &process, "enable_support", r->supports ? S("1") : S("0"));
    if (r->supports) set_string(a, &process, "support_type", S("normal(auto)"));
    set_string(a, &process, "curr_bed_type", info.bed_type);
    Str height = first_string(json_get(&process, "layer_height"));
    height = str_is_some(height) ? str_fmt(a, "%.*s mm", STR_ARG(height)) : S("? mm");
    Str name = str_fmt(a, "physical-tools %s (%.*s)", quality_name(r->quality), STR_ARG(height));
    set_string(a, &process, "name", name);
    set_string(a, &process, "print_settings_id", name);
    set_string(a, &process, "from", S("User"));

    if (!apply_overrides(a, r, &process, &filament, material, err)) return false;
    if (cc2) {
        // No line around the part, even if an override asks: it costs filament and does not stop drips.
        set_string(a, &process, "skirt_loops", S("0"));
        set_string(a, &process, "draft_shield", S("disabled"));
    }

    // The bed temperature of the chosen plate side must exist, or the file would heat the bed to nothing.
    Str bed_type = first_string(json_get(&process, "curr_bed_type"));
    if (!str_is_some(bed_type)) bed_type = info.bed_type;
    const char *temp_key = plate_temp_key(bed_type);
    float temp;
    if (!str_to_f32(first_string(json_get(&filament, temp_key)), &temp) || temp <= 0)
        return fail(a, err, WORKER_REPORTED, "worker reported: %.*s has no bed temperature for %.*s (%s)",
                    STR_ARG(material), STR_ARG(bed_type), temp_key);

    *out = (SlicePlan){.machine = json_text(a, &info.machine),
                       .process = process,
                       .filament = filament,
                       .extruder_count = info.extruder_count};
    return true;
}

// ---- tables ---------------------------------------------------------------------------------------------------------
static const EnumName quality_names[] = {
    {QUALITY_FINE, "fine", false},
    {QUALITY_OPTIMAL, "optimal", false},
    {QUALITY_STANDARD, "standard", false},
    {QUALITY_STRENGTH, "strength", false},
    {QUALITY_DRAFT, "draft", false},
    {QUALITY_EXTRA_DRAFT, "extra_draft", false},
    {0, nullptr, false},
};
const Type T_QUALITY = {.kind = K_ENUM, .name = "Quality", .size = sizeof(Quality), .names = quality_names};

static const Type float3 = TYPE_FIXED(T_F32, 3, sizeof(float));
static const Type float2 = TYPE_FIXED(T_F32, 2, sizeof(float));
static const Type opt_bed = {.kind = K_OPT, .size = sizeof(OptSize), .item = &float3};
static const Type opt_origin = {.kind = K_OPT, .size = sizeof(OptOrigin), .item = &float2};
static const Type quality_list = {.kind = K_LIST, .size = sizeof(QualityList), .item = &T_QUALITY};
static const Field family_fields[] = {
    FIELD(PresetFamily, family, T_STR),
    FIELD_F(PresetFamily, model, T_OPT_STR, F_DEFAULT | F_SKIP_NONE),
    FIELD_F(PresetFamily, bed_mm, opt_bed, F_DEFAULT | F_SKIP_NONE),
    FIELD_F(PresetFamily, bed_origin, opt_origin, F_DEFAULT | F_SKIP_NONE),
    FIELD_F(PresetFamily, nozzle_mm, T_OPT_F32, F_DEFAULT | F_SKIP_NONE),
    FIELD(PresetFamily, materials, T_STR_LIST),
    FIELD(PresetFamily, qualities, quality_list),
    FIELDS_END,
};
const Type T_PRESET_FAMILY = TYPE_STRUCT(PresetFamily, family_fields);
