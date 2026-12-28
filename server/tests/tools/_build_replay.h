// Replays the tool calls of a golden transcript (tests/golden/server/transcripts) against a registry, without the
// server. For the CAD, simulation, summary and print log tests.
#pragma once
#include "test.h"
#include "tools/_core_kit.h"

typedef struct BuildReplay BuildReplay;
struct BuildReplay {
    const ToolRegistry *registry;
    Kit *kit;
    StrMap names;   // placeholders the transcript uses ("<run-1>") -> what this run made
    StrMap renames; // text replaced in every request and expected answer
    StrList skip;   // step names not to run
    // Called before each step, for what the recorder did without writing it down.
    void (*before)(BuildReplay *replay, Str step);
};

Json build_json(Arena *a, const char *text);
// Calls a tool; `*error` is STR_NONE when it worked, otherwise the message.
Json build_call(Kit *k, const ToolRegistry *r, const ToolContext *ctx, const char *name, const Json *input, Str *error);
// Runs every tools/call of the transcript and checks its answer. Returns how many it ran.
size_t build_replay(BuildReplay *replay, const char *transcript);
