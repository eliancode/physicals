// Solids: the simple ones, and those made from flat shapes and lines.
#include "cad/occ_shim.hpp"

#include <BRepAdaptor_CompCurve.hxx>
#include <BRepAdaptor_Surface.hxx>
#include <BRepAlgoAPI_Cut.hxx>
#include <BRepBndLib.hxx>
#include <BRepBuilderAPI_MakeSolid.hxx>
#include <BRepBuilderAPI_MakeVertex.hxx>
#include <BRepBuilderAPI_MakeWire.hxx>
#include <BRepBuilderAPI_Transform.hxx>
#include <BRepClass_FaceClassifier.hxx>
#include <BRepExtrema_DistShapeShape.hxx>
#include <BRepLib_FindSurface.hxx>
#include <BRepOffsetAPI_DraftAngle.hxx>
#include <BRepOffsetAPI_MakeOffsetShape.hxx>
#include <BRepOffsetAPI_MakePipeShell.hxx>
#include <BRepOffsetAPI_MakeThickSolid.hxx>
#include <BRepOffsetAPI_ThruSections.hxx>
#include <BRepPrimAPI_MakeBox.hxx>
#include <BRepPrimAPI_MakeCone.hxx>
#include <BRepPrimAPI_MakeCylinder.hxx>
#include <BRepPrimAPI_MakePrism.hxx>
#include <BRepPrimAPI_MakeRevol.hxx>
#include <BRepPrimAPI_MakeSphere.hxx>
#include <BRepPrimAPI_MakeTorus.hxx>
#include <BRepTools.hxx>
#include <BRepTools_ReShape.hxx>
#include <BRep_Builder.hxx>
#include <Geom2d_Line.hxx>
#include <GeomLib_IsPlanarSurface.hxx>
#include <Geom_CylindricalSurface.hxx>
#include <Geom_Plane.hxx>
#include <NCollection_Map.hxx>
#include <TopTools_ListIteratorOfListOfShape.hxx>
#include <TopTools_ListOfShape.hxx>
#include <gp_Ax1.hxx>
#include <gp_Pln.hxx>

using namespace occ;

namespace {

std::vector<TopoDS_Shape> faces_of(const TopoDS_Shape &flat, const char *verb) {
    std::vector<TopoDS_Shape> faces;
    subs(flat, TopAbs_FACE, faces);
    if (TopExp_Explorer(flat, TopAbs_SOLID).More()) refuse("only a flat shape can be %s, not a solid", verb);
    if (faces.empty()) refuse("only a flat shape can be %s; this one has no face (close a line with fill)", verb);
    return faces;
}

gp_Pln plane_of(const TopoDS_Face &face) {
    BRepLib_FindSurface find(face, 1e-5, true);
    if (!find.Found()) refuse("the shape is not flat");
    Handle(Geom_Plane) plane = Handle(Geom_Plane)::DownCast(find.Surface());
    if (plane.IsNull()) refuse("the shape is not flat");
    gp_Pln result = plane->Pln().Transformed(find.Location().Transformation());
    return result;
}

// Some builders give a solid turned inside out.
TopoDS_Shape outward(TopoDS_Shape solid) {
    if (volume(solid) < 0) solid.Reverse();
    return solid;
}

TopoDS_Shape one_or_compound(const std::vector<TopoDS_Shape> &items) {
    return items.size() == 1 ? items[0] : TopoDS_Shape(compound_of(items));
}

TopoDS_Shape without(const TopoDS_Shape &from, const std::vector<TopoDS_Shape> &tools) {
    if (tools.empty()) return from;
    TopTools_ListOfShape arguments, list;
    arguments.Append(from);
    for (const TopoDS_Shape &tool : tools) list.Append(tool);
    BRepAlgoAPI_Cut cut;
    cut.SetArguments(arguments);
    cut.SetTools(list);
    cut.SetRunParallel(true);
    cut.Build();
    if (!cut.IsDone() || cut.HasErrors()) refuse("the holes could not be cut out of the result");
    std::vector<TopoDS_Shape> solids;
    subs(cut.Shape(), TopAbs_SOLID, solids);
    return one_or_compound(solids);
}

std::vector<TopoDS_Wire> holes_of(const TopoDS_Face &face, TopoDS_Wire &outline) {
    outline = BRepTools::OuterWire(face);
    if (outline.IsNull()) refuse("the flat shape has no outline");
    std::vector<TopoDS_Wire> holes;
    for (TopoDS_Iterator it(face); it.More(); it.Next())
        if (it.Value().ShapeType() == TopAbs_WIRE && !it.Value().IsSame(outline))
            holes.push_back(TopoDS::Wire(it.Value()));
    return holes;
}

gp_XYZ middle_of(const TopoDS_Shape &shape) {
    Bnd_Box box;
    BRepBndLib::Add(shape, box);
    return (box.CornerMin().XYZ() + box.CornerMax().XYZ()) / 2;
}

// Ruled surfaces between straight lines come out as splines: those that are flat become planes again, so that they
// count and measure as flat faces.
TopoDS_Shape flattened(const TopoDS_Shape &shape) {
    BRepTools_ReShape change;
    bool changed = false;
    for (TopExp_Explorer it(shape, TopAbs_FACE); it.More(); it.Next()) {
        const TopoDS_Face &face = TopoDS::Face(it.Current());
        TopoDS_Face forward = TopoDS::Face(face.Oriented(TopAbs_FORWARD));
        BRepAdaptor_Surface surface(forward);
        if (surface.GetType() != GeomAbs_BSplineSurface && surface.GetType() != GeomAbs_BezierSurface) continue;
        GeomLib_IsPlanarSurface planar(BRep_Tool::Surface(forward), 1e-7);
        if (!planar.IsPlanar()) continue;
        gp_Pnt p;
        gp_Vec du, dv;
        surface.D1((surface.FirstUParameter() + surface.LastUParameter()) / 2,
                   (surface.FirstVParameter() + surface.LastVParameter()) / 2, p, du, dv);
        gp_Vec normal = du.Crossed(dv);
        if (normal.Magnitude() < 1e-12) continue;
        gp_Dir way = planar.Plan().Axis().Direction();
        if (gp_Vec(way).Dot(normal) < 0) way.Reverse();
        BRep_Builder builder;
        TopoDS_Face flat;
        builder.MakeFace(flat, new Geom_Plane(gp_Pln(planar.Plan().Location(), way)), BRep_Tool::Tolerance(forward));
        for (TopoDS_Iterator wire(forward); wire.More(); wire.Next()) builder.Add(flat, wire.Value());
        change.Replace(face, flat.Oriented(face.Orientation()));
        changed = true;
    }
    return changed ? change.Apply(shape) : shape;
}

// Straight walls between two outlines.
TopoDS_Shape walls(const TopoDS_Wire &bottom, const TopoDS_Wire &top) {
    BRepOffsetAPI_ThruSections loft(true, true);
    loft.AddWire(bottom);
    loft.AddWire(top);
    loft.Build();
    if (!loft.IsDone()) refuse("no walls fit between the outline and its smaller copy");
    return outward(flattened(loft.Shape()));
}

// Tilts the side faces of a prism. Exact planes and cones, but the kernel only does it for planes and cylinders.
bool draft(const TopoDS_Face &face, const gp_Vec &by, double angle, TopoDS_Shape &out) {
    BRepPrimAPI_MakePrism prism(face, by);
    if (!prism.IsDone()) return false;
    gp_Dir pull(by);
    gp_Pln neutral(plane_of(face).Location(), pull);
    try {
        BRepOffsetAPI_DraftAngle tilt(prism.Shape());
        for (TopExp_Explorer it(face, TopAbs_EDGE); it.More(); it.Next()) {
            for (TopTools_ListIteratorOfListOfShape side(prism.Generated(it.Current())); side.More(); side.Next()) {
                tilt.Add(TopoDS::Face(side.Value()), pull, angle, neutral);
                if (!tilt.AddDone()) return false;
            }
        }
        tilt.Build();
        if (!tilt.IsDone()) return false;
        out = outward(tilt.Shape());
        return valid(out);
    } catch (const Standard_Failure &) { return false; }
}

TopoDS_Shape taper(const TopoDS_Face &face, const gp_Vec &by, double degrees) {
    const double height = by.Magnitude(), angle = degrees * M_PI / 180;
    const double inward = height * std::tan(angle);
    TopoDS_Shape result;
    // The sign of the kernel's angle depends on the pull direction: keep the one that narrows when degrees > 0.
    for (double sign : {-1.0, 1.0}) {
        if (!draft(face, by, sign * angle, result)) continue;
        double prism = std::fabs(volume(BRepPrimAPI_MakePrism(face, by).Shape()));
        double got = volume(result);
        if (got > 0 && ((degrees > 0) == (got < prism))) return result;
    }

    // Ellipses and splines: a smaller outline on top, and walls between the two.
    Occ smaller = occ_offset_flat(wrap(face), -inward);
    if (!smaller) throw Refused(occ_error());
    std::vector<TopoDS_Shape> tops;
    subs(smaller->shape, TopAbs_FACE, tops);
    if (tops.size() != 1) refuse("the walls meet before the height is reached; use a smaller angle or height");
    TopoDS_Wire outline, top_outline;
    std::vector<TopoDS_Wire> holes = holes_of(face, outline);
    std::vector<TopoDS_Wire> top_holes = holes_of(TopoDS::Face(tops[0]), top_outline);
    if (holes.size() != top_holes.size())
        refuse("the walls of two holes meet before the height is reached; use a smaller angle or height");
    gp_Trsf up;
    up.SetTranslation(by);
    auto lifted = [&](const TopoDS_Wire &wire) { return TopoDS::Wire(wire.Moved(TopLoc_Location(up))); };
    result = walls(outline, lifted(top_outline));
    std::vector<TopoDS_Shape> tools;
    std::vector<bool> used(top_holes.size());
    for (const TopoDS_Wire &hole : holes) {
        size_t best = 0;
        double nearest = 1e300;
        for (size_t i = 0; i < top_holes.size(); i++) {
            double d = (middle_of(top_holes[i]) - middle_of(hole)).Modulus();
            if (!used[i] && d < nearest) nearest = d, best = i;
        }
        used[best] = true;
        tools.push_back(walls(hole, lifted(top_holes[best])));
    }
    result = without(result, tools);
    if (!valid(result)) refuse("the tapered walls cross each other; use a smaller angle or height");
    return result;
}

// Refuses a flat shape with parts on both sides of the axis: turning it would overlap itself.
void one_side(const TopoDS_Face &face, const gp_Ax1 &axis) {
    gp_Pln plane = plane_of(face);
    if (std::fabs(plane.Axis().Direction().Dot(axis.Direction())) > 1e-6) return;
    if (plane.Distance(axis.Location()) > 1e-6) return;
    gp_Vec across = gp_Vec(plane.Axis().Direction()).Crossed(gp_Vec(axis.Direction()));
    double lo = 0, hi = 0;
    for (TopExp_Explorer it(face, TopAbs_EDGE); it.More(); it.Next()) {
        if (BRep_Tool::Degenerated(TopoDS::Edge(it.Current()))) continue;
        BRepAdaptor_Curve curve(TopoDS::Edge(it.Current()));
        for (int i = 0; i <= 32; i++) {
            double t = curve.FirstParameter() + (curve.LastParameter() - curve.FirstParameter()) * i / 32;
            double side = gp_Vec(axis.Location(), curve.Value(t)).Dot(across);
            lo = std::min(lo, side);
            hi = std::max(hi, side);
        }
    }
    if (lo < -1e-5 && hi > 1e-5)
        refuse("the flat shape lies on both sides of the axis; draw it on one side only (it may touch the axis)");
}

TopoDS_Wire wire_of(const TopoDS_Shape &shape) {
    if (shape.ShapeType() == TopAbs_WIRE) return TopoDS::Wire(shape);
    if (shape.ShapeType() == TopAbs_EDGE) return BRepBuilderAPI_MakeWire(TopoDS::Edge(shape)).Wire();
    std::vector<TopoDS_Shape> wires, edges;
    subs(shape, TopAbs_WIRE, wires);
    subs(shape, TopAbs_EDGE, edges);
    if (TopExp_Explorer(shape, TopAbs_FACE).More()) refuse("the path must be a line (wire or helix), not a flat shape");
    if (wires.size() == 1) return TopoDS::Wire(wires[0]);
    if (edges.size() == 1) return BRepBuilderAPI_MakeWire(TopoDS::Edge(edges[0])).Wire();
    refuse("the path must be one line; join its pieces into a wire first");
}

// The axis of the cylinder a helix is wound on, when the path has a helix in it.
bool helix_axis(const TopoDS_Wire &path, gp_Dir &axis) {
    for (TopExp_Explorer it(path, TopAbs_EDGE); it.More(); it.Next()) {
        Handle(Geom2d_Curve) flat;
        Handle(Geom_Surface) surface;
        TopLoc_Location location;
        double first = 0, last = 0;
        BRep_Tool::CurveOnSurface(TopoDS::Edge(it.Current()), flat, surface, location, first, last);
        Handle(Geom2d_Line) line = Handle(Geom2d_Line)::DownCast(flat);
        Handle(Geom_CylindricalSurface) cylinder = Handle(Geom_CylindricalSurface)::DownCast(surface);
        if (line.IsNull() || cylinder.IsNull()) continue;
        gp_Dir2d along = line->Direction();
        if (std::fabs(along.X()) < 1e-9 || std::fabs(along.Y()) < 1e-9) continue;
        axis = cylinder->Axis().Direction().Transformed(location.Transformation());
        return true;
    }
    return false;
}

TopoDS_Shape pipe(const TopoDS_Wire &path, const TopoDS_Wire &profile) {
    BRepOffsetAPI_MakePipeShell shell(path);
    gp_Dir axis;
    if (helix_axis(path, axis))
        shell.SetMode(axis); // keeps the same angle to the axis all the way up
    else
        shell.SetMode(false); // corrected Frenet: no twist
    shell.SetTransitionMode(BRepBuilderAPI_RightCorner);
    shell.Add(profile, false, false);
    if (!shell.IsReady()) refuse("the kernel cannot sweep this outline along this line");
    shell.Build();
    if (!shell.IsDone()) refuse("the sweep failed: the line may bend more sharply than the shape is wide");
    if (!shell.MakeSolid()) refuse("the sweep does not close into a solid");
    return outward(shell.Shape());
}

TopoDS_Shape solid_of(const TopoDS_Shape &shape) {
    if (shape.ShapeType() == TopAbs_SOLID) return shape;
    std::vector<TopoDS_Shape> solids, shells;
    subs(shape, TopAbs_SOLID, solids);
    if (!solids.empty()) return one_or_compound(solids);
    subs(shape, TopAbs_SHELL, shells);
    if (shells.empty()) refuse("the result has no surface left");
    BRepBuilderAPI_MakeSolid make;
    for (const TopoDS_Shape &shell : shells) make.Add(TopoDS::Shell(shell));
    return make.Solid();
}

double distance_to(const gp_Pnt &point, const TopoDS_Shape &shape) {
    BRepExtrema_DistShapeShape measure(BRepBuilderAPI_MakeVertex(point).Vertex(), shape);
    return measure.IsDone() ? measure.Value() : 1e300;
}

// The kernel can answer a wall that is too thick with a solid that looks sound. So every face of the result is tried
// at a few points: it is the old surface, or the rim of an opening, or a full wall away from the old surface.
bool walls_hold(const TopoDS_Shape &result, const TopoDS_Shape &solid, const TopTools_ListOfShape &open, double wall) {
    NCollection_Map<TopoDS_Shape, TopTools_ShapeMapHasher> opened;
    for (TopTools_ListIteratorOfListOfShape it(open); it.More(); it.Next()) opened.Add(it.Value());
    std::vector<TopoDS_Shape> faces, kept, gone;
    subs(solid, TopAbs_FACE, faces);
    for (const TopoDS_Shape &face : faces) (opened.Contains(face) ? gone : kept).push_back(face);
    const TopoDS_Compound outside = compound_of(kept), openings = compound_of(gone);

    std::vector<TopoDS_Shape> made;
    subs(result, TopAbs_FACE, made);
    size_t tried = 0;
    for (const TopoDS_Shape &item : made) {
        const TopoDS_Face &face = TopoDS::Face(item);
        double u0, u1, v0, v1;
        BRepTools::UVBounds(face, u0, u1, v0, v1);
        BRepAdaptor_Surface surface(face);
        int here = 0;
        for (int i = 0; i < 25 && here < 3 && tried < 400; i++) {
            const double u = u0 + (u1 - u0) * (i % 5 + 0.5) / 5, v = v0 + (v1 - v0) * (i / 5 + 0.5) / 5;
            BRepClass_FaceClassifier inside;
            inside.Perform(face, gp_Pnt2d(u, v), 1e-6);
            if (inside.State() != TopAbs_IN) continue;
            here++;
            tried++;
            const gp_Pnt p = surface.Value(u, v);
            const double from_outside = distance_to(p, outside);
            if (from_outside < 1e-3 || from_outside > wall * (1 - 1e-3) - 1e-3) continue;
            if (!gone.empty() && distance_to(p, openings) < 1e-3) continue;
            return false;
        }
    }
    return true;
}

TopoDS_Shape offset_solid(const TopoDS_Shape &solid, double by, const TopTools_ListOfShape &open) {
    const double before = volume(solid);
    const char *wall = open.IsEmpty()
                           ? "the distance is too large for the thinnest part or the tightest curve"
                           : "the wall is too thick for the shape, or a face next to an opening curves tighter";
    TopoDS_Shape result;
    if (open.IsEmpty()) {
        BRepOffsetAPI_MakeOffsetShape make;
        make.PerformByJoin(solid, by, 1e-4, BRepOffset_Skin, false, false, GeomAbs_Arc);
        if (!make.IsDone()) refuse("%s", wall);
        result = make.Shape();
    } else {
        BRepOffsetAPI_MakeThickSolid make;
        make.MakeThickSolidByJoin(solid, open, by, 1e-4, BRepOffset_Skin, true, false, GeomAbs_Arc);
        make.Build();
        if (!make.IsDone()) refuse("%s", wall);
        result = make.Shape();
    }
    if (result.IsNull()) refuse("%s", wall);
    result = outward(solid_of(result));
    const double after = volume(result);
    bool sensible = after > 1e-6 && valid(result);
    if (by < 0) sensible = sensible && after < before * (1 - 1e-9) && walls_hold(result, solid, open, -by);
    if (by > 0 && open.IsEmpty()) sensible = sensible && after > before;
    if (!sensible) refuse("%s", wall);
    return result;
}

} // namespace

extern "C" {

Occ occ_box(V min, V size) {
    return guard("box", "", Occ{}, [&] {
        double x = positive(size.x, "the x size"), y = positive(size.y, "the y size"),
               z = positive(size.z, "the z size");
        BRepPrimAPI_MakeBox make(pnt(min, "the corner"), x, y, z);
        return wrap(make.Solid());
    });
}

Occ occ_cylinder(double r, double h) {
    return guard("cylinder", "", Occ{}, [&] {
        BRepPrimAPI_MakeCylinder make(positive(r, "the radius"), positive(h, "the height"));
        return wrap(make.Solid());
    });
}

Occ occ_cone(double r_bottom, double r_top, double h) {
    return guard("cone", "", Occ{}, [&] {
        finite(r_bottom, "the bottom radius");
        finite(r_top, "the top radius");
        positive(h, "the height");
        if (r_bottom < 0 || r_top < 0) refuse("a radius must not be negative");
        if (r_bottom < 1e-6 && r_top < 1e-6) refuse("one of the two radii must be greater than 0");
        if (std::fabs(r_bottom - r_top) < 1e-7) {
            BRepPrimAPI_MakeCylinder cylinder(r_bottom, h);
            return wrap(cylinder.Solid());
        }
        BRepPrimAPI_MakeCone make(r_bottom < 1e-6 ? 0 : r_bottom, r_top < 1e-6 ? 0 : r_top, h);
        return wrap(make.Solid());
    });
}

Occ occ_sphere(double r) {
    return guard("sphere", "", Occ{}, [&] {
        BRepPrimAPI_MakeSphere make(positive(r, "the radius"));
        return wrap(make.Solid());
    });
}

Occ occ_torus(double r_ring, double r_tube) {
    return guard("torus", "", Occ{}, [&] {
        positive(r_ring, "the ring radius");
        positive(r_tube, "the tube radius");
        if (r_tube >= r_ring) refuse("the tube radius (%g) must be smaller than the ring radius (%g)", r_tube, r_ring);
        BRepPrimAPI_MakeTorus make(r_ring, r_tube);
        return wrap(make.Solid());
    });
}

Occ occ_extrude(Occ flat, V by, double taper_degrees) {
    return guard("extrude", "", Occ{}, [&] {
        std::vector<TopoDS_Shape> faces = faces_of(shape_of(flat), "extruded");
        gp_Vec way = vec(by, "the height");
        if (way.Magnitude() < 1e-6) refuse("the height must not be 0");
        finite(taper_degrees, "the angle");
        if (std::fabs(taper_degrees) >= 89) refuse("the taper angle must be between -89 and 89 degrees");
        std::vector<TopoDS_Shape> solids;
        for (const TopoDS_Shape &face : faces) {
            gp_Pln plane = plane_of(TopoDS::Face(face));
            if (std::fabs(plane.Axis().Direction().Dot(gp_Dir(way))) < 1e-6)
                refuse("the height must lead out of the plane of the flat shape");
            if (taper_degrees != 0) {
                solids.push_back(taper(TopoDS::Face(face), way, taper_degrees));
            } else {
                BRepPrimAPI_MakePrism prism(face, way);
                if (!prism.IsDone()) refuse("the kernel could not extrude this shape");
                solids.push_back(outward(prism.Shape()));
            }
        }
        return wrap(one_or_compound(solids));
    });
}

Occ occ_revolve(Occ flat, V at, V axis, double degrees) {
    return guard("revolve", "does the shape cross the axis?", Occ{}, [&] {
        std::vector<TopoDS_Shape> faces = faces_of(shape_of(flat), "revolved");
        gp_Ax1 line(pnt(at, "the point on the axis"), dir(axis, "the axis"));
        finite(degrees, "the angle");
        if (std::fabs(degrees) < 1e-6) refuse("the angle must not be 0");
        if (std::fabs(degrees) > 360) refuse("the angle must be at most 360 degrees, not %g", degrees);
        const bool full = std::fabs(degrees) > 360 - 1e-9;
        if (degrees < 0) line.Reverse();
        std::vector<TopoDS_Shape> solids;
        for (const TopoDS_Shape &face : faces) {
            one_side(TopoDS::Face(face), line);
            TopoDS_Shape solid;
            if (full) {
                BRepPrimAPI_MakeRevol turn(face, line);
                if (!turn.IsDone()) refuse("the kernel could not turn this shape around the axis");
                solid = turn.Shape();
            } else {
                BRepPrimAPI_MakeRevol turn(face, line, std::fabs(degrees) * M_PI / 180);
                if (!turn.IsDone()) refuse("the kernel could not turn this shape around the axis");
                solid = turn.Shape();
            }
            solid = outward(solid);
            if (volume(solid) < 1e-9 || !valid(solid))
                refuse("turning gives no solid; the axis must lie beside the shape, in its plane");
            solids.push_back(solid);
        }
        return wrap(one_or_compound(solids));
    });
}

Occ occ_loft(const Occ *flats, int count) {
    return guard("loft", "the outlines may be twisted against each other or cross", Occ{}, [&] {
        if (count < 2) refuse("a loft needs at least two flat shapes");
        std::vector<TopoDS_Wire> outlines;
        std::vector<std::vector<TopoDS_Wire>> holes;
        for (int i = 0; i < count; i++) {
            const TopoDS_Shape &shape = shape_of(flats[i]);
            std::vector<TopoDS_Shape> faces;
            subs(shape, TopAbs_FACE, faces);
            if (TopExp_Explorer(shape, TopAbs_SOLID).More() || faces.size() != 1)
                refuse("shape %d must be one flat shape (it has %zu faces)", i + 1, faces.size());
            TopoDS_Wire outline;
            holes.push_back(holes_of(TopoDS::Face(faces[0]), outline));
            outlines.push_back(outline);
            if (holes[i].size() != holes[0].size())
                refuse("every shape of a loft needs the same number of holes (shape %d has %zu, the first %zu)", i + 1,
                       holes[i].size(), holes[0].size());
        }
        auto through = [&](const std::vector<TopoDS_Wire> &wires) {
            // Two outlines: ruled and smooth are the same surface, and ruled keeps planes planes.
            BRepOffsetAPI_ThruSections loft(true, wires.size() == 2);
            for (const TopoDS_Wire &wire : wires) loft.AddWire(wire);
            loft.Build();
            if (!loft.IsDone()) refuse("the kernel found no surface through these outlines");
            return outward(flattened(loft.Shape()));
        };
        TopoDS_Shape result = through(outlines);
        std::vector<TopoDS_Shape> tools;
        for (size_t h = 0; h < holes[0].size(); h++) {
            // The hole of each section that lies most like the first one's.
            std::vector<TopoDS_Wire> wires{holes[0][h]};
            for (int i = 1; i < count; i++) {
                gp_XYZ want = middle_of(wires.back()) - middle_of(outlines[i - 1]);
                size_t best = 0;
                double nearest = 1e300;
                for (size_t k = 0; k < holes[i].size(); k++) {
                    double d = (middle_of(holes[i][k]) - middle_of(outlines[i]) - want).Modulus();
                    if (d < nearest) nearest = d, best = k;
                }
                wires.push_back(holes[i][best]);
            }
            tools.push_back(through(wires));
        }
        result = without(result, tools);
        if (volume(result) < 1e-9 || !valid(result))
            refuse("the outlines do not make a valid solid; they may cross, or lie in the same plane");
        return wrap(result);
    });
}

Occ occ_sweep(Occ flat, Occ along) {
    return guard("sweep", "the line may bend more sharply than the shape is wide", Occ{}, [&] {
        std::vector<TopoDS_Shape> faces = faces_of(shape_of(flat), "swept");
        TopoDS_Wire path = wire_of(shape_of(along));
        BRepAdaptor_CompCurve curve(path);
        gp_Pnt start;
        gp_Vec tangent;
        curve.D1(curve.FirstParameter(), start, tangent);
        if (tangent.Magnitude() < 1e-12) refuse("the line has no direction where it starts");
        std::vector<TopoDS_Shape> solids;
        for (const TopoDS_Shape &face : faces) {
            gp_Pln plane = plane_of(TopoDS::Face(face));
            if (std::fabs(plane.Axis().Direction().Dot(gp_Dir(tangent))) < 0.1)
                refuse("the flat shape must stand across the start of the line, which leaves (%.3g, %.3g, %.3g) along "
                       "(%.3g, %.3g, %.3g); stand_xz or stand_yz turns it upright",
                       start.X(), start.Y(), start.Z(), gp_Dir(tangent).X(), gp_Dir(tangent).Y(), gp_Dir(tangent).Z());
            TopoDS_Wire outline;
            std::vector<TopoDS_Wire> holes = holes_of(TopoDS::Face(face), outline);
            std::vector<TopoDS_Shape> tools;
            for (const TopoDS_Wire &hole : holes) tools.push_back(pipe(path, hole));
            TopoDS_Shape solid = without(pipe(path, outline), tools);
            if (volume(solid) < 1e-9 || !valid(solid))
                refuse("the swept solid runs into itself; bend the line less sharply or use a smaller shape");
            solids.push_back(solid);
        }
        return wrap(one_or_compound(solids));
    });
}

Occ occ_offset(Occ s, double by, const Occ *open, int open_count) {
    const char *what = open_count > 0 ? "hollow" : "offset";
    return guard(what, "the distance may be too large for the tightest curve", Occ{}, [&] {
        const TopoDS_Shape &shape = shape_of(s);
        finite(by, "the distance");
        if (std::fabs(by) < 1e-6) refuse("the distance must not be 0");
        std::vector<TopoDS_Shape> parts;
        elements(shape, parts);
        bool any = false;
        std::vector<bool> used(std::max(open_count, 0));
        std::vector<TopoDS_Shape> results;
        for (const TopoDS_Shape &part : parts) {
            if (part.ShapeType() != TopAbs_SOLID) {
                results.push_back(part);
                continue;
            }
            any = true;
            std::vector<TopoDS_Shape> faces;
            subs(part, TopAbs_FACE, faces);
            TopTools_ListOfShape opened;
            for (int i = 0; i < open_count; i++) {
                const TopoDS_Shape &wanted = shape_of(open[i]);
                for (const TopoDS_Shape &face : faces) {
                    if (!face.IsSame(wanted)) continue;
                    if (!used[i]) opened.Append(face);
                    used[i] = true;
                }
            }
            // With faces to open, a solid that has none of them stays as it is.
            if (open_count > 0 && opened.IsEmpty())
                results.push_back(part);
            else
                results.push_back(offset_solid(part, by, opened));
        }
        if (!any) refuse("only a solid can be offset this way");
        for (bool found : used)
            if (!found) refuse("a face to leave open is not a face of this shape");
        return wrap(one_or_compound(results));
    });
}

} // extern "C"
