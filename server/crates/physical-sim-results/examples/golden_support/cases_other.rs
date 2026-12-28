//! CalculiX `.frd`, the JSON result format, CSV and STL.

use crate::support::{Golden, Recipe};
use physical_sim_results::Request;

fn e12(v: f64) -> String {
    let s = format!("{v:.5E}");
    let (mantissa, exp) = s.split_once('E').unwrap();
    let exp: i32 = exp.parse().unwrap();
    format!("{:>12}", format!("{mantissa}E{exp:+03}"))
}

fn node_block(width: usize, nodes: &[(u64, [f64; 3])]) -> String {
    let flag = if width == 10 { 1 } else { 0 };
    let mut out = format!("    2C{:>30}{:>6}\n", nodes.len(), flag);
    for (id, p) in nodes {
        out += &format!(" -1{id:>width$}{}{}{}\n", e12(p[0]), e12(p[1]), e12(p[2]));
    }
    out + " -3\n"
}

fn element_block(width: usize, elements: &[(u64, u32, Vec<u64>)]) -> String {
    let flag = if width == 10 { 1 } else { 0 };
    let per_line = if width == 10 { 8 } else { 15 };
    let mut out = format!("    3C{:>30}{:>6}\n", elements.len(), flag);
    for (id, kind, nodes) in elements {
        out += &format!(" -1{id:>width$}{kind:>5}{:>5}{:>5}\n", 0, 1);
        for chunk in nodes.chunks(per_line) {
            out += " -2";
            for n in chunk {
                out += &format!("{n:>width$}");
            }
            out += "\n";
        }
    }
    out + " -3\n"
}

fn step_line(step: u64, increment: u64) -> String {
    format!("    1PSTEP{:>30}{step:>12}{increment:>12}\n", 1)
}

fn result_block(
    width: usize,
    time: f64,
    name: &str,
    comps: &[&str],
    rows: &[(u64, Vec<f64>)],
) -> String {
    let mut out = format!(
        "  100CL  101 {time:<12.9}{:>10}                     0    1           1\n",
        rows.len()
    );
    out += &format!(" -4  {name:<8}{:>5}    1\n", comps.len());
    for c in comps {
        out += &format!(" -5  {c:<8}    1    2    0    0\n");
    }
    for (id, vals) in rows {
        for (i, chunk) in vals.chunks(6).enumerate() {
            out += &if i == 0 {
                format!(" -1{id:>width$}")
            } else {
                format!(" -2{:width$}", "")
            };
            for v in chunk {
                out += &e12(*v);
            }
            out += "\n";
        }
    }
    out + " -3\n"
}

fn frd(parts: &[String]) -> String {
    format!("    1C\n    1UUSER\n{} 9999\n", parts.concat())
}

fn cube() -> Vec<(u64, [f64; 3])> {
    crate::cases_vtk::CUBE_POINTS
        .chunks(3)
        .enumerate()
        .map(|(i, c)| ((i + 1) as u64, [c[0], c[1], c[2]]))
        .collect()
}

fn f(g: &mut Golden, name: &str, text: &str) {
    g.read(
        &format!("frd/{name}"),
        &[("in.frd", text.as_bytes().to_vec())],
        "in.frd",
    );
}

const DISP: [&str; 4] = ["D1", "D2", "D3", "ALL"];
const STRESS: [&str; 6] = ["SXX", "SYY", "SZZ", "SXY", "SYZ", "SZX"];

fn frd_cases(g: &mut Golden) {
    let elements = vec![(1, 1, (1..=8).collect::<Vec<u64>>())];
    let disp = |n: u64, k: f64| {
        vec![
            k * 0.01 * n as f64,
            k * 0.02 * n as f64,
            -k * 0.03 * n as f64,
        ]
    };
    let all: Vec<_> = (1..=8).map(|n| (n, disp(n, 1.0))).collect();
    let doubled: Vec<_> = (1..=8).map(|n| (n, disp(n, 2.0))).collect();
    let stress: Vec<_> = (1..=7).map(|n| (n, vec![n as f64; 6])).collect();
    let steps = frd(&[
        node_block(10, &cube()),
        element_block(10, &elements),
        step_line(1, 1),
        result_block(10, 0.5, "DISP", &DISP, &all),
        step_line(1, 1),
        result_block(10, 0.5, "STRESS", &STRESS, &stress),
        step_line(1, 2),
        result_block(10, 1.0, "DISP", &DISP, &doubled),
    ]);
    f(g, "two_steps_long", &steps);
    f(g, "crlf", &steps.replace('\n', "\r\n"));

    let nodes: Vec<(u64, [f64; 3])> = (1..=12).map(|n| (n, [n as f64, 0., 0.])).collect();
    let tets = vec![
        (1, 6, (1..=10).collect::<Vec<u64>>()),
        (2, 6, (3..=12).collect()),
    ];
    let rows: Vec<_> = (1..=12u64)
        .map(|n| (n, vec![-(n as f64), -2.0 * n as f64, -3.0 * n as f64]))
        .collect();
    f(
        g,
        "short_tet10_touching",
        &frd(&[
            node_block(5, &nodes),
            element_block(5, &tets),
            step_line(1, 1),
            result_block(5, 1.0, "DISP", &DISP, &rows),
        ]),
    );

    let four: Vec<(u64, [f64; 3])> = crate::cases_vtk::TET_POINTS
        .chunks(3)
        .enumerate()
        .map(|(i, c)| ((i + 1) as u64, [c[0], c[1], c[2]]))
        .collect();
    let tet = vec![(1, 3, vec![1, 2, 3, 4])];
    for width in [5, 10] {
        let rows: Vec<_> = (1..=4u64)
            .map(|n| (n, (1..=14).map(|c| (c * n) as f64).collect()))
            .collect();
        let comps: Vec<String> = (1..=14).map(|c| format!("C{c}")).collect();
        let comps: Vec<&str> = comps.iter().map(String::as_str).collect();
        f(
            g,
            &format!("fourteen_components_w{width}"),
            &frd(&[
                node_block(width, &four),
                element_block(width, &tet),
                step_line(1, 1),
                result_block(width, 1.0, "EQ", &comps, &rows),
            ]),
        );
    }

    // Every element type, each on its own nodes.
    let sizes = [8, 6, 4, 20, 15, 10, 3, 6, 4, 8, 2, 3];
    let total: u64 = sizes.iter().sum::<usize>() as u64;
    let nodes: Vec<(u64, [f64; 3])> = (1..=total)
        .map(|n| (n, [n as f64, (n % 7) as f64, (n % 5) as f64]))
        .collect();
    let mut next = 1;
    let mut els = Vec::new();
    for (i, &s) in sizes.iter().enumerate() {
        els.push((
            i as u64 + 1,
            i as u32 + 1,
            (next..next + s as u64).collect::<Vec<_>>(),
        ));
        next += s as u64;
    }
    f(
        g,
        "all_element_types",
        &frd(&[node_block(10, &nodes), element_block(10, &els)]),
    );
    f(
        g,
        "all_element_types_short",
        &frd(&[node_block(5, &nodes), element_block(5, &els)]),
    );

    let nodes = vec![
        (10, [0., 0., 0.]),
        (20, [1., 0., 0.]),
        (30, [0., 1., 0.]),
        (40, [0., 0., 1.]),
    ];
    let rows = vec![(30, vec![3., 0., 0.]), (10, vec![1., 0., 0.])];
    f(
        g,
        "sparse_ids",
        &frd(&[
            node_block(10, &nodes),
            element_block(10, &[(7, 3, vec![40, 10, 30, 20])]),
            step_line(1, 1),
            result_block(10, 1.0, "DISP", &DISP, &rows),
        ]),
    );

    let mesh = format!("{}{}", node_block(10, &four), element_block(10, &tet));
    let row = |v: f64| {
        (1..=4u64)
            .map(|n| (n, vec![v * n as f64]))
            .collect::<Vec<_>>()
    };
    f(g, "mesh_only", &frd(std::slice::from_ref(&mesh)));
    f(
        g,
        "same_name_replaces",
        &frd(&[
            mesh.clone(),
            step_line(1, 1),
            result_block(10, 1.0, "T", &["T"], &row(1.0)),
            result_block(10, 1.0, "U", &["U"], &row(2.0)),
            result_block(10, 1.0, "T", &["T"], &row(3.0)),
        ]),
    );
    f(
        g,
        "no_pstep_lines",
        &frd(&[
            mesh.clone(),
            result_block(10, 1.0, "T", &["T"], &row(1.0)),
            result_block(10, 2.0, "T", &["T"], &row(2.0)),
            result_block(10, 1.0, "T", &["T"], &row(3.0)),
        ]),
    );
    f(
        g,
        "step_changes_same_time",
        &frd(&[
            mesh.clone(),
            step_line(1, 1),
            result_block(10, 1.0, "T", &["T"], &row(1.0)),
            step_line(2, 1),
            result_block(10, 1.0, "T", &["T"], &row(2.0)),
        ]),
    );
    f(
        g,
        "only_all_component",
        &frd(&[
            mesh.clone(),
            step_line(1, 1),
            result_block(10, 1.0, "X", &["ALL"], &[]),
        ]),
    );
    f(
        g,
        "zero_components",
        &frd(&[
            mesh.clone(),
            step_line(1, 1),
            result_block(10, 1.0, "X", &[], &row(1.0)),
        ]),
    );
    f(g, "no_elements", &frd(&[node_block(10, &four)]));
    f(
        g,
        "empty_blocks",
        &frd(&[node_block(10, &[]), element_block(10, &[])]),
    );
    f(
        g,
        "two_node_blocks",
        &frd(&[node_block(10, &four), node_block(10, &[(9, [2., 2., 2.])])]),
    );
    f(
        g,
        "text_after_end",
        &format!("{}garbage\n", frd(std::slice::from_ref(&mesh))),
    );
    f(
        g,
        "unknown_lines_skipped",
        &frd(&["hello\n".into(), mesh.clone(), "    1PFOO 3\n".into()]),
    );
    f(
        g,
        "end_line_unpadded",
        "    2C                             0     1\n -3\n9999\n",
    );

    // Numbers.
    let node = |x: &str, y: &str, z: &str| {
        format!(
            "    2C                             1     1\n -1         1{x:>12}{y:>12}{z:>12}\n -3\n 9999\n"
        )
    };
    f(
        g,
        "fortran_exponent",
        &node("1.00000+100", "-6.16655-104", "2.0"),
    );
    f(g, "number_forms", &node("nan", "-inf", ".5"));
    f(
        g,
        "number_bad",
        &node("0.00000E+00", "0.00000E+00", "0.0000XE+00"),
    );
    f(g, "number_empty", &node("", "0", "0"));
    f(g, "number_leading_sign_only", &node("+x", "0", "0"));
    f(g, "number_double_sign", &node("1.0-+5", "0", "0"));

    // Errors.
    let ok = frd(std::slice::from_ref(&mesh));
    for (name, from, to) in [
        (
            "binary",
            "    2C                             4     1",
            "    2C                             4     2",
        ),
        (
            "flag_unknown",
            "    2C                             4     1",
            "    2C                             4     7",
        ),
        (
            "header_no_numbers",
            "    2C                             4     1",
            "    2C  x y",
        ),
        (
            "header_one_token",
            "    2C                             4     1",
            "    2C",
        ),
        (
            "node_count_wrong",
            "    2C                             4     1",
            "    2C                             5     1",
        ),
        (
            "node_count_huge",
            "    2C                             4     1",
            "    2C                 999999999999     1",
        ),
        (
            "element_count_wrong",
            "    3C                             1     1",
            "    3C                             2     1",
        ),
        ("node_line_marker", " -1         2", " -9         2"),
        ("node_no_id", " -1         2", " -1         x"),
        ("node_listed_twice", " -1         2", " -1         1"),
        (
            "element_line_marker",
            " -1         1    3",
            " -7         1    3",
        ),
        (
            "element_no_type",
            " -1         1    3",
            " -1         1    x",
        ),
        (
            "element_type_unknown",
            " -1         1    3",
            " -1         1   17",
        ),
        (
            "element_node_missing",
            " -2         1         2",
            " -2         1        99",
        ),
        (
            "element_node_word",
            " -2         1         2",
            " -2         1         x",
        ),
        (
            "element_too_few_nodes",
            " -2         1         2         3         4\n",
            " -2         1         2\n",
        ),
        (
            "element_nodes_two_lines",
            " -2         1         2         3         4\n",
            " -2         1         2\n -2         3         4\n",
        ),
        ("no_node_block", "    2C", "    9C"),
    ] {
        assert!(ok.contains(from), "{name}");
        f(g, name, &ok.replace(from, to));
    }
    let res = frd(&[
        mesh.clone(),
        step_line(1, 1),
        result_block(
            10,
            1.0,
            "DISP",
            &DISP,
            &(1..=4u64)
                .map(|n| (n, vec![1., 2., 3.]))
                .collect::<Vec<_>>(),
        ),
    ]);
    for (name, from, to) in [
        ("result_no_time", "  100CL  101 1.000000000", "  100CL"),
        ("result_no_name_line", " -4  DISP", " -7  DISP"),
        ("result_no_component_count", "DISP        4    1", "DISP"),
        (
            "result_count_huge",
            "DISP        4    1",
            "DISP    1000000000    1",
        ),
        ("result_bad_component_line", " -5  D2", " -7  D2"),
        (
            "result_bad_value_line",
            " -1         2 1.00000E+00 2.00000E+00",
            " -7         2 1.00000E+00 2.00000E+00",
        ),
        (
            "result_unknown_node",
            " -1         2 1.00000E+00 2.00000E+00",
            " -1        77 1.00000E+00 2.00000E+00",
        ),
        (
            "result_value_short",
            " 2.00000E+00 3.00000E+00\n -1         2",
            " 2.00000E+00\n -1         2",
        ),
        (
            "result_name_non_ascii",
            "DISP        4",
            "D\u{e9}SPLAC\u{e9} 4",
        ),
    ] {
        assert!(res.contains(from), "{name}");
        f(g, name, &res.replace(from, to));
    }
    let early = frd(&[result_block(10, 1.0, "DISP", &DISP, &[]), mesh.clone()]);
    f(g, "result_before_nodes", &early);
    f(
        g,
        "nodes_after_results",
        &format!(
            "{}{}",
            res.replace(" 9999\n", ""),
            node_block(10, &[(9, [0.; 3])]) + " 9999\n"
        ),
    );
    let cont = frd(&[
        mesh.clone(),
        step_line(1, 1),
        result_block(
            10,
            1.0,
            "EQ",
            &["a", "b", "c", "d", "e", "f", "g"],
            &[(1, vec![1.; 7])],
        ),
    ]);
    f(
        g,
        "continuation_missing",
        &cont.replace(" -2           1.00000E+00\n", ""),
    );
    f(g, "no_end_line", res.replace(" 9999\n", "").as_str());
    f(g, "empty_file", "");
    for tenth in 1..10 {
        f(g, &format!("cut_{tenth}"), &res[..res.len() * tenth / 10]);
    }
    g.read(
        "frd/bytes_not_text",
        &[("in.frd", vec![0xff, 0xfe, 0x00, 0x9c, b'\n', 0xff, 0x80])],
        "in.frd",
    );

    let cantilever = include_bytes!("../../tests/fixtures/frd/cantilever.frd").to_vec();
    g.read(
        "frd/cantilever",
        &[("cantilever.frd", cantilever.clone())],
        "cantilever.frd",
    );
}

fn json_case(g: &mut Golden, name: &str, body: &str) {
    g.convert(
        &format!("native_json/{name}"),
        &[
            ("r.json", body.as_bytes().to_vec()),
            ("arm.stl", STL.as_bytes().to_vec()),
            (
                "sub/b.stl",
                binary_stl(1, &[1., 2., 2., 0., 0., 0., 0., 1., 0.]),
            ),
            ("bad.stl", b"solid x\nendsolid\n".to_vec()),
        ],
        Request::new("r.json"),
    );
}

const STL: &str = "solid a\nfacet normal 0 0 1\nouter loop\nvertex 0 0 0\nvertex 1 0 0\nvertex 0 1 0\nendloop\nendfacet\nendsolid\n";
const HEAD: &str = r#""format":"physical-sim-result","version":1"#;

fn native_cases(g: &mut Golden) {
    json_case(
        g,
        "motion",
        &format!(
            r#"{{{HEAD},"times":[0,0.5],
        "bodies":[{{"name":"box","shape":{{"type":"box","size":[1,2,3]}},"poses":[[0,0,0,2,0,0,0],[1,0,0,1,0,0,0]]}},
                  {{"name":"arm","shape":{{"type":"mesh","path":"arm.stl"}},"poses":[[0,0,0,1,0,0,0],[0,0,1,1,0,0,0]]}}],
        "particles":[{{"name":"sand","radius":0.01,"positions":[[0,0,0,1,1,1],[0,0,1,1,1,2]]}}],
        "series":[{{"name":"height","x_label":"time","x_unit":"s","y_label":"z","y_unit":"m","x":[0,0.5],"y":[0,1]}}]}}"#
        ),
    );
    json_case(
        g,
        "every_shape",
        &format!(
            r#"{{{HEAD},"time_unit":"ms","bodies":[
        {{"name":"b","shape":{{"type":"box","size":[0.1,0.2,0.3]}},"poses":[[10,0,0,0.5,0.5,0.5,0.5]]}},
        {{"name":"s","shape":{{"type":"sphere","radius":0.7}},"poses":[[0,10,0,1,2,3,4]]}},
        {{"name":"c","shape":{{"type":"capsule","radius":0.3,"length":0}},"poses":[[0,0,10,-1,0,0,0]]}},
        {{"name":"y","shape":{{"type":"cylinder","radius":0.3,"length":2.2}},"poses":[[-5.123456789,0.1,0.2,1e-6,0,0,0]]}},
        {{"name":"m","shape":{{"type":"mesh","path":"./sub/b.stl"}},"poses":[[1,1,1,0,1,0,0]]}}]}}"#
        ),
    );
    let series =
        |x: &str, y: &str| format!(r#"{{"name":"f","x_label":"a","y_label":"b","x":{x},"y":{y}}}"#);
    json_case(
        g,
        "series_only_no_units",
        &format!(r#"{{{HEAD},"series":[{}]}}"#, series("[1,2,3]", "[4,5,6]")),
    );
    json_case(
        g,
        "float_parsing",
        &format!(
            r#"{{{HEAD},"series":[{}]}}"#,
            series(
                "[0.30000000000000004,0.1,1e23,123456789012345678901234567890,9007199254740993,1.7976931348623157e308,5e-324,2.2250738585072011e-308]",
                "[-0.0,-0,100,1e16,1e-7,0.000001,18446744073709551615,-9223372036854775808]"
            )
        ),
    );
    json_case(
        g,
        "particles_empty",
        &format!(r#"{{{HEAD},"particles":[{{"name":"p","radius":1,"positions":[[]]}}]}}"#),
    );
    json_case(
        g,
        "particles_huge_value",
        &format!(r#"{{{HEAD},"particles":[{{"name":"p","radius":1,"positions":[[1e39,0,0]]}}]}}"#),
    );
    json_case(
        g,
        "times_not_increasing",
        &format!(
            r#"{{{HEAD},"times":[5,1,1],"series":[{}]}}"#,
            series("[1]", "[1]")
        ),
    );
    let body = |shape: &str, poses: &str| {
        format!(r#"{{{HEAD},"bodies":[{{"name":"b","shape":{shape},"poses":{poses}}}]}}"#)
    };
    let p1 = "[[0,0,0,1,0,0,0]]";
    let sphere = r#"{"type":"sphere","radius":1}"#;
    for (name, shape) in [
        ("box_zero", r#"{"type":"box","size":[1,0,1]}"#),
        ("sphere_negative", r#"{"type":"sphere","radius":-1}"#),
        (
            "capsule_negative_length",
            r#"{"type":"capsule","radius":1,"length":-1}"#,
        ),
        (
            "capsule_zero_radius",
            r#"{"type":"capsule","radius":0,"length":1}"#,
        ),
        (
            "cylinder_zero_length",
            r#"{"type":"cylinder","radius":1,"length":0}"#,
        ),
        ("shape_unknown", r#"{"type":"cone","radius":1}"#),
        ("shape_no_type", r#"{"radius":1}"#),
        ("shape_extra_key", r#"{"type":"sphere","radius":1,"x":1}"#),
        ("shape_box_short", r#"{"type":"box","size":[1,1]}"#),
        ("mesh_parent", r#"{"type":"mesh","path":"../x.stl"}"#),
        (
            "mesh_parent_inside",
            r#"{"type":"mesh","path":"sub/../arm.stl"}"#,
        ),
        ("mesh_absolute", r#"{"type":"mesh","path":"/etc/x.stl"}"#),
        ("mesh_missing", r#"{"type":"mesh","path":"nope.stl"}"#),
        ("mesh_bad", r#"{"type":"mesh","path":"bad.stl"}"#),
    ] {
        json_case(g, name, &body(shape, p1));
    }
    for (name, poses) in [
        ("quaternion_zero", "[[0,0,0,0,0,0,0]]"),
        ("quaternion_tiny", "[[0,0,0,1e-13,0,0,0]]"),
        ("quaternion_overflow", "[[0,0,0,1e200,0,0,0]]"),
        ("pose_six", "[[0,0,0,1,0,0]]"),
        ("pose_eight", "[[0,0,0,1,0,0,0,0]]"),
        ("pose_null", "[[null,0,0,1,0,0,0]]"),
        ("poses_two_for_one", "[[0,0,0,1,0,0,0],[0,0,0,1,0,0,0]]"),
        ("poses_none", "[]"),
    ] {
        json_case(g, name, &body(sphere, poses));
    }
    let part = |radius: &str, pos: &str| {
        format!(r#"{{{HEAD},"particles":[{{"name":"p","radius":{radius},"positions":{pos}}}]}}"#)
    };
    json_case(g, "particles_not_triples", &part("1", "[[1,2]]"));
    json_case(
        g,
        "particles_steps_differ",
        &format!(
            r#"{{{HEAD},"times":[0,1],"particles":[{{"name":"p","radius":1,"positions":[[1,2,3],[1,2,3,4,5,6]]}}]}}"#
        ),
    );
    json_case(g, "particles_step_count", &part("1", "[[1,2,3],[1,2,3]]"));
    json_case(g, "particles_radius_zero", &part("0", "[[1,2,3]]"));
    json_case(g, "particles_radius_string", &part("\"1\"", "[[1,2,3]]"));
    for (name, s) in [
        ("series_lengths", series("[1,2]", "[1]")),
        ("series_empty", series("[]", "[]")),
        (
            "series_missing_label",
            r#"{"name":"f","x_label":"a","x":[1],"y":[1]}"#.to_string(),
        ),
        (
            "series_extra_key_ignored",
            r#"{"name":"f","x_label":"a","y_label":"b","x":[1],"y":[1],"color":"red"}"#.to_string(),
        ),
        ("series_seventeen", vec![series("[1]", "[1]"); 17].join(",")),
        ("series_sixteen", vec![series("[1]", "[1]"); 16].join(",")),
    ] {
        json_case(g, name, &format!(r#"{{{HEAD},"series":[{s}]}}"#));
    }
    let bodies = |n: usize| {
        let b = format!(r#"{{"name":"b","shape":{sphere},"poses":{p1}}}"#);
        format!(r#"{{{HEAD},"bodies":[{}]}}"#, vec![b; n].join(","))
    };
    json_case(g, "bodies_257", &bodies(257));
    for (name, doc) in [
        ("format_wrong", r#"{"format":"x","version":1}"#.to_string()),
        (
            "version_2",
            r#"{"format":"physical-sim-result","version":2}"#.to_string(),
        ),
        (
            "version_float",
            r#"{"format":"physical-sim-result","version":1.0}"#.to_string(),
        ),
        (
            "version_negative",
            r#"{"format":"physical-sim-result","version":-1}"#.to_string(),
        ),
        ("no_format", r#"{"version":1}"#.to_string()),
        (
            "no_version",
            r#"{"format":"physical-sim-result"}"#.to_string(),
        ),
        ("nothing", format!("{{{HEAD}}}")),
        ("unknown_key", format!(r#"{{{HEAD},"surprise":1}}"#)),
        ("duplicate_key", format!(r#"{{{HEAD},"version":1}}"#)),
        ("times_null_value", format!(r#"{{{HEAD},"times":[null]}}"#)),
        (
            "times_out_of_range",
            format!(r#"{{{HEAD},"times":[1e999]}}"#),
        ),
        (
            "time_unit_null",
            format!(
                r#"{{{HEAD},"time_unit":null,"series":[{}]}}"#,
                series("[1]", "[1]")
            ),
        ),
        ("bodies_null", format!(r#"{{{HEAD},"bodies":null}}"#)),
        ("nan_literal", format!(r#"{{{HEAD},"times":[NaN]}}"#)),
        ("trailing_comma", format!(r#"{{{HEAD},}}"#)),
        ("trailing_text", format!(r#"{{{HEAD}}} x"#)),
        ("not_json", "hello".to_string()),
        ("empty", String::new()),
        ("top_array", "[]".to_string()),
        ("truncated", format!("{{{HEAD},\"series\":[")),
    ] {
        json_case(g, name, &doc);
    }
    g.convert("native_json/missing_file", &[], Request::new("nope.json"));
    g.convert(
        "native_json/uppercase_extension",
        &[(
            "R.JSON",
            format!(r#"{{{HEAD},"series":[{}]}}"#, series("[1]", "[2]")).into_bytes(),
        )],
        Request::new("R.JSON"),
    );

    // Limits, from generated files.
    let part_head = |n: &str| format!(r#"{{"name":"{n}","radius":1,"positions":[["#);
    g.convert_recipe(
        "native_json/particles_over_limit",
        Recipe {
            file: "r.json",
            parts: vec![
                (format!("{{{HEAD},\"particles\":[{}", part_head("p")), 1),
                ("0,0,0,".into(), 500_000),
                ("0,0,0]]}]}".into(), 1),
            ],
        },
        Request::new("r.json"),
    );
    let mut parts = vec![(format!("{{{HEAD},\"particles\":["), 1)];
    for i in 0..5 {
        parts.push((part_head("p"), 1));
        parts.push(("0,0,0,".into(), 400_000));
        parts.push((format!("0,0,0]]}}{}", if i < 4 { "," } else { "]}" }), 1));
    }
    g.convert_recipe(
        "native_json/too_many_numbers",
        Recipe {
            file: "r.json",
            parts,
        },
        Request::new("r.json"),
    );
    // Page packing: chunks split at 150000 numbers.
    g.convert_layout(
        "pages/particles_split",
        Recipe {
            file: "r.json",
            parts: vec![
                (format!("{{{HEAD},\"particles\":[{}", part_head("a")), 1),
                ("0,0,0,".into(), 60_000),
                ("0,0,0]]},".into(), 1),
                (part_head("b"), 1),
                ("1,1,1,".into(), 39_999),
                ("1,1,1]]},".into(), 1),
                (part_head("c"), 1),
                ("2,2,2]]}".into(), 1),
                (
                    ",{\"name\":\"d\",\"radius\":1,\"positions\":[[]]}]}".into(),
                    1,
                ),
            ],
        },
        Request::new("r.json"),
    );
    g.convert_layout(
        "pages/exactly_one_page",
        Recipe {
            file: "r.json",
            parts: vec![
                (format!("{{{HEAD},\"particles\":[{}", part_head("a")), 1),
                ("0,0,0,".into(), 49_999),
                ("0,0,0]]}]}".into(), 1),
            ],
        },
        Request::new("r.json"),
    );
}

fn csv(g: &mut Golden, name: &str, body: &[u8]) {
    g.convert(
        &format!("csv/{name}"),
        &[("f.csv", body.to_vec())],
        Request::new("f.csv"),
    );
}

fn csv_cases(g: &mut Golden) {
    for (name, body) in [
        (
            "semicolon_units_comment",
            "# from the run\ndisplacement [mm];force [N];stiff [N/mm]\n0;0;0\n1;10;10\n",
        ),
        ("comma", "t [s],h [m]\n0,1\n0.5,2\n"),
        ("tab", "t\ta b\tc\n0\t1\t2\n"),
        (
            "crlf_blank_lines",
            "\r\n  x , y  \r\n\r\n 1 , 2 \r\n#c\r\n  # c\r\n3,4\r\n\r\n",
        ),
        ("quotes", "\"x [s]\",\"y [N]\"\n1,2\n"),
        ("quoted_values", "x,y\n\"1\",2\n"),
        ("quoted_separator", "\"a,b\",y\n1,2\n"),
        (
            "brackets_weird",
            "x],a [b] [c],] [,[u],n [ ] tail\n1,2,3,4,5\n",
        ),
        ("sep_tie_semicolon_beats_comma", "a,b;c\n1,2;3\n"),
        ("sep_tie_tab_beats_all", "a,b;c\td\n1\t2\n"),
        ("sep_majority_comma", "a,b,c;d\n1,2,3\n"),
        ("number_forms", "x,y\nnan,inf\n-Infinity,+.5\n1.,1E3\n"),
        ("number_hex", "x,y\n0x1,2\n"),
        ("number_empty_cell", "x,y\n1,\n"),
        ("number_decimal_comma", "x;y\n1,5;2\n"),
        ("not_a_number", "x,y\n1,a\n"),
        ("too_few_cells", "x,y\n1,2\n\n#c\n3\n"),
        ("too_many_cells", "x,y\n1,2,3\n"),
        ("trailing_separator", "x,y,\n1,2,\n"),
        ("one_column", "x\n1\n"),
        ("empty", ""),
        ("only_comments", "# a\n\n# b\n"),
        ("header_only", "x,y\n"),
        (
            "seventeen_columns",
            "x,a,b,c,d,e,f,g,h,i,j,k,l,m,n,o,p,q\n1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1\n",
        ),
        (
            "sixteen_columns",
            "x,a,b,c,d,e,f,g,h,i,j,k,l,m,n,o,p\n1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1\n",
        ),
        ("duplicate_names", "x,y,y\n1,2,3\n"),
        (
            "unicode_header",
            "temps [°C],force\u{a0}[N]\n1,\u{a0}2\u{a0}\n",
        ),
        ("old_mac_line_ends", "x,y\r1,2\r"),
        ("indented_comment", "x,y\n   # c\n1,2\n"),
        (
            "float_digits",
            "x,y\n0.30000000000000004,123456789012345678901234567890\n5e-324,1e400\n",
        ),
    ] {
        csv(g, name, body.as_bytes());
    }
    csv(g, "bom", b"\xef\xbb\xbfx,y\n1,2\n");
    csv(g, "not_utf8", b"x,y\n\xff,2\n");
    g.convert("csv/missing_file", &[], Request::new("nope.csv"));
    g.convert_recipe(
        "csv/points_over_limit",
        Recipe {
            file: "f.csv",
            parts: vec![("x,y\n".into(), 1), ("0,0\n".into(), 200_001)],
        },
        Request::new("f.csv"),
    );
}

fn binary_stl(count: u32, v: &[f32]) -> Vec<u8> {
    let mut b = vec![0u8; 80];
    b.extend_from_slice(&count.to_le_bytes());
    for t in v.chunks(9) {
        b.extend_from_slice(&[0u8; 12]);
        for x in t {
            b.extend_from_slice(&x.to_le_bytes());
        }
        b.extend_from_slice(&[0u8; 2]);
    }
    b
}

fn stl_cases(g: &mut Golden) {
    let tri = [0f32, 0., 0., 1., 0., 0., 0., 1., 0.];
    let s = |g: &mut Golden, name: &str, bytes: Vec<u8>| {
        g.stl(
            &format!("stl/{name}"),
            &[("part.v2.stl", bytes)],
            "part.v2.stl",
        );
    };
    s(g, "binary", binary_stl(1, &tri));
    s(
        g,
        "binary_two",
        binary_stl(
            2,
            &[tri, [0.1, -0.2, 3e10, 1e-10, 2., 3., 4., 5., 6.]].concat(),
        ),
    );
    s(g, "binary_empty", binary_stl(0, &[]));
    s(g, "binary_count_lies", binary_stl(1000, &tri));
    s(g, "binary_count_max", binary_stl(u32::MAX, &tri));
    s(
        g,
        "binary_nan",
        binary_stl(1, &[f32::NAN, 0., 0., 1., 0., 0., 0., 1., 0.]),
    );
    s(g, "binary_truncated", binary_stl(1, &tri)[..100].to_vec());
    s(g, "ascii", STL.as_bytes().to_vec());
    s(
        g,
        "ascii_free_form",
        b"vertex 0.1 1e3 -2 junk\n  vertex +1 .5 5.\nfoo vertex 9 9 9\nvertex 0 0 1\n".to_vec(),
    );
    s(
        g,
        "ascii_inf",
        STL.replace("vertex 1 0 0", "vertex inf 0 0").into_bytes(),
    );
    s(
        g,
        "ascii_overflow_f32",
        STL.replace("vertex 1 0 0", "vertex 1e39 0 0").into_bytes(),
    );
    s(
        g,
        "ascii_short_vertex",
        STL.replace("vertex 1 0 0", "vertex 1 0").into_bytes(),
    );
    s(
        g,
        "ascii_two_vertices",
        b"vertex 0 0 0\nvertex 1 0 0\n".to_vec(),
    );
    s(g, "empty", Vec::new());
    g.stl("stl/missing", &[], "nope.stl");
}

pub fn all(g: &mut Golden) {
    frd_cases(g);
    native_cases(g);
    csv_cases(g);
    stl_cases(g);
}
