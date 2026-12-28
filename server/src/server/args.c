#include "server/args.h"

#include <stdio.h>

static const char HELP_ABOUT[] = "Print this message or the help of the given subcommand(s)";

typedef struct Parse {
    Arena *a;
    Str path; // "physical-server sim run"
    const ArgCmd *cmd;
    Args *out;
} Parse;

// ---- usage and help -------------------------------------------------------------------------------------------------

static size_t spec_count(const ArgSpec *s) {
    size_t n = 0;
    while (s && s[n].name) n++;
    return n;
}

static Str option_text(Arena *a, const ArgSpec *o) {
    return o->value ? str_fmt(a, "--%s <%s>", o->name, o->value) : str_fmt(a, "--%s", o->name);
}

static Str argument_text(Arena *a, const ArgSpec *p, bool given) {
    bool required = (p->flags & ARG_REQUIRED) || given;
    return str_fmt(a, required ? "<%s>%s" : "[%s]%s", p->name, p->flags & (ARG_MANY | ARG_TRAILING) ? "..." : "");
}

// `smart` names what is missing or was used, as the errors about those do; otherwise the general form.
static Str usage(Arena *a, Str path, const ArgCmd *cmd, const Args *used, const char *also, bool smart) {
    Buf b = {};
    buf_str(&b, path);
    if (cmd->subs) {
        buf_str(&b, S(" <COMMAND>"));
        return buf_take(&b, a);
    }
    size_t options = spec_count(cmd->options);
    for (size_t i = 0; !smart && i < options; i++) {
        if (!(cmd->options[i].flags & (ARG_REQUIRED | ARG_HIDDEN))) {
            buf_str(&b, S(" [OPTIONS]"));
            break;
        }
    }
    for (size_t i = 0; i < options; i++) {
        const ArgSpec *o = &cmd->options[i];
        bool wanted = o->flags & ARG_REQUIRED;
        bool named = smart && ((used && used->options[i].len) || (also && strcmp(also, o->name) == 0));
        if (!wanted && !named) continue;
        Str text = option_text(a, o);
        buf_char(&b, ' ');
        buf_str(&b, text);
    }
    if (smart && also && strcmp(also, "help") == 0) buf_str(&b, S(" --help"));
    for (size_t i = 0; i < spec_count(cmd->arguments); i++) {
        Str text = argument_text(a, &cmd->arguments[i], smart && used && used->arguments[i].len);
        buf_char(&b, ' ');
        buf_str(&b, text);
    }
    return buf_take(&b, a);
}

typedef struct Row {
    Str left, help;
} Row;
typedef LIST(Row) Rows;

static void print_rows(Buf *b, const char *title, const Rows *rows) {
    size_t width = 0;
    list_for(Row, r, rows) width = MAX(width, r->left.len);
    buf_fmt(b, "\n%s:\n", title);
    list_for(Row, r, rows) {
        buf_str(b, r->left);
        for (size_t i = r->left.len; i < width + 2; i++) buf_char(b, ' ');
        buf_str(b, r->help);
        buf_char(b, '\n');
    }
}

static void help_text(Arena *a, Buf *b, Str path, const ArgCmd *cmd) {
    Str line = usage(a, path, cmd, nullptr, nullptr, false);
    buf_fmt(b, "%s\n\nUsage: %.*s\n", cmd->about, STR_ARG(line));
    if (cmd->subs) {
        Rows rows = {};
        for (const ArgCmd *const *s = cmd->subs; *s; s++)
            list_push(a, &rows, (Row){str_fmt(a, "  %s", (*s)->name), str_from((*s)->about)});
        list_push(a, &rows, (Row){S("  help"), str_from(HELP_ABOUT)});
        print_rows(b, "Commands", &rows);
    }
    if (spec_count(cmd->arguments)) {
        Rows rows = {};
        for (const ArgSpec *p = cmd->arguments; p->name; p++) {
            Str text = argument_text(a, p, false);
            list_push(a, &rows, (Row){str_fmt(a, "  %.*s", STR_ARG(text)), str_from(p->help)});
        }
        print_rows(b, "Arguments", &rows);
    }
    Rows rows = {};
    for (const ArgSpec *o = cmd->options; o && o->name; o++) {
        if (o->flags & ARG_HIDDEN) continue;
        Str text = option_text(a, o);
        Str help = o->fallback ? str_fmt(a, "%s [default: %s]", o->help, o->fallback) : str_from(o->help);
        list_push(a, &rows, (Row){str_fmt(a, "      %.*s", STR_ARG(text)), help});
    }
    list_push(a, &rows, (Row){S("  -h, --help"), S("Print help")});
    if (cmd->version) list_push(a, &rows, (Row){S("  -V, --version"), S("Print version")});
    print_rows(b, "Options", &rows);
}

static int show_help(Arena *a, Str path, const ArgCmd *cmd, FILE *to) {
    Buf b = {};
    help_text(a, &b, path, cmd);
    fwrite(b.ptr, 1, b.len, to);
    buf_free(&b);
    return to == stdout ? 0 : 2;
}

static int show_help_help(Str path) {
    printf("%s\n\nUsage: %.*s help [COMMAND]...\n\nArguments:\n  [COMMAND]...  Print help for the subcommand(s)\n",
           HELP_ABOUT, STR_ARG(path));
    return 0;
}

// ---- errors ---------------------------------------------------------------------------------------------------------

static int refuse(Str what, Str tip, Str use) {
    fprintf(stderr, "error: %.*s\n", STR_ARG(what));
    if (tip.len) fprintf(stderr, "\n  tip: %.*s\n", STR_ARG(tip));
    if (use.len) fprintf(stderr, "\nUsage: %.*s\n", STR_ARG(use));
    fputs("\nFor more information, try '--help'.\n", stderr);
    return 2;
}

// Jaro's similarity, which clap uses to guess what was meant.
static double similarity(Str a, Str b) {
    if (!a.len || !b.len || a.len > 64 || b.len > 64) return 0;
    size_t window = MAX(a.len, b.len) / 2;
    window = window ? window - 1 : 0;
    bool in_a[64] = {}, in_b[64] = {};
    size_t same = 0;
    for (size_t i = 0; i < a.len; i++) {
        size_t from = i > window ? i - window : 0, to = MIN(b.len, i + window + 1);
        for (size_t j = from; j < to; j++) {
            if (in_b[j] || a.ptr[i] != b.ptr[j]) continue;
            in_a[i] = in_b[j] = true;
            same++;
            break;
        }
    }
    if (!same) return 0;
    size_t swapped = 0;
    for (size_t i = 0, j = 0; i < a.len; i++) {
        if (!in_a[i]) continue;
        while (j < b.len && !in_b[j]) j++;
        if (j < b.len) swapped += a.ptr[i] != b.ptr[j++];
    }
    double m = (double)same;
    return (m / (double)a.len + m / (double)b.len + (m - (double)swapped / 2) / m) / 3;
}

static int unknown_command(Parse *p, Str word) {
    Str tip = S(""), use = usage(p->a, p->path, p->cmd, nullptr, nullptr, false);
    double best = 0.7;
    for (const ArgCmd *const *s = p->cmd->subs; s && *s; s++) {
        double near = similarity(word, str_from((*s)->name));
        if (near > best) best = near, tip = str_fmt(p->a, "a similar subcommand exists: '%s'", (*s)->name);
    }
    return refuse(str_fmt(p->a, "unrecognized subcommand '%.*s'", STR_ARG(word)), tip, use);
}

static int unexpected(Parse *p, Str word) {
    Str tip = S("");
    Str use = usage(p->a, p->path, p->cmd, p->out, nullptr, false);
    if (str_starts(word, S("--"))) {
        double best = 0.7;
        for (const ArgSpec *o = p->cmd->options; o && o->name; o++) {
            double near = similarity(str_from_pos(word, 2), str_from(o->name));
            if (near <= best || (o->flags & ARG_HIDDEN)) continue;
            best = near;
            tip = str_fmt(p->a, "a similar argument exists: '--%s'", o->name);
            use = usage(p->a, p->path, p->cmd, p->out, o->name, true);
        }
    }
    if (!tip.len && str_starts(word, S("-")) && spec_count(p->cmd->arguments))
        tip = str_fmt(p->a, "to pass '%.*s' as a value, use '-- %.*s'", STR_ARG(word), STR_ARG(word));
    return refuse(str_fmt(p->a, "unexpected argument '%.*s' found", STR_ARG(word)), tip, use);
}

static int no_value(Parse *p, const ArgSpec *o) {
    return refuse(str_fmt(p->a, "a value is required for '--%s <%s>' but none was supplied", o->name, o->value), S(""),
                  S(""));
}

static int extra_value(Parse *p, const char *name, Str value) {
    return refuse(
        str_fmt(p->a, "unexpected value '%.*s' for '--%s' found; no more were expected", STR_ARG(value), name), S(""),
        usage(p->a, p->path, p->cmd, p->out, name, true));
}

// ---- parsing --------------------------------------------------------------------------------------------------------

static bool is_flag_like(Str word) { return word.len > 1 && word.ptr[0] == '-'; }

static const ArgSpec *option_named(const ArgCmd *cmd, Str name, size_t *index) {
    for (size_t i = 0; i < spec_count(cmd->options); i++) {
        if (!str_eq(name, str_from(cmd->options[i].name))) continue;
        *index = i;
        return &cmd->options[i];
    }
    return nullptr;
}

// Whether `word` is one of this command's own flags, so it cannot be the value of the option before it.
static bool is_known(const ArgCmd *cmd, Str word) {
    Str name, value;
    size_t index;
    if (str_eq(word, S("-h")) || str_eq(word, S("--help")) || str_eq(word, S("--"))) return true;
    if (!str_starts(word, S("--"))) return false;
    str_cut(str_from_pos(word, 2), S("="), &name, &value);
    return option_named(cmd, name, &index) != nullptr;
}

static int bad_number(Parse *p, const ArgSpec *o, Str value) {
    Str digits = value.len && value.ptr[0] == '+' ? str_from_pos(value, 1) : value;
    bool all_digits = digits.len > 0;
    for (size_t i = 0; i < digits.len; i++) all_digits = all_digits && digits.ptr[i] >= '0' && digits.ptr[i] <= '9';
    const char *why = !value.len   ? "cannot parse integer from empty string"
                      : all_digits ? "number too large to fit in target type"
                                   : "invalid digit found in string";
    return refuse(str_fmt(p->a, "invalid value '%.*s' for '--%s <%s>': %s", STR_ARG(value), o->name, o->value, why),
                  S(""), S(""));
}

static int missing_required(Parse *p) {
    const ArgCmd *cmd = p->cmd;
    Buf b = {};
    for (size_t i = 0; i < spec_count(cmd->options); i++) {
        if (!(cmd->options[i].flags & ARG_REQUIRED) || p->out->options[i].len) continue;
        Str text = option_text(p->a, &cmd->options[i]);
        buf_fmt(&b, "\n  %.*s", STR_ARG(text));
    }
    for (size_t i = 0; i < spec_count(cmd->arguments); i++) {
        if (!(cmd->arguments[i].flags & ARG_REQUIRED) || p->out->arguments[i].len) continue;
        Str text = argument_text(p->a, &cmd->arguments[i], false);
        buf_fmt(&b, "\n  %.*s", STR_ARG(text));
    }
    if (!b.len) return -1;
    Str list = buf_take(&b, p->a);
    return refuse(str_fmt(p->a, "the following required arguments were not provided:%.*s", STR_ARG(list)), S(""),
                  usage(p->a, p->path, cmd, p->out, nullptr, true));
}

// A command without subcommands: its options and positionals.
static int parse_leaf(Parse *p, int argc, char **argv, int at) {
    const ArgCmd *cmd = p->cmd;
    size_t arguments = spec_count(cmd->arguments), filled = 0;
    bool escaped = false, trailing = false;
    for (; at < argc; at++) {
        Str word = str_from(argv[at]);
        // The positional the next word would go to.
        const ArgSpec *next = filled < arguments ? &cmd->arguments[filled] : nullptr;
        if (!trailing && !escaped && str_eq(word, S("--"))) {
            escaped = true;
            continue;
        }
        if (!trailing && !escaped && is_flag_like(word)) {
            if (str_starts(word, S("-h"))) return show_help(p->a, p->path, cmd, stdout);
            Str name = S(""), value = STR_NONE, before, after;
            if (str_starts(word, S("--"))) {
                if (str_cut(str_from_pos(word, 2), S("="), &before, &after)) value = after;
                name = before;
            }
            if (str_eq(name, S("help"))) {
                if (str_is_some(value)) return extra_value(p, "help", value);
                return show_help(p->a, p->path, cmd, stdout);
            }
            size_t i = 0;
            const ArgSpec *o = option_named(cmd, name, &i);
            if (o && o->value) {
                if (!str_is_some(value)) {
                    if (at + 1 >= argc || is_known(cmd, str_from(argv[at + 1]))) return no_value(p, o);
                    value = str_from(argv[++at]);
                    if (is_flag_like(value)) return unexpected(p, value);
                }
                if ((o->flags & ARG_PATH) && !value.len) return no_value(p, o);
                uint64_t number;
                if ((o->flags & ARG_NUMBER) && !str_to_u64(value, &number)) return bad_number(p, o, value);
            } else if (o) {
                if (str_is_some(value)) return extra_value(p, o->name, value);
                value = S("");
            }
            if (o) {
                if (p->out->options[i].len && !(o->flags & ARG_MANY)) {
                    Str text = option_text(p->a, o);
                    return refuse(str_fmt(p->a, "the argument '%.*s' cannot be used multiple times", STR_ARG(text)),
                                  S(""), usage(p->a, p->path, cmd, p->out, nullptr, false));
                }
                list_push(p->a, &p->out->options[i], value);
                continue;
            }
            if (!next || !(next->flags & ARG_TRAILING)) {
                Str shown = str_starts(word, S("--")) ? str_fmt(p->a, "--%.*s", STR_ARG(name)) : str_chars(word, 0, 2);
                return unexpected(p, shown);
            }
        }
        if (!next) {
            if (!arguments || !cmd->arguments || !(cmd->arguments[arguments - 1].flags & (ARG_MANY | ARG_TRAILING)))
                return unexpected(p, word);
            list_push(p->a, &p->out->arguments[arguments - 1], word);
            continue;
        }
        list_push(p->a, &p->out->arguments[filled], word);
        if (next->flags & ARG_TRAILING) trailing = true;
        if (!(next->flags & (ARG_MANY | ARG_TRAILING)))
            filled++;
        else
            filled = arguments;
    }
    return missing_required(p);
}

// `help [command...]`
static int help_command(Parse *p, int argc, char **argv, int at) {
    for (; at < argc; at++) {
        Str word = str_from(argv[at]);
        const ArgCmd *const *s = p->cmd->subs;
        if (s && str_eq(word, S("help"))) return show_help_help(p->path);
        while (s && *s && !str_eq(word, str_from((*s)->name))) s++;
        if (!s || !*s) return unknown_command(p, word);
        p->cmd = *s;
        p->path = str_fmt(p->a, "%.*s %s", STR_ARG(p->path), p->cmd->name);
    }
    return show_help(p->a, p->path, p->cmd, stdout);
}

int args_parse(Arena *a, const ArgCmd *root, int argc, char **argv, Args *out) {
    *out = (Args){};
    Parse p = {.a = a, .path = str_from(root->name), .cmd = root, .out = out};
    int at = 1;
    bool escaped = false;
    while (p.cmd->subs) {
        if (at >= argc) return show_help(a, p.path, p.cmd, stderr);
        Str word = str_from(argv[at]);
        if (!escaped && is_flag_like(word)) {
            if (str_eq(word, S("--"))) {
                escaped = true;
                at++;
                continue;
            }
            if (str_starts(word, S("-h")) || str_eq(word, S("--help"))) return show_help(a, p.path, p.cmd, stdout);
            if (p.cmd->version && (str_starts(word, S("-V")) || str_eq(word, S("--version")))) {
                puts("physical-server " PHYSICAL_VERSION);
                return 0;
            }
            Str name, value;
            if (str_cut(word, S("="), &name, &value) && str_eq(name, S("--help")))
                return extra_value(&p, "help", value);
            return unexpected(&p, name);
        }
        if (escaped) return unexpected(&p, word);
        if (str_eq(word, S("help"))) return help_command(&p, argc, argv, at + 1);
        const ArgCmd *const *s = p.cmd->subs;
        while (*s && !str_eq(word, str_from((*s)->name))) s++;
        if (!*s) return unknown_command(&p, word);
        p.cmd = *s;
        p.path = str_fmt(a, "%.*s %s", STR_ARG(p.path), p.cmd->name);
        at++;
    }
    out->cmd = p.cmd;
    return parse_leaf(&p, argc, argv, at);
}

// ---- reading what was parsed ----------------------------------------------------------------------------------------

static const StrList *named(const ArgSpec *specs, const StrList *lists, const char *name) {
    static const StrList none;
    for (size_t i = 0; specs && specs[i].name; i++)
        if (strcmp(specs[i].name, name) == 0) return &lists[i];
    return &none;
}

const StrList *args_values(const Args *args, const char *name) {
    return named(args->cmd->options, args->options, name);
}
const StrList *args_arguments(const Args *args, const char *name) {
    return named(args->cmd->arguments, args->arguments, name);
}
Str args_option(const Args *args, const char *name) {
    const StrList *l = args_values(args, name);
    return l->len ? l->items[0] : STR_NONE;
}
bool args_flag(const Args *args, const char *name) { return args_values(args, name)->len > 0; }
Str args_argument(const Args *args, const char *name) {
    const StrList *l = args_arguments(args, name);
    return l->len ? l->items[0] : STR_NONE;
}
