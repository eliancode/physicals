#include "cad.h"

constexpr int A = 1;
constexpr double B = -2.5; // minus
#define C (3 + 4)
constexpr bool D = true;
constexpr char E[] = "x";
constexpr double _F = 6;
double G = 7, H = 7;
int I = 8;
constexpr int J = 0x10; //  hex, with a long note nnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnnn
constexpr int K = 1'000; // ü
constexpr int S0 = 0;
constexpr int S1 = 1;
constexpr int S2 = 2;
constexpr int S3 = 3;
constexpr int S4 = 4;
constexpr int S5 = 5;
constexpr int S6 = 6;
constexpr int S7 = 7;
constexpr int S8 = 8;
constexpr int S9 = 9;
constexpr int S10 = 10;
constexpr int S11 = 11;
constexpr int S12 = 12;
constexpr int S13 = 13;
constexpr int S14 = 14;
constexpr int S15 = 15;
constexpr int S16 = 16;
constexpr int S17 = 17;
constexpr int S18 = 18;
constexpr int S19 = 19;
constexpr int S20 = 20;
constexpr int S21 = 21;
constexpr int S22 = 22;
constexpr int S23 = 23;
constexpr int S24 = 24;
constexpr int S25 = 25;
constexpr int S26 = 26;
constexpr int S27 = 27;
constexpr int S28 = 28;
constexpr int S29 = 29;
constexpr int S30 = 30;
constexpr int S31 = 31;

Shape part(void) { return centered(box(1, 2, 3)); }
