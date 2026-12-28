// `cad_guide`: how to write a part. The text is the top of cad.h itself, so it cannot fall behind the library.
#include "tools/internal.h"

static const char header[] = {
#embed "../cad/cad.h"
};
static const char example[] = {
#embed "../../examples/hinged_box.c"
};

typedef struct GuideInput {
    bool several_parts;
} GuideInput;
static const Field guide_fields[] = {FIELD_F(GuideInput, several_parts, T_BOOL, F_DEFAULT), FIELDS_END};
static const Type guide_input = {
    .kind = K_STRUCT, .name = "GuideInput", .size = sizeof(GuideInput), .fields = guide_fields};

// The comment in front of `#pragma once`, without the slashes.
static void guide_text(Buf *out) {
    Str rest = {header, sizeof header}, line;
    while (str_next_line(&rest, &line) && str_starts(line, S("//"))) {
        line = str_sub(line, 2, line.len);
        if (str_starts(line, S(" "))) line = str_sub(line, 1, line.len);
        buf_str(out, line);
        buf_char(out, '\n');
    }
}

static bool cad_guide(const ToolContext *ctx, Arena *a, const Json *input, Json *out, Err *err) {
    GuideInput in = {};
    if (!tool_input(a, "cad_guide", &guide_input, input, &in, err)) return false;
    Buf text = {};
    guide_text(&text);
    if (in.several_parts) {
        buf_str(&text, S("\nA WHOLE DESIGN OF SEVERAL PARTS\n\n"));
        buf_str(&text, (Str){example, sizeof example});
    }
    *out = json_from_str(buf_take(&text, a));
    return true;
}

void add_cad_guide_tool(ToolRegistry *r) {
    Tool tool = {
        .name = "cad_guide",
        .capability = CAP_READ_WORKSPACE,
        .description =
            "How to write a part for `cad_build`: a small example and every function of `cad.h`, one line "
            "each. Read it once in a thread, before you write or change a part. With `several_parts`, also a "
            "complete design of several parts that moves and has building steps. Returns plain text.",
        .input_schema =
            "{\"type\":\"object\",\"properties\":{\"several_parts\":{\"type\":\"boolean\",\"description\":\"Also "
            "show a complete design of several parts.\"}},\"additionalProperties\":false}",
        .annotations = READ_ONLY,
        .call = cad_guide,
    };
    Err err = {};
    if (!tools_add(r, &tool, &err)) die("%.*s", STR_ARG(err.msg));
}
