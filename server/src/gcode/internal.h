// What the files of the analysis share: one line read into a command, and what one pass over a file found.
#pragma once
#include "gcode/gcode.h"

// ---- one line -------------------------------------------------------------------------------------------------------
typedef enum CommandKind {
    COMMAND_NONE, // nothing the analysis follows: blank, a comment, or a known command that is safe to skip
    COMMAND_MOVE, // G0, G1
    COMMAND_ARC,  // G2, G3
    COMMAND_HOME, // G28
    COMMAND_ABSOLUTE,
    COMMAND_RELATIVE,
    COMMAND_E_ABSOLUTE,
    COMMAND_E_RELATIVE,
    COMMAND_SET_POSITION, // G92
    COMMAND_TEMPERATURE,  // M104, M109, M140, M190, SET_HEATER_TEMPERATURE
    COMMAND_HEATERS_OFF,
    COMMAND_FAN,         // M106, M107
    COMMAND_START_MACRO, // PRINT_START, START_PRINT, G9111
    COMMAND_END_MACRO,   // PRINT_END, END_PRINT
    COMMAND_OTHER,       // a known command that is not followed: the head may be elsewhere after it
} CommandKind;

typedef struct Command {
    CommandKind kind;
    bool nozzle, wait;      // TEMPERATURE
    bool clockwise;         // ARC
    uint32_t has;           // bit (letter - 'A') for each word of a move, arc or G92 that has a finite number
    double value[26];       // valid where `has` says so
    OptF64 target;          // TEMPERATURE in °C; FAN speed 0..1, absent when another fan is meant
    OptF64 nozzle_c, bed_c; // START_MACRO
    const char *unread;     // why the line cannot be read for certain; null when it was
} Command;

// Reads the part of a line before its ';' comment. `scratch` is reused between lines.
void gcode_read_command(Str code, Buf *scratch, Command *out);
// The length of the Unicode White_Space character at p, or 0. Splits words as Rust's split_whitespace does.
size_t gcode_space(const char *p, const char *end);

// ---- one pass over a file -------------------------------------------------------------------------------------------
typedef struct Layer {
    double z, path_mm, filament_mm;
    double fan_max;  // highest part fan speed (0..1) while this layer extruded
    double max_feed; // fastest extruding move in mm/s
} Layer;

typedef struct Heat {
    size_t line; // 0-based, to tell "before" from "after" the print
    bool nozzle;
    bool macro;    // from a start macro
    double target; // NaN when a start macro gives none: what it sets is unknown
} Heat;

// The state at one moment: what is set and what has been waited for.
typedef struct Thermal {
    double nozzle_target, bed_target;
    OptF64 nozzle_waited, bed_waited; // the last M109 / M190
    bool homed, macro_start;
} Thermal;

// What the slicer wrote about itself in comments.
typedef struct Meta {
    OptF64 time_s, filament_mm, filament_g, layer_height, filament_diameter;
} Meta;

typedef struct Scan {
    LIST(Layer) layers;
    // Filament of the part after each layer marker, which is how printers count layers. By `layers` without markers.
    LIST(double) marked_filament_mm;
    double max_climb; // spiral vase only: the biggest climb between two moves inside one turn
    LIST(Heat) heat;
    bool extruded;              // anything, purge line included
    Thermal at_first_extrusion; // valid when `extruded`
    bool started;               // the part
    Thermal at_first_layer;     // valid when `started`
    size_t first_print_line, last_print_line;
    double min[3], max[3]; // of the part's extrusion, valid when there are layers
    double print_filament_mm, prime_filament_mm;
    LIST(double) widths; // implied line widths of the part's extrusion moves longer than 1 mm
    double max_retraction_mm;
    uint32_t retractions;
    double max_stationary_mm; // longest extrusion of the part without XY movement
    bool end_macro_after_print;
    size_t end_macro_line; // the last one
    double est_time_s;
    Meta meta;
    // Lines that cannot be read for certain. A file with any of them does not pass.
    size_t unread_lines;
    size_t unread_line; // the first, counted from 1
    const char *unread_why;
    Str unread_text; // its start
} Scan;

// Everything of `out` lives in `a`.
void gcode_scan(Arena *a, Str gcode, Scan *out);

// `tmp` holds what is only needed while checking; the checks themselves live in `a`.
void gcode_checks(Arena *a, Arena *tmp, const Scan *s, const PrinterProfile *profile, Str material,
                  GcodeCheckList *out);
// Sorts as Rust's f64::total_cmp orders: negative NaN first, positive NaN last.
void gcode_sort_doubles(double *values, size_t count);
