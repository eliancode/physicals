// The driver's config and the access code.
//
// The access code is a secret: it comes from a file (or an environment variable the config names) and never appears in
// a log line or an error.
#include "cc2/internal.h"

#include <errno.h>

#define MAX_CODE_FILE 65535 // what an MQTT password can hold

static const Field CONFIG_FIELDS[] = {
    FIELD(Cc2Config, host, T_STR),
    FIELD_F(Cc2Config, serial, T_OPT_STR, F_DEFAULT),
    FIELD_F(Cc2Config, access_code_file, T_OPT_STR, F_DEFAULT),
    FIELD_F(Cc2Config, access_code_env, T_OPT_STR, F_DEFAULT),
    FIELD_F(Cc2Config, mqtt_port, T_U32, F_DEFAULT),
    FIELD_F(Cc2Config, http_port, T_U32, F_DEFAULT),
    FIELD_F(Cc2Config, discovery_port, T_U32, F_DEFAULT),
    FIELD_F(Cc2Config, camera_port, T_U32, F_DEFAULT),
    FIELD_F(Cc2Config, poll_interval_ms, T_U64, F_DEFAULT),
    FIELD_F(Cc2Config, request_timeout_ms, T_U64, F_DEFAULT),
    FIELDS_END,
};
static const Type T_CONFIG = TYPE_STRICT(Cc2Config, CONFIG_FIELDS);

static bool bad(Arena *a, Err *err, const char *what) {
    return fail(a, err, DEVICE_OTHER, "invalid elegoo-cc2 config: %s", what);
}

// A serial goes into MQTT topic names, so it must not carry `/`, `+` or `#`.
bool cc2_serial_valid(Str s) {
    if (s.len == 0 || s.len > 64) return false;
    for (size_t i = 0; i < s.len; i++) {
        char c = s.ptr[i];
        bool alnum = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
        if (!alnum && c != '-' && c != '_') return false;
    }
    return true;
}

static bool is_bare_host(Str host) {
    for (size_t at = 0; at < host.len;) {
        size_t from = at;
        uint32_t c = utf8_next(host, &at);
        bool control = c < 0x20 || (c >= 0x7F && c <= 0x9F);
        bool space = str_trim(str_sub(host, from, at)).len == 0;
        if (control || space || c == '/' || c == '\\' || c == '@') return false;
    }
    return true;
}

bool cc2_config_read(Arena *a, const Json *config, Cc2Config *out, Err *err) {
    Json none = json_null();
    *out = (Cc2Config){.mqtt_port = 1883,
                       .http_port = 80,
                       .discovery_port = 52700,
                       .camera_port = 8080,
                       .poll_interval_ms = 3000,
                       .request_timeout_ms = 10000};
    Err why = {};
    if (!type_read(a, &T_CONFIG, config ? config : &none, out, &why))
        return fail(a, err, DEVICE_OTHER, "invalid elegoo-cc2 config: %.*s", STR_ARG(why.msg));
    const uint32_t ports[] = {out->mqtt_port, out->http_port, out->discovery_port, out->camera_port};
    for (size_t i = 0; i < COUNT_OF(ports); i++)
        if (ports[i] > UINT16_MAX)
            return fail(a, err, DEVICE_OTHER, "invalid elegoo-cc2 config: invalid value: integer `%u`, expected u16",
                        ports[i]);

    if (out->host.len == 0 || !str_eq(str_trim(out->host), out->host))
        return bad(a, err, "`host` is empty or has surrounding whitespace");
    if (!is_bare_host(out->host)) return bad(a, err, "`host` must be a bare IP or host name");
    if (str_is_some(out->serial) && !cc2_serial_valid(out->serial))
        return bad(a, err, "`serial` may only hold letters, digits, `-` and `_`");
    bool file = str_is_some(out->access_code_file), env = str_is_some(out->access_code_env);
    if (!file && !env)
        return bad(
            a, err,
            "set `access_code_file` (or `access_code_env`): the access code is never read from the config itself");
    if (file && env) return bad(a, err, "set only one of `access_code_file` and `access_code_env`");
    if (out->poll_interval_ms < 500) return bad(a, err, "`poll_interval_ms` must be at least 500");
    if (out->request_timeout_ms == 0) return bad(a, err, "`request_timeout_ms` must be positive");
    return true;
}

// Rust's names for the ways a file can fail to open.
static const char *io_kind(int errnum) {
    switch (errnum) {
    case ENOENT: return "entity not found";
    case EACCES:
    case EPERM: return "permission denied";
    case EISDIR: return "is a directory";
    case ENOTDIR: return "not a directory";
    case ENAMETOOLONG: return "invalid filename";
    case EFBIG: return "file too large";
    default: return nullptr;
    }
}

static bool unreadable(Arena *a, Err *err, Str path, Str why) {
    return fail(a, err, DEVICE_OTHER, "cannot read the access code file %.*s: %.*s", STR_ARG(path), STR_ARG(why));
}

bool cc2_access_code(Arena *a, const Cc2Config *c, Str *code, Err *err) {
    Str raw = STR_NONE;
    if (str_is_some(c->access_code_file)) {
        Err why = {};
        if (!file_read(a, c->access_code_file, MAX_CODE_FILE, &raw, &why)) {
            const char *kind = io_kind(why.kind);
            return unreadable(a, err, c->access_code_file, kind ? str_from(kind) : os_error(a, why.kind));
        }
        if (!utf8_valid(raw)) return unreadable(a, err, c->access_code_file, S("invalid data"));
    } else {
        Str name = c->access_code_env;
        // getenv cannot be asked for these names, and no variable is called them.
        if (str_find_char(name, '=') < 0 && str_find_char(name, '\0') < 0) raw = env_get(str_c(a, name));
        if (!str_is_some(raw) || !utf8_valid(raw))
            return fail(a, err, DEVICE_OTHER, "the environment variable %.*s (access_code_env) is not set",
                        STR_ARG(name));
    }
    Str trimmed = str_trim(raw);
    if (trimmed.len == 0) return fail(a, err, DEVICE_OTHER, "the access code source is empty");
    *code = str_dup(a, trimmed);
    return true;
}
