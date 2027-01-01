// Two processes that compete for the locks of a store.
#include "sims/internal.h"
#include "test.h"

#include <fcntl.h>
#include <unistd.h>

PROCESS(reads_while_we_read) {
    SimStore store = {args->items[0]};
    Err err = {};
    int fd;
    if (sim_lock(a, &store, S("gmsh"), false, &fd, &err) != LOCK_TAKEN) return 2;
    close(fd);
    return sim_lock(a, &store, S("gmsh"), true, &fd, &err) == LOCK_BUSY ? 0 : 3;
}

// Waits out the lock only when it is let go within the retry time, which it is not.
PROCESS(reads_while_we_write) {
    SimStore store = {args->items[0]};
    Err err = {};
    int fd;
    return sim_lock(a, &store, S("gmsh"), false, &fd, &err) == LOCK_BUSY && err.kind == SIM_BUSY ? 0 : 2;
}

TEST(sim_lock_between_processes) {
    Arena *a = arena_new();
    SimStore store = {temp_dir(a, "sim-locks")};
    Err err = {};
    int fd;
    StrList root = {};
    list_push(a, &root, store.root);
    REQUIRE(sim_lock(a, &store, S("gmsh"), false, &fd, &err) == LOCK_TAKEN);
    Proc child = process_start(a, "reads_while_we_read", root, FD_INHERIT);
    CHECK_INT(process_end(&child, -1), 0);
    close(fd);
    REQUIRE(sim_lock(a, &store, S("gmsh"), true, &fd, &err) == LOCK_TAKEN);
    child = process_start(a, "reads_while_we_write", root, FD_INHERIT);
    CHECK_INT(process_end(&child, -1), 0);
    close(fd);
    remove_tree(a, store.root, nullptr);
    arena_free(a);
}

enum { PROCESSES = 4, ROUNDS = 40 };

// Each process counts up a number in a file under the gate; without it, updates would be lost.
PROCESS(counts_up) {
    SimStore store = {args->items[0]};
    Str counter = path_join(a, store.root, S("count"));
    for (int i = 0; i < ROUNDS; i++) {
        int gate;
        Str text;
        uint64_t n;
        Err err = {};
        if (!runs_gate(a, &store, &gate, &err) || !file_read(a, counter, 100, &text, &err) || !str_to_u64(text, &n) ||
            !file_write(a, counter, str_fmt(a, "%llu", (unsigned long long)n + 1), 0644, &err))
            return 1;
        close(gate);
    }
    return 0;
}

TEST(runs_gate_between_processes) {
    Arena *a = arena_new();
    SimStore store = {temp_dir(a, "sim-gate")};
    Err err = {};
    REQUIRE(sim_store_prepare(a, &store, &err));
    Str counter = path_join(a, store.root, S("count"));
    REQUIRE(file_write(a, counter, S("0"), 0644, &err));
    StrList root = {};
    list_push(a, &root, store.root);
    Proc children[PROCESSES];
    for (int p = 0; p < PROCESSES; p++) children[p] = process_start(a, "counts_up", root, FD_INHERIT);
    for (int p = 0; p < PROCESSES; p++) CHECK_INT(process_end(&children[p], -1), 0);
    Str text;
    REQUIRE(file_read(a, counter, 100, &text, &err));
    CHECK_STR(text, str_fmt(a, "%d", PROCESSES * ROUNDS));
    remove_tree(a, store.root, nullptr);
    arena_free(a);
}

TEST_MAIN
