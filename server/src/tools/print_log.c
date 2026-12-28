// The opt-in print log: for each print, its metadata and how it turned out, kept on this machine.
//
// Off by default (`[print_log] enabled = true` in `server.toml`). It is one file, `<data_dir>/print-log.jsonl`, one
// JSON object per line, append-only and never rewritten. Three kinds of line:
//
// - `print`: the server writes it when a print ends, from what the print request knows.
// - `outcome`: an agent writes it when the person says how a print turned out (`record_observation` with a
//   `print_request_id`).
// - `summary`: only with `[print_log] agent_summary = true`: the data of one print from G-code to the real part,
// written
//   by an agent's cheapest model (`record_print_summary`).
//
// A field the server does not know is `null`; nothing is guessed. The log is read back joined per print by
// `physical-server print-log`.
//
// For people there is also a folder (`[print_log] folder`) with one subfolder per print: `print.md` says the same in
// Markdown, and `photos/` holds the camera's photos when `photos = true`. `print.md` is only ever appended to, so what
// the person writes in it stays.
//
// NOTHING HERE LEAVES THIS COMPUTER. These files are written to the local disk and no code sends them anywhere. Keep it
// that way: see `docs/print-log.md`, which promises it.
#include "tools/internal.h"

#include <errno.h>
#include <math.h>

// ---- the lines ------------------------------------------------------------------------------------------------------

static const EnumName outcome_enum[] = {
    {OUTCOME_DONE, "done"}, {OUTCOME_FAILED, "failed"}, {OUTCOME_CANCELLED, "cancelled"}, {0, nullptr}};
static const Type outcome_type = TYPE_ENUM(PrintOutcome, outcome_enum);
static const EnumName observed_enum[] = {{BY_AGENT, "agent"}, {BY_SERVER, "server"}, {0, nullptr}};
static const Type observed_type = TYPE_ENUM(ObservedBy, observed_enum);
static const EnumName came_out_enum[] = {{CAME_OUT_GOOD, "good"},
                                         {CAME_OUT_FLAWED, "flawed"},
                                         {CAME_OUT_UNUSABLE, "unusable"},
                                         {CAME_OUT_NOT_SAID, "not_said"},
                                         {0, nullptr}};
static const Type came_out_type = TYPE_ENUM(CameOut, came_out_enum);

static const Field printer_fields[] = {FIELD(struct PrinterRecord, device_id, T_STR),
                                       FIELD(struct PrinterRecord, name, T_OPT_STR),
                                       FIELD(struct PrinterRecord, model, T_OPT_STR), FIELDS_END};
static const Type printer_type = {
    .kind = K_STRUCT, .name = "PrinterRecord", .size = sizeof(struct PrinterRecord), .fields = printer_fields};
static const Field filament_fields[] = {
    FIELD(struct FilamentRecord, material, T_STR),     FIELD(struct FilamentRecord, color, T_OPT_STR),
    FIELD(struct FilamentRecord, brand, T_OPT_STR),    FIELD(struct FilamentRecord, diameter_mm, T_OPT_F32),
    FIELD(struct FilamentRecord, spool_id, T_OPT_STR), FIELDS_END};
static const Type filament_type = {
    .kind = K_STRUCT, .name = "FilamentRecord", .size = sizeof(struct FilamentRecord), .fields = filament_fields};
static const Field preset_fields[] = {
    FIELD(struct PresetRecord, family, T_STR), FIELD(struct PresetRecord, printer, T_OPT_STR),
    FIELD(struct PresetRecord, process, T_OPT_STR), FIELD(struct PresetRecord, filament, T_OPT_STR), FIELDS_END};
static const Type preset_type = {
    .kind = K_STRUCT, .name = "PresetRecord", .size = sizeof(struct PresetRecord), .fields = preset_fields};
static const Field time_fields[] = {FIELD(struct PrintTimeRecord, estimated, T_U32),
                                    FIELD(struct PrintTimeRecord, actual, T_OPT_U32), FIELDS_END};
static const Type time_type = {
    .kind = K_STRUCT, .name = "PrintTimeRecord", .size = sizeof(struct PrintTimeRecord), .fields = time_fields};
static const Type float3 = TYPE_FIXED(T_F32, 3, sizeof(float));
static const Type opt_size = {.kind = K_OPT, .size = sizeof(OptSize), .item = &float3};

#define PRINT_FIELD(member, type_) FIELD(PrintRecord, member, type_)
static const Field record_fields[] = {PRINT_FIELD(at, T_STR),
                                      PRINT_FIELD(request_id, T_STR),
                                      PRINT_FIELD(title, T_STR),
                                      PRINT_FIELD(outcome, outcome_type),
                                      PRINT_FIELD(reason, T_OPT_STR),
                                      PRINT_FIELD(printer, printer_type),
                                      PRINT_FIELD(filament, filament_type),
                                      PRINT_FIELD(preset, preset_type),
                                      PRINT_FIELD(settings_changed, T_STRMAP),
                                      PRINT_FIELD(weight_g, T_F32),
                                      PRINT_FIELD(used_g, T_OPT_F32),
                                      PRINT_FIELD(print_time_s, time_type),
                                      PRINT_FIELD(size_mm, opt_size),
                                      PRINT_FIELD(layers, T_OPT_U32),
                                      PRINT_FIELD(nozzle_c, T_OPT_F32),
                                      PRINT_FIELD(bed_c, T_OPT_F32),
                                      FIELDS_END};
static const Type record_type = {
    .kind = K_STRUCT, .name = "PrintRecord", .size = sizeof(PrintRecord), .fields = record_fields};

static const Field outcome_fields[] = {FIELD(OutcomeRecord, at, T_STR), FIELD(OutcomeRecord, request_id, T_STR),
                                       FIELD(OutcomeRecord, text, T_STR), FIELD(OutcomeRecord, by, observed_type),
                                       FIELDS_END};
static const Type outcome_record_type = {
    .kind = K_STRUCT, .name = "OutcomeRecord", .size = sizeof(OutcomeRecord), .fields = outcome_fields};

static const Field measurement_fields[] = {
    FIELD(Measurement, what, T_STR),        FIELD(Measurement, designed_mm, T_OPT_F64),
    FIELD(Measurement, measured_mm, T_F64), FIELD(Measurement, difference_mm, T_OPT_F64),
    FIELD(Measurement, with, T_OPT_STR),    FIELDS_END};
static const Type measurement_type = {
    .kind = K_STRUCT, .name = "Measurement", .size = sizeof(Measurement), .fields = measurement_fields};
static const Type measurement_list = TYPE_LIST(measurement_type);

static const Field summary_fields[] = {FIELD(SummaryRecord, at, T_STR),
                                       FIELD(SummaryRecord, request_id, T_STR),
                                       FIELD(SummaryRecord, model_asked, T_STR),
                                       FIELD(SummaryRecord, came_out, came_out_type),
                                       FIELD(SummaryRecord, person_said, T_OPT_STR),
                                       FIELD(SummaryRecord, measurements, measurement_list),
                                       FIELD(SummaryRecord, text, T_STR),
                                       FIELDS_END};
static const Type summary_type = {
    .kind = K_STRUCT, .name = "SummaryRecord", .size = sizeof(SummaryRecord), .fields = summary_fields};

static const Variant entry_variants[] = {{LOG_PRINT, "print", &record_type},
                                         {LOG_OUTCOME, "outcome", &outcome_record_type},
                                         {LOG_SUMMARY, "summary", &summary_type},
                                         {0, nullptr, nullptr}};
const Type T_PRINT_LOG_ENTRY = {.kind = K_UNION,
                                .name = "PrintLogEntry",
                                .size = sizeof(PrintLogEntry),
                                .tag = "kind",
                                .variants = entry_variants,
                                .union_offset = offsetof(PrintLogEntry, print)};

static const Type opt_record = TYPE_PTR(record_type);
static const Type outcome_list = TYPE_LIST(outcome_record_type);
static const Type summary_list = TYPE_LIST(summary_type);
static const Field joined_fields[] = {FIELD(JoinedPrint, request_id, T_STR), FIELD(JoinedPrint, print, opt_record),
                                      FIELD(JoinedPrint, outcomes, outcome_list),
                                      FIELD(JoinedPrint, summaries, summary_list), FIELDS_END};
const Type T_JOINED_PRINT = {
    .kind = K_STRUCT, .name = "JoinedPrint", .size = sizeof(JoinedPrint), .fields = joined_fields};

bool print_outcome_of(PrintState to, PrintOutcome *out) {
    switch (to) {
    case PRINT_DONE: *out = OUTCOME_DONE; return true;
    case PRINT_FAILED: *out = OUTCOME_FAILED; return true;
    case PRINT_CANCELLED: *out = OUTCOME_CANCELLED; return true;
    default: return false;
    }
}

const char *came_out_label(CameOut c) {
    switch (c) {
    case CAME_OUT_GOOD: return "good";
    case CAME_OUT_FLAWED: return "flawed";
    case CAME_OUT_UNUSABLE: return "unusable";
    case CAME_OUT_NOT_SAID: return "not said";
    }
    return "not said";
}

void print_record_init(Arena *a, PrintRecord *out, const PrintRequest *r, PrintOutcome outcome, Str reason,
                       const DeviceInfo *device, const Spool *spool, Ts at) {
    const PrintSummary *s = &r->summary;
    *out = (PrintRecord){
        .at = local_time_text(a, at),
        .request_id = str_dup(a, r->id),
        .title = str_dup(a, r->title),
        .outcome = outcome,
        .reason = str_dup(a, reason),
        .printer = {.device_id = str_dup(a, r->device_id),
                    .name = device ? str_dup(a, device->name) : STR_NONE,
                    .model = device ? str_dup(a, device->model) : STR_NONE},
        .filament = {.material = str_dup(a, s->material),
                     .color = spool ? str_dup(a, spool->color) : STR_NONE,
                     .brand = spool ? str_dup(a, spool->brand) : STR_NONE,
                     .diameter_mm = spool ? SOME(OptF32, spool->diameter_mm) : (OptF32){},
                     .spool_id = str_dup(a, r->spool_id)},
        .preset = {.family = str_dup(a, s->preset_family),
                   .printer = STR_NONE,
                   .process = STR_NONE,
                   .filament = STR_NONE},
        .weight_g = s->weight_g,
        .print_time_s = {.estimated = s->time_s},
        .size_mm = s->size_mm,
        .layers = SOME(OptU32, s->layers),
        .nozzle_c = SOME(OptF32, s->nozzle_c),
        .bed_c = SOME(OptF32, s->bed_c),
    };
    list_for(StrPair, p, &s->settings) strmap_set(a, &out->settings_changed, str_dup(a, p->key), str_dup(a, p->value));
}

void outcome_record_init(Arena *a, OutcomeRecord *out, Str request_id, Str text, Ts at) {
    *out = (OutcomeRecord){
        .at = local_time_text(a, at), .request_id = str_dup(a, request_id), .text = str_dup(a, text), .by = BY_AGENT};
}

static Str entry_id(const PrintLogEntry *e) {
    switch (e->kind) {
    case LOG_PRINT: return e->print.request_id;
    case LOG_OUTCOME: return e->outcome.request_id;
    case LOG_SUMMARY: return e->summary.request_id;
    }
    return S("");
}

typedef struct Slot {
    size_t last; // the line of the last entry naming the print
    JoinedPrint print;
} Slot;

static int newest_first(const void *x, const void *y) {
    size_t a = ((const Slot *)x)->last, b = ((const Slot *)y)->last;
    return a < b ? 1 : a > b ? -1 : 0;
}

void print_log_join(Arena *a, const PrintLogEntryList *entries, JoinedPrintList *out) {
    Index *slot_of = index_new(a, entries->len);
    Slot *slots = NEW_N(a, Slot, entries->len);
    size_t count = 0;
    for (size_t line = 0; line < entries->len; line++) {
        const PrintLogEntry *entry = &entries->items[line];
        Str id = entry_id(entry);
        size_t at = count;
        if (index_put(slot_of, id, count))
            slots[count++].print.request_id = id;
        else
            index_get(slot_of, id, &at);
        Slot *slot = &slots[at];
        slot->last = line;
        switch (entry->kind) {
        case LOG_PRINT: slot->print.print = &entry->print; break;
        case LOG_OUTCOME: list_push(a, &slot->print.outcomes, entry->outcome); break;
        case LOG_SUMMARY: list_push(a, &slot->print.summaries, entry->summary); break;
        }
    }
    if (count) qsort(slots, count, sizeof(Slot), newest_first);
    *out = (JoinedPrintList){};
    for (size_t i = 0; i < count; i++) list_push(a, out, slots[i].print);
}

// ---- the file and the folders ---------------------------------------------------------------------------------------

struct PrintLog {
    Str path, folder; // folder STR_NONE: only the JSON lines are written
    Mutex writing;    // one write at a time, so writers never interleave
};

static Str heap_copy(Str s) {
    if (!str_is_some(s)) return STR_NONE;
    char *p = xmalloc(s.len + 1);
    if (s.len) memcpy(p, s.ptr, s.len);
    return (Str){p, s.len};
}

PrintLog *print_log_new(Str path, Str folder) {
    PrintLog *l = xmalloc(sizeof(PrintLog));
    l->path = heap_copy(path);
    l->folder = heap_copy(folder);
    mutex_init(&l->writing);
    return l;
}

void print_log_free(PrintLog *l) {
    if (!l) return;
    pthread_mutex_destroy(&l->writing);
    free((char *)l->path.ptr);
    free((char *)l->folder.ptr);
    free(l);
}

Str print_log_folder(const PrintLog *l) { return l->folder; }

// The callers say what they were doing and add the system's own words, as the Rust server did.
static bool system_error(Arena *a, int errnum, Err *err) {
    Str why = os_error(a, errnum);
    return fail(a, err, errnum, "%.*s", STR_ARG(why));
}

static bool append_to(Arena *a, Str path, Str data, Err *err) {
    Err e = {};
    return file_append(a, path, data, &e) || system_error(a, e.kind, err);
}

// Create `dir` so that only this user can open it: photos show the person's room.
static bool private_dir(Arena *a, Str dir, Err *err) {
    Err e = {};
    return make_dirs(a, dir, 0700, &e) || system_error(a, e.kind, err);
}

// The id as the end of a folder name. An agent may have typed it, so nothing in it can name another folder.
static Str id_part(Arena *a, Str request_id) {
    Buf out = {};
    for (size_t pos = 0, n = 0; pos < request_id.len && n < 64; n++) {
        uint32_t c = utf8_next(request_id, &pos);
        bool keep = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
        buf_char(&out, keep ? (char)c : '_');
    }
    return buf_take(&out, a);
}

// *dir is STR_NONE when the print has no folder.
static bool find_print_folder(Arena *a, Str folder, Str request_id, Str *dir, Err *err) {
    *dir = STR_NONE;
    Str part = id_part(a, request_id);
    Str ending = str_fmt(a, "_%.*s", STR_ARG(part));
    StrList names = {};
    Err e = {};
    if (!list_dir(a, folder, &names, &e)) return e.kind == ENOENT || system_error(a, e.kind, err);
    list_for(Str, name, &names) {
        if (str_ends(*name, ending)) {
            *dir = path_join(a, folder, *name);
            break;
        }
    }
    return true;
}

// The subfolder of one print, `<date>_<title>_<request id>`, created if it is not there. Its `.gitignore` ignores
// everything in it, so a record folder inside a repository is not committed by accident.
static bool print_folder(Arena *a, Str folder, Str request_id, Str title, Str *dir, Err *err) {
    if (!find_print_folder(a, folder, request_id, dir, err)) return false;
    if (str_is_some(*dir)) return true;
    Str date = str_sub(local_time_text(a, now_ms()), 0, 10);
    Buf words = {};
    bool gap = false;
    for (size_t pos = 0; pos < title.len;) {
        uint32_t c = utf8_next(title, &pos);
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
            if (gap && words.len) buf_char(&words, '-');
            buf_char(&words, (char)c);
            gap = false;
        } else {
            gap = true;
        }
    }
    Str name = str_sub(buf_take(&words, a), 0, 40);
    while (name.len && name.ptr[name.len - 1] == '-') name.len--;
    if (!name.len) name = S("print");
    Str part = id_part(a, request_id);
    Str made = path_join(a, folder, str_fmt(a, "%.*s_%.*s_%.*s", STR_ARG(date), STR_ARG(name), STR_ARG(part)));
    if (!private_dir(a, made, err)) return false;
    Err e = {};
    if (!file_write(a, path_join(a, made, S(".gitignore")), S("*\n"), 0666, &e)) return system_error(a, e.kind, err);
    *dir = made;
    return true;
}

// ---- Markdown -------------------------------------------------------------------------------------------------------

// The text on one line, so it cannot break the Markdown around it.
static Str one_line(Arena *a, Str text) {
    Buf out = {};
    Str word;
    while (str_next_word(&text, &word)) {
        if (out.len) buf_char(&out, ' ');
        buf_str(&out, word);
    }
    return buf_take(&out, a);
}

static void row(Arena *a, Buf *out, const char *name, Str value) {
    Str line = one_line(a, value);
    buf_fmt(out, "- **%s:** %.*s\n", name, STR_ARG(line));
}

// `print.md` for a print that ended. What the server does not know is left out.
static Str print_markdown(Arena *a, const PrintRecord *p) {
    Buf out = {};
    Str title = one_line(a, p->title);
    buf_fmt(&out, "# %.*s\n\n", STR_ARG(title));
    const char *outcome = p->outcome == OUTCOME_DONE ? "finished" : p->outcome == OUTCOME_FAILED ? "failed" : "stopped";
    row(a, &out, "Result", str_from(outcome));
    if (str_is_some(p->reason)) row(a, &out, "Why", p->reason);
    row(a, &out, "Ended", p->at);
    Str printer = str_is_some(p->printer.name) ? p->printer.name : p->printer.device_id;
    Str model = p->printer.model;
    if (str_is_some(model) && !str_eq(model, printer))
        printer = str_fmt(a, "%.*s (%.*s)", STR_ARG(printer), STR_ARG(model));
    row(a, &out, "Printer", printer);
    Buf filament = {};
    buf_str(&filament, p->filament.material);
    const Str more[] = {p->filament.color, p->filament.brand};
    for (size_t i = 0; i < COUNT_OF(more); i++) {
        if (!str_is_some(more[i])) continue;
        buf_str(&filament, S(", "));
        buf_str(&filament, more[i]);
    }
    row(a, &out, "Filament", buf_take(&filament, a));
    row(a, &out, "Weight", str_fmt(a, "%.1f g", (double)p->weight_g));
    if (p->used_g.has && p->outcome != OUTCOME_DONE)
        row(a, &out, "Filament used", str_fmt(a, "about %.1f g", (double)p->used_g.v));
    uint32_t seconds = p->print_time_s.estimated;
    row(a, &out, "Estimated time", str_fmt(a, "%u min", seconds / 60 + (seconds % 60 != 0)));
    if (p->size_mm.has) {
        const float *v = p->size_mm.v;
        row(a, &out, "Size", str_fmt(a, "%.1f x %.1f x %.1f mm", (double)v[0], (double)v[1], (double)v[2]));
    }
    if (p->layers.has) row(a, &out, "Layers", str_fmt(a, "%u", p->layers.v));
    if (p->nozzle_c.has && p->bed_c.has)
        row(a, &out, "Temperatures",
            str_fmt(a, "nozzle %.0f °C, bed %.0f °C", (double)p->nozzle_c.v, (double)p->bed_c.v));
    row(a, &out, "Preset family", p->preset.family);
    if (p->settings_changed.len) {
        Buf settings = {};
        list_for(StrPair, s, &p->settings_changed) {
            if (settings.len) buf_str(&settings, S(", "));
            buf_fmt(&settings, "%.*s = %.*s", STR_ARG(s->key), STR_ARG(s->value));
        }
        row(a, &out, "Settings", buf_take(&settings, a));
    }
    row(a, &out, "Request", p->request_id);
    buf_char(&out, '\n');
    return buf_take(&out, a);
}

static Str outcome_markdown(Arena *a, const OutcomeRecord *o) {
    Str text = one_line(a, o->text);
    return str_fmt(a, "**How it turned out** (%.*s): %.*s\n\n", STR_ARG(o->at), STR_ARG(text));
}

// The section for a data summary: the part as it came out, with every measurement next to its design value.
static Str summary_markdown(Arena *a, const SummaryRecord *m) {
    Buf out = {};
    Str model = one_line(a, m->model_asked);
    buf_fmt(&out, "## Summary (%.*s, written by `%.*s`)\n\n- **Came out:** %s\n", STR_ARG(m->at), STR_ARG(model),
            came_out_label(m->came_out));
    if (str_is_some(m->person_said)) {
        Str said = one_line(a, m->person_said);
        buf_fmt(&out, "- **The person said:** \"%.*s\"\n", STR_ARG(said));
    }
    list_for(Measurement, x, &m->measurements) {
        Str what = one_line(a, x->what);
        buf_fmt(&out, "- **%.*s:** ", STR_ARG(what));
        if (x->designed_mm.has && x->difference_mm.has)
            buf_fmt(&out, "designed %.2f mm, measured %.2f mm (%+.2f mm)", x->designed_mm.v, x->measured_mm,
                    x->difference_mm.v);
        else
            buf_fmt(&out, "measured %.2f mm", x->measured_mm);
        if (str_is_some(x->with)) {
            Str with = one_line(a, x->with);
            buf_fmt(&out, ", with %.*s", STR_ARG(with));
        }
        buf_char(&out, '\n');
    }
    Str text = one_line(a, m->text);
    buf_fmt(&out, "\n%.*s\n\n", STR_ARG(text));
    return buf_take(&out, a);
}

// ---- writing and reading --------------------------------------------------------------------------------------------

static bool write_entry(PrintLog *l, Arena *a, const PrintLogEntry *e, Err *err) {
    Str json = type_to_text(a, &T_PRINT_LOG_ENTRY, e);
    if (!append_to(a, l->path, str_fmt(a, "%.*s\n", STR_ARG(json)), err)) return false;
    if (!str_is_some(l->folder)) return true;
    Str id = entry_id(e);
    Str title = e->kind == LOG_PRINT ? e->print.title : S("");
    Str text = e->kind == LOG_PRINT     ? print_markdown(a, &e->print)
               : e->kind == LOG_OUTCOME ? outcome_markdown(a, &e->outcome)
                                        : summary_markdown(a, &e->summary);
    Str dir;
    if (!print_folder(a, l->folder, id, title, &dir, err)) return false;
    Str file = path_join(a, dir, S("print.md"));
    if (e->kind != LOG_PRINT && !file_exists(file) &&
        !append_to(a, file, str_fmt(a, "# Print %.*s\n\n", STR_ARG(id)), err))
        return false;
    return append_to(a, file, text, err);
}

bool print_log_append(PrintLog *l, Arena *a, const PrintLogEntry *e, Err *err) {
    lock(&l->writing);
    bool ok = write_entry(l, a, e, err);
    unlock(&l->writing);
    return ok;
}

// A missing file is an empty log; a line that is not a record is skipped.
bool print_log_read(PrintLog *l, Arena *a, PrintLogEntryList *out, Err *err) {
    *out = (PrintLogEntryList){};
    Str data;
    Err e = {};
    if (!file_read(a, l->path, SIZE_MAX, &data, &e)) return e.kind == ENOENT || system_error(a, e.kind, err);
    Str rest = utf8_lossy(a, data), line;
    while (str_next_line(&rest, &line)) {
        PrintLogEntry entry = {};
        if (type_parse(a, &T_PRINT_LOG_ENTRY, line, &entry, &(Err){})) list_push(a, out, entry);
    }
    return true;
}

bool print_log_joined(PrintLog *l, Arena *a, JoinedPrintList *out, Err *err) {
    PrintLogEntryList *entries = NEW(a, PrintLogEntryList);
    if (!print_log_read(l, a, entries, err)) return false;
    print_log_join(a, entries, out);
    return true;
}

// ---- photos ---------------------------------------------------------------------------------------------------------

static bool make_photos_dir(PrintLog *l, Arena *a, const PrintRequest *r, Str *dir, Err *err) {
    Str print;
    if (!print_folder(a, l->folder, r->id, r->title, &print, err)) return false;
    *dir = path_join(a, print, S("photos"));
    return private_dir(a, *dir, err);
}

bool print_log_make_photos_dir(PrintLog *l, Arena *a, const PrintRequest *r, Str *dir, Err *err) {
    *dir = STR_NONE;
    if (!str_is_some(l->folder)) return true;
    lock(&l->writing);
    bool ok = make_photos_dir(l, a, r, dir, err);
    unlock(&l->writing);
    return ok;
}

Str print_log_photos_dir(PrintLog *l, Arena *a, Str request_id) {
    Str print;
    if (!str_is_some(l->folder) || !find_print_folder(a, l->folder, request_id, &print, &(Err){}) ||
        !str_is_some(print))
        return STR_NONE;
    Str dir = path_join(a, print, S("photos"));
    return dir_exists(dir) ? dir : STR_NONE;
}

static bool write_photo(PrintLog *l, Arena *a, const PrintRequest *r, Str name, Str jpeg, Err *err) {
    Str dir;
    if (!print_log_make_photos_dir(l, a, r, &dir, err)) return false;
    if (!str_is_some(dir)) return true;
    Err e = {};
    return file_write(a, path_join(a, dir, name), jpeg, 0666, &e) || system_error(a, e.kind, err);
}

// A photo of a running print, named after `at`.
bool print_log_save_photo(PrintLog *l, Arena *a, const PrintRequest *r, Ts at, Str jpeg, Err *err) {
    Str time = str_dup(a, str_sub(local_time_text(a, at), 0, 19));
    time = str_replace(a, time, S(":"), S("-"));
    return write_photo(l, a, r, str_fmt(a, "%.*s.jpg", STR_ARG(time)), jpeg, err);
}

// The photo of a print that is over, which `print.md` then shows.
bool print_log_save_after_photo(PrintLog *l, Arena *a, const PrintRequest *r, Str jpeg, Err *err) {
    if (!write_photo(l, a, r, S(AFTER_PRINT_PHOTO), jpeg, err)) return false;
    if (!str_is_some(l->folder)) return true;
    lock(&l->writing);
    Str dir;
    bool ok =
        print_folder(a, l->folder, r->id, r->title, &dir, err) &&
        append_to(a, path_join(a, dir, S("print.md")), S("![After the print](photos/" AFTER_PRINT_PHOTO ")\n\n"), err);
    unlock(&l->writing);
    return ok;
}
