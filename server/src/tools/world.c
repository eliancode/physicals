// The memory of the physical world: short observations about what exists, what was printed and how it turned out,
// shared by every agent thread on this machine.
//
// It is one file, `<data_dir>/observations.jsonl`, one JSON object per line, outside any repository. Agents add to it
// with `record_observation` and read it with `recall_observations`; the server adds a line itself when a print ends. An
// observation either belongs to one project (by its folder) or to the whole machine. The person may read and edit the
// file by hand: a line that is not an observation is skipped.
#include "tools/internal.h"

#include <errno.h>

struct WorldLog {
    Mutex writing; // one line at a time, so writers never interleave
    Str path;
    char owned[];
};

static const EnumName kind_names[] = {{OBS_PRINT, "print"},
                                      {OBS_OBJECT, "object"},
                                      {OBS_PRINTER, "printer"},
                                      {OBS_FILAMENT, "filament"},
                                      {OBS_WORKSHOP, "workshop"},
                                      {OBS_OTHER, "other"},
                                      {0, nullptr}};
static const Type T_OBSERVATION_KIND = TYPE_ENUM(ObservationKind, kind_names);
static const EnumName by_names[] = {{BY_AGENT, "agent"}, {BY_SERVER, "server"}, {0, nullptr}};
static const Type T_OBSERVED_BY = TYPE_ENUM(ObservedBy, by_names);

static const Field observation_fields[] = {
    FIELD(Observation, id, T_STR),
    FIELD(Observation, at, T_I64),
    FIELD(Observation, by, T_OBSERVED_BY),
    FIELD(Observation, kind, T_OBSERVATION_KIND),
    FIELD(Observation, text, T_STR),
    FIELD_F(Observation, project, T_OPT_STR, F_DEFAULT | F_SKIP_NONE),
    FIELD_F(Observation, print_request_id, T_OPT_STR, F_DEFAULT | F_SKIP_NONE),
    FIELD_F(Observation, thread_id, T_OPT_STR, F_DEFAULT | F_SKIP_NONE),
    FIELDS_END,
};
const Type T_OBSERVATION = TYPE_STRUCT(Observation, observation_fields);

WorldLog *world_new(Str path) {
    WorldLog *w = xmalloc(sizeof *w + path.len + 1);
    if (path.len) memcpy(w->owned, path.ptr, path.len);
    w->path = (Str){w->owned, path.len};
    mutex_init(&w->writing);
    return w;
}

void world_free(WorldLog *w) {
    if (!w) return;
    pthread_mutex_destroy(&w->writing);
    free(w);
}

void observation_init(Arena *a, Observation *o, ObservedBy by, ObservationKind kind, Str text) {
    *o = (Observation){.id = id_new(a, "obs_"), .at = now_ms(), .by = by, .kind = kind, .text = str_dup(a, text)};
}

bool world_append(WorldLog *w, Arena *a, const Observation *o, Err *err) {
    Buf line = {};
    JsonWriter writer = jw_text(&line);
    type_write(&writer, &T_OBSERVATION, o);
    buf_char(&line, '\n');
    Str data = buf_take(&line, a);
    lock(&w->writing);
    bool ok = file_append(a, w->path, data, err);
    unlock(&w->writing);
    return ok;
}

bool world_read(WorldLog *w, Arena *a, ObservationList *out, Err *err) {
    *out = (ObservationList){};
    Str text;
    Err cause = {};
    if (!file_read(a, w->path, SIZE_MAX, &text, &cause)) {
        if (cause.kind == ENOENT) return true; // an empty memory
        if (err) *err = cause;
        return false;
    }
    Str rest = utf8_lossy(a, text), line;
    while (str_next_line(&rest, &line)) {
        Observation o = {};
        Err skipped = {};
        if (type_parse(a, &T_OBSERVATION, line, &o, &skipped)) list_push(a, out, o);
    }
    return true;
}
