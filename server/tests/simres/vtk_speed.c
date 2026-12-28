// How fast files of about 100 MB are read. Runs only with VTK_SPEED=1; meaningful in a release build.
#include "simres/simres.h"
#include "test.h"

#define HEAD "<VTKFile type=\"UnstructuredGrid\" byte_order=\"LittleEndian\" header_type=\"UInt64\"%s>"

typedef enum Encoding { ASCII, RAW, BASE64, ZLIB } Encoding;
static const char *const NAMES[] = {"ascii", "raw", "base64", "zlib"};

static void base64(Buf *out, const void *data, size_t len) {
    static const char abc[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    const uint8_t *p = data;
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = (uint32_t)p[i] << 16 | (i + 1 < len ? (uint32_t)p[i + 1] << 8 : 0) | (i + 2 < len ? p[i + 2] : 0);
        char q[4] = {abc[v >> 18], abc[v >> 12 & 63], i + 1 < len ? abc[v >> 6 & 63] : '=',
                     i + 2 < len ? abc[v & 63] : '='};
        buf_add(out, q, 4);
    }
}

typedef struct Writer {
    Encoding encoding;
    Buf xml, appended;
} Writer;

// `count` values: doubles, or 64-bit whole numbers.
static void data_array(Writer *w, const char *type, const char *name, int comps, const void *values, size_t count) {
    bool real = strcmp(type, "Float64") == 0;
    buf_fmt(&w->xml, "<DataArray type=\"%s\" Name=\"%s\" NumberOfComponents=\"%d\" ", type, name, comps);
    if (w->encoding == ASCII) {
        buf_str(&w->xml, S("format=\"ascii\">\n"));
        for (size_t i = 0; i < count; i++) {
            if (real)
                buf_fmt(&w->xml, "%.11e%c", ((const double *)values)[i], i % 6 == 5 ? '\n' : ' ');
            else
                buf_fmt(&w->xml, "%lld%c", (long long)((const int64_t *)values)[i], i % 6 == 5 ? '\n' : ' ');
        }
        buf_str(&w->xml, S("</DataArray>\n"));
        return;
    }
    buf_fmt(&w->xml, "format=\"appended\" offset=\"%zu\"/>\n", w->appended.len);
    uint64_t bytes = count * 8;
    if (w->encoding == RAW) {
        buf_add(&w->appended, &bytes, 8);
        buf_add(&w->appended, values, bytes);
    } else if (w->encoding == BASE64) {
        base64(&w->appended, &bytes, 8);
        base64(&w->appended, values, bytes);
    } else {
        enum { BLOCK = 1 << 15 };
        size_t blocks = (bytes + BLOCK - 1) / BLOCK;
        uint64_t *head = xmalloc((3 + blocks) * 8);
        head[0] = blocks, head[1] = BLOCK, head[2] = bytes % BLOCK;
        Buf packed = {};
        Arena *a = arena_new();
        for (size_t i = 0; i < blocks; i++) {
            arena_reset(a);
            Str block = {(const char *)values + i * BLOCK, MIN((size_t)BLOCK, bytes - i * BLOCK)};
            Str z = deflate_zlib(a, block);
            head[3 + i] = z.len;
            buf_str(&packed, z);
        }
        arena_free(a);
        buf_add(&w->appended, head, (3 + blocks) * 8);
        buf_add(&w->appended, packed.ptr, packed.len);
        buf_free(&packed);
        free(head);
    }
}

// A grid of n^3 hexahedra with a vector field.
static void generate(Str path, Encoding encoding, int n) {
    size_t side = (size_t)n + 1, points = side * side * side, cells = (size_t)n * n * n;
    double *xyz = xmalloc(points * 24), *u = xmalloc(points * 24);
    int64_t *conn = xmalloc(cells * 64), *offsets = xmalloc(cells * 8), *types = xmalloc(cells * 8);
    for (size_t i = 0; i < points; i++) {
        double p[3] = {(double)(i % side) / 7, (double)(i / side % side) / 7, (double)(i / side / side) / 7};
        for (int k = 0; k < 3; k++) xyz[i * 3 + k] = p[k], u[i * 3 + k] = p[k] * 1.234567e-3 + (double)i * 1e-9;
    }
    for (size_t c = 0; c < cells; c++) {
        size_t x = c % n, y = c / n % n, z = c / n / n, o = x + side * (y + side * z);
        size_t ids[8] = {o, o + 1, o + 1 + side, o + side};
        for (int k = 0; k < 4; k++) ids[4 + k] = ids[k] + side * side;
        for (int k = 0; k < 8; k++) conn[c * 8 + k] = (int64_t)ids[k];
        offsets[c] = (int64_t)(c + 1) * 8;
        types[c] = 12;
    }
    Writer w = {.encoding = encoding};
    buf_fmt(&w.xml, HEAD, encoding == ZLIB ? " compressor=\"vtkZLibDataCompressor\"" : "");
    buf_str(&w.xml, S("<UnstructuredGrid><Piece><Points>\n"));
    data_array(&w, "Float64", "Points", 3, xyz, points * 3);
    buf_str(&w.xml, S("</Points><Cells>\n"));
    data_array(&w, "Int64", "connectivity", 1, conn, cells * 8);
    data_array(&w, "Int64", "offsets", 1, offsets, cells);
    data_array(&w, "Int64", "types", 1, types, cells);
    buf_str(&w.xml, S("</Cells><PointData>\n"));
    data_array(&w, "Float64", "U", 3, u, points * 3);
    buf_str(&w.xml, S("</PointData></Piece></UnstructuredGrid>\n"));
    if (w.appended.len) {
        buf_fmt(&w.xml, "<AppendedData encoding=\"%s\">_", encoding == BASE64 ? "base64" : "raw");
        buf_add(&w.xml, w.appended.ptr, w.appended.len);
        buf_str(&w.xml, S("</AppendedData>"));
    }
    buf_str(&w.xml, S("</VTKFile>\n"));
    Arena *a = arena_new();
    Err err = {};
    if (!file_write(a, path, buf_view(&w.xml), 0600, &err)) die("write");
    arena_free(a);
    buf_free(&w.xml);
    buf_free(&w.appended);
    free(xyz), free(u), free(conn), free(offsets), free(types);
}

static void legacy(Str path, int count) {
    Buf b = {};
    buf_fmt(&b, "# vtk DataFile Version 3.0\nspeed\nASCII\nDATASET UNSTRUCTURED_GRID\nPOINTS %d double\n", count);
    for (int i = 0; i < count; i++) buf_fmt(&b, "%.11e %.11e %.11e\n", i * 0.1, i * 0.37, i * 1.1e-5);
    buf_str(&b, S("CELLS 0 0\nCELL_TYPES 0\n"));
    Arena *a = arena_new();
    Err err = {};
    if (!file_write(a, path, buf_view(&b), 0600, &err)) die("write");
    arena_free(a);
    buf_free(&b);
}

static void time_read(Str path, const char *what) {
    Arena *a = arena_new();
    Err err = {};
    uint64_t size = 0;
    file_size(path, &size);
    Dataset d = {};
    int64_t from = mono_ms();
    bool ok = read_dataset(a, path, &d, &err);
    int64_t ms = mono_ms() - from;
    CHECK(ok);
    printf("%-14s %6.1f MB  %5lld ms  %6.0f MB/s  %zu points\n", what, (double)size / 1e6, (long long)ms,
           (double)size / 1e3 / (double)MAX(ms, 1), d.points.len);
    arena_free(a);
}

TEST(speed) {
    if (!env_get("VTK_SPEED").ptr) return;
    Arena *a = arena_new();
    Str dir = temp_dir(a, "vtk-speed");
    for (Encoding e = ASCII; e <= ZLIB; e++) {
        Str path = path_join(a, dir, str_fmt(a, "%s.vtu", NAMES[e]));
        // Sized so that each file is near 100 MB (the zlib one before it is compressed).
        generate(path, e, e == ASCII ? 82 : e == BASE64 ? 85 : 94);
        time_read(path, NAMES[e]);
    }
    Str path = path_join(a, dir, S("legacy.vtk"));
    legacy(path, 1850000);
    time_read(path, "legacy ascii");
    Err err = {};
    remove_tree(a, dir, &err);
    arena_free(a);
}

TEST_MAIN
