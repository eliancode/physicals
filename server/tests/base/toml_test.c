#include "base/text.h"
#include "test.h"
#include <math.h>

// ---- documents that must be read, with the JSON they give
// ------------------------------------------------------------
typedef struct Valid {
    const char *toml, *json;
} Valid;
static const Valid valid[] = {
    // comments, white space, newlines
    {"", "{}"},
    {"# only a comment", "{}"},
    {" \t\n\r\n# a\tb \xc3\xa9\n", "{}"},
    {"\xEF\xBB\xBF"
     "a=1",
     "{\"a\":1}"},
    {"a = 1 # trailing\r\nb = 2\r\n", "{\"a\":1,\"b\":2}"},
    // keys
    {"bare-KEY_9 = 1\n1234 = 2\n\"127.0.0.1\" = 3\n'quoted \"v\"' = 4\n\"\" = 5",
     "{\"bare-KEY_9\":1,\"1234\":2,\"127.0.0.1\":3,\"quoted \\\"v\\\"\":4,\"\":5}"},
    {"'' = 1", "{\"\":1}"},
    {"\"a\\u00e9\" = 1", "{\"a\xc3\xa9\":1}"},
    {"a.b = 1\na . c = 2\n a.\"d.e\".f = 3", "{\"a\":{\"b\":1,\"c\":2,\"d.e\":{\"f\":3}}}"},
    {"3.14159 = \"pi\"", "{\"3\":{\"14159\":\"pi\"}}"},
    {"true = 1\ninf = 2\n1979-05-27 = 3", "{\"true\":1,\"inf\":2,\"1979-05-27\":3}"},
    // basic strings
    {"s = \"\\b\\t\\n\\f\\r\\\"\\\\\"", "{\"s\":\"\\b\\t\\n\\f\\r\\\"\\\\\"}"},
    {"s = \"\\u0041\\U0001F600\\u00E9\"", "{\"s\":\"A\xf0\x9f\x98\x80\xc3\xa9\"}"},
    {"s = \"tab\there\"", "{\"s\":\"tab\\there\"}"},
    {"s = \"\"", "{\"s\":\"\"}"},
    // literal strings
    {"s = 'C:\\Users\\n'", "{\"s\":\"C:\\\\Users\\\\n\"}"},
    {"s = ''", "{\"s\":\"\"}"},
    // multiline strings
    {"s = \"\"\"\nRoses\nViolets\"\"\"", "{\"s\":\"Roses\\nViolets\"}"},
    {"s = \"\"\"\r\na\r\nb\"\"\"", "{\"s\":\"a\\nb\"}"},
    {"s = \"\"\"\n\na\"\"\"", "{\"s\":\"\\na\"}"},
    {"s = \"\"\"The quick \\\n\n\n   fox\\   \r\n  .\"\"\"", "{\"s\":\"The quick fox.\"}"},
    {"s = \"\"\"a \\t b\\\\\nc\"\"\"", "{\"s\":\"a \\t b\\\\\\nc\"}"},
    {"s = \"\"\"\"a\"\" \"\"\"", "{\"s\":\"\\\"a\\\"\\\" \"}"},
    {"s = \"\"\"a\"\"\"\"", "{\"s\":\"a\\\"\"}"},
    {"s = \"\"\"a\"\"\"\"\"", "{\"s\":\"a\\\"\\\"\"}"},
    {"s = \"\"\"\"\"\"", "{\"s\":\"\"}"},
    {"s = '''\nI [dw]on't \\n\n'''", "{\"s\":\"I [dw]on't \\\\n\\n\"}"},
    {"s = '''a'''''", "{\"s\":\"a''\"}"},
    {"s = ''''a'' '''", "{\"s\":\"'a'' \"}"},
    // integers
    {"a=+99\nb=42\nc=0\nd=-17\ne=+0\nf=-0\ng=1_000\nh=5_349_221",
     "{\"a\":99,\"b\":42,\"c\":0,\"d\":-17,\"e\":0,\"f\":0,\"g\":1000,\"h\":5349221}"},
    {"a=0xDEADBEEF\nb=0xdead_beef\nc=0o755\nd=0b11010110\ne=0x007",
     "{\"a\":3735928559,\"b\":3735928559,\"c\":493,\"d\":214,\"e\":7}"},
    {"a=9223372036854775807\nb=-9223372036854775808\nc=0x7FFFFFFFFFFFFFFF",
     "{\"a\":9223372036854775807,\"b\":-9223372036854775808,\"c\":9223372036854775807}"},
    // floats
    {"a=+1.0\nb=3.1415\nc=-0.01\nd=5e+22\ne=1e06\nf=-2E-2\ng=6.626e-34\nh=224_617.445_991_228\ni=1e0_1",
     "{\"a\":1.0,\"b\":3.1415,\"c\":-0.01,\"d\":5e+22,\"e\":1000000.0,\"f\":-0.02,\"g\":6.626e-34,\"h\":224617.445991228,\"i\":10.0}"},
    {"a=-0.0\nb=0e0\nc=1.0e+00", "{\"a\":-0.0,\"b\":0.0,\"c\":1.0}"},
    // booleans
    {"a=true\nb=false", "{\"a\":true,\"b\":false}"},
    // dates and times stay text
    {"a=1979-05-27T07:32:00Z\nb=1979-05-27T00:32:00-07:00\nc=1979-05-27T00:32:00.999999+07:30",
     "{\"a\":\"1979-05-27T07:32:00Z\",\"b\":\"1979-05-27T00:32:00-07:00\",\"c\":\"1979-05-27T00:32:00.999999+07:30\"}"},
    {"a=1979-05-27 07:32:00z\nb=1979-05-27t07:32:00\nc=1979-05-27 # day\nd=07:32:00\ne=00:32:00.5",
     "{\"a\":\"1979-05-27 07:32:00z\",\"b\":\"1979-05-27t07:32:00\",\"c\":\"1979-05-27\",\"d\":\"07:32:00\",\"e\":\"00:32:00.5\"}"},
    {"a=2000-02-29\nb=2024-02-29\nc=23:59:60", "{\"a\":\"2000-02-29\",\"b\":\"2024-02-29\",\"c\":\"23:59:60\"}"},
    {"a=[1979-05-27, 1979-05-27 ]", "{\"a\":[\"1979-05-27\",\"1979-05-27\"]}"},
    // arrays
    {"a=[]\nb=[1,2,3]\nc=[ \"x\", 1, 2.0, [true] , {k=1} ]",
     "{\"a\":[],\"b\":[1,2,3],\"c\":[\"x\",1,2.0,[true],{\"k\":1}]}"},
    {"a=[\n  1, # one\n  2,\n]\nb=[\n#c\n]\nc=[1\n,\r\n2]", "{\"a\":[1,2],\"b\":[],\"c\":[1,2]}"},
    // inline tables
    {"a={}\nb={ x = 1, y = \"two\" }\nc={a.b=1,a.c=2,d={e=[{f=1}]}}",
     "{\"a\":{},\"b\":{\"x\":1,\"y\":\"two\"},\"c\":{\"a\":{\"b\":1,\"c\":2},\"d\":{\"e\":[{\"f\":1}]}}}"},
    {"a={b=[\n1,\n]}", "{\"a\":{\"b\":[1]}}"},
    // tables
    {"[t]\n", "{\"t\":{}}"},
    {"[a]\nb=1\n[c]\nd=2", "{\"a\":{\"b\":1},\"c\":{\"d\":2}}"},
    {"[ j . \"\xca\x9e\" . 'l' ]\nx=1", "{\"j\":{\"\xca\x9e\":{\"l\":{\"x\":1}}}}"},
    {"[x.y.z.w]\n[x]\nv=1", "{\"x\":{\"y\":{\"z\":{\"w\":{}}},\"v\":1}}"},
    {"[a.b]\nc=1\n[a]\nd=2", "{\"a\":{\"b\":{\"c\":1},\"d\":2}}"},
    {"[a.b]\n[a.c]\n[a]", "{\"a\":{\"b\":{},\"c\":{}}}"},
    {"[fruit]\napple.color=\"red\"\napple.taste.sweet=true\n[fruit.apple.texture]\nsmooth=true",
     "{\"fruit\":{\"apple\":{\"color\":\"red\",\"taste\":{\"sweet\":true},\"texture\":{\"smooth\":true}}}}"},
    {"a.b=1\n[a.c]\nd=2", "{\"a\":{\"b\":1,\"c\":{\"d\":2}}}"},
    {"[a.b.c]\n[a]\nz=1\n[a.b]\ny=2", "{\"a\":{\"b\":{\"c\":{},\"y\":2},\"z\":1}}"},
    // arrays of tables
    {"[[p]]\nn=1\n[[p]]\n[[p]]\nn=3", "{\"p\":[{\"n\":1},{},{\"n\":3}]}"},
    {"[[f]]\nn=\"apple\"\n[f.physical]\nc=\"red\"\n[[f.v]]\nn=\"a\"\n[[f.v]]\nn=\"b\"\n[[f]]\nn=\"banana\"\n[[f.v]]\nn=\"c\"",
     "{\"f\":[{\"n\":\"apple\",\"physical\":{\"c\":\"red\"},\"v\":[{\"n\":\"a\"},{\"n\":\"b\"}]},{\"n\":\"banana\",\"v\":[{\"n\":\"c\"}]}]}"},
    {"[[a.b]]\nx=1\n[a]\ny=2", "{\"a\":{\"b\":[{\"x\":1}],\"y\":2}}"},
    {"[[a]]\n[a.b.c]\n[[a]]\n[a.b.c]", "{\"a\":[{\"b\":{\"c\":{}}},{\"b\":{\"c\":{}}}]}"},
};

TEST(valid_documents) {
    Arena *a = arena_new();
    for (size_t i = 0; i < COUNT_OF(valid); i++) {
        test_context = valid[i].toml;
        Json out;
        Err err = {};
        bool ok = toml_parse(a, str_from(valid[i].toml), &out, &err);
        CHECK(ok);
        if (ok)
            CHECK_STR(json_text(a, &out), str_from(valid[i].json));
        else
            CHECK_FAILED("%.*s", STR_ARG(err.msg));
    }
    arena_free(a);
}

TEST(special_floats) {
    Arena *a = arena_new();
    Json out;
    Err err = {};
    REQUIRE(toml_parse(a, S("a=inf\nb=+inf\nc=-inf\nd=nan\ne=+nan\nf=-nan"), &out, &err));
    CHECK(json_get(&out, "a")->f == (double)INFINITY);
    CHECK(json_get(&out, "b")->f == (double)INFINITY);
    CHECK(json_get(&out, "c")->f == -(double)INFINITY);
    CHECK(isnan(json_get(&out, "d")->f) && !signbit(json_get(&out, "d")->f));
    CHECK(isnan(json_get(&out, "e")->f));
    CHECK(isnan(json_get(&out, "f")->f) && signbit(json_get(&out, "f")->f));
    CHECK_INT(json_get(&out, "f")->type, J_FLOAT);
    arena_free(a);
}

// ---- documents that must be refused, with the line and column -------------------------------------------------------
typedef struct Invalid {
    const char *toml;
    int line, column;
} Invalid;
static const Invalid invalid[] = {
    // lines
    {"a = 1 b = 2", 1, 7},
    {"[t] x", 1, 5},
    {"a = 1\r", 1, 6},
    {"a = 1 # \x01", 1, 9},
    {"# \x7f", 1, 3},
    {"a = 1\n\x0c", 2, 1},
    {"a = 1\x00", 1, 6},
    // keys
    {"= 1", 1, 1},
    {"a", 1, 2},
    {"a =", 1, 4},
    {"a =\n", 1, 4},
    {"a = # c", 1, 5},
    {"a b = 1", 1, 3},
    {"a. = 1", 1, 4},
    {".a = 1", 1, 1},
    {"a..b = 1", 1, 3},
    {"\xc3\xa9 = 1", 1, 1},
    {"\"\"\"a\"\"\" = 1", 1, 3},
    {"a\n= 1", 1, 2},
    // strings
    {"a = \"x", 1, 7},
    {"a = \"x\ny\"", 1, 7},
    {"a = 'x", 1, 7},
    {"a = 'x\n'", 1, 7},
    {"a = \"\\q\"", 1, 7},
    {"a = \"\\x41\"", 1, 7},
    {"a = \"\\u12\"", 1, 10},
    {"a = \"\\uD800\"", 1, 8},
    {"a = \"\\U00110000\"", 1, 8},
    {"a = \"\x01\"", 1, 6},
    {"a = '\x7f'", 1, 6},
    {"a = \"\"\"a", 1, 9},
    {"a = '''a''", 1, 11},
    {"a = \"\"\"a\"\"\"\"\"\"", 1, 14},
    {"a = '''a''''''", 1, 14},
    {"a = \"\"\"\\ x\"\"\"", 1, 9},
    {"a = \"\"\"\r\"\"\"", 1, 8},
    // numbers
    {"a = 01", 1, 5},
    {"a = -01", 1, 5},
    {"a = 1__0", 1, 5},
    {"a = _1", 1, 5},
    {"a = 1_", 1, 5},
    {"a = 0x", 1, 5},
    {"a = 0x_1", 1, 5},
    {"a = +0x1", 1, 5},
    {"a = 0X1", 1, 6},
    {"a = 0b2", 1, 5},
    {"a = 0o8", 1, 5},
    {"a = 9223372036854775808", 1, 5},
    {"a = -9223372036854775809", 1, 5},
    {"a = 0x8000000000000000", 1, 5},
    {"a = 1.", 1, 7},
    {"a = .7", 1, 5},
    {"a = 7._1", 1, 7},
    {"a = 1._1", 1, 7},
    {"a = 3.e+20", 1, 7},
    {"a = 1e", 1, 7},
    {"a = 1e_1", 1, 7},
    {"a = 03.14", 1, 5},
    {"a = 1.0e1.0", 1, 10},
    {"a = 1e400", 1, 5},
    {"a = Inf", 1, 5},
    {"a = True", 1, 5},
    {"a = +", 1, 5},
    {"a = --1", 1, 5},
    {"a = 1a", 1, 6},
    {"a = @", 1, 5},
    // dates and times
    {"a = 1979-13-01", 1, 5},
    {"a = 1979-02-29", 1, 5},
    {"a = 1900-02-29", 1, 5},
    {"a = 1979-04-31", 1, 5},
    {"a = 1979-05-27T24:00:00", 1, 5},
    {"a = 1979-05-27T07:60:00", 1, 5},
    {"a = 1979-05-27T07:32", 1, 5},
    {"a = 1979-05-27T07:32:61", 1, 5},
    {"a = 1979-05-27T07:32:00.", 1, 5},
    {"a = 1979-05-27T07:32:00+24:00", 1, 5},
    {"a = 07:32:00Z", 1, 5},
    {"a = 1979-5-27", 1, 5},
    // arrays and inline tables
    {"a = [", 1, 6},
    {"a = [1", 1, 7},
    {"a = [,]", 1, 6},
    {"a = [1,,2]", 1, 8},
    {"a = [1 2]", 1, 8},
    {"a = {", 1, 6},
    {"a = {b=1,}", 1, 10},
    {"a = {,}", 1, 6},
    {"a = {b=1\n}", 1, 9},
    {"a = {\nb=1}", 1, 6},
    {"a = {b=1 c=2}", 1, 10},
    // tables
    {"[", 1, 2},
    {"[]", 1, 2},
    {"[a", 1, 3},
    {"[a.]", 1, 4},
    {"[[a]", 1, 4},
    {"[ [a]]", 1, 3},
    {"[[a] ]", 1, 4},
    // redefining
    {"a=1\na=2", 2, 1},
    {"a=1\n\"a\"=2", 2, 1},
    {"[t]\nx=1\n  x=2", 3, 3},
    {"a.b=1\na.b=2", 2, 1},
    {"a=1\na.b=2", 2, 1},
    {"a.b=1\na=2", 2, 1},
    {"a={}\na.b=1", 2, 1},
    {"a={b=1}\n[a]", 2, 1},
    {"a={}\n[a.b]", 2, 1},
    {"a={}\n[[a]]", 2, 1},
    {"x={a=1,a=2}", 1, 3},
    {"x={a={},a.b=1}", 1, 3},
    {"x={a.b=1,a=2}", 1, 3},
    {"[a]\n[a]", 2, 1},
    {"[a]\nb=1\n[a]", 3, 1},
    {"[a]\n[a.b]\n[a]", 3, 1},
    {"a=1\n[a]", 2, 1},
    {"a=1\n[a.b]", 2, 1},
    {"[a]\nb=1\n[a.b]", 3, 1},
    {"a.b=1\n[a]", 2, 1},
    {"a.b.c=1\n[a.b]", 2, 1},
    {"[fruit]\napple.color=\"red\"\n[fruit.apple]", 3, 1},
    {"[fruit]\napple.taste.sweet=true\n[fruit.apple.taste]", 3, 1},
    {"[a.b.c.d]\nz=9\n[a]\nb.c.d.k.t=1", 4, 1},
    {"[a.b.c]\n[a]\nb.d=1", 3, 1},
    {"[a.b.c]\n[a]\nb.d.e=1\n[a.b]", 4, 1},
    {"[t]\na.b=1\n[t.a]", 3, 1},
    {"a=[]\n[[a]]", 2, 1},
    {"a=[{}]\n[a.b]", 2, 1},
    {"[[a]]\n[a]", 2, 1},
    {"[a]\n[[a]]", 2, 1},
    {"[a.b]\n[[a]]", 2, 1},
    {"a.b=1\n[[a]]", 2, 1},
    {"[[f]]\n[f.p]\n[[f.p]]", 3, 1},
    {"[[f]]\n[[f.v]]\n[f.v]", 3, 1},
    {"[[a.b]]\n[a]\nb.c=1", 3, 1},
    {"[[a.b]]\n[a]\nb.c.d=1", 3, 1},
    // encoding
    {"a = \"\xff\"", 1, 6},
    {"a = 1\n# \xc3", 2, 3},
    {"a = \"\xed\xa0\x80\"", 1, 6},
};

TEST(invalid_documents) {
    Arena *a = arena_new();
    for (size_t i = 0; i < COUNT_OF(invalid); i++) {
        test_context = invalid[i].toml;
        Json out;
        Err err = {};
        // the one document with a NUL byte in it
        bool nul = strcmp(invalid[i].toml, "a = 1") == 0;
        Str text = str_from(invalid[i].toml);
        if (nul) text.len++;
        bool ok = toml_parse(a, text, &out, &err);
        CHECK(!ok);
        if (ok) continue;
        char want[80];
        snprintf(want, sizeof(want), "TOML parse error at line %d, column %d\n", invalid[i].line, invalid[i].column);
        if (!str_starts(err.msg, str_from(want))) CHECK_FAILED("want %s got\n%.*s", want, STR_ARG(err.msg));
        CHECK(!toml_parse(a, text, &out, nullptr));
    }
    arena_free(a);
}

TEST(message_shape) {
    Arena *a = arena_new();
    Json out;
    Err err = {};
    CHECK(!toml_parse(a, S("name = \"x\"\nname = \"y\"\n"), &out, &err));
    CHECK_STR(
        err.msg,
        S("TOML parse error at line 2, column 1\n  |\n2 | name = \"y\"\n  | ^\nduplicate key `name` in document root\n"));
    CHECK(!toml_parse(a, S("[a.b]\nk=1\r\nk=2\r\n"), &out, &err));
    CHECK_STR(err.msg,
              S("TOML parse error at line 3, column 1\n  |\n3 | k=2\n  | ^\nduplicate key `k` in table `a.b`\n"));
    CHECK(!toml_parse(a, S("a.b=1\na.b.c=2"), &out, &err));
    CHECK(str_has(err.msg, S("dotted key `a.b` attempted to extend non-table type (integer)")));
    CHECK(!toml_parse(a, S("\xc3\xa9\xc3\xa9"), &out, &err));
    CHECK(str_starts(err.msg, S("TOML parse error at line 1, column 1\n")));
    // columns count characters, and a value's marks cover it
    CHECK(!toml_parse(a, S("\"\xc3\xa9\" = 007"), &out, &err));
    CHECK_STR(
        err.msg,
        S("TOML parse error at line 1, column 7\n  |\n1 | \"\xc3\xa9\" = 007\n  |       ^^^\ninvalid leading zero\n"));
    arena_free(a);
}

TEST(big_tables_and_limits) {
    Arena *a = arena_new();
    Buf b = {};
    for (int i = 0; i < 5000; i++) buf_fmt(&b, "k%d = %d\n", i, i);
    Json out;
    Err err = {};
    REQUIRE(toml_parse(a, buf_view(&b), &out, &err));
    CHECK_INT(json_len(&out), 5000);
    CHECK_INT(json_get(&out, "k4999")->i, 4999);
    buf_str(&b, S("k17 = 0\n"));
    CHECK(!toml_parse(a, buf_view(&b), &out, &err));
    CHECK(str_starts(err.msg, S("TOML parse error at line 5001, column 1\n")));
    buf_free(&b);

    // nesting and dotted keys are limited, so hostile input cannot exhaust the stack
    const char *open[] = {"[", "{a=", "a.", "["};
    const char *start[] = {"v=", "v=", "", "["};
    for (size_t k = 0; k < COUNT_OF(open); k++) {
        Buf deep = {};
        buf_str(&deep, str_from(start[k]));
        for (int i = 0; i < 100000; i++) buf_str(&deep, str_from(k == 3 ? "a." : open[k]));
        CHECK(!toml_parse(a, buf_view(&deep), &out, &err));
        CHECK(str_has(err.msg, S("recursion limit")));
        buf_free(&deep);
    }
    Buf ok = {};
    buf_str(&ok, S("v="));
    for (int i = 0; i < 79; i++) buf_char(&ok, '[');
    for (int i = 0; i < 79; i++) buf_char(&ok, ']');
    CHECK(toml_parse(a, buf_view(&ok), &out, &err));
    buf_free(&ok);
    arena_free(a);
}

// ---- the catalog --------------------------------------------------------------------------------------------------
// The golden holds the parsed entries after serde filled in what the file leaves out.
static bool is_empty_default(const Json *v) { return v->type == J_NULL || (v->type == J_ARR && v->arr.len == 0); }

static void same(const Json *got, const Json *want) {
    CHECK_INT(got->type, want->type);
    if (got->type != want->type) return;
    if (got->type == J_OBJ) {
        for (size_t i = 0; i < got->obj.len; i++) CHECK(json_get_str(want, got->obj.fields[i].key) != nullptr);
        for (size_t i = 0; i < want->obj.len; i++) {
            const Json *g = json_get_str(got, want->obj.fields[i].key);
            if (g)
                same(g, &want->obj.fields[i].value);
            else
                CHECK(is_empty_default(&want->obj.fields[i].value));
        }
    } else if (got->type == J_ARR) {
        CHECK_INT(got->arr.len, want->arr.len);
        for (size_t i = 0; i < MIN(got->arr.len, want->arr.len); i++) same(&got->arr.items[i], &want->arr.items[i]);
    } else {
        if (!json_eq(got, want)) CHECK_FAILED("%.*s", STR_ARG(json_str(got)));
    }
}

TEST(sim_catalog_matches_the_golden) {
    Arena *a = arena_new();
    Json catalog;
    Err err = {};
    REQUIRE(json_parse(a, golden_read(a, "sims/catalog.json"), &catalog, &err));
    const Json *sims = json_get(&catalog, "simulators");
    REQUIRE(json_len(sims) == 17);
    for (size_t i = 0; i < json_len(sims); i++) {
        const Json *want = json_at(sims, i);
        Str id = json_str(json_get(want, "id"));
        test_context = str_c(a, id);
        Str path = str_fmt(a, "%s/sims/%.*s.toml", PHYSICAL_ROOT, STR_ARG(id));
        Str text;
        REQUIRE(file_read(a, path, SIZE_MAX, &text, &err));
        Json got;
        if (!toml_parse(a, text, &got, &err)) {
            CHECK_FAILED("%.*s", STR_ARG(err.msg));
            continue;
        }
        same(&got, want);
    }
    arena_free(a);
}

// Of the golden validation cases, only the syntax errors and duplicate keys are the TOML reader's to find.
TEST(validation_cases) {
    Arena *a = arena_new();
    Json cases;
    Err err = {};
    REQUIRE(json_parse(a, golden_read(a, "sims/validation.json"), &cases, &err));
    int refused = 0;
    for (size_t i = 0; i < json_len(&cases); i++) {
        const Json *c = json_at(&cases, i);
        Str name = json_str(json_get(c, "name"));
        test_context = str_c(a, name);
        Str text = json_str(json_get(c, "toml"));
        if (!str_is_some(text)) continue;
        Json out;
        bool ok = toml_parse(a, text, &out, &err);
        bool syntax = str_eq(name, S("parse_syntax")) || str_eq(name, S("parse_duplicate_key"));
        CHECK(ok == !syntax);
        if (ok) continue;
        refused++;
        // the golden message holds the crate's error after "does not parse: "
        Str message = json_str(json_get(c, "message")), before, after, first, rest;
        REQUIRE(str_cut(message, S("does not parse: "), &before, &after));
        str_cut(after, S("\n"), &first, &rest);
        CHECK(str_starts(err.msg, first));
    }
    CHECK_INT(refused, 2);
    arena_free(a);
}

// ---- hostile input --------------------------------------------------------------------------------------------------
static uint32_t rng = 1;
static uint32_t rnd(void) { return rng ^= rng << 13U, rng ^= rng >> 17U, rng ^= rng << 5U; }

static void parse_exact(Arena *a, const char *data, size_t len) {
    char *copy = xmalloc(len ? len : 1); // its own block, so a read past the end is caught
    memcpy(copy, data, len);
    Json out;
    Err err = {};
    if (!toml_parse(a, (Str){copy, len}, &out, &err)) CHECK(str_starts(err.msg, S("TOML parse error at line ")));
    free(copy);
    arena_reset(a);
}

TEST(mutated_and_truncated) {
    Arena *a = arena_new();
    static const char bytes[] = "\"'[]{}=.,#\n\r\\_+-:0123456789eEinfTZxob \t\x00\x7f\xff\xc3";
    for (size_t i = 0; i < COUNT_OF(valid) + COUNT_OF(invalid); i++) {
        const char *doc = i < COUNT_OF(valid) ? valid[i].toml : invalid[i - COUNT_OF(valid)].toml;
        size_t len = strlen(doc);
        for (size_t cut = 0; cut <= len; cut++) parse_exact(a, doc, cut);
        for (int round = 0; round < 100 && len; round++) {
            char *copy = xmalloc(len);
            memcpy(copy, doc, len); // NOLINT(bugprone-not-null-terminated-result): raw bytes on purpose
            for (uint32_t n = 1 + rnd() % 3; n; n--) copy[rnd() % len] = bytes[rnd() % (sizeof(bytes) - 1)];
            parse_exact(a, copy, len);
            free(copy);
        }
    }
    arena_free(a);
}

TEST_MAIN
