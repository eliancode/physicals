// Two processes that compete for the locks of a store.
#include "sims/internal.h"
#include "test.h"

#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

TEST(sim_lock_between_processes) {
    Arena *a = arena_new();
    SimStore store = {temp_dir(a, "sim-locks")};
    Err err = {};
    int fd, other;
    REQUIRE(sim_lock(a, &store, S("gmsh"), false, &fd, &err) == LOCK_TAKEN);
    pid_t child = fork();
    if (child == 0) {
        bool ok = sim_lock(a, &store, S("gmsh"), false, &other, &err) == LOCK_TAKEN;
        close(other);
        ok = ok && sim_lock(a, &store, S("gmsh"), true, &other, &err) == LOCK_BUSY;
        _exit(ok ? 0 : 1);
    }
    int status;
    REQUIRE(waitpid(child, &status, 0) == child);
    CHECK_INT(WEXITSTATUS(status), 0);
    close(fd);
    REQUIRE(sim_lock(a, &store, S("gmsh"), true, &fd, &err) == LOCK_TAKEN);
    child = fork();
    if (child == 0) {
        // Waits out the parent's lock only when it is let go within the retry time, which it is not.
        bool ok = sim_lock(a, &store, S("gmsh"), false, &other, &err) == LOCK_BUSY && err.kind == SIM_BUSY;
        _exit(ok ? 0 : 1);
    }
    REQUIRE(waitpid(child, &status, 0) == child);
    CHECK_INT(WEXITSTATUS(status), 0);
    close(fd);
    remove_tree(a, store.root, nullptr);
    arena_free(a);
}

// Each process counts up a number in a file under the gate; without it, updates would be lost.
TEST(runs_gate_between_processes) {
    Arena *a = arena_new();
    SimStore store = {temp_dir(a, "sim-gate")};
    Err err = {};
    REQUIRE(sim_store_prepare(a, &store, &err));
    Str counter = path_join(a, store.root, S("count"));
    REQUIRE(file_write(a, counter, S("0"), 0644, &err));
    enum { PROCESSES = 4, ROUNDS = 40 };
    pid_t children[PROCESSES];
    for (int p = 0; p < PROCESSES; p++) {
        children[p] = fork();
        if (children[p] != 0) continue;
        for (int i = 0; i < ROUNDS; i++) {
            int gate;
            Str text;
            uint64_t n;
            if (!runs_gate(a, &store, &gate, &err) || !file_read(a, counter, 100, &text, &err) ||
                !str_to_u64(text, &n) ||
                !file_write(a, counter, str_fmt(a, "%llu", (unsigned long long)n + 1), 0644, &err))
                _exit(1);
            close(gate);
        }
        _exit(0);
    }
    for (int p = 0; p < PROCESSES; p++) {
        int status = 1;
        CHECK(waitpid(children[p], &status, 0) == children[p] && status == 0);
    }
    Str text;
    REQUIRE(file_read(a, counter, 100, &text, &err));
    CHECK_STR(text, str_fmt(a, "%d", PROCESSES * ROUNDS));
    remove_tree(a, store.root, nullptr);
    arena_free(a);
}

TEST_MAIN
