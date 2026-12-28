#include "base/text.h"
#include "test.h"

// The events of a document as one line: <name a=v> </name> <name/> 'text' and then $ (end), $n (end, n open) or !.
static Str trace(Arena *a, Str src) {
    Xml x;
    xml_open(&x, a, src);
    Buf b = {};
    for (;;) {
        XmlEvent e = xml_next(&x);
        switch (e) {
        case XML_START:
        case XML_EMPTY:
            buf_fmt(&b, "<%.*s", STR_ARG(x.name));
            list_for(XmlAttr, at, &x.attrs) buf_fmt(&b, " %.*s=%.*s", STR_ARG(at->name), STR_ARG(at->value));
            buf_str(&b, e == XML_EMPTY ? S("/>") : S(">"));
            break;
        case XML_END: buf_fmt(&b, "</%.*s>", STR_ARG(x.name)); break;
        case XML_TEXT: buf_fmt(&b, "'%.*s'", STR_ARG(x.text)); break;
        case XML_EOF:
            buf_char(&b, '$');
            if (x.depth) buf_fmt(&b, "%d", x.depth);
            return buf_take(&b, a);
        case XML_ERROR:
            buf_char(&b, '!');
            CHECK(x.err.msg.len > 0);
            CHECK_INT(xml_next(&x), XML_ERROR);
            return buf_take(&b, a);
        }
    }
}

typedef struct Case {
    const char *xml, *events;
} Case;
static const Case cases[] = {
    {"", "$"},
    {"<a></a>", "<a></a>$"},
    {"<a/>", "<a/>$"},
    {"<a />", "<a/>$"},
    {"<a  ></a  >", "<a></a>$"},
    {"<?xml version=\"1.0\"?>\n<a/>\n", "'\n'<a/>'\n'$"},
    {"\xEF\xBB\xBF<a/>", "<a/>$"},
    {"<p:a xmlns:p='u'><p:b p:path=\"/x\"/></p:a>", "<p:a xmlns:p=u><p:b p:path=/x/></p:a>$"},
    {"<a x=\"1\" y='2'/>", "<a x=1 y=2/>$"},
    {"<a x = \"1\"\n\ty\r\n=\r'2' />", "<a x=1 y=2/>$"},
    {"<a x=\"'>/<\" y='\"'/>", "<a x='>/< y=\"/>$"},
    {"<a x=\"\"/>", "<a x=/>$"},
    {"<a x=\"1\"y=\"2\"/>", "<a x=1 y=2/>$"},
    {"<a x=\" a\n b \"/>", "<a x= a\n b />$"},
    {"<a>  t \r\n</a>", "<a>'  t \r\n'</a>$"},
    {"<a>&amp;&lt;&gt;&quot;&apos;</a>", "<a>'&<>\"''</a>$"},
    {"<a>x&#65;&#x41;&#x1F600;&#0009;y</a>", "<a>'xAA\xf0\x9f\x98\x80\ty'</a>$"},
    {"<a v=\"&lt;&#233;&gt;\"/>", "<a v=<\xc3\xa9>/>$"},
    {"<a>x<!-- <b> & -- -->y</a>", "<a>'x''y'</a>$"},
    {"<!----><a/>", "<a/>$"},
    {"<a><?pi <b> ?></a>", "<a></a>$"},
    {"<a>1<![CDATA[<&amp;]]>]]>2</a>", "<a>'1''<&amp;'']]>2'</a>$"},
    {"<a><![CDATA[]]></a>", "<a>''</a>$"},
    {"<a/><b/>", "<a/><b/>$"},
    // cut short between tags: read as far as it goes
    {"<a><b>", "<a><b>$2"},
    {"<a><b>12 3", "<a><b>'12 3'$2"},
    // broken
    {"<a", "!"},
    {"<a x=\"1\"", "!"},
    {"<a x=\"1", "!"},
    {"<a x=1/>", "!"},
    {"<a x/>", "!"},
    {"<a x=/>", "!"},
    {"<a =\"1\"/>", "!"},
    {"<a x=\"1\" x=\"2\"/>", "!"},
    {"<a / >", "!"},
    {"< a/>", "!"},
    {"<>", "!"},
    {"<a></b>", "<a>!"},
    {"<a></A>", "<a>!"},
    {"<a></a></a>", "<a></a>!"},
    {"</a>", "!"},
    {"<a></a", "<a>!"},
    {"<a><!-- x", "<a>!"},
    {"<a><![CDATA[x]]", "<a>!"},
    {"<?xml", "!"},
    {"<!DOCTYPE a [<!ENTITY x \"y\">]><a>&x;</a>", "!"},
    {"<!doctype a><a/>", "!"},
    {"<a><!ELEMENT></a>", "<a>!"},
    {"<a>&x;</a>", "<a>!"},
    {"<a>&amp</a>", "<a>!"},
    {"<a>&</a>", "<a>!"},
    {"<a>&;</a>", "<a>!"},
    {"<a>&#;</a>", "<a>!"},
    {"<a>&#x;</a>", "<a>!"},
    {"<a>&#X41;</a>", "<a>!"},
    {"<a>&#0;</a>", "<a>!"},
    {"<a>&#xD800;</a>", "<a>!"},
    {"<a>&#x110000;</a>", "<a>!"},
    {"<a>&#99999999999999999999;</a>", "<a>!"},
    {"<a v=\"&nbsp;\"/>", "!"},
};

TEST(events) {
    Arena *a = arena_new();
    for (size_t i = 0; i < COUNT_OF(cases); i++) {
        test_context = cases[i].xml;
        CHECK_STR(trace(a, str_from(cases[i].xml)), str_from(cases[i].events));
    }
    arena_free(a);
}

TEST(attributes_by_name) {
    Arena *a = arena_new();
    Xml x;
    xml_open(&x, a, S("<a type=\"Collection\" e=\"\"><b/></a>"));
    REQUIRE(xml_next(&x) == XML_START);
    CHECK_STR(xml_attr(&x, "type"), S("Collection"));
    CHECK_STR(xml_attr(&x, "e"), S(""));
    CHECK_STR(xml_attr(&x, "typ"), STR_NONE);
    REQUIRE(xml_next(&x) == XML_EMPTY);
    CHECK_STR(xml_attr(&x, "type"), STR_NONE);
    CHECK_INT(x.depth, 1);
    arena_free(a);
}

TEST(text_is_not_copied) {
    Arena *a = arena_new();
    size_t len = (size_t)8 * 1024 * 1024;
    Buf b = {};
    buf_str(&b, S("<DataArray format=\"binary\">"));
    size_t at = b.len;
    buf_reserve(&b, len);
    for (size_t i = 0; i < len; i++) buf_char(&b, 'A');
    buf_str(&b, S("</DataArray>"));
    Xml x;
    xml_open(&x, a, buf_view(&b));
    REQUIRE(xml_next(&x) == XML_START);
    CHECK(x.attrs.items[0].value.ptr > b.ptr && x.attrs.items[0].value.ptr < b.ptr + b.len);
    size_t used = arena_used(a);
    REQUIRE(xml_next(&x) == XML_TEXT);
    CHECK(x.text.ptr == b.ptr + at);
    CHECK_INT(x.text.len, len);
    CHECK_INT(arena_used(a), used);
    CHECK_INT(xml_next(&x), XML_END);
    CHECK_INT(xml_next(&x), XML_EOF);
    buf_free(&b);
    arena_free(a);
}

TEST(depth_and_attribute_limits) {
    Arena *a = arena_new();
    Buf b = {};
    for (int i = 0; i < 256; i++) buf_str(&b, S("<a>"));
    Str full = trace(a, buf_view(&b));
    CHECK(str_ends(full, S("<a>$256")));
    buf_str(&b, S("<a>"));
    CHECK(str_ends(trace(a, buf_view(&b)), S("<a>!")));
    b.len -= 3;
    buf_str(&b, S("<a/>"));
    CHECK(str_ends(trace(a, buf_view(&b)), S("<a>!")));
    b.len = 0;
    for (int i = 0; i < 300000; i++) buf_str(&b, S("<a>"));
    CHECK(str_ends(trace(a, buf_view(&b)), S("!")));
    b.len = 0;
    buf_str(&b, S("<a"));
    for (int i = 0; i < 1001; i++) buf_fmt(&b, " x%d=\"\"", i);
    buf_str(&b, S("/>"));
    CHECK_STR(trace(a, buf_view(&b)), S("!"));
    buf_free(&b);
    arena_free(a);
}

TEST(escape) {
    Arena *a = arena_new();
    CHECK_STR(xml_escape(a, S("a<b>&'\"")), S("a&lt;b&gt;&amp;&apos;&quot;"));
    CHECK_STR(xml_escape(a, S("")), S(""));
    arena_free(a);
}

static uint32_t rng = 1;
static uint32_t rnd(void) { return rng ^= rng << 13U, rng ^= rng >> 17U, rng ^= rng << 5U; }

static void parse_exact(Arena *a, const char *data, size_t len) {
    char *copy = xmalloc(len ? len : 1); // its own block, so a read past the end is caught
    memcpy(copy, data, len);
    (void)trace(a, (Str){copy, len});
    free(copy);
    arena_reset(a);
}

TEST(mutated_and_truncated) {
    Arena *a = arena_new();
    static const char bytes[] = "<>/=\"'&#;!?-[]x0 \n:\x00\xff";
    static const char big[] = "<?xml version=\"1.0\"?><VTKFile type=\"X\"><!-- c --><a n='&lt;&#x41;'><![CDATA[d]]>"
                              "te&amp;xt<b/></a></VTKFile>";
    for (size_t i = 0; i <= COUNT_OF(cases); i++) {
        const char *doc = i < COUNT_OF(cases) ? cases[i].xml : big;
        size_t len = strlen(doc);
        for (size_t cut = 0; cut <= len; cut++) parse_exact(a, doc, cut);
        int rounds = i < COUNT_OF(cases) ? 200 : 20000;
        for (int round = 0; round < rounds && len; round++) {
            char *copy = xmalloc(len);
            memcpy(copy, doc, len); // NOLINT(bugprone-not-null-terminated-result): raw bytes on purpose
            for (uint32_t n = 1 + rnd() % 4; n; n--) copy[rnd() % len] = bytes[rnd() % (sizeof(bytes) - 1)];
            parse_exact(a, copy, len);
            free(copy);
        }
    }
    arena_free(a);
}

TEST_MAIN
