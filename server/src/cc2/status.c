// The CC2's numbers, and the mapping of a `1002` status reply onto the device standard.
//
// The tables come from the old harness; machine status codes and the sub-status codes seen during a print were read off
// a real CC2 (fw 02.01.01.13, 2026-11-27). A code that is not listed maps to a conservative state (busy, or printing
// inside a job) and keeps its number in the message, so it is visible and never silently "idle".
#include "cc2/internal.h"

#include <math.h>

#define STOPPED 2504

const char *cc2_machine_status(int64_t code, PrinterState *state) {
    PrinterState s = PRINTER_BUSY;
    const char *label = "unknown machine status";
    switch (code) {
    case 0: label = "initializing"; break;
    case 1: s = PRINTER_IDLE, label = "idle"; break;
    case 2: s = PRINTER_PRINTING, label = "printing"; break;
    case 3:
    case 4: label = "filament operating"; break;
    case 5: s = PRINTER_PREPARING, label = "auto leveling"; break;
    case 6: label = "PID calibrating"; break;
    case 7: label = "resonance testing"; break;
    case 8: label = "self check"; break;
    case 9: label = "updating"; break;
    case 10: s = PRINTER_PREPARING, label = "homing"; break;
    // Staging a queued file transfers it without starting a job.
    case 11: label = "transferring a file"; break;
    case CC2_COMPOSING: label = "composing the timelapse video"; break;
    case 13: label = "extruder operating"; break;
    case 14: s = PRINTER_ERROR, label = "emergency stop"; break;
    case 15: label = "power loss recovery"; break;
    default: break;
    }
    *state = s;
    return label;
}

const char *cc2_print_sub_status(int64_t code, PrinterState *state) {
    switch (code) {
    case 1045:
    case 1096:
    case 1405:
    case 1906: *state = PRINTER_PREPARING; return "preheating";
    case 2801: *state = PRINTER_PREPARING; return "homing";
    case 2901: *state = PRINTER_PREPARING; return "leveling";
    // "resuming" heats back up before it prints again.
    case 2401: *state = PRINTER_PREPARING; return "resuming";
    case 2075:
    case 2402:
    case 2802:
    case 2902: *state = PRINTER_PRINTING; return "printing";
    case 2077: *state = PRINTER_FINISHED; return "complete";
    case 2501: *state = PRINTER_PRINTING; return "pausing";
    case 2502:
    case 2505: *state = PRINTER_PAUSED; return "paused";
    case 2503: *state = PRINTER_BUSY; return "stopping";
    case STOPPED: *state = PRINTER_FINISHED; return "stopped";
    default: return nullptr;
    }
}

const char *cc2_error_text(int64_t code) {
    switch (code) {
    case 109: return "filament runout";
    case 1000: return "access code rejected";
    case 1001: return "unknown method";
    case 1003: return "invalid parameter";
    case 1004: return "file write failed";
    case 1009: return "printer busy";
    case 1010: return "not printing";
    case 1019: return "could not make the time-lapse video";
    case 1020: return "no such time-lapse";
    case 1021: return "print file not found";
    case 1026: return "no bed mesh: run auto leveling";
    case 9000: return "upload offset mismatch";
    case 9001: return "file open failed";
    case 9002: return "file write error";
    case 9004: return "MD5 check failed";
    default: return "unknown";
    }
}

bool cc2_int(const Json *v, int64_t *out) {
    if (json_i64(v, out)) return true;
    double f;
    if (!json_f64(v, &f)) return false;
    f = round(f);
    // Saturating, as Rust casts: the printer may send any number.
    if (isnan(f))
        *out = 0;
    else if (f >= 9223372036854775807.0)
        *out = INT64_MAX;
    else if (f <= -9223372036854775808.0)
        *out = INT64_MIN;
    else
        *out = (int64_t)f;
    return true;
}

void cc2_classify(Arena *a, int64_t machine, int64_t sub, Str print_state, PrinterState *state, Str *message,
                  bool *job_cancelled) {
    const char *label = cc2_machine_status(machine, state);
    *message = STR_NONE;
    *job_cancelled = false;
    if (machine != 2) {
        if (*state == PRINTER_IDLE) return;
        if (strcmp(label, "unknown machine status") == 0)
            *message = str_fmt(a, "unknown machine status %lld", (long long)machine);
        else
            *message = str_from(label);
        return;
    }
    label = cc2_print_sub_status(sub, state);
    if (label) {
        if (strcmp(label, "printing") != 0) *message = str_from(label);
        *job_cancelled = sub == STOPPED;
    } else if (str_eq(print_state, S("paused"))) {
        *state = PRINTER_PAUSED, *message = S("paused");
    } else if (str_eq(print_state, S("complete"))) {
        *state = PRINTER_FINISHED, *message = S("complete");
    } else if (str_eq(print_state, S("cancelled")) || str_eq(print_state, S("stopped"))) {
        *state = PRINTER_FINISHED, *message = S("stopped"), *job_cancelled = true;
    } else if (str_eq(print_state, S("error"))) {
        *state = PRINTER_ERROR, *message = S("print error");
    } else {
        *state = PRINTER_PRINTING;
        *message = str_fmt(a, "unknown print sub-status %lld", (long long)sub);
    }
}

static int64_t int_at(const Json *v, const char *key) {
    int64_t out = 0;
    cc2_int(json_get(v, key), &out);
    return out;
}

// The exceptions that are not zero, as one message; STR_NONE when there are none.
static Str exception_message(Arena *a, const Json *list) {
    Buf text = {};
    bool any = false;
    for (size_t i = 0; json_is(list, J_ARR) && i < list->arr.len; i++) {
        int64_t code;
        if (!cc2_int(&list->arr.items[i], &code) || code == 0) continue;
        if (any) buf_str(&text, S(", "));
        any = true;
        const char *known = cc2_error_text(code);
        if (strcmp(known, "unknown") == 0)
            buf_fmt(&text, "printer exception %lld", (long long)code);
        else
            buf_fmt(&text, "%s (%lld)", known, (long long)code);
    }
    return any ? buf_take(&text, a) : STR_NONE;
}

static OptF32 temperature(const Json *status, const char *part) {
    double t;
    if (!json_f64(json_get(json_get(status, part), "temperature"), &t)) return (OptF32){};
    return (OptF32)SOME(OptF32, (float)t);
}

// Negative is 0, the fraction is cut, too large is the largest.
static OptU32 count_at(const Json *v, const char *key) {
    double f;
    if (!json_f64(json_get(v, key), &f)) return (OptU32){};
    uint32_t n = !(f > 0) ? 0 : f >= (double)UINT32_MAX ? UINT32_MAX : (uint32_t)f;
    return (OptU32)SOME(OptU32, n);
}

DeviceStatus cc2_map_status(Arena *a, DeviceId id, const Json *status) {
    const Json *machine = json_get(status, "machine_status"), *print = json_get(status, "print_status");
    DeviceStatus out = status_offline(str_dup(a, id));
    cc2_classify(a, int_at(machine, "status"), int_at(machine, "sub_status"), json_str(json_get(print, "state")),
                 &out.state, &out.message, &out.job_cancelled);

    // An active exception is an error, unless the job already ended (a stop or a finish leaves old ones around).
    Str exceptions = exception_message(a, json_get(machine, "exception_status"));
    if (str_is_some(exceptions) && out.state != PRINTER_FINISHED) {
        out.state = PRINTER_ERROR;
        out.message = exceptions;
    }
    out.nozzle_c = temperature(status, "extruder");
    out.bed_c = temperature(status, "heater_bed");

    Str job = json_str(json_get(print, "filename"));
    bool in_job = out.state == PRINTER_PREPARING || out.state == PRINTER_PRINTING || out.state == PRINTER_PAUSED ||
                  out.state == PRINTER_FINISHED || out.state == PRINTER_ERROR;
    if (!in_job || !str_is_some(job) || job.len == 0) return out;
    out.job_file = str_dup(a, job);
    // `progress` is a percentage; the print status wins over the machine status's copy.
    double percent;
    if (json_f64(json_get(print, "progress"), &percent) || json_f64(json_get(machine, "progress"), &percent)) {
        double share = percent / 100.0;
        share = share < 0.0 ? 0.0 : share > 1.0 ? 1.0 : share;
        out.progress = (OptF32)SOME(OptF32, (float)share);
    }
    out.layer = count_at(print, "current_layer");
    out.total_layers = count_at(print, "total_layer");
    out.remaining_s = count_at(print, "remaining_time_sec");
    return out;
}
