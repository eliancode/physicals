// URLs, percent-encoding and header lists.
#include "net/internal.h"
#include "test.h"

TEST(parses_urls) {
    static const struct {
        const char *text, *scheme, *host, *path;
        int port;
    } cases[] = {
        {"http://example.test", "http", "example.test", "/", 80},
        {"HTTPS://Example.Test/A/B?c=D#e", "https", "example.test", "/A/B?c=D", 443},
        {" http://127.0.0.1:7/ ", "http", "127.0.0.1", "/", 7},
        {"http://[::1]:8080/x", "http", "::1", "/x", 8080},
        {"http://[fe80::1]", "http", "fe80::1", "/", 80},
        {"ws://h/s", "ws", "h", "/s", 80},
        {"wss://h:", "wss", "h", "/", 443},
        {"mqtt://h:1883", "mqtt", "h", "/", 1883},
        {"http://h?x=1", "http", "h", "/?x=1", 80},
        {"http://h#f", "http", "h", "/", 80},
        {"http://h/a b\xc3\xa9%20", "http", "h", "/a%20b%C3%A9%20", 80},
    };
    Arena *a = arena_new();
    for (size_t i = 0; i < COUNT_OF(cases); i++) {
        test_context = cases[i].text;
        Url u;
        Err err = {};
        if (!url_parse(a, str_from(cases[i].text), &u, &err)) {
            CHECK_FAILED("%.*s", STR_ARG(err.msg));
            continue;
        }
        CHECK_STR(u.scheme, str_from(cases[i].scheme));
        CHECK_STR(u.host, str_from(cases[i].host));
        CHECK_STR(u.path, str_from(cases[i].path));
        CHECK_INT(u.port, cases[i].port);
    }
    static const char *const bad[] = {
        "",           "h",           "//h/x",          "://h",         "http://",       "http:///x",
        "http://:80", "http://h:x",  "http://h:65536", "http://h:+1",  "http://[::1",   "http://[::1]x",
        "http://a b", "http://h\\x", "http://h/\nx",   "http://h/\tx", "http://user@h", "http://\xc3\xa9.test"};
    for (size_t i = 0; i < COUNT_OF(bad); i++) {
        test_context = bad[i];
        Url u;
        Err err = {};
        CHECK(!url_parse(a, str_from(bad[i]), &u, &err));
        CHECK(err.msg.len > 0);
    }
    // Messages do not repeat what may be secret.
    Url u;
    Err err = {};
    CHECK(!url_parse(a, S("http://h:x/?token=SECRET"), &u, &err));
    CHECK(!str_has(err.msg, S("SECRET")));
    CHECK(!url_parse(a, S("http://me:SECRET@h/"), &u, &err));
    CHECK(!str_has(err.msg, S("SECRET")));
    arena_free(a);
}

TEST(encodes_and_decodes) {
    Arena *a = arena_new();
    CHECK_STR(url_decode(a, S("a%20b+c%2Fd%c3%a9"), false), S("a b+c/d\xc3\xa9"));
    CHECK_STR(url_decode(a, S("a+b%2B"), true), S("a b+"));
    CHECK_STR(url_decode(a, S(""), true), S(""));
    CHECK_STR(url_decode(a, S("%00"), false), ((Str){"\0", 1}));
    static const char *const bad[] = {"%", "%2", "a%", "%g0", "%0g", "%%41", "%ff", "%c3"};
    for (size_t i = 0; i < COUNT_OF(bad); i++) {
        test_context = bad[i];
        CHECK(!str_is_some(url_decode(a, str_from(bad[i]), false)));
    }
    test_context = "all bytes";
    char all[128];
    for (int i = 0; i < 128; i++) all[i] = (char)i;
    Str text = {all, sizeof all};
    CHECK_STR(url_decode(a, url_encode(a, text), false), text);
    CHECK_STR(url_encode(a, S("aZ9-._~ /?&=\xc3\xa9")), S("aZ9-._~%20%2F%3F%26%3D%C3%A9"));
    arena_free(a);
}

TEST(keeps_headers) {
    Arena *a = arena_new();
    Headers h = {};
    CHECK(!str_is_some(header_get(&h, "x")));
    header_set(a, &h, "X-One", S("1"));
    list_push(a, &h, ((Header){S("x-one"), S("again")}));
    header_set(a, &h, "Two", S(""));
    CHECK_STR(header_get(&h, "x-ONE"), S("1"));
    CHECK_STR(header_get(&h, "two"), S(""));
    header_set(a, &h, "x-one", S("2"));
    CHECK_INT(h.len, 2);
    CHECK_STR(h.items[0].name, S("X-One"));
    CHECK_STR(header_get(&h, "x-one"), S("2"));
    header_set(a, &h, "connection", S("Keep-Alive, Upgrade"));
    CHECK(http_has_token(&h, "Connection", "upgrade"));
    CHECK(!http_has_token(&h, "Connection", "close"));
    CHECK(!http_has_token(&h, "Connection", "keep"));
    Str name, value;
    CHECK(http_header_line(S("A:  b c \t"), &name, &value));
    CHECK_STR(name, S("A"));
    CHECK_STR(value, S("b c"));
    static const char *const bad[] = {"A", ": x", "A : x", " A: x", "A\t: x", "A: x\ry", "A: x\x01", "A: \x7f"};
    for (size_t i = 0; i < COUNT_OF(bad); i++) CHECK(!http_header_line(str_from(bad[i]), &name, &value));
    bool has;
    uint64_t length;
    Headers lengths = {};
    CHECK(http_content_length(&lengths, &has, &length) && !has);
    list_push(a, &lengths, ((Header){S("Content-Length"), S("18446744073709551615")}));
    CHECK(http_content_length(&lengths, &has, &length) && has && length == UINT64_MAX);
    list_push(a, &lengths, ((Header){S("content-length"), S("1")}));
    CHECK(!http_content_length(&lengths, &has, &length));
    static const char *const odd[] = {"", "+1", "-1", "1 ", "0x1", "1,1", "18446744073709551616"};
    for (size_t i = 0; i < COUNT_OF(odd); i++) {
        lengths.len = 0;
        list_push(a, &lengths, ((Header){S("content-length"), str_from(odd[i])}));
        CHECK(!http_content_length(&lengths, &has, &length));
    }
    arena_free(a);
}

TEST_MAIN
