// OpenCASCADE, seen from C. Everything C++ stays behind this file: the shim (occ_*.cc) only calls the kernel and
// catches its exceptions; everything the program decides, counts or words is C on top.
//
// A shape is never changed once made, so handles can be shared freely. Nothing is freed: `physical-cad` is one short
// run. A function that can fail returns null, false or a negative count and leaves the reason in occ_error().
//
// Which kernel calls with which arguments: tests/golden/cad/README.md, "OpenCASCADE calls". It is the contract.
#pragma once
#ifndef CAD_NO_NAMES
#define CAD_NO_NAMES
#endif
#include "cad/cad.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct OccShape OccShape;
typedef const OccShape *Occ;
typedef enum OccKind {
    OCC_COMPOUND,
    OCC_COMPSOLID,
    OCC_SOLID,
    OCC_SHELL,
    OCC_FACE,
    OCC_WIRE,
    OCC_EDGE,
    OCC_VERTEX
} OccKind;
// A rotation (with a mirror or scale, if any) and then a move: p' = m[row][0..2] * p + m[row][3].
typedef struct Mat {
    double m[3][4];
} Mat;

const char *occ_error(void); // of the last call that failed: the kernel's exception and what it means, one line

// ---- what a shape is made of ----------------------------------------------------------------------------------------
OccKind occ_kind(Occ s);
bool occ_empty(Occ s); // no vertex, edge or face in it
// The different sub-shapes of a kind in the order and orientation build123d gives them; no degenerated edges.
int occ_subs(Occ s, OccKind kind, Occ **out);
int occ_children(Occ s, Occ **out); // the direct ones
bool occ_same(Occ a, Occ b);        // the same geometry at the same place (IsSame)
bool occ_partner(Occ a, Occ b);     // the same geometry anywhere (IsPartner)
uint64_t occ_key(Occ s);            // equal for shapes that are occ_same
bool occ_reversed(Occ s);
int occ_faces_at(Occ in, Occ edge, Occ out[4]); // the faces of `in` that meet at this edge
Occ occ_compound(const Occ *items, int count);

// ---- places ---------------------------------------------------------------------------------------------------------
Mat occ_place(Occ s);               // its location
Occ occ_moved(Occ s, Mat by);       // rigid: on top of the location it has; the geometry stays shared
Occ occ_unplaced(Occ s);            // with no location
Occ occ_transformed(Occ s, Mat by); // mirrored or scaled evenly: new geometry

// ---- solids ---------------------------------------------------------------------------------------------------------
Occ occ_box(V min, V size);
Occ occ_cylinder(double r, double h); // standing on z = 0, as the next one
Occ occ_cone(double r_bottom, double r_top, double h);
Occ occ_sphere(double r);
Occ occ_torus(double r_ring, double r_tube);
Occ occ_extrude(Occ flat, V by, double taper_degrees);
Occ occ_revolve(Occ flat, V at, V axis, double degrees);
Occ occ_loft(const Occ *flats, int count);
Occ occ_sweep(Occ flat, Occ along);                                // mitred at corners, keeps its angle to the line
Occ occ_offset(Occ s, double by, const Occ *open, int open_count); // solids: thicker, thinner, or hollow without `open`

// ---- together -------------------------------------------------------------------------------------------------------
// Each checks the result and unites faces that lie in one plane or cylinder, as build123d does. An empty result is an
// empty shape, not an error.
Occ occ_join(const Occ *items, int count);
Occ occ_cut(Occ from, const Occ *tools, int count);
Occ occ_common(Occ a, Occ b);
Occ occ_half(Occ s, V at, V toward);
Occ occ_fillet(Occ s, const Occ *edges, int count, double r);
Occ occ_chamfer(Occ s, const Occ *edges, int count, double size);

// ---- lines and flat shapes ------------------------------------------------------------------------------------------
Occ occ_line(V a, V b);
Occ occ_arc(V a, V through, V b);
Occ occ_ellipse_arc(V at, V normal, V x, double rx, double ry, double from_degrees, double to_degrees);
Occ occ_bezier(const V *points, int count);
Occ occ_spline(const V *points, int count);
Occ occ_helix(double r, double pitch, double height);
Occ occ_wire(const Occ *edges, int count); // joined end to end
bool occ_wire_closed(Occ wire);
Occ occ_face(Occ outline, const Occ *holes, int count); // flat, facing +Z where it lies level
Occ occ_offset_flat(Occ flat, double by);
Occ occ_round_corners(Occ flat, double r); // every corner of flat faces
// The letters as flat faces on z = 0, starting at the origin. `font` is a file; null takes the system's sans serif.
Occ occ_text(const char *words, double size, const char *font);

// ---- numbers --------------------------------------------------------------------------------------------------------
bool occ_bounds(Occ s, Bounds *out); // tight, from the surfaces and not from a mesh, as Shape.bounding_box()
double occ_volume(Occ s);            // as Shape.volume; negative when inside out
double occ_area(Occ s);
double occ_length(Occ s);
V occ_centre(Occ s); // of mass; of area for a face
bool occ_valid(Occ s);
double occ_distance(Occ a, Occ b, V *on_a, V *on_b); // the points may be null; negative when it failed

typedef enum OccSurface {
    OCC_PLANE,
    OCC_CYLINDER,
    OCC_CONE,
    OCC_SPHERE,
    OCC_TORUS,
    OCC_BEZIER,
    OCC_BSPLINE,
    OCC_REVOLUTION,
    OCC_EXTRUSION,
    OCC_OFFSET,
    OCC_OTHER
} OccSurface; // build123d's GeomType names
typedef struct OccFace {
    OccSurface type;
    V origin, axis; // of a plane, cylinder, cone, torus (axis: the normal of a plane), as the surface has them
    double r, r2;   // cylinder, sphere; cone: at the origin, and its half angle in radians; torus: ring and tube
    bool reversed;
    double u0, u1, v0, v1; // BRepTools::UVBounds
} OccFace;
typedef struct OccPoint {
    V at, normal, du, dv;
} OccPoint; // `normal` points out of the solid
bool occ_face_info(Occ face, OccFace *out);
bool occ_face_at(Occ face, double u, double v, OccPoint *out); // false where there is no normal
bool occ_face_has(Occ face, double u, double v);               // the point is on the face and not in a hole of it

typedef enum OccCurve {
    OCC_LINE,
    OCC_CIRCLE,
    OCC_ELLIPSE,
    OCC_BEZIER_CURVE,
    OCC_BSPLINE_CURVE,
    OCC_OTHER_CURVE
} OccCurve;
typedef struct OccEdge {
    OccCurve type;
    V start, end, centre, axis; // centre and axis: circles and ellipses; axis: the direction of a line
    double r, length, t0, t1;
    bool degenerate; // a point, such as the tip of a cone
} OccEdge;
bool occ_edge_info(Occ edge, OccEdge *out);
V occ_edge_at(Occ edge, double t); // t from t0 to t1
// Points at equal arc length along an edge, from its start to its end; a line gives 2, others min(96, max(8, length /
// step)) as the pictures of cad_build.py have them. Seams of `on` (a face, or null) give none.
int occ_edge_points(Occ edge, Occ on, double step, V **out);

typedef struct OccRays OccRays; // a shape prepared for many rays
typedef struct OccHit {
    double distance;
    Occ face;
    double u, v;
} OccHit;
OccRays *occ_rays(Occ s);
bool occ_rays_first(OccRays *rays, V from, V direction, double limit, OccHit *out); // false: nothing within `limit`
typedef struct OccInside OccInside;                                                 // a shape prepared for many points
OccInside *occ_inside(Occ s);
bool occ_inside_has(OccInside *in, V point);

// ---- triangles ------------------------------------------------------------------------------------------------------
typedef struct OccMesh {
    const V *points;              // with the location applied
    const uint32_t (*corners)[3]; // counterclockwise seen from outside
    const uint32_t *face;         // per triangle: the index of its face in occ_subs(s, OCC_FACE)
    size_t point_count, triangle_count;
} OccMesh;
void occ_clean(Occ s); // throws its mesh away; occ_bounds does that too
// Meshes the shape (a mesh that is fine enough is kept, as the kernel does) and reads it. Points are per face.
bool occ_mesh(Occ s, double tolerance, bool relative, double angle, OccMesh *out);
// The border of every face and edge of a meshed shape as lines, for drawing: *starts has count + 1 entries into
// *points.
int occ_mesh_lines(Occ s, V **points, uint32_t **starts);

// ---- files ----------------------------------------------------------------------------------------------------------
typedef struct OccTree OccTree;
struct OccTree {
    Occ shape;         // with its place inside its parent; null when it has children
    Mat place;         // of a node with children
    const char *name;  // may be null
    const char *color; // "#rrggbb" or null
    const OccTree *children;
    int count;
};
bool occ_write_step(const OccTree *root, const char *path); // names, colours and places as build123d's export_step
Occ occ_read_step(const char *path);
bool occ_write_brep(Occ s, const char *path);
Occ occ_read_brep(const char *path);

#ifdef __cplusplus
}
#endif
