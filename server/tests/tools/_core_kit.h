// The test kit of the tools component: stores in a temporary folder, the fake printer `dev_one` and a print manager
// that starts no threads of its own. Nothing here touches the real server or a printer.
//
//     Kit *k = kit_new();
//     Json out; Err err = {};
//     bool ok = tools_invoke(registry, &k->ctx, k->a, S("list_devices"), &(Json){.type = J_OBJ}, &out, &err);
//     kit_free(k);
//
// Only what the kit itself needs is set in `deps`. Set `deps.slicer`, `deps.sim_*`, `deps.cad_program`,
// `deps.print_log` and the rest yourself before building a registry: `deps` is a plain struct and `ctx.deps` points at
// it.
#pragma once
#include "device/device.h"
#include "tools/internal.h"

typedef struct Kit {
    Arena *a;
    Str dir;       // the temporary folder, removed by kit_free
    Str workspace; // the only root: part.stl, part.step, part.gcode, part.py
    EventStore *events;
    BlobStore *blobs;
    Devices *devices;
    FakePrinter *printer;   // dev_one: elegoo-cc2 presets, PLA and PETG, 256 mm, records time-lapses
    PrintManager *printing; // analyzes every G-code as 12.5 g, 1 h, 100 layers; no watchers, no queue automation
    WorldLog *world;
    ToolDeps deps;
    ToolContext ctx; // roots = {workspace}, mode plan, no extra
} Kit;

Kit *kit_new(void);
void kit_free(Kit *k);
Str kit_path(Kit *k, const char *name); // workspace/name
ToolContext kit_ctx(Kit *k, PermissionMode mode, uint32_t extra);
// Files a request for dev_one, as the agent's tool would end up doing. Dies when it is refused.
PrintRequest kit_file(Kit *k, const char *title);
PrintState kit_state(Kit *k, Str request_id);

// Sends one request through a router, without a socket. `target` is path and query; `content_type` may be null.
HttpRes kit_http(Kit *k, const Router *r, const char *method, const char *target, const char *content_type, Str body);
