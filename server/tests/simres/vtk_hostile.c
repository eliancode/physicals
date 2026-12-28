// Damaged, cut and lying files of every encoding must be refused or read into a valid dataset, never more.
#include "simres/simres.h"
#include "test.h"

static const char *const SEEDS[] = {
    "vtk_xml/tetra_ascii/in.vtu",
    "vtk_xml/tetra_inline_u32_sep/in.vtu",
    "vtk_xml/tetra_inline_u64_one/in.vtu",
    "vtk_xml/tetra_inline_zlib_sep/in.vtu",
    "vtk_xml/tetra_b64_u64_one/in.vtu",
    "vtk_xml/tetra_b64_zlib_be_u64_one/in.vtu",
    "vtk_xml/tetra_raw_be_u32/in.vtu",
    "vtk_xml/tetra_raw_zlib_u64/in.vtu",
    "vtk_xml/two_pieces_appended_zlib/in.vtu",
    "vtk_xml/polyhedron_ascii/in.vtu",
    "vtk_xml/polyhedron_raw/in.vtu",
    "vtk_xml/vtp_all_sections/in.vtp",
    "vtk_legacy/all_attributes/in.vtk",
    "vtk_legacy/binary/in.vtk",
    "vtk_legacy/binary_types/in.vtk",
    "vtk_legacy/polydata_all_sections/in.vtk",
    "vtk_legacy/ascii_offsets_metadata/in.vtk",
};

static uint64_t state = 0x9E3779B97F4A7C15;
static size_t random_below(size_t n) {
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return n ? state % n : 0;
}

static void try_file(Str path, Str data) {
    Arena *a = arena_new();
    Err err = {};
    REQUIRE(file_write(a, path, data, 0600, &err));
    Dataset d = {};
    test_checks++;
    if (read_dataset(a, path, &d, &err)) {
        CHECK(dataset_validate(a, &d, &err));
    } else {
        CHECK(err.msg.len > 0);
    }
    arena_free(a);
}

TEST(cut_and_mutated) {
    Arena *a = arena_new();
    Str dir = temp_dir(a, "vtk-hostile");
    for (size_t s = 0; s < COUNT_OF(SEEDS); s++) {
        test_context = SEEDS[s];
        Str seed = golden_read(a, str_c(a, str_fmt(a, "sim-results/cases/%s", SEEDS[s])));
        Str path = path_join(a, dir, str_fmt(a, "in.%.*s", STR_ARG(path_ext(str_from(SEEDS[s])))));
        size_t step = seed.len / 250 + 1;
        for (size_t len = 0; len < seed.len; len += step) try_file(path, str_sub(seed, 0, len));
        char *copy = arena_alloc(a, seed.len + 1);
        for (int round = 0; round < 600; round++) {
            memcpy(copy, seed.ptr, seed.len);
            size_t changes = 1 + random_below(4);
            for (size_t c = 0; c < changes; c++) {
                static const char likely[] = "0123456789 -+.e<>/=\"'&;_A\n\xff\x7f\x80";
                size_t at = random_below(seed.len);
                if (random_below(3) == 0)
                    copy[at] = (char)random_below(256);
                else if (random_below(2))
                    copy[at] = likely[random_below(sizeof(likely))];
                else
                    for (size_t i = at; i < MIN(at + 8, seed.len); i++) copy[i] = random_below(2) ? '\xff' : '9';
            }
            try_file(path, (Str){copy, seed.len});
        }
    }
    Err err = {};
    remove_tree(a, dir, &err);
    arena_free(a);
}

static Str refusal(Arena *a, Str dir, const char *name, Str data) {
    Str path = path_join(a, dir, str_from(name));
    Err err = {};
    if (!file_write(a, path, data, 0600, &err)) die("write");
    Dataset d = {};
    return read_dataset(a, path, &d, &err) ? S("read") : err.msg;
}

TEST(limits) {
    Arena *a = arena_new();
    Str dir = temp_dir(a, "vtk-limits");
    Buf deep = {};
    buf_str(&deep, S("<VTKFile type=\"Collection\">"));
    for (int i = 0; i < 200000; i++) buf_str(&deep, S("<a>"));
    CHECK(str_has(refusal(a, dir, "deep.pvd", buf_view(&deep)), S("nested too deeply")));
    CHECK(str_has(refusal(a, dir, "deep.vtu", buf_view(&deep)), S("nested too deeply")));
    buf_free(&deep);

    // A block that unpacks to a megabyte while its header says 24 bytes.
    Str zeros = {arena_alloc(a, 1 << 20), 1 << 20};
    Str packed = deflate_zlib(a, zeros);
    uint32_t head[4] = {1, 24, 0, (uint32_t)packed.len};
    Buf file = {};
    buf_str(&file, S("<VTKFile type=\"UnstructuredGrid\" compressor=\"vtkZLibDataCompressor\"><UnstructuredGrid><Piece>"
                     "<Points><DataArray type=\"Float64\" Name=\"p\" NumberOfComponents=\"3\" format=\"appended\" "
                     "offset=\"0\"/></Points></Piece></UnstructuredGrid><AppendedData encoding=\"raw\">_"));
    buf_add(&file, head, sizeof(head));
    buf_str(&file, packed);
    CHECK(str_has(refusal(a, dir, "bomb.vtu", buf_view(&file)), S("block 1 decompresses to 25 bytes, need 24")));
    buf_free(&file);

    CHECK(str_has(refusal(a, dir, "count.vtk",
                          S("# vtk DataFile Version 3.0\nt\nASCII\nDATASET UNSTRUCTURED_GRID\n"
                            "POINTS 6148914691236517205 float\n1 2 3\n")),
                  S("the values end early")));
    CHECK(str_has(refusal(a, dir, "count2.vtk",
                          S("# vtk DataFile Version 3.0\nt\nBINARY\nDATASET UNSTRUCTURED_GRID\n"
                            "POINTS 2305843009213693952 double\nxx")),
                  S("too many values")));
    Err err = {};
    remove_tree(a, dir, &err);
    arena_free(a);
}

TEST_MAIN
