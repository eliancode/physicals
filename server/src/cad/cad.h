// Parts in C. Include this file, write `Shape part(void)`, build it with cad_build.
//
//     #include "cad.h"
//
//     constexpr double LENGTH = 40;  // X
//     constexpr double WALL = 3;     // foot and upright
//     constexpr double HOLE = 3.4;   // for M3 screws
//
//     Shape part(void) {
//         Shape bracket = join(box(LENGTH, 20, WALL), move(box(WALL, 20, 30), WALL / 2 - LENGTH / 2, 0, 0));
//         Shape hole = cylinder(HOLE / 2, WALL);
//         for (int i = 0; i < 2; i++) bracket = cut(bracket, move(hole, -5 + 20 * i, 0, 0));
//         return bracket;
//     }
//
// Millimetres and degrees, Z up. Nothing is changed in place: every function returns a new shape, so keep the result.
// Sizes at the top as `constexpr double NAME = 12.5;  // note` show on the person's design card. Whole numbers divide
// as in C: 5 / 2 is 2, so write 5.0 / 2. printf shows up in the build's output. `Shape s = {}` is an empty shape, and
// joining it is fine, so a loop can start with it. Give your own functions names that are not in this list, and your
// sizes no name of math.h, such as y0 or y1.
//
// Below, a function gives a Shape unless something else stands in front, and a plain name is a number or, where it
// says so, a "text".
//
// SOLIDS. Centred on X and Y and standing on z = 0, except where it says otherwise:
//   box(x, y, z)                                       a box
//   block(V from, V to)                                a box between two opposite corners, where they are
//   rounded_box(x, y, z, r)                            a box with its upright edges rounded
//   cylinder(r, h)                                     r is the radius
//   tube(r_outside, r_inside, h)
//   cone(r_bottom, r_top, h)                           either radius may be 0
//   sphere(r)                                          centred on the origin
//   torus(r_ring, r_tube)                              centred on the origin, lying flat
//   hole(d, depth)                                     to cut with: d is the diameter, from z = 0 down
//   counterbore(d, depth, head_d, head_depth)          the same, with room for a screw head
//   countersink(d, depth, head_d)                      the same, for a 90 degree countersunk head
//
// TOGETHER:
//   join(...)                                          one shape out of several: join(a, b, c)
//   cut(Shape from, ...)                               the first without the others: cut(body, a, b)
//   common(Shape a, Shape b)                           what both share
//   join_all(const Shape *shapes, int count)           from an array: much faster than joining in a loop
//   cut_all(Shape from, const Shape *shapes, int count)
//   half(Shape s, V at, V toward)                      the side of the plane through `at` that `toward` shows
//
// PLACES. Turning is counterclockwise when the axis points at you. In a design of several parts, move and turn only
// place a part: it prints as it was before them (see print_as). scale and mirror change the part itself:
//   move(Shape s, x, y, z)
//   turn_x(Shape s, degrees)                           about the X axis through the origin
//   turn_y(Shape s, degrees)
//   turn_z(Shape s, degrees)
//   turn(Shape s, V at, V axis, degrees)               about any line
//   mirror(Shape s, V at, V normal)                    the mirror image in a plane
//   scale(Shape s, factor)                             from the origin
//   centered(Shape s)                                  its middle at the origin
//   on_bed(Shape s)                                    its lowest point at z = 0
//   grid(Shape s, int nx, int ny, dx, dy)              copies in rows, centred on the origin
//   ring(Shape s, int count)                           copies turned about the Z axis
//
// FLAT SHAPES, drawn on z = 0 and centred, to extrude, revolve, loft or sweep. join, cut and common work on them too:
//   rect(x, y)
//   rounded_rect(x, y, r)
//   circle(r)
//   ellipse(rx, ry)
//   slot(length, width)                                length includes the round ends
//   ngon(int sides, r)                                 r reaches to the corners; the first is on +X
//   polygon(V, V, ...)                                 polygon(V(0, 0), V(10, 0), V(0, 5)), where it is
//   text(words, size, font)                            size: height of a line. font: a .ttf file, or null
//   grow(Shape s, by)                                  larger on every side, or smaller; solids too
//   round_corners(Shape flat, r)
//   stand_xz(Shape flat)                               upright: its x, y become X, Z; extrudes toward -Y
//   stand_yz(Shape flat)                               upright: its x, y become Y, Z; extrudes toward +X
//
// PATHS, for outlines with curves and for sweeps. They may leave z = 0:
//   Path path(V start)
//   void line_to(Path p, V to)
//   void arc_to(Path p, V through, V to)
//   void curve_to(Path p, V control1, V control2, V to)  a Bezier curve
//   void smooth_to(Path p, V, V, ...)                  one smooth curve through all these points
//   fill(Path p)                                       the flat shape inside it, closed with a line
//   wire(Path p)                                       the line itself, for sweep
//   helix(r, pitch, height)                            a line for sweep, starting at (r, 0, 0)
//
// FROM FLAT TO SOLID:
//   extrude(Shape flat, height)                        square to it; a negative height goes the other way. Level
//                                                      shapes go up; upright outlines toward -Y, or +X in the Y-Z plane
//   extrude_taper(Shape flat, height, degrees)         the walls lean inward by that angle
//   revolve(Shape flat, V at, V axis, degrees)
//   loft(...)                                          a solid through these flat shapes, in this order
//   sweep(Shape flat, Shape along)                     flat must stand across the start of the line
//
// EDGES AND FACES. Choose some, then round or hollow. Choosing none is an error that says so:
//   Edges edges(Shape s)                               all of them
//   Edges edges_of(Faces f)                            the edges around these faces
//   Edges edges_along(Edges e, V direction)            the straight ones parallel to it
//   Edges edges_on(Edges e, V at, V normal)            those that lie in this plane
//   Edges edges_inside(Edges e, V min, V max)          those that lie completely in this box
//   Edges edges_round(Edges e, r)                      circles and arcs of this radius; 0 for any
//   Edges edges_near(Edges e, V point)                 the one nearest to a point
//   Edges edges_plus(Edges a, Edges b)
//   Edges edges_minus(Edges a, Edges b)
//   int edges_count(Edges e)
//   Faces faces(Shape s)
//   Faces faces_facing(Faces f, V direction)           the flat ones that look that way
//   Faces faces_on(Faces f, V at, V normal)            the flat ones in this plane
//   Faces faces_near(Faces f, V point)                 the one nearest to a point
//   Faces faces_plus(Faces a, Faces b)
//   int faces_count(Faces f)
//   flat_of(Faces f)                                   one flat face as a flat shape, to extrude from it
//   fillet(Shape s, Edges e, r)                        rounds edges of s
//   chamfer(Shape s, Edges e, size)
//   hollow(Shape s, Faces open, wall)                  leaves walls inside the outline, without `open` faces
//
// KNOWING:
//   Bounds bounds(Shape s)                             min, max, size and middle
//   double volume(Shape s)                             mm3
//   double area(Shape s)                               mm2
//   double distance(Shape a, Shape b)                  0 when they touch
//   bool contains(Shape s, V point)
//   int bodies(Shape s)                                how many separate solids
//   body(Shape s, int index)                           one of them, from 0
//   load(step_file)                                    an existing part; the path is relative to this file
//   void check(bool ok, message, ...)                  stops the build with this message (as printf) if false
//
// SEVERAL PARTS. Draw each part flat on z = 0 as it prints, label it, place it (one shape several times for copies)
// and return a group. The functions below want the very shapes that are in the group. In a motion of a chain, the far
// joint comes first:
//   label(Shape s, name, color)                        color is "#5b8def" or null. Placing keeps both
//   group(name, ...)                                   return group("hinged box", box, lid, pin)
//   group_all(name, const Shape *shapes, int count)    the same from an array
//   every(name)                                        for the functions below: every part with this label
//   parts(...)                                         for the functions below: several parts
//   void motion(name)                                  how it works: a move such as "Open the lid", then its parts
//   void turns(Shape part, degrees, V at, V axis)      ... this part turns in it
//   void slides(Shape part, V by)                      ... this part slides in it
//   void follows(Shape part, const Place *places, int count)  ... this part passes through these places
//   void during(start, end)                            ... the line before only in this share of the move, 0 to 1
//   void step(what, Shape part)                        putting it together, one action at a time; part may be {}
//   void step_from(what, Shape part, V from)           ... and where the part comes from, seen from its place
//   void buy(name, int count, note)                    not printed. count 0: one per part with that label
//   void tool(name)                                    what it takes to put it together
//   void print_as(name, x, y, z)                       turn this part for printing, if it is not drawn so
#pragma once
// clang-format off
#ifndef __cplusplus
#include <math.h>
#include <stdio.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct V { double x, y, z; } V; // V(1, 2, 3), or V(1, 2) with z = 0
typedef struct Shape { int id; } Shape;
typedef struct Path { int id; } Path;
typedef struct Edges { int id; } Edges;
typedef struct Faces { int id; } Faces;
typedef struct Bounds { V min, max, size, middle; } Bounds;
typedef struct Place { V at, turn; } Place; // turned about X, then its own Y, then its own Z, then moved
typedef struct CadAt { const char *file; int line; } CadAt;
#define CAD_END_SHAPE_ {-1}         // ends a list of shapes
#define CAD_END_V_ {-0x1p1023, 0, 0} // ends a list of points

#ifndef CAD_NO_NAMES
Shape part(void); // yours
#define V(...) ((V){__VA_ARGS__})
#define X_AXIS V(1, 0, 0)
#define Y_AXIS V(0, 1, 0)
#define Z_AXIS V(0, 0, 1)
#define CAD_AT_ ((CadAt){__FILE__, __LINE__})
#endif

// Each function is called through a macro of its name that adds the line it is on, for error messages. So a variable
// may have the same name: `Shape box = box(1, 2, 3);` is fine.
[[nodiscard]] Shape cad_box_(CadAt line, double x, double y, double z);
[[nodiscard]] Shape cad_block_(CadAt line, V from, V to);
[[nodiscard]] Shape cad_rounded_box_(CadAt line, double x, double y, double z, double r);
[[nodiscard]] Shape cad_cylinder_(CadAt line, double r, double h);
[[nodiscard]] Shape cad_tube_(CadAt line, double r_outside, double r_inside, double h);
[[nodiscard]] Shape cad_cone_(CadAt line, double r_bottom, double r_top, double h);
[[nodiscard]] Shape cad_sphere_(CadAt line, double r);
[[nodiscard]] Shape cad_torus_(CadAt line, double r_ring, double r_tube);
[[nodiscard]] Shape cad_hole_(CadAt line, double d, double depth);
[[nodiscard]] Shape cad_counterbore_(CadAt line, double d, double depth, double head_d, double head_depth);
[[nodiscard]] Shape cad_countersink_(CadAt line, double d, double depth, double head_d);
[[nodiscard]] Shape cad_join_(CadAt line, const Shape *items);
[[nodiscard]] Shape cad_cut_(CadAt line, Shape from, const Shape *items);
[[nodiscard]] Shape cad_common_(CadAt line, Shape a, Shape b);
[[nodiscard]] Shape cad_join_all_(CadAt line, const Shape *shapes, int count);
[[nodiscard]] Shape cad_cut_all_(CadAt line, Shape from, const Shape *shapes, int count);
[[nodiscard]] Shape cad_half_(CadAt line, Shape s, V at, V toward);
[[nodiscard]] Shape cad_move_(CadAt line, Shape s, double x, double y, double z);
[[nodiscard]] Shape cad_turn_x_(CadAt line, Shape s, double degrees);
[[nodiscard]] Shape cad_turn_y_(CadAt line, Shape s, double degrees);
[[nodiscard]] Shape cad_turn_z_(CadAt line, Shape s, double degrees);
[[nodiscard]] Shape cad_turn_(CadAt line, Shape s, V at, V axis, double degrees);
[[nodiscard]] Shape cad_mirror_(CadAt line, Shape s, V at, V normal);
[[nodiscard]] Shape cad_scale_(CadAt line, Shape s, double factor);
[[nodiscard]] Shape cad_centered_(CadAt line, Shape s);
[[nodiscard]] Shape cad_on_bed_(CadAt line, Shape s);
[[nodiscard]] Shape cad_grid_(CadAt line, Shape s, int nx, int ny, double dx, double dy);
[[nodiscard]] Shape cad_ring_(CadAt line, Shape s, int count);
[[nodiscard]] Shape cad_rect_(CadAt line, double x, double y);
[[nodiscard]] Shape cad_rounded_rect_(CadAt line, double x, double y, double r);
[[nodiscard]] Shape cad_circle_(CadAt line, double r);
[[nodiscard]] Shape cad_ellipse_(CadAt line, double rx, double ry);
[[nodiscard]] Shape cad_slot_(CadAt line, double length, double width);
[[nodiscard]] Shape cad_ngon_(CadAt line, int sides, double r);
[[nodiscard]] Shape cad_polygon_(CadAt line, const V *items);
[[nodiscard]] Shape cad_text_(CadAt line, const char *words, double size, const char *font);
[[nodiscard]] Shape cad_grow_(CadAt line, Shape s, double by);
[[nodiscard]] Shape cad_round_corners_(CadAt line, Shape flat, double r);
[[nodiscard]] Shape cad_stand_xz_(CadAt line, Shape flat);
[[nodiscard]] Shape cad_stand_yz_(CadAt line, Shape flat);
[[nodiscard]] Path cad_path_(CadAt line, V start);
void cad_line_to_(CadAt line, Path p, V to);
void cad_arc_to_(CadAt line, Path p, V through, V to);
void cad_curve_to_(CadAt line, Path p, V control1, V control2, V to);
void cad_smooth_to_(CadAt line, Path p, const V *items);
[[nodiscard]] Shape cad_fill_(CadAt line, Path p);
[[nodiscard]] Shape cad_wire_(CadAt line, Path p);
[[nodiscard]] Shape cad_helix_(CadAt line, double r, double pitch, double height);
[[nodiscard]] Shape cad_extrude_(CadAt line, Shape flat, double height);
[[nodiscard]] Shape cad_extrude_taper_(CadAt line, Shape flat, double height, double degrees);
[[nodiscard]] Shape cad_revolve_(CadAt line, Shape flat, V at, V axis, double degrees);
[[nodiscard]] Shape cad_loft_(CadAt line, const Shape *items);
[[nodiscard]] Shape cad_sweep_(CadAt line, Shape flat, Shape along);
[[nodiscard]] Edges cad_edges_(CadAt line, Shape s);
[[nodiscard]] Edges cad_edges_of_(CadAt line, Faces f);
[[nodiscard]] Edges cad_edges_along_(CadAt line, Edges e, V direction);
[[nodiscard]] Edges cad_edges_on_(CadAt line, Edges e, V at, V normal);
[[nodiscard]] Edges cad_edges_inside_(CadAt line, Edges e, V min, V max);
[[nodiscard]] Edges cad_edges_round_(CadAt line, Edges e, double r);
[[nodiscard]] Edges cad_edges_near_(CadAt line, Edges e, V point);
[[nodiscard]] Edges cad_edges_plus_(CadAt line, Edges a, Edges b);
[[nodiscard]] Edges cad_edges_minus_(CadAt line, Edges a, Edges b);
[[nodiscard]] int cad_edges_count_(CadAt line, Edges e);
[[nodiscard]] Faces cad_faces_(CadAt line, Shape s);
[[nodiscard]] Faces cad_faces_facing_(CadAt line, Faces f, V direction);
[[nodiscard]] Faces cad_faces_on_(CadAt line, Faces f, V at, V normal);
[[nodiscard]] Faces cad_faces_near_(CadAt line, Faces f, V point);
[[nodiscard]] Faces cad_faces_plus_(CadAt line, Faces a, Faces b);
[[nodiscard]] int cad_faces_count_(CadAt line, Faces f);
[[nodiscard]] Shape cad_flat_of_(CadAt line, Faces f);
[[nodiscard]] Shape cad_fillet_(CadAt line, Shape s, Edges e, double r);
[[nodiscard]] Shape cad_chamfer_(CadAt line, Shape s, Edges e, double size);
[[nodiscard]] Shape cad_hollow_(CadAt line, Shape s, Faces open, double wall);
[[nodiscard]] Bounds cad_bounds_(CadAt line, Shape s);
[[nodiscard]] double cad_volume_(CadAt line, Shape s);
[[nodiscard]] double cad_area_(CadAt line, Shape s);
[[nodiscard]] double cad_distance_(CadAt line, Shape a, Shape b);
[[nodiscard]] bool cad_contains_(CadAt line, Shape s, V point);
[[nodiscard]] int cad_bodies_(CadAt line, Shape s);
[[nodiscard]] Shape cad_body_(CadAt line, Shape s, int index);
[[nodiscard]] Shape cad_load_(CadAt line, const char *step_file);
void cad_check_(CadAt line, bool ok, const char *message, ...) __attribute__((format(printf, 3, 4)));
[[nodiscard]] Shape cad_label_(CadAt line, Shape s, const char *name, const char *color);
[[nodiscard]] Shape cad_group_(CadAt line, const char *name, const Shape *items);
[[nodiscard]] Shape cad_group_all_(CadAt line, const char *name, const Shape *shapes, int count);
[[nodiscard]] Shape cad_every_(CadAt line, const char *name);
[[nodiscard]] Shape cad_parts_(CadAt line, const Shape *items);
void cad_motion_(CadAt line, const char *name);
void cad_turns_(CadAt line, Shape part, double degrees, V at, V axis);
void cad_slides_(CadAt line, Shape part, V by);
void cad_follows_(CadAt line, Shape part, const Place *places, int count);
void cad_during_(CadAt line, double start, double end);
void cad_step_(CadAt line, const char *what, Shape part);
void cad_step_from_(CadAt line, const char *what, Shape part, V from);
void cad_buy_(CadAt line, const char *name, int count, const char *note);
void cad_tool_(CadAt line, const char *name);
void cad_print_as_(CadAt line, const char *name, double x, double y, double z);

#ifdef __cplusplus
}
#endif

#ifndef CAD_NO_NAMES
#define box(...) cad_box_(CAD_AT_, __VA_ARGS__)
#define block(...) cad_block_(CAD_AT_, __VA_ARGS__)
#define rounded_box(...) cad_rounded_box_(CAD_AT_, __VA_ARGS__)
#define cylinder(...) cad_cylinder_(CAD_AT_, __VA_ARGS__)
#define tube(...) cad_tube_(CAD_AT_, __VA_ARGS__)
#define cone(...) cad_cone_(CAD_AT_, __VA_ARGS__)
#define sphere(...) cad_sphere_(CAD_AT_, __VA_ARGS__)
#define torus(...) cad_torus_(CAD_AT_, __VA_ARGS__)
#define hole(...) cad_hole_(CAD_AT_, __VA_ARGS__)
#define counterbore(...) cad_counterbore_(CAD_AT_, __VA_ARGS__)
#define countersink(...) cad_countersink_(CAD_AT_, __VA_ARGS__)
#define join(...) cad_join_(CAD_AT_, (Shape[]){__VA_ARGS__, CAD_END_SHAPE_})
#define cut(from_, ...) cad_cut_(CAD_AT_, from_, (Shape[]){__VA_ARGS__, CAD_END_SHAPE_})
#define common(...) cad_common_(CAD_AT_, __VA_ARGS__)
#define join_all(...) cad_join_all_(CAD_AT_, __VA_ARGS__)
#define cut_all(...) cad_cut_all_(CAD_AT_, __VA_ARGS__)
#define half(...) cad_half_(CAD_AT_, __VA_ARGS__)
#define move(...) cad_move_(CAD_AT_, __VA_ARGS__)
#define turn_x(...) cad_turn_x_(CAD_AT_, __VA_ARGS__)
#define turn_y(...) cad_turn_y_(CAD_AT_, __VA_ARGS__)
#define turn_z(...) cad_turn_z_(CAD_AT_, __VA_ARGS__)
#define turn(...) cad_turn_(CAD_AT_, __VA_ARGS__)
#define mirror(...) cad_mirror_(CAD_AT_, __VA_ARGS__)
#define scale(...) cad_scale_(CAD_AT_, __VA_ARGS__)
#define centered(...) cad_centered_(CAD_AT_, __VA_ARGS__)
#define on_bed(...) cad_on_bed_(CAD_AT_, __VA_ARGS__)
#define grid(...) cad_grid_(CAD_AT_, __VA_ARGS__)
#define ring(...) cad_ring_(CAD_AT_, __VA_ARGS__)
#define rect(...) cad_rect_(CAD_AT_, __VA_ARGS__)
#define rounded_rect(...) cad_rounded_rect_(CAD_AT_, __VA_ARGS__)
#define circle(...) cad_circle_(CAD_AT_, __VA_ARGS__)
#define ellipse(...) cad_ellipse_(CAD_AT_, __VA_ARGS__)
#define slot(...) cad_slot_(CAD_AT_, __VA_ARGS__)
#define ngon(...) cad_ngon_(CAD_AT_, __VA_ARGS__)
#define polygon(...) cad_polygon_(CAD_AT_, (V[]){__VA_ARGS__, CAD_END_V_})
#define text(...) cad_text_(CAD_AT_, __VA_ARGS__)
#define grow(...) cad_grow_(CAD_AT_, __VA_ARGS__)
#define round_corners(...) cad_round_corners_(CAD_AT_, __VA_ARGS__)
#define stand_xz(...) cad_stand_xz_(CAD_AT_, __VA_ARGS__)
#define stand_yz(...) cad_stand_yz_(CAD_AT_, __VA_ARGS__)
#define path(...) cad_path_(CAD_AT_, __VA_ARGS__)
#define line_to(...) cad_line_to_(CAD_AT_, __VA_ARGS__)
#define arc_to(...) cad_arc_to_(CAD_AT_, __VA_ARGS__)
#define curve_to(...) cad_curve_to_(CAD_AT_, __VA_ARGS__)
#define smooth_to(p_, ...) cad_smooth_to_(CAD_AT_, p_, (V[]){__VA_ARGS__, CAD_END_V_})
#define fill(...) cad_fill_(CAD_AT_, __VA_ARGS__)
#define wire(...) cad_wire_(CAD_AT_, __VA_ARGS__)
#define helix(...) cad_helix_(CAD_AT_, __VA_ARGS__)
#define extrude(...) cad_extrude_(CAD_AT_, __VA_ARGS__)
#define extrude_taper(...) cad_extrude_taper_(CAD_AT_, __VA_ARGS__)
#define revolve(...) cad_revolve_(CAD_AT_, __VA_ARGS__)
#define loft(...) cad_loft_(CAD_AT_, (Shape[]){__VA_ARGS__, CAD_END_SHAPE_})
#define sweep(...) cad_sweep_(CAD_AT_, __VA_ARGS__)
#define edges(...) cad_edges_(CAD_AT_, __VA_ARGS__)
#define edges_of(...) cad_edges_of_(CAD_AT_, __VA_ARGS__)
#define edges_along(...) cad_edges_along_(CAD_AT_, __VA_ARGS__)
#define edges_on(...) cad_edges_on_(CAD_AT_, __VA_ARGS__)
#define edges_inside(...) cad_edges_inside_(CAD_AT_, __VA_ARGS__)
#define edges_round(...) cad_edges_round_(CAD_AT_, __VA_ARGS__)
#define edges_near(...) cad_edges_near_(CAD_AT_, __VA_ARGS__)
#define edges_plus(...) cad_edges_plus_(CAD_AT_, __VA_ARGS__)
#define edges_minus(...) cad_edges_minus_(CAD_AT_, __VA_ARGS__)
#define edges_count(...) cad_edges_count_(CAD_AT_, __VA_ARGS__)
#define faces(...) cad_faces_(CAD_AT_, __VA_ARGS__)
#define faces_facing(...) cad_faces_facing_(CAD_AT_, __VA_ARGS__)
#define faces_on(...) cad_faces_on_(CAD_AT_, __VA_ARGS__)
#define faces_near(...) cad_faces_near_(CAD_AT_, __VA_ARGS__)
#define faces_plus(...) cad_faces_plus_(CAD_AT_, __VA_ARGS__)
#define faces_count(...) cad_faces_count_(CAD_AT_, __VA_ARGS__)
#define flat_of(...) cad_flat_of_(CAD_AT_, __VA_ARGS__)
#define fillet(...) cad_fillet_(CAD_AT_, __VA_ARGS__)
#define chamfer(...) cad_chamfer_(CAD_AT_, __VA_ARGS__)
#define hollow(...) cad_hollow_(CAD_AT_, __VA_ARGS__)
#define bounds(...) cad_bounds_(CAD_AT_, __VA_ARGS__)
#define volume(...) cad_volume_(CAD_AT_, __VA_ARGS__)
#define area(...) cad_area_(CAD_AT_, __VA_ARGS__)
#define distance(...) cad_distance_(CAD_AT_, __VA_ARGS__)
#define contains(...) cad_contains_(CAD_AT_, __VA_ARGS__)
#define bodies(...) cad_bodies_(CAD_AT_, __VA_ARGS__)
#define body(...) cad_body_(CAD_AT_, __VA_ARGS__)
#define load(...) cad_load_(CAD_AT_, __VA_ARGS__)
#define check(...) cad_check_(CAD_AT_, __VA_ARGS__)
#define label(...) cad_label_(CAD_AT_, __VA_ARGS__)
#define group(name_, ...) cad_group_(CAD_AT_, name_, (Shape[]){__VA_ARGS__, CAD_END_SHAPE_})
#define group_all(...) cad_group_all_(CAD_AT_, __VA_ARGS__)
#define every(...) cad_every_(CAD_AT_, __VA_ARGS__)
#define parts(...) cad_parts_(CAD_AT_, (Shape[]){__VA_ARGS__, CAD_END_SHAPE_})
#define motion(...) cad_motion_(CAD_AT_, __VA_ARGS__)
#define turns(...) cad_turns_(CAD_AT_, __VA_ARGS__)
#define slides(...) cad_slides_(CAD_AT_, __VA_ARGS__)
#define follows(...) cad_follows_(CAD_AT_, __VA_ARGS__)
#define during(...) cad_during_(CAD_AT_, __VA_ARGS__)
#define step(...) cad_step_(CAD_AT_, __VA_ARGS__)
#define step_from(...) cad_step_from_(CAD_AT_, __VA_ARGS__)
#define buy(...) cad_buy_(CAD_AT_, __VA_ARGS__)
#define tool(...) cad_tool_(CAD_AT_, __VA_ARGS__)
#define print_as(...) cad_print_as_(CAD_AT_, __VA_ARGS__)
#endif
