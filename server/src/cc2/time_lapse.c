// Time-lapse videos: status, the print history, asking the printer to make the video, and fetching it.
//
// Methods and fields from Elegoo's own client and community tools; not yet tried on a real printer.
#include "cc2/internal.h"

#define MAX_VIDEO ((size_t)256 << 20)

// The file an address from the print history names: its `file_name` parameter, the path of a full URL, or the address
// itself. The host in it is dropped, because the access code only ever goes to the configured printer.
static Str video_file(Str url) {
    url = str_trim(url);
    Str before, rest;
    if (str_cut(url, S("file_name="), &before, &rest)) {
        size_t end = 0;
        while (end < rest.len && rest.ptr[end] != '&' && rest.ptr[end] != '#') end++;
        return str_sub(rest, 0, end);
    }
    if (!str_cut(url, S("://"), &before, &rest)) return url;
    ptrdiff_t slash = str_find_char(rest, '/');
    return slash < 0 ? S("") : str_from_pos(rest, (size_t)slash);
}

static bool is_hex_digit(char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }

// Percent-encodes everything but unreserved characters and `/`. `keep_escapes` leaves a `%XX` that is there already.
static void add_encoded(Buf *out, Str value, bool keep_escapes) {
    for (size_t i = 0; i < value.len; i++) {
        unsigned char b = (unsigned char)value.ptr[i];
        bool escape = keep_escapes && b == '%' && value.len - i >= 3 && is_hex_digit(value.ptr[i + 1]) &&
                      is_hex_digit(value.ptr[i + 2]);
        bool plain = (b >= 'a' && b <= 'z') || (b >= 'A' && b <= 'Z') || (b >= '0' && b <= '9') || b == '-' ||
                     b == '.' || b == '_' || b == '~' || b == '/';
        if (escape || plain)
            buf_char(out, (char)b);
        else
            buf_fmt(out, "%%%02X", (unsigned)b);
    }
}

// The request line carries the access code: no error here may quote it.
static bool exchange(Arena *a, const Cc2Http *from, Conn *c, Str request, Cc2Reply *reply, Err *err) {
    Cc2Reader r = {.conn = c, .deadline = mono_ms() + from->download_ms};
    Err io = {};
    bool ok = conn_write(c, request.ptr, request.len, from->download_ms, nullptr, &io) &&
              cc2_read_reply(&r, a, MAX_VIDEO, reply, &io);
    cc2_reader_free(&r);
    if (ok) return true;
    if (io.kind == NET_TIMEOUT) {
        Str limit = cc2_duration(a, (uint64_t)from->download_ms);
        return fail(a, err, DEVICE_UNREACHABLE, "the time-lapse did not arrive within %.*s", STR_ARG(limit));
    }
    return fail(a, err, DEVICE_UNREACHABLE, "fetching the time-lapse failed: %.*s", STR_ARG(io.msg));
}

bool cc2_download_video(Arena *a, const Cc2Http *from, Str url, Str *video, Err *err) {
    Str file = video_file(url);
    if (!file.len) return fail(a, err, DEVICE_OTHER, "the printer gave no address for the time-lapse");
    Buf request = {};
    buf_str(&request, S("GET /download?X-Token="));
    add_encoded(&request, from->code, false);
    buf_str(&request, S("&file_name="));
    add_encoded(&request, file, true);
    buf_str(&request, S(" HTTP/1.1\r\nHost: "));
    buf_str(&request, from->host);
    buf_fmt(&request, ":%u\r\nUser-Agent: physical-tools\r\nConnection: close\r\n\r\n", (unsigned)from->port);

    Cc2Reply reply = {};
    Conn *c = cc2_dial_file_port(a, from, nullptr, err);
    bool ok = c && exchange(a, from, c, buf_view(&request), &reply, err);
    buf_free(&request);
    if (c) conn_close(c);
    if (!ok) return false;

    if (reply.status != 200) {
        ok = fail(a, err, DEVICE_REFUSED, "the printer answered the time-lapse download with HTTP %d", reply.status);
    } else {
        // A failure can come as a JSON or HTML page with status 200.
        size_t at = 0;
        while (at < reply.body.len && memchr(" \t\n\f\r", reply.body.ptr[at], 5)) at++;
        if (at == reply.body.len || reply.body.ptr[at] == '{' || reply.body.ptr[at] == '<')
            ok = fail(a, err, DEVICE_OTHER, "the printer answered the time-lapse download without a video");
    }
    if (!ok) {
        buf_free(&reply.body);
        return false;
    }
    // A video is large: the arena takes the buffer over instead of copying it.
    arena_defer(a, free, reply.body.ptr);
    *video = (Str){reply.body.ptr, reply.body.len};
    return true;
}

// The entry for this file that began last; of equal ones the last. A missing begin_time sorts lowest.
static const Json *latest_job(const Json *history, Str file_name) {
    const Json *list = json_get(history, "history_task_list"), *best = nullptr;
    bool best_has = false;
    int64_t best_begin = 0;
    for (size_t i = 0; json_is(list, J_ARR) && i < list->arr.len; i++) {
        const Json *job = &list->arr.items[i];
        Str name = json_str(json_get(job, "task_name"));
        if (!str_is_some(name) || !str_eq(name, file_name)) continue;
        int64_t begin = 0;
        bool has = cc2_int(json_get(job, "begin_time"), &begin);
        if (!best || (has && (!best_has || begin >= best_begin)) || (!has && !best_has)) {
            best = job;
            best_has = has;
            best_begin = begin;
        }
    }
    return best;
}

bool cc2_time_lapse(Cc2Session *s, const Cc2Http *http, DeviceId id, Arena *a, Str file_name, TimeLapseState *state,
                    Str *video, Err *err) {
    *video = STR_NONE;
    Json status, history, ignored;
    if (!cc2_session_call(s, a, M_STATUS, json_obj(), nullptr, &status, err)) return false;
    int64_t machine;
    if (cc2_int(json_get(json_get(&status, "machine_status"), "status"), &machine) && machine == CC2_COMPOSING) {
        *state = TIME_LAPSE_RENDERING;
        return true;
    }
    DeviceStatus mapped = cc2_map_status(a, id, &status);
    if (!status_accepts_job(&mapped))
        return fail(a, err, DEVICE_REFUSED, "the printer is busy; get the time-lapse when it is idle");
    if (!cc2_session_call(s, a, M_HISTORY, json_obj(), nullptr, &history, err)) return false;
    const Json *job = latest_job(&history, file_name);
    int64_t video_state = 0;
    if (!job || !cc2_int(json_get(job, "time_lapse_video_status"), &video_state) || video_state == 0) {
        *state = TIME_LAPSE_NOT_RECORDED;
        return true;
    }
    Str url = json_str(json_get(job, "time_lapse_video_url"));
    if (!str_is_some(url)) url = S("");
    switch (video_state) {
    case 1: { // recorded, but not yet made into a video
        Json params = json_obj();
        json_set(a, &params, "url", json_from_str(url));
        Err why = {};
        // It may answer only when the video is done, so no answer means it is working on it.
        if (!cc2_session_call(s, a, M_RENDER_TIME_LAPSE, params, nullptr, &ignored, &why) &&
            why.kind != DEVICE_UNREACHABLE) {
            if (err) *err = why;
            return false;
        }
        *state = TIME_LAPSE_RENDERING;
        return true;
    }
    case 2:
        if (!cc2_download_video(a, http, url, video, err)) return false;
        *state = TIME_LAPSE_READY;
        return true;
    case 3: return fail(a, err, DEVICE_OTHER, "the printer could not make the time-lapse video");
    default:
        return fail(a, err, DEVICE_OTHER, "the printer reports an unknown time-lapse state %lld",
                    (long long)video_state);
    }
}
