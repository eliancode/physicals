// How one run of physical-cad is put together. run.c reads the command line, has the part compiled (compile.c) and does
// the work (build.c) in a process of its own, so that whatever happens there, this one still answers.
#pragma once
#include "cad/internal.h"

// The whole program. The answer goes to what was stdout when it was called. It never comes back: the process ends at
// once, before any library of the kernel runs its own ending (worker_win.c says what can go wrong there).
[[noreturn]] void cad_main(int argc, char **argv);

typedef enum CadCommand { CAD_BUILD, CAD_INSPECT, CAD_LOOK, CAD_COMPARE, CAD_CLASHES } CadCommand;

typedef struct CadJob {
    CadCommand command;
    int timeout_s;
    Str source, out_dir, name, design; // build: absolute, except the design file
    Str library;                       // build: the compiled part
    StrList warnings;                  // build: what the compiler warned about
    StrList views;                     // build, look
    Str zoom;                          // look
    Str file, compare_to;              // inspect, look
    StrList others;                    // inspect --against, look --with
    Str old_file, new_file;            // compare
    Str folder;                        // clashes
} CadJob;

// ---- compile.c ------------------------------------------------------------------------------------------------------
typedef struct CadCompiled {
    Str library;      // when it worked
    Str error, tail;  // when not: the first error in one line, and what the compiler says about the agent's files
    StrList warnings; // "part.c:3: unused variable 'x'"
    bool timed_out;
} CadCompiled;
// Compiles `source` into a shared object in `work`. True: compiled->library is there.
bool cad_compile(Arena *a, Str source, Str work, int64_t timeout_ms, CadCompiled *compiled);
// The function a linker or loader says is missing, or none. Which of the two notices depends on the system.
Str cad_missing_symbol(Str message);
#define CAD_MISSING "%.*s: `%.*s` is used but defined nowhere: a function that was declared and never written?"
// Line `line` of a text file without the white space around it, or none.
Str cad_source_line(Arena *a, Str file, int line);

// ---- what the working process tells the one that waits for it, in memory they share --------------------------------
typedef enum CadPhase {
    PHASE_START,
    PHASE_RUN, // the agent's code
    PHASE_CHECK,
    PHASE_STEP,
    PHASE_STL,
    PHASE_MEASURE,
    PHASE_DESCRIBE,
    PHASE_PARTS,
    PHASE_COMPARE,
    PHASE_DESIGN,
    PHASE_PICTURE,
    PHASE_READ,
    PHASE_INSPECT,
} CadPhase;
void cad_phase(CadPhase phase);
void cad_staging(Str folder); // removed by the waiting process if the working one does not get to it

// ---- build.c --------------------------------------------------------------------------------------------------------
// Does the job, in the working process. False: err->msg is what the answer's `error` says.
bool cad_work(const CadJob *job, Json *answer, Err *err);
// While on, fd 1 goes to the answer's `output`. Called around the agent's code.
void cad_printing(bool on);
