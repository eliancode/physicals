// Simulation results for the simulation card. Engines write many formats; the card draws one. This reads an engine's
// output into a Dataset, derives what the card shows (outer surface, sections, streamlines, scalars such as von Mises
// stress) and builds a SimResult, which simres_pages cuts into the pages the card fetches.
//
// Every file is untrusted: counts and indexes are checked before they are used.
#pragma once
#include "base/json.h"
#include "base/os.h"
#include "codec/codec.h"

typedef enum SimResErr { SIMRES_OTHER, SIMRES_IO, SIMRES_FORMAT, SIMRES_INVALID, SIMRES_REQUEST } SimResErr;

typedef struct P3 {
    double v[3];
} P3;
typedef struct Tri {
    uint32_t v[3];
} Tri;
typedef LIST(P3) P3List;
typedef LIST(Tri) TriList;
typedef LIST(double) F64List;
typedef LIST(float) F32List;
typedef LIST(uint32_t) U32List;
typedef LIST(F32List) F32Steps; // one list per step
typedef LIST(U32List) U32Lists;
typedef LIST(size_t) SizeList;

// ---- a mesh with values, as read ------------------------------------------------------------------------------------
enum { // VTK's cell numbers
    CELL_VERTEX = 1,
    CELL_POLY_VERTEX,
    CELL_LINE,
    CELL_POLY_LINE,
    CELL_TRIANGLE,
    CELL_TRIANGLE_STRIP,
    CELL_POLYGON,
    CELL_PIXEL,
    CELL_QUAD,
    CELL_TETRA,
    CELL_VOXEL,
    CELL_HEXAHEDRON,
    CELL_WEDGE,
    CELL_PYRAMID,
    CELL_QUADRATIC_EDGE = 21,
    CELL_QUADRATIC_TRIANGLE,
    CELL_QUADRATIC_QUAD,
    CELL_QUADRATIC_TETRA,
    CELL_QUADRATIC_HEXAHEDRON,
    CELL_QUADRATIC_WEDGE,
    CELL_QUADRATIC_PYRAMID,
    CELL_BIQUADRATIC_QUAD,
    CELL_TRIQUADRATIC_HEXAHEDRON,
    CELL_POLYHEDRON = 42,
};
int cell_corners(uint8_t kind);   // -1 when it varies or is unknown
int cell_dimension(uint8_t kind); // -1 when unknown

typedef struct Array {
    Str name;
    size_t components;
    F64List values;
} Array;
typedef LIST(Array) ArrayList;
typedef struct Step {
    double time;
    ArrayList point_data, cell_data;
} Step;
typedef struct Polyhedron {
    uint32_t cell;
    U32Lists faces;
} Polyhedron;
typedef struct Dataset {
    P3List points;
    LIST(uint8_t) cell_types;
    LIST(size_t) cell_offsets; // cell i uses connectivity[offsets[i] .. offsets[i + 1]]
    U32List connectivity;
    LIST(Polyhedron) polyhedra; // sorted by cell
    LIST(Step) steps;           // never empty once validated
} Dataset;
size_t dataset_cells(const Dataset *d);
const uint32_t *dataset_cell(const Dataset *d, size_t i, size_t *count);
bool dataset_validate(Arena *a, const Dataset *d, Err *err);
const Array *dataset_point_array(const Dataset *d, size_t step, Str name); // null when absent
const Array *dataset_cell_array(const Dataset *d, size_t step, Str name);
void dataset_array_names(Arena *a, const Dataset *d, StrList *out);
bool dataset_concat_steps(Arena *a, Dataset *parts, size_t count, Dataset *out, Err *err);

// Readers. Each validates what it returns.
bool read_vtk_xml(Arena *a, Str path, Dataset *out, Err *err);    // .vtu, .vtp
bool read_vtk_legacy(Arena *a, Str path, Dataset *out, Err *err); // .vtk
bool read_pvd(Arena *a, Str path, Dataset *out, Err *err);
bool read_series(Arena *a, Str path, Dataset *out, Err *err);  // .vtu.series and the like
bool read_frd(Arena *a, Str path, Dataset *out, Err *err);     // CalculiX
bool read_dataset(Arena *a, Str path, Dataset *out, Err *err); // by extension

// ---- derived geometry -----------------------------------------------------------------------------------------------
typedef struct Surface {
    TriList triangles;
    U32List cells;
} Surface; // cells: the cell each triangle belongs to
void boundary_surface(Arena *a, const Dataset *d, Surface *out);
void line_strips(Arena *a, const Dataset *d, U32Lists *out);
void cell_to_point(Arena *a, const Dataset *d, const Array *in, Array *out);

typedef enum ComponentKind {
    COMP_AUTO,
    COMP_MAGNITUDE,
    COMP_INDEX,
    COMP_VON_MISES,
    COMP_MAX_PRINCIPAL,
    COMP_MIN_PRINCIPAL
} ComponentKind;
typedef struct Component {
    ComponentKind kind;
    size_t index;
} Component;
bool array_scalar(Arena *a, const Array *in, Component c, F64List *out, Err *err);
void principal_stresses(const double s[6], double *max, double *min);

typedef struct CutPlane {
    P3 origin, normal;
} CutPlane;
typedef LIST(CutPlane) CutPlaneList;
typedef struct CutPoint {
    uint32_t a, b;
    double t;
} CutPoint; // on the edge a-b, t of the way
typedef struct Section {
    P3List positions;
    LIST(CutPoint) interp;
    TriList triangles;
    size_t skipped_cells;
} Section;
void plane_section(Arena *a, const Dataset *d, CutPlane plane, Section *out);
typedef struct StreamOptions {
    P3List seeds;
    size_t max_steps;
    double step_fraction;
    bool both_directions;
} StreamOptions;
typedef struct Weight {
    uint32_t point;
    double w;
} Weight;
typedef LIST(Weight) WeightList;
typedef struct Streamline {
    P3List points;
    LIST(WeightList) weights;
} Streamline;
typedef LIST(Streamline) StreamlineList;
void streamlines(Arena *a, const Dataset *d, const P3List *velocity, const StreamOptions *o, StreamlineList *out);
void seeds_on_line(Arena *a, P3 from, P3 to, size_t n, P3List *out);

// ---- what the card draws --------------------------------------------------------------------------------------------
#define RESULT_FORMAT "physical-sim-result"
#define RESULT_VERSION 1
#define PAGE_NUMBERS 150000
typedef struct Box3 {
    P3 min, max;
} Box3;
typedef enum Role { ROLE_PART, ROLE_SECTION, ROLE_STREAMLINES, ROLE_LINES, ROLE_CONTEXT, ROLE_BODY } Role;
typedef struct FieldValues {
    Str key;
    F32Steps steps;
} FieldValues;
typedef struct Object {
    Str name;
    Role role;
    F32List positions;
    U32List triangles, strips;
    LIST(FieldValues) values; // sorted by key
    F32Steps displacement;
} Object;
typedef struct Range {
    double v[2];
} Range;
typedef struct FieldInfo {
    Str name, label, unit;
    Range range;
    LIST(Range) step_ranges;
} FieldInfo;
typedef enum ShapeKind { SHAPE_BOX, SHAPE_SPHERE, SHAPE_CAPSULE, SHAPE_CYLINDER, SHAPE_MESH } ShapeKind;
typedef struct BodyShape {
    ShapeKind kind;
    double size[3];
    double radius, length;
    size_t object;
} BodyShape;
typedef struct Body {
    Str name;
    BodyShape shape;
    F32List poses;
} Body; // x y z qw qx qy qz per step
typedef struct ParticleSet {
    Str name;
    double radius;
    F32Steps positions;
} ParticleSet;
typedef struct Plot {
    Str name, x_label, x_unit, y_label, y_unit;
    F64List x, y;
} Plot; // Rust's Series
typedef struct SimResult {
    Str format;
    uint32_t version;
    F64List times;
    Str time_unit;
    Box3 bbox;
    LIST(Object) objects;
    LIST(FieldInfo) fields;
    LIST(Body) bodies;
    LIST(ParticleSet) particles;
    LIST(Plot) series;
    StrList notes;
} SimResult;
void simres_init(Arena *a, SimResult *r); // empty, one step at time 0
void simres_bbox(SimResult *r);
void simres_ranges(Arena *a, SimResult *r);
size_t simres_numbers(const SimResult *r);
double simres_max_displacement(const SimResult *r);
void simres_write(JsonWriter *w, const SimResult *r); // what is stored as a blob
bool simres_read(Arena *a, Str json, SimResult *out, Err *err);
void simres_pages(Arena *a, const SimResult *r, StrList *out);       // compact JSON, one per page
bool simres_read_json(Arena *a, Str path, SimResult *out, Err *err); // the format agents write
bool simres_read_csv(Arena *a, Str path, SimResult *out, Err *err);
bool simres_read_stl(Arena *a, Str path, Object *out, Err *err);
extern const char SIMRES_GUIDE[]; // tells agents how to write the format

typedef struct FieldRequest {
    Str array;
    Component component;
    Str label, unit;
    double factor;
} FieldRequest; // label, unit optional
typedef struct StreamRequest {
    Str array;
    P3List seeds;
    size_t max_steps;
} StreamRequest;
typedef struct ContextModel {
    Str label, path;
} ContextModel;
#define DEFAULT_MAX_STEPS 60
typedef struct ConvertRequest {
    Str path;
    LIST(FieldRequest) fields; // empty: up to four, chosen automatically
    Str deform;                // optional: a vector array
    CutPlaneList sections;
    const StreamRequest *streamlines; // optional
    bool surface;
    LIST(ContextModel) context;
    size_t max_steps;
} ConvertRequest;
ConvertRequest convert_request(Str path); // the defaults
bool simres_convert(Arena *a, const ConvertRequest *r, SimResult *out, Err *err);
bool simres_from_dataset(Arena *a, const Dataset *d, const ConvertRequest *r, SimResult *out, Err *err);
void pick_steps(Arena *a, size_t total, size_t count, SizeList *out);
extern const char *const RESULT_EXTENSIONS[]; // ends with null
