// Lines, wires and flat shapes, and letters.
#include "cad/occ_shim.hpp"

#include <BOPAlgo_Tools.hxx>
#include <BRepAdaptor_Curve.hxx>
#include <BRepAdaptor_Surface.hxx>
#include <BRepAlgoAPI_Cut.hxx>
#include <BRepAlgoAPI_Fuse.hxx>
#include <BRepBndLib.hxx>
#include <BRepBuilderAPI_MakeEdge.hxx>
#include <BRepBuilderAPI_MakeFace.hxx>
#include <BRepBuilderAPI_MakeWire.hxx>
#include <BRepFilletAPI_MakeFillet2d.hxx>
#include <BRepLib.hxx>
#include <BRepLib_FindSurface.hxx>
#include <BRepOffsetAPI_MakeOffset.hxx>
#include <BRepTools.hxx>
#include <BRepTools_WireExplorer.hxx>
#include <Font_FontAspect.hxx>
#include <GC_MakeArcOfCircle.hxx>
#include <Geom2d_Line.hxx>
#include <GeomAPI_Interpolate.hxx>
#include <Geom_BSplineCurve.hxx>
#include <Geom_BezierCurve.hxx>
#include <Geom_CylindricalSurface.hxx>
#include <Geom_Plane.hxx>
#include <NCollection_String.hxx>
#include <StdPrs_BRepFont.hxx>
#include <StdPrs_BRepTextBuilder.hxx>
#include <TColStd_HArray1OfReal.hxx>
#include <TColgp_Array1OfPnt.hxx>
#include <TColgp_HArray1OfPnt.hxx>
#include <TopExp.hxx>
#include <TopTools_IndexedDataMapOfShapeListOfShape.hxx>
#include <TopTools_ListOfShape.hxx>
#include <gp_Ax2.hxx>
#include <gp_Circ.hxx>
#include <gp_Elips.hxx>
#include <gp_Pln.hxx>

#include <sys/stat.h>

using namespace occ;

namespace {

TopoDS_Edge edge_done(BRepBuilderAPI_MakeEdge &make) {
    if (!make.IsDone()) refuse("the kernel made no line from these points (are two of them the same?)");
    return make.Edge();
}

TColgp_Array1OfPnt points_of(const V *points, int count) {
    TColgp_Array1OfPnt list(1, count);
    for (int i = 0; i < count; i++) {
        list(i + 1) = pnt(points[i]);
        if (i > 0 && list(i + 1).Distance(list(i)) < 1e-6)
            refuse("points %d and %d are the same; each must differ from the one before", i, i + 1);
    }
    return list;
}

void edges_in(const TopoDS_Shape &shape, TopTools_ListOfShape &out) {
    if (shape.ShapeType() == TopAbs_WIRE) {
        for (BRepTools_WireExplorer it(TopoDS::Wire(shape)); it.More(); it.Next()) out.Append(it.Current());
        return;
    }
    if (TopExp_Explorer(shape, TopAbs_FACE).More()) refuse("a line was expected, not a flat shape");
    std::vector<TopoDS_Shape> found;
    subs(shape, TopAbs_EDGE, found);
    for (const TopoDS_Shape &edge : found) out.Append(edge);
}

TopoDS_Wire wire_from(const TopTools_ListOfShape &edges) {
    if (edges.IsEmpty()) refuse("there are no lines to join");
    BRepBuilderAPI_MakeWire make;
    make.Add(edges);
    if (!make.IsDone()) refuse("the lines do not join end to end");
    TopoDS_Wire wire = make.Wire();
    int count = 0;
    for (TopExp_Explorer it(wire, TopAbs_EDGE); it.More(); it.Next()) count++;
    if (count != edges.Extent()) refuse("the lines do not join end to end");
    return wire;
}

TopoDS_Wire closed_wire(const TopoDS_Shape &shape, const char *what) {
    TopTools_ListOfShape edges;
    edges_in(shape, edges);
    TopoDS_Wire wire = wire_from(edges);
    if (!BRep_Tool::IsClosed(wire)) refuse("%s must be closed: it has to end where it starts", what);
    return wire;
}

// The plane a wire lies in, with its normal up (or, for an upright one, towards a positive axis).
gp_Pln plane_of(const TopoDS_Shape &shape) {
    BRepLib_FindSurface find(shape, 1e-5, true);
    if (!find.Found()) refuse("the outline does not lie in one plane");
    Handle(Geom_Plane) plane = Handle(Geom_Plane)::DownCast(find.Surface());
    if (plane.IsNull()) refuse("the outline does not lie in one plane");
    gp_Pln found = plane->Pln().Transformed(find.Location().Transformation());
    gp_Dir normal = found.Axis().Direction();
    double lead = std::fabs(normal.Z()) > 1e-9 ? normal.Z() : std::fabs(normal.X()) > 1e-9 ? normal.X() : normal.Y();
    if (lead < 0) normal.Reverse();
    return gp_Pln(found.Location(), normal);
}

// The plane of a face, with the normal the face has: a mirrored flat shape stays looking the mirrored way.
gp_Pln plane_of_face(const TopoDS_Face &face) {
    gp_Pln plane = plane_of(face);
    BRepAdaptor_Surface surface(face);
    if (surface.GetType() != GeomAbs_Plane) return plane;
    gp_Pnt p;
    gp_Vec du, dv;
    surface.D1(surface.FirstUParameter(), surface.FirstVParameter(), p, du, dv);
    gp_Vec normal = du.Crossed(dv);
    if (face.Orientation() == TopAbs_REVERSED) normal.Reverse();
    if (normal.Dot(gp_Vec(plane.Axis().Direction())) >= 0) return plane;
    return gp_Pln(plane.Location(), plane.Axis().Direction().Reversed());
}

// What the wire encloses in its plane, positive when it runs counterclockwise about the normal. Taken from points along
// it: the kernel turns a face made from one wire whichever way makes sense to it, so a face cannot tell.
double signed_area(const gp_Pln &plane, const TopoDS_Wire &wire) {
    const gp_Ax3 &frame = plane.Position();
    const gp_Dir x = frame.XDirection(), y = plane.Axis().Direction().Crossed(x);
    std::vector<gp_Pnt2d> points;
    for (BRepTools_WireExplorer it(wire); it.More(); it.Next()) {
        BRepAdaptor_Curve curve(it.Current());
        const bool reversed = it.Current().Orientation() == TopAbs_REVERSED;
        const int steps = curve.GetType() == GeomAbs_Line ? 1 : 64;
        for (int i = 0; i < steps; i++) {
            double f = static_cast<double>(reversed ? steps - i : i) / steps;
            gp_Vec to(frame.Location(),
                      curve.Value(curve.FirstParameter() + f * (curve.LastParameter() - curve.FirstParameter())));
            points.emplace_back(to.Dot(gp_Vec(x)), to.Dot(gp_Vec(y)));
        }
    }
    double twice = 0;
    for (size_t i = 0; i < points.size(); i++) {
        const gp_Pnt2d &p = points[i], &q = points[(i + 1) % points.size()];
        twice += p.X() * q.Y() - q.X() * p.Y();
    }
    return twice / 2;
}

// The wire, turned if need be: around what it encloses, or (for a hole) the other way.
TopoDS_Wire running(const gp_Pln &plane, const TopoDS_Wire &wire, bool around) {
    return (signed_area(plane, wire) > 0) == around ? wire : TopoDS::Wire(wire.Reversed());
}

TopoDS_Face face_from(const gp_Pln &plane, const TopoDS_Wire &outline, const std::vector<TopoDS_Wire> &holes) {
    BRepBuilderAPI_MakeFace make(plane, running(plane, outline, true), true);
    if (!make.IsDone()) refuse("the kernel made no face from this outline");
    for (const TopoDS_Wire &hole : holes) make.Add(running(plane, hole, false));
    return make.Face();
}

Bnd_Box tight_box(const TopoDS_Shape &shape) {
    Bnd_Box box;
    BRepBndLib::AddOptimal(shape, box, false);
    return box;
}

// Whether the wire is one whole circle.
bool one_circle(const TopoDS_Wire &wire, gp_Circ &circle) {
    TopExp_Explorer it(wire, TopAbs_EDGE);
    if (!it.More()) return false;
    BRepAdaptor_Curve curve(TopoDS::Edge(it.Current()));
    it.Next();
    if (it.More() || curve.GetType() != GeomAbs_Circle) return false;
    if (curve.LastParameter() - curve.FirstParameter() < 2 * M_PI - 1e-9) return false;
    circle = curve.Circle();
    return true;
}

// One closed outline moved outward (by > 0) or inward. Empty when nothing is left of it.
std::vector<TopoDS_Wire> offset_outline(const gp_Pln &plane, const TopoDS_Wire &wire, double by) {
    std::vector<TopoDS_Wire> out;
    // A circle on its own is only a new radius. (The kernel moves one the wrong way when it was drawn facing away.)
    gp_Circ circle;
    if (one_circle(wire, circle)) {
        const double r = circle.Radius() + by;
        if (r > 1e-6) {
            circle.SetRadius(r);
            BRepBuilderAPI_MakeEdge edge(circle);
            out.push_back(BRepBuilderAPI_MakeWire(edge_done(edge)).Wire());
        }
        return out;
    }
    Bnd_Box before = tight_box(wire);
    gp_XYZ size = before.CornerMax().XYZ() - before.CornerMin().XYZ();
    double sides[3] = {size.X(), size.Y(), size.Z()};
    std::sort(sides, sides + 3);
    const bool may_vanish = by < 0 && -2 * by >= sides[1] * (1 - 1e-6);
    try {
        BRepOffsetAPI_MakeOffset make(face_from(plane, wire, {}), GeomAbs_Arc);
        make.Perform(by);
        if (!make.IsDone() || make.Shape().IsNull()) {
            if (may_vanish) return out;
            refuse("the kernel could not move the outline by %g", by);
        }
        for (TopExp_Explorer it(make.Shape(), TopAbs_WIRE); it.More(); it.Next()) {
            TopoDS_Wire moved = TopoDS::Wire(it.Current());
            if (!BRep_Tool::IsClosed(moved)) continue;
            // An outline shrunk to no width.
            if (std::fabs(signed_area(plane, moved)) < 1e-6) continue;
            Bnd_Box after = tight_box(moved);
            // An outline moved past its own middle comes back inside out, and no smaller.
            if (by < 0) {
                gp_XYZ low = after.CornerMin().XYZ() - before.CornerMin().XYZ();
                gp_XYZ high = before.CornerMax().XYZ() - after.CornerMax().XYZ();
                double least = std::min({low.X(), low.Y(), low.Z(), high.X(), high.Y(), high.Z()});
                if (least < -1e-4 || std::fabs(signed_area(plane, moved)) >= std::fabs(signed_area(plane, wire)))
                    continue;
            }
            out.push_back(moved);
        }
    } catch (const Standard_Failure &) {
        if (may_vanish) return {};
        throw;
    }
    if (out.empty() && by > 0) refuse("the kernel could not move the outline by %g", by);
    return out;
}

void offset_face(const TopoDS_Face &face, double by, std::vector<TopoDS_Shape> &out) {
    gp_Pln plane = plane_of_face(face);
    TopoDS_Wire outline = BRepTools::OuterWire(face);
    if (outline.IsNull()) refuse("the flat shape has no outline");
    TopTools_ListOfShape bodies, holes;
    for (const TopoDS_Wire &wire : offset_outline(plane, outline, by)) bodies.Append(face_from(plane, wire, {}));
    if (bodies.IsEmpty()) return;
    for (TopoDS_Iterator it(face); it.More(); it.Next()) {
        if (it.Value().ShapeType() != TopAbs_WIRE || it.Value().IsSame(outline)) continue;
        // A hole gets smaller as the shape around it grows.
        for (const TopoDS_Wire &wire : offset_outline(plane, TopoDS::Wire(it.Value()), -by))
            holes.Append(face_from(plane, wire, {}));
    }
    if (holes.IsEmpty()) {
        for (TopTools_ListOfShape::Iterator it(bodies); it.More(); it.Next()) out.push_back(it.Value());
        return;
    }
    BRepAlgoAPI_Cut cut;
    cut.SetArguments(bodies);
    cut.SetTools(holes);
    cut.SetRunParallel(true);
    cut.Build();
    if (!cut.IsDone() || cut.HasErrors()) refuse("the holes could not be cut out again");
    for (TopExp_Explorer it(cut.Shape(), TopAbs_FACE); it.More(); it.Next()) out.push_back(it.Current());
}

bool smooth_at(const TopoDS_Edge &a, const TopoDS_Edge &b, const TopoDS_Vertex &at) {
    auto tangent = [&](const TopoDS_Edge &edge) {
        BRepAdaptor_Curve curve(edge);
        gp_Pnt p;
        gp_Vec d;
        curve.D1(BRep_Tool::Parameter(at, edge), p, d);
        return d;
    };
    gp_Vec one = tangent(a), other = tangent(b);
    if (one.Magnitude() < 1e-12 || other.Magnitude() < 1e-12) return false;
    return std::fabs(gp_Dir(one).Dot(gp_Dir(other))) > std::cos(1e-3);
}

bool has_letters(StdPrs_BRepFont &font) { return !font.RenderGlyph('A').IsNull() && !font.RenderGlyph('a').IsNull(); }

// The system's sans serif. The kernel's font manager, asked for "sans-serif", may answer with any font at all, such as
// one that holds only icons, so the usual families are asked for by name and whatever comes is tried.
void system_font(StdPrs_BRepFont &font, double size) {
    static const char *const files[] = {
        "/usr/share/fonts/liberation/LiberationSans-Regular.ttf",
        "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
        "/usr/share/fonts/truetype/liberation2/LiberationSans-Regular.ttf",
        "/usr/share/fonts/liberation-sans/LiberationSans-Regular.ttf",
        "/usr/share/fonts/liberation-sans-fonts/LiberationSans-Regular.ttf",
        "/usr/share/fonts/TTF/DejaVuSans.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans.ttf",
        "/usr/share/fonts/noto/NotoSans-Regular.ttf",
    };
    struct stat found;
    for (const char *file : files)
        if (stat(file, &found) == 0 && font.Init(NCollection_String(file), size, 0) && has_letters(font)) return;
    static const char *const names[] = {"Liberation Sans", "DejaVu Sans",  "Noto Sans", "Arial",     "Helvetica",
                                        "FreeSans",        "Adwaita Sans", "Cantarell", "sans-serif"};
    for (const char *name : names)
        if (font.FindAndInit(name, Font_FA_Regular, size, Font_StrictLevel_Any) && has_letters(font)) return;
    refuse("no sans serif font was found on this system; give the path of a .ttf file");
}

// Rounds the corners of the face one outline encloses, and returns its new outline.
TopoDS_Wire rounded_outline(const gp_Pln &plane, const TopoDS_Wire &wire, double r) {
    TopoDS_Face face = face_from(plane, wire, {});
    TopTools_IndexedDataMapOfShapeListOfShape meets;
    TopExp::MapShapesAndAncestors(face, TopAbs_VERTEX, TopAbs_EDGE, meets);
    std::vector<TopoDS_Vertex> corners;
    for (int i = 1; i <= meets.Extent(); i++) {
        const TopTools_ListOfShape &edges = meets.FindFromIndex(i);
        if (edges.Extent() != 2 || edges.First().IsSame(edges.Last())) continue;
        TopoDS_Vertex vertex = TopoDS::Vertex(meets.FindKey(i));
        if (!smooth_at(TopoDS::Edge(edges.First()), TopoDS::Edge(edges.Last()), vertex)) corners.push_back(vertex);
    }
    if (corners.empty()) return wire;
    BRepFilletAPI_MakeFillet2d make(face);
    for (const TopoDS_Vertex &corner : corners) {
        make.AddFillet(corner, r);
        if (make.Status() != ChFi2d_IsDone) {
            gp_Pnt p = BRep_Tool::Pnt(corner);
            refuse("the corner at (%g, %g, %g) cannot be rounded with radius %g: the edges next to it may be too "
                   "short, or not straight lines and circles",
                   p.X(), p.Y(), p.Z(), r);
        }
    }
    make.Build();
    if (!make.IsDone()) refuse("the kernel could not round the corners with radius %g", r);
    TopoDS_Face result = TopoDS::Face(make.Shape());
    if (!valid(result)) refuse("radius %g is too large: the rounded corners run into each other", r);
    return BRepTools::OuterWire(result);
}

// One outline at a time: the kernel's rounding spoils the holes of a face that has some.
TopoDS_Face rounded(const TopoDS_Face &face, double r) {
    gp_Pln plane = plane_of_face(face);
    TopoDS_Wire outline = BRepTools::OuterWire(face);
    if (outline.IsNull()) refuse("the flat shape has no outline");
    TopoDS_Wire outer = rounded_outline(plane, outline, r);
    std::vector<TopoDS_Wire> holes;
    for (TopoDS_Iterator it(face); it.More(); it.Next())
        if (it.Value().ShapeType() == TopAbs_WIRE && !it.Value().IsSame(outline))
            holes.push_back(rounded_outline(plane, TopoDS::Wire(it.Value()), r));
    TopoDS_Face result = face_from(plane, outer, holes);
    if (!valid(result)) refuse("radius %g is too large: the rounded corners run into a hole or the outline", r);
    return result;
}

} // namespace

extern "C" {

Occ occ_line(V a, V b) {
    return guard("line", "", Occ{}, [&] {
        gp_Pnt from_point = pnt(a), to = pnt(b);
        if (from_point.Distance(to) < 1e-6) refuse("a line needs two different points");
        BRepBuilderAPI_MakeEdge make(from_point, to);
        return wrap(edge_done(make));
    });
}

Occ occ_arc(V a, V through, V b) {
    return guard("arc", "", Occ{}, [&] {
        gp_Pnt p1 = pnt(a), p2 = pnt(through), p3 = pnt(b);
        gp_Vec one(p1, p2), two(p1, p3);
        if (one.Magnitude() < 1e-6 || two.Magnitude() < 1e-6 || p2.Distance(p3) < 1e-6 ||
            one.Crossed(two).Magnitude() < 1e-9 * one.Magnitude() * two.Magnitude())
            refuse("an arc needs three different points that are not in one straight line");
        GC_MakeArcOfCircle arc(p1, p2, p3);
        if (!arc.IsDone()) refuse("no circle passes through these three points");
        BRepBuilderAPI_MakeEdge make(arc.Value());
        return wrap(edge_done(make));
    });
}

Occ occ_ellipse_arc(V at, V normal, V x, double rx, double ry, double from_degrees, double to_degrees) {
    return guard("ellipse", "", Occ{}, [&] {
        gp_Pnt centre = pnt(at);
        gp_Dir up = dir(normal, "the normal"), across = dir(x, "the x direction");
        if (std::fabs(up.Dot(across)) > 0.999999) refuse("the x direction must not be along the normal");
        positive(rx, "the radius along x");
        positive(ry, "the radius along y");
        finite(from_degrees, "the start angle");
        finite(to_degrees, "the end angle");
        double sweep = to_degrees - from_degrees;
        if (std::fabs(sweep) < 1e-9) refuse("the arc has no length: its start and end angle are the same");
        gp_Ax2 frame(centre, up, across);
        double shift = 0;
        if (ry > rx) { // the kernel wants the longer radius first
            std::swap(rx, ry);
            frame = gp_Ax2(centre, up, frame.YDirection());
            shift = -90;
        }
        const double from_angle = (std::min(from_degrees, to_degrees) + shift) * M_PI / 180;
        const double span = std::min(std::fabs(sweep), 360.0) * M_PI / 180;
        TopoDS_Edge edge;
        auto make_on = [&](const auto &curve) {
            if (std::fabs(sweep) >= 360 - 1e-9) {
                BRepBuilderAPI_MakeEdge make(curve, from_angle, from_angle + 2 * M_PI);
                return edge_done(make);
            }
            BRepBuilderAPI_MakeEdge make(curve, from_angle, from_angle + span);
            return edge_done(make);
        };
        if (std::fabs(rx - ry) < 1e-9)
            edge = make_on(gp_Circ(frame, rx));
        else
            edge = make_on(gp_Elips(frame, rx, ry));
        if (sweep < 0) edge.Reverse();
        return wrap(edge);
    });
}

Occ occ_bezier(const V *points, int count) {
    return guard("curve", "", Occ{}, [&] {
        if (count < 2 || count > 26) refuse("a Bezier curve takes 2 to 26 points, not %d", count);
        TColgp_Array1OfPnt list(1, count);
        bool apart = false;
        for (int i = 0; i < count; i++) {
            list(i + 1) = pnt(points[i]);
            apart = apart || list(i + 1).Distance(list(1)) > 1e-6;
        }
        if (!apart) refuse("all points of the curve are the same");
        Handle(Geom_BezierCurve) curve = new Geom_BezierCurve(list);
        BRepBuilderAPI_MakeEdge make(curve);
        return wrap(edge_done(make));
    });
}

Occ occ_spline(const V *points, int count) {
    return guard("smooth curve", "two points may be the same, or the curve may have to double back", Occ{}, [&] {
        if (count < 2) refuse("a smooth curve needs at least two points");
        TColgp_Array1OfPnt list = points_of(points, count);
        // Back where it started: one closed curve, smooth there too.
        const bool closed = count > 3 && list(1).Distance(list(count)) < 1e-6;
        const int used = closed ? count - 1 : count;
        Handle(TColgp_HArray1OfPnt) through = new TColgp_HArray1OfPnt(1, used);
        for (int i = 1; i <= used; i++) through->SetValue(i, list(i));
        GeomAPI_Interpolate fit(through, closed, 1e-6);
        fit.Perform();
        if (!fit.IsDone()) refuse("no smooth curve fits through these points");
        BRepBuilderAPI_MakeEdge make(fit.Curve());
        return wrap(edge_done(make));
    });
}

Occ occ_helix(double r, double pitch, double height) {
    return guard("helix", "", Occ{}, [&] {
        positive(r, "the radius");
        positive(pitch, "the pitch");
        positive(height, "the height");
        const double turns = height / pitch;
        if (turns > 1000) refuse("%g turns are too many (at most 1000): use a larger pitch", turns);
        Handle(Geom_CylindricalSurface) surface = new Geom_CylindricalSurface(gp_Ax3(), r);
        // A straight line on the rolled-out cylinder.
        Handle(Geom2d_Line) line = new Geom2d_Line(gp_Pnt2d(0, 0), gp_Dir2d(2 * M_PI, pitch));
        BRepBuilderAPI_MakeEdge make(line, surface, 0.0, turns * std::hypot(2 * M_PI, pitch));
        TopoDS_Edge edge = edge_done(make);
        if (!BRepLib::BuildCurves3d(edge, 1e-6, GeomAbs_C1, 14, std::max(16, static_cast<int>(turns * 4))))
            refuse("the kernel could not build the curve");
        return wrap(edge);
    });
}

Occ occ_wire(const Occ *edges, int count) {
    return guard("wire", "", Occ{}, [&] {
        TopTools_ListOfShape list;
        for (int i = 0; i < count; i++) edges_in(shape_of(edges[i]), list);
        return wrap(wire_from(list));
    });
}

bool occ_wire_closed(Occ wire) {
    return guard("looking at a line", "", false, [&] { return BRep_Tool::IsClosed(shape_of(wire)); });
}

Occ occ_face(Occ outline, const Occ *holes, int count) {
    return guard("flat shape", "", Occ{}, [&] {
        TopoDS_Wire outer = closed_wire(shape_of(outline), "the outline");
        gp_Pln plane = plane_of(outer);
        std::vector<TopoDS_Wire> inner;
        for (int i = 0; i < count; i++) {
            TopoDS_Wire hole = closed_wire(shape_of(holes[i]), "a hole");
            gp_Pln other = plane_of(hole);
            if (!other.Axis().Direction().IsParallel(plane.Axis().Direction(), 1e-6) ||
                plane.Distance(other.Location()) > 1e-5)
                refuse("a hole does not lie in the plane of the outline");
            inner.push_back(hole);
        }
        TopoDS_Face face = face_from(plane, outer, inner);
        if (!valid(face) || !(area(face) > 1e-9))
            refuse(count > 0 ? "the outline crosses itself, or a hole is not inside it, or two holes overlap"
                             : "the outline crosses or touches itself, or encloses nothing");
        return wrap(face);
    });
}

Occ occ_offset_flat(Occ flat, double by) {
    return guard("grow", "the distance may be too large for a tight curve", Occ{}, [&] {
        const TopoDS_Shape &shape = shape_of(flat);
        finite(by, "the distance");
        if (std::fabs(by) < 1e-9) return wrap(shape);
        if (TopExp_Explorer(shape, TopAbs_SOLID).More()) refuse("this works on flat shapes, not solids");
        std::vector<TopoDS_Shape> faces, out;
        subs(shape, TopAbs_FACE, faces);
        if (faces.empty()) refuse("only a flat shape can grow this way; close a line with fill first");
        for (const TopoDS_Shape &face : faces) offset_face(TopoDS::Face(face), by, out);
        if (out.size() > 1 && by > 0) {
            // Grown faces can run into each other.
            std::vector<Occ> items;
            for (const TopoDS_Shape &face : out) items.push_back(wrap(face));
            Occ joined = occ_join(items.data(), static_cast<int>(items.size()));
            if (!joined) throw Refused(occ_error());
            return joined;
        }
        return wrap(out.size() == 1 ? out[0] : TopoDS_Shape(compound_of(out)));
    });
}

Occ occ_round_corners(Occ flat, double r) {
    return guard("round_corners", "the radius is probably too large for one of the corners", Occ{}, [&] {
        const TopoDS_Shape &shape = shape_of(flat);
        positive(r, "the radius");
        if (TopExp_Explorer(shape, TopAbs_SOLID).More()) refuse("this works on flat shapes; use fillet for solids");
        std::vector<TopoDS_Shape> faces;
        subs(shape, TopAbs_FACE, faces);
        if (faces.empty()) refuse("there is no flat shape whose corners could be rounded");
        for (TopoDS_Shape &face : faces) face = rounded(TopoDS::Face(face), r);
        return wrap(faces.size() == 1 ? faces[0] : TopoDS_Shape(compound_of(faces)));
    });
}

Occ occ_text(const char *words, double size, const char *font) {
    return guard("text", "", Occ{}, [&] {
        if (!words) refuse("no words were given");
        positive(size, "the size");
        if (strlen(words) > 2000) refuse("the text is longer than 2000 bytes");
        StdPrs_BRepFont letters;
        if (font) {
            struct stat found;
            if (stat(font, &found) != 0 || !S_ISREG(found.st_mode)) refuse("there is no font file %s", font);
            if (!letters.Init(NCollection_String(font), size, 0)) refuse("%s is not a font the kernel can read", font);
        } else {
            system_font(letters, size);
        }
        StdPrs_BRepTextBuilder builder;
        TopoDS_Shape drawn =
            builder.Perform(letters, NCollection_String(words), gp_Ax3(), Graphic3d_HTA_LEFT, Graphic3d_VTA_BOTTOM);
        std::vector<TopoDS_Shape> faces;
        if (!drawn.IsNull()) subs(drawn, TopAbs_FACE, faces);
        if (faces.empty() && words[strspn(words, " \t\r\n")])
            refuse("the font %s has none of these letters", font ? font : "of the system");
        for (TopoDS_Shape &face : faces) {
            // Every letter faces up.
            BRepAdaptor_Surface surface(TopoDS::Face(face));
            if (surface.GetType() == GeomAbs_Plane) {
                gp_Ax3 frame = surface.Plane().Position();
                gp_Dir normal = frame.XDirection().Crossed(frame.YDirection());
                if (face.Orientation() == TopAbs_REVERSED) normal.Reverse();
                if (normal.Z() < 0) face.Reverse();
            }
        }
        return wrap(compound_of(faces));
    });
}

} // extern "C"
