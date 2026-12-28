//! VTK XML, legacy VTK, `.pvd` and `.series` inputs.

use crate::support::Golden;
use base64::Engine as _;
use base64::engine::general_purpose::STANDARD;
use std::io::Write;

#[derive(Clone, Copy)]
pub struct Enc {
    pub header: usize,
    pub big: bool,
    pub zlib: bool,
}

pub const LE32: Enc = Enc {
    header: 4,
    big: false,
    zlib: false,
};
const LE64: Enc = Enc {
    header: 8,
    big: false,
    zlib: false,
};
const BE32: Enc = Enc {
    header: 4,
    big: true,
    zlib: false,
};
const BE64: Enc = Enc {
    header: 8,
    big: true,
    zlib: false,
};
const Z32: Enc = Enc {
    header: 4,
    big: false,
    zlib: true,
};
const ZBE64: Enc = Enc {
    header: 8,
    big: true,
    zlib: true,
};
const Z64: Enc = Enc {
    header: 8,
    big: false,
    zlib: true,
};

#[derive(Clone, Copy, PartialEq)]
pub enum Mode {
    Ascii,
    Inline { separate: bool },
    AppendedRaw,
    AppendedB64 { separate: bool },
}

#[derive(Clone)]
pub struct Named {
    pub name: Option<String>,
    pub ty: &'static str,
    pub comps: usize,
    pub values: Vec<f64>,
}

pub fn named(name: &str, ty: &'static str, comps: usize, values: &[f64]) -> Named {
    Named {
        name: Some(name.into()),
        ty,
        comps,
        values: values.to_vec(),
    }
}

#[derive(Clone, Default)]
pub struct Piece {
    pub points: Vec<f64>,
    pub point_type: &'static str,
    pub cells: Vec<(&'static str, Vec<Named>)>,
    pub point_data: Vec<Named>,
    pub cell_data: Vec<Named>,
}

fn header_bytes(v: u64, e: Enc) -> Vec<u8> {
    match (e.header, e.big) {
        (4, false) => (v as u32).to_le_bytes().to_vec(),
        (4, true) => (v as u32).to_be_bytes().to_vec(),
        (_, false) => v.to_le_bytes().to_vec(),
        (_, true) => v.to_be_bytes().to_vec(),
    }
}

fn bytes_of(v: f64, ty: &str, big: bool) -> Vec<u8> {
    macro_rules! pick {
        ($x:expr) => {
            if big {
                $x.to_be_bytes().to_vec()
            } else {
                $x.to_le_bytes().to_vec()
            }
        };
    }
    match ty {
        "Float64" => pick!(v),
        "Float32" => pick!(v as f32),
        "Int8" => pick!(v as i8),
        "UInt8" => pick!(v as u8),
        "Int16" => pick!(v as i16),
        "UInt16" => pick!(v as u16),
        "Int32" => pick!(v as i32),
        "UInt32" => pick!(v as u32),
        "Int64" => pick!(v as i64),
        "UInt64" => pick!(v as u64),
        other => panic!("no encoding for {other}"),
    }
}

fn deflate(c: &[u8]) -> Vec<u8> {
    let mut z = flate2::write::ZlibEncoder::new(Vec::new(), flate2::Compression::default());
    z.write_all(c).unwrap();
    z.finish().unwrap()
}

/// Header and body of one array. Zlib blocks are 32 bytes; a full last block is written as 0.
fn parts(data: &[u8], e: Enc) -> (Vec<u8>, Vec<u8>) {
    if !e.zlib {
        return (header_bytes(data.len() as u64, e), data.to_vec());
    }
    const BLOCK: usize = 32;
    let chunks: Vec<&[u8]> = data.chunks(BLOCK).collect();
    let comp: Vec<Vec<u8>> = chunks.iter().map(|c| deflate(c)).collect();
    let last = match chunks.last() {
        Some(c) if c.len() != BLOCK => c.len(),
        _ => 0,
    };
    let mut head = header_bytes(chunks.len() as u64, e);
    head.extend(header_bytes(BLOCK as u64, e));
    head.extend(header_bytes(last as u64, e));
    for z in &comp {
        head.extend(header_bytes(z.len() as u64, e));
    }
    (head, comp.concat())
}

fn b64(b: &[u8]) -> Vec<u8> {
    STANDARD.encode(b).into_bytes()
}

fn encode(data: &[u8], e: Enc, mode: Mode) -> Vec<u8> {
    let (head, body) = parts(data, e);
    match mode {
        Mode::AppendedRaw => [head, body].concat(),
        Mode::Inline { separate: true } | Mode::AppendedB64 { separate: true } => {
            [b64(&head), b64(&body)].concat()
        }
        Mode::Inline { separate: false } | Mode::AppendedB64 { separate: false } => {
            b64(&[head, body].concat())
        }
        Mode::Ascii => panic!("ascii is not encoded"),
    }
}

fn array(a: &Named, e: Enc, mode: Mode, app: &mut Vec<u8>) -> String {
    let name = a
        .name
        .as_ref()
        .map_or(String::new(), |n| format!(r#" Name="{n}""#));
    if a.ty == "String" {
        return format!(r#"<DataArray type="String"{name} format="ascii">hello</DataArray>"#);
    }
    let attrs = format!(r#"type="{}"{name} NumberOfComponents="{}""#, a.ty, a.comps);
    if mode == Mode::Ascii {
        let text: Vec<String> = a.values.iter().map(|v| v.to_string()).collect();
        return format!(
            r#"<DataArray {attrs} format="ascii">{}</DataArray>"#,
            text.join(" ")
        );
    }
    let mut data = Vec::new();
    for &v in &a.values {
        data.extend(bytes_of(v, a.ty, e.big));
    }
    let bytes = encode(&data, e, mode);
    match mode {
        Mode::Inline { .. } => format!(
            r#"<DataArray {attrs} format="binary">{}</DataArray>"#,
            String::from_utf8(bytes).unwrap()
        ),
        _ => {
            let offset = app.len();
            app.extend(bytes);
            format!(r#"<DataArray {attrs} format="appended" offset="{offset}"/>"#)
        }
    }
}

fn piece_xml(p: &Piece, e: Enc, mode: Mode, app: &mut Vec<u8>) -> String {
    let ty = if p.point_type.is_empty() {
        "Float64"
    } else {
        p.point_type
    };
    let mut s = String::from("<Piece>\n<Points>\n");
    s += &array(&named("Points", ty, 3, &p.points), e, mode, app);
    s += "\n</Points>\n";
    let data = [("PointData", &p.point_data), ("CellData", &p.cell_data)];
    for (element, arrays) in p
        .cells
        .iter()
        .map(|(n, a)| (*n, a))
        .chain(data.iter().map(|(n, a)| (*n, *a)))
    {
        s += &format!("<{element}>\n");
        for a in arrays {
            s += &array(a, e, mode, app);
            s += "\n";
        }
        s += &format!("</{element}>\n");
    }
    s + "</Piece>\n"
}

pub fn grid_file(kind: &str, e: Enc, mode: Mode, pieces: &[Piece]) -> Vec<u8> {
    let mut app = Vec::new();
    let mut inner = String::new();
    for p in pieces {
        inner += &piece_xml(p, e, mode, &mut app);
    }
    let root = format!(
        r#"byte_order="{}" header_type="UInt{}"{}"#,
        if e.big { "BigEndian" } else { "LittleEndian" },
        e.header * 8,
        if e.zlib {
            r#" compressor="vtkZLibDataCompressor""#
        } else {
            ""
        }
    );
    let mut out = format!(
        "<?xml version=\"1.0\"?>\n<VTKFile type=\"{kind}\" version=\"1.0\" {root}>\n<{kind}>\n{inner}</{kind}>\n"
    )
    .into_bytes();
    let appended = match mode {
        Mode::AppendedRaw => Some(("raw", app.as_slice())),
        Mode::AppendedB64 { .. } => Some(("base64", app.as_slice())),
        _ => None,
    };
    if let Some((enc, data)) = appended {
        out.extend(format!("<AppendedData encoding=\"{enc}\">\n_").into_bytes());
        out.extend_from_slice(data);
        out.extend_from_slice(b"\n</AppendedData>\n");
    }
    out.extend_from_slice(b"</VTKFile>\n");
    out
}

pub fn cells(conn: &[f64], offsets: &[f64], types: &[f64]) -> Vec<(&'static str, Vec<Named>)> {
    vec![(
        "Cells",
        vec![
            named("connectivity", "Int64", 1, conn),
            named("offsets", "Int64", 1, offsets),
            named("types", "UInt8", 1, types),
        ],
    )]
}

pub const TET_POINTS: [f64; 12] = [0., 0., 0., 1., 0., 0., 0., 1., 0., 0., 0., 1.];
pub const CUBE_POINTS: [f64; 24] = [
    0., 0., 0., 1., 0., 0., 1., 1., 0., 0., 1., 0., 0., 0., 1., 1., 0., 1., 1., 1., 1., 0., 1., 1.,
];

fn tetra(t: &[f64]) -> Piece {
    Piece {
        points: TET_POINTS.to_vec(),
        cells: cells(&[0., 1., 2., 3.], &[4.], &[10.]),
        point_data: vec![
            named("T", "Float64", 1, t),
            named("label", "String", 1, &[]),
        ],
        cell_data: vec![
            named("vol", "Int32", 1, &[7.]),
            Named {
                name: None,
                ty: "Float64",
                comps: 1,
                values: vec![0.5],
            },
        ],
        ..Default::default()
    }
}

fn hex() -> Piece {
    let u: Vec<f64> = (0..8).flat_map(|i| [i as f64, 0.5, -(i as f64)]).collect();
    Piece {
        points: CUBE_POINTS.to_vec(),
        cells: cells(&[0., 1., 2., 3., 4., 5., 6., 7.], &[8.], &[12.]),
        point_data: vec![named("U", "Float64", 3, &u)],
        ..Default::default()
    }
}

fn polyhedron() -> Piece {
    Piece {
        points: CUBE_POINTS.to_vec(),
        cells: vec![(
            "Cells",
            vec![
                named(
                    "connectivity",
                    "Int64",
                    1,
                    &[0., 1., 2., 3., 4., 5., 6., 7., 0., 1., 2., 3.],
                ),
                named("offsets", "Int64", 1, &[8., 12.]),
                named("types", "UInt8", 1, &[42., 10.]),
                named("faces", "Int64", 1, &FACES),
                named("faceoffsets", "Int64", 1, &[31., -1.]),
            ],
        )],
        ..Default::default()
    }
}

const FACES: [f64; 31] = [
    6., 4., 0., 3., 2., 1., 4., 4., 5., 6., 7., 4., 0., 1., 5., 4., 4., 1., 2., 6., 5., 4., 2., 3.,
    7., 6., 4., 3., 0., 4., 7.,
];

fn vtp() -> Piece {
    Piece {
        points: vec![0., 0., 0., 1., 0., 0., 1., 1., 0., 0., 1., 0.],
        cells: vec![
            (
                "Lines",
                vec![
                    named("connectivity", "Int64", 1, &[0., 1.]),
                    named("offsets", "Int64", 1, &[2.]),
                ],
            ),
            (
                "Polys",
                vec![
                    named("connectivity", "Int64", 1, &[0., 1., 2., 0., 2., 3.]),
                    named("offsets", "Int64", 1, &[3., 6.]),
                ],
            ),
        ],
        point_data: vec![named("p", "Float32", 1, &[0.25, 0.5, 0.75, 1.0])],
        cell_data: vec![named("id", "Int32", 1, &[10., 20., 30.])],
        ..Default::default()
    }
}

fn poly_all() -> Piece {
    let pts: Vec<f64> = (0..8)
        .flat_map(|i| [f64::from(i % 4), f64::from(i / 4), 0.])
        .collect();
    let sec = |n: &'static str, conn: &[f64], off: &[f64]| {
        (
            n,
            vec![
                named("connectivity", "Int32", 1, conn),
                named("offsets", "Int32", 1, off),
            ],
        )
    };
    Piece {
        points: pts,
        point_type: "Float32",
        // Written out of order: the reader stores verts, lines, polys, strips.
        cells: vec![
            sec("Strips", &[0., 4., 1., 5., 2.], &[5.]),
            sec(
                "Polys",
                &[0., 1., 4., 0., 1., 5., 4., 0., 1., 2., 6., 5.],
                &[3., 7., 12.],
            ),
            sec("Lines", &[0., 1., 1., 2., 3.], &[2., 5.]),
            sec("Verts", &[0., 1., 2.], &[1., 3.]),
        ],
        cell_data: vec![named("c", "Int16", 1, &[1., 2., 3., 4., 5., 6., 7., 8.])],
        ..Default::default()
    }
}

/// Every number type, with values at and beyond the edges, as point data on a tetrahedron.
fn types_piece() -> Piece {
    let mut p = tetra(&[1., 2., 3., 4.]);
    p.point_data = vec![
        named("i8", "Int8", 1, &[-128., -1., 0., 127.]),
        named("u8", "UInt8", 1, &[0., 1., 128., 255.]),
        named("i16", "Int16", 1, &[-32768., -2., 2., 32767.]),
        named("u16", "UInt16", 1, &[0., 1., 32768., 65535.]),
        named("i32", "Int32", 1, &[-2147483648., -3., 3., 2147483647.]),
        named("u32", "UInt32", 1, &[0., 1., 2147483648., 4294967295.]),
        named(
            "i64",
            "Int64",
            1,
            &[-9007199254740993., -4., 4., 9223372036854775807.],
        ),
        named(
            "u64",
            "UInt64",
            1,
            &[0., 1., 9007199254740993., 18446744073709551615.],
        ),
        named("f32", "Float32", 1, &[0.1, -0.0, f64::NAN, f64::INFINITY]),
        named("f64", "Float64", 1, &[0.1, -0.0, f64::NEG_INFINITY, 1e-320]),
        named(
            "vec",
            "Float32",
            3,
            &[1., 2., 3., 4., 5., 6., 7., 8., 9., 0.1, 0.2, 0.3],
        ),
        named(
            "sym",
            "Float64",
            6,
            &(0..24)
                .map(|i| (f64::from(i) * 7.3).sin() * 100.)
                .collect::<Vec<_>>(),
        ),
        named(
            "full",
            "Float64",
            9,
            &(0..36)
                .map(|i| (f64::from(i) * 3.1).cos() * 50.)
                .collect::<Vec<_>>(),
        ),
    ];
    p.cell_data = vec![];
    p
}

fn encodings() -> Vec<(Mode, Enc, &'static str)> {
    use Mode::{AppendedB64 as A, AppendedRaw as R, Ascii, Inline as I};
    vec![
        (Ascii, LE32, "ascii"),
        (I { separate: true }, LE32, "inline_u32_sep"),
        (I { separate: false }, LE32, "inline_u32_one"),
        (I { separate: true }, LE64, "inline_u64_sep"),
        (I { separate: false }, LE64, "inline_u64_one"),
        (I { separate: true }, BE32, "inline_be_u32_sep"),
        (I { separate: false }, BE64, "inline_be_u64_one"),
        (I { separate: true }, Z32, "inline_zlib_sep"),
        (I { separate: false }, Z32, "inline_zlib_one"),
        (I { separate: true }, ZBE64, "inline_zlib_be_u64"),
        (R, LE32, "raw_u32"),
        (R, LE64, "raw_u64"),
        (R, BE32, "raw_be_u32"),
        (R, BE64, "raw_be_u64"),
        (R, Z32, "raw_zlib_u32"),
        (R, Z64, "raw_zlib_u64"),
        (R, ZBE64, "raw_zlib_be_u64"),
        (A { separate: true }, LE32, "b64_u32_sep"),
        (A { separate: false }, LE64, "b64_u64_one"),
        (A { separate: true }, BE32, "b64_be_u32_sep"),
        (A { separate: true }, Z32, "b64_zlib_sep"),
        (A { separate: false }, ZBE64, "b64_zlib_be_u64_one"),
    ]
}

fn x(g: &mut Golden, name: &str, bytes: Vec<u8>) {
    g.read(&format!("vtk_xml/{name}"), &[("in.vtu", bytes)], "in.vtu");
}

fn leg(g: &mut Golden, name: &str, text: &[u8]) {
    g.read(
        &format!("vtk_legacy/{name}"),
        &[("in.vtk", text.to_vec())],
        "in.vtk",
    );
}

fn ascii(p: Piece) -> String {
    String::from_utf8(grid_file("UnstructuredGrid", LE32, Mode::Ascii, &[p])).unwrap()
}

fn formats(g: &mut Golden) {
    for (mode, e, label) in encodings() {
        for (what, piece) in [
            ("tetra", tetra(&[1., 2., 3., 4.])),
            ("hex", hex()),
            ("types", types_piece()),
        ] {
            // Every number type only for a few encodings; NaN cannot be an integer.
            if what == "hex"
                && !matches!(
                    label,
                    "ascii" | "inline_u32_sep" | "raw_zlib_u32" | "b64_u64_one"
                )
            {
                continue;
            }
            x(
                g,
                &format!("{what}_{label}"),
                grid_file("UnstructuredGrid", e, mode, &[piece]),
            );
        }
        g.read(
            &format!("vtk_xml/vtp_{label}"),
            &[("in.vtp", grid_file("PolyData", e, mode, &[vtp()]))],
            "in.vtp",
        );
    }
    g.read(
        "vtk_xml/vtp_all_sections",
        &[(
            "in.vtp",
            grid_file("PolyData", LE32, Mode::Ascii, &[poly_all()]),
        )],
        "in.vtp",
    );
    x(
        g,
        "two_pieces",
        grid_file(
            "UnstructuredGrid",
            LE32,
            Mode::Ascii,
            &[tetra(&[1., 2., 3., 4.]), tetra(&[5., 6., 7., 8.])],
        ),
    );
    x(
        g,
        "two_pieces_appended_zlib",
        grid_file(
            "UnstructuredGrid",
            Z32,
            Mode::AppendedRaw,
            &[tetra(&[1., 2., 3., 4.]), hex_like_tetra()],
        ),
    );
    x(
        g,
        "polyhedron_ascii",
        grid_file("UnstructuredGrid", LE32, Mode::Ascii, &[polyhedron()]),
    );
    x(
        g,
        "polyhedron_raw",
        grid_file("UnstructuredGrid", LE32, Mode::AppendedRaw, &[polyhedron()]),
    );
    x(
        g,
        "polyhedron_two_pieces",
        grid_file(
            "UnstructuredGrid",
            LE32,
            Mode::Ascii,
            &[polyhedron(), polyhedron()],
        ),
    );
    let empty = Piece {
        cells: cells(&[], &[], &[]),
        ..Default::default()
    };
    for (mode, e, label) in [
        (Mode::Ascii, LE32, "ascii"),
        (Mode::AppendedRaw, Z32, "zlib"),
        (Mode::Inline { separate: false }, LE32, "inline"),
    ] {
        x(
            g,
            &format!("empty_piece_{label}"),
            grid_file("UnstructuredGrid", e, mode, std::slice::from_ref(&empty)),
        );
    }
    // A full last block is written as 0: eight doubles are two blocks of 32 bytes.
    let mut p = tetra(&[1., 2., 3., 4.]);
    p.point_data = vec![named("v", "Float64", 2, &[1., 2., 3., 4., 5., 6., 7., 8.])];
    x(
        g,
        "zlib_full_last_block",
        grid_file("UnstructuredGrid", Z32, Mode::AppendedRaw, &[p]),
    );
}

/// The same arrays as `tetra`, so that pieces can be joined.
fn hex_like_tetra() -> Piece {
    let mut p = tetra(&[9., 10., 11., 12.]);
    for v in p.points.iter_mut() {
        *v += 2.0;
    }
    p
}

fn text_quirks(g: &mut Golden) {
    let base = ascii(tetra(&[1., 2., 3., 4.]));
    let t = "1 2 3 4";
    assert!(base.contains(t));
    for (name, rep) in [
        ("number_forms", "+1 .5 5. 1E2"),
        ("number_inf_nan", "INF -Infinity nan NaN"),
        ("number_hex", "0x10 2 3 4"),
        ("number_underscore", "1_000 2 3 4"),
        ("number_fortran_d", "1d5 2 3 4"),
        ("number_comma", "1,5 2 3 4"),
        ("number_overflow", "1e400 -1e400 1e-400 4"),
        ("ws_newlines_tabs", "1\n2\t3\r\n\x0c4"),
        ("ws_vertical_tab", "1\x0b2 3 4"),
        ("text_comment_inside", "1 2<!-- c -->3 4 5"),
        ("text_cdata", "<![CDATA[1 2 3 4]]>"),
        ("text_entity_dropped", "1 2 3 &#52; 4"),
    ] {
        x(g, name, base.replace(t, rep).into_bytes());
    }
    let rep = |a: &str, b: &str| {
        assert!(base.contains(a), "{a}");
        base.replace(a, b).into_bytes()
    };
    let t_attrs = r#"Name="T" NumberOfComponents="1" format="ascii""#;
    for (name, new) in [
        (
            "comps_spaces_plus",
            r#"Name="T" NumberOfComponents=" +1 " format="ascii""#,
        ),
        (
            "comps_zero",
            r#"Name="T" NumberOfComponents="0" format="ascii""#,
        ),
        (
            "comps_negative",
            r#"Name="T" NumberOfComponents="-1" format="ascii""#,
        ),
        (
            "comps_word",
            r#"Name="T" NumberOfComponents="x" format="ascii""#,
        ),
        (
            "comps_not_multiple",
            r#"Name="T" NumberOfComponents="3" format="ascii""#,
        ),
        (
            "comps_huge",
            r#"Name="T" NumberOfComponents="18446744073709551615" format="ascii""#,
        ),
        (
            "comps_too_big_for_usize",
            r#"Name="T" NumberOfComponents="18446744073709551616" format="ascii""#,
        ),
        ("comps_missing", r#"Name="T" format="ascii""#),
        ("format_missing", r#"Name="T" NumberOfComponents="1""#),
        (
            "format_unknown",
            r#"Name="T" NumberOfComponents="1" format="hex""#,
        ),
        (
            "name_entity",
            r#"Name="a&amp;b &lt;c&gt; &#181;" NumberOfComponents="1" format="ascii""#,
        ),
        (
            "name_bad_entity",
            r#"Name="&nope;" NumberOfComponents="1" format="ascii""#,
        ),
        (
            "name_unquoted",
            r#"Name=T NumberOfComponents="1" format="ascii""#,
        ),
        ("name_duplicate_attr", r#"Name="T" Name="U" format="ascii""#),
        ("name_single_quotes", r#"Name='T' format='ascii'"#),
        (
            "appended_without_section",
            r#"Name="T" format="appended" offset="0""#,
        ),
    ] {
        x(g, name, rep(t_attrs, new));
    }
    x(
        g,
        "type_unknown_is_skipped",
        rep(
            r#"<DataArray type="Float64" Name="T""#,
            r#"<DataArray type="Float16" Name="T""#,
        ),
    );
    x(
        g,
        "duplicate_array_names",
        rep(r#"Name="vol""#, r#"Name="T""#),
    );
    let pts_attr = r#"Name="Points" NumberOfComponents="3""#;
    x(
        g,
        "points_comps_2",
        rep(pts_attr, r#"Name="Points" NumberOfComponents="2""#),
    );
    x(
        g,
        "points_not_triples",
        rep("0 0 0 1 0 0 0 1 0 0 0 1", "0 0 0 1 0 0 0 1 0 0 0"),
    );
    x(
        g,
        "points_string_only",
        rep(
            r#"<DataArray type="Float64" Name="Points""#,
            r#"<DataArray type="String" Name="Points""#,
        ),
    );
    x(
        g,
        "points_nonfinite",
        rep("0 0 0 1 0 0 0 1 0 0 0 1", "nan 0 0 inf 0 0 0 1 0 0 0 1"),
    );
    x(g, "point_data_short", rep("1 2 3 4", "1 2 3"));
    x(g, "point_data_long", rep("1 2 3 4", "1 2 3 4 5"));
    x(
        g,
        "lz4",
        rep(
            "version=\"1.0\" ",
            "version=\"1.0\" compressor=\"vtkLZ4DataCompressor\" ",
        ),
    );
    x(
        g,
        "lzma",
        rep(
            "version=\"1.0\" ",
            "version=\"1.0\" compressor=\"vtkLZMADataCompressor\" ",
        ),
    );
    x(
        g,
        "structured_grid",
        rep("type=\"UnstructuredGrid\"", "type=\"StructuredGrid\""),
    );
    x(
        g,
        "no_type",
        rep("type=\"UnstructuredGrid\" version", "version"),
    );
    x(g, "bad_byte_order", rep("LittleEndian", "MiddleEndian"));
    x(g, "bad_header_type", rep("UInt32\"", "UInt16\""));
    x(
        g,
        "no_byte_order_or_header_type",
        rep(r#" byte_order="LittleEndian" header_type="UInt32""#, ""),
    );
    x(g, "no_vtkfile", b"<?xml version=\"1.0\"?><a/>".to_vec());
    x(
        g,
        "no_grid_element",
        b"<VTKFile type=\"UnstructuredGrid\"></VTKFile>".to_vec(),
    );
    x(
        g,
        "no_piece",
        b"<VTKFile type=\"UnstructuredGrid\"><UnstructuredGrid/></VTKFile>".to_vec(),
    );
    x(g, "piece_without_points", b"<VTKFile type=\"UnstructuredGrid\"><UnstructuredGrid><Piece/></UnstructuredGrid></VTKFile>".to_vec());
    x(g, "points_without_array", b"<VTKFile type=\"UnstructuredGrid\"><UnstructuredGrid><Piece><Points/></Piece></UnstructuredGrid></VTKFile>".to_vec());
    x(g, "piece_without_cells", b"<VTKFile type=\"UnstructuredGrid\"><UnstructuredGrid><Piece><Points><DataArray type=\"Float64\" NumberOfComponents=\"3\">0 0 0</DataArray></Points></Piece></UnstructuredGrid></VTKFile>".to_vec());
    x(g, "empty_file", Vec::new());
    x(g, "not_xml", b"hello".to_vec());
    x(g, "not_utf8", vec![0xff, 0xfe, 0x00, 0x41]);
    x(
        g,
        "bom",
        [b"\xef\xbb\xbf".to_vec(), base.clone().into_bytes()].concat(),
    );
    x(g, "mismatched_end_tag", rep("</Points>", "</Cells>"));
    x(g, "stray_end_tag", b"</a>".to_vec());
    x(
        g,
        "unclosed_tags_still_parse",
        rep("</UnstructuredGrid>\n</VTKFile>\n", ""),
    );
    x(
        g,
        "nested_1000_deep",
        rep(
            "<Piece>",
            &format!("{}{}<Piece>", "<a>".repeat(1000), "</a>".repeat(1000)),
        ),
    );

    // Cells.
    let cell_case = |g: &mut Golden, name: &str, conn: &[f64], off: &[f64], types: &[f64]| {
        let mut p = tetra(&[1., 2., 3., 4.]);
        p.cells = cells(conn, off, types);
        p.cell_data = vec![];
        x(
            g,
            name,
            grid_file("UnstructuredGrid", LE32, Mode::Ascii, &[p]),
        );
    };
    cell_case(g, "conn_out_of_range", &[0., 1., 2., 9.], &[4.], &[10.]);
    cell_case(g, "conn_negative", &[0., 1., 2., -1.], &[4.], &[10.]);
    cell_case(g, "conn_fraction", &[0., 1., 2., 2.5], &[4.], &[10.]);
    cell_case(
        g,
        "conn_above_u32",
        &[0., 1., 2., 4294967296.],
        &[4.],
        &[10.],
    );
    cell_case(g, "conn_above_2_53", &[0., 1., 2., 1e17], &[4.], &[10.]);
    cell_case(g, "offsets_beyond_conn", &[0., 1., 2., 3.], &[5.], &[10.]);
    cell_case(
        g,
        "offsets_decreasing",
        &[0., 1., 2., 3.],
        &[4., 2.],
        &[10., 3.],
    );
    cell_case(g, "offsets_short_of_conn", &[0., 1., 2., 3.], &[3.], &[5.]);
    cell_case(
        g,
        "types_offsets_differ",
        &[0., 1., 2., 3.],
        &[4.],
        &[10., 10.],
    );
    cell_case(g, "type_256", &[0., 1., 2., 3.], &[4.], &[256.]);
    cell_case(g, "type_unknown_99", &[0., 1., 2., 3.], &[4.], &[99.]);
    cell_case(g, "tetra_with_three_points", &[0., 1., 2.], &[3.], &[10.]);
    for missing in ["connectivity", "offsets", "types"] {
        x(
            g,
            &format!("missing_{missing}"),
            rep(&format!("Name=\"{missing}\""), "Name=\"other\""),
        );
    }

    // Polyhedron faces.
    let poly = |g: &mut Golden, name: &str, faces: Option<&[f64]>, ends: Option<&[f64]>| {
        let mut p = polyhedron();
        let list = &mut p.cells[0].1;
        list.truncate(3);
        if let Some(f) = faces {
            list.push(named("faces", "Int64", 1, f));
        }
        if let Some(e) = ends {
            list.push(named("faceoffsets", "Int64", 1, e));
        }
        x(
            g,
            name,
            grid_file("UnstructuredGrid", LE32, Mode::Ascii, &[p]),
        );
    };
    poly(g, "poly_no_faces", None, Some(&[31., -1.]));
    poly(g, "poly_no_faceoffsets", Some(&FACES), None);
    poly(g, "poly_faceoffsets_empty", Some(&FACES), Some(&[]));
    poly(
        g,
        "poly_faceoffsets_beyond",
        Some(&FACES),
        Some(&[99., -1.]),
    );
    poly(
        g,
        "poly_faceoffsets_negative",
        Some(&FACES),
        Some(&[-1., -1.]),
    );
    poly(g, "poly_range_empty", Some(&FACES), Some(&[0., -1.]));
    poly(g, "poly_faces_end_early", Some(&FACES), Some(&[20., -1.]));
    poly(
        g,
        "poly_faces_extra",
        Some(&[1., 3., 0., 1., 2., 5.]),
        Some(&[6., -1.]),
    );
    poly(
        g,
        "poly_face_foreign_point",
        Some(&[1., 3., 0., 1., 9.]),
        Some(&[5., -1.]),
    );
    poly(
        g,
        "poly_face_count_huge",
        Some(&[1e15, 3., 0., 1., 2.]),
        Some(&[5., -1.]),
    );
    poly(
        g,
        "poly_face_size_huge",
        Some(&[1., 9e15, 0., 1., 2.]),
        Some(&[5., -1.]),
    );
    poly(
        g,
        "poly_degenerate_faces",
        Some(&[2., 0., 2., 0., 1.]),
        Some(&[5., -1.]),
    );

    // Poly data cells.
    let pd = |g: &mut Golden, name: &str, section: &'static str, conn: &[f64], off: &[f64]| {
        let mut p = vtp();
        p.cells = vec![(
            section,
            vec![
                named("connectivity", "Int64", 1, conn),
                named("offsets", "Int64", 1, off),
            ],
        )];
        p.cell_data = vec![];
        g.read(
            &format!("vtk_xml/{name}"),
            &[("in.vtp", grid_file("PolyData", LE32, Mode::Ascii, &[p]))],
            "in.vtp",
        );
    };
    pd(g, "vtp_vert_empty", "Verts", &[0.], &[0.]);
    pd(g, "vtp_line_one_point", "Lines", &[0.], &[1.]);
    pd(g, "vtp_poly_two_points", "Polys", &[0., 1.], &[2.]);
    pd(g, "vtp_strip_two_points", "Strips", &[0., 1.], &[2.]);
    pd(g, "vtp_offset_beyond", "Polys", &[0., 1., 2.], &[4.]);
    pd(g, "vtp_polygon_5", "Polys", &[0., 1., 2., 3., 0.], &[5.]);
    pd(g, "vtp_conn_out_of_range", "Polys", &[0., 1., 44.], &[3.]);
    let empty_sections = String::from_utf8(grid_file(
        "PolyData",
        LE32,
        Mode::Ascii,
        &[Piece {
            points: vec![0., 0., 0.],
            cells: vec![("Verts", vec![]), ("Lines", vec![])],
            ..Default::default()
        }],
    ))
    .unwrap();
    g.read(
        "vtk_xml/vtp_empty_sections",
        &[("in.vtp", empty_sections.into_bytes())],
        "in.vtp",
    );

    // Pieces that do not match.
    let two = |g: &mut Golden, name: &str, f: &dyn Fn(&mut Piece)| {
        let mut b = tetra(&[5., 6., 7., 8.]);
        f(&mut b);
        x(
            g,
            name,
            grid_file(
                "UnstructuredGrid",
                LE32,
                Mode::Ascii,
                &[tetra(&[1., 2., 3., 4.]), b],
            ),
        );
    };
    two(g, "pieces_fewer_arrays", &|p| {
        p.point_data.clear();
    });
    two(g, "pieces_other_name", &|p| {
        p.point_data[0] = named("Q", "Float64", 1, &[1., 2., 3., 4.])
    });
    two(g, "pieces_other_components", &|p| {
        p.point_data[0] = named("T", "Float64", 2, &[1.; 8])
    });
    two(g, "pieces_second_broken", &|p| {
        p.point_data[0] = named("T", "Float64", 1, &[1.])
    });
    two(g, "pieces_reordered_arrays", &|p| {
        p.cell_data.reverse();
        p.cell_data[0].name = Some("array1".into());
    });
}

/// A file with one Points array given by hand, for headers that lie.
fn one_array(root: &str, format: &str, text: &str, appended: Option<(&str, &[u8])>) -> Vec<u8> {
    let attr = if format == "appended" {
        format!(r#"format="appended" offset="{text}""#)
    } else {
        format!(r#"format="{format}""#)
    };
    let body = if format == "appended" { "" } else { text };
    let mut out = format!(
        "<VTKFile type=\"UnstructuredGrid\" {root}><UnstructuredGrid><Piece><Points><DataArray type=\"Float64\" Name=\"p\" NumberOfComponents=\"3\" {attr}>{body}</DataArray></Points><Cells><DataArray type=\"Int32\" Name=\"connectivity\"/><DataArray type=\"Int32\" Name=\"offsets\"/><DataArray type=\"UInt8\" Name=\"types\"/></Cells></Piece></UnstructuredGrid>"
    )
    .into_bytes();
    if let Some((enc, data)) = appended {
        out.extend(format!("<AppendedData encoding=\"{enc}\">_").into_bytes());
        out.extend_from_slice(data);
        out.extend_from_slice(b"</AppendedData>");
    }
    out.extend_from_slice(b"</VTKFile>");
    out
}

fn words(e: Enc, w: &[u64]) -> Vec<u8> {
    w.iter().flat_map(|&v| header_bytes(v, e)).collect()
}

fn lying(g: &mut Golden) {
    let point = [1.0f64, 2.0, 3.0].map(f64::to_le_bytes).concat();
    let z = deflate(&point);
    let zl = z.len() as u64;
    for (w, e, max) in [(32, LE32, u64::from(u32::MAX)), (64, LE64, u64::MAX)] {
        let plain_root = format!("header_type=\"UInt{w}\"");
        let zroot = format!("header_type=\"UInt{w}\" compressor=\"vtkZLibDataCompressor\"");
        let case = |g: &mut Golden, name: &str, root: &str, head: Vec<u8>, body: &[u8]| {
            let raw = [head.clone(), body.to_vec()].concat();
            x(
                g,
                &format!("lie{w}_{name}_raw"),
                one_array(root, "appended", "0", Some(("raw", &raw))),
            );
            let sep = String::from_utf8([b64(&head), b64(body)].concat()).unwrap();
            x(
                g,
                &format!("lie{w}_{name}_sep"),
                one_array(root, "binary", &sep, None),
            );
            let one = String::from_utf8(b64(&raw)).unwrap();
            x(
                g,
                &format!("lie{w}_{name}_one"),
                one_array(root, "binary", &one, None),
            );
        };
        case(g, "size_max", &plain_root, words(e, &[max]), &point);
        case(g, "size_1g", &plain_root, words(e, &[1 << 30]), &point);
        case(g, "size_one_more", &plain_root, words(e, &[25]), &point);
        case(g, "size_one_less", &plain_root, words(e, &[23]), &point);
        case(
            g,
            "size_not_whole_values",
            &plain_root,
            words(e, &[20]),
            &point[..20],
        );
        case(
            g,
            "size_not_triples",
            &plain_root,
            words(e, &[16]),
            &point[..16],
        );
        case(g, "correct", &plain_root, words(e, &[24]), &point);
        case(g, "z_correct", &zroot, words(e, &[1, 24, 0, zl]), &z);
        case(
            g,
            "z_correct_last",
            &zroot,
            words(e, &[1, 4096, 24, zl]),
            &z,
        );
        case(
            g,
            "z_block_count_max",
            &zroot,
            words(e, &[max, 24, 0, zl]),
            &z,
        );
        case(
            g,
            "z_block_count_1g",
            &zroot,
            words(e, &[1 << 30, 24, 0, zl]),
            &z,
        );
        case(
            g,
            "z_block_count_more",
            &zroot,
            words(e, &[2, 24, 0, zl]),
            &z,
        );
        case(g, "z_block_count_zero", &zroot, words(e, &[0, 24, 0]), &z);
        case(
            g,
            "z_block_size_max",
            &zroot,
            words(e, &[1, max, 0, zl]),
            &z,
        );
        case(
            g,
            "z_block_size_small",
            &zroot,
            words(e, &[1, 8, 0, zl]),
            &z,
        );
        case(
            g,
            "z_block_size_large",
            &zroot,
            words(e, &[1, 32, 0, zl]),
            &z,
        );
        case(g, "z_last_wrong", &zroot, words(e, &[1, 32, 16, zl]), &z);
        case(
            g,
            "z_compressed_size_max",
            &zroot,
            words(e, &[1, 24, 0, max]),
            &z,
        );
        case(
            g,
            "z_compressed_size_short",
            &zroot,
            words(e, &[1, 24, 0, zl - 4]),
            &z,
        );
        case(
            g,
            "z_sizes_sum_overflows",
            &zroot,
            words(e, &[2, 24, 0, max, max]),
            &z,
        );
        case(g, "z_not_zlib", &zroot, words(e, &[1, 24, 0, 24]), &point);
    }
    let root = "header_type=\"UInt32\"";
    for (name, off) in [
        ("beyond", "999"),
        ("max", "18446744073709551615"),
        ("too_big", "18446744073709551616"),
        ("negative", "-1"),
        ("word", "x"),
        ("spaces", " 0 "),
    ] {
        let raw = [words(LE32, &[24]), point.clone()].concat();
        x(
            g,
            &format!("offset_{name}"),
            one_array(root, "appended", off, Some(("raw", &raw))),
        );
    }
    x(
        g,
        "offset_missing",
        String::from_utf8_lossy(&one_array(root, "appended", "0", Some(("raw", b"x"))))
            .replace(" offset=\"0\"", "")
            .into_bytes(),
    );
    let good = String::from_utf8(b64(&[words(LE32, &[24]), point.clone()].concat())).unwrap();
    x(
        g,
        "b64_bad_chars",
        one_array(root, "binary", "!!!!!!!!", None),
    );
    x(
        g,
        "b64_wrapped",
        one_array(
            root,
            "binary",
            &format!("\n  {}\n  {}\n", &good[..10], &good[10..]),
            None,
        ),
    );
    x(
        g,
        "b64_no_padding",
        one_array(root, "binary", good.trim_end_matches('='), None),
    );
    x(
        g,
        "b64_extra_after",
        one_array(root, "binary", &format!("{good}AAAA"), None),
    );
    x(g, "b64_empty", one_array(root, "binary", "", None));
    x(
        g,
        "b64_short_header",
        one_array(root, "binary", "AAAA", None),
    );
    x(
        g,
        "appended_empty_binary",
        one_array(root, "appended", "0", Some(("raw", b""))),
    );
    let full = String::from_utf8_lossy(&one_array(root, "appended", "0", Some(("raw", b"x"))))
        .into_owned();
    x(
        g,
        "appended_no_underscore",
        full.replace(">_x", ">x").into_bytes(),
    );
    x(
        g,
        "appended_tag_not_closed",
        full.split("<AppendedData")
            .next()
            .unwrap()
            .to_string()
            .bytes()
            .chain(*b"<AppendedData encoding=\"raw\"")
            .collect(),
    );
    let raw = [words(LE32, &[24]), point.clone()].concat();
    let unterminated = one_array(root, "appended", "0", Some(("raw", &raw)));
    let cut = unterminated.len() - "</AppendedData></VTKFile>".len();
    x(g, "appended_no_end_tag", unterminated[..cut].to_vec());
    x(g, "appended_cut_in_data", unterminated[..cut - 10].to_vec());

    // Files cut short.
    for (mode, e, label) in [
        (Mode::Ascii, LE32, "ascii"),
        (Mode::Inline { separate: true }, LE32, "inline"),
        (Mode::AppendedRaw, Z32, "raw_zlib"),
        (Mode::AppendedB64 { separate: false }, LE64, "b64"),
    ] {
        let full = grid_file("UnstructuredGrid", e, mode, &[tetra(&[1., 2., 3., 4.])]);
        for tenth in [1, 3, 5, 7, 9] {
            x(
                g,
                &format!("cut_{label}_{tenth}"),
                full[..full.len() * tenth / 10].to_vec(),
            );
        }
    }
}

const HEAD: &str = "# vtk DataFile Version 5.1\ntitle\nASCII\nDATASET UNSTRUCTURED_GRID\n";
const TET: &str =
    "POINTS 4 float\n0 0 0 1 0 0 0 1 0 0 0 1\nCELLS 1 5\n4 0 1 2 3\nCELL_TYPES 1\n10\n";

fn legacy_binary(float: bool) -> Vec<u8> {
    let mut f = b"# vtk DataFile Version 5.1\ntest\nBINARY\nDATASET UNSTRUCTURED_GRID\n".to_vec();
    f.extend(if float {
        b"POINTS 4 float\n".as_slice()
    } else {
        b"POINTS 4 double\n"
    });
    for v in [0f32, 0., 0., 1., 0., 0., 0., 1., 0., 0., 0., 1.] {
        if float {
            f.extend(v.to_be_bytes());
        } else {
            f.extend(f64::from(v).to_be_bytes());
        }
    }
    f.push(b'\n');
    f.extend(b"CELLS 1 5\n");
    for v in [4i32, 0, 1, 2, 3] {
        f.extend(v.to_be_bytes());
    }
    f.push(b'\n');
    f.extend(b"CELL_TYPES 1\n");
    f.extend(10i32.to_be_bytes());
    f.push(b'\n');
    f.extend(b"METADATA\nINFORMATION 0\n\n");
    f.extend(b"POINT_DATA 4\nFIELD FieldData 2\n");
    f.extend(b"rho 1 4 double\n");
    for v in [1.5f64, 2.5, 3.5, 4.5] {
        f.extend(v.to_be_bytes());
    }
    f.push(b'\n');
    f.extend(b"vel 3 4 float\n");
    for v in 0..12 {
        f.extend((v as f32).to_be_bytes());
    }
    f.push(b'\n');
    f.extend(b"SCALARS flag bit 1\nLOOKUP_TABLE default\n");
    f.push(0b1010_0000);
    f.push(b'\n');
    f.extend(b"COLOR_SCALARS col 3\n");
    f.extend([10u8; 12]);
    f.push(b'\n');
    f.extend(b"CELL_DATA 1\nSCALARS mat int 1\nLOOKUP_TABLE default\n");
    f.extend(3i32.to_be_bytes());
    f.push(b'\n');
    f.extend(b"FIELD attributes 1\nstress 3 1 double\n");
    for v in [0.5f64, -0.25, 2.0] {
        f.extend(v.to_be_bytes());
    }
    f.push(b'\n');
    f.extend(b"LOOKUP_TABLE mytable 2\n");
    for v in 0..8 {
        f.extend((v as f32).to_be_bytes());
    }
    f.push(b'\n');
    f
}

fn legacy_binary_types() -> Vec<u8> {
    let mut f = b"# vtk DataFile Version 5.1\nt\nbinary\nDATASET UNSTRUCTURED_GRID\nPOINTS 1 int\n"
        .to_vec();
    f.extend([1i32, -2, 3].map(i32::to_be_bytes).concat());
    // Offsets and connectivity in the newer form.
    f.extend(b"\nCELLS 2 1\nOFFSETS vtktypeint64\n");
    f.extend([0i64, 1].map(i64::to_be_bytes).concat());
    f.extend(b"\nCONNECTIVITY vtktypeint64\n");
    f.extend(0i64.to_be_bytes());
    f.extend(b"\nCELL_TYPES 1\n");
    f.extend(1i32.to_be_bytes());
    f.extend(b"\nPOINT_DATA 1\n");
    for (ty, bytes) in [
        ("char", vec![0xffu8]),
        ("unsigned_char", vec![0xff]),
        ("short", vec![0xff, 0xfe]),
        ("unsigned_short", vec![0xff, 0xfe]),
        ("int", vec![0xff, 0xff, 0xff, 0xfd]),
        ("unsigned_int", vec![0xff, 0xff, 0xff, 0xfd]),
        ("long", (-5i64).to_be_bytes().to_vec()),
        ("unsigned_long", u64::MAX.to_be_bytes().to_vec()),
        ("vtktypeint64", (-6i64).to_be_bytes().to_vec()),
        ("vtktypeuint64", 7u64.to_be_bytes().to_vec()),
        ("FLOAT", 0.1f32.to_be_bytes().to_vec()),
        ("Double", 0.1f64.to_be_bytes().to_vec()),
    ] {
        f.extend(format!("SCALARS s_{ty} {ty}\nLOOKUP_TABLE default\n").into_bytes());
        f.extend(bytes);
        f.push(b'\n');
    }
    f
}

fn legacy(g: &mut Golden) {
    let t = |s: &str| format!("{HEAD}{TET}{s}");
    leg(g, "ascii_old_cells", t("POINT_DATA 4\nSCALARS T float 1\nLOOKUP_TABLE default\n1 2 3 4\nCELL_DATA 1\nSCALARS vol int 1\nLOOKUP_TABLE default\n7\n").as_bytes());
    leg(g, "ascii_offsets_metadata", format!("{HEAD}POINTS 4 float\n0 0 0 1 0 0 0 1 0 0 0 1\nCELLS 2 4\nOFFSETS vtktypeint64\n0 4\nCONNECTIVITY vtktypeint64\n0 1 2 3\nCELL_TYPES 1\n10\nMETADATA\nINFORMATION 0\nNAME x\n\nPOINT_DATA 4\nSCALARS T float 1\nLOOKUP_TABLE default\n1 2 3 4\nLOOKUP_TABLE mytable 2\n1 0 0 1\n0 1 0 1\n").as_bytes());
    let poly = "# vtk DataFile Version 5.1\ntri\nASCII\nDATASET POLYDATA\nPOINTS 4 double\n0 0 0 1 0 0 1 1 0 0 1 0\n";
    leg(g, "polydata_order", format!("{poly}POLYGONS 2 8\n3 0 1 2\n3 0 2 3\nLINES 2 2\nOFFSETS vtktypeint64\n0 2\nCONNECTIVITY vtktypeint64\n0 3\n").as_bytes());
    leg(g, "polydata_all_sections", format!("{poly}TRIANGLE_STRIPS 1 5\n4 0 1 3 2\nPOLYGONS 2 11\n4 0 1 2 3\n5 0 1 2 3 0\nLINES 2 7\n2 0 1\n3 1 2 3\nVERTICES 2 5\n1 0\n2 1 2\nCELL_DATA 7\nSCALARS c int\n1 2 3 4 5 6 7\n").as_bytes());
    leg(g, "polydata_points_only", poly.as_bytes());
    for (name, sec) in [
        ("poly_vert_empty", "VERTICES 1 1\n0\n"),
        ("poly_line_one", "LINES 1 2\n1 0\n"),
        ("poly_polygon_two", "POLYGONS 1 3\n2 0 1\n"),
        ("poly_strip_two", "TRIANGLE_STRIPS 1 3\n2 0 1\n"),
        ("poly_out_of_range", "POLYGONS 1 4\n3 0 1 7\n"),
    ] {
        leg(g, name, format!("{poly}{sec}").as_bytes());
    }
    let attrs = "POINT_DATA 4\nVECTORS v float\n1 0 0 0 1 0 0 0 1 1 1 1\nNORMALS n double\n0 0 1 0 0 1 0 0 1 0 0 1\nTENSORS s float\n1 2 3 2 4 5 3 5 6 1 0 0 0 1 0 0 0 1 9 8 7 6 5 4 3 2 1 0 0 0 0 0 0 0 0 0\nTEXTURE_COORDINATES uv 2 float\n0 0 1 0 0 1 1 1\nCOLOR_SCALARS col 4\n0 0 0 1 0 0 0 1 0 0 0 1 0 0 0 1\nSCALARS two float 2\nLOOKUP_TABLE default\n1 2 3 4 5 6 7 8\nSCALARS nolut int\n1 2 3 4\nSCALARS bits bit\n1 0 1 1\nFIELD FieldData 1\nf 2 4 int\n1 2 3 4 5 6 7 8\nSCALARS meta float\nMETADATA\nINFORMATION 0\n\nLOOKUP_TABLE default\n1 2 3 4\n";
    leg(g, "all_attributes", t(attrs).as_bytes());
    leg(
        g,
        "keywords_lowercase",
        t(&attrs.to_lowercase())
            .replace("DATASET UNSTRUCTURED_GRID", "dataset unstructured_grid")
            .replace("POINTS", "points")
            .replace("CELLS", "cells")
            .replace("CELL_TYPES", "cell_types")
            .as_bytes(),
    );
    leg(
        g,
        "crlf",
        t("POINT_DATA 4\nSCALARS T float\n1 2 3 4\n")
            .replace('\n', "\r\n")
            .as_bytes(),
    );
    leg(
        g,
        "top_level_field",
        format!("{HEAD}FIELD FieldData 2\nTIME 1 1 double\n3.5\nCYCLE 1 1 int\n2\n{TET}")
            .as_bytes(),
    );
    leg(
        g,
        "blank_lines",
        format!("{HEAD}\n\n{}\n\n", TET.replace('\n', "\n\n")).as_bytes(),
    );
    leg(
        g,
        "empty_offsets_cells",
        format!("{HEAD}POINTS 0 float\nCELLS 0 0\nOFFSETS int\nCONNECTIVITY int\nCELL_TYPES 0\n")
            .as_bytes(),
    );
    leg(
        g,
        "counts_plus_sign",
        t("").replace("POINTS 4", "POINTS +4").as_bytes(),
    );
    leg(
        g,
        "value_forms",
        t("POINT_DATA 4\nSCALARS T float\nnan -inf .5 1.\n").as_bytes(),
    );
    leg(g, "binary", &legacy_binary(true));
    leg(g, "binary_double_points", &legacy_binary(false));
    leg(g, "binary_types", &legacy_binary_types());
    let b = legacy_binary(true);
    for tenth in 1..10 {
        leg(
            g,
            &format!("binary_cut_{tenth}"),
            &b[..b.len() * tenth / 10],
        );
    }
    let a = t("POINT_DATA 4\nSCALARS T float\n1 2 3 4\n");
    for tenth in 1..10 {
        leg(
            g,
            &format!("ascii_cut_{tenth}"),
            &a.as_bytes()[..a.len() * tenth / 10],
        );
    }
    leg(
        g,
        "structured_points",
        b"# vtk DataFile Version 3.0\nx\nASCII\nDATASET STRUCTURED_POINTS\nDIMENSIONS 2 2 2\n",
    );
    leg(g, "empty_file", b"");
    leg(g, "not_vtk", b"hello\n");
    leg(g, "only_magic", b"# vtk DataFile Version 3.0\n");
    leg(
        g,
        "bad_format_line",
        b"# vtk DataFile Version 3.0\nx\nXML\n",
    );
    leg(
        g,
        "no_dataset_word",
        b"# vtk DataFile Version 3.0\nx\nASCII\nDATASET\n",
    );
    for (name, from, to) in [
        ("no_points", "POINTS 4 float\n0 0 0 1 0 0 0 1 0 0 0 1\n", ""),
        ("no_cells", "CELLS 1 5\n4 0 1 2 3\n", ""),
        ("no_cell_types", "CELL_TYPES 1\n10\n", ""),
        (
            "types_count_differs",
            "CELL_TYPES 1\n10\n",
            "CELL_TYPES 2\n10 10\n",
        ),
        ("type_300", "CELL_TYPES 1\n10\n", "CELL_TYPES 1\n300\n"),
        ("points_count_missing", "POINTS 4 float", "POINTS"),
        ("points_count_word", "POINTS 4 float", "POINTS x float"),
        ("points_count_negative", "POINTS 4 float", "POINTS -4 float"),
        ("points_type_missing", "POINTS 4 float", "POINTS 4"),
        ("points_type_unknown", "POINTS 4 float", "POINTS 4 real"),
        (
            "points_count_max",
            "POINTS 4 float",
            "POINTS 18446744073709551615 float",
        ),
        (
            "points_count_1g",
            "POINTS 4 float",
            "POINTS 1000000000 float",
        ),
        ("points_count_more", "POINTS 4 float", "POINTS 5 float"),
        ("points_count_less", "POINTS 4 float", "POINTS 3 float"),
        ("points_not_number", "0 0 0 1 0 0", "0 0 z 1 0 0"),
        ("cells_count_huge", "CELLS 1 5", "CELLS 1000000000000 5"),
        ("cells_size_huge", "CELLS 1 5", "CELLS 1 1000000000000"),
        ("cells_size_large", "CELLS 1 5", "CELLS 1 6"),
        (
            "cells_unused_values",
            "CELLS 1 5\n4 0 1 2 3",
            "CELLS 1 5\n3 0 1 2 3",
        ),
        ("cells_entry_huge", "4 0 1 2 3", "99999999999999 0 1 2 3"),
        ("cells_entry_fraction", "4 0 1 2 3", "4 0 1 2 3.5"),
        ("cells_point_above_u32", "4 0 1 2 3", "4 0 1 2 4294967296"),
        ("cells_point_out_of_range", "4 0 1 2 3", "4 0 1 2 8"),
        (
            "unexpected_section",
            "CELL_TYPES 1\n10\n",
            "CELL_TYPES 1\n10\nWHAT 1\n",
        ),
    ] {
        let s = t("");
        assert!(s.contains(from), "{from}");
        leg(g, name, s.replace(from, to).as_bytes());
    }
    for (name, cells) in [
        ("offsets_no_type", "CELLS 2 4\nOFFSETS\n0 4\n"),
        (
            "offsets_no_connectivity",
            "CELLS 2 4\nOFFSETS int\n0 4\nCELL_TYPES 1\n10\n",
        ),
        (
            "offsets_not_from_zero",
            "CELLS 2 4\nOFFSETS int\n1 4\nCONNECTIVITY int\n0 1 2 3\n",
        ),
        (
            "offsets_wrong_end",
            "CELLS 2 4\nOFFSETS int\n0 3\nCONNECTIVITY int\n0 1 2 3\n",
        ),
        (
            "offsets_disordered",
            "CELLS 3 4\nOFFSETS int\n0 9 4\nCONNECTIVITY int\n0 1 2 3\n",
        ),
        (
            "offsets_negative",
            "CELLS 2 4\nOFFSETS int\n0 -4\nCONNECTIVITY int\n0 1 2 3\n",
        ),
        (
            "offsets_count_huge",
            "CELLS 1000000000000 4\nOFFSETS int\n0 4\n",
        ),
    ] {
        leg(
            g,
            name,
            format!("{HEAD}POINTS 4 float\n0 0 0 1 0 0 0 1 0 0 0 1\n{cells}").as_bytes(),
        );
    }
    for (name, sec) in [
        (
            "data_type_unknown",
            "POINT_DATA 4\nSCALARS T real\n1 2 3 4\n",
        ),
        ("scalars_no_name", "POINT_DATA 4\nSCALARS\n"),
        ("scalars_no_type", "POINT_DATA 4\nSCALARS T\n"),
        ("scalars_zero_comps", "POINT_DATA 4\nSCALARS T float 0\n"),
        (
            "scalars_huge_comps",
            "POINT_DATA 4\nSCALARS T float 18446744073709551615\n1\n",
        ),
        (
            "point_data_count_differs",
            "POINT_DATA 2\nSCALARS T float\n1 2\n",
        ),
        (
            "point_data_count_huge",
            "POINT_DATA 1000000000000\nSCALARS T float\n1 2\n",
        ),
        ("vectors_short", "POINT_DATA 4\nVECTORS v float\n1 2 3\n"),
        ("texture_no_dim", "POINT_DATA 4\nTEXTURE_COORDINATES t\n"),
        (
            "texture_dim_zero",
            "POINT_DATA 4\nTEXTURE_COORDINATES t 0 float\n",
        ),
        ("color_no_count", "POINT_DATA 4\nCOLOR_SCALARS c\n"),
        ("field_line_short", "POINT_DATA 4\nFIELD f 1\na 1 4\n"),
        ("field_zero_comps", "POINT_DATA 4\nFIELD f 1\na 0 4 int\n"),
        (
            "field_wrong_tuples",
            "POINT_DATA 4\nFIELD f 1\na 1 2 int\n1 2\n",
        ),
        (
            "field_tuples_huge",
            "POINT_DATA 4\nFIELD f 1\na 3 18446744073709551615 int\n1 2\n",
        ),
        (
            "field_arrays_huge",
            "POINT_DATA 4\nFIELD f 1000000000\na 1 4 int\n1 2 3 4\n",
        ),
        ("lookup_table_huge", "LOOKUP_TABLE t 18446744073709551615\n"),
        ("metadata_unterminated", "METADATA\nINFORMATION 0"),
        ("attribute_unknown", "POINT_DATA 4\nWHAT\n"),
    ] {
        leg(g, name, t(sec).as_bytes());
    }
}

fn series(g: &mut Golden) {
    let v = |t: &[f64]| grid_file("UnstructuredGrid", LE32, Mode::Ascii, &[tetra(t)]);
    let a = || v(&[1., 2., 3., 4.]);
    let b = || v(&[5., 6., 7., 8.]);
    let pvd = |sets: &str| {
        format!("<?xml version=\"1.0\"?>\n<VTKFile type=\"Collection\" version=\"0.1\">\n<Collection>\n{sets}\n</Collection>\n</VTKFile>\n").into_bytes()
    };
    let p = |g: &mut Golden, name: &str, body: Vec<u8>| {
        g.read(
            &format!("pvd/{name}"),
            &[
                ("run.pvd", body),
                ("a.vtu", a()),
                ("b.vtu", b()),
                ("sub/c.VTU", v(&[9., 9., 9., 9.])),
                (
                    "h.vtu",
                    grid_file("UnstructuredGrid", LE32, Mode::Ascii, &[hex()]),
                ),
                (
                    "o.vtu",
                    ascii(tetra(&[1., 2., 3., 4.]))
                        .replace("Name=\"T\"", "Name=\"Q\"")
                        .into_bytes(),
                ),
                ("l.vtk", format!("{HEAD}{TET}").into_bytes()),
                ("s.vtp", grid_file("PolyData", LE32, Mode::Ascii, &[vtp()])),
                ("bad.vtu", b"<a/>".to_vec()),
            ],
            "run.pvd",
        );
    };
    let ds = |t: &str, f: &str| format!("<DataSet timestep=\"{t}\" file=\"{f}\"/>");
    p(
        g,
        "order_and_parts",
        pvd(
            "<DataSet timestep=\"1\" part=\"0\" file=\"b.vtu\"/><DataSet timestep=\"0.5\" part=\" 0 \" file=\"a.vtu\"/><DataSet timestep=\"1\" part=\"1\" file=\"missing.vtu\"/>",
        ),
    );
    p(
        g,
        "equal_times_keep_order",
        pvd(&(ds("1", "b.vtu") + &ds("1", "a.vtu"))),
    );
    p(
        g,
        "negative_zero_first",
        pvd(&(ds("0", "b.vtu") + &ds("-0.0", "a.vtu"))),
    );
    p(g, "subfolder_and_uppercase", pvd(&ds(" 2 ", "sub/c.VTU")));
    p(
        g,
        "nested_datasets",
        pvd(&format!(
            "<Block>{}</Block>{}",
            ds("2", "b.vtu"),
            ds("1", "a.vtu")
        )),
    );
    p(
        g,
        "mixed_readers_same_mesh",
        pvd(&(ds("0", "a.vtu") + &ds("1", "l.vtk") + &ds("2", "o.vtu"))),
    );
    p(g, "vtp_step", pvd(&ds("3", "s.vtp")));
    p(
        g,
        "mesh_changes",
        pvd(&(ds("0", "a.vtu") + &ds("1", "h.vtu"))),
    );
    p(g, "missing_file", pvd(&ds("0", "nope.vtu")));
    p(g, "bad_step_file", pvd(&ds("0", "bad.vtu")));
    p(g, "bad_extension", pvd(&ds("0", "a.vtm")));
    p(g, "no_extension", pvd(&ds("0", "a")));
    p(g, "no_file", pvd("<DataSet timestep=\"0\"/>"));
    p(g, "no_timestep", pvd("<DataSet file=\"a.vtu\"/>"));
    p(g, "timestep_word", pvd(&ds("x", "a.vtu")));
    p(g, "timestep_nan", pvd(&ds("nan", "a.vtu")));
    p(g, "timestep_inf", pvd(&ds("1e999", "a.vtu")));
    p(g, "empty_collection", pvd(""));
    p(
        g,
        "only_other_parts",
        pvd("<DataSet timestep=\"0\" part=\"1\" file=\"a.vtu\"/>"),
    );
    p(g, "not_a_collection", a());
    p(g, "no_vtkfile", b"<a/>".to_vec());
    p(
        g,
        "broken_xml",
        b"<VTKFile type=\"Collection\"></x>".to_vec(),
    );

    let s = |g: &mut Golden, name: &str, body: &str| {
        g.read(
            &format!("series/{name}"),
            &[
                ("run.series", body.as_bytes().to_vec()),
                ("a.vtu", a()),
                ("b.vtu", b()),
            ],
            "run.series",
        );
    };
    let one = |time: &str| format!("{{\"files\":[{{\"name\":\"a.vtu\",\"time\":{time}}}]}}");
    s(
        g,
        "order",
        r#"{"file-series-version": "1.0", "files": [{"name": "b.vtu", "time": 2}, {"name": "a.vtu", "time": 1}]}"#,
    );
    s(g, "time_digits", &one("0.30000000000000004"));
    s(
        g,
        "time_long_digits",
        &one("123456789012345678901234567890e-20"),
    );
    s(g, "no_time", r#"{"files": [{"name": "a.vtu"}]}"#);
    s(g, "time_string", &one("\"1\""));
    s(g, "time_out_of_range", &one("1e999"));
    s(g, "no_name", r#"{"files": [{"time": 1}]}"#);
    s(
        g,
        "name_not_string",
        r#"{"files": [{"name": 3, "time": 1}]}"#,
    );
    s(g, "empty_list", r#"{"files": []}"#);
    s(g, "files_not_list", r#"{"files": {}}"#);
    s(g, "no_files", r#"[]"#);
    s(g, "not_json", "files");
    s(g, "truncated", r#"{"files": [{"name": "a.vtu""#);
    s(g, "too_deep", &"[".repeat(200));
    s(
        g,
        "vtm_entry",
        r#"{"files": [{"name": "a.vtm", "time": 1}]}"#,
    );
    g.read(
        "series/double_extension_vtm",
        &[(
            "run.vtm.series",
            b"{\"files\":[{\"name\":\"x.vtm\",\"time\":0}]}".to_vec(),
        )],
        "run.vtm.series",
    );
    g.read(
        "series/double_extension_vtu",
        &[("run.vtu.series", one("1").into_bytes()), ("a.vtu", a())],
        "run.vtu.series",
    );

    g.read(
        "dispatch/vtm",
        &[("x.vtm", b"<VTKFile/>".to_vec())],
        "x.vtm",
    );
    g.read("dispatch/unknown_xdmf", &[], "result.xdmf");
    g.read("dispatch/no_extension", &[], "result");
    g.read("dispatch/uppercase_vtu", &[("A.VTU", a())], "A.VTU");
    for ext in ["vtu", "vtk", "pvd", "series", "frd"] {
        g.read(
            &format!("dispatch/missing_{ext}"),
            &[],
            &format!("nope.{ext}"),
        );
    }
}

pub fn all(g: &mut Golden) {
    formats(g);
    text_quirks(g);
    lying(g);
    legacy(g);
    series(g);
}
