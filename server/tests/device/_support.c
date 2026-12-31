#pragma GCC diagnostic ignored "-Wunused-variable" // test.h keeps a list that only programs with tests use
#include "support.h"

Json as_golden(Arena *a, const Type *t, const void *value) {
    Json v;
    Err err = {};
    if (!json_parse(a, type_to_text(a, t, value), &v, &err)) die("cannot read back: %.*s", STR_ARG(err.msg));
    return v;
}

Json status_golden(Arena *a, const DeviceStatus *s) {
    Json v = as_golden(a, &T_DEVICE_STATUS, s);
    json_remove(&v, "ts");
    return v;
}

Json outcome_golden(Arena *a, bool ok, const Err *err) {
    Json out = json_obj();
    if (ok) {
        json_set(a, &out, "ok", json_from_bool(true));
        return out;
    }
    static const char *const kinds[] = {"other", "unreachable", "refused", "unsupported"};
    Json e = json_obj();
    json_set(a, &e, "kind", json_lit(kinds[err->kind]));
    json_set(a, &e, "text", json_from_str(device_error_text(a, err)));
    json_set(a, &out, "error", e);
    return out;
}

Json apply_op(Arena *a, Printer *p, const Json *op) {
    Str name = json_str(json_get(op, "op")), file = json_str(json_get(op, "file_name"));
    if (!str_is_some(file)) file = S("");
    Err err = {};
    if (str_eq(name, S("status"))) {
        DeviceStatus s;
        if (!printer_status(p, a, &s, &err)) return outcome_golden(a, false, &err);
        Json out = json_obj();
        json_set(a, &out, "status", status_golden(a, &s));
        return out;
    }
    if (str_eq(name, S("upload"))) {
        uint64_t len = 1;
        json_u64(json_get(op, "len"), &len);
        char *data = arena_alloc(a, len + 1);
        memset(data, 'g', len);
        return outcome_golden(a, printer_upload(p, a, file, (Str){data, len}, nullptr, &err), &err);
    }
    if (str_eq(name, S("start"))) {
        StartOptions opts = {.level_bed = json_bool(json_get(op, "level_bed"), false)};
        return outcome_golden(a, printer_start(p, a, file, opts, &err), &err);
    }
    if (str_eq(name, S("pause"))) return outcome_golden(a, printer_pause(p, a, &err), &err);
    if (str_eq(name, S("resume"))) return outcome_golden(a, printer_resume(p, a, &err), &err);
    if (str_eq(name, S("stop"))) return outcome_golden(a, printer_stop(p, a, &err), &err);
    if (str_eq(name, S("snapshot"))) {
        Str jpeg;
        return outcome_golden(a, printer_snapshot(p, a, &jpeg, &err), &err);
    }
    if (str_eq(name, S("time_lapse"))) {
        TimeLapseState state;
        Str video;
        return outcome_golden(a, printer_time_lapse(p, a, file, &state, &video, &err), &err);
    }
    if (str_eq(name, S("info"))) {
        PrinterProfile profile;
        printer_profile(p, a, &profile);
        Json out = json_obj();
        json_set(a, &out, "info", as_golden(a, &T_DEVICE_INFO, &p->info));
        json_set(a, &out, "profile", as_golden(a, &T_PRINTER_PROFILE, &profile));
        return out;
    }
    if (str_eq(name, S("sleep"))) {
        uint64_t ms = 0;
        json_u64(json_get(op, "ms"), &ms);
        sleep_ms((int64_t)ms);
        return json_null();
    }
    die("unknown op %.*s", STR_ARG(name));
}

Json drain(Arena *a, Sub *sub) {
    Json out = json_arr();
    Msg *m = nullptr;
    while (sub_recv(sub, 0, &m, nullptr) == SUB_OK) {
        json_push(a, &out, status_golden(a, msg_data(m)));
        msg_unref(m);
    }
    return out;
}

Json replace_all(Arena *a, const Json *v, Str from, Str to) {
    if (v->type == J_STR) return json_from_str(str_replace(a, v->s, from, to));
    if (v->type == J_ARR) {
        Json out = json_arr();
        for (size_t i = 0; i < v->arr.len; i++) json_push(a, &out, replace_all(a, &v->arr.items[i], from, to));
        return out;
    }
    if (v->type == J_OBJ) {
        Json out = json_obj();
        for (size_t i = 0; i < v->obj.len; i++)
            json_set_str(a, &out, v->obj.fields[i].key, replace_all(a, &v->obj.fields[i].value, from, to));
        return out;
    }
    return *v;
}

void check_json(const char *file, int line, const Json *got, const Json *want) {
    test_checks++;
    if (got && want && json_eq(got, want)) return;
    Arena *a = arena_new();
    Str g = got ? json_text(a, got) : S("(none)"), w = want ? json_text(a, want) : S("(none)");
    if (test_failures++ < 60)
        fprintf(stderr, "%s:%d: [%s]\n   got  %.*s\n   want %.*s\n", file, line, test_context, (int)MIN(g.len, 1500),
                g.ptr, (int)MIN(w.len, 1500), w.ptr);
    arena_free(a);
}

void parse_golden(Arena *a, const char *path, Json *out) {
    Err err = {};
    if (!json_parse(a, golden_read(a, path), out, &err)) die("%s: %.*s", path, STR_ARG(err.msg));
}

#ifdef _WIN32
#include "win/win.h"
#include <tlhelp32.h>

bool no_children(void) {
    HANDLE all = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    PROCESSENTRY32W entry = {.dwSize = sizeof entry};
    bool none = true;
    for (BOOL more = Process32FirstW(all, &entry); more; more = Process32NextW(all, &entry))
        if (entry.th32ParentProcessID == GetCurrentProcessId()) none = false;
    CloseHandle(all);
    return none;
}
#else
#include <errno.h>
#include <sys/wait.h>

// There is nothing left to wait for.
bool no_children(void) { return waitpid(-1, nullptr, WNOHANG) == -1 && errno == ECHILD; }
#endif
