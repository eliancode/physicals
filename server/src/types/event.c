// The event union: its name, its stored text, reading a row back, copying.
#include "types/types.h"

Str event_type_name(const Event *e) {
    if (e->type == EVENT_UNKNOWN) return e->unknown.type_name;
    for (const Variant *v = T_EVENT.variants; v->name; v++)
        if (v->value == (int)e->type) return str_from(v->name);
    return S("");
}

Str event_stored_text(Arena *a, const Event *e) {
    if (e->type == EVENT_UNKNOWN) return json_text(a, &e->unknown.data);
    Buf text = {};
    JsonWriter w = jw_text_widened(&text);
    type_write(&w, &T_EVENT, e);
    return buf_take(&text, a);
}

// The tag in `data` decides, not the `type` column. A body that does not fit its tag is kept whole, like an unknown
// one.
void event_decode(Arena *a, Str type_name, uint32_t v, Json data, Event *out) {
    memset(out, 0, sizeof(*out));
    Err err = {};
    if (type_read(a, &T_EVENT, &data, out, &err)) return;
    memset(out, 0, sizeof(*out));
    out->type = EVENT_UNKNOWN;
    out->unknown = (struct EventUnknown){str_dup(a, type_name), v, data};
}

void event_copy(Arena *a, Event *out, const Event *e) {
    if (e->type != EVENT_UNKNOWN) {
        type_copy(a, &T_EVENT, out, e);
        return;
    }
    struct EventUnknown unknown = {str_dup(a, e->unknown.type_name), e->unknown.v, json_copy(a, &e->unknown.data)};
    memset(out, 0, sizeof(*out));
    out->type = EVENT_UNKNOWN;
    out->unknown = unknown;
}

void stored_event_copy(Arena *a, StoredEvent *out, const StoredEvent *e) {
    out->seq = e->seq;
    out->ts = e->ts;
    out->stream = (StreamId){e->stream.kind, str_dup(a, e->stream.id)};
    event_copy(a, &out->event, &e->event);
}

bool stored_event_write(JsonWriter *w, const StoredEvent *e) {
    if (e->event.type == EVENT_UNKNOWN) return false;
    type_write(w, &T_STORED_EVENT, e);
    return true;
}
