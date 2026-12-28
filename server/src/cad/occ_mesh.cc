// Triangles, and the lines of their borders. "OpenCASCADE calls", "Meshing", in tests/golden/cad/README.md.
#include "cad/occ_shim.hpp"

#include <BRepAdaptor_Curve.hxx>
#include <BRepMesh_IncrementalMesh.hxx>
#include <BRepTools.hxx>
#include <GCPnts_TangentialDeflection.hxx>
#include <NCollection_Map.hxx>
#include <Poly_Polygon3D.hxx>
#include <Poly_PolygonOnTriangulation.hxx>
#include <Poly_Triangulation.hxx>

using namespace occ;

extern "C" {

void occ_clean(Occ s) {
    guard("dropping a mesh", "", false, [&] {
        BRepTools::Clean(shape_of(s));
        return true;
    });
}

bool occ_mesh(Occ s, double tolerance, bool relative, double angle, OccMesh *out) {
    *out = OccMesh{};
    return guard("meshing", "", false, [&] {
        const TopoDS_Shape &shape = shape_of(s);
        positive(tolerance, "the mesh tolerance");
        positive(angle, "the mesh angle");
        std::vector<TopoDS_Shape> faces;
        subs(shape, TopAbs_FACE, faces);
        if (faces.empty()) return true;
        BRepMesh_IncrementalMesh mesher(shape, tolerance, relative, angle, true);
        mesher.Perform();

        size_t points = 0, triangles = 0;
        for (const TopoDS_Shape &face : faces) {
            TopLoc_Location location;
            const Handle(Poly_Triangulation) &mesh = BRep_Tool::Triangulation(TopoDS::Face(face), location);
            if (mesh.IsNull()) continue;
            points += static_cast<size_t>(mesh->NbNodes());
            triangles += static_cast<size_t>(mesh->NbTriangles());
        }
        if (points > UINT32_MAX) refuse("the mesh has more points than can be numbered");
        V *point = new V[points + 1];
        uint32_t (*corner)[3] = new uint32_t[triangles + 1][3];
        uint32_t *owner = new uint32_t[triangles + 1];
        size_t p = 0, t = 0;
        for (size_t f = 0; f < faces.size(); f++) {
            TopLoc_Location location;
            const Handle(Poly_Triangulation) &mesh = BRep_Tool::Triangulation(TopoDS::Face(faces[f]), location);
            if (mesh.IsNull()) continue;
            const gp_Trsf &place = location.Transformation();
            const bool reversed = faces[f].Orientation() == TopAbs_REVERSED;
            const uint32_t first = static_cast<uint32_t>(p);
            for (int i = 1; i <= mesh->NbNodes(); i++) point[p++] = from(mesh->Node(i).Transformed(place));
            for (int i = 1; i <= mesh->NbTriangles(); i++) {
                int a = 0, b = 0, c = 0;
                mesh->Triangle(i).Get(a, b, c);
                if (reversed) std::swap(b, c);
                corner[t][0] = first + static_cast<uint32_t>(a - 1);
                corner[t][1] = first + static_cast<uint32_t>(b - 1);
                corner[t][2] = first + static_cast<uint32_t>(c - 1);
                owner[t++] = static_cast<uint32_t>(f);
            }
        }
        *out = OccMesh{point, corner, owner, p, t};
        return true;
    });
}

int occ_mesh_lines(Occ s, V **points, uint32_t **starts) {
    *points = nullptr;
    *starts = nullptr;
    return guard("the outlines of a shape", "", -1, [&] {
        const TopoDS_Shape &shape = shape_of(s);
        std::vector<V> line_points;
        std::vector<uint32_t> line_starts{0};
        NCollection_Map<TopoDS_Shape, TopTools_ShapeMapHasher> seen;
        auto close = [&] {
            if (line_points.size() >= line_starts.back() + 2)
                line_starts.push_back(static_cast<uint32_t>(line_points.size()));
            else
                line_points.resize(line_starts.back());
        };

        std::vector<TopoDS_Shape> faces;
        subs(shape, TopAbs_FACE, faces);
        for (const TopoDS_Shape &item : faces) {
            const TopoDS_Face &face = TopoDS::Face(item);
            TopLoc_Location location;
            const Handle(Poly_Triangulation) &mesh = BRep_Tool::Triangulation(face, location);
            std::vector<TopoDS_Shape> edges;
            subs(face, TopAbs_EDGE, edges);
            for (const TopoDS_Shape &child : edges) {
                const TopoDS_Edge &edge = TopoDS::Edge(child);
                if (mesh.IsNull() || !seen.Add(edge) || BRep_Tool::IsClosed(edge, face)) continue;
                const Handle(Poly_PolygonOnTriangulation) &polygon =
                    BRep_Tool::PolygonOnTriangulation(edge, mesh, location);
                if (polygon.IsNull()) continue;
                const bool reversed = edge.Orientation() == TopAbs_REVERSED;
                const int n = polygon->NbNodes();
                for (int i = 1; i <= n; i++) {
                    int node = polygon->Node(reversed ? n + 1 - i : i);
                    line_points.push_back(from(mesh->Node(node).Transformed(location.Transformation())));
                }
                close();
            }
        }

        // Edges of lines, which have no face.
        for (TopExp_Explorer it(shape, TopAbs_EDGE, TopAbs_FACE); it.More(); it.Next()) {
            const TopoDS_Edge &edge = TopoDS::Edge(it.Current());
            if (BRep_Tool::Degenerated(edge) || !seen.Add(edge)) continue;
            BRepAdaptor_Curve curve(edge);
            GCPnts_TangentialDeflection sample(curve, 0.1, 0.05);
            const bool reversed = edge.Orientation() == TopAbs_REVERSED;
            const int n = sample.NbPoints();
            for (int i = 1; i <= n; i++) line_points.push_back(from(sample.Value(reversed ? n + 1 - i : i)));
            close();
        }

        V *p = new V[line_points.size() + 1];
        std::copy(line_points.begin(), line_points.end(), p);
        uint32_t *at = new uint32_t[line_starts.size()];
        std::copy(line_starts.begin(), line_starts.end(), at);
        *points = p;
        *starts = at;
        return static_cast<int>(line_starts.size()) - 1;
    });
}

} // extern "C"
