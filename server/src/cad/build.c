// What each command does, in the working process: load and run the part, check the design, write its files and measure
// them. The order of the steps, the keys of the report and the texts are those of cad_build.py.
#include "base/os.h"
#include "cad/measure.h"
#include "cad/run.h"

#include <dlfcn.h>
#include <errno.h>
#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>

constexpr int COMPARE_TIMEOUT_S = 25;
constexpr int CLASH_TIMEOUT_S = 40;
constexpr size_t MAX_CHILD_ANSWER = 16 << 20;

// A value of an object that is ours, to change it.
static Json *field(Json *object, const char *key) { return (Json *)json_get(object, key); }

static void append_text(Arena *a, Json *array, Str text) { json_push(a, array, json_from_str(text)); }

// The object with `ok` in front, whether or not it came with one.
static Json answered(Arena *a, const Json *fields) {
    Json out = json_obj();
    json_set(a, &out, "ok", json_from_bool(json_bool(json_get(fields, "ok"), true)));
    for (size_t i = 0; fields->type == J_OBJ && i < fields->obj.len; i++)
        if (!str_eq(fields->obj.fields[i].key, S("ok")))
            json_set_str(a, &out, fields->obj.fields[i].key, fields->obj.fields[i].value);
    return out;
}

static bool move_file(Arena *a, Str from, Str to, Err *err) {
    if (rename(str_c(a, from), str_c(a, to)) == 0) return true;
    return fail(a, err, errno, "cannot write `%.*s`: %.*s", STR_ARG(to), STR_ARG(os_error(a, errno)));
}

// ---- children of this program ---------------------------------------------------------------------------------------
// The comparison and the search for clashes run apart: a boolean between two almost equal solids can hang inside the
// kernel, where no time limit reaches it.

typedef struct Child {
    Proc proc;
    int answer; // a file of memory it writes to, so that it never waits for us
    bool running;
} Child;

static Child child_start(Arena *a, const char *command, const char *key1, Str value1, const char *key2, Str value2) {
    Child child = {.answer = memfd_create("child", MFD_CLOEXEC)};
    if (child.answer < 0) return child;
    ProcSpec spec = {.in = FD_NULL, .out = child.answer, .err = FD_NULL, .die_with_parent = true};
    list_push(a, &spec.argv, S("/proc/self/exe"));
    list_push(a, &spec.argv, str_from(command));
    list_push(a, &spec.argv, str_from(key1));
    list_push(a, &spec.argv, value1);
    if (key2) {
        list_push(a, &spec.argv, str_from(key2));
        list_push(a, &spec.argv, value2);
    }
    Err err = {};
    child.running = proc_start(a, &spec, &child.proc, &err);
    return child;
}

static void child_close(Child *child) {
    if (child->running) proc_close(&child->proc);
    child->running = false;
    if (child->answer >= 0) close(child->answer);
    child->answer = -1;
}

// The child's answer without its `ok`. False: *why says why there is none.
static bool child_finish(Arena *a, Child *child, int timeout_s, Json *out, Str *why) {
    *why = S("it crashed");
    bool ok = false;
    if (child->running && !proc_wait(&child->proc, (int64_t)timeout_s * 1000, nullptr)) {
        *why = str_fmt(a, "it took over %d s", timeout_s);
    } else if (child->running) {
        off_t size = lseek(child->answer, 0, SEEK_END);
        if (size > 0 && (size_t)size <= MAX_CHILD_ANSWER) {
            char *data = arena_alloc(a, (size_t)size + 1);
            ssize_t got = pread(child->answer, data, (size_t)size, 0);
            Str text = str_trim((Str){data, got > 0 ? (size_t)got : 0});
            ptrdiff_t newline = str_rfind_char(text, '\n');
            if (newline >= 0) text = str_from_pos(text, (size_t)newline + 1);
            Json parsed;
            Err err = {};
            if (json_parse(a, text, &parsed, &err) && json_is(&parsed, J_OBJ)) {
                if (json_bool(json_get(&parsed, "ok"), false)) {
                    *out = json_obj();
                    for (size_t i = 0; i < parsed.obj.len; i++)
                        if (!str_eq(parsed.obj.fields[i].key, S("ok")))
                            json_set_str(a, out, parsed.obj.fields[i].key, parsed.obj.fields[i].value);
                    ok = true;
                } else if (str_is_some(json_str(json_get(&parsed, "error")))) {
                    *why = json_str(json_get(&parsed, "error"));
                }
            }
        }
    }
    child_close(child);
    return ok;
}

static Child compare_start(Arena *a, Str old, Str new_step) {
    return child_start(a, "compare", "--old", old, "--new", new_step);
}

static Json compare_change(Arena *a, Child *child) {
    Json change;
    Str why;
    if (child_finish(a, child, COMPARE_TIMEOUT_S, &change, &why)) return change;
    change = json_obj();
    json_set(a, &change, "note", json_from_str(str_fmt(a, "not compared with the last build: %.*s", STR_ARG(why))));
    return change;
}

// ---- the agent's part -----------------------------------------------------------------------------------------------

typedef Shape (*PartFunction)(void);

static bool run_part(const CadJob *job, Shape *result, Err *err) {
    Arena *a = cad_arena;
    Str folder = path_dir(job->source), file = path_name(job->source);
    cad_folder = str_c(a, folder);
    if (chdir(cad_folder) != 0)
        return fail(a, err, errno, "cannot enter `%.*s`: %.*s", STR_ARG(folder), STR_ARG(os_error(a, errno)));
    cad_phase(PHASE_RUN);
    pid_t self = getpid();
    cad_printing(true);
    void *library = dlopen(str_c(a, job->library), RTLD_NOW | RTLD_LOCAL);
    PartFunction part = library ? (PartFunction)dlsym(library, "part") : nullptr;
    if (part) *result = part();
    if (getpid() != self) _exit(0); // the part forked and both came back
    cad_printing(false);
    if (!library) {
        Str why = str_from(dlerror());
        ptrdiff_t at = str_find(why, S("undefined symbol: "));
        if (at >= 0)
            return fail(a, err, 0,
                        "%.*s: `%.*s` is used but defined nowhere: a function that was declared and never written?",
                        STR_ARG(file), STR_ARG(str_from_pos(why, (size_t)at + strlen("undefined symbol: "))));
        return fail(a, err, 0, "cannot load the compiled part: %.*s", STR_ARG(why));
    }
    if (!part)
        return fail(a, err, 0, "no `part` function in %.*s: write `Shape part(void)` that returns the finished shape",
                    STR_ARG(file));
    return true;
}

static bool has_solids(Shape s, int depth) {
    const CadNode *node = cad_node(s);
    if (node->kind == CAD_PLAIN) {
        Occ *solids;
        return node->occ && occ_subs(node->occ, OCC_SOLID, &solids) > 0;
    }
    list_for(Shape, child, &node->children) if (depth < 100 && has_solids(*child, depth + 1)) return true;
    return false;
}

// ---- build ----------------------------------------------------------------------------------------------------------

typedef struct Build {
    const CadJob *job;
    Shape result;
    Assembly of;
    CheckedPlans checked;
    Str staging, step, stl, plate, parts_folder; // where things go: the last four in the out folder
    Str new_step, new_stl;                       // in the staging folder
    Child comparing, clashing;
    Json report;
} Build;

static bool export_single(Build *b, Err *err) {
    Arena *a = cad_arena;
    cad_phase(PHASE_STL);
    if (!stl_write(b->of.whole, b->new_stl, err)) return false;
    cad_phase(PHASE_MEASURE);
    if (!measure_json(a, b->of.whole, b->new_stl, b->job->name, b->step, &b->report, err)) return false;
    json_set(a, &b->report, "stl", json_from_str(b->stl));
    const CadNode *node = cad_node(b->result);
    Json *warnings = field(&b->report, "warnings");
    if (node->kind == CAD_GROUP && node->children.len > 1 && warnings)
        append_text(a, warnings, S("to make this a design of several parts, give every child a `label`"));
    cad_phase(PHASE_DESCRIBE);
    Err bad = {};
    // Extra detail must not fail a build that worked.
    if (!describe_json(a, b->of.whole, &b->report, &bad))
        json_set(a, &b->report, "note",
                 json_from_str(str_fmt(a, "holes and walls could not be read (%.*s)", STR_ARG(bad.msg))));
    return true;
}

static bool export_assembly(Build *b, Err *err) {
    Arena *a = cad_arena;
    Str parts = path_join(a, b->staging, S("parts")), clashes = path_join(a, b->staging, S("clashes"));
    cad_phase(PHASE_PARTS);
    if (!make_dirs(a, parts, 0777, err) || !make_dirs(a, clashes, 0777, err)) return false;
    if (!clashes_prepare(a, &b->of, &b->checked, clashes, err)) return false;
    b->clashing = child_start(a, "clashes", "--folder", clashes, nullptr, STR_NONE);
    if (!assembly_export(a, &b->of, cad_plans(), &b->checked, b->job->name, b->step, b->staging, &b->report, err))
        return false;
    Json found, lines = json_arr();
    Str why;
    if (!child_finish(a, &b->clashing, CLASH_TIMEOUT_S, &found, &why)) {
        append_text(a, &lines, str_fmt(a, "not checked: %.*s", STR_ARG(why)));
    } else {
        StrList said = clash_lines(a, &found, &b->of, &b->checked);
        list_for(Str, line, &said) append_text(a, &lines, *line);
        int64_t unchecked;
        if (json_i64(json_get(&found, "unchecked"), &unchecked) && unchecked > 0)
            append_text(a, &lines,
                        str_fmt(a, "%lld checks left out for time: make parts simpler", (long long)unchecked));
    }
    json_set(a, &b->report, "clashes", lines);
    return true;
}

// The moves by name and the number of steps, and the comparison with the last build.
static void add_plans(Build *b) {
    Arena *a = cad_arena;
    Json *warnings = field(&b->report, "warnings");
    list_for(Str, warning, &b->checked.warnings) if (warnings) append_text(a, warnings, *warning);
    if (json_len(&b->checked.moves)) {
        Json names = json_arr();
        for (size_t i = 0; i < json_len(&b->checked.moves); i++)
            append_text(a, &names, json_str(json_get(json_at(&b->checked.moves, i), "name")));
        json_set(a, &b->report, "moves", names);
    }
    if (json_len(&b->checked.steps)) json_set(a, &b->report, "steps", json_from_u64(json_len(&b->checked.steps)));
}

// Moves what is in the staging folder to where it belongs and names what an earlier build left.
static bool move_in(Build *b, Err *err) {
    Arena *a = cad_arena;
    if (!move_file(a, b->new_step, b->step, err)) return false;
    StrList made = {};
    if (b->of.several) {
        if (!make_dirs(a, b->parts_folder, 0777, err)) return false;
        Json *parts = field(&b->report, "parts");
        for (size_t i = 0; i < json_len(parts); i++) {
            Json *part = &parts->arr.items[i];
            Str file = json_str(json_get(part, "stl"));
            if (!str_is_some(file)) continue;
            Str name = path_name(file), to = path_join(a, b->parts_folder, name);
            if (!move_file(a, path_join(a, path_join(a, b->staging, S("parts")), name), to, err)) return false;
            json_set(a, part, "stl", json_from_str(to));
            list_push(a, &made, to);
        }
        Json *plate = field(&b->report, "plate");
        if (plate && json_get(plate, "stl")) {
            if (!move_file(a, path_join(a, b->staging, path_name(b->plate)), b->plate, err)) return false;
            json_set(a, plate, "stl", json_from_str(b->plate));
            list_push(a, &made, b->plate);
        }
    } else {
        if (!move_file(a, b->new_stl, b->stl, err)) return false;
        list_push(a, &made, b->stl);
    }

    StrList there = {};
    list_push(a, &there, b->stl);
    list_push(a, &there, b->plate);
    StrList names = {};
    Err none = {};
    if (b->of.several && list_dir(a, b->parts_folder, &names, &none))
        list_for(Str, name, &names) if (str_ends(*name, S(".stl")))
            list_push(a, &there, path_join(a, b->parts_folder, *name));
    StrList old = {};
    list_for(Str, file,
             &there) if (file_exists(*file) && !dir_exists(*file) && !strlist_has(&made, *file) && old.len < 8) {
        Str below = str_from_pos(*file, b->job->out_dir.len);
        list_push(a, &old, str_starts(below, S("/")) ? str_from_pos(below, 1) : below);
    }
    Json *warnings = field(&b->report, "warnings");
    if (old.len && warnings)
        append_text(a, warnings,
                    str_fmt(a, "left from an earlier build, not part of this one: %.*s",
                            STR_ARG(str_join(a, old.items, old.len, S(", ")))));
    return true;
}

static void write_design_card(Build *b) {
    Arena *a = cad_arena;
    cad_phase(PHASE_DESIGN);
    Json shown = json_copy(a, &b->report);
    Json *warnings = field(&shown, "warnings");
    const Json *clashes = json_get(&b->report, "clashes");
    for (size_t i = 0; warnings && i < json_len(clashes); i++) append_text(a, warnings, json_str(json_at(clashes, i)));
    Str source;
    Err err = {};
    if (!file_read(a, b->job->source, 4 << 20, &source, &err) ||
        !design_write(a, &b->of, &b->checked, named_sizes(a, source), &shown, b->job->design, &err))
        // The card is extra: the part itself is built.
        json_set(a, &b->report, "note",
                 json_from_str(str_fmt(a, "no design card: it could not be drawn (%.*s)", STR_ARG(err.msg))));
}

static bool export_all(Build *b, Err *err) {
    Arena *a = cad_arena;
    cad_phase(PHASE_STEP);
    if (!assembly_write_step(a, b->result, b->new_step, err)) return false;
    if (file_exists(b->step) && !dir_exists(b->step)) b->comparing = compare_start(a, b->step, b->new_step);
    if (!(b->of.several ? export_assembly(b, err) : export_single(b, err))) return false;
    add_plans(b);
    if (b->comparing.running) {
        cad_phase(PHASE_COMPARE);
        json_set(a, &b->report, "change", compare_change(a, &b->comparing));
    }
    return move_in(b, err);
}

static bool build(const CadJob *job, Json *answer, Err *err) {
    Arena *a = cad_arena;
    Build b = {.job = job, .comparing.answer = -1, .clashing.answer = -1, .report = json_obj()};
    if (!run_part(job, &b.result, err)) return false;
    cad_phase(PHASE_CHECK);
    if (!has_solids(b.result, 0)) return fail(a, err, 0, "the result is empty: it contains no solids");
    if (!assembly_of(a, b.result, job->name, &b.of, err)) return false;
    b.checked = (CheckedPlans){.moves = json_arr(), .steps = json_arr(), .buy = json_arr(), .tools = json_arr()};
    if (!plans_check(a, cad_plans(), &b.of, &b.checked, err)) return false;

    if (!make_dirs(a, job->out_dir, 0777, err)) return false;
    // Written aside and moved in at the end, so a failed export leaves the last good files alone.
    char *staging = str_c(a, path_join(a, job->out_dir, S(".cad-build-XXXXXX")));
    if (!mkdtemp(staging))
        return fail(a, err, errno, "cannot write into `%.*s`: %.*s", STR_ARG(job->out_dir),
                    STR_ARG(os_error(a, errno)));
    b.staging = str_from(staging);
    cad_staging(b.staging);
    b.step = path_join(a, job->out_dir, str_fmt(a, "%.*s.step", STR_ARG(job->name)));
    b.stl = path_join(a, job->out_dir, str_fmt(a, "%.*s.stl", STR_ARG(job->name)));
    b.plate = path_join(a, job->out_dir, str_fmt(a, "%.*s-plate.stl", STR_ARG(job->name)));
    b.parts_folder = path_join(a, job->out_dir, S("parts"));
    b.new_step = path_join(a, b.staging, path_name(b.step));
    b.new_stl = path_join(a, b.staging, path_name(b.stl));

    bool ok = export_all(&b, err);
    child_close(&b.comparing);
    child_close(&b.clashing);
    Err ignored = {};
    (void)remove_tree(a, b.staging, &ignored);
    if (!ok) return false;

    if (str_is_some(job->design)) write_design_card(&b);
    if (job->views.len) {
        cad_phase(PHASE_PICTURE);
        Json image;
        if (!picture_json(a, b.of.whole, &job->views, nullptr, 0, (CadZoom){}, &image, err)) return false;
        json_set(a, &b.report, "image", image);
    }
    if (job->warnings.len) {
        Json *warnings = field(&b.report, "warnings");
        list_for(const Str, warning, &job->warnings) if (warnings)
            append_text(a, warnings, str_fmt(a, "the compiler warns: %.*s", STR_ARG(*warning)));
    }
    *answer = b.report;
    return true;
}

// ---- finished parts -------------------------------------------------------------------------------------------------

static bool inspect(const CadJob *job, Json *answer, Err *err) {
    Arena *a = cad_arena;
    cad_phase(PHASE_INSPECT);
    Json report;
    if (!inspect_json(a, job->file, &job->others, &report, err)) return false;
    if (str_is_some(job->compare_to)) {
        Child child = compare_start(a, job->compare_to, job->file);
        json_set(a, &report, "change", compare_change(a, &child));
    }
    *answer = answered(a, &report);
    return true;
}

static bool look(const CadJob *job, Json *answer, Err *err) {
    Arena *a = cad_arena;
    cad_phase(PHASE_READ);
    CadZoom zoom = {};
    if (str_is_some(job->zoom) && job->zoom.len && !zoom_parse(a, job->zoom, &zoom, err)) return false;
    Occ part = nullptr;
    if (!step_load(a, job->file, &part, err)) return false;
    Occ *others = NEW_N(a, Occ, job->others.len + 1);
    for (size_t i = 0; i < job->others.len; i++)
        if (!step_load(a, job->others.items[i], &others[i], err)) return false;
    cad_phase(PHASE_PICTURE);
    Json image;
    if (!picture_json(a, part, &job->views, others, (int)job->others.len, zoom, &image, err)) return false;
    *answer = json_obj();
    json_set(a, answer, "ok", json_from_bool(true));
    json_set(a, answer, "image", image);
    return true;
}

static bool compare(const CadJob *job, Json *answer, Err *err) {
    Arena *a = cad_arena;
    cad_phase(PHASE_READ);
    Occ was = nullptr, now = nullptr;
    if (!step_load(a, job->old_file, &was, err) || !step_load(a, job->new_file, &now, err)) return false;
    cad_phase(PHASE_COMPARE);
    Json change;
    if (!compare_json(a, was, now, &change, err)) return false;
    *answer = answered(a, &change);
    return true;
}

bool cad_work(const CadJob *job, Json *answer, Err *err) {
    switch (job->command) {
    case CAD_BUILD: return build(job, answer, err);
    case CAD_INSPECT: return inspect(job, answer, err);
    case CAD_LOOK: return look(job, answer, err);
    case CAD_COMPARE: return compare(job, answer, err);
    case CAD_CLASHES: break;
    }
    cad_phase(PHASE_CHECK);
    Json found;
    if (!clashes_json(cad_arena, job->folder, &found, err)) return false;
    *answer = answered(cad_arena, &found);
    return true;
}
