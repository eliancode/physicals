// The part becomes a shared object with the system's C compiler. What the compiler says is rewritten so that it speaks
// of cad.h's functions as their guide writes them, not of the macros and hidden arguments behind them.
#include "base/os.h"
#include "cad/run.h"

#include <ctype.h>
#include <stdio.h>

static const char CAD_H[] = {
#embed "cad.h"
    , 0};

constexpr size_t MAX_MESSAGES = 256 * 1024;
constexpr int MAX_TAIL_LINES = 14;
constexpr int MAX_WARNINGS = 8;

typedef enum Severity { NOTE, WARNING, ERROR } Severity;

// One "file:line:column: severity: message" and the lines the compiler shows below it.
typedef struct Diagnostic {
    Str file, message;
    int line, column;
    Severity severity;
    bool in_header; // it points into our cad.h
    StrList shown;
} Diagnostic;
typedef LIST(Diagnostic) Diagnostics;

// ---- what the compiler printed --------------------------------------------------------------------------------------

static Str without_dot_slash(Str file) { return str_starts(file, S("./")) ? str_from_pos(file, 2) : file; }

static bool digits_before(Str s, size_t *end, int *value) {
    size_t at = *end;
    while (at && isdigit((unsigned char)s.ptr[at - 1])) at--;
    int64_t n = 0;
    if (at == *end || at == 0 || s.ptr[at - 1] != ':' || !str_to_i64(str_sub(s, at, *end), &n) || n > INT32_MAX)
        return false;
    *value = (int)n;
    *end = at - 1;
    return true;
}

static bool diagnostic_head(Str text, Diagnostic *out) {
    static const struct {
        const char *word;
        Severity severity;
    } WORDS[] = {{": fatal error: ", ERROR}, {": error: ", ERROR}, {": warning: ", WARNING}, {": note: ", NOTE}};
    for (size_t i = 0; i < COUNT_OF(WORDS); i++) {
        ptrdiff_t at = str_find(text, str_from(WORDS[i].word));
        if (at < 0) continue;
        size_t end = (size_t)at;
        if (!digits_before(text, &end, &out->column) || !digits_before(text, &end, &out->line)) continue;
        out->file = without_dot_slash(str_sub(text, 0, end));
        out->message = str_from_pos(text, (size_t)at + strlen(WORDS[i].word));
        out->severity = WORDS[i].severity;
        return true;
    }
    return false;
}

// The lines of a source excerpt and its carets: "   12 |     foo();".
static bool is_excerpt(Str text) {
    size_t i = 0;
    while (i < text.len && (text.ptr[i] == ' ' || isdigit((unsigned char)text.ptr[i]))) i++;
    return (i < text.len && text.ptr[i] == '|') || (text.len && text.ptr[0] == ' ');
}

static Diagnostics parse(Arena *a, Str output, Str header_dir) {
    Diagnostics all = {};
    Str rest = output, line;
    bool open = false;
    while (str_next_line(&rest, &line)) {
        Diagnostic d = {};
        if (diagnostic_head(line, &d)) {
            d.in_header = str_starts(d.file, header_dir);
            list_push(a, &all, d);
            open = true;
        } else if (open && is_excerpt(line)) {
            list_push(a, &all.items[all.len - 1].shown, line);
        } else {
            open = false;
        }
    }
    return all;
}

// ---- in cad.h's words -----------------------------------------------------------------------------------------------

static bool is_word(char c) { return isalnum((unsigned char)c) || c == '_'; }

// "cad_move_" inside a text gives "move".
static Str hidden_function(Str text) {
    for (size_t at = 0; at + 4 < text.len; at++) {
        if (memcmp(text.ptr + at, "cad_", 4) != 0 || (at && is_word(text.ptr[at - 1]))) continue;
        size_t end = at + 4;
        while (end < text.len && is_word(text.ptr[end])) end++;
        if (end - at > 5 && text.ptr[end - 1] == '_') return str_sub(text, at + 4, end - 1);
    }
    return STR_NONE;
}

static Str header_line(int number) {
    Str rest = S(CAD_H), line;
    for (int i = 1; str_next_line(&rest, &line); i++)
        if (i == number) return line;
    return STR_NONE;
}

// The function of cad.h an error is about, from its message and the notes that follow it.
static Str function_of(const Diagnostics *all, size_t error) {
    for (size_t i = error; i < all->len; i++) {
        const Diagnostic *d = &all->items[i];
        if (i > error && d->severity != NOTE) break;
        Str found = hidden_function(d->message);
        if (!str_is_some(found) && d->in_header) found = hidden_function(header_line(d->line));
        if (str_is_some(found)) return found;
    }
    return STR_NONE;
}

// "move(Shape s, x, y, z)", as the guide at the top of cad.h has it.
static Str signature(Arena *a, Str name) {
    Str rest = S(CAD_H), line, call = str_fmt(a, "%.*s(", STR_ARG(name));
    while (str_next_line(&rest, &line)) {
        // An entry is indented by three spaces and may start with what it gives; the example is indented further.
        if (!str_starts(line, S("//   ")) || str_starts(line, S("//    "))) continue;
        Str entry = str_from_pos(line, strlen("//   "));
        ptrdiff_t space = str_find_char(entry, ' ');
        if (!str_starts(entry, call) && space >= 0) entry = str_from_pos(entry, (size_t)space + 1);
        if (!str_starts(entry, call)) continue;
        int depth = 0;
        for (size_t i = 0; i < entry.len; i++) {
            if (entry.ptr[i] == '(') depth++;
            if (entry.ptr[i] == ')' && --depth == 0) return str_dup(a, str_sub(entry, 0, i + 1));
        }
    }
    return str_fmt(a, "%.*s()", STR_ARG(name));
}

// Without the "[-Wfoo]" the compiler ends with and the "(aka 'struct Shape')" it adds.
static Str plain(Arena *a, Str message) {
    ptrdiff_t flag = str_find(message, S(" [-W"));
    if (flag >= 0) message = str_sub(message, 0, (size_t)flag);
    for (;;) {
        ptrdiff_t aka = str_find(message, S(" (aka '"));
        if (aka < 0) break;
        Str after = str_from_pos(message, (size_t)aka);
        ptrdiff_t end = str_find(after, S("')"));
        if (end < 0) break;
        message = str_fmt(a, "%.*s%.*s", (int)aka, message.ptr, STR_ARG(str_from_pos(after, (size_t)end + 2)));
    }
    Str function;
    while (str_is_some(function = hidden_function(message)))
        message = str_replace(a, message, str_fmt(a, "cad_%.*s_", STR_ARG(function)), function);
    return message;
}

// The text between the n-th pair of single quotes.
static Str quoted(Str message, int n) {
    for (int i = 0;; i++) {
        ptrdiff_t open = str_find_char(message, '\'');
        if (open < 0) return STR_NONE;
        message = str_from_pos(message, (size_t)open + 1);
        ptrdiff_t close = str_find_char(message, '\'');
        if (close < 0) return STR_NONE;
        if (i == n) return str_sub(message, 0, (size_t)close);
        message = str_from_pos(message, (size_t)close + 1);
    }
}

// The line of the agent's file at this place, when `name` is called there.
static bool called_there(Arena *a, const Diagnostic *d, Str folder, Str name) {
    Str text;
    Err err = {};
    if (!file_read(a, path_join(a, folder, d->file), 4 << 20, &text, &err)) return false;
    Str rest = text, line;
    for (int i = 1; str_next_line(&rest, &line); i++) {
        if (i != d->line) continue;
        ptrdiff_t at = str_find(line, name);
        if (at < 0) return false;
        size_t after = (size_t)at + name.len;
        while (after < line.len && line.ptr[after] == ' ') after++;
        return after < line.len && line.ptr[after] == '(';
    }
    return false;
}

// "<stdlib.h>" when a note says which header declares what was missing.
static Str header_wanted(const Diagnostics *all, size_t error) {
    for (size_t i = error + 1; i < all->len && all->items[i].severity == NOTE; i++) {
        Str note = all->items[i].message;
        if (!str_starts(note, S("include "))) continue;
        ptrdiff_t open = str_find_char(note, '<'), close = str_find_char(note, '>');
        if (open >= 0 && close > open) return str_sub(note, (size_t)open, (size_t)close + 1);
    }
    return STR_NONE;
}

// Errors and warnings that only follow from an error at the same place say nothing new.
static bool follows_an_error(const Diagnostics *all, size_t i) {
    const Diagnostic *d = &all->items[i];
    for (size_t k = 0; k < i; k++) {
        const Diagnostic *before = &all->items[k];
        if (before->severity == ERROR && before->line == d->line && str_eq(before->file, d->file) &&
            (before->column == d->column || d->severity == WARNING))
            return true;
    }
    return false;
}

// What an error says, for someone who only knows cad.h. *function is set when it is about a call of it.
static Str explain(Arena *a, const Diagnostics *all, size_t error, const Diagnostic *where, Str folder, Str *function) {
    const Diagnostic *d = &all->items[error];
    Str message = d->message, called = function_of(all, error);
    *function = called;
    if (str_starts(message, S("conflicting types for")) && str_eq(quoted(message, 0), S("part")))
        return S("`part` must be `Shape part(void)`: it takes nothing and returns the finished shape");
    bool undeclared = str_has(message, S("implicit declaration of function")) ||
                      str_has(message, S("call to undeclared")); // "function" or "library function"
    Str name = quoted(message, 0);
    if (str_has(message, S("undeclared identifier")) && str_is_some(name))
        undeclared = called_there(a, where, folder, name);
    if (undeclared && str_is_some(name)) {
        Str header = header_wanted(all, error);
        if (str_is_some(header)) return str_fmt(a, "%.*s() needs `#include %.*s`", STR_ARG(name), STR_ARG(header));
    }
    if (undeclared && str_is_some(name))
        return str_fmt(a, "there is no function %.*s(): see the list in cad.h", STR_ARG(name));
    if (!str_is_some(called)) return plain(a, message);
    Str as_written = signature(a, called);
    if (str_has(message, S("too few arguments"))) return str_fmt(a, "too few arguments: %.*s", STR_ARG(as_written));
    if (str_has(message, S("too many arguments"))) return str_fmt(a, "too many arguments: %.*s", STR_ARG(as_written));
    if (str_has(message, S("ignoring return value")))
        return str_fmt(a, "the result of %.*s() is dropped: every function returns a new shape, so keep it",
                       STR_ARG(called));
    if (str_has(message, S("incompatible type"))) {
        // Clang names both types in the message, GCC in a note: "expected 'double' but argument is of type 'Shape'".
        Str got = STR_NONE, takes = STR_NONE;
        if (str_starts(message, S("passing '"))) {
            Str bare = plain(a, message);
            got = quoted(bare, 0);
            takes = quoted(bare, 1);
        }
        for (size_t i = error + 1; i < all->len && all->items[i].severity == NOTE && !str_is_some(got); i++) {
            Str note = plain(a, all->items[i].message);
            if (str_starts(note, S("expected '"))) {
                takes = quoted(note, 0);
                got = quoted(note, 1);
            }
        }
        if (str_is_some(got) && str_is_some(takes))
            return str_fmt(a, "%.*s got a %.*s where it takes a %.*s", STR_ARG(as_written), STR_ARG(got),
                           STR_ARG(takes));
        return str_fmt(a, "wrong kind of value for %.*s", STR_ARG(as_written));
    }
    return plain(a, message);
}

// ---- the answer -----------------------------------------------------------------------------------------------------

static const Diagnostic *place_of(const Diagnostics *all, size_t i) {
    if (!all->items[i].in_header) return &all->items[i];
    for (size_t k = i + 1; k < all->len && all->items[k].severity == NOTE; k++)
        if (!all->items[k].in_header) return &all->items[k];
    return &all->items[i];
}

// A `(` left open swallows the rest of the file, and every other error comes from that. Clang points at it; GCC points
// at the end of the file, and only its next error at the line.
static bool left_open(Arena *a, const Diagnostics *all, Str folder, CadCompiled *out) {
    size_t first = 0;
    while (first < all->len && all->items[first].severity != ERROR) first++;
    if (first == all->len) return false;
    const Diagnostic *d = &all->items[first];
    bool gcc = str_has(d->message, S("unterminated argument list"));
    if (!gcc && !str_has(d->message, S("unterminated function-like macro"))) return false;
    Str name = gcc ? quoted(d->message, 0) : function_of(all, first);
    int line = d->line;
    for (size_t i = first + 1; gcc && str_is_some(name) && i < all->len; i++) {
        const Diagnostic *later = &all->items[i];
        if (later->severity != ERROR || !str_has(later->message, S("undeclared"))) continue;
        if (!str_eq(quoted(later->message, 0), name)) continue;
        line = later->line;
        break;
    }
    Str call = str_is_some(name) ? str_fmt(a, " of %.*s(", STR_ARG(name)) : S("");
    out->error =
        str_fmt(a, "%.*s:%d: the `(`%.*s is never closed: a `)` is missing", STR_ARG(d->file), line, STR_ARG(call));
    Str source = cad_source_line(a, path_join(a, folder, d->file), line);
    out->tail = str_is_some(source) ? str_fmt(a, "    %.*s\n%.*s", STR_ARG(source), STR_ARG(out->error)) : out->error;
    return true;
}

// A function of the part's own under a name cad.h uses is taken apart by that name's macro, and what the compiler then
// says is of no help. So: the first error is on a line that defines such a function.
static bool name_taken(Arena *a, const Diagnostics *all, Str folder, CadCompiled *out) {
    size_t first = 0;
    while (first < all->len && all->items[first].severity != ERROR) first++;
    if (first == all->len) return false;
    const Diagnostic *where = place_of(all, first);
    if (where->in_header) return false;
    Str line = cad_source_line(a, path_join(a, folder, where->file), where->line);
    ptrdiff_t open = str_find_char(line, '(');
    if (open <= 0) return false;
    Str rest = str_trim(str_sub(line, 0, (size_t)open)), type = S(""), name;
    for (ptrdiff_t at; (at = str_find_char(rest, ' ')) >= 0; rest = str_from_pos(rest, (size_t)at + 1))
        if (at > 0) type = str_sub(rest, 0, (size_t)at);
    name = rest;
    static const char *const types[] = {"Shape", "void", "double", "float", "int", "bool", "V", "Faces", "Edges"};
    bool defines = false;
    for (size_t i = 0; i < sizeof types / sizeof *types; i++) defines = defines || str_eq(type, str_from(types[i]));
    Str header = {CAD_H, sizeof CAD_H - 1};
    if (!defines || !name.len || !str_has(header, str_fmt(a, "\n#define %.*s(", STR_ARG(name)))) return false;
    out->error = str_fmt(a, "%.*s:%d: cad.h has a `%.*s()` of its own: give yours another name", STR_ARG(where->file),
                         where->line, STR_ARG(name));
    out->tail = str_fmt(a, "    %.*s\n%.*s", STR_ARG(line), STR_ARG(out->error));
    return true;
}

Str cad_missing_symbol(Str message) {
    static const char *const before[] = {"undefined symbol: ", "undefined reference to `", "flat namespace '_"};
    for (size_t i = 0; i < COUNT_OF(before); i++) {
        ptrdiff_t at = str_find(message, str_from(before[i]));
        if (at < 0) continue;
        Str name = str_from_pos(message, (size_t)at + strlen(before[i]));
        size_t len = 0;
        while (len < name.len && (isalnum((unsigned char)name.ptr[len]) || name.ptr[len] == '_')) len++;
        return str_sub(name, 0, len);
    }
    return STR_NONE;
}

static void read_messages(Arena *a, Str output, Str header_dir, Str folder, Str source, bool failed, CadCompiled *out) {
    Diagnostics all = parse(a, output, header_dir);
    if (failed && (left_open(a, &all, folder, out) || name_taken(a, &all, folder, out))) return;
    Buf tail = {};
    int lines = 0, more = 0;
    for (size_t i = 0; i < all.len; i++) {
        Diagnostic *d = &all.items[i];
        if (d->severity == NOTE && (d->in_header || str_starts(d->message, S("include ")))) continue;
        if (follows_an_error(&all, i)) continue;
        const Diagnostic *where = place_of(&all, i);
        Str function = STR_NONE;
        Str message = d->severity == ERROR ? explain(a, &all, i, where, folder, &function) : plain(a, d->message);
        Str file = where->in_header ? S("cad.h") : where->file;
        Str text = str_fmt(a, "%.*s:%d: %.*s", STR_ARG(file), where->line, STR_ARG(message));
        if (d->severity == ERROR && !str_is_some(out->error)) out->error = text;
        if (d->severity == WARNING) {
            if (out->warnings.len < MAX_WARNINGS)
                list_push(a, &out->warnings, text);
            else
                more++;
        }
        if (!failed || lines >= MAX_TAIL_LINES) continue;
        buf_fmt(&tail, "%.*s:%d:%d: %s: %.*s\n", STR_ARG(file), where->line, where->column,
                d->severity == ERROR     ? "error"
                : d->severity == WARNING ? "warning"
                                         : "note",
                STR_ARG(message));
        lines++;
        for (size_t k = 0; where == d && k < d->shown.len && k < 3 && lines < MAX_TAIL_LINES; k++, lines++)
            buf_fmt(&tail, "%.*s\n", STR_ARG(d->shown.items[k]));
        // The signature, unless the line above has just said it.
        if (str_is_some(function) && lines < MAX_TAIL_LINES &&
            !str_has(message, str_fmt(a, "%.*s(", STR_ARG(function)))) {
            buf_fmt(&tail, "cad.h: %.*s\n", STR_ARG(signature(a, function)));
            lines++;
        }
    }
    if (more) list_push(a, &out->warnings, str_fmt(a, "and %d more", more));
    if (failed && !str_is_some(out->error)) {
        // No line of the form we know, such as the linker's: its first lines say what there is to say.
        Str rest = output, line, missing = cad_missing_symbol(output);
        if (str_is_some(missing)) out->error = str_fmt(a, CAD_MISSING, STR_ARG(source), STR_ARG(missing));
        while (str_next_line(&rest, &line) && lines < MAX_TAIL_LINES) {
            if (!str_trim(line).len) continue;
            if (!str_is_some(out->error)) out->error = str_dup(a, str_trim(line));
            buf_fmt(&tail, "%.*s\n", STR_ARG(line));
            lines++;
        }
    }
    if (failed) {
        if (!str_is_some(out->error)) out->error = S("the compiler failed and said nothing");
        buf_str(&tail, out->error); // the last line of a traceback says what went wrong
        out->tail = buf_take(&tail, a);
    }
    buf_free(&tail);
}

// ---- running the compiler -------------------------------------------------------------------------------------------

static bool run(Arena *a, StrList argv, Str cwd, int64_t timeout_ms, ProcResult *result, Err *err) {
    ProcSpec spec = {.argv = argv,
                     .cwd = cwd,
                     .in = FD_NULL,
                     .out = FD_PIPE,
                     .err = FD_PIPE,
                     .own_group = true,
                     .die_with_parent = true};
    ProcLimits limits = {.timeout_ms = MAX(timeout_ms, 1), .max_out = MAX_MESSAGES, .max_err = MAX_MESSAGES};
    return proc_run(a, spec, limits, result, err);
}

static bool knows_no_c23(Str said) {
    return str_has(said, S("gnu23")) && (str_has(said, S("unrecognized")) || str_has(said, S("invalid value")));
}

#ifdef _WIN32
#define PART "part.dll"
#else
#define PART "part.so"
#endif
// The compiler this program was built with, by its full path: on macOS and Windows it is often not on the PATH.
#ifndef PHYSICAL_CC
#define PHYSICAL_CC ""
#endif

bool cad_compile(Arena *a, Str source, Str work, int64_t timeout_ms, CadCompiled *out) {
    *out = (CadCompiled){};
    int64_t deadline = mono_ms() + timeout_ms;
    Str folder = path_dir(source), file = path_name(source);
    if (str_starts(file, S("-"))) file = str_fmt(a, "./%.*s", STR_ARG(file));
    Str headers = path_join(a, work, S("include")), library = path_join(a, work, S(PART));
    Err err = {};
    if (!make_dirs(a, headers, 0700, &err) ||
        !file_write(a, path_join(a, headers, S("cad.h")), (Str){CAD_H, sizeof CAD_H - 1}, 0600, &err)) {
        out->error = out->tail = err.msg;
        return false;
    }
    setenv("LC_ALL", "C", 1); // the messages are read below, and passed on to the agent
    const char *wanted = getenv("PHYSICAL_CAD_CC");
    const char *candidates[] = {wanted, "cc", "clang", "gcc", PHYSICAL_CC};
    for (size_t i = 0; i < COUNT_OF(candidates); i++) {
        if (!candidates[i] || !candidates[i][0]) continue;
        StrList version = {};
        list_push(a, &version, str_from(candidates[i]));
        list_push(a, &version, S("--version"));
        ProcResult said;
        if (!run(a, version, STR_NONE, deadline - mono_ms(), &said, &err)) continue; // not installed
        bool clang = str_has(said.out, S("clang"));

        static const char *const FLAGS[] = {"-std=gnu23", "-shared", "-O1", "-g", "-Wall", "-Werror=unused-result",
                                            "-Werror=implicit-function-declaration", "-Werror=return-type",
                                            "-Wno-missing-field-initializers", "-Wno-unused-const-variable",
                                            "-fdiagnostics-color=never",
#ifdef __APPLE__
                                            // The functions of cad.h are in the program that loads the part.
                                            "-fPIC", "-Wl,-undefined,dynamic_lookup"
#elifndef _WIN32
                                            // What the part defines is what it uses, even if the program has the name
                                            // too.
                                            "-fPIC", "-fno-semantic-interposition", "-Wl,-Bsymbolic"
#endif
        };
        StrList argv = {};
        list_push(a, &argv, str_from(candidates[i]));
        for (size_t k = 0; k < COUNT_OF(FLAGS); k++) list_push(a, &argv, str_from(FLAGS[k]));
        // GCC: report an error inside a macro where the macro was used.
        if (!clang) list_push(a, &argv, S("-ftrack-macro-expansion=0"));
        list_push(a, &argv, str_fmt(a, "-I%.*s", STR_ARG(headers)));
        // Only for "quoted" includes: a math.h next to the part must not replace the system's.
        list_push(a, &argv, S("-iquote"));
        list_push(a, &argv, folder);
        list_push(a, &argv, S("-o"));
        list_push(a, &argv, library);
        list_push(a, &argv, file);
        list_push(a, &argv, S("-lm"));
#ifdef _WIN32
        // The functions of cad.h are in this program; the library that says so lies beside it.
        Str program = self_exe(a);
        list_push(a, &argv, str_fmt(a, "%.*slib", STR_ARG(str_sub(program, 0, program.len - 3))));
#endif
        ProcResult result;
        if (!run(a, argv, folder, deadline - mono_ms(), &result, &err)) break;
        if (result.timed_out) {
            out->timed_out = true;
            return false;
        }
        bool failed = result.exit_code != 0;
        if (failed && knows_no_c23(result.err)) continue;
        read_messages(a, utf8_lossy(a, result.err), headers, folder, path_name(source), failed, out);
        if (!failed) out->library = library;
        return !failed;
    }
    out->error = out->tail =
        str_is_some(err.msg) && err.kind != 2 ? err.msg : S("no C compiler that knows C23: install clang or gcc");
    return false;
}

Str cad_source_line(Arena *a, Str file, int number) {
    Str text, line;
    Err err = {};
    if (!file_read(a, file, 4 << 20, &text, &err)) return STR_NONE;
    for (int i = 1; str_next_line(&text, &line); i++)
        if (i == number) return str_trim(utf8_lossy(a, str_sub(line, 0, 200)));
    return STR_NONE;
}
