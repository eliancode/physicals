// What each filament needs: temperature windows, density and cooling. The windows follow the vendored OrcaSlicer
// filament presets (`server/presets/*/filament_*.json`) with a little slack, so a file sliced with those presets passes
// and one with the wrong filament's temperatures does not.
#include "gcode/gcode.h"

// The fan must run from the given layer (1-based); above max_fan the part cracks and splits layers.
#define OPEN {true, 2, 1.0}
#define LIGHT {true, 4, 1.0}
#define NO_FAN {false, 4, 0.9}

const Material MATERIALS[] = {
    {"PLA", {190.0, 240.0}, {25.0, 70.0}, 1.24, OPEN},     {"PETG", {220.0, 270.0}, {55.0, 90.0}, 1.27, LIGHT},
    {"ABS", {240.0, 280.0}, {80.0, 110.0}, 1.04, NO_FAN},  {"ASA", {240.0, 280.0}, {80.0, 110.0}, 1.07, NO_FAN},
    {"TPU", {200.0, 250.0}, {25.0, 65.0}, 1.21, OPEN},     {"PLA-CF", {190.0, 240.0}, {35.0, 75.0}, 1.3, OPEN},
    {"PETG-CF", {230.0, 280.0}, {55.0, 90.0}, 1.3, LIGHT}, {"PA-CF", {260.0, 300.0}, {60.0, 110.0}, 1.3, NO_FAN},
};
const size_t MATERIAL_COUNT = COUNT_OF(MATERIALS);

static const Material *find(Str name) {
    for (size_t i = 0; i < MATERIAL_COUNT; i++) {
        if (str_eq(str_from(MATERIALS[i].name), name)) return &MATERIALS[i];
    }
    return nullptr;
}

// Case-insensitive: `pla+` is PLA, `PAHT-CF` is PA-CF, and a custom `PLA-silk` prints with PLA's numbers.
const Material *material_lookup(Str name) {
    Str s = str_trim(name);
    while (s.len && s.ptr[s.len - 1] == '+') s.len--;
    // Longer than any name here: only what stands before the first separator can match.
    char upper[32];
    size_t len = MIN(s.len, sizeof(upper)), first = len;
    for (size_t i = 0; i < len; i++) {
        char c = s.ptr[i];
        if (c >= 'a' && c <= 'z') c = (char)(c - 32);
        if (c == '_' || c == ' ') c = '-';
        if (c == '-' && first == len) first = i;
        upper[i] = c;
    }
    bool whole = s.len < sizeof(upper);
    Str n = {upper, len};
    if (whole && (str_eq(n, S("PAHT-CF")) || str_eq(n, S("PA12-CF")))) n = S("PA-CF");
    if (whole && str_eq(n, S("TPU-95A"))) n = S("TPU");
    const Material *m = whole ? find(n) : nullptr;
    // A separator further on than the buffer reaches means the first part is too long to be a name.
    return m ? m : find((Str){upper, first});
}
