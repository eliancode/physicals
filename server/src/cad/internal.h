// physical-cad from the inside: who offers what to whom. One short run of one command; memory comes from one arena and
// is never freed. The command line and the answers are described in tests/golden/cad/README.md.
#pragma once
#include "base/base.h"
#include "base/json.h"
#include "cad/occ.h"

constexpr double CAD_BED_MM = 256;
constexpr double CAD_STL_TOLERANCE_MM = 0.01; // relative to each edge
constexpr double CAD_STL_ANGLE_RAD = 0.1;

extern Arena *cad_arena; // main.c makes it before anything else

typedef LIST(Occ) OccList;

// ---- lib.c, plans.c: cad.h ------------------------------------------------------------------------------------------
typedef enum CadNodeKind { CAD_PLAIN, CAD_GROUP, CAD_EVERY, CAD_PARTS } CadNodeKind; // the last two: every(), parts()
typedef struct CadNode {
    CadNodeKind kind;
    Occ occ;              // CAD_PLAIN, with its place; null for an empty shape
    Mat place;            // CAD_GROUP
    Str name, color;      // STR_NONE when not given
    LIST(Shape) children; // CAD_GROUP, CAD_PARTS
    CadAt at;             // the line that made it
} CadNode;
const CadNode *cad_node(Shape s); // Shape{0} is an empty CAD_PLAIN
Shape cad_put(CadNode node);
// Ends the build with this message and the line. cad_failed is set by build.c and does not return.
[[noreturn]] void cad_fail(CadAt at, const char *format, ...) __attribute__((format(printf, 2, 3)));
extern void (*cad_failed)(CadAt at, Str message);
// Called on entry of every function of cad.h, so a crash inside the kernel can name the call. build.c sets it.
extern void (*cad_entered)(CadAt at, const char *function);
extern const char *cad_folder; // of the source file, for load()

// What motion(), step() and the others recorded, unchecked; assembly.c checks it against the design.
typedef enum CadMoveKind { CAD_TURNS, CAD_SLIDES, CAD_FOLLOWS } CadMoveKind;
typedef struct CadMove {
    CadMoveKind kind;
    Shape part;
    double degrees;
    V at, axis; // turns; `at` also holds the way of slides
    LIST(Place) places;
    bool has_during;
    double start, end;
    CadAt line;
} CadMove;
typedef struct CadMotion {
    Str name;
    LIST(CadMove) moves;
    CadAt line;
} CadMotion;
typedef struct CadStep {
    Str text;
    Shape part;
    bool has_from;
    V from;
    CadAt line;
} CadStep;
typedef struct CadBuy {
    Str name, note;
    int count;
    CadAt line;
} CadBuy;
typedef struct CadTool {
    Str name;
    CadAt line;
} CadTool;
typedef struct CadPrintAs {
    Str name;
    V turn;
    CadAt line;
} CadPrintAs;
typedef struct CadPlans {
    LIST(CadMotion) motions;
    LIST(CadStep) steps;
    LIST(CadBuy) buy;
    LIST(CadTool) tools;
    LIST(CadPrintAs) print_as;
} CadPlans;
const CadPlans *cad_plans(void);

// ---- mat.c: small geometry, with the numbers as the answers show them
// -------------------------------------------------
Mat mat_identity(void);
Mat mat_mul(Mat a, Mat b); // b first, then a
Mat mat_move(V by);
Mat mat_turn(V at, V axis, double degrees);
Mat mat_place(Place p);
Mat mat_inverse(Mat m); // rigid
V mat_point(Mat m, V p);
V mat_direction(Mat m, V d);
V v_add(V a, V b);
V v_sub(V a, V b);
V v_scale(V a, double k);
double v_dot(V a, V b);
V v_cross(V a, V b);
double v_length(V a);
V v_unit(V a);
double round_to(double x, int digits);        // as Python's round(); never -0
Str num_text(Arena *a, double x, int digits); // `_num`
Json point_json(Arena *a, V p, int digits);   // `_point`
Str at_text(Arena *a, V p);                   // `_at`
Str axis_name(Arena *a, V axis);              // `_axis_name`

// ---- features.c: holes, cylinders and rounded corners
// -----------------------------------------------------------------
typedef struct Round {
    bool concave, full;
    double d_lo, d_hi, sweep, lo, hi; // the diameter at each end; `lo`, `hi`: where along the line
    V origin, axis;                   // of the line, in the one form all rounds on it share
} Round;
typedef struct Feature {
    char id[16]; // "H1", "C1"
    LIST(Round) steps;
    bool opens_lo, opens_hi, core;
} Feature;
typedef struct Corner {
    Str name;
    int count;
} Corner; // "inside R3"
typedef struct Features {
    LIST(Feature) found;
    LIST(Corner) corners;
} Features;
bool features_of(Arena *a, Occ s, Features *out, Err *err);
Str feature_shape_text(Arena *a, const Feature *f);
Str feature_place_text(Arena *a, const Feature *f);
Json feature_lines(Arena *a, const Features *found, char letter, int limit);
Json corners_json(Arena *a, const Features *found);

// ---- measure.c, inspect.c, compare.c
// ----------------------------------------------------------------------------------
typedef struct Wall {
    double mm;
    V middle;
    V normal;
} Wall;
typedef LIST(Wall) WallList;
bool thin_walls(Arena *a, Occ s, double limit, WallList *out, Err *err); // thinnest first
bool wall_too_thin(const Wall *w);
// Volume and place of each separate solid, largest first (`_pieces`). Returns the total.
double pieces_of(Arena *a, const Occ *shapes, int count, int limit, Json *out);
bool stl_write(Occ s, Str path, Err *err); // binary, with the tolerances above
// The numbers of a finished part and its STL (`measure`), and what they cannot show (`_describe`).
bool measure_json(Arena *a, Occ s, Str stl, Str name, Str step, Json *out, Err *err);
bool describe_json(Arena *a, Occ s, Json *report, Err *err);
bool inspect_json(Arena *a, Str file, const StrList *against, Json *out, Err *err); // all but `change`
bool compare_json(Arena *a, Occ was, Occ now, Json *out, Err *err);
bool fit_json(Arena *a, Occ part, Occ other, Json *out, Err *err);

// ---- look.c, font.c: pictures
// -----------------------------------------------------------------------------------------
typedef struct CadZoom {
    bool has;
    V at;
    double size;
} CadZoom;
bool views_parse(Arena *a, Str json, StrList *out, Err *err);
bool zoom_parse(Arena *a, Str json, CadZoom *out, Err *err);
// The views side by side in one PNG: {"mime_type": "image/png", "data": base64}.
bool picture_json(Arena *a, Occ part, const StrList *views, const Occ *others, int other_count, CadZoom zoom, Json *out,
                  Err *err);

// ---- assembly.c, design.c, clashes.c: designs of several parts
// ----------------------------------------------------------
typedef struct CadKind {
    Str name;
    Occ shape;
    Str color;
    int count;
} CadKind; // the shape in its own coordinates
// `node` is the plain shape; `within` the groups it stands in, outermost first, so a plan can name a group.
typedef struct CadInstance {
    Shape node;
    int kind;
    Mat place;
    LIST(int) within;
} CadInstance;
typedef struct Assembly {
    bool several;
    Occ whole; // everything where it stands
    LIST(CadKind) kinds;
    LIST(CadInstance) instances;
} Assembly;
typedef struct CheckedPlans {
    Json moves, steps, buy, tools; // as the design card's file has them
    StrList warnings;
} CheckedPlans;
bool assembly_of(Arena *a, Shape result, Str name, Assembly *out, Err *err);
bool plans_check(Arena *a, const CadPlans *plans, const Assembly *of, CheckedPlans *out, Err *err);
// The STL, the plate and the numbers of each different part (`_export_parts`, `_export_plate`, `_measure_assembly`).
bool assembly_export(Arena *a, const Assembly *of, const CadPlans *plans, const CheckedPlans *checked, Str name,
                     Str step, Str staging, Json *report, Err *err);
bool assembly_write_step(Arena *a, Shape result, Str path, Err *err);
Json named_sizes(Arena *a, Str source_text); // `constexpr double WALL = 3; // note` at the top level
bool design_write(Arena *a, const Assembly *of, const CheckedPlans *plans, Json sizes, const Json *report, Str path,
                  Err *err);
// Clashes are looked for in a process of their own, which reads this folder.
bool clashes_prepare(Arena *a, const Assembly *of, const CheckedPlans *plans, Str folder, Err *err);
bool clashes_json(Arena *a, Str folder, Json *out, Err *err); // the command `clashes`
StrList clash_lines(Arena *a, const Json *found, const Assembly *of, const CheckedPlans *plans);
// A place as x, y, z and the quaternion w, x, y, z, each to 6 digits, as gp_Trsf gives them.
void pose_of(Mat m, double out[7]);
StrList assembly_labels(Arena *a, const Assembly *of); // the different names of the kinds, in order
Str repr_text(Arena *a, Str s);                        // quoted as Python's repr(), for messages
// "part.c:12: ..." for a mistake at this place of the source; returns false.
bool plan_fail(Arena *a, Err *err, CadAt at, const char *format, ...) __attribute__((format(printf, 4, 5)));
// The corner of each box of these (x, y) sizes on one bed, in rows, the deepest first; false when they do not fit.
bool plate_lay_out(Arena *a, const double (*sizes)[2], int count, double (*corners)[2]);
