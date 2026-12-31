// The fast number reader must give the same bits as the correctly rounded one.
#include "simres/vtk.h"
#include "test.h"

static void same(const char *text) {
    double fast = 0, slow = 0;
    bool got = vtk_number(text, strlen(text), &fast), want = str_to_f64(str_from(text), &slow);
    test_checks++;
    if (got != want || (got && memcmp(&fast, &slow, sizeof(fast)) != 0)) CHECK_FAILED("`%s`", text);
}

TEST(forms) {
    static const char *const texts[] = {
        "0",
        "-0",
        "+1",
        "1.",
        ".5",
        "-.5e-3",
        "1e22",
        "1e23",
        "1e-22",
        "1e-23",
        "",
        "-",
        ".",
        "e5",
        "1e",
        "1e+",
        "1.2.3",
        "0x1p3",
        "1d5",
        "1_0",
        "inf",
        "-Infinity",
        "nan",
        "NaN",
        "1,5",
        "9007199254740992",
        "9007199254740993",
        "1e400",
        "1e-400",
        "0.1",
        "00000000000000000000000000001.5",
        "0.000000000000000000000000000000000000000001",
        "123456789012345678901234567890",
        "1e999999999999999999",
        "2.2250738585072011e-308",
        "1 ",
    };
    for (size_t i = 0; i < COUNT_OF(texts); i++) same(texts[i]);
}

TEST(random) {
    uint64_t x = 12345;
    for (int i = 0; i < 200000; i++) {
        x = x * 6364136223846793005U + 1442695040888963407U;
        char text[64];
        int digits = 1 + (int)(x >> 60);
        snprintf(text, sizeof(text), "%.*e", digits, ((double)(x >> 12) / 1e9) * ((x & 1) ? -1 : 1));
        same(text);
        snprintf(text, sizeof(text), "%.*f", (int)((x >> 40) % 20), (double)(x >> 20) / 1e7);
        same(text);
    }
}

TEST_MAIN
