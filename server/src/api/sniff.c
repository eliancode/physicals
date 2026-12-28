// The content type of a blob, by content. Never one that a browser would run (no HTML, no SVG), so a blob cannot
// become a script.
#include "api/internal.h"

// An 80-byte header, a u32 triangle count, then exactly 50 bytes per triangle.
static bool is_binary_stl(Str b) {
    if (b.len < 84) return false;
    const uint8_t *p = (const uint8_t *)b.ptr + 80;
    uint64_t n = (uint64_t)p[0] | (uint64_t)p[1] << 8 | (uint64_t)p[2] << 16 | (uint64_t)p[3] << 24;
    return n > 0 && (uint64_t)b.len == 84 + n * 50;
}

// Rust's trim_start: the white space that str_trim knows, at the front only.
static Str trim_start(Str s) {
    Str trimmed = str_trim(s);
    return trimmed.len ? (Str){trimmed.ptr, (size_t)(s.ptr + s.len - trimmed.ptr)} : trimmed;
}

static bool looks_like_gcode(Str text) {
    Str line;
    for (int i = 0; i < 40 && str_next_line(&text, &line); i++) {
        line = trim_start(line);
        if (str_starts(line, S("G28")) || str_starts(line, S("G1 ")) || str_starts(line, S("M104")) ||
            str_starts(line, S("M140")))
            return true;
    }
    return false;
}

const char *sniff_media_type(Str bytes) {
    Str head = str_sub(bytes, 0, 1024);
    bool text = utf8_valid(head);
    if (str_starts(head, S("ISO-10303-21"))) return "model/step";
    if (str_starts(head, S("glTF"))) return "model/gltf-binary";
    if (str_starts(head, S("\x89PNG\r\n\x1a\n"))) return "image/png";
    if ((text && str_starts(str_trim(head), S("solid")) && str_has(head, S("facet"))) || is_binary_stl(bytes))
        return "model/stl";
    if (text && looks_like_gcode(head)) return "text/x.gcode";
    return "application/octet-stream";
}
