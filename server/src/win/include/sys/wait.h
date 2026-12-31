// How a process ended, encoded as Linux does it, for Windows (src/win/). base/proc_win.c makes these values.
#pragma once
#define WIFEXITED(s) (((s) & 0x7f) == 0)
#define WEXITSTATUS(s) (((s) >> 8) & 0xff)
#define WIFSIGNALED(s) (((s) & 0x7f) != 0)
#define WTERMSIG(s) ((s) & 0x7f)
#define W_EXITCODE(code, sig) (((code) & 0xff) << 8 | (sig))
