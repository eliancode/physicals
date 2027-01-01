// STEP and BREP files. "OpenCASCADE calls", "STEP and BREP", in tests/golden/cad/README.md.
#include "cad/occ_shim.hpp"

#include <APIHeaderSection_MakeHeader.hxx>
#include <BRepTools.hxx>
#include <IFSelect_ReturnStatus.hxx>
#include <Interface_Static.hxx>
#include <NCollection_DataMap.hxx>
#include <NCollection_Sequence.hxx>
#include <Quantity_ColorRGBA.hxx>
#include <STEPCAFControl_Controller.hxx>
#include <STEPCAFControl_Reader.hxx>
#include <STEPCAFControl_Writer.hxx>
#include <STEPControl_Controller.hxx>
#include <StepData_StepModel.hxx>
#include <TCollection_AsciiString.hxx>
#include <TCollection_ExtendedString.hxx>
#include <TCollection_HAsciiString.hxx>
#include <TDF_Label.hxx>
#include <TDataStd_Name.hxx>
#include <TDocStd_Document.hxx>
#include <XCAFApp_Application.hxx>
#include <XCAFDoc_ColorTool.hxx>
#include <XCAFDoc_DocumentTool.hxx>
#include <XCAFDoc_ShapeTool.hxx>
#include <XSControl_WorkSession.hxx>

#include <fstream>
#include <sys/stat.h>

using namespace occ;

namespace {

constexpr int TREE_DEPTH = 64;

// The tree with each node's shape made: a node with children is the compound of theirs, at its place.
struct Node {
    TopoDS_Shape shape;
    std::string name;
    bool has_color = false;
    Quantity_ColorRGBA color;
    std::vector<Node> children;
};

int hex(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

Quantity_ColorRGBA color_of(const char *text) {
    int value[6];
    bool good = strlen(text) == 7 && text[0] == '#';
    for (int i = 0; good && i < 6; i++) good = (value[i] = hex(text[i + 1])) >= 0;
    if (!good) refuse("a colour is written like \"#5b8def\", not \"%.40s\"", text);
    return Quantity_ColorRGBA(Quantity_Color((value[0] * 16 + value[1]) / 255.0, (value[2] * 16 + value[3]) / 255.0,
                                             (value[4] * 16 + value[5]) / 255.0, Quantity_TOC_sRGB),
                              1.0f);
}

Node build(const OccTree &tree, int depth) {
    if (depth > TREE_DEPTH) refuse("groups are nested more than %d deep", TREE_DEPTH);
    Node node;
    if (tree.name) node.name = tree.name;
    if (tree.color) {
        node.has_color = true;
        node.color = color_of(tree.color);
    }
    if (tree.count > 0) {
        std::vector<TopoDS_Shape> shapes;
        for (int i = 0; i < tree.count; i++) {
            node.children.push_back(build(tree.children[i], depth + 1));
            if (!is_empty(node.children.back().shape)) shapes.push_back(node.children.back().shape);
        }
        gp_Trsf place = trsf(tree.place);
        if (place.IsNegative() || std::fabs(std::fabs(place.ScaleFactor()) - 1) > 1e-6)
            refuse("a group may only be turned and moved");
        if (place.Form() != gp_Identity) place.SetScaleFactor(1);
        node.shape = compound_of(shapes).Moved(location(place));
    } else {
        node.shape = tree.shape ? tree.shape->shape : TopoDS_Shape(empty_compound());
    }
    return node;
}

// build123d's names: nodes without one, below a named one, are numbered under its name, and so is that one.
bool shares_name(const Node &node) {
    for (const Node &child : node.children)
        if (child.name.empty()) return true;
    return false;
}

TDF_Label referred(const TDF_Label &label) {
    TDF_Label target;
    if (!label.IsNull() && XCAFDoc_ShapeTool::IsReference(label) &&
        XCAFDoc_ShapeTool::GetReferredShape(label, target) && !target.IsNull())
        return target;
    return label;
}

struct Writing {
    Handle(XCAFDoc_ShapeTool) shapes;
    Handle(XCAFDoc_ColorTool) colors;
    std::vector<std::pair<std::string, int>> counts;
    std::vector<TDF_Label> instances; // those with a colour of their own
};

void describe(Writing &to, const Node &node, const TDF_Label &label, const std::string &name) {
    const TDF_Label target = referred(label);
    if (!name.empty()) {
        TCollection_ExtendedString text(name.c_str(), true);
        TDataStd_Name::Set(label, text);
        if (!target.IsEqual(label)) TDataStd_Name::Set(target, text);
    }
    if (!node.has_color) return;
    to.colors->SetColor(label, node.color, XCAFDoc_ColorGen);
    if (!target.IsEqual(label)) {
        to.colors->SetColor(target, node.color, XCAFDoc_ColorGen);
        to.instances.push_back(label);
    }
    if (!node.children.empty()) return;
    TopAbs_ShapeEnum kind = TopAbs_SOLID;
    XCAFDoc_ColorType type = XCAFDoc_ColorSurf;
    if (!TopExp_Explorer(node.shape, kind).More()) kind = TopAbs_FACE;
    if (!TopExp_Explorer(node.shape, kind).More()) kind = TopAbs_EDGE, type = XCAFDoc_ColorCurv;
    for (TopExp_Explorer it(node.shape, kind); it.More(); it.Next()) {
        TDF_Label sub = to.shapes->AddSubShape(target, it.Current());
        if (!sub.IsNull()) to.colors->SetColor(sub, node.color, type);
    }
}

// Pre-order: the parent's label exists before its children are added. A node is numbered when it is reached, so the
// numbers run in the same order as build123d's.
void add(Writing &to, const Node &node, const TDF_Label *parent, const std::string &inherited) {
    if (is_empty(node.shape)) return;
    TDF_Label label =
        parent ? to.shapes->AddComponent(referred(*parent), node.shape) : to.shapes->AddShape(node.shape, false);
    if (label.IsNull()) return;
    const std::string &above = node.name.empty() ? inherited : node.name;
    std::string name = node.name;
    if ((!node.name.empty() && shares_name(node)) || (node.name.empty() && !inherited.empty())) {
        int index = 0;
        bool found = false;
        for (auto &entry : to.counts) {
            if (entry.first != above) continue;
            index = entry.second++;
            found = true;
            break;
        }
        if (!found) to.counts.emplace_back(above, 1);
        name = above + "-" + std::to_string(index);
    }
    describe(to, node, label, name);
    for (const Node &child : node.children) add(to, child, &label, above);
}

// A placed instance with the colour of its part needs none of its own. 7.9.3 would write one for each, which the STEP
// files of the Python worker (OpenCASCADE 8) do not have; an instance that was not moved has one there too.
void drop_repeated_colors(Writing &to) {
    for (const TDF_Label &label : to.instances) {
        Quantity_ColorRGBA own, part;
        if (!XCAFDoc_ShapeTool::GetLocation(label).IsIdentity() &&
            XCAFDoc_ColorTool::GetColor(label, XCAFDoc_ColorGen, own) &&
            XCAFDoc_ColorTool::GetColor(referred(label), XCAFDoc_ColorGen, part) && own.IsEqual(part))
            to.colors->UnSetColor(label, XCAFDoc_ColorGen);
    }
}

// ---- reading --------------------------------------------------------------------------------------------------------

struct Part {
    TopoDS_Shape shape;
    std::string name;
    std::vector<Part> children;
};

std::string name_of(const TDF_Label &label) {
    Handle(TDataStd_Name) name;
    if (!label.FindAttribute(TDataStd_Name::GetID(), name)) return "";
    TCollection_AsciiString text(name->Get(), '?');
    return text.ToCString();
}

Part read_label(const TDF_Label &label, int depth) {
    if (depth > TREE_DEPTH) refuse("the file nests assemblies more than %d deep", TREE_DEPTH);
    const TDF_Label target = referred(label);
    Part part;
    if (XCAFDoc_ShapeTool::IsAssembly(target)) {
        NCollection_Sequence<TDF_Label> components;
        XCAFDoc_ShapeTool::GetComponents(target, components);
        std::vector<TopoDS_Shape> shapes;
        for (int i = 1; i <= components.Length(); i++) {
            part.children.push_back(read_label(components.Value(i), depth + 1));
            shapes.push_back(part.children.back().shape);
        }
        part.shape = compound_of(shapes);
    } else {
        part.shape = XCAFDoc_ShapeTool::GetShape(target);
        if (part.shape.IsNull()) part.shape = empty_compound();
    }
    part.name = name_of(target);
    part.shape.Move(XCAFDoc_ShapeTool::GetLocation(label), false);
    return part;
}

} // namespace

extern "C" {

bool occ_write_step(const OccTree *root, const char *path) {
    return guard("writing the STEP file", "", false, [&] {
        if (!root || !path) refuse("nothing to write");
        quiet();
        Node tree = build(*root, 0);
        if (is_empty(tree.shape)) refuse("there is nothing to export: the shape is empty");

        Handle(TDocStd_Document) doc = new TDocStd_Document("XmlOcaf");
        XCAFApp_Application::GetApplication()->InitDocument(doc);
        XCAFDoc_DocumentTool::SetLengthUnit(doc, 0.001);
        Writing to{XCAFDoc_DocumentTool::ShapeTool(doc->Main()), XCAFDoc_DocumentTool::ColorTool(doc->Main()), {}, {}};
        XCAFDoc_ShapeTool::SetAutoNaming(true);
        add(to, tree, nullptr, "");
        drop_repeated_colors(to);
        to.shapes->UpdateAssemblies();

        STEPCAFControl_Writer writer(new XSControl_WorkSession, false);
        writer.SetColorMode(true);
        writer.SetLayerMode(true);
        writer.SetNameMode(true);
        Handle(StepData_StepModel) model = writer.ChangeWriter().Model();
        APIHeaderSection_MakeHeader header(model);
        if (!header.IsDone()) {
            header = APIHeaderSection_MakeHeader(0);
            header.Apply(model);
        }
        if (!tree.name.empty()) header.SetName(new TCollection_HAsciiString(tree.name.c_str()));
        header.SetOriginatingSystem(new TCollection_HAsciiString("physical-cad"));
        STEPCAFControl_Controller::Init();
        STEPControl_Controller::Init();
        Interface_Static::SetIVal("write.surfacecurve.mode", 1);
        Interface_Static::SetIVal("write.precision.mode", 0);
        if (!writer.Transfer(doc, STEPControl_AsIs)) refuse("the shape could not be translated to STEP");
        if (writer.Write(path) != IFSelect_RetDone) refuse("cannot write %s", path);
        return true;
    });
}

Occ occ_read_step(const char *path) {
    return guard("reading a STEP file", "is it a complete STEP file?", Occ{}, [&] {
        if (!path) refuse("no file was named");
        struct stat found;
        if (stat(path, &found) != 0 || !S_ISREG(found.st_mode)) refuse("there is no file %s", path);
        quiet();
        Handle(TDocStd_Document) doc = new TDocStd_Document("XCAF");
        Handle(XCAFDoc_ShapeTool) shapes = XCAFDoc_DocumentTool::ShapeTool(doc->Main());
        XCAFDoc_DocumentTool::ColorTool(doc->Main());
        STEPCAFControl_Reader reader;
        reader.SetNameMode(true);
        reader.SetColorMode(true);
        reader.SetLayerMode(true);
        if (reader.ReadFile(path) != IFSelect_RetDone) refuse("%s is not a STEP file the kernel can read", path);
        if (!reader.Transfer(doc)) refuse("nothing could be read from %s", path);

        NCollection_Sequence<TDF_Label> free;
        shapes->GetFreeShapes(free);
        Part root;
        std::vector<TopoDS_Shape> all;
        for (int i = 1; i <= free.Length(); i++) {
            root.children.push_back(read_label(free.Value(i), 0));
            all.push_back(root.children.back().shape);
        }
        if (root.children.size() == 1) {
            Part only = std::move(root.children[0]);
            root = std::move(only);
        } else {
            root.shape = compound_of(all);
        }
        // A shape written with a place comes back as a one-child assembly of the same name: return the shape itself.
        if (root.children.size() == 1) {
            Part &placed = root.children[0];
            if (placed.children.empty() && (placed.name == root.name || root.name.rfind("=>[", 0) == 0) &&
                root.shape.Location().IsIdentity())
                return wrap(placed.shape);
        }
        return wrap(root.shape);
    });
}

bool occ_write_brep(Occ s, const char *path) {
    return guard("writing a shape", "", false, [&] {
        if (!path) refuse("no file was named");
        if (!BRepTools::Write(shape_of(s), path, true, false, TopTools_FormatVersion_CURRENT))
            refuse("cannot write %s", path);
        return true;
    });
}

Occ occ_read_brep(const char *path) {
    return guard("reading a shape", "is the file complete?", Occ{}, [&] {
        if (!path) refuse("no file was named");
        struct stat found;
        if (stat(path, &found) != 0 || !S_ISREG(found.st_mode)) refuse("there is no file %s", path);
        TopoDS_Shape shape;
        BRep_Builder builder;
        std::ifstream in(path, std::ios::binary);
        if (!in) refuse("cannot open %s", path);
        // The kernel's reader loops forever on a file that stops early, unless reading past the end throws.
        in.exceptions(std::ios::failbit | std::ios::badbit);
        try {
            BRepTools::Read(shape, in, builder);
        } catch (const std::ios_base::failure &) { refuse("%s is cut off or not a BREP file", path); }
        if (shape.IsNull()) refuse("%s holds no shape", path);
        return wrap(shape);
    });
}

} // extern "C"
