// A simulation store in the kit's folder and the simulation tools over it.
#pragma once
#include "tools/_build_replay.h"

typedef struct BuildSims {
    Kit *k;
    SimStore store;
    Catalog catalog;
    ToolRegistry *r;
} BuildSims;

// `builtin` takes the server's own catalog, otherwise there is one stand-in simulator, `fake`, already installed, with
// the programs `work` (writes nothing) and `sleepy`.
BuildSims *build_sims_new(bool builtin);
void build_sims_free(BuildSims *s);
void build_put(Arena *a, Str path, const char *data, mode_t mode); // creates the folders
