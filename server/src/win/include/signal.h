// The C runtime's <signal.h> with the names of POSIX's signals. Nothing sends them on Windows: they say how a process
// is to be ended (proc_signal), or how it ended.
#pragma once
#include_next <signal.h>
#define SIGHUP 1
#define SIGTRAP 5
#define SIGBUS 7
#define SIGKILL 9
#define SIGPIPE 13
#define SIGXCPU 24
#define SIGXFSZ 25
#define SIGSYS 31
// Writing to what nobody reads is an error here and never a signal; the runtime ends a process that names SIGPIPE.
#define signal(sig, handler) ((sig) == SIGPIPE ? SIG_DFL : signal(sig, handler))
#ifndef NSIG
#define NSIG 65
#endif
