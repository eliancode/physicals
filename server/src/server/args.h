// A small command line parser: subcommands, `--x v` and `--x=v`, help texts. The help and the error texts are the ones
// the Rust server's parser (clap) printed; scripts and people know them.
#pragma once
#include "base/base.h"

enum {
    ARG_REQUIRED = 1,
    ARG_MANY = 2,     // may be given more than once; a positional takes all that are left
    ARG_TRAILING = 4, // the last positional: from its first value on everything belongs to it, hyphens too
    ARG_HIDDEN = 8,   // works, but no help shows it
    ARG_PATH = 16,    // an empty value is refused
    ARG_NUMBER = 32,  // a u64
};

typedef struct ArgSpec {
    const char *name;  // an option: without the dashes. A positional: as the help shows it, "ID"
    const char *value; // an option's placeholder, "CONFIG"; null: a flag. Unused for positionals
    const char *help;  // may be empty
    unsigned flags;
    const char *fallback; // shown as [default: x]; may be null
} ArgSpec;

typedef struct ArgCmd ArgCmd;
struct ArgCmd {
    const char *name, *about;
    const ArgSpec *options;    // ends with a null name; may be null
    const ArgSpec *arguments;  // positionals, ends with a null name; may be null
    const ArgCmd *const *subs; // ends with null; a command with subcommands takes no options
    bool version;              // answers -V and --version
};

enum { ARGS_MAX = 12 };
typedef struct Args {
    const ArgCmd *cmd;
    StrList options[ARGS_MAX];   // by index in cmd->options. A flag that was given holds one empty string
    StrList arguments[ARGS_MAX]; // by index in cmd->arguments
} Args;

// Parses argv[1..]. -1: go on with `out`. Otherwise help, the version or an error was printed: the exit code.
int args_parse(Arena *a, const ArgCmd *root, int argc, char **argv, Args *out);
Str args_option(const Args *args, const char *name); // the value; STR_NONE when it was not given
bool args_flag(const Args *args, const char *name);
const StrList *args_values(const Args *args, const char *name);
Str args_argument(const Args *args, const char *name); // the first value of a positional; STR_NONE when absent
const StrList *args_arguments(const Args *args, const char *name);

extern const ArgCmd SIM_COMMAND; // sim.c: `physical-server sim ...`, for the root's help
