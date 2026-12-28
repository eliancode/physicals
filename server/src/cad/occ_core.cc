// Errors, handles, what a shape is made of, places and the numbers of a shape.
#include "cad/occ_shim.hpp"

#include <BRepAdaptor_Curve.hxx>
#include <BRepAdaptor_Surface.hxx>
#include <BRepBndLib.hxx>
#include <BRepBuilderAPI_Transform.hxx>
#include <BRepCheck_Analyzer.hxx>
#include <BRepExtrema_DistShapeShape.hxx>
#include <BRepGProp.hxx>
#include <BRepTools.hxx>
#include <GProp_GProps.hxx>
#include <Message.hxx>
#include <Message_Messenger.hxx>
#include <Message_Printer.hxx>
#include <NCollection_DataMap.hxx>
#include <ShapeFix_Solid.hxx>
#include <ShapeUpgrade_UnifySameDomain.hxx>
#include <TopExp.hxx>
#include <TopTools_IndexedDataMapOfShapeListOfShape.hxx>
#include <TopTools_ListOfShape.hxx>

#include <cstdarg>

namespace {

char last_error[1024];

} // namespace

namespace occ {

void clear_error() { last_error[0] = 0; }

static void put_error(const char *format, va_list args) {
    vsnprintf(last_error, sizeof last_error, format, args);
    for (char *p = last_error; *p; p++)
        if (*p == '\n' || *p == '\r' || *p == '\t') *p = ' ';
}

void set_error(const char *format, ...) {
    va_list args;
    va_start(args, format);
    put_error(format, args);
    va_end(args);
}

void refuse(const char *format, ...) {
    char text[768];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof text, format, args);
    va_end(args);
    throw Refused(text);
}

void set_failure(const char *what, const char *words, const char *hint) {
    if (hint && *hint)
        set_error("%s: the kernel failed: %s (%s)", what, words, hint);
    else
        set_error("%s: the kernel failed: %s", what, words);
}

Occ wrap(const TopoDS_Shape &shape) { return new OccShape{shape.IsNull() ? TopoDS_Shape(empty_compound()) : shape}; }

const TopoDS_Shape &shape_of(Occ s) {
    if (!s) refuse("no shape was given (did an earlier step fail?)");
    return s->shape;
}

bool is_empty(const TopoDS_Shape &shape) {
    if (shape.IsNull()) return true;
    for (TopAbs_ShapeEnum kind : {TopAbs_VERTEX, TopAbs_EDGE, TopAbs_FACE})
        if (TopExp_Explorer(shape, kind).More()) return false;
    return true;
}

TopoDS_Compound empty_compound() {
    TopoDS_Compound compound;
    BRep_Builder().MakeCompound(compound);
    return compound;
}

TopoDS_Compound compound_of(const std::vector<TopoDS_Shape> &items) {
    TopoDS_Compound compound = empty_compound();
    BRep_Builder builder;
    for (const TopoDS_Shape &item : items)
        if (!item.IsNull()) builder.Add(compound, item);
    return compound;
}

void elements(const TopoDS_Shape &shape, std::vector<TopoDS_Shape> &out) {
    if (shape.IsNull()) return;
    if (shape.ShapeType() != TopAbs_COMPOUND) {
        out.push_back(shape);
        return;
    }
    for (TopoDS_Iterator it(shape); it.More(); it.Next()) elements(it.Value(), out);
}

TopoDS_Shape unwrap(TopoDS_Shape shape) {
    while (!shape.IsNull() && shape.ShapeType() == TopAbs_COMPOUND) {
        TopoDS_Iterator it(shape);
        if (!it.More()) break;
        TopoDS_Shape child = it.Value();
        it.Next();
        if (it.More()) break;
        shape = child;
    }
    return shape;
}

void subs(const TopoDS_Shape &shape, TopAbs_ShapeEnum kind, std::vector<TopoDS_Shape> &out) {
    NCollection_DataMap<TopoDS_Shape, size_t, TopTools_ShapeMapHasher> seen;
    for (TopExp_Explorer it(shape, kind); it.More(); it.Next()) {
        const TopoDS_Shape &sub = it.Current();
        if (kind == TopAbs_EDGE && BRep_Tool::Degenerated(TopoDS::Edge(sub))) continue;
        if (const size_t *at = seen.Seek(sub)) {
            out[*at] = sub; // the orientation of the last occurrence
        } else {
            seen.Bind(sub, out.size());
            out.push_back(sub);
        }
    }
}

int give(const std::vector<TopoDS_Shape> &items, Occ **out) {
    Occ *list = new Occ[items.size() + 1];
    for (size_t i = 0; i < items.size(); i++) list[i] = wrap(items[i]);
    list[items.size()] = nullptr;
    *out = list;
    return static_cast<int>(items.size());
}

double finite(double x, const char *name) {
    if (!std::isfinite(x)) refuse("%s must be a number, not %g", name, x);
    if (std::fabs(x) > 1e7) refuse("%s is %g, which is far outside any printable size", name, x);
    return x;
}

double positive(double x, const char *name) {
    finite(x, name);
    if (x < 1e-6) refuse("%s must be greater than 0, not %g", name, x);
    return x;
}

gp_Pnt pnt(V v, const char *name) { return gp_Pnt(finite(v.x, name), finite(v.y, name), finite(v.z, name)); }

gp_Vec vec(V v, const char *name) { return gp_Vec(finite(v.x, name), finite(v.y, name), finite(v.z, name)); }

gp_Dir dir(V v, const char *name) {
    gp_Vec d = vec(v, name);
    if (d.Magnitude() < 1e-9) refuse("%s must not be zero", name);
    return gp_Dir(d);
}

V from(const gp_Pnt &p) { return V{p.X(), p.Y(), p.Z()}; }
V from(const gp_Vec &v) { return V{v.X(), v.Y(), v.Z()}; }
V from(const gp_Dir &d) { return V{d.X(), d.Y(), d.Z()}; }

gp_Trsf trsf(const Mat &m) {
    for (const auto &row : m.m)
        for (double x : row) finite(x, "a place");
    // gp_Trsf would quietly straighten a sheared or unevenly scaled matrix, so look first.
    double scale2 = 0;
    for (int a = 0; a < 3; a++) {
        for (int b = a; b < 3; b++) {
            double dot = m.m[0][a] * m.m[0][b] + m.m[1][a] * m.m[1][b] + m.m[2][a] * m.m[2][b];
            if (a == 0 && b == 0) scale2 = dot;
            if (scale2 < 1e-18) refuse("a place that shrinks everything to a point");
            if (std::fabs(dot - (a == b ? scale2 : 0)) > 1e-6 * scale2)
                refuse("a place may only turn, move, mirror and scale evenly");
        }
    }
    // The kernel counts any matrix it is given as a place, also one that does nothing: a group with such a place would
    // be written to STEP as an instance of itself.
    bool nothing = true;
    for (int row = 0; row < 3; row++)
        for (int col = 0; col < 4; col++) nothing = nothing && std::fabs(m.m[row][col] - (row == col)) < 1e-12;
    gp_Trsf t;
    if (nothing) return t;
    t.SetValues(m.m[0][0], m.m[0][1], m.m[0][2], m.m[0][3], m.m[1][0], m.m[1][1], m.m[1][2], m.m[1][3], m.m[2][0],
                m.m[2][1], m.m[2][2], m.m[2][3]);
    return t;
}

TopLoc_Location location(const gp_Trsf &t) {
    if (t.Form() == gp_Identity) return TopLoc_Location();
    return TopLoc_Location(t);
}

Mat mat(const gp_Trsf &t) {
    Mat m;
    for (int row = 0; row < 3; row++)
        for (int col = 0; col < 4; col++) m.m[row][col] = t.Value(row + 1, col + 1);
    return m;
}

static double solid_volume(const TopoDS_Shape &solid) {
    GProp_GProps props;
    BRepGProp::VolumeProperties(solid, props);
    return props.Mass();
}

static double solid_volume(const TopoDS_Shape &solid);
static double shell_volume(const TopoDS_Shape &shell);

// build123d: of every compound, however deeply nested in compounds, the direct children that are solids or shells.
static void compound_volume(const TopoDS_Shape &compound, double &solids, double &shells) {
    for (TopoDS_Iterator it(compound); it.More(); it.Next()) {
        const TopoDS_Shape &child = it.Value();
        if (child.ShapeType() == TopAbs_COMPOUND) compound_volume(child, solids, shells);
        if (child.ShapeType() == TopAbs_SOLID) solids += solid_volume(child);
        if (child.ShapeType() == TopAbs_SHELL) shells += shell_volume(child);
    }
}

// build123d: a free shell counts only when every edge of it joins exactly two faces.
static double shell_volume(const TopoDS_Shape &shell) {
    TopTools_IndexedDataMapOfShapeListOfShape faces;
    TopExp::MapShapesAndAncestors(shell, TopAbs_EDGE, TopAbs_FACE, faces);
    if (faces.Extent() == 0) return 0;
    for (int i = 1; i <= faces.Extent(); i++) {
        if (BRep_Tool::Degenerated(TopoDS::Edge(faces.FindKey(i)))) continue;
        if (faces.FindFromIndex(i).Extent() != 2) return 0;
    }
    return solid_volume(ShapeFix_Solid().SolidFromShell(TopoDS::Shell(shell)));
}

double volume(const TopoDS_Shape &shape) {
    switch (shape.ShapeType()) {
    case TopAbs_SOLID: return solid_volume(shape);
    case TopAbs_SHELL: return shell_volume(shape);
    case TopAbs_COMPSOLID: {
        double sum = 0;
        for (TopExp_Explorer it(shape, TopAbs_SOLID); it.More(); it.Next()) sum += solid_volume(it.Current());
        return sum;
    }
    case TopAbs_COMPOUND: break;
    default: return 0;
    }
    double solids = 0, shells = 0;
    compound_volume(shape, solids, shells);
    return solids + shells;
}

double area(const TopoDS_Shape &shape) {
    GProp_GProps props;
    BRepGProp::SurfaceProperties(shape, props);
    return props.Mass();
}

bool valid(const TopoDS_Shape &shape) {
    if (is_empty(shape)) return true;
    // The kernel's parallel check crashes on some broken shapes less gracefully than the serial one, but it is what
    // the worker used.
    BRepCheck_Analyzer check(shape);
    check.SetParallel(true);
    return check.IsValid();
}

TopoDS_Shape clean(const TopoDS_Shape &shape) {
    if (is_empty(shape)) return shape;
    try {
        ShapeUpgrade_UnifySameDomain unify(shape, true, true, true);
        unify.AllowInternalEdges(false);
        unify.Build();
        if (!unify.Shape().IsNull()) return unify.Shape();
    } catch (const Standard_Failure &) {
        // build123d keeps the shape as it was
    }
    return shape;
}

void quiet() {
    static bool done = false;
    if (done) return;
    done = true;
    for (const Handle(Message_Printer) &printer : Message::DefaultMessenger()->Printers())
        printer->SetTraceLevel(Message_Fail);
}

} // namespace occ

using namespace occ;

namespace {

bool flat_normal(const TopoDS_Shape &face, gp_Vec &normal) {
    BRepAdaptor_Surface surface(TopoDS::Face(face));
    if (surface.GetType() != GeomAbs_Plane) return false;
    gp_Pnt p;
    gp_Vec du, dv;
    surface.D1(surface.FirstUParameter(), surface.FirstVParameter(), p, du, dv);
    normal = du.Crossed(dv);
    if (face.Orientation() == TopAbs_REVERSED) normal.Reverse();
    return true;
}

// Seen from inside a solid the kernel keeps a mirrored face right. A face on its own has to look the way the mirror
// image of the old one looks, or extruding it would go the wrong way. `was` and `now` have the same structure.
TopoDS_Shape mirrored_faces(const TopoDS_Shape &was, const TopoDS_Shape &now, const gp_Trsf &by) {
    if (now.ShapeType() == TopAbs_FACE) {
        gp_Vec before, after;
        if (flat_normal(was, before) && flat_normal(now, after) && after.Dot(before.Transformed(by)) < 0)
            return now.Reversed();
        return now;
    }
    if (now.ShapeType() != TopAbs_COMPOUND) return now;
    TopoDS_Compound result = empty_compound();
    TopoDS_Iterator old(was), child(now);
    for (; old.More() && child.More(); old.Next(), child.Next())
        BRep_Builder().Add(result, mirrored_faces(old.Value(), child.Value(), by));
    return result;
}

} // namespace

// Booleans and the other builders warn on the messenger; silence it before anything runs.
namespace {
struct Quiet {
    Quiet() {
        try {
            quiet();
        } catch (...) {
            // nothing to report it to yet
        }
    }
} quiet_at_start;
} // namespace

extern "C" {

const char *occ_error(void) { return last_error[0] ? last_error : "no error"; }

// ---- what a shape is made of ----------------------------------------------------------------------------------------

OccKind occ_kind(Occ s) {
    if (!s) return OCC_COMPOUND;
    static_assert(static_cast<int>(TopAbs_VERTEX) == static_cast<int>(OCC_VERTEX));
    static_assert(static_cast<int>(TopAbs_COMPOUND) == static_cast<int>(OCC_COMPOUND));
    return static_cast<OccKind>(s->shape.ShapeType());
}

bool occ_empty(Occ s) {
    if (!s) return true;
    return guard("looking at a shape", "", true, [&] { return is_empty(s->shape); });
}

int occ_subs(Occ s, OccKind kind, Occ **out) {
    *out = nullptr;
    return guard("listing the parts of a shape", "", -1, [&] {
        std::vector<TopoDS_Shape> found;
        if (s) subs(s->shape, static_cast<TopAbs_ShapeEnum>(kind), found);
        return give(found, out);
    });
}

int occ_children(Occ s, Occ **out) {
    *out = nullptr;
    return guard("listing the parts of a shape", "", -1, [&] {
        std::vector<TopoDS_Shape> found;
        if (s)
            for (TopoDS_Iterator it(s->shape); it.More(); it.Next()) found.push_back(it.Value());
        return give(found, out);
    });
}

bool occ_same(Occ a, Occ b) { return a && b && a->shape.IsSame(b->shape); }

bool occ_partner(Occ a, Occ b) { return a && b && a->shape.IsPartner(b->shape); }

uint64_t occ_key(Occ s) {
    if (!s) return 0;
    return static_cast<uint64_t>(TopTools_ShapeMapHasher()(s->shape));
}

bool occ_reversed(Occ s) { return s && s->shape.Orientation() == TopAbs_REVERSED; }

int occ_faces_at(Occ in, Occ edge, Occ out[4]) {
    return guard("looking for the faces at an edge", "", -1, [&] {
        const TopoDS_Shape &shape = shape_of(in), &wanted = shape_of(edge);
        std::vector<TopoDS_Shape> faces;
        subs(shape, TopAbs_FACE, faces);
        int count = 0;
        for (const TopoDS_Shape &face : faces) {
            for (TopExp_Explorer it(face, TopAbs_EDGE); it.More(); it.Next()) {
                if (!it.Current().IsSame(wanted)) continue;
                if (count < 4) out[count++] = wrap(face);
                break;
            }
        }
        return count;
    });
}

Occ occ_compound(const Occ *items, int count) {
    return guard("putting shapes together", "", Occ{}, [&] {
        std::vector<TopoDS_Shape> list;
        for (int i = 0; i < count; i++)
            if (items[i]) list.push_back(items[i]->shape);
        return wrap(compound_of(list));
    });
}

// ---- places ---------------------------------------------------------------------------------------------------------

Mat occ_place(Occ s) {
    Mat identity = {{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}}};
    if (!s) return identity;
    return guard("reading a place", "", identity, [&] { return mat(s->shape.Location().Transformation()); });
}

Occ occ_moved(Occ s, Mat by) {
    return guard("placing a shape", "", Occ{}, [&] {
        const TopoDS_Shape &shape = shape_of(s);
        gp_Trsf t = trsf(by);
        if (t.IsNegative() || std::fabs(std::fabs(t.ScaleFactor()) - 1) > 1e-6)
            refuse("a place may only turn and move; mirroring and scaling make new geometry");
        if (t.Form() != gp_Identity) t.SetScaleFactor(1); // the kernel accepts no rounding error here
        return wrap(shape.Moved(location(t)));
    });
}

Occ occ_unplaced(Occ s) {
    return guard("unplacing a shape", "", Occ{}, [&] { return wrap(shape_of(s).Located(TopLoc_Location())); });
}

Occ occ_transformed(Occ s, Mat by) {
    return guard("mirroring or scaling a shape", "", Occ{}, [&] {
        const TopoDS_Shape &shape = shape_of(s);
        gp_Trsf t = trsf(by);
        if (is_empty(shape)) return wrap(shape);
        BRepBuilderAPI_Transform build(shape, t, true);
        TopoDS_Shape result = build.Shape();
        if (t.IsNegative()) result = mirrored_faces(shape, result, t);
        return wrap(result);
    });
}

// ---- numbers --------------------------------------------------------------------------------------------------------

bool occ_bounds(Occ s, Bounds *out) {
    *out = Bounds{};
    return guard("measuring the box around a shape", "", false, [&] {
        const TopoDS_Shape &shape = shape_of(s);
        BRepTools::Clean(shape);
        Bnd_Box box;
        BRepBndLib::AddOptimal(shape, box);
        if (box.IsVoid()) return true;
        out->min = from(box.CornerMin());
        out->max = from(box.CornerMax());
        out->size = V{out->max.x - out->min.x, out->max.y - out->min.y, out->max.z - out->min.z};
        out->middle = V{(out->min.x + out->max.x) / 2, (out->min.y + out->max.y) / 2, (out->min.z + out->max.z) / 2};
        return true;
    });
}

double occ_volume(Occ s) {
    return guard("measuring a volume", "", 0.0, [&] { return volume(shape_of(s)); });
}

double occ_area(Occ s) {
    return guard("measuring an area", "", 0.0, [&] { return area(shape_of(s)); });
}

double occ_length(Occ s) {
    return guard("measuring a length", "", 0.0, [&] {
        const TopoDS_Shape &shape = shape_of(s);
        if (shape.ShapeType() == TopAbs_EDGE && BRep_Tool::Degenerated(TopoDS::Edge(shape))) return 0.0;
        GProp_GProps props;
        BRepGProp::LinearProperties(shape, props);
        return props.Mass();
    });
}

V occ_centre(Occ s) {
    return guard("finding a centre", "", V{}, [&] {
        const TopoDS_Shape &shape = shape_of(s);
        GProp_GProps props;
        if (TopExp_Explorer(shape, TopAbs_SOLID).More()) {
            BRepGProp::VolumeProperties(shape, props);
        } else if (TopExp_Explorer(shape, TopAbs_FACE).More()) {
            BRepGProp::SurfaceProperties(shape, props);
        } else if (TopExp_Explorer(shape, TopAbs_EDGE).More()) {
            BRepGProp::LinearProperties(shape, props);
        } else {
            std::vector<TopoDS_Shape> points;
            subs(shape, TopAbs_VERTEX, points);
            gp_XYZ sum;
            for (const TopoDS_Shape &v : points) sum += BRep_Tool::Pnt(TopoDS::Vertex(v)).XYZ();
            if (!points.empty()) sum /= static_cast<double>(points.size());
            return from(gp_Pnt(sum));
        }
        return from(props.CentreOfMass());
    });
}

bool occ_valid(Occ s) {
    return guard("checking a shape", "", false, [&] { return valid(shape_of(s)); });
}

double occ_distance(Occ a, Occ b, V *on_a, V *on_b) {
    return guard("measuring a distance", "", -1.0, [&] {
        const TopoDS_Shape &first = shape_of(a), &second = shape_of(b);
        if (is_empty(first) || is_empty(second)) refuse("one of the shapes is empty");
        BRepExtrema_DistShapeShape measure;
        measure.LoadS1(first);
        measure.LoadS2(second);
        if (!measure.Perform() || !measure.IsDone() || measure.NbSolution() < 1)
            refuse("the kernel found no nearest points");
        if (on_a) *on_a = from(measure.PointOnShape1(1));
        if (on_b) *on_b = from(measure.PointOnShape2(1));
        return measure.Value();
    });
}

} // extern "C"
