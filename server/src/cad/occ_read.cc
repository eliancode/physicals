// Faces and edges one by one, rays and points.
#include "cad/occ_shim.hpp"

#include <BRepAdaptor_Curve.hxx>
#include <BRepAdaptor_Surface.hxx>
#include <BRepClass3d_SolidClassifier.hxx>
#include <BRepClass_FaceClassifier.hxx>
#include <BRepGProp.hxx>
#include <BRepTools.hxx>
#include <GCPnts_AbscissaPoint.hxx>
#include <GProp_GProps.hxx>
#include <IntCurvesFace_ShapeIntersector.hxx>
#include <NCollection_DataMap.hxx>
#include <TopExp.hxx>
#include <gp_Circ.hxx>
#include <gp_Cone.hxx>
#include <gp_Cylinder.hxx>
#include <gp_Elips.hxx>
#include <gp_Lin.hxx>
#include <gp_Pln.hxx>
#include <gp_Sphere.hxx>
#include <gp_Torus.hxx>

#include <memory>

using namespace occ;

struct OccRays {
    IntCurvesFace_ShapeIntersector intersector;
    NCollection_DataMap<TopoDS_Shape, Occ, TopTools_ShapeMapHasher> faces; // one handle per face
};

struct OccInside {
    std::vector<std::unique_ptr<BRepClass3d_SolidClassifier>> solids;
};

namespace {

TopoDS_Face face_of(Occ s) {
    const TopoDS_Shape &shape = shape_of(s);
    if (shape.ShapeType() == TopAbs_FACE) return TopoDS::Face(shape);
    std::vector<TopoDS_Shape> faces;
    subs(shape, TopAbs_FACE, faces);
    if (faces.size() != 1) refuse("one face was expected, not %zu", faces.size());
    return TopoDS::Face(faces[0]);
}

TopoDS_Edge edge_of(Occ s) {
    const TopoDS_Shape &shape = shape_of(s);
    if (shape.ShapeType() == TopAbs_EDGE) return TopoDS::Edge(shape);
    std::vector<TopoDS_Shape> edges;
    for (TopExp_Explorer it(shape, TopAbs_EDGE); it.More() && edges.size() < 2; it.Next())
        edges.push_back(it.Current());
    if (edges.size() != 1) refuse("one edge was expected");
    return TopoDS::Edge(edges[0]);
}

OccSurface surface_type(GeomAbs_SurfaceType type) {
    switch (type) {
    case GeomAbs_Plane: return OCC_PLANE;
    case GeomAbs_Cylinder: return OCC_CYLINDER;
    case GeomAbs_Cone: return OCC_CONE;
    case GeomAbs_Sphere: return OCC_SPHERE;
    case GeomAbs_Torus: return OCC_TORUS;
    case GeomAbs_BezierSurface: return OCC_BEZIER;
    case GeomAbs_BSplineSurface: return OCC_BSPLINE;
    case GeomAbs_SurfaceOfRevolution: return OCC_REVOLUTION;
    case GeomAbs_SurfaceOfExtrusion: return OCC_EXTRUSION;
    case GeomAbs_OffsetSurface: return OCC_OFFSET;
    default: return OCC_OTHER;
    }
}

double arc_length(const TopoDS_Edge &edge) {
    GProp_GProps props;
    BRepGProp::LinearProperties(edge, props);
    return props.Mass();
}

} // namespace

extern "C" {

bool occ_face_info(Occ face, OccFace *out) {
    *out = OccFace{};
    out->type = OCC_OTHER;
    return guard("looking at a face", "", false, [&] {
        TopoDS_Face f = face_of(face);
        BRepAdaptor_Surface surface(f);
        out->type = surface_type(surface.GetType());
        out->reversed = f.Orientation() == TopAbs_REVERSED;
        auto place = [&](const gp_Ax3 &frame) {
            out->origin = from(frame.Location());
            out->axis = from(frame.Direction());
        };
        switch (surface.GetType()) {
        case GeomAbs_Plane:
            place(surface.Plane().Position());
            // The normal of a plane, also when its frame is left-handed.
            out->axis = from(surface.Plane().Axis().Direction());
            break;
        case GeomAbs_Cylinder:
            place(surface.Cylinder().Position());
            out->r = surface.Cylinder().Radius();
            break;
        case GeomAbs_Cone:
            place(surface.Cone().Position());
            out->r = surface.Cone().RefRadius();
            out->r2 = surface.Cone().SemiAngle();
            break;
        case GeomAbs_Sphere:
            place(surface.Sphere().Position());
            out->r = surface.Sphere().Radius();
            break;
        case GeomAbs_Torus:
            place(surface.Torus().Position());
            out->r = surface.Torus().MajorRadius();
            out->r2 = surface.Torus().MinorRadius();
            break;
        default: break;
        }
        BRepTools::UVBounds(f, out->u0, out->u1, out->v0, out->v1);
        return true;
    });
}

bool occ_face_at(Occ face, double u, double v, OccPoint *out) {
    *out = OccPoint{};
    return guard("looking at a point of a face", "", false, [&] {
        TopoDS_Face f = face_of(face);
        BRepAdaptor_Surface surface(f);
        gp_Pnt p;
        gp_Vec du, dv;
        surface.D1(u, v, p, du, dv);
        out->at = from(p);
        out->du = from(du);
        out->dv = from(dv);
        gp_Vec normal = du.Crossed(dv);
        const double length = normal.Magnitude();
        if (!(length >= 1e-12)) return false;
        normal /= length;
        if (f.Orientation() == TopAbs_REVERSED) normal.Reverse();
        out->normal = from(normal);
        return true;
    });
}

bool occ_face_has(Occ face, double u, double v) {
    return guard("testing a point of a face", "", false, [&] {
        BRepClass_FaceClassifier classifier;
        classifier.Perform(face_of(face), gp_Pnt2d(u, v), 1e-6);
        return classifier.State() == TopAbs_IN;
    });
}

bool occ_edge_info(Occ edge, OccEdge *out) {
    *out = OccEdge{};
    out->type = OCC_OTHER_CURVE;
    return guard("looking at an edge", "", false, [&] {
        TopoDS_Edge e = edge_of(edge);
        if (BRep_Tool::Degenerated(e)) {
            TopoDS_Vertex vertex = TopExp::FirstVertex(e);
            out->degenerate = true;
            if (!vertex.IsNull()) out->start = out->end = out->centre = from(BRep_Tool::Pnt(vertex));
            return true;
        }
        BRepAdaptor_Curve curve(e);
        out->t0 = curve.FirstParameter();
        out->t1 = curve.LastParameter();
        const bool reversed = e.Orientation() == TopAbs_REVERSED;
        out->start = from(curve.Value(reversed ? out->t1 : out->t0));
        out->end = from(curve.Value(reversed ? out->t0 : out->t1));
        out->length = arc_length(e);
        switch (curve.GetType()) {
        case GeomAbs_Line:
            out->type = OCC_LINE;
            out->axis = from(curve.Line().Direction());
            break;
        case GeomAbs_Circle:
            out->type = OCC_CIRCLE;
            out->centre = from(curve.Circle().Location());
            out->axis = from(curve.Circle().Axis().Direction());
            out->r = curve.Circle().Radius();
            break;
        case GeomAbs_Ellipse:
            out->type = OCC_ELLIPSE;
            out->centre = from(curve.Ellipse().Location());
            out->axis = from(curve.Ellipse().Axis().Direction());
            out->r = curve.Ellipse().MajorRadius();
            break;
        case GeomAbs_BezierCurve: out->type = OCC_BEZIER_CURVE; break;
        case GeomAbs_BSplineCurve: out->type = OCC_BSPLINE_CURVE; break;
        default: break;
        }
        return true;
    });
}

V occ_edge_at(Occ edge, double t) {
    return guard("a point of an edge", "", V{}, [&] {
        TopoDS_Edge e = edge_of(edge);
        if (BRep_Tool::Degenerated(e)) {
            TopoDS_Vertex vertex = TopExp::FirstVertex(e);
            return vertex.IsNull() ? V{} : from(BRep_Tool::Pnt(vertex));
        }
        return from(BRepAdaptor_Curve(e).Value(finite(t, "the parameter")));
    });
}

int occ_edge_points(Occ edge, Occ on, double step, V **out) {
    *out = nullptr;
    return guard("the points along an edge", "", -1, [&] {
        TopoDS_Edge e = edge_of(edge);
        if (BRep_Tool::Degenerated(e)) return 0;
        if (on && BRep_Tool::IsClosed(e, face_of(on))) return 0;
        BRepAdaptor_Curve curve(e);
        int n = 2;
        if (curve.GetType() != GeomAbs_Line) {
            const double wanted = arc_length(e) / positive(step, "the step");
            n = static_cast<int>(std::min(96.0, std::max(8.0, wanted)));
        }
        const double length = GCPnts_AbscissaPoint::Length(curve);
        const bool reversed = e.Orientation() == TopAbs_REVERSED;
        V *points = new V[n];
        for (int i = 0; i < n; i++) {
            double f = static_cast<double>(i) / (n - 1);
            if (reversed) f = 1 - f;
            GCPnts_AbscissaPoint at(curve, length * f, curve.FirstParameter());
            points[i] = from(curve.Value(at.Parameter()));
        }
        *out = points;
        return n;
    });
}

OccRays *occ_rays(Occ s) {
    return guard("preparing rays", "", static_cast<OccRays *>(nullptr), [&] {
        const TopoDS_Shape &shape = shape_of(s);
        std::unique_ptr<OccRays> rays(new OccRays);
        rays->intersector.Load(shape, 1e-6);
        return rays.release();
    });
}

bool occ_rays_first(OccRays *rays, V start, V direction, double limit, OccHit *out) {
    *out = OccHit{};
    return guard("a ray", "", false, [&] {
        if (!rays) refuse("the rays were not prepared");
        gp_Lin line(pnt(start, "the start of the ray"), dir(direction, "the direction of the ray"));
        if (!(limit > 1e-5)) return false;
        rays->intersector.PerformNearest(line, 1e-5, limit);
        if (!rays->intersector.IsDone() || rays->intersector.NbPnt() < 1) return false;
        const TopoDS_Face &face = rays->intersector.Face(1);
        const Occ *known = rays->faces.Seek(face);
        out->face = known ? *known : wrap(face);
        if (!known) rays->faces.Bind(face, out->face);
        out->distance = rays->intersector.WParameter(1);
        out->u = rays->intersector.UParameter(1);
        out->v = rays->intersector.VParameter(1);
        return true;
    });
}

OccInside *occ_inside(Occ s) {
    return guard("preparing to test points", "", static_cast<OccInside *>(nullptr), [&] {
        const TopoDS_Shape &shape = shape_of(s);
        std::unique_ptr<OccInside> inside(new OccInside);
        std::vector<TopoDS_Shape> solids;
        subs(shape, TopAbs_SOLID, solids);
        for (const TopoDS_Shape &solid : solids) inside->solids.emplace_back(new BRepClass3d_SolidClassifier(solid));
        return inside.release();
    });
}

bool occ_inside_has(OccInside *in, V point) {
    return guard("testing a point", "", false, [&] {
        if (!in) refuse("the point test was not prepared");
        gp_Pnt p = pnt(point);
        for (auto &solid : in->solids) {
            solid->Perform(p, 1e-6);
            if (solid->State() == TopAbs_IN) return true;
        }
        return false;
    });
}

} // extern "C"
