// One line of G-code, read the way printer firmware reads it: words with or without spaces between them, leading zeros,
// `N` line numbers, `*` checksums, `(...)` comments and lower case. A line that cannot be read for certain says why;
// it is never skipped in silence, because the printer may still act on it.
#include "gcode/internal.h"
#include <math.h>

#define BIT(letter) (1u << ((letter) - 'A'))
#define ALL_LETTERS ((1u << 26) - 1)

static const char *const NOT_A_COMMAND = "not a G-code command";
static const char *const UNKNOWN_COMMAND = "unknown command";
static const char *const BAD_NUMBER = "a number or parameter is malformed";
static const char *const NO_NUMBER = "a number is missing";

static bool is_digit(char c) { return c >= '0' && c <= '9'; }
static bool is_alpha(char c) { return (c | 32) >= 'a' && (c | 32) <= 'z'; }
static int letter_of(char c) { return (c | 32) - 'a'; }

size_t gcode_space(const char *p, const char *end) {
    unsigned char c = (unsigned char)*p;
    if (c == ' ' || (c >= '\t' && c <= '\r')) return 1;
    if (c < 0xc2) return 0;
    size_t left = (size_t)(end - p);
    unsigned char d = left > 1 ? (unsigned char)p[1] : 0, e = left > 2 ? (unsigned char)p[2] : 0;
    if (c == 0xc2) return d == 0x85 || d == 0xa0 ? 2 : 0;
    if (c == 0xe1) return d == 0x9a && e == 0x80 ? 3 : 0;
    if (c == 0xe2 && d == 0x80) return (e >= 0x80 && e <= 0x8a) || e == 0xa8 || e == 0xa9 || e == 0xaf ? 3 : 0;
    if (c == 0xe2) return d == 0x81 && e == 0x9f ? 3 : 0;
    return c == 0xe3 && d == 0x80 && e == 0x80 ? 3 : 0;
}

static const char *skip_space(const char *p, const char *end) {
    size_t n;
    while (p < end && (n = gcode_space(p, end)) > 0) p += n;
    return p;
}

static const char *skip_word(const char *p, const char *end) {
    while (p < end && gcode_space(p, end) == 0) p++;
    return p;
}

static bool next_word(const char **p, const char *end, Str *word) {
    const char *from = skip_space(*p, end);
    *p = skip_word(from, end);
    *word = (Str){from, (size_t)(*p - from)};
    return word->len > 0;
}

static void unread(Command *c, const char *why) {
    if (!c->unread) c->unread = why;
}

// ---- numbers --------------------------------------------------------------------------------------------------------
// The end of `[+-]digits[.digits]` or `[+-].digits` at p, or null when no number starts there.
static const char *number_end(const char *p, const char *end) {
    if (p < end && (*p == '+' || *p == '-')) p++;
    const char *from = p;
    while (p < end && is_digit(*p)) p++;
    size_t digits = (size_t)(p - from);
    if (p < end && *p == '.') {
        const char *fraction = ++p;
        while (p < end && is_digit(*p)) p++;
        digits += (size_t)(p - fraction);
    }
    return digits ? p : nullptr;
}

// Correctly rounded, as Rust parses. A short number is exact in integers and powers of ten, so one division rounds it.
static double number_value(const char *from, const char *end) {
    static const double TEN[] = {1e0,  1e1,  1e2,  1e3,  1e4,  1e5,  1e6,  1e7,  1e8,  1e9,  1e10, 1e11,
                                 1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22};
    const char *p = from;
    bool negative = *p == '-';
    if (*p == '+' || *p == '-') p++;
    uint64_t whole = 0;
    size_t fraction = 0;
    bool point = false;
    for (; p < end; p++) {
        if (*p == '.') {
            point = true;
        } else if (is_digit(*p) && whole < 100000000000000U) {
            whole = whole * 10 + (uint64_t)(*p - '0');
            fraction += point;
        } else {
            double v = 0; // long, or with an exponent
            return str_to_f64((Str){from, (size_t)(end - from)}, &v) ? v : (double)NAN;
        }
    }
    if (fraction >= COUNT_OF(TEN)) {
        double v = 0;
        return str_to_f64((Str){from, (size_t)(end - from)}, &v) ? v : (double)NAN;
    }
    double v = (double)whole / TEN[fraction];
    return negative ? -v : v;
}

// ---- letter words (X10.5) -------------------------------------------------------------------------------------------
typedef struct Words {
    uint32_t has;
    double value[26];
} Words;

static void commit(Words *to, Words *chunk) {
    for (uint32_t left = chunk->has; left; left &= left - 1) {
        int k = __builtin_ctz(left);
        to->value[k] = chunk->value[k];
    }
    to->has |= chunk->has;
    chunk->has = 0;
}

// Reads `letter number` words. `allowed` letters may occur; `numbered` ones must carry a number. The first good value
// of a letter counts. Words written together stand or fall together, so that `X0x78` sets nothing.
static void read_words(Command *c, const char *p, const char *end, uint32_t allowed, uint32_t numbered, Words *out) {
    Words chunk;
    chunk.has = 0;
    out->has = 0;
    bool broken = false;
    for (;;) {
        const char *q = skip_space(p, end);
        bool spaced = q != p;
        if (spaced || q == end) {
            if (!broken) commit(out, &chunk);
            chunk.has = 0;
            broken = false;
        }
        if (q == end) return;
        p = q;
        if (!is_alpha(*p)) {
            unread(c, BAD_NUMBER);
            broken = true;
            p = skip_word(p, end);
            continue;
        }
        int k = letter_of(*p);
        uint32_t bit = 1u << k;
        p++;
        const char *from = skip_space(p, end); // firmware accepts `X 10`
        const char *to = number_end(from, end);
        if (!to) {
            if (p < end && gcode_space(p, end) == 0) {
                unread(c, BAD_NUMBER);
                broken = true;
                p = skip_word(p, end);
            } else if (!(allowed & bit)) {
                unread(c, "unknown parameter");
            } else if (numbered & bit) {
                unread(c, NO_NUMBER);
            }
            continue;
        }
        // `X1e3` alone is a number to some readers and the words X1 E3 to firmware. Written together with what follows
        // (`X1E0.7`, `G1X1E3`), E is the next word.
        bool exponent = false;
        if (spaced && to < end && (*to | 32) == 'e') {
            const char *x = to + 1;
            if (x < end && (*x == '+' || *x == '-')) x++;
            const char *digits = x;
            while (x < end && is_digit(*x)) x++;
            if (x > digits && (x == end || gcode_space(x, end) > 0)) to = x, exponent = true;
        }
        if (to < end && gcode_space(to, end) == 0 && !is_alpha(*to)) {
            unread(c, BAD_NUMBER);
            broken = true;
            p = skip_word(to, end);
            continue;
        }
        double v = number_value(from, to);
        p = to;
        if (exponent) unread(c, "a number with an exponent, which firmware reads differently");
        if (!(allowed & bit)) {
            unread(c, "unknown parameter");
        } else if ((out->has | chunk.has) & bit) {
            unread(c, "a parameter is given twice");
            if (chunk.has & bit) broken = true;
        } else if (!isfinite(v)) {
            unread(c, "a number is not finite");
        } else {
            chunk.has |= bit;
            chunk.value[k] = v;
        }
    }
}

static OptF64 word(const Words *w, char letter) {
    if (!(w->has & BIT(letter))) return (OptF64){};
    return SOME(OptF64, w->value[letter - 'A']);
}

static void positions(Command *c, const char *p, const char *end, uint32_t letters) {
    Words w;
    read_words(c, p, end, letters, letters, &w);
    c->has = w.has;
    for (uint32_t left = w.has; left; left &= left - 1) {
        int k = __builtin_ctz(left);
        c->value[k] = w.value[k];
    }
}

static void temperature(Command *c, const char *p, const char *end, bool nozzle, bool wait) {
    Words w;
    // Other letters are flags of some firmware (Bambu's `A`); a G or M would be a second command.
    read_words(c, p, end, ALL_LETTERS & ~(BIT('G') | BIT('M')), BIT('S') | BIT('R') | BIT('T'), &w);
    c->kind = COMMAND_TEMPERATURE;
    c->nozzle = nozzle;
    c->wait = wait;
    c->target = w.has & BIT('S') ? word(&w, 'S') : word(&w, 'R');
    if (!c->target.has) unread(c, "no temperature is given");
}

static void fan(Command *c, const char *p, const char *end, bool on) {
    Words w;
    read_words(c, p, end, ALL_LETTERS, BIT('S') | BIT('P'), &w);
    c->kind = COMMAND_FAN;
    // P is the fan: absent or 1 is the part fan, others are auxiliary or chamber fans.
    OptF64 index = word(&w, 'P'), speed = word(&w, 'S');
    if (index.has && index.v != 0.0 && index.v != 1.0) return;
    c->target = SOME(OptF64, on ? fmin(fmax((speed.has ? speed.v : 255.0) / 255.0, 0.0), 1.0) : 0.0);
}

// Commands that do not read their parameters: another command after them would not run on most printers, but who knows.
static void bare(Command *c, const char *p, const char *end, CommandKind kind) {
    c->kind = kind;
    for (Str w; next_word(&p, end, &w);) {
        if (w.len > 1 && ((w.ptr[0] | 32) == 'g' || (w.ptr[0] | 32) == 'm') && is_digit(w.ptr[1]))
            unread(c, "two commands on one line");
    }
}

// ---- key=value words (Klipper) --------------------------------------------------------------------------------------
static bool number_of(Str text, double *out) { return str_to_f64(text, out) && isfinite(*out); }

static void set_heater(Command *c, const char *p, const char *end) {
    Str heater = STR_NONE, target = STR_NONE;
    for (Str w, key, value; next_word(&p, end, &w);) {
        if (!str_cut(w, S("="), &key, &value)) {
            unread(c, BAD_NUMBER);
        } else if (str_eq_nocase(key, S("HEATER"))) {
            if (str_is_some(heater))
                unread(c, "a parameter is given twice");
            else
                heater = value;
        } else if (str_eq_nocase(key, S("TARGET"))) {
            if (str_is_some(target))
                unread(c, "a parameter is given twice");
            else
                target = value;
        }
    }
    double t = 0;
    if (!str_is_some(heater)) {
        unread(c, "no heater is named");
        return;
    }
    for (size_t i = 0; i < heater.len; i++) {
        if (!is_alpha(heater.ptr[i]) && !is_digit(heater.ptr[i]) && heater.ptr[i] != '_')
            unread(c, "the heater's name is malformed");
    }
    if (!str_is_some(target) || !number_of(target, &t)) {
        unread(c, "no usable temperature is given");
        return;
    }
    bool nozzle = str_eq_nocase(heater, S("extruder"));
    if (!nozzle && !str_eq_nocase(heater, S("heater_bed"))) return;
    c->kind = COMMAND_TEMPERATURE;
    c->nozzle = nozzle;
    c->target = SOME(OptF64, t);
}

static void start_macro(Command *c, const char *p, const char *end) {
    // In order of preference; the first five are the nozzle's.
    static const Str KEYS[] = {S("EXTRUDER_TEMP"), S("EXTRUDER"), S("HOTEND"), S("NOZZLE_TEMP"),
                               S("EXTRUDERTEMP"),  S("BED_TEMP"), S("BED"),    S("BEDTEMP")};
    double found[COUNT_OF(KEYS)];
    bool seen[COUNT_OF(KEYS)] = {}, good[COUNT_OF(KEYS)] = {};
    for (Str w, key, value; next_word(&p, end, &w);) {
        if (!str_cut(w, S("="), &key, &value)) continue;
        for (size_t k = 0; k < COUNT_OF(KEYS); k++) {
            if (!str_eq_nocase(key, KEYS[k])) continue;
            if (seen[k]) {
                unread(c, "a parameter is given twice");
            } else {
                seen[k] = true;
                good[k] = number_of(value, &found[k]);
                if (!good[k]) unread(c, "a temperature is not a usable number");
            }
        }
    }
    c->kind = COMMAND_START_MACRO;
    for (size_t k = 0; k < COUNT_OF(KEYS); k++) {
        OptF64 *to = k < 5 ? &c->nozzle_c : &c->bed_c;
        if (good[k] && !to->has) *to = SOME(OptF64, found[k]);
    }
}

// ---- which command --------------------------------------------------------------------------------------------------
static bool listed(uint32_t value, const uint16_t *list, size_t count) {
    for (size_t i = 0; i < count; i++) {
        if (list[i] == value) return true;
    }
    return false;
}

// Known commands that the analysis may skip: what OrcaSlicer and the printers' own start and end sequences write. They
// set speeds, limits, sensors, displays and calibration, or are procedures of the firmware itself.
static const uint16_t KNOWN_G[] = {10, 11, 27, 29, 39, 80, 130, 150, 151, 180, 380, 383, 389, 390, 392, 2814, 3811};
static const uint16_t KNOWN_M[] = {
    0,   1,   17,   18,   25,   73,   74,   84,   105,  115,  117,  118,  141,  142,  145,  155,  191,  201, 203,
    204, 205, 207,  208,  211,  220,  221,  290,  302,  400,  412,  420,  481,  486,  500,  555,  562,  569, 572,
    591, 593, 600,  601,  620,  621,  622,  623,  624,  625,  628,  629,  630,  710,  729,  749,  862,  900, 901,
    907, 960, 963,  964,  969,  970,  971,  972,  973,  974,  975,  976,  977,  980,  981,  982,  983,  984, 985,
    991, 993, 1002, 1003, 1004, 1006, 1007, 1009, 1010, 1012, 1015, 1026, 1028, 1030, 5001, 6211, 9711, 9833};

static void g_code(Command *c, uint32_t major, uint32_t sub, const char *p, const char *end) {
    // With any subcode (Bambu writes many).
    if (major == 29 || major == 39 || major == 150 || major == 383 || major == 390) return;
    if (major == 28 && (sub == 14 || sub == 140)) return;
    if (sub != 0) {
        unread(c, UNKNOWN_COMMAND);
        return;
    }
    switch (major) {
    case 0:
    case 1:
        c->kind = COMMAND_MOVE;
        positions(c, p, end, BIT('X') | BIT('Y') | BIT('Z') | BIT('E') | BIT('F'));
        break;
    case 2:
    case 3:
        c->kind = COMMAND_ARC;
        c->clockwise = major == 2;
        positions(c, p, end,
                  BIT('X') | BIT('Y') | BIT('Z') | BIT('E') | BIT('F') | BIT('I') | BIT('J') | BIT('R') | BIT('P'));
        if (c->has & BIT('R')) unread(c, "an arc given by its radius, whose path the analysis cannot follow");
        break;
    case 20: unread(c, "inches, which the analysis does not follow"); break;
    case 28:
        bare(c, p, end, COMMAND_HOME);
        for (const char *q = p; q < end; q++) { // the axes it names; none means all
            if ((*q | 32) >= 'x' && (*q | 32) <= 'z') c->has |= BIT((*q | 32) - 32);
        }
        break;
    case 90: bare(c, p, end, COMMAND_ABSOLUTE); break;
    case 91: bare(c, p, end, COMMAND_RELATIVE); break;
    case 92:
        c->kind = COMMAND_SET_POSITION;
        positions(c, p, end, BIT('X') | BIT('Y') | BIT('Z') | BIT('E'));
        if (!(c->has & (BIT('X') | BIT('Y') | BIT('Z') | BIT('E'))))
            unread(c, "a G92 that names no axis, which firmwares read differently");
        break;
    case 9111: start_macro(c, p, end); break;
    case 4:
    case 17:
    case 21: bare(c, p, end, COMMAND_NONE); break; // dwell, plane, millimetres: the head stays
    default:
        if (listed(major, KNOWN_G, COUNT_OF(KNOWN_G)))
            bare(c, p, end, COMMAND_OTHER);
        else
            unread(c, UNKNOWN_COMMAND);
    }
}

static void m_code(Command *c, uint32_t major, uint32_t sub, const char *p, const char *end) {
    bool modelled = major == 82 || major == 83 || major == 104 || major == 106 || major == 107 || major == 109 ||
                    major == 140 || major == 190;
    if (!modelled) {
        if (!listed(major, KNOWN_M, COUNT_OF(KNOWN_M))) unread(c, UNKNOWN_COMMAND);
        return;
    }
    if (sub != 0) {
        unread(c, UNKNOWN_COMMAND);
        return;
    }
    switch (major) {
    case 82: bare(c, p, end, COMMAND_E_ABSOLUTE); break;
    case 83: bare(c, p, end, COMMAND_E_RELATIVE); break;
    case 106: fan(c, p, end, true); break;
    case 107: fan(c, p, end, false); break;
    default: temperature(c, p, end, major == 104 || major == 109, major == 109 || major == 190);
    }
}

// Klipper's commands and macros with names.
static void named(Command *c, Str name, const char *p, const char *end) {
    static const Str KNOWN[] = {S("BED_MESH_CALIBRATE"),
                                S("BED_MESH_CLEAR"),
                                S("BED_MESH_PROFILE"),
                                S("BUFFER_MONITORING"),
                                S("CLEAR_FLUSH"),
                                S("CLEAR_OOZE"),
                                S("CUT_FILAMENT"),
                                S("DISABLE_ALL_SENSOR"),
                                S("DISABLE_BOX_HEATER"),
                                S("ENABLE_ALL_SENSOR"),
                                S("EXCLUDE_OBJECT"),
                                S("EXCLUDE_OBJECT_DEFINE"),
                                S("EXCLUDE_OBJECT_END"),
                                S("EXCLUDE_OBJECT_START"),
                                S("INIT_SYNC_BUFFER_STATE"),
                                S("LOG_Z"),
                                S("MOVE_TO_TRASH"),
                                S("PAUSE"),
                                S("RESUME"),
                                S("SET_FAN_SPEED"),
                                S("SET_GCODE_VARIABLE"),
                                S("SET_INPUT_SHAPER"),
                                S("SET_PRESSURE_ADVANCE"),
                                S("SET_PRINT_STATS_INFO"),
                                S("SET_RETRACTION"),
                                S("SET_VELOCITY_LIMIT"),
                                S("SYNC"),
                                S("TIMELAPSE_TAKE_FRAME"),
                                S("TOOL_CHANGE_END"),
                                S("TOOL_CHANGE_START"),
                                S("UNLOAD_FILAMENT"),
                                S("_ON_LAYER_CHANGE")};
    if (str_eq_nocase(name, S("SET_HEATER_TEMPERATURE"))) {
        set_heater(c, p, end);
        return;
    }
    if (str_eq_nocase(name, S("TURN_OFF_HEATERS"))) {
        c->kind = COMMAND_HEATERS_OFF;
        return;
    }
    if (str_eq_nocase(str_sub(name, 0, 11), S("PRINT_START")) ||
        str_eq_nocase(str_sub(name, 0, 11), S("START_PRINT"))) {
        start_macro(c, p, end);
        return;
    }
    if (str_eq_nocase(str_sub(name, 0, 9), S("PRINT_END")) || str_eq_nocase(str_sub(name, 0, 9), S("END_PRINT"))) {
        c->kind = COMMAND_END_MACRO;
        return;
    }
    for (size_t i = 0; i < COUNT_OF(KNOWN); i++) {
        if (str_eq_nocase(name, KNOWN[i])) return;
    }
    uint64_t tool; // UNLOAD_T0
    if (str_eq_nocase(str_sub(name, 0, 8), S("UNLOAD_T")) && str_to_u64(str_from_pos(name, 8), &tool)) return;
    unread(c, UNKNOWN_COMMAND);
}

static void command(Command *c, const char *p, const char *end) {
    char first = (char)(*p | 32);
    if (first == 'g' || first == 'm' || first == 't') {
        const char *q = skip_space(p + 1, end); // firmware accepts `G 1`
        if (q < end && is_digit(*q)) {
            uint32_t major = 0, sub = 0;
            for (; q < end && is_digit(*q); q++) major = MIN(major * 10 + (uint32_t)(*q - '0'), 100000u);
            if (q < end && *q == '.') {
                for (q++; q < end && is_digit(*q); q++) sub = MIN(sub * 10 + (uint32_t)(*q - '0'), 100000u);
            }
            if (q < end && gcode_space(q, end) == 0 && !is_alpha(*q))
                unread(c, NOT_A_COMMAND);
            else if (first == 'g')
                g_code(c, major, sub, q, end);
            else if (first == 'm')
                m_code(c, major, sub, q, end);
            return; // T: a tool change
        }
    }
    const char *q = p;
    while (q < end && (is_alpha(*q) || *q == '_' || (q > p && is_digit(*q)))) q++;
    if (q == p || (q < end && gcode_space(q, end) == 0))
        unread(c, NOT_A_COMMAND);
    else
        named(c, (Str){p, (size_t)(q - p)}, q, end);
}

// Replaces each `(...)` with a space. Returns why that may not be what the firmware does, or null.
static const char *strip_brackets(Str code, Buf *out) {
    const char *why = nullptr;
    out->len = 0;
    bool inside = false;
    char last = 0;
    for (size_t i = 0; i < code.len; i++) {
        char ch = code.ptr[i];
        if (!inside) {
            if (ch != '(') {
                buf_char(out, ch);
                if (ch != ' ' && ch != '\t') last = ch;
                continue;
            }
            // `X(9)99` is not X99 to firmware without bracket comments.
            if (is_alpha(last)) why = "a bracket between a letter and its number";
            inside = true;
            buf_char(out, ' ');
        } else if (ch == ')') {
            inside = false;
        } else if (is_alpha(ch) && i + 1 < code.len) {
            // Firmware without bracket comments would read the word.
            char next = code.ptr[i + 1];
            if (is_digit(next) || next == '-' || next == '+' || next == '.')
                why = "a comment in brackets holds what looks like a G-code word";
        }
    }
    return inside ? "a bracket is not closed" : why;
}

void gcode_read_command(Str code, Buf *scratch, Command *c) {
    c->kind = COMMAND_NONE;
    c->nozzle = c->wait = c->clockwise = false;
    c->has = 0;
    c->target = c->nozzle_c = c->bed_c = (OptF64){};
    c->unread = nullptr;
    if (code.len == 0) return;
    bool nul = memchr(code.ptr, 0, code.len) != nullptr;
    const char *brackets = nullptr;
    if (memchr(code.ptr, '(', code.len)) {
        brackets = strip_brackets(code, scratch);
        code = buf_view(scratch);
    }
    const char *end = code.ptr + code.len;
    const char *p = skip_space(code.ptr, end);
    // A byte order mark with nothing but a comment after it is harmless; before a command it hides the command.
    const char *q = p;
    while (end - q >= 3 && memcmp(q, "\xef\xbb\xbf", 3) == 0) q = skip_space(q + 3, end);
    if (q == end) return;

    // `*57` at the very end is a checksum.
    const char *last = end;
    while (last > p && (last[-1] == ' ' || last[-1] == '\t' || last[-1] == '\r')) last--;
    const char *star = last;
    while (star > p && is_digit(star[-1])) star--;
    if (star > p && star < last && star[-1] == '*') end = star - 1;

    if (p < end && (*p | 32) == 'n') { // a line number
        const char *n = p + 1;
        if (n < end && *n == '-') n++;
        if (n < end && is_digit(*n)) {
            while (n < end && is_digit(*n)) n++;
            p = skip_space(n, end);
        }
    }
    if (p < end) {
        c->kind = COMMAND_OTHER; // until a command that is followed says otherwise
        command(c, p, end);
    }
    if (nul) unread(c, "a NUL byte");
    // Only where a misread comment could change what moves or heats.
    if (brackets && (c->kind == COMMAND_MOVE || c->kind == COMMAND_ARC || c->kind == COMMAND_SET_POSITION ||
                     c->kind == COMMAND_TEMPERATURE))
        unread(c, brackets);
}
