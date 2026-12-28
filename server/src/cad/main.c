// physical-cad: build a part written in C against cad.h, measure finished parts and draw them.
//
//     physical-cad build --source /abs/part.c --out-dir /abs/dir [--name part] [--views '["iso"]'] [--timeout-s 120]
//                  [--design /abs/design.json]        (`build` may be left out)
//     physical-cad inspect --file /abs/part.step [--against /abs/phone.step ...] [--compare-to /abs/old.step]
//     physical-cad look --file /abs/part.step --views '["iso", "x=0"]' [--with /abs/phone.step ...] [--zoom JSON]
//
// stdout carries exactly one JSON object as its last line. What the part prints comes back as `output`. The arguments
// and answers are described in tests/golden/cad/README.md.
#include "cad/run.h"

Arena *cad_arena;

int main(int argc, char **argv) { return cad_main(argc, argv); }
