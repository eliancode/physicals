// Two things `inspect` asks the kernel that occ.h does not offer.
#pragma once
#include "cad/occ.h"

#ifdef __cplusplus
extern "C" {
#endif

// The X and Y directions of the frame a cylinder or cone is drawn in: u = 0 is at X, u = 90 degrees at Y.
bool occ_inspect_frame(Occ face, V *x, V *y);
// The middle of a face as build123d's `face.center()`: of its area when it is flat, else the surface's point in the
// middle of its (u, v) bounds.
bool occ_inspect_centre(Occ face, V *out);

#ifdef __cplusplus
}
#endif
