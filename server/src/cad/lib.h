// What lib.c, draw.c, select.c and plans.c share. Nothing outside the CAD library includes this.
#pragma once
#include "cad/internal.h"

constexpr double LIB_NEAR_MM = 1e-6;     // two points this close are one
constexpr double LIB_SMALLEST_MM = 1e-4; // a size below this is a mistake
constexpr double LIB_LARGEST_MM = 1e6;

typedef enum LibDim { LIB_EMPTY, LIB_LINE, LIB_FLAT, LIB_SOLID } LibDim;

void lib_enter(CadAt line, const char *function); // the first thing every function of cad.h does
Arena *lib_arena(void);                           // cad_arena, made on first use

// Each ends the build with a message that names `fn` when the check does not pass.
const CadNode *lib_get(CadAt line, const char *fn, Shape s);             // s is a shape this run made
void lib_size(CadAt line, const char *fn, const char *what, double v);   // more than 0 and not absurd
void lib_number(CadAt line, const char *fn, const char *what, double v); // finite and not absurd
void lib_point(CadAt line, const char *fn, const char *what, V v);
void lib_direction(CadAt line, const char *fn, const char *what, V v); // and not zero

// The geometry of a shape where it stands; of a group, all its parts. Null when empty. Refuses every() and parts().
Occ lib_occ(CadAt line, const char *fn, Shape s);
// The same, for one shape: refuses groups too. `instead` says what to do about a group.
Occ lib_one(CadAt line, const char *fn, Shape s, const char *instead);
LibDim lib_dim(Occ s);
int lib_subs(CadAt line, const char *fn, Occ s, OccKind kind, Occ **out);
Occ lib_checked(CadAt line, const char *fn, Occ s); // ends the build when the kernel gave nothing
Shape lib_made(CadAt line, const char *fn, Occ s);  // a new shape; null is a failure of the kernel, empty is Shape{0}
const char *lib_why(void);                          // what the kernel said about its last failure
// Several shapes of one kind as one: a compound where their boxes do not meet, joined by the kernel where they do.
Occ lib_combine(CadAt line, const char *fn, const Occ *items, int count);
bool lib_face_normal(Occ face, V *out); // of a flat face, pointing out of it
// The flat face with its normal toward `want`: extrude() goes that way.
Occ lib_facing(CadAt line, const char *fn, Occ face, V want);
const char *lib_point_text(V p); // "(1, 2.5, 0)"
