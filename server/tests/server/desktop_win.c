// The question as Windows shows it: only a press of the button counts. The dialog is on the screen for a moment.
#include "win/win.h"
// clang-format off: win.h has to come before anything that includes <windows.h>
#include "server/server.h"
#include "test.h"
// clang-format on
#include <commctrl.h>

typedef enum Act { PRESS, CLOSE, ENTER, ESCAPE, CANCEL } Act;

typedef struct Person {
    Act act;
    Cancel *cancel;
    atomic_bool saw;
} Person;

static void person(void *arg) {
    Person *p = arg;
    HWND window = nullptr;
    for (int i = 0; i < 200 && !window; i++) {
        sleep_ms(50);
        window = FindWindowW(L"#32770", L"Physical tools");
    }
    p->saw = window != nullptr;
    sleep_ms(300); // the dialog is there before it takes messages
    switch (p->act) {
    case PRESS: PostMessageW(window, TDM_CLICK_BUTTON, 101, 0); break;
    case CLOSE: PostMessageW(window, WM_CLOSE, 0, 0); break;
    case ENTER:
        PostMessageW(window, WM_KEYDOWN, VK_RETURN, 0);
        PostMessageW(window, WM_COMMAND, IDOK, 0);
        break;
    case ESCAPE: PostMessageW(window, WM_COMMAND, IDCANCEL, 0); break;
    case CANCEL: break;
    }
    // Keys go to whichever window has the keyboard, so these two may leave it open. That is no press either.
    if (p->act == ENTER || p->act == ESCAPE) sleep_ms(1000);
    if (p->act != PRESS && p->act != CLOSE) cancel_fire(p->cancel);
}

TEST(only_the_button_starts_a_print) {
    static const char *const names[] = {"press", "close", "enter", "escape", "cancel"};
    for (int act = PRESS; act <= CANCEL; act++) {
        test_context = names[act];
        Arena *a = arena_new();
        Person p = {.act = (Act)act, .cancel = cancel_new()};
        Thread *t = thread_start("person", person, &p);
        Desktop d = desktop_system();
        StrPair button = {S("start"), S("Bed clear, print now")};
        Str said = d.ask(d.ctx, a, S("Finished: Pencil <1>"), S("Next: Egg & cup (30 min)\nClear the bed."), &button, 1,
                         p.cancel);
        thread_join(t);
        CHECK(p.saw);
        CHECK_STR(said, act == PRESS ? S("start") : STR_NONE);
        cancel_unref(p.cancel);
        arena_free(a);
    }
}

TEST(text_that_cannot_be_shown_is_not_a_press) {
    Arena *a = arena_new();
    Desktop d = desktop_system();
    StrPair button = {S("start"), S("Go")};
    CHECK_STR(d.ask(d.ctx, a, (Str){"a\0b", 3}, S("b"), &button, 1, nullptr), STR_NONE);
    arena_free(a);
}

TEST_MAIN
