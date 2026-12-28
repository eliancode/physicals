// Booleans, and rounding or breaking edges. "OpenCASCADE calls", "Booleans", in tests/golden/cad/README.md.
#include "cad/occ_shim.hpp"

#include <BRepAlgoAPI_BooleanOperation.hxx>
#include <BRepAlgoAPI_Common.hxx>
#include <BRepAlgoAPI_Cut.hxx>
#include <BRepAlgoAPI_Fuse.hxx>
#include <BRepBndLib.hxx>
#include <BRepFilletAPI_MakeChamfer.hxx>
#include <BRepFilletAPI_MakeFillet.hxx>
#include <BRepPrimAPI_MakeBox.hxx>
#include <NCollection_Map.hxx>
#include <TopTools_ListOfShape.hxx>
#include <gp_Ax2.hxx>

#include <sstream>

using namespace occ;

namespace {

int dimension(const TopoDS_Shape &element) {
    switch (element.ShapeType()) {
    case TopAbs_COMPSOLID:
    case TopAbs_SOLID: return 3;
    case TopAbs_SHELL:
    case TopAbs_FACE: return 2;
    case TopAbs_WIRE:
    case TopAbs_EDGE: return 1;
    default: return 0;
    }
}

// The pieces of the items that have something in them.
std::vector<TopoDS_Shape> pieces(const Occ *items, int count) {
    std::vector<TopoDS_Shape> all, kept;
    for (int i = 0; i < count; i++)
        if (items[i]) elements(items[i]->shape, all);
    for (const TopoDS_Shape &piece : all)
        if (!is_empty(piece)) kept.push_back(piece);
    return kept;
}

TopoDS_Shape run(BRepAlgoAPI_BooleanOperation &operation, const std::vector<TopoDS_Shape> &arguments,
                 const std::vector<TopoDS_Shape> &tools) {
    TopTools_ListOfShape a, b;
    for (const TopoDS_Shape &shape : arguments) a.Append(shape);
    for (const TopoDS_Shape &shape : tools) b.Append(shape);
    operation.SetArguments(a);
    operation.SetTools(b);
    operation.SetRunParallel(true);
    operation.Build();
    if (!operation.IsDone() || operation.HasErrors()) {
        std::ostringstream words;
        operation.DumpErrors(words);
        refuse("the boolean failed (%.300s): shapes that only just touch or nearly coincide can do this; make them "
               "overlap by 0.01",
               words.str().c_str());
    }
    return operation.Shape();
}

Bnd_Box rough_box(const TopoDS_Shape &shape) {
    Bnd_Box box;
    BRepBndLib::Add(shape, box);
    return box;
}

// Compounds dissolved, shells to faces; each once.
void expand(const TopoDS_Shape &shape, std::vector<TopoDS_Shape> &out,
            NCollection_Map<TopoDS_Shape, TopTools_ShapeMapHasher> &seen) {
    if (shape.IsNull()) return;
    if (shape.ShapeType() == TopAbs_COMPOUND || shape.ShapeType() == TopAbs_SHELL) {
        for (TopoDS_Iterator it(shape); it.More(); it.Next()) expand(it.Value(), out, seen);
    } else if (seen.Add(shape)) {
        out.push_back(shape);
    }
}

TopoDS_Shape common_of(const TopoDS_Shape &a, const TopoDS_Shape &b) {
    std::vector<TopoDS_Shape> left, right, found;
    NCollection_Map<TopoDS_Shape, TopTools_ShapeMapHasher> seen;
    elements(a, left);
    elements(b, right);
    std::vector<Bnd_Box> boxes;
    for (const TopoDS_Shape &shape : right) boxes.push_back(rough_box(shape));
    for (const TopoDS_Shape &x : left) {
        Bnd_Box box = rough_box(x);
        for (size_t i = 0; i < right.size(); i++) {
            if (box.IsVoid() || boxes[i].IsVoid() || box.IsOut(boxes[i])) continue;
            BRepAlgoAPI_Common common;
            expand(clean(run(common, {x}, {right[i]})), found, seen);
        }
    }
    if (found.empty()) return empty_compound();
    TopoDS_Shape result = found.size() == 1 ? found[0] : TopoDS_Shape(compound_of(found));
    return unwrap(clean(result));
}

enum class Edging { fillet, chamfer };

// Rounds or breaks edges, one solid at a time.
TopoDS_Shape edging(Occ s, const Occ *edges, int count, double size, Edging kind) {
    const TopoDS_Shape &shape = shape_of(s);
    const bool round = kind == Edging::fillet;
    positive(size, round ? "the radius" : "the size");
    if (count <= 0) refuse("no edges were chosen");
    std::vector<TopoDS_Shape> parts;
    elements(shape, parts);
    std::vector<bool> used(count);
    for (TopoDS_Shape &part : parts) {
        if (dimension(part) != 3) continue;
        std::vector<TopoDS_Shape> own;
        subs(part, TopAbs_EDGE, own);
        std::vector<TopoDS_Edge> chosen;
        for (int i = 0; i < count; i++) {
            const TopoDS_Shape &wanted = shape_of(edges[i]);
            for (const TopoDS_Shape &edge : own) {
                if (!edge.IsSame(wanted)) continue;
                chosen.push_back(TopoDS::Edge(edge));
                used[i] = true;
                break;
            }
        }
        if (chosen.empty()) continue;
        const char *why = round
                              ? "the radius is probably too large for the faces next to one of the edges; try a "
                                "smaller one, or round fewer edges at once"
                              : "the size is probably too large for the faces next to one of the edges; try a smaller "
                                "one, or take fewer edges at once";
        TopoDS_Shape result;
        try {
            if (round) {
                BRepFilletAPI_MakeFillet make(part);
                for (const TopoDS_Edge &edge : chosen) make.Add(size, edge);
                make.Build();
                if (!make.IsDone()) refuse("%s", why);
                result = make.Shape();
            } else {
                BRepFilletAPI_MakeChamfer make(part);
                for (const TopoDS_Edge &edge : chosen) make.Add(size, edge);
                make.Build();
                if (!make.IsDone()) refuse("%s", why);
                result = make.Shape();
            }
        } catch (const Standard_Failure &e) {
            refuse("%s (the kernel: %.200s)", why,
                   e.GetMessageString() && *e.GetMessageString() ? e.GetMessageString() : e.DynamicType()->Name());
        }
        if (result.IsNull() || !valid(result) || !(volume(result) > 0)) refuse("%s", why);
        part = unwrap(result);
    }
    for (bool found : used)
        if (!found)
            refuse("a chosen edge is not an edge of a solid of this shape%s",
                   round ? " (for a flat shape use round_corners)" : "");
    return parts.size() == 1 ? parts[0] : TopoDS_Shape(compound_of(parts));
}

} // namespace

extern "C" {

Occ occ_join(const Occ *items, int count) {
    return guard("join", "", Occ{}, [&] {
        std::vector<TopoDS_Shape> all = pieces(items, count);
        if (all.empty()) return wrap(empty_compound());
        for (const TopoDS_Shape &piece : all)
            if (dimension(piece) != dimension(all[0]))
                refuse("solids, flat shapes and lines cannot be joined with each other");
        TopoDS_Shape result = all[0];
        if (all.size() > 1) {
            BRepAlgoAPI_Fuse fuse;
            result = run(fuse, {all[0]}, std::vector<TopoDS_Shape>(all.begin() + 1, all.end()));
        }
        return wrap(unwrap(clean(result)));
    });
}

Occ occ_cut(Occ from, const Occ *tools, int count) {
    return guard("cut", "", Occ{}, [&] {
        const TopoDS_Shape &shape = shape_of(from);
        std::vector<TopoDS_Shape> arguments = pieces(&from, 1), list = pieces(tools, count);
        if (arguments.empty()) return wrap(empty_compound());
        TopoDS_Shape result = shape;
        for (const TopoDS_Shape &tool : list)
            for (const TopoDS_Shape &argument : arguments)
                if (dimension(tool) < dimension(argument))
                    refuse("what is cut away must be at least as solid as what it is cut from (a flat shape cannot "
                           "cut a solid; use half, or extrude it first)");
        if (!list.empty()) {
            BRepAlgoAPI_Cut cut;
            result = run(cut, arguments, list);
        }
        return wrap(unwrap(clean(result)));
    });
}

Occ occ_common(Occ a, Occ b) {
    return guard("common", "", Occ{}, [&] {
        if (!a || !b) return wrap(empty_compound());
        return wrap(common_of(a->shape, b->shape));
    });
}

Occ occ_half(Occ s, V at, V toward) {
    return guard("half", "", Occ{}, [&] {
        const TopoDS_Shape &shape = shape_of(s);
        gp_Pnt point = pnt(at, "the point of the plane");
        gp_Dir normal = dir(toward, "the direction");
        if (is_empty(shape)) return wrap(shape);
        Bnd_Box box = rough_box(shape);
        gp_Pnt middle((box.CornerMin().XYZ() + box.CornerMax().XYZ()) / 2);
        const double reach = std::sqrt(box.SquareExtent()) + point.Distance(middle) + 10;
        // A block standing on the plane, on the side that is kept, far wider than the shape.
        gp_Ax2 frame(point, normal);
        gp_XYZ corner = point.XYZ() - frame.XDirection().XYZ() * reach - frame.YDirection().XYZ() * reach;
        frame.SetLocation(gp_Pnt(corner));
        BRepPrimAPI_MakeBox block(frame, 2 * reach, 2 * reach, reach);
        return wrap(common_of(shape, block.Solid()));
    });
}

Occ occ_fillet(Occ s, const Occ *edges, int count, double r) {
    return guard("fillet", "the radius is probably too large", Occ{},
                 [&] { return wrap(edging(s, edges, count, r, Edging::fillet)); });
}

Occ occ_chamfer(Occ s, const Occ *edges, int count, double size) {
    return guard("chamfer", "the size is probably too large", Occ{},
                 [&] { return wrap(edging(s, edges, count, size, Edging::chamfer)); });
}

} // extern "C"
