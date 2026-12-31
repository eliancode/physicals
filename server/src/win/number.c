// Reading numbers exactly. The C runtime's strtod can be wrong in the last bit (measured on Windows Server 2025), and
// then a number that was saved does not come back as it was. So its answer is only a first guess: the text is compared
// with the two points halfway to the neighbours, in whole numbers, and the guess moves until it lies between them.
#include "win/win.h"
#include <math.h>
#include <stdlib.h>
#undef strtod
#undef strtof

enum { MOST_DIGITS = 800 }; // no point halfway between two doubles has more

typedef struct Big {
    uint32_t len, words[160]; // the largest here has 3800 bits
} Big;

static void times_plus(Big *b, uint32_t by, uint32_t add) {
    uint64_t carry = add;
    for (uint32_t i = 0; i < b->len; i++) {
        carry += (uint64_t)b->words[i] * by;
        b->words[i] = (uint32_t)carry;
        carry >>= 32;
    }
    if (carry) b->words[b->len++] = (uint32_t)carry;
}

static void times_power(Big *b, uint32_t base, int power) {
    // The largest power of 10 or 2 in a word at a time.
    int step = base == 10 ? 9 : 31;
    uint32_t whole = base == 10 ? 1000000000 : 1U << 31;
    for (; power >= step; power -= step) times_plus(b, whole, 0);
    for (; power > 0; power--) times_plus(b, base, 0);
}

typedef struct Text {
    char digits[MOST_DIGITS + 1]; // without zeros in front
    int count, exponent;          // the value is digits * 10^exponent
} Text;

// Whether the text is less than (-1), exactly or more than (1) whole * 2^power.
static int compare(const Text *t, uint64_t whole, int power) {
    Big left = {}, right = {};
    for (int i = 0; i < t->count; i++) times_plus(&left, 10, (uint32_t)(t->digits[i] - '0'));
    right.words[0] = (uint32_t)whole;
    right.words[1] = (uint32_t)(whole >> 32);
    right.len = right.words[1] ? 2 : 1;
    times_power(t->exponent > 0 ? &left : &right, 10, abs(t->exponent));
    times_power(power < 0 ? &left : &right, 2, abs(power));
    if (left.len != right.len) return left.len < right.len ? -1 : 1;
    for (uint32_t i = left.len; i-- > 0;)
        if (left.words[i] != right.words[i]) return left.words[i] < right.words[i] ? -1 : 1;
    return 0;
}

// The number between `s` and `end`; false when it is written another way (hexadecimal, infinity, not a number).
static bool read_text(const char *s, const char *end, Text *t) {
    *t = (Text){};
    while (s < end && (*s == ' ' || (*s >= '\t' && *s <= '\r'))) s++;
    if (s < end && (*s == '+' || *s == '-')) s++;
    if (s == end || (s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))) return false;
    bool point = false, more = false;
    for (; s < end && *s != 'e' && *s != 'E'; s++) {
        if (*s == '.') {
            point = true;
            continue;
        }
        if (*s < '0' || *s > '9') return false;
        if (point) t->exponent--;
        if (!t->count && *s == '0') continue;
        if (t->count < MOST_DIGITS) {
            t->digits[t->count++] = *s;
        } else {
            t->exponent++;
            more = more || *s != '0';
        }
    }
    if (more) { // a digit that says there was something
        t->digits[t->count++] = '1';
        t->exponent--;
    }
    if (s < end) {
        long exponent = strtol(s + 1, nullptr, 10);
        if (exponent > 100000 || exponent < -100000) return false; // the runtime's zero or infinity is right
        t->exponent += (int)exponent;
    }
    return true;
}

static double nearest(const Text *t, double guess) {
    static const double tens[] = {1e0,  1e1,  1e2,  1e3,  1e4,  1e5,  1e6,  1e7,  1e8,  1e9,  1e10, 1e11,
                                  1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22};
    if (t->count <= 15 && abs(t->exponent) <= 22) { // both are exact as doubles, so one operation rounds once
        double whole = 0;
        for (int i = 0; i < t->count; i++) whole = whole * 10 + (t->digits[i] - '0');
        return t->exponent < 0 ? whole / tens[-t->exponent] : whole * tens[t->exponent];
    }
    if (!t->count || t->count + t->exponent < -330 || t->count + t->exponent > 310) return guess;
    if (isinf(guess)) guess = __DBL_MAX__;
    uint64_t bits;
    memcpy(&bits, &guess, sizeof bits);
    for (;;) {
        uint64_t fraction = bits & 0xfffffffffffff;
        int biased = (int)(bits >> 52);
        uint64_t whole = biased ? fraction | 1ULL << 52 : fraction;
        int power = (biased ? biased : 1) - 1075;
        bool odd = whole & 1, closer_below = !fraction && biased > 1; // below a power of two they are half as far apart
        int above = compare(t, 2 * whole + 1, power - 1);
        if (above > 0 || (above == 0 && odd)) {
            if (++bits >> 52 == 0x7ff) break; // infinity
            continue;
        }
        if (!whole) break;
        int below = closer_below ? compare(t, 4 * whole - 1, power - 2) : compare(t, 2 * whole - 1, power - 1);
        if (below < 0 || (below == 0 && odd)) {
            bits--;
            continue;
        }
        break;
    }
    memcpy(&guess, &bits, sizeof bits);
    return guess;
}

static double read_number(const char *s, char **end, Text *t, bool *plain) {
    char *stop;
    double guess = strtod(s, &stop);
    if (end) *end = stop;
    *plain = stop != s && !isnan(guess) && read_text(s, stop, t);
    return *plain ? copysign(nearest(t, fabs(guess)), guess) : guess;
}

double px_strtod(const char *s, char **end) {
    Text t;
    bool plain;
    return read_number(s, end, &t, &plain);
}

float px_strtof(const char *s, char **end) {
    Text t;
    bool plain;
    double v = read_number(s, end, &t, &plain), size = fabs(v);
    float chosen = (float)size;
    if (!plain || isinf(size) || (double)chosen == size) return (float)v;
    // Rounded twice: when the double is halfway between two floats, the text says on which side the number was.
    float other = nextafterf(chosen, (double)chosen < size ? INFINITY : 0.0F);
    double a = isinf(chosen) ? 0x1p128 : (double)chosen, b = isinf(other) ? 0x1p128 : (double)other;
    if (size == (a + b) / 2) {
        uint64_t bits;
        memcpy(&bits, &size, sizeof bits);
        int biased = (int)(bits >> 52); // never 0: no float is that small
        int side = compare(&t, (bits & 0xfffffffffffff) | 1ULL << 52, biased - 1075);
        if (side) chosen = (side > 0) == (b > a) ? other : chosen;
    }
    return copysignf(chosen, (float)v);
}
