// What the types mean: stream keys, the print state machine, file names, spools, permissions.
#include <math.h>

#include "types/types.h"

// ---- streams --------------------------------------------------------------------------------------------------------
static const char *const stream_prefixes[] = {
    [STREAM_PRINT_REQUEST] = "preq", [STREAM_DEVICE] = "dev", [STREAM_SPOOL] = "spool"};

Str stream_key(Arena *a, StreamId s) {
    if (s.kind == STREAM_SERVER) return S("server");
    return str_fmt(a, "%s:%.*s", stream_prefixes[s.kind], STR_ARG(s.id));
}

bool stream_from_key(Str key, StreamId *out) {
    if (str_eq(key, S("server"))) {
        *out = (StreamId){STREAM_SERVER, STR_NONE};
        return true;
    }
    Str kind, id;
    if (!str_cut(key, S(":"), &kind, &id)) return false;
    for (StreamKind k = STREAM_PRINT_REQUEST; k <= STREAM_SPOOL; k++) {
        if (str_eq(kind, str_from(stream_prefixes[k]))) {
            *out = (StreamId){k, id};
            return true;
        }
    }
    return false;
}

// ---- devices --------------------------------------------------------------------------------------------------------
DeviceStatus status_offline(DeviceId id) {
    return (DeviceStatus){.device_id = id, .state = PRINTER_OFFLINE, .ts = now_ms()};
}

bool status_accepts_job(const DeviceStatus *s) { return s->state == PRINTER_IDLE || s->state == PRINTER_FINISHED; }

// ---- print requests -------------------------------------------------------------------------------------------------
bool print_state_terminal(PrintState s) {
    return s == PRINT_DONE || s == PRINT_FAILED || s == PRINT_DECLINED || s == PRINT_CANCELLED || s == PRINT_EXPIRED;
}

bool print_state_can_become(PrintState from, PrintState to) {
    switch (from) {
    case PRINT_DRAFTED: return to == PRINT_QUEUED || to == PRINT_CANCELLED;
    case PRINT_QUEUED: return to == PRINT_ARMED || to == PRINT_CANCELLED;
    // Back to queued: nothing was started, a person has to confirm again. Failed: the printer may or may not have.
    case PRINT_ARMED: return to == PRINT_RUNNING || to == PRINT_QUEUED || to == PRINT_FAILED || to == PRINT_CANCELLED;
    case PRINT_RUNNING: return to == PRINT_DONE || to == PRINT_FAILED || to == PRINT_CANCELLED;
    default: return false;
    }
}

const char *print_state_name(PrintState s) { return enum_name(&T_PRINT_STATE, (int)s); }

static bool is_digits(Str s) {
    for (size_t i = 0; i < s.len; i++)
        if (s.ptr[i] < '0' || s.ptr[i] > '9') return false;
    return true;
}

static bool is_clean_word(Str w) {
    for (size_t i = 0; i < w.len; i++) {
        char c = w.ptr[i];
        if (!(c >= 'a' && c <= 'z') && !(c >= '0' && c <= '9')) return false;
    }
    return w.len > 0;
}

// Words that say nothing about what a part is. A name made only of these, numbers and versions is refused.
static bool says_something(Str word) {
    static const char *const empty_words[] = {
        "a",      "cad",  "copy",  "draft",   "file", "final", "fixed", "gcode", "model", "new",      "object",
        "output", "part", "print", "reprint", "stl",  "temp",  "test",  "the",   "tmp",   "untitled", "version"};
    Str version = str_starts(word, S("v")) ? str_from_pos(word, 1) : word;
    if (is_digits(version)) return false;
    for (size_t i = 0; i < COUNT_OF(empty_words); i++)
        if (str_eq(word, str_from(empty_words[i]))) return false;
    return true;
}

bool check_file_name(Arena *a, Str name, Str *problem) {
    if (name.len == 0 || name.len > MAX_FILE_NAME) {
        *problem = str_fmt(a, "it must be 1 to %d characters", MAX_FILE_NAME);
        return false;
    }
    bool says = false;
    Str rest = name, word;
    while (str_next_split(&rest, '-', &word)) {
        if (!is_clean_word(word)) {
            *problem = S("use only lowercase letters and digits, words joined by single hyphens, no extension");
            return false;
        }
        says = says || says_something(word);
    }
    // An empty last part is a trailing hyphen.
    if (str_ends(name, S("-"))) {
        *problem = S("use only lowercase letters and digits, words joined by single hyphens, no extension");
        return false;
    }
    if (!says) {
        *problem = S("it does not say what the part is");
        return false;
    }
    return true;
}

// The last `count` characters.
static Str last_chars(Str s, size_t count) {
    size_t total = utf8_count(s);
    return total > count ? str_chars(s, total - count, count) : s;
}

Str printer_file(Arena *a, const PrintRequest *r) {
    if (str_is_some(r->file_name)) return str_fmt(a, "%.*s.gcode", STR_ARG(r->file_name));
    // Lowercase ASCII letters and digits of the title, every run of anything else as one hyphen, at most 40 bytes.
    char name[40];
    size_t len = 0;
    bool gap = false;
    for (size_t i = 0; i < r->title.len && len < sizeof(name); i++) {
        char c = r->title.ptr[i];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if (!(c >= 'a' && c <= 'z') && !(c >= '0' && c <= '9')) {
            gap = len > 0;
            continue;
        }
        if (gap) {
            name[len++] = '-';
            gap = false;
            if (len == sizeof(name)) break;
        }
        name[len++] = c;
    }
    while (len > 0 && name[len - 1] == '-') len--;
    Str words = len > 0 ? (Str){name, len} : S("print");
    Str tail = last_chars(r->id, 6);
    return str_fmt(a, "%.*s-%.*s.gcode", STR_ARG(words), STR_ARG(tail));
}

// ---- filament -------------------------------------------------------------------------------------------------------
bool spool_has_enough(const Spool *s, float grams) { return s->remaining_g >= grams + 10.0f; }

static OptU32 further_layer(OptU32 a, OptU32 b) {
    if (!a.has) return b;
    if (!b.has) return a;
    return SOME(OptU32, MAX(a.v, b.v));
}

PrintReach reach_further(PrintReach a, PrintReach b) {
    OptF32 progress = a.progress.has ? a.progress : b.progress;
    if (a.progress.has && b.progress.has) progress.v = fmaxf(a.progress.v, b.progress.v);
    return (PrintReach){
        .layer = further_layer(a.layer, b.layer),
        .total_layers = b.total_layers.has ? b.total_layers : a.total_layers,
        .progress = progress,
    };
}

OptF32 reach_share(PrintReach r) {
    if (r.layer.has && r.total_layers.has && r.total_layers.v > 0)
        return SOME(OptF32, fminf((float)r.layer.v / (float)r.total_layers.v, 1.0f));
    return r.progress;
}

// ---- permissions ----------------------------------------------------------------------------------------------------
#define BIT(c) (1u << (c))

uint32_t mode_capabilities(PermissionMode m) {
    uint32_t caps = BIT(CAP_READ_WORKSPACE) | BIT(CAP_READ_DEVICES) | BIT(CAP_FEEDBACK) | BIT(CAP_MEMORY);
    if (m == MODE_DESIGN || m == MODE_PLAN)
        caps |=
            BIT(CAP_WRITE_WORKSPACE) | BIT(CAP_RUN_CAD) | BIT(CAP_SLICE) | BIT(CAP_SIMULATE) | BIT(CAP_MANAGE_FILAMENT);
    if (m == MODE_PLAN) caps |= BIT(CAP_REQUEST_PRINT);
    return caps;
}

uint32_t permissions_granted(Permissions p) { return mode_capabilities(p.mode) | p.extra; }

bool permissions_allow(Permissions p, Capability c) { return (permissions_granted(p) & BIT(c)) != 0; }

const char *capability_name(Capability c) { return enum_name(&T_CAPABILITY, (int)c); }

bool capability_from_name(Str name, Capability *out) {
    int value;
    if (!enum_value(&T_CAPABILITY, name, &value)) return false;
    *out = (Capability)value;
    return true;
}

const char *mode_name(PermissionMode m) { return enum_name(&T_PERMISSION_MODE, (int)m); }

Permissions permissions_from_body(const PermissionsBody *body) {
    Permissions p = {.mode = body->mode, .extra = 0};
    list_for(Capability, c, &body->extra) p.extra |= BIT(*c);
    return p;
}

PermissionsBody permissions_to_body(Arena *a, Permissions p) {
    PermissionsBody body = {.mode = p.mode};
    for (Capability c = 0; c < CAP_COUNT; c++)
        if (p.extra & BIT(c)) list_push(a, &body.extra, c);
    return body;
}
