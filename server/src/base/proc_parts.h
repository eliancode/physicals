// What proc.c shares with its halves for each system. Not for other components.
#pragma once
#include "base/os.h"

// ---- proc.c ---------------------------------------------------------------------------------------------------------
bool proc_check(Arena *a, const ProcSpec *spec, Err *err); // a name is given, and there are no NUL bytes
bool proc_not_started(Arena *a, const ProcSpec *spec, int errnum, bool in_cwd, Err *err); // fills err, returns false

// ---- proc_posix.c, proc_win.c ---------------------------------------------------------------------------------------
bool proc_reap(Proc *p, bool block); // takes note of how the child ended, if it has. With `block` it waits for that
void proc_release(Proc *p);          // what is left after its end

#ifndef _WIN32
// Everything a child needs, made before the fork.
typedef struct Launch {
    char **argv, **envp;
    char **programs; // the files to try, in order; ends with null
    const char *cwd; // or null
    int fds[3];      // what becomes 0, 1 and 2; -1 leaves ours
    int report;      // the child writes here when it cannot start the program
    bool own_group, die_with_parent;
    int go[2]; // macOS: the child waits for a byte from here before it goes on
    pid_t parent;
    pid_t pid;      // out
    int fork_errno; // out
} Launch;
void launch_fork(Launch *l); // proc_posix.c

// proc_linux.c and proc_mac.c
void launch_tied(Launch *l);     // launch_fork for a child that is to die with us
bool child_tie(const Launch *l); // its part, in the child: no allocation, no locks. False: we are already gone
void launch_quiet(int fd);       // our end of a pipe to a child: writing to it raises no SIGPIPE
#endif
