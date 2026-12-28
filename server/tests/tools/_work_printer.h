// A printer the tests of the print and device tools can steer: what the golden transcripts' plugin printer pretends,
// and what the fake printer of the device component cannot do (time-lapses).
#pragma once
#include "device/device.h"

typedef struct WorkPrinter {
    Printer base;
    Arena *a;
    PrinterState state;
    OptF32 progress;
    Str job_file;     // STR_NONE: none
    Str status_fails; // STR_NONE: status answers
    Str snapshot;     // STR_NONE: the printer has no camera
    bool has_time_lapse_support;
    TimeLapseState time_lapse;
    Str video;
    StrList asked; // the files time_lapse was asked for
    StrList started;
} WorkPrinter;

// The golden transcripts' `dev_mock`: a 180 x 180 x 150 mm PLA printer with presets "mock". Registers it in `devices`
// and returns a pointer that stays valid while the registry holds it.
WorkPrinter *work_printer_add(Devices *devices, Str id, Str name);
