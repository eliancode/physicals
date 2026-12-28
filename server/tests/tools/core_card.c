// The card's token: nothing changes state without it, whatever the request looks like.
#include "test.h"
#include "tools/_core_kit.h"

#define TOKEN "5f0c6a1d9e2b4c7f8a3d5e6b1c9f0a2d4e7b8c1f3a5d6e9b0c2f4a6d8e1b3c5f"

static const char *const buttons[] = {"/viewer/queue/start", "/viewer/queue/reorder", "/viewer/queue/remove",
                                      "/viewer/queue/unschedule"};

typedef struct State {
    Str queue;
    size_t starts, scheduled;
} State;

// What a click could change: the queue and its order, scheduled starts, and what was sent to the printer.
static State state_of(Kit *k) {
    QueueView view = {};
    print_queue(k->printing, k->a, &view);
    Buf ids = {};
    list_for(const PrintRequest, r, &view.queue) {
        buf_str(&ids, r->id);
        buf_char(&ids, ' ');
    }
    FakeStartList starts = {};
    fake_starts(k->printer, k->a, &starts);
    return (State){buf_take(&ids, k->a), starts.len, view.scheduled.len};
}

static void unchanged(Kit *k, State before) {
    State now = state_of(k);
    CHECK_STR(now.queue, before.queue);
    CHECK_INT(now.starts, before.starts);
    CHECK_INT(now.scheduled, before.scheduled);
}

// A body every button understands, with `token` as given (JSON text; null: no token at all).
static Str body_of(Kit *k, const char *token, Str first, Str second) {
    Str field = token ? str_fmt(k->a, "\"token\":%s,", token) : S("");
    return str_fmt(k->a,
                   "{%.*s\"request_id\":\"%.*s\",\"bed_clear\":true,\"filament_loaded\":true,"
                   "\"order\":[\"%.*s\",\"%.*s\"],\"device_id\":\"dev_one\"}",
                   STR_ARG(field), STR_ARG(second), STR_ARG(second), STR_ARG(first));
}

static Router *routes(Kit *k, const char *token) {
    Router *r = router_new(k->a);
    card_routes(r, k->printing, k->devices, str_from(token));
    return r;
}

TEST(no_button_works_without_the_token) {
    Kit *k = kit_new();
    Router *r = routes(k, TOKEN);
    Str first = kit_file(k, "one").id, second = kit_file(k, "two").id;
    print_stage_queue(k->printing);
    State before = state_of(k);
    static const char *const wrong[] = {nullptr,
                                        "\"\"",
                                        "\"x\"",
                                        "\"5f0c6a1d\"",
                                        "\"" TOKEN "0\"",
                                        "\"0" TOKEN "\"",
                                        "\"" TOKEN TOKEN "\"",
                                        "\"5F0C6A1D9E2B4C7F8A3D5E6B1C9F0A2D4E7B8C1F3A5D6E9B0C2F4A6D8E1B3C5F\"",
                                        "\"5f0c6a1d9e2b4c7f8a3d5e6b1c9f0a2d4e7b8c1f3a5d6e9b0c2f4a6d8e1b3c5e\"",
                                        "\"" TOKEN "\\u0000\"",
                                        "null",
                                        "0",
                                        "true",
                                        "[\"" TOKEN "\"]"};
    for (size_t i = 0; i < COUNT_OF(wrong); i++) {
        for (size_t b = 0; b < COUNT_OF(buttons); b++) {
            test_context = str_c(k->a, str_fmt(k->a, "%s %s", buttons[b], wrong[i] ? wrong[i] : "(no token)"));
            HttpRes res = kit_http(k, r, "POST", buttons[b], "application/json", body_of(k, wrong[i], first, second));
            CHECK(res.status == 403 || res.status == 400);
            unchanged(k, before);
        }
    }
    static const char *const reads[] = {"/viewer/queue", "/viewer/queue?token=", "/viewer/queue?token=x",
                                        "/viewer/queue?token=" TOKEN "0",
                                        "/viewer/queue/print?device_id=dev_one&token=x"};
    for (size_t i = 0; i < COUNT_OF(reads); i++) {
        test_context = reads[i];
        HttpRes res = kit_http(k, r, "GET", reads[i], nullptr, S(""));
        CHECK_INT(res.status, 403);
        CHECK(!str_has(res.body, first));
    }
    kit_free(k);
}

TEST(an_empty_token_lets_nothing_through) {
    Kit *k = kit_new();
    Router *r = routes(k, "");
    Str first = kit_file(k, "one").id, second = kit_file(k, "two").id;
    State before = state_of(k);
    for (size_t b = 0; b < COUNT_OF(buttons); b++) {
        test_context = buttons[b];
        HttpRes res = kit_http(k, r, "POST", buttons[b], "application/json", body_of(k, "\"\"", first, second));
        CHECK_INT(res.status, 403);
        unchanged(k, before);
    }
    CHECK_INT(kit_http(k, r, "GET", "/viewer/queue?token=", nullptr, S("")).status, 403);
    kit_free(k);
}

// A form or a plain-text post needs no preflight, so a page of another origin could send one without asking.
TEST(a_click_needs_a_json_content_type) {
    Kit *k = kit_new();
    Router *r = routes(k, TOKEN);
    Str first = kit_file(k, "one").id, second = kit_file(k, "two").id;
    print_stage_queue(k->printing);
    State before = state_of(k);
    static const char *const types[] = {nullptr, "text/plain", "application/x-www-form-urlencoded",
                                        "multipart/form-data"};
    for (size_t i = 0; i < COUNT_OF(types); i++)
        for (size_t b = 0; b < COUNT_OF(buttons); b++) {
            HttpRes res = kit_http(k, r, "POST", buttons[b], types[i], body_of(k, "\"" TOKEN "\"", first, second));
            CHECK_INT(res.status, 415);
            unchanged(k, before);
        }
    kit_free(k);
}

TEST(a_start_needs_the_person_to_say_the_bed_is_clear) {
    Kit *k = kit_new();
    Router *r = routes(k, TOKEN);
    Str id = kit_file(k, "one").id;
    print_stage_queue(k->printing);
    static const char *const said[] = {"\"bed_clear\":false,\"filament_loaded\":true",
                                       "\"bed_clear\":true,\"filament_loaded\":false", "\"filament_loaded\":true",
                                       "\"bed_clear\":\"true\",\"filament_loaded\":true",
                                       "\"bed_clear\":1,\"filament_loaded\":1"};
    for (size_t i = 0; i < COUNT_OF(said); i++) {
        test_context = said[i];
        Str body = str_fmt(k->a, "{\"token\":\"" TOKEN "\",\"request_id\":\"%.*s\",%s}", STR_ARG(id), said[i]);
        HttpRes res = kit_http(k, r, "POST", "/viewer/queue/start", "application/json", body);
        CHECK(res.status == 409 || res.status == 400);
        CHECK_INT(state_of(k).starts, 0);
    }
    Str body = str_fmt(k->a,
                       "{\"token\":\"" TOKEN "\",\"request_id\":\"%.*s\",\"bed_clear\":true,"
                       "\"filament_loaded\":true}",
                       STR_ARG(id));
    test_context = "both said";
    CHECK_INT(kit_http(k, r, "POST", "/viewer/queue/start", "application/json", body).status, 200);
    CHECK_INT(state_of(k).starts, 1);
    kit_free(k);
}

// Bodies and queries that are cut off or changed: an answer every time, and no state changes without the token.
TEST(broken_requests_change_nothing) {
    Kit *k = kit_new();
    Router *r = routes(k, TOKEN);
    Str first = kit_file(k, "one").id, second = kit_file(k, "two").id;
    print_stage_queue(k->printing);
    State before = state_of(k);
    Str good = body_of(k, "\"" TOKEN "x\"", first, second);
    Arena *a = k->a;
    static const char marks[] = "{}[]\",:\\0 \xff";
    for (size_t at = 0; at < good.len; at += 3) {
        Str cut = str_sub(good, 0, at);
        Str changed = str_dup(a, good);
        ((char *)changed.ptr)[at] = marks[at % (sizeof marks - 1)];
        for (size_t b = 0; b < COUNT_OF(buttons); b++) {
            CHECK(kit_http(k, r, "POST", buttons[b], "application/json", cut).status >= 400);
            CHECK(kit_http(k, r, "POST", buttons[b], "application/json", changed).status >= 400);
        }
        char *target =
            str_c(a, str_fmt(a, "/viewer/queue?token=%.*s%%%c&request_id=%%ff", STR_ARG(cut), marks[at % 5]));
        CHECK(kit_http(k, r, "GET", target, nullptr, S("")).status >= 400);
    }
    unchanged(k, before);
    kit_free(k);
}

TEST_MAIN
