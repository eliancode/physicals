// `physical_briefing`: the full briefing for physical work (`briefing.md`).
//
// The server's MCP `instructions` stay one short paragraph, because every session with this server attached carries
// them, coding threads included. The briefing itself is only read by an agent the person asked for physical work, which
// the instructions tell it to call first.
#include "tools/internal.h"

// The text agents get; the reasons are in docs/agents.md.
static const char briefing[] = {
#embed "../../briefing.md"
};
// Added only when the person turned on `[print_log] agent_summary`. `{model}` is the model they chose.
static const char summaries[] = {
#embed "../../briefing-summaries.md"
};
// Added only when the person lets agents see the print photos.
static const char photos[] =
    "\n"
    "PRINT PHOTOS (the person lets you see them)\n"
    "The camera's photos of a print are in `photos/`, in the folder ending in `_<request id>` inside {folder}.\n"
    "`after-print.jpg` is the one after the print. Open them only when the person asks about that print, and only the\n"
    "few that help. They show the person's printer and room: do not copy them into a project, git, a pull request or\n"
    "an upload unless the person asks. A photo does not tell you that the bed is clear or the part is good.\n";

// Without `agent_summary_model` the briefing is exactly `briefing.md`: nothing about summaries or measuring, so no
// agent spends a token on it.
static Str briefing_text(Arena *a, const ToolDeps *deps) {
    Str folder = deps->print_log ? print_log_folder(deps->print_log) : STR_NONE;
    Buf text = {};
    buf_str(&text, (Str){briefing, sizeof briefing});
    if (str_is_some(deps->agent_summary_model) && str_is_some(folder)) {
        Str added = {summaries, sizeof summaries};
        added = str_replace(a, added, S("{model}"), deps->agent_summary_model);
        buf_str(&text, str_replace(a, added, S("{folder}"), folder));
    }
    if (deps->show_photos_to_agent && str_is_some(folder))
        buf_str(&text, str_replace(a, S(photos), S("{folder}"), folder));
    return buf_take(&text, a);
}

static bool physical_briefing(const ToolContext *ctx, Arena *a, const Json *input, Json *out, Err *err) {
    *out = json_from_str(briefing_text(a, ctx->deps));
    return true;
}

void add_briefing_tools(ToolRegistry *r, const ToolDeps *d) {
    Tool tool = {
        .name = "physical_briefing",
        .capability = CAP_READ_WORKSPACE,
        .description =
            "Read this before any physical work in a thread (designing a part, slicing, printing, filament): "
            "how to work with the project, where files go, design rules, and how print requests and "
            "approvals work. Returns plain text.",
        .input_schema = "{\"type\":\"object\",\"properties\":{},\"additionalProperties\":false}",
        .annotations = READ_ONLY,
        .call = physical_briefing,
    };
    Err err = {};
    if (!tools_add(r, &tool, &err)) die("%.*s", STR_ARG(err.msg));
}
