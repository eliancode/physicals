// The memory of the physical world: one observation per line, hand edits survived.
#include "test.h"
#include "tools/_core_kit.h"

#include <stdlib.h>

static Str memory_path(Kit *k) { return path_join(k->a, k->dir, S("memory.jsonl")); }

TEST(a_missing_memory_is_empty_and_lines_round_trip) {
    Kit *k = kit_new();
    WorldLog *w = world_new(memory_path(k));
    ObservationList all = {};
    Err err = {};
    REQUIRE(world_read(w, k->a, &all, &err));
    CHECK_INT(all.len, 0);

    Observation o = {};
    observation_init(k->a, &o, BY_AGENT, OBS_OBJECT, S("a hook \"A\"\nsecond line"));
    CHECK(str_starts(o.id, S("obs_")));
    CHECK(o.at > 0);
    o.project = S("/home/x/project");
    REQUIRE(world_append(w, k->a, &o, &err));
    Str text;
    REQUIRE(file_read(k->a, memory_path(k), 1 << 20, &text, &err));
    CHECK_STR(text, str_fmt(k->a,
                            "{\"id\":\"%.*s\",\"at\":%lld,\"by\":\"agent\",\"kind\":\"object\",\"text\":"
                            "\"a hook \\\"A\\\"\\nsecond line\",\"project\":\"/home/x/project\"}\n",
                            STR_ARG(o.id), (long long)o.at));

    // What a person typed in by hand, and what they broke doing it.
    static const char *const lines[] = {
        "",
        "not json",
        "{}",
        "[1]",
        "{\"id\":\"obs_1\"}",
        ("{\"id\":\"obs_2\",\"at\":1,\"by\":\"server\",\"kind\":\"print\","
         "\"text\":\"kept\",\"unknown\":1}"),
        "{\"id\":\"obs_3\",\"at\":1,\"by\":\"nobody\",\"kind\":\"print\",\"text\":\"\"}",
        "\xff\xfe"};
    for (size_t i = 0; i < COUNT_OF(lines); i++)
        REQUIRE(file_append(k->a, memory_path(k), str_fmt(k->a, "%s\n", lines[i]), &err));
    REQUIRE(world_read(w, k->a, &all, &err));
    REQUIRE(all.len == 2);
    CHECK_STR(all.items[0].text, o.text);
    CHECK_STR(all.items[0].project, o.project);
    CHECK(!str_is_some(all.items[0].thread_id));
    CHECK_STR(all.items[1].text, S("kept"));
    CHECK_INT(all.items[1].by, BY_SERVER);

    // A line cut off anywhere costs that line only.
    Str whole;
    REQUIRE(file_read(k->a, memory_path(k), 1 << 20, &whole, &err));
    for (size_t at = 0; at < 200 && at < whole.len; at++) {
        REQUIRE(file_write_atomic(k->a, memory_path(k), str_sub(whole, 0, at), 0600, &err));
        CHECK(world_read(w, k->a, &all, &err) && all.len <= 1);
    }
    world_free(w);
    kit_free(k);
}

typedef struct Writer {
    WorldLog *w;
    int failures;
} Writer;

static void write_many(void *arg) {
    Writer *writer = arg;
    Arena *a = arena_new();
    char *filled = arena_alloc(a, 20000);
    memset(filled, 'x', 20000);
    Str long_text = {filled, 20000};
    for (int i = 0; i < 20; i++) {
        Observation o = {};
        Err err = {};
        observation_init(a, &o, BY_SERVER, OBS_OTHER, long_text);
        if (!world_append(writer->w, a, &o, &err)) writer->failures++;
    }
    arena_free(a);
}

TEST(writers_never_interleave) {
    Kit *k = kit_new();
    WorldLog *w = world_new(memory_path(k));
    Writer writers[6];
    Thread *threads[6];
    for (int i = 0; i < 6; i++) {
        writers[i] = (Writer){.w = w};
        threads[i] = thread_start("writer", write_many, &writers[i]);
    }
    for (int i = 0; i < 6; i++) {
        thread_join(threads[i]);
        CHECK_INT(writers[i].failures, 0);
    }
    ObservationList all = {};
    Err err = {};
    REQUIRE(world_read(w, k->a, &all, &err));
    CHECK_INT(all.len, 120);
    world_free(w);
    kit_free(k);
}

TEST_MAIN
