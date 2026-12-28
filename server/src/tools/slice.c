// Slicer tools: list the presets, and slice a model from your project into G-code.
#include "tools/internal.h"

#define LIST_PRESETS_DESCRIPTION                                                                                       \
    "List the slicer presets you can choose from when slicing. Read-only. Returns each `preset_family` (one per "      \
    "printer model; `list_devices` tells you which family a printer uses), its `model`, `build_volume_mm`, "           \
    "`nozzle_diameter_mm`, the `materials` it has profiles for (PLA, PETG, ...), and the `qualities` you can "         \
    "pick. Pass an optional `query` substring (e.g. `bambu`, `prusa`, `voron`) to filter by family or model "          \
    "name. What the qualities mean: `fine` and `optimal` are slow with the best surface; `standard` is the "           \
    "balanced default; `strength` prints stronger parts (more walls and infill, slower); `draft` and "                 \
    "`extra_draft` are fast and rough, good for test fits. Choose quality by what the part is for and how fast "       \
    "it is needed. Pass your choices to `slice_model` exactly as spelled here."
#define LIST_PRESETS_SCHEMA                                                                                            \
    "{\"type\": \"object\", \"properties\": {\"query\": {\"type\": \"string\", \"description\": \"Optional "           \
    "case-insensitive substring to filter by preset_family or printer model (e.g. `bambu`, `prusa`, "                  \
    "`ender`).\"}}, \"additionalProperties\": false}"
#define SLICE_MODEL_DESCRIPTION                                                                                        \
    "Slice a 3D model into G-code, the instructions a printer follows. The model must be an STL or 3MF file in "       \
    "your project: give its absolute path to the file, such as `/home/me/Repos/bracket/bracket.stl`. Relative "        \
    "paths and files outside the folders this server may use are refused. Choose: `preset_family` and `material` "     \
    "(see `list_presets` and `list_devices`; the family must match the printer you will print on), `quality` "         \
    "(fine, optimal, standard, strength, draft, extra_draft; `standard` is a good default), `supports` (true to "      \
    "add support structures for overhangs; default false) and optionally `overrides`, extra slicer settings as "       \
    "name to value (advanced; leave empty unless you know the setting name). On success the G-code is saved next "     \
    "to the model as `<model name>.gcode` in the same folder, and the result gives its absolute `gcode_path` and "     \
    "its `gcode.sha256`, which you pass to `file_print_request`. `summary` has the estimated print time, the "         \
    "filament weight and the layer count, so you can compare settings before filing anything. `printer_preview` "      \
    "says whether the G-code carries the picture the printer's screen shows. Slicing does NOT print anything and "     \
    "does not ask the printer for anything. Slicing can take a minute or more. If it fails, the error says why "       \
    "(for example the model is not watertight or does not fit the build volume); fix the model or settings and "       \
    "try again."
#define SLICE_MODEL_SCHEMA                                                                                             \
    "{\"type\": \"object\", \"required\": [\"model_path\", \"preset_family\", \"material\", \"quality\"], "            \
    "\"properties\": {\"model_path\": {\"type\": \"string\", \"description\": \"Absolute path to the STL or 3MF "      \
    "file in your project, e.g. `/home/me/Repos/bracket/bracket.stl`.\"}, \"preset_family\": {\"type\": "              \
    "\"string\", \"description\": \"Slicer preset family from `list_presets`, e.g. `elegoo-cc2`.\"}, "                 \
    "\"material\": {\"type\": \"string\", \"description\": \"Filament material from `list_presets`, e.g. `PLA` "       \
    "or `PETG`.\"}, \"quality\": {\"type\": \"string\", \"enum\": [\"fine\", \"optimal\", \"standard\", "              \
    "\"strength\", \"draft\", \"extra_draft\"], \"description\": \"Print quality versus speed. `standard` is the "     \
    "balanced default.\"}, \"supports\": {\"type\": \"boolean\", \"description\": \"Add support structures under "     \
    "overhangs. Default false.\"}, \"overrides\": {\"type\": \"object\", \"description\": \"Advanced: extra "          \
    "slicer settings as name to value, applied last. Usually empty.\", \"additionalProperties\": {\"type\": "          \
    "[\"string\", \"number\", \"boolean\"]}}}}"

typedef struct ListPresetsInput {
    Str query; // optional
} ListPresetsInput;
static const Field presets_fields[] = {FIELD_F(ListPresetsInput, query, T_OPT_STR, F_DEFAULT), FIELDS_END};
static const Type T_PRESETS_INPUT = TYPE_STRUCT(ListPresetsInput, presets_fields);

static Json family_view(Arena *a, const PresetFamily *f) {
    Json v = json_obj();
    json_set(a, &v, "preset_family", json_from_str(f->family));
    if (str_is_some(f->model)) json_set(a, &v, "model", json_from_str(f->model));
    if (f->bed_mm.has) {
        Json volume = json_obj();
        json_set(a, &volume, "x", json_from_f64(f->bed_mm.v[0]));
        json_set(a, &volume, "y", json_from_f64(f->bed_mm.v[1]));
        json_set(a, &volume, "z", json_from_f64(f->bed_mm.v[2]));
        json_set(a, &v, "build_volume_mm", volume);
    }
    if (f->nozzle_mm.has) json_set(a, &v, "nozzle_diameter_mm", json_from_f64(f->nozzle_mm.v));
    Json materials = json_arr(), qualities = json_arr();
    list_for(Str, m, &f->materials) json_push(a, &materials, json_from_str(*m));
    list_for(Quality, q, &f->qualities) json_push(a, &qualities, json_lit(quality_name(*q)));
    json_set(a, &v, "materials", materials);
    json_set(a, &v, "qualities", qualities);
    return v;
}

static bool list_presets_call(const ToolContext *ctx, Arena *a, const Json *input, Json *out, Err *err) {
    ListPresetsInput in = {};
    if (!tool_input(a, "list_presets", &T_PRESETS_INPUT, input, &in, err)) return false;
    PresetFamilyList families = {};
    preset_families(a, &families);
    Str needle = str_is_some(in.query) ? str_lower(a, str_trim(in.query)) : S("");
    Json list = json_arr();
    list_for(PresetFamily, f, &families) {
        if (needle.len && !str_has(str_lower(a, f->family), needle) &&
            !(str_is_some(f->model) && str_has(str_lower(a, f->model), needle)))
            continue;
        json_push(a, &list, family_view(a, f));
    }
    *out = json_obj();
    json_set(a, out, "count", json_from_u64(list.arr.len));
    json_set(a, out, "families", list);
    return true;
}

typedef struct SliceInput {
    Str model_path, preset_family, material;
    Quality quality;
    bool supports;
    Json overrides;
} SliceInput;
static const Field slice_fields[] = {
    FIELD(SliceInput, model_path, T_STR),
    FIELD(SliceInput, preset_family, T_STR),
    FIELD(SliceInput, material, T_STR),
    FIELD(SliceInput, quality, T_QUALITY),
    FIELD_F(SliceInput, supports, T_BOOL, F_DEFAULT),
    FIELD_F(SliceInput, overrides, T_JSON, F_DEFAULT),
    FIELDS_END,
};
static const Type T_SLICE_INPUT = TYPE_STRUCT(SliceInput, slice_fields);

// Whether the G-code carries the picture a printer shows on its screen (near its start, so only that is searched).
static bool has_preview(Str gcode) { return str_has(str_sub(gcode, 0, 64 * 1024), S("; thumbnail begin ")); }

// Checks the choices against the slicer's presets, so the error can list what is valid.
static bool check_choices(Arena *a, const SliceInput *in, Str *family_name, Str *material, Err *err) {
    PresetFamilyList families = {};
    preset_families(a, &families);
    const PresetFamily *family = nullptr;
    StrList names = {};
    list_for(PresetFamily, f, &families) {
        list_push(a, &names, f->family);
        if (!family && str_eq_nocase(f->family, str_trim(in->preset_family))) family = f;
    }
    if (!family) {
        Str all = str_join(a, names.items, names.len, S(", "));
        return fail(a, err, TOOL_INVALID,
                    "Unknown preset_family `%.*s`. Available: %.*s. Call `list_presets` for details.",
                    STR_ARG(in->preset_family), STR_ARG(all));
    }
    *family_name = family->family;
    *material = str_trim(in->material);
    if (family->materials.len) {
        Str wanted = *material;
        *material = STR_NONE;
        list_for(Str, m, &family->materials) {
            if (str_eq_nocase(*m, wanted)) {
                *material = *m;
                break;
            }
        }
        if (!str_is_some(*material)) {
            Str all = str_join(a, family->materials.items, family->materials.len, S(", "));
            return fail(a, err, TOOL_INVALID, "Material `%.*s` has no profile in `%.*s`. Available: %.*s.",
                        STR_ARG(in->material), STR_ARG(family->family), STR_ARG(all));
        }
    }
    bool offered = family->qualities.len == 0;
    StrList qualities = {};
    list_for(Quality, q, &family->qualities) {
        offered = offered || *q == in->quality;
        list_push(a, &qualities, str_from(quality_name(*q)));
    }
    if (!offered) {
        Str all = str_join(a, qualities.items, qualities.len, S(", "));
        return fail(a, err, TOOL_INVALID, "Quality `%s` is not offered for `%.*s`. Available: %.*s.",
                    quality_name(in->quality), STR_ARG(family->family), STR_ARG(all));
    }
    return true;
}

// The last `count` lines, joined with "\n".
static Str last_lines(Arena *a, Str text, size_t count) {
    StrList lines = {};
    Str line;
    while (str_next_line(&text, &line)) list_push(a, &lines, line);
    size_t from = lines.len > count ? lines.len - count : 0;
    return str_join(a, lines.items + from, lines.len - from, S("\n"));
}

static bool slice_call(const ToolContext *ctx, Arena *a, const Json *input, Json *out, Err *err) {
    SliceInput in = {};
    if (!tool_input(a, "slice_model", &T_SLICE_INPUT, input, &in, err)) return false;
    Str lower = str_lower(a, in.model_path);
    Str media_type;
    if (str_ends(lower, S(".stl")))
        media_type = S("model/stl");
    else if (str_ends(lower, S(".3mf")))
        media_type = S("model/3mf");
    else
        return fail(a, err, TOOL_INVALID,
                    "`%.*s` is not an STL or 3MF file. Only .stl and .3mf models can be sliced; export the model "
                    "to one of those first.",
                    STR_ARG(in.model_path));
    Str family = STR_NONE, material = STR_NONE;
    if (!check_choices(a, &in, &family, &material, err)) return false;
    StrMap overrides = {};
    if (in.overrides.type != J_NULL && !stringify_map(a, "overrides", &in.overrides, &overrides, err)) return false;

    // Read the model from an allowed folder (never outside them), then keep it in the blob store.
    Str model_path, data;
    if (!resolve_existing(a, &ctx->roots, in.model_path, &model_path, err)) return false;
    Str parent = path_dir(model_path);
    if (str_is_some(parent) && !ensure_writable(a, parent, err)) return false;
    if (!read_workspace_file(a, model_path, &data, err)) return false;
    Str file_name = path_name(model_path);
    if (!str_is_some(file_name) || !utf8_valid(file_name)) file_name = S("model");
    BlobRef model;
    Err e = {};
    if (!blob_put(a, ctx->deps->blobs, data, file_name, media_type, &model, &e))
        return fail(a, err, TOOL_FAILED, "Could not store the model: %.*s", STR_ARG(e.msg));

    SliceRequest request = {.model = model,
                            .preset_family = family,
                            .material = material,
                            .quality = in.quality,
                            .supports = in.supports,
                            .overrides = overrides};
    SliceResult result;
    if (!orca_slice(ctx->deps->slicer, a, &request, ctx->cancel, &result, &e))
        return fail(a, err, TOOL_FAILED,
                    "Slicing failed: %.*s. Nothing was printed. Check the model (is it a closed, watertight "
                    "solid that fits the build volume?) and the settings, then try again.",
                    STR_ARG(e.msg));

    // Write the G-code next to the model: `<name>.gcode`.
    Str gcode;
    if (!blob_get(a, ctx->deps->blobs, result.gcode.sha256, &gcode, &e))
        return fail(a, err, TOOL_FAILED, "Could not read the sliced G-code back: %.*s", STR_ARG(e.msg));
    Str stem = path_stem(model_path);
    if (!str_is_some(stem) || !utf8_valid(stem)) stem = S("model");
    if (!str_is_some(parent)) return fail(a, err, TOOL_FAILED, "The model has no folder.");
    Str gcode_name = str_fmt(a, "%.*s.gcode", STR_ARG(stem));
    Str out_path = path_join(a, parent, gcode_name);
    if (!write_file_no_follow(a, out_path, gcode, err)) return false;

    GcodeReport measured = {};
    gcode_measure(a, utf8_lossy(a, gcode), material, &measured);
    BlobRef gcode_blob = result.gcode;
    if (!str_is_some(gcode_blob.name)) gcode_blob.name = gcode_name;
    const char *quality = quality_name(in.quality);

    Json summary = json_obj();
    json_set(a, &summary, "file", json_from_str(gcode_name));
    json_set(a, &summary, "material", json_from_str(material));
    json_set(a, &summary, "quality", json_lit(quality));
    json_set(a, &summary, "supports", json_lit(in.supports ? "yes" : "no"));
    json_set(a, &summary, "preset_family", json_from_str(family));
    json_set(a, &summary, "print_time", json_from_str(print_time_text(a, measured.time_s)));
    json_set(a, &summary, "weight_g", json_from_f64(round2(measured.filament_g)));
    json_set(a, &summary, "layers", json_from_u64(measured.layers));
    json_set(a, &summary, "gcode_bytes", json_from_u64(gcode_blob.size));

    *out = json_obj();
    json_set(a, out, "ok", json_from_bool(true));
    json_set(a, out, "gcode_path", json_from_str(out_path));
    json_set(a, out, "gcode", blob_view(a, &gcode_blob));
    json_set(a, out, "model", blob_view(a, &model));
    json_set(a, out, "preset_family", json_from_str(family));
    json_set(a, out, "material", json_from_str(material));
    json_set(a, out, "quality", json_lit(quality));
    json_set(a, out, "supports", json_from_bool(in.supports));
    json_set(a, out, "time_s", json_from_u64(measured.time_s));
    json_set(a, out, "printer_preview", json_from_bool(has_preview(gcode)));
    json_set(a, out, "viewer", viewer_ref(a, "gcode", gcode_blob.sha256));
    json_set(a, out, "summary", summary);
    json_set(a, out, "slicer_log_tail", json_from_str(last_lines(a, result.log, 15)));
    json_set(a, out, "next_step",
             json_lit("Nothing has been printed. To ask a person to print this, call `file_print_request` "
                      "with this `gcode.sha256` (or its absolute `gcode_path`), the printer's `device_id`, a title and "
                      "a note saying what the print is for."));
    return true;
}

static const Tool TOOLS[] = {
    {"list_presets", CAP_READ_DEVICES, LIST_PRESETS_DESCRIPTION, LIST_PRESETS_SCHEMA, READ_ONLY, nullptr,
     list_presets_call},
    {"slice_model", CAP_SLICE, SLICE_MODEL_DESCRIPTION, SLICE_MODEL_SCHEMA, nullptr, nullptr, slice_call},
};

void add_slice_tools(ToolRegistry *r, const ToolDeps *d) {
    Err err = {};
    for (size_t i = 0; i < COUNT_OF(TOOLS); i++)
        if (!tools_add(r, &TOOLS[i], &err)) die("%.*s", STR_ARG(err.msg));
}
