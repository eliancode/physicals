// The working process: how it is started, watched and ended, and what it notes down before it dies. run.c says why
// there is one. worker_posix.c forks it; worker_win.c starts this program a second time.
#pragma once
#include "base/os.h"
#include "cad/run.h"

// What the working process tells the one that waits for it, in memory they share.
typedef struct Progress {
    CadPhase phase;
    bool answered, ok;
    // the last call of cad.h
    bool has_call;
    int line;
    char function[48];
    char file[512];
    // how it ended, when it did not answer
    int signal;
    bool in_part, overflow, exited;
    char staging[4096];
} Progress;
extern Progress *progress;

typedef struct Work {
    int answer, printed, noise; // files: the answer, the agent's prints, everything else on stdout and stderr
    pid_t pid;
    Proc proc;  // Windows
    Str folder; // Windows: where those files are
} Work;

constexpr int64_t MOST_PRINTED = (int64_t)256 << 20;

// ---- in the process that waits --------------------------------------------------------------------------------------
// Starts the working process, which calls `work` and never comes back from it. `folder`: the compiled part's, or none.
// False with errno.
bool work_start(Arena *a, const CadJob *job, Str folder, int channel, Work *w, void (*work)(const CadJob *, Work *));
// Windows: true in the process work_start started, with what it needs to go on. Elsewhere always false.
bool work_resume(Arena *a, CadJob *job, Work *w);
typedef enum Ended { ENDED, OUT_OF_TIME, OUT_OF_MEMORY } Ended;
Ended work_wait(Work *w, int64_t deadline, size_t most_memory, int *status);
void work_end(Arena *a, Work *w); // also ends what the part started and left behind
size_t computer_memory(void);     // in bytes; 0 when unknown

// ---- in the working process -----------------------------------------------------------------------------------------
// Sends its output to the files, limits it, and has a crash or an exit() noted in `progress`.
void work_guard(const Work *w, Str library, size_t most_memory);
void work_printing(const Work *w, bool on); // whether stdout is the agent's prints or noise

// ---- in both --------------------------------------------------------------------------------------------------------
[[noreturn]] void work_exit(int code); // at once: nothing of the kernel or the part runs any more
