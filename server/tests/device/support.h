// What the device tests share: comparing with goldens.
#pragma once
#include "device/internal.h"
#include "test.h"

// A value as the Rust recorder wrote it: floats in their shortest form, statuses without the time.
Json as_golden(Arena *a, const Type *t, const void *value);
Json status_golden(Arena *a, const DeviceStatus *s);
Json outcome_golden(Arena *a, bool ok, const Err *err); // {"ok": true} or {"error": {kind, text}}
// {"status": ...}, {"ok": true}, {"info": ..., "profile": ...}, {"error": ...}: one `do` of a golden on a printer.
Json apply_op(Arena *a, Printer *p, const Json *op);
// Every status pending on the subscription.
Json drain(Arena *a, Sub *sub);
bool no_children(void); // every process this one started has ended and has been waited for
Json replace_all(Arena *a, const Json *v, Str from, Str to); // in every string
#define CHECK_JSON(got, want) check_json(__FILE__, __LINE__, (got), (want))
void check_json(const char *file, int line, const Json *got, const Json *want);
void parse_golden(Arena *a, const char *path, Json *out);
