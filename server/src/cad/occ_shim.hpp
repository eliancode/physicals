// What the files of the shim (occ_*.cc) share. Nothing outside them includes this.
#pragma once
#include "cad/occ.h"

#include <BRep_Builder.hxx>
#include <BRep_Tool.hxx>
#include <Bnd_Box.hxx>
#include <NCollection_Array1.hxx>
#include <NCollection_IndexedDataMap.hxx>
#include <NCollection_List.hxx>
#include <Standard_Failure.hxx>
#include <Standard_Version.hxx>
#include <TopExp_Explorer.hxx>
#include <TopLoc_Location.hxx>
#include <TopTools_ShapeMapHasher.hxx>
#include <TopoDS.hxx>
#include <TopoDS_Compound.hxx>
#include <TopoDS_Edge.hxx>
#include <TopoDS_Face.hxx>
#include <TopoDS_Iterator.hxx>
#include <TopoDS_Shape.hxx>
#include <TopoDS_Solid.hxx>
#include <TopoDS_Vertex.hxx>
#include <TopoDS_Wire.hxx>
#include <gp_Dir.hxx>
#include <gp_Pnt.hxx>
#include <gp_Trsf.hxx>
#include <gp_Vec.hxx>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <exception>
#include <stdexcept>
#include <string>
#include <vector>

struct OccShape {
    TopoDS_Shape shape; // never null: an empty shape is an empty compound
};

namespace occ {

// OpenCASCADE 8 gave up its own names for these.
using ShapeList = NCollection_List<TopoDS_Shape>;
using ShapeListMap = NCollection_IndexedDataMap<TopoDS_Shape, ShapeList, TopTools_ShapeMapHasher>;
using Points = NCollection_Array1<gp_Pnt>;

void set_error(const char *format, ...) __attribute__((format(printf, 1, 2)));
void clear_error();

// Thrown inside the shim for what the caller did wrong; the message is the whole error line.
struct Refused : std::runtime_error {
    using std::runtime_error::runtime_error;
};
[[noreturn]] void refuse(const char *format, ...) __attribute__((format(printf, 1, 2)));

// What the kernel says about a failure of its own, or at least the failure's name. OpenCASCADE 8 changed how to ask.
inline const char *words_of(const Standard_Failure &e) {
#if OCC_VERSION_MAJOR >= 8
    return *e.what() ? e.what() : e.ExceptionType();
#else
    const char *words = e.GetMessageString();
    return words && *words ? words : e.DynamicType()->Name();
#endif
}

// "what: the kernel's words (hint)" on one line.
void set_failure(const char *what, const char *words, const char *hint);

// Runs `body`, and turns every exception into `failed` and an error line.
template <class T, class Body> T guard(const char *what, const char *hint, T failed, Body body) {
    try {
        return body();
    } catch (const Refused &e) { set_error("%s: %s", what, e.what()); } catch (const Standard_Failure &e) {
        set_failure(what, words_of(e), hint);
    } catch (const std::exception &e) { set_failure(what, e.what(), hint); } catch (...) {
        set_failure(what, "the kernel failed without saying why", hint);
    }
    return failed;
}

Occ wrap(const TopoDS_Shape &shape);      // a null shape becomes an empty one
const TopoDS_Shape &shape_of(Occ s);      // refuses a null handle
bool is_empty(const TopoDS_Shape &shape); // no vertex, edge or face
TopoDS_Compound empty_compound();
TopoDS_Compound compound_of(const std::vector<TopoDS_Shape> &items);
// Compounds dissolved, recursively, down to solids, shells, faces, wires, edges and vertices.
void elements(const TopoDS_Shape &shape, std::vector<TopoDS_Shape> &out);
TopoDS_Shape unwrap(TopoDS_Shape shape); // a compound with one child is that child
// Order of first occurrence, orientation of the last; no degenerated edges.
void subs(const TopoDS_Shape &shape, TopAbs_ShapeEnum kind, std::vector<TopoDS_Shape> &out);
int give(const std::vector<TopoDS_Shape> &items, Occ **out);

double finite(double x, const char *name);
double positive(double x, const char *name);
gp_Pnt pnt(V v, const char *name = "a point");
gp_Vec vec(V v, const char *name = "a vector");
gp_Dir dir(V v, const char *name = "a direction"); // refuses a zero vector
V from(const gp_Pnt &p);
V from(const gp_Vec &v);
V from(const gp_Dir &d);
gp_Trsf trsf(const Mat &m); // refuses what is not turned, moved, mirrored or evenly scaled
Mat mat(const gp_Trsf &t);
// No location at all for a place that does nothing: the kernel would count an identity it is given as one.
TopLoc_Location location(const gp_Trsf &t);

double volume(const TopoDS_Shape &shape); // as Shape.volume of build123d
double area(const TopoDS_Shape &shape);
bool valid(const TopoDS_Shape &shape);
TopoDS_Shape clean(const TopoDS_Shape &shape); // UnifySameDomain; the shape itself when that fails

void quiet(); // the kernel's chatter off

} // namespace occ
