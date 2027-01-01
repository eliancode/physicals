// For tests that write parts: cad.h with its call macros, and catching the messages it ends a build with.
#pragma once
#include "test.h"
// cad.h before internal.h, which leaves the call macros out.
#include "cad/cad.h"
#include "cad/internal.h"
#include <math.h>
#include <setjmp.h>

static jmp_buf failed_jump, test_jump;
static bool expecting;
static Str failed_message;
static int failed_line;

static void on_failed(CadAt at, Str message) {
    failed_message = message;
    failed_line = at.line;
    longjmp(expecting ? failed_jump : test_jump, 1);
}

[[gnu::constructor]] static void cad_for_tests(void) {
    cad_arena = arena_new();
    cad_failed = on_failed;
}

// The statement must end the build with a message that has `words` in it.
#define FAILS(statement, words)                                                                                        \
    do {                                                                                                               \
        test_checks++;                                                                                                 \
        expecting = true;                                                                                              \
        if (!setjmp(failed_jump)) {                                                                                    \
            (void)(statement);                                                                                         \
            CHECK_FAILED("no error from %s", #statement);                                                                    \
        } else if (!str_has(failed_message, str_from(words))) {                                                        \
            CHECK_FAILED("%s\n   got  %.*s\n   want %s", #statement, STR_ARG(failed_message), (words));                      \
        }                                                                                                              \
        expecting = false;                                                                                             \
    } while (0)

// A test that writes parts: a message outside FAILS ends it and is a failure, not a longjmp into nowhere.
#define CAD_TEST(name_)                                                                                                \
    static void body_##name_(void);                                                                                    \
    TEST(name_) {                                                                                                      \
        expecting = false;                                                                                             \
        if (setjmp(test_jump))                                                                                         \
            CHECK_FAILED("unexpected error on line %d: %.*s", failed_line, STR_ARG(failed_message));                         \
        else                                                                                                           \
            body_##name_();                                                                                            \
    }                                                                                                                  \
    static void body_##name_(void)

#define CHECK_NEAR(got, want, within)                                                                                  \
    do {                                                                                                               \
        double g_ = (got), w_ = (want);                                                                                \
        test_checks++;                                                                                                 \
        if (!(fabs(g_ - w_) <= (within))) CHECK_FAILED("%s: got %.9g, want %.9g", #got, g_, w_);                             \
    } while (0)

#define CHECK_BOUNDS(shape, x0, y0, z0, x1, y1, z1)                                                                    \
    do {                                                                                                               \
        Bounds b_ = bounds(shape);                                                                                     \
        double got_[6] = {b_.min.x, b_.min.y, b_.min.z, b_.max.x, b_.max.y, b_.max.z};                                 \
        double want_[6] = {x0, y0, z0, x1, y1, z1};                                                                    \
        test_checks++;                                                                                                 \
        for (int i_ = 0; i_ < 6; i_++)                                                                                 \
            if (!(fabs(got_[i_] - want_[i_]) <= 1e-4)) {                                                               \
                CHECK_FAILED("%s: bounds %g %g %g .. %g %g %g", #shape, got_[0], got_[1], got_[2], got_[3], got_[4],         \
                       got_[5]);                                                                                       \
                break;                                                                                                 \
            }                                                                                                          \
    } while (0)
