#include "test.h"

#include <fcntl.h>
#include <unistd.h>

TEST(rfc3339) {
    Arena *a = arena_new();
    int64_t t = 1796724000123; // 2026-12-08T10:00:00.123Z
    CHECK_STR(time_rfc3339(a, t, false), S("2026-12-08T10:00:00+00:00"));
    CHECK_STR(time_rfc3339(a, t, true), S("2026-12-08T10:00:00.123+00:00"));
    CHECK_STR(time_rfc3339_z(a, t, false), S("2026-12-08T10:00:00Z"));
    CHECK_STR(time_rfc3339_z(a, t, true), S("2026-12-08T10:00:00.123Z"));
    CHECK_STR(time_rfc3339_z(a, -1, true), S("1969-12-31T23:59:59.999Z"));

    static const struct {
        const char *text;
        int64_t ms;
    } good[] = {
        {"2026-12-08T10:00:00Z", 1796724000000},
        {"2026-12-08t10:00:00.1z", 1796724000100},
        {"2026-12-08 10:00:00.123456789+00:00", 1796724000123},
        {"2026-12-08T11:30:00+01:30", 1796724000000},
        {"2026-12-08T05:00:00-05:00", 1796724000000},
        {"1969-12-31T23:59:59.999Z", -1},
        {"2028-02-29T00:00:00Z", 1835395200000},
    };
    for (size_t i = 0; i < COUNT_OF(good); i++) {
        test_context = good[i].text;
        int64_t ms = 0;
        CHECK(time_parse_rfc3339(str_from(good[i].text), &ms));
        CHECK_INT(ms, good[i].ms);
    }
    static const char *const bad[] = {
        "",
        "2026-12-08",
        "2026-12-08T10:00:00",
        "2026-13-08T10:00:00Z",
        "2027-02-29T00:00:00Z",
        "2026-12-08T24:00:00Z",
        "2026-12-08T10:00:00.Z",
        "2026-12-08T10:00:00+0100",
        "2026-12-08T10:00:00Z ",
        "2026-12-08T10:00Z",
        "-026-12-08T10:00:00Z",
    };
    for (size_t i = 0; i < COUNT_OF(bad); i++) {
        test_context = bad[i];
        int64_t ms;
        CHECK(!time_parse_rfc3339(str_from(bad[i]), &ms));
    }
    // Truncated and mutated input.
    Str base = S("2026-12-08T10:00:00.123+01:00");
    for (size_t n = 0; n < base.len; n++) {
        int64_t ms;
        CHECK(!time_parse_rfc3339(str_sub(base, 0, n), &ms));
        for (int c = 0; c < 256; c++) {
            char *copy = arena_copy(a, base.ptr, base.len);
            copy[n] = (char)c;
            time_parse_rfc3339((Str){copy, base.len}, &ms);
        }
    }
    arena_free(a);
}

TEST(local_time) {
    Arena *a = arena_new();
    setenv("TZ", "CET-1", 1);
    CHECK_STR(time_local(a, 1796724000000, "%Y-%m-%dT%H:%M:%S%:z"), S("2026-12-08T11:00:00+01:00"));
    CHECK_STR(time_local(a, 1796724000000, "%%:z %H"), S("%:z 11"));
    CHECK_STR(time_local(a, 1796724000000, ""), S(""));
    setenv("TZ", "NPT-5:45", 1);
    CHECK_STR(time_local(a, 1796724000000, "%H:%M%:z"), S("15:45+05:45"));
    setenv("TZ", "EST5", 1);
    CHECK_STR(time_local(a, 1796724000000, "%:z"), S("-05:00"));
    arena_free(a);
}

TEST(clock) {
    clock_set_for_test(true, 42);
    CHECK_INT(now_ms(), 42);
    clock_set_for_test(false, 0);
    CHECK(now_ms() > 1700000000000);
    int64_t before = mono_ms();
    sleep_ms(20);
    CHECK(mono_ms() - before >= 19);
}

TEST(ids) {
    Arena *a = arena_new();
    Str last = id_new(a, "preq_");
    CHECK_INT(last.len, 5 + 32);
    CHECK(str_starts(last, S("preq_")));
    for (int i = 0; i < 20000; i++) {
        Str next = id_new(a, "preq_");
        if (str_cmp(last, next) >= 0 || next.ptr[5 + 12] != '7' || !strchr("89ab", next.ptr[5 + 16]))
            CHECK_FAILED("bad id %.*s after %.*s", STR_ARG(next), STR_ARG(last));
        last = next;
    }
    // Also when the clock goes back.
    clock_set_for_test(true, 1000);
    CHECK(str_cmp(last, id_new(a, "preq_")) < 0);
    clock_set_for_test(false, 0);

    ids_set_for_test(true);
    CHECK_STR(id_new(a, "a_"), S("a_00000000000000000000000000000001"));
    CHECK_STR(id_new(a, "a_"), S("a_00000000000000000000000000000002"));
    CHECK_STR(id_new(a, "b_"), S("b_00000000000000000000000000000001"));
    ids_set_for_test(true);
    CHECK_STR(id_new(a, "a_"), S("a_00000000000000000000000000000001"));
    ids_set_for_test(false);

    Str u = uuid4(a);
    CHECK_INT(u.len, 36);
    CHECK(u.ptr[8] == '-' && u.ptr[13] == '-' && u.ptr[14] == '4' && u.ptr[18] == '-' && u.ptr[23] == '-');
    CHECK(!str_eq(u, uuid4(a)));
    arena_free(a);
}

// Runs fn with stdout in a file and returns what was written.
static Str captured(Arena *a, void (*fn)(void)) {
    Str dir = temp_dir(a, "physical-os-test-"), file = path_join(a, dir, S("out"));
    fflush(stdout);
    int old = dup(STDOUT_FILENO);
    int fd = open(str_c(a, file), O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
    if (old < 0 || fd < 0) die("cannot redirect stdout");
    dup2(fd, STDOUT_FILENO);
    fn();
    dup2(old, STDOUT_FILENO);
    close(fd);
    close(old);
    Str text = {};
    Err err = {};
    CHECK(file_read(a, file, SIZE_MAX, &text, &err));
    CHECK(remove_tree(a, dir, &err));
    return text;
}

static void say(void) {
    log_at(LOG_INFO, "physical_server::serve", "listening addr=%s", "127.0.0.1:1");
    log_at(LOG_ERROR, "t", "a \"q\"\n%c", 1);
    log_at(LOG_DEBUG, "t", "quiet");
}

TEST(logging) {
    Arena *a = arena_new();
    clock_set_for_test(true, 1796724000123);
    unsetenv("RUST_LOG");
    unsetenv("PHYSICAL_LOG_JSON");
    log_init();
    CHECK_STR(captured(a, say),
              S("2026-12-08T10:00:00.123000Z  INFO physical_server::serve: listening addr=127.0.0.1:1\n"
                "2026-12-08T10:00:00.123000Z ERROR t: a \"q\"\n\x01\n"));
    setenv("PHYSICAL_LOG_JSON", "1", 1);
    setenv("RUST_LOG", "error", 1);
    log_init();
    CHECK_STR(captured(a, say), S("{\"timestamp\":\"2026-12-08T10:00:00.123000Z\",\"level\":\"ERROR\","
                                  "\"fields\":{\"message\":\"a \\\"q\\\"\\n\\u0001\"},\"target\":\"t\"}\n"));
    setenv("RUST_LOG", "hyper=warn,DEBUG", 1);
    log_init();
    CHECK(str_has(captured(a, say), S("quiet")));
    setenv("RUST_LOG", "off", 1);
    log_init();
    CHECK_STR(captured(a, say), S(""));
    unsetenv("RUST_LOG");
    unsetenv("PHYSICAL_LOG_JSON");
    log_init();
    clock_set_for_test(false, 0);
    arena_free(a);
}

// The installed server on macOS and Windows writes its log to a file, which starts anew when it is full.
enum { LOG_LINES = 150, LOG_LINE = 100 * 1000 };
PROCESS(logs_much) {
    Err err = {};
    if (!log_to_file(a, args->items[0], &err)) return 2;
    log_init();
    puts("printed"); // what is only printed goes there too
    fflush(stdout);
    char *filler = arena_alloc(a, LOG_LINE + 1);
    memset(filler, 'x', LOG_LINE);
    filler[LOG_LINE] = 0;
    for (int i = 0; i < LOG_LINES; i++) log_at(LOG_INFO, "t", "line %d %s", i, filler);
    return 0;
}

TEST(log_file) {
    Arena *a = arena_new();
    Str dir = temp_dir(a, "log"), path = path_join(a, dir, S("not yet there/server.log"));
    StrList args = {};
    list_push(a, &args, path);
    Err err = {};
    for (int round = 1; round <= 2; round++) { // the second goes on in the file of the first
        Proc p = process_start(a, "logs_much", args, FD_INHERIT);
        CHECK_INT(process_end(&p, 60000), 0);
        Str now, old;
        REQUIRE(file_read(a, path, SIZE_MAX, &now, &err));
        REQUIRE(file_read(a, str_fmt(a, "%.*s.old", STR_ARG(path)), SIZE_MAX, &old, &err));
        size_t limit = 10 << 20;
        CHECK(old.len > limit && old.len < limit + 2 * LOG_LINE);
        CHECK(now.len > LOG_LINE && now.len <= limit);
        if (round == 1) CHECK(str_starts(old, S("printed\n")));
        // Nothing is lost at the change: the new file starts with the line after the last one of the old file.
        CHECK(str_ends(now, S("x\n")) && str_has(now, str_fmt(a, " line %d x", LOG_LINES - 1)));
        ptrdiff_t at = str_find(now, S(" line "));
        REQUIRE(at >= 0);
        Str rest = str_from_pos(now, (size_t)at + 6), first;
        REQUIRE(str_next_word(&rest, &first));
        uint64_t number = 0;
        REQUIRE(str_to_u64(first, &number));
        CHECK(str_has(old, str_fmt(a, " line %llu x", (unsigned long long)(number + LOG_LINES - 1) % LOG_LINES)));
    }
    remove_tree(a, dir, nullptr);
    arena_free(a);
}

TEST(environment) {
#ifndef _WIN32 // whose C runtime takes an empty value as none
    setenv("PHYSICAL_TEST_EMPTY", "", 1);
    CHECK_STR(env_get("PHYSICAL_TEST_EMPTY"), S(""));
#endif
    CHECK(!str_is_some(env_get("PHYSICAL_TEST_UNSET")));
}

TEST_MAIN
