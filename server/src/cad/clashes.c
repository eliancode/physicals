// Do the parts get in each other's way, where they stand and over each move? A boolean can hang inside the kernel, so
// the search runs in a process of its own: clashes_prepare writes its folder, clashes_json is that process.
#include "base/os.h"
#include "cad/internal.h"
#include <math.h>

constexpr double CLASH_MM3 = 0.5;
constexpr int64_t CLASH_BUDGET_MS = 25000;
// Unevenly spread, so that a turning gear is not caught with its teeth in the same place each time.
static const double CLASH_AT[] = {0.14, 0.217, 0.419, 0.496, 0.574, 0.776, 0.853, 1.0};
enum { MAX_KINDS = 300, MAX_INSTANCES = 300, MAX_MOVES = 8, MAX_MOTIONS = 2000, MAX_FRAMES = 200, MAX_LINES = 12 };
enum { MAX_JOB_BYTES = 16 * 1024 * 1024 };

// The matrix of a pose: x, y, z and the quaternion w, x, y, z.
static Mat pose_matrix(const double pose[7]) {
    double w = pose[3], i = pose[4], j = pose[5], k = pose[6];
    return (Mat){{{1 - 2 * (j * j + k * k), 2 * (i * j - k * w), 2 * (i * k + j * w), pose[0]},
                  {2 * (i * j + k * w), 1 - 2 * (i * i + k * k), 2 * (j * k - i * w), pose[1]},
                  {2 * (i * k - j * w), 2 * (j * k + i * w), 1 - 2 * (i * i + j * j), pose[2]}}};
}

// ---- writing the folder ---------------------------------------------------------------------------------------------

bool clashes_prepare(Arena *a, const Assembly *of, const CheckedPlans *plans, Str folder, Err *err) {
    if (!make_dirs(a, folder, 0755, err)) return false;
    for (size_t i = 0; i < of->kinds.len; i++) {
        Str path = path_join(a, folder, str_fmt(a, "%zu.brep", i));
        if (!occ_write_brep(of->kinds.items[i].shape, path.ptr)) return fail(a, err, 0, "%s", occ_error());
    }
    Json instances = json_arr();
    list_for(CadInstance, one, &of->instances) {
        double pose[7];
        pose_of(one->place, pose);
        Mat place = pose_matrix(pose);
        Json rows = json_arr();
        for (int r = 0; r < 4; r++) {
            Json row = json_arr();
            for (int c = 0; c < 4; c++) json_push(a, &row, json_from_f64(r < 3 ? place.m[r][c] : c == 3));
            json_push(a, &rows, row);
        }
        Json entry = json_arr();
        json_push(a, &entry, json_from_i64(one->kind));
        json_push(a, &entry, rows);
        json_push(a, &instances, entry);
    }
    Json job = json_obj();
    json_set(a, &job, "kinds", json_from_u64(of->kinds.len));
    json_set(a, &job, "instances", instances);
    json_set(a, &job, "moves", plans->moves.type == J_ARR ? plans->moves : json_arr());
    return file_write(a, path_join(a, folder, S("job.json")), json_text(a, &job), 0644, err);
}

// ---- reading it -----------------------------------------------------------------------------------------------------

typedef struct Motion {
    bool *has; // per instance
    double start, end;
    size_t frames;
    double (*frame)[7];
    bool turns, slides;
    double turn;
    V at, axis, slide;
} Motion;

typedef struct Move {
    LIST(Motion) motions;
    bool *moving; // per instance
} Move;

typedef struct Job {
    Arena *arena;
    Occ *kinds;
    size_t kind_count;
    int *kind_of;
    Mat *places;
    size_t count; // of instances
    Move moves[MAX_MOVES];
    size_t move_count;
} Job;

static bool numbers_of(const Json *array, double *out, size_t count) {
    if (json_len(array) != count || !json_is(array, J_ARR)) return false;
    for (size_t i = 0; i < count; i++) {
        if (!json_f64(json_at(array, i), &out[i]) || !isfinite(out[i])) return false;
    }
    return true;
}

static bool vector_of(const Json *array, V *out) {
    double v[3];
    if (!numbers_of(array, v, 3)) return false;
    *out = (V){v[0], v[1], v[2]};
    return true;
}

static bool motion_of(Job *job, const Json *from, Motion *out, bool *moving) {
    Arena *a = job->arena;
    out->has = NEW_N(a, bool, job->count);
    const Json *instances = json_get(from, "instances"), *frames = json_get(from, "frames");
    if (!json_is(instances, J_ARR)) return false;
    for (size_t i = 0; i < instances->arr.len; i++) {
        int64_t one;
        if (!json_i64(&instances->arr.items[i], &one) || one < 0 || (uint64_t)one >= job->count) return false;
        out->has[one] = moving[one] = true;
    }
    double during[2];
    if (!numbers_of(json_get(from, "during"), during, 2) || !(during[0] < during[1])) return false;
    out->start = during[0], out->end = during[1];
    if (frames) {
        out->frames = json_len(frames);
        if (!json_is(frames, J_ARR) || out->frames < 2 || out->frames > MAX_FRAMES) return false;
        out->frame = arena_array(a, out->frames, sizeof *out->frame);
        for (size_t i = 0; i < out->frames; i++) {
            if (!numbers_of(json_at(frames, i), out->frame[i], 7)) return false;
        }
        return true;
    }
    const Json *turn = json_get(from, "turn"), *slide = json_get(from, "slide");
    out->turns = turn != nullptr;
    out->slides = slide != nullptr;
    if (out->turns && !(json_f64(turn, &out->turn) && vector_of(json_get(from, "at"), &out->at) &&
                        vector_of(json_get(from, "axis"), &out->axis)))
        return false;
    return !out->slides || vector_of(slide, &out->slide);
}

static bool instance_of(Job *job, const Json *from, size_t i) {
    int64_t kind;
    const Json *rows = json_at(from, 1);
    if (json_len(from) != 2 || !json_i64(json_at(from, 0), &kind) || kind < 0 || (uint64_t)kind >= job->kind_count ||
        json_len(rows) != 4)
        return false;
    job->kind_of[i] = (int)kind;
    for (int r = 0; r < 3; r++) {
        if (!numbers_of(json_at(rows, (size_t)r), job->places[i].m[r], 4)) return false;
    }
    return true;
}

static bool read_job(Arena *a, Str folder, Job *job, Err *err) {
    Str path = path_join(a, folder, S("job.json")), text;
    if (!file_read(a, path, MAX_JOB_BYTES, &text, err)) return false;
    Json root;
    if (!json_parse(a, text, &root, err)) return false;
    *job = (Job){.arena = a};
    int64_t kinds = 0;
    const Json *instances = json_get(&root, "instances"), *moves = json_get(&root, "moves");
    bool good = json_i64(json_get(&root, "kinds"), &kinds) && kinds >= 0 && kinds <= MAX_KINDS &&
                json_is(instances, J_ARR) && instances->arr.len <= MAX_INSTANCES && json_is(moves, J_ARR) &&
                moves->arr.len <= MAX_MOVES;
    if (good) {
        job->kind_count = (size_t)kinds;
        job->count = instances->arr.len;
        job->kinds = NEW_N(a, Occ, job->kind_count);
        job->kind_of = NEW_N(a, int, job->count);
        job->places = NEW_N(a, Mat, job->count);
        job->move_count = moves->arr.len;
    }
    for (size_t i = 0; good && i < job->count; i++) good = instance_of(job, json_at(instances, i), i);
    size_t motions = 0;
    for (size_t i = 0; good && i < job->move_count; i++) {
        Move *move = &job->moves[i];
        move->moving = NEW_N(a, bool, job->count);
        const Json *parts = json_get(json_at(moves, i), "parts");
        good = json_is(parts, J_ARR) && (motions += json_len(parts)) <= MAX_MOTIONS;
        for (size_t k = 0; good && k < json_len(parts); k++) {
            Motion motion = {};
            good = motion_of(job, json_at(parts, k), &motion, move->moving);
            if (good) list_push(a, &move->motions, motion);
        }
    }
    if (!good) return fail(a, err, 0, "%.*s is not a list of parts and moves", STR_ARG(path));
    for (size_t i = 0; i < job->kind_count; i++) {
        Str file = path_join(a, folder, str_fmt(a, "%zu.brep", i));
        job->kinds[i] = occ_read_brep(file.ptr);
        if (!job->kinds[i]) return fail(a, err, 0, "cannot read %.*s: %s", STR_ARG(file), occ_error());
    }
    return true;
}

// ---- where a move has the parts -------------------------------------------------------------------------------------

// Where a motion has brought its parts at `t` (0 to 1) of the move, in the design's coordinates.
static Mat motion_at(const Motion *motion, double t) {
    t = fmin(1, fmax(0, (t - motion->start) / (motion->end - motion->start)));
    if (motion->frames) {
        int i = MIN((int)(t * (double)(motion->frames - 1)), (int)motion->frames - 2);
        double f = t * (double)(motion->frames - 1) - i;
        double first[7], second[7], mixed[7];
        memcpy(first, motion->frame[i], sizeof first);
        memcpy(second, motion->frame[i + 1], sizeof second);
        double dot = 0, length = 0;
        for (int k = 3; k < 7; k++) dot += first[k] * second[k];
        for (int k = 3; dot < 0 && k < 7; k++) second[k] = -second[k];
        for (int k = 0; k < 7; k++) mixed[k] = first[k] + (second[k] - first[k]) * f;
        for (int k = 3; k < 7; k++) length += mixed[k] * mixed[k];
        for (int k = 3; length > 0 && k < 7; k++) mixed[k] /= sqrt(length);
        return pose_matrix(mixed);
    }
    Mat out = mat_identity();
    if (motion->turns) {
        double half = motion->turn * t * (M_PI / 180) / 2, s = sin(half);
        out = pose_matrix((double[7]){0, 0, 0, cos(half), s * motion->axis.x, s * motion->axis.y, s * motion->axis.z});
        V turned = mat_direction(out, motion->at);
        out.m[0][3] = motion->at.x - turned.x;
        out.m[1][3] = motion->at.y - turned.y;
        out.m[2][3] = motion->at.z - turned.z;
    }
    if (motion->slides) {
        out.m[0][3] += t * motion->slide.x;
        out.m[1][3] += t * motion->slide.y;
        out.m[2][3] += t * motion->slide.z;
    }
    return out;
}

// What takes an instance from its place to where the move has it at `t`. Motions of the same part apply in the order
// they are listed, each in the coordinates of the design at rest: elbow first, then shoulder.
static Mat moved(const Move *move, size_t instance, double t) {
    Mat out = mat_identity();
    list_for(Motion, motion, &move->motions) {
        if (motion->has[instance]) out = mat_mul(motion_at(motion, t), out);
    }
    return out;
}

static bool same_place(Mat a, Mat b) {
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 4; j++) {
            if (!(fabs(a.m[i][j] - b.m[i][j]) <= 1e-6 + 1e-5 * fabs(b.m[i][j]))) return false;
        }
    }
    return true;
}

// ---- the search -----------------------------------------------------------------------------------------------------

typedef struct Search {
    const Job *job;
    Bounds *boxes; // of each kind
    int64_t deadline;
    size_t unchecked;
    Err *err;
} Search;

typedef struct Overlap {
    double mm3;
    V middle;
} Overlap;

static void box_at(const Bounds *box, Mat at, double lo[3], double hi[3]) {
    for (int k = 0; k < 3; k++) lo[k] = INFINITY, hi[k] = -INFINITY;
    for (int i = 0; i < 8; i++) {
        V corner = {i & 1 ? box->max.x : box->min.x, i & 2 ? box->max.y : box->min.y, i & 4 ? box->max.z : box->min.z};
        V p = mat_point(at, corner);
        const double v[3] = {p.x, p.y, p.z};
        for (int k = 0; k < 3; k++) lo[k] = fmin(lo[k], v[k]), hi[k] = fmax(hi[k], v[k]);
    }
}

// Shared volume of instances a and b, and its middle. `*checked` is false when there was no time for it.
static bool overlap(Search *s, size_t a, size_t b, const Mat *at, Overlap *out, bool *checked) {
    const Job *job = s->job;
    *out = (Overlap){};
    *checked = true;
    double lo_a[3], hi_a[3], lo_b[3], hi_b[3];
    box_at(&s->boxes[job->kind_of[a]], at[a], lo_a, hi_a);
    box_at(&s->boxes[job->kind_of[b]], at[b], lo_b, hi_b);
    for (int k = 0; k < 3; k++) {
        if (fmin(hi_a[k], hi_b[k]) - fmax(lo_a[k], lo_b[k]) <= 1e-4) return true;
    }
    if (mono_ms() > s->deadline) {
        s->unchecked++;
        *checked = false;
        return true;
    }
    // In a's own coordinates, so only one of the two moves.
    Mat between = mat_mul(mat_inverse(at[a]), at[b]);
    Occ shared = occ_common(job->kinds[job->kind_of[a]], occ_moved(job->kinds[job->kind_of[b]], between));
    if (!shared) return fail(job->arena, s->err, 0, "%s", occ_error());
    Json pieces;
    double volume = pieces_of(job->arena, &shared, 1, 1, &pieces);
    const Json *first = json_at(&pieces, 0);
    double lo[3], hi[3];
    if (!numbers_of(json_get(first, "min"), lo, 3) || !numbers_of(json_get(first, "max"), hi, 3)) return true;
    out->mm3 = volume;
    out->middle = mat_point(at[a], (V){(lo[0] + hi[0]) / 2, (lo[1] + hi[1]) / 2, (lo[2] + hi[2]) / 2});
    return true;
}

static Json pair_json(Arena *a, size_t first, size_t second) {
    Json out = json_arr();
    json_push(a, &out, json_from_u64(first));
    json_push(a, &out, json_from_u64(second));
    return out;
}

typedef struct Worst {
    size_t a, b;
    double mm3, from;
    V at;
} Worst;

static bool search_move(Search *s, size_t number, const double *rest, Json *out) {
    const Job *job = s->job;
    Arena *a = job->arena;
    const Move *move = &job->moves[number];
    size_t n = job->count;
    LIST(Worst) worst = {};
    Mat *shift = NEW_N(a, Mat, n), *at = NEW_N(a, Mat, n);
    for (size_t step = 0; step < COUNT_OF(CLASH_AT); step++) {
        double t = CLASH_AT[step];
        for (size_t i = 0; i < n; i++) {
            shift[i] = moved(move, i, t);
            at[i] = mat_mul(shift[i], job->places[i]);
        }
        for (size_t i = 0; i < n; i++) {
            for (size_t k = i + 1; k < n; k++) {
                if (!(move->moving[i] || move->moving[k]) || same_place(shift[i], shift[k])) continue;
                Overlap found;
                bool checked;
                if (!overlap(s, i, k, at, &found, &checked)) return false;
                if (!checked || found.mm3 - rest[i * n + k] <= CLASH_MM3) continue;
                size_t w = 0;
                while (w < worst.len && !(worst.items[w].a == i && worst.items[w].b == k)) w++;
                if (w == worst.len) list_push(a, &worst, (Worst){.a = i, .b = k, .from = round_to(t, 3)});
                if (found.mm3 > worst.items[w].mm3) {
                    worst.items[w].mm3 = round_to(found.mm3, 1);
                    worst.items[w].at = found.middle;
                }
            }
        }
    }
    list_for(Worst, one, &worst) {
        Json entry = json_obj();
        json_set(a, &entry, "move", json_from_u64(number));
        json_set(a, &entry, "parts", pair_json(a, one->a, one->b));
        json_set(a, &entry, "mm3", json_from_f64(one->mm3));
        json_set(a, &entry, "from", json_from_f64(one->from));
        json_set(a, &entry, "at", point_json(a, one->at, 2));
        json_push(a, out, entry);
    }
    return true;
}

bool clashes_json(Arena *a, Str folder, Json *out, Err *err) {
    Job job;
    if (!read_job(a, folder, &job, err)) return false;
    Search s = {.job = &job, .boxes = NEW_N(a, Bounds, job.kind_count), .err = err};
    for (size_t i = 0; i < job.kind_count; i++) {
        if (!occ_bounds(job.kinds[i], &s.boxes[i])) return fail(a, err, 0, "%s", occ_error());
    }
    s.deadline = mono_ms() + CLASH_BUDGET_MS;

    size_t n = job.count;
    double *rest = NEW_N(a, double, n *n);
    Json at_rest = json_arr(), in_moves = json_arr();
    for (size_t i = 0; i < n; i++) {
        for (size_t k = i + 1; k < n; k++) {
            Overlap found;
            bool checked;
            if (!overlap(&s, i, k, job.places, &found, &checked)) return false;
            if (!checked) continue;
            rest[i * n + k] = found.mm3;
            if (found.mm3 <= CLASH_MM3) continue;
            Json entry = json_obj();
            json_set(a, &entry, "parts", pair_json(a, i, k));
            json_set(a, &entry, "mm3", json_from_f64(round_to(found.mm3, 1)));
            json_set(a, &entry, "at", point_json(a, found.middle, 2));
            json_push(a, &at_rest, entry);
        }
    }
    for (size_t number = 0; number < job.move_count; number++) {
        if (!search_move(&s, number, rest, &in_moves)) return false;
    }
    *out = json_obj();
    json_set(a, out, "ok", json_from_bool(true));
    json_set(a, out, "at_rest", at_rest);
    json_set(a, out, "moves", in_moves);
    if (s.unchecked) json_set(a, out, "unchecked", json_from_u64(s.unchecked));
    return true;
}

// ---- in words -------------------------------------------------------------------------------------------------------

static Str name_of(const Assembly *of, const Json *index) {
    int64_t i = -1;
    if (!json_i64(index, &i) || i < 0 || (uint64_t)i >= of->instances.len) return S("?");
    return of->kinds.items[of->instances.items[i].kind].name;
}

static Str clash_text(Arena *a, const Json *clash, const Assembly *of) {
    const Json *pair = json_get(clash, "parts");
    Str first = name_of(of, json_at(pair, 0)), second = name_of(of, json_at(pair, 1));
    return str_fmt(a, "%.*s and %.*s", STR_ARG(first), STR_ARG(second));
}

static Str volume_at(Arena *a, const Json *clash) {
    double mm3 = 0, at[3] = {};
    json_f64(json_get(clash, "mm3"), &mm3);
    numbers_of(json_get(clash, "at"), at, 3);
    Str volume = num_text(a, mm3, 1), where = at_text(a, (V){at[0], at[1], at[2]});
    return str_fmt(a, "%.*s mm3 at %.*s", STR_ARG(volume), STR_ARG(where));
}

StrList clash_lines(Arena *a, const Json *found, const Assembly *of, const CheckedPlans *plans) {
    StrList lines = {};
    const Json *at_rest = json_get(found, "at_rest"), *moves = json_get(found, "moves");
    for (size_t i = 0; i < json_len(at_rest); i++) {
        const Json *clash = json_at(at_rest, i);
        Str names = clash_text(a, clash, of), volume = volume_at(a, clash);
        list_push(a, &lines, str_fmt(a, "%.*s overlap: %.*s", STR_ARG(names), STR_ARG(volume)));
    }
    for (size_t i = 0; i < json_len(moves); i++) {
        const Json *clash = json_at(moves, i);
        int64_t number = -1;
        json_i64(json_get(clash, "move"), &number);
        Str move = json_str(json_get(json_at(&plans->moves, number < 0 ? SIZE_MAX : (size_t)number), "name"));
        if (!str_is_some(move)) move = S("?");
        double from = 0;
        json_f64(json_get(clash, "from"), &from);
        Str names = clash_text(a, clash, of), volume = volume_at(a, clash);
        list_push(a, &lines,
                  str_fmt(a, "%.*s: %.*s collide from %.0f%% of the move, up to %.*s", STR_ARG(move), STR_ARG(names),
                          nearbyint(100 * from), STR_ARG(volume)));
    }
    if (lines.len > MAX_LINES) {
        size_t more = lines.len - MAX_LINES;
        lines.len = MAX_LINES;
        list_push(a, &lines, str_fmt(a, "and %zu more", more));
    }
    return lines;
}
