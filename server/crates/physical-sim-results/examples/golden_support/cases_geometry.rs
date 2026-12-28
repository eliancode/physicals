//! Surfaces, line strips, cuts, streamlines, field math and the conversion of meshes to the card's result.

use crate::cases_vtk::{self as v, Mode, Named, Piece, named};
use crate::support::{Golden, dataset_json, error_json, num, nums, points};
use physical_sim_results::convert::{pick_steps, read_dataset};
use physical_sim_results::cut::{StreamOptions, plane_section, seeds_on_line, streamlines};
use physical_sim_results::mesh::{boundary_surface, cell_to_point, line_strips, principal, scalar};
use physical_sim_results::{
    Array, Component, Dataset, FieldRequest, Plane, Request, StreamRequest,
};
use serde_json::{Value, json};
use std::path::Path;

type P = [f64; 3];

fn vtu(
    points: &[P],
    cells: &[(u8, Vec<u32>)],
    point_data: Vec<Named>,
    cell_data: Vec<Named>,
) -> Vec<u8> {
    let mut conn = Vec::new();
    let mut off = Vec::new();
    let mut types = Vec::new();
    for (t, ids) in cells {
        conn.extend(ids.iter().map(|&i| f64::from(i)));
        off.push(conn.len() as f64);
        types.push(f64::from(*t));
    }
    let piece = Piece {
        points: points.concat(),
        cells: v::cells(&conn, &off, &types),
        point_data,
        cell_data,
        ..Default::default()
    };
    v::grid_file("UnstructuredGrid", v::LE32, Mode::Ascii, &[piece])
}

fn bare(points: &[P], cells: &[(u8, Vec<u32>)]) -> Vec<u8> {
    vtu(points, cells, vec![], vec![])
}

const CUBE: [P; 8] = [
    [0., 0., 0.],
    [1., 0., 0.],
    [1., 1., 0.],
    [0., 1., 0.],
    [0., 0., 1.],
    [1., 0., 1.],
    [1., 1., 1.],
    [0., 1., 1.],
];

fn hex_box(n: [usize; 3], size: P) -> (Vec<P>, Vec<(u8, Vec<u32>)>) {
    let id = |i: usize, j: usize, k: usize| (i + (n[0] + 1) * (j + (n[1] + 1) * k)) as u32;
    let mut pts = Vec::new();
    for k in 0..=n[2] {
        for j in 0..=n[1] {
            for i in 0..=n[0] {
                pts.push([
                    size[0] * i as f64 / n[0] as f64,
                    size[1] * j as f64 / n[1] as f64,
                    size[2] * k as f64 / n[2] as f64,
                ]);
            }
        }
    }
    let mut cells = Vec::new();
    for k in 0..n[2] {
        for j in 0..n[1] {
            for i in 0..n[0] {
                cells.push((
                    12,
                    vec![
                        id(i, j, k),
                        id(i + 1, j, k),
                        id(i + 1, j + 1, k),
                        id(i, j + 1, k),
                        id(i, j, k + 1),
                        id(i + 1, j, k + 1),
                        id(i + 1, j + 1, k + 1),
                        id(i, j + 1, k + 1),
                    ],
                ));
            }
        }
    }
    (pts, cells)
}

fn hexes_to_tets(cells: &[(u8, Vec<u32>)]) -> Vec<(u8, Vec<u32>)> {
    cells
        .iter()
        .flat_map(|(_, c)| {
            [
                [0, 1, 2, 6],
                [0, 2, 3, 6],
                [0, 3, 7, 6],
                [0, 7, 4, 6],
                [0, 4, 5, 6],
                [0, 5, 1, 6],
            ]
            .map(|t: [usize; 4]| (10u8, t.map(|i| c[i]).to_vec()))
        })
        .collect()
}

/// Six tetrahedra around the diagonal of a cube whose points are numbered x + 2y + 4z.
fn six_tets() -> (Vec<P>, Vec<(u8, Vec<u32>)>) {
    let pts: Vec<P> = (0..8)
        .map(|k| [(k & 1) as f64, ((k >> 1) & 1) as f64, ((k >> 2) & 1) as f64])
        .collect();
    let cells = [
        [0, 1, 3, 7],
        [0, 5, 1, 7],
        [0, 3, 2, 7],
        [0, 2, 6, 7],
        [0, 4, 5, 7],
        [0, 6, 4, 7],
    ]
    .map(|c| (10u8, c.to_vec()))
    .to_vec();
    (pts, cells)
}

/// One cell of every type the crate knows (and one it does not), each on its own points, spread along x.
fn every_type() -> (Vec<P>, Vec<(u8, Vec<u32>)>) {
    let tet: [P; 4] = [[0., 0., 0.], [1., 0., 0.], [0., 1., 0.], [0., 0., 1.]];
    let tri: [P; 3] = [[0., 0., 0.], [1., 0., 0.], [0., 1., 0.]];
    let quad: [P; 4] = [[0., 0., 0.], [1., 0., 0.], [1., 1., 0.], [0., 1., 0.]];
    let pixel: [P; 4] = [[0., 0., 0.], [1., 0., 0.], [0., 1., 0.], [1., 1., 0.]];
    let voxel: [P; 8] = [
        [0., 0., 0.],
        [1., 0., 0.],
        [0., 1., 0.],
        [1., 1., 0.],
        [0., 0., 1.],
        [1., 0., 1.],
        [0., 1., 1.],
        [1., 1., 1.],
    ];
    let wedge: [P; 6] = [
        [0., 0., 0.],
        [1., 0., 0.],
        [0., 1., 0.],
        [0., 0., 1.],
        [1., 0., 1.],
        [0., 1., 1.],
    ];
    let pyr: [P; 5] = [
        [0., 0., 0.],
        [1., 0., 0.],
        [1., 1., 0.],
        [0., 1., 0.],
        [0.5, 0.5, 1.],
    ];
    let strip: [P; 5] = [
        [0., 0., 0.],
        [1., 0., 0.],
        [0., 1., 0.],
        [1., 1., 0.],
        [0., 2., 0.],
    ];
    let penta: [P; 5] = [
        [0., 0., 0.],
        [1., 0., 0.],
        [1.5, 1., 0.],
        [0.5, 1.5, 0.],
        [-0.5, 1., 0.],
    ];
    // Corner points followed by `extra` more nodes, which drawing ignores.
    let with = |c: &[P], total: usize| -> Vec<P> {
        let mut v = c.to_vec();
        while v.len() < total {
            let i = v.len() - c.len();
            v.push([0.5 + 0.01 * i as f64, 0.25, 0.125]);
        }
        v
    };
    let shapes: Vec<(u8, Vec<P>)> = vec![
        (1, tri[..1].to_vec()),
        (2, tri.to_vec()),
        (3, tri[..2].to_vec()),
        (4, quad.to_vec()),
        (5, tri.to_vec()),
        (6, strip.to_vec()),
        (7, penta.to_vec()),
        (8, pixel.to_vec()),
        (9, quad.to_vec()),
        (10, tet.to_vec()),
        (11, voxel.to_vec()),
        (12, CUBE.to_vec()),
        (13, wedge.to_vec()),
        (14, pyr.to_vec()),
        (21, with(&tri[..2], 3)),
        (22, with(&tri, 6)),
        (23, with(&quad, 8)),
        (24, with(&tet, 10)),
        (25, with(&CUBE, 20)),
        (26, with(&wedge, 15)),
        (27, with(&pyr, 13)),
        (28, with(&quad, 9)),
        (29, with(&CUBE, 27)),
        (99, tet.to_vec()),
    ];
    let mut pts = Vec::new();
    let mut cells = Vec::new();
    for (k, (t, s)) in shapes.into_iter().enumerate() {
        let base = pts.len() as u32;
        cells.push((t, (base..base + s.len() as u32).collect()));
        pts.extend(s.into_iter().map(|p| [p[0] + 3.0 * k as f64, p[1], p[2]]));
    }
    (pts, cells)
}

fn mesh_files() -> Vec<(&'static str, Vec<u8>)> {
    let mut out = Vec::new();
    let mut add = |n: &'static str, b: Vec<u8>| out.push((n, b));
    let one = |p: &[P], t: u8| bare(p, &[(t, (0..p.len() as u32).collect())]);
    add("hex", one(&CUBE, 12));
    let mut two = CUBE.to_vec();
    two.extend([[2., 0., 0.], [2., 1., 0.], [2., 0., 1.], [2., 1., 1.]]);
    add(
        "two_hexes",
        bare(
            &two,
            &[(12, (0..8).collect()), (12, vec![1, 8, 9, 2, 5, 10, 11, 6])],
        ),
    );
    let (p, c) = six_tets();
    add("six_tets", bare(&p, &c));
    add(
        "tet",
        one(
            &[[0., 0., 0.], [1., 0., 0.], [0., 1., 0.], [0., 0., 1.]],
            10,
        ),
    );
    add(
        "wedge",
        one(
            &[
                [0., 0., 0.],
                [1., 0., 0.],
                [0., 1., 0.],
                [0., 0., 1.],
                [1., 0., 1.],
                [0., 1., 1.],
            ],
            13,
        ),
    );
    add(
        "pyramid",
        one(
            &[
                [0., 0., 0.],
                [1., 0., 0.],
                [1., 1., 0.],
                [0., 1., 0.],
                [0.5, 0.5, 1.],
            ],
            14,
        ),
    );
    add(
        "voxel",
        one(
            &[
                [0., 0., 0.],
                [1., 0., 0.],
                [0., 1., 0.],
                [1., 1., 0.],
                [0., 0., 1.],
                [1., 0., 1.],
                [0., 1., 1.],
                [1., 1., 1.],
            ],
            11,
        ),
    );
    let mut quad_tet = vec![[0., 0., 0.], [1., 0., 0.], [0., 1., 0.], [0., 0., 1.]];
    for (a, b) in [(0, 1), (1, 2), (0, 2), (0, 3), (1, 3), (2, 3)] {
        let (p, q): (P, P) = (quad_tet[a], quad_tet[b]);
        quad_tet.push([
            (p[0] + q[0]) / 2.0,
            (p[1] + q[1]) / 2.0,
            (p[2] + q[2]) / 2.0,
        ]);
    }
    add("quadratic_tet", one(&quad_tet, 24));
    let mut patch = CUBE.to_vec();
    patch.extend([[5., 0., 0.], [6., 0., 0.], [6., 1., 0.], [5., 1., 0.]]);
    add(
        "duplicated_patch",
        bare(
            &patch,
            &[
                (12, (0..8).collect()),
                (9, vec![0, 3, 2, 1]),
                (9, vec![8, 9, 10, 11]),
                (5, vec![0, 1, 5]),
                (6, vec![0, 1, 3, 2]),
            ],
        ),
    );
    add(
        "degenerate",
        bare(
            &CUBE,
            &[
                (12, vec![0, 1, 2, 3, 4, 4, 4, 4]),
                (9, vec![0, 1, 1, 0]),
                (10, vec![0, 1]),
                (5, vec![0, 1]),
                (7, vec![0, 1]),
                (6, vec![0, 1]),
            ],
        ),
    );
    let seven = [
        [0., 0., 0.],
        [1., 0., 0.],
        [2., 0., 0.],
        [3., 0., 0.],
        [4., 1., 0.],
        [0., 2., 0.],
        [1., 2., 0.],
    ];
    add(
        "lines_join",
        bare(
            &seven,
            &[
                (3, vec![0, 1]),
                (3, vec![2, 1]),
                (3, vec![2, 3]),
                (3, vec![5, 6]),
            ],
        ),
    );
    add(
        "lines_junction",
        bare(&seven, &[(3, vec![0, 1]), (3, vec![1, 2]), (3, vec![1, 3])]),
    );
    add(
        "lines_loop",
        bare(&seven, &[(3, vec![0, 1]), (3, vec![1, 2]), (3, vec![2, 0])]),
    );
    add(
        "lines_prepend",
        bare(
            &seven,
            &[
                (3, vec![2, 3]),
                (3, vec![1, 2]),
                (3, vec![0, 1]),
                (4, vec![5, 3, 4]),
                (21, vec![5, 6, 0]),
            ],
        ),
    );
    add(
        "lines_self",
        bare(&seven, &[(3, vec![0, 0]), (3, vec![1, 2]), (3, vec![2, 1])]),
    );
    add("quadratic_edge", bare(&seven[..3], &[(21, vec![0, 1, 2])]));
    let (p, c) = every_type();
    add("every_type", bare(&p, &c));
    add("polyhedron", {
        let piece = Piece {
            points: CUBE.concat(),
            cells: vec![(
                "Cells",
                vec![
                    named(
                        "connectivity",
                        "Int64",
                        1,
                        &[0., 1., 2., 3., 4., 5., 6., 7.],
                    ),
                    named("offsets", "Int64", 1, &[8.]),
                    named("types", "UInt8", 1, &[42.]),
                    named(
                        "faces",
                        "Int64",
                        1,
                        &[
                            6., 4., 0., 3., 2., 1., 4., 4., 5., 6., 7., 4., 0., 1., 5., 4., 4., 1.,
                            2., 6., 5., 4., 2., 3., 7., 6., 4., 3., 0., 4., 7.,
                        ],
                    ),
                    named("faceoffsets", "Int64", 1, &[31.]),
                ],
            )],
            ..Default::default()
        };
        v::grid_file("UnstructuredGrid", v::LE32, Mode::Ascii, &[piece])
    });
    // A pentagonal prism: faces with more than four corners, and one quad patch on a side.
    add("polyhedron_prism", {
        let mut pts = Vec::new();
        for z in [0.0, 1.0] {
            for p in [[0., 0.], [1., 0.], [1.5, 1.], [0.5, 1.5], [-0.5, 1.]] {
                pts.extend([p[0], p[1], z]);
            }
        }
        let mut faces = vec![7.0, 5., 0., 4., 3., 2., 1., 5., 5., 6., 7., 8., 9.];
        for i in 0..5 {
            let j = (i + 1) % 5;
            faces.extend([
                4.,
                f64::from(i),
                f64::from(j),
                f64::from(j + 5),
                f64::from(i + 5),
            ]);
        }
        let n = faces.len() as f64;
        let mut conn: Vec<f64> = (0..10).map(f64::from).collect();
        conn.extend([0., 1., 6., 5., 4., 3., 2., 1., 0.]);
        let piece = Piece {
            points: pts,
            cells: vec![(
                "Cells",
                vec![
                    named("connectivity", "Int64", 1, &conn),
                    named("offsets", "Int64", 1, &[10., 14., 19.]),
                    named("types", "UInt8", 1, &[42., 9., 7.]),
                    named("faces", "Int64", 1, &faces),
                    named("faceoffsets", "Int64", 1, &[n, -1., -1.]),
                ],
            )],
            ..Default::default()
        };
        v::grid_file("UnstructuredGrid", v::LE32, Mode::Ascii, &[piece])
    });
    let (p, c) = hex_box([2, 1, 1], [2.0, 1.0, 1.0]);
    add("box_hex", bare(&p, &c));
    add("box_tets", bare(&p, &hexes_to_tets(&c)));
    // A skewed block, so that cuts and weights are not round numbers.
    let (p, c) = hex_box([3, 3, 2], [1.7, 1.3, 0.9]);
    let p: Vec<P> = p
        .iter()
        .map(|p| {
            [
                p[0] + 0.11 * p[1] + 0.03 * (7.0 * p[2]).sin(),
                p[1] + 0.07 * p[2] * p[0],
                p[2] + 0.05 * p[0] * p[0],
            ]
        })
        .collect();
    add("skewed", bare(&p, &c));
    out
}

fn planes() -> Vec<(P, P)> {
    let pl = |o: P, n: P| (o, n);
    vec![
        pl([0., 0., 0.5], [0., 0., 1.]),
        pl([0., 0., 0.5], [0., 0., 3.]),
        pl([0., 0., 0.5], [0., 0., -1.]),
        pl([1., 0., 0.], [1., 0., 0.]),
        pl([0., 0., 0.], [0., 0., 1.]),
        pl([0., 0., 1.], [0., 0., 1.]),
        pl([0.5, 0.5, 0.5], [1., 1., 1.]),
        pl([0.3, 0.41, 0.52], [0.2, -0.7, 0.4]),
        pl([0.25, 0., 0.], [1., 0., 0.]),
        pl([0.5, 0.5, 0.], [1., -1., 0.]),
        pl([0., 0., 5.], [0., 0., 1.]),
        pl([0., 0., 0.5], [0., 0., 0.]),
        pl([0., 0., 0.5], [f64::NAN, 0., 1.]),
        pl([0., 0., f64::NAN], [0., 0., 1.]),
        pl([0., 0., 0.999999999999], [0., 0., 1.]),
    ]
}

fn section_json(ds: &Dataset, o: P, n: P) -> Value {
    let s = plane_section(
        ds,
        Plane {
            origin: o,
            normal: n,
        },
    );
    json!({
        "origin": nums(&o),
        "normal": nums(&n),
        "positions": points(&s.positions),
        "interp": s.interp.iter().map(|&(a, b, t)| json!([a, b, num(t)])).collect::<Vec<_>>(),
        "triangles": s.triangles,
        "skipped_cells": s.skipped_cells,
    })
}

fn mesh_cases(g: &mut Golden) {
    for (name, file) in mesh_files() {
        g.read(
            &format!("mesh/{name}/read"),
            &[("in.vtu", file.clone())],
            "in.vtu",
        );
        g.custom(
            &format!("mesh/{name}/surface"),
            &[("in.vtu", file.clone())],
            json!({"op": "surface", "file": "in.vtu"}),
            || {
                let ds = match read_dataset(Path::new("in.vtu")) {
                    Ok(d) => d,
                    Err(e) => return error_json(&e),
                };
                let s = boundary_surface(&ds);
                json!({"triangles": s.triangles, "cells": s.cells, "line_strips": line_strips(&ds)})
            },
        );
        let all = planes();
        g.custom(
            &format!("cut/{name}"),
            &[("in.vtu", file.clone())],
            json!({"op": "cut", "file": "in.vtu", "planes": all.iter().map(|(o, n)| json!({"origin": nums(o), "normal": nums(n)})).collect::<Vec<_>>()}),
            || {
                let ds = read_dataset(Path::new("in.vtu")).unwrap();
                json!({"sections": all.iter().map(|&(o, n)| section_json(&ds, o, n)).collect::<Vec<_>>()})
            },
        );
        let mut req = Request::new("in.vtu");
        req.sections = vec![
            Plane {
                origin: [0.5, 0.5, 0.5],
                normal: [1., 0., 0.],
            },
            Plane {
                origin: [0., 0., 9.],
                normal: [0., 0., 1.],
            },
        ];
        g.convert(&format!("mesh/{name}/convert"), &[("in.vtu", file)], req);
    }
}

fn velocity(kind: &str, p: &P) -> P {
    match kind {
        "uniform_x" => [1., 0., 0.],
        "diagonal" => [1., 0.4, -0.3],
        "rotate" => [-(p[1] - 0.5), p[0] - 1.0, 0.],
        "swirl" => [1.0, -(p[2] - 0.45) * 2.0, (p[1] - 0.65) * 2.0],
        "stagnation" => [p[0] - 0.8, -(p[1] - 0.6), 0.0],
        "zero" => [0.; 3],
        "nan_at_first" => {
            if p == &[0., 0., 0.] {
                [f64::NAN; 3]
            } else {
                [1., 0., 0.]
            }
        }
        _ => unreachable!(),
    }
}

#[allow(clippy::too_many_arguments)]
fn stream(
    g: &mut Golden,
    name: &str,
    mesh: &str,
    file: Vec<u8>,
    kind: &str,
    seeds: Vec<P>,
    max_steps: usize,
    step_fraction: f64,
    both: bool,
    short_velocity: bool,
) {
    g.custom(
        &format!("streamlines/{name}"),
        &[("in.vtu", file)],
        json!({"op": "streamlines", "file": "in.vtu", "mesh": mesh, "velocity": kind, "drop_last_velocity": short_velocity,
               "seeds": points(&seeds), "max_steps": max_steps, "step_fraction": step_fraction, "both_directions": both}),
        || {
            let ds = read_dataset(Path::new("in.vtu")).unwrap();
            let mut vel: Vec<P> = ds.points.iter().map(|p| velocity(kind, p)).collect();
            if short_velocity {
                vel.pop();
            }
            let lines = streamlines(&ds, &vel, &StreamOptions { seeds: seeds.clone(), max_steps, step_fraction, both_directions: both });
            json!({
                "velocity_values": points(&vel),
                "lines": lines.iter().map(|l| json!({
                    "points": points(&l.points),
                    "weights": l.weights.iter().map(|w| w.iter().map(|&(i, k)| json!([i, num(k)])).collect::<Vec<_>>()).collect::<Vec<_>>(),
                })).collect::<Vec<_>>(),
            })
        },
    );
}

fn stream_cases(g: &mut Golden) {
    let files = mesh_files();
    let file = |n: &str| files.iter().find(|f| f.0 == n).unwrap().1.clone();
    let line = |a, b, n| seeds_on_line(a, b, n);
    let fan = line([0.1, 0.1, 0.1], [0.1, 0.9, 0.9], 5);
    stream(
        g,
        "uniform",
        "box_hex",
        file("box_hex"),
        "uniform_x",
        fan.clone(),
        1000,
        0.2,
        false,
        false,
    );
    stream(
        g,
        "uniform_tets",
        "box_tets",
        file("box_tets"),
        "uniform_x",
        fan,
        1000,
        0.3,
        false,
        false,
    );
    stream(
        g,
        "both_directions",
        "box_hex",
        file("box_hex"),
        "uniform_x",
        vec![[1.0, 0.5, 0.5]],
        1000,
        0.2,
        true,
        false,
    );
    stream(
        g,
        "rotating",
        "box_hex",
        file("box_hex"),
        "rotate",
        vec![[1.3, 0.5, 0.5]],
        60,
        0.03,
        false,
        false,
    );
    stream(
        g,
        "swirl_skewed",
        "skewed",
        file("skewed"),
        "swirl",
        vec![[0.3, 0.6, 0.4], [0.9, 0.9, 0.3], [1.2, 0.3, 0.5]],
        40,
        0.3,
        true,
        false,
    );
    stream(
        g,
        "stagnation",
        "skewed",
        file("skewed"),
        "stagnation",
        vec![[0.8, 0.6, 0.4], [0.82, 0.62, 0.4]],
        50,
        0.3,
        true,
        false,
    );
    stream(
        g,
        "max_steps_zero",
        "box_hex",
        file("box_hex"),
        "uniform_x",
        vec![[1.0, 0.5, 0.5]],
        0,
        0.2,
        true,
        false,
    );
    stream(
        g,
        "seeds_outside",
        "box_hex",
        file("box_hex"),
        "uniform_x",
        vec![[-1.0, 0.5, 0.5], [5., 5., 5.], [f64::NAN, 0., 0.]],
        100,
        0.1,
        true,
        false,
    );
    stream(
        g,
        "seeds_on_boundary",
        "box_hex",
        file("box_hex"),
        "diagonal",
        vec![[0., 0., 0.], [2., 1., 1.], [1.0, 0.5, 0.5]],
        20,
        0.3,
        true,
        false,
    );
    stream(
        g,
        "zero_flow",
        "box_hex",
        file("box_hex"),
        "zero",
        vec![[1.0, 0.5, 0.5]],
        100,
        0.1,
        true,
        false,
    );
    stream(
        g,
        "nan_velocity",
        "box_hex",
        file("box_hex"),
        "nan_at_first",
        vec![[1.5, 0.5, 0.5], [0.1, 0.05, 0.02]],
        10,
        0.3,
        true,
        false,
    );
    stream(
        g,
        "velocity_size_wrong",
        "box_hex",
        file("box_hex"),
        "uniform_x",
        vec![[1.0, 0.5, 0.5]],
        10,
        0.3,
        true,
        true,
    );
    for m in [
        "wedge",
        "pyramid",
        "voxel",
        "quadratic_tet",
        "polyhedron",
        "lines_join",
    ] {
        stream(
            g,
            &format!("cell_{m}"),
            m,
            file(m),
            "diagonal",
            vec![[0.2, 0.2, 0.2], [0.5, 0.25, 0.3]],
            20,
            0.3,
            true,
            false,
        );
    }
}

/// Two hexahedra along x over three steps, as a `.pvd`.
fn bar(extra: bool) -> Vec<(&'static str, Vec<u8>)> {
    let (p, c) = hex_box([2, 1, 1], [2.0, 1.0, 1.0]);
    let n = p.len();
    let names = ["s0.vtu", "s1.vtu", "s2.vtu"];
    let mut out = vec![(
        "bar.pvd",
        b"<VTKFile type=\"Collection\"><Collection><DataSet timestep=\"0\" file=\"s0.vtu\"/><DataSet timestep=\"0.5\" file=\"s1.vtu\"/><DataSet timestep=\"1\" file=\"s2.vtu\"/></Collection></VTKFile>".to_vec(),
    )];
    for (s, name) in names.into_iter().enumerate() {
        let s = s as f64;
        let mut pd = vec![
            named(
                "T",
                "Float64",
                1,
                &p.iter()
                    .map(|p| p[0] * 10.0 + s + p[1] * 0.1)
                    .collect::<Vec<_>>(),
            ),
            named(
                "DISP",
                "Float64",
                3,
                &p.iter()
                    .flat_map(|p| [0.001 * p[1], 0.0, -0.01 * p[0] * s])
                    .collect::<Vec<_>>(),
            ),
            named(
                "S",
                "Float64",
                6,
                &(0..n)
                    .flat_map(|i| [s, 0.5 * i as f64, -1.0, 0.25 * s, 0.1, -0.2 * i as f64])
                    .collect::<Vec<_>>(),
            ),
            named(
                "U",
                "Float64",
                3,
                &p.iter().flat_map(|_| [1.0, 0.1, 0.0]).collect::<Vec<_>>(),
            ),
            named(
                "vtkOriginalPointIds",
                "Int64",
                1,
                &(0..n).map(|i| i as f64).collect::<Vec<_>>(),
            ),
        ];
        let mut cd = vec![
            named("rho", "Float64", 1, &[1.0, 3.0]),
            named("CellIds", "Int64", 1, &[0.0, 1.0]),
            named("id", "Int64", 1, &[0.0, 1.0]),
            named("T", "Float64", 1, &[100.0, 200.0]),
        ];
        if extra && s == 1.0 {
            pd.retain(|a| a.name.as_deref() != Some("T"));
            cd.retain(|a| a.name.as_deref() != Some("T"));
        }
        if extra {
            pd.push(named("pair", "Float64", 2, &vec![1.0; n * 2]));
            pd.push(named(
                "holes",
                "Float64",
                1,
                &(0..n)
                    .map(|i| if i % 3 == 0 { f64::NAN } else { i as f64 + s })
                    .collect::<Vec<_>>(),
            ));
            cd.push(named("cellvec", "Float64", 3, &[1., 2., 3., 4., 5., 6.]));
        }
        out.push((name, vtu(&p, &c, pd, cd)));
    }
    out
}

fn field(array: &str, component: Component) -> FieldRequest {
    let mut f = FieldRequest::new(array);
    f.component = component;
    f
}

fn convert_cases(g: &mut Golden) {
    let run = |g: &mut Golden, name: &str, extra: bool, edit: &dyn Fn(&mut Request)| {
        let files = bar(extra);
        let mut req = Request::new("bar.pvd");
        edit(&mut req);
        g.convert(&format!("convert/{name}"), &files, req);
    };
    run(g, "defaults", false, &|_| {});
    run(g, "defaults_extra_arrays", true, &|_| {});
    run(g, "fields_and_deform", false, &|r| {
        let mut s = field("S", Component::VonMises);
        s.unit = Some("MPa".into());
        r.fields = vec![FieldRequest::new("T"), s];
        r.deform = Some("DISP".into());
    });
    run(g, "every_component", false, &|r| {
        r.max_steps = 1;
        r.fields = vec![
            field("S", Component::MaxPrincipal),
            field("S", Component::MinPrincipal),
            field("S", Component::Magnitude),
            field("S", Component::Index(5)),
            field("DISP", Component::Index(2)),
            field("DISP", Component::Auto),
            field("T", Component::Magnitude),
        ];
    });
    run(g, "label_unit_factor", false, &|r| {
        let mut f = FieldRequest::new("T");
        f.label = Some("Temperature".into());
        f.unit = Some("K".into());
        f.factor = -1e-6;
        r.fields = vec![f];
    });
    run(g, "cell_values_and_any_case", false, &|r| {
        r.fields = vec![FieldRequest::new("RHO"), FieldRequest::new("disp")];
    });
    run(g, "missing_step_is_nan", true, &|r| {
        r.fields = vec![FieldRequest::new("T")]
    });
    run(g, "nan_values", true, &|r| {
        r.fields = vec![FieldRequest::new("holes")]
    });
    run(g, "unknown_array", false, &|r| {
        r.fields = vec![FieldRequest::new("pressure")]
    });
    run(g, "unknown_deform", false, &|r| {
        r.deform = Some("nope".into())
    });
    run(g, "deform_scalar", false, &|r| r.deform = Some("T".into()));
    run(g, "deform_cell_vector", true, &|r| {
        r.deform = Some("cellvec".into())
    });
    run(g, "bad_index", false, &|r| {
        r.fields = vec![field("DISP", Component::Index(3))]
    });
    run(g, "vector_von_mises", false, &|r| {
        r.fields = vec![field("DISP", Component::VonMises)]
    });
    run(g, "scalar_max_principal", false, &|r| {
        r.fields = vec![field("T", Component::MaxPrincipal)]
    });
    run(g, "pair_auto", true, &|r| {
        r.fields = vec![FieldRequest::new("pair")]
    });
    for m in [0, 1, 2] {
        run(g, &format!("max_steps_{m}"), false, &|r| {
            r.max_steps = m;
            r.fields = vec![FieldRequest::new("T")];
        });
    }
    run(g, "sections_only", false, &|r| {
        r.fields = vec![FieldRequest::new("T"), FieldRequest::new("rho")];
        r.surface = false;
        r.deform = Some("DISP".into());
        r.sections = vec![
            Plane {
                origin: [0.5, 0., 0.],
                normal: [1., 0., 0.],
            },
            Plane {
                origin: [9., 0., 0.],
                normal: [1., 0., 0.],
            },
            Plane {
                origin: [1.3, 0.4, 0.6],
                normal: [1., 2., 3.],
            },
        ];
    });
    run(g, "nothing_to_draw", false, &|r| r.surface = false);
    let streams = |r: &mut Request, array: &str, seeds: Vec<P>, max_steps: usize| {
        r.surface = false;
        r.fields = vec![FieldRequest::new("T")];
        r.streamlines = Some(StreamRequest {
            array: array.into(),
            seeds,
            max_steps,
        });
    };
    run(g, "streamlines_seeded", false, &|r| {
        streams(r, "U", vec![[0.1, 0.5, 0.5], [1.0, 0.2, 0.7]], 500)
    });
    run(g, "streamlines_default_seeds", false, &|r| {
        streams(r, "U", vec![], 3)
    });
    run(g, "streamlines_outside", false, &|r| {
        streams(r, "U", vec![[9., 9., 9.]], 100)
    });
    run(g, "streamlines_scalar", false, &|r| {
        streams(r, "T", vec![], 100)
    });
    run(g, "streamlines_with_surface", false, &|r| {
        streams(r, "U", vec![[0.1, 0.5, 0.5]], 100);
        r.surface = true;
        r.deform = Some("DISP".into());
    });
    run(g, "context", false, &|r| {
        r.max_steps = 1;
        r.fields = vec![FieldRequest::new("T")];
        r.context = vec![("the phone".into(), "s0.vtu".into())];
    });

    let stl = "vertex 5 5 5\nvertex 6 5 5\nvertex 5 7 5\n"
        .as_bytes()
        .to_vec();
    let mut files = bar(false);
    files.push(("phone.stl", stl));
    let mut req = Request::new("bar.pvd");
    req.fields = vec![FieldRequest::new("T")];
    req.context = vec![("the phone".into(), "phone.stl".into())];
    g.convert("convert/context_stl", &files, req);

    let file = include_bytes!("../../tests/fixtures/frd/cantilever.frd").to_vec();
    let mut req = Request::new("c.frd");
    req.deform = Some("DISP".into());
    req.fields = vec![
        field("STRESS", Component::Auto),
        field("DISP", Component::Magnitude),
        field("ERROR", Component::Auto),
    ];
    req.sections = vec![Plane {
        origin: [2.0, 0.5, 0.5],
        normal: [1., 0.2, 0.1],
    }];
    g.convert("convert/cantilever", &[("c.frd", file.clone())], req);
    g.convert(
        "convert/cantilever_defaults",
        &[("c.frd", file)],
        Request::new("c.frd"),
    );
    let mesh = "# vtk DataFile Version 3.0\nm\nASCII\nDATASET UNSTRUCTURED_GRID\nPOINTS 3 float\n0 0 0 1 0 0 0 1 0\nCELLS 1 4\n3 0 1 2\nCELL_TYPES 1\n5\n";
    g.convert(
        "convert/no_arrays",
        &[("m.vtk", mesh.as_bytes().to_vec())],
        Request::new("m.vtk"),
    );
    g.convert(
        "convert/nan_points",
        &[(
            "m.vtk",
            mesh.replace("0 0 0 1 0 0", "nan 0 0 inf 0 0").into_bytes(),
        )],
        Request::new("m.vtk"),
    );
    g.convert(
        "convert/no_cells",
        &[(
            "m.vtk",
            b"# vtk DataFile Version 3.0\nm\nASCII\nDATASET POLYDATA\nPOINTS 1 float\n0 0 0\n"
                .to_vec(),
        )],
        Request::new("m.vtk"),
    );
    g.convert("convert/bad_extension", &[], Request::new("x.xdmf"));
}

/// Deterministic values that are not round: a fixed linear congruential sequence.
fn sequence(n: usize, scale: f64) -> Vec<f64> {
    let mut s = 12345u64;
    (0..n)
        .map(|_| {
            s = s
                .wrapping_mul(6364136223846793005)
                .wrapping_add(1442695040888963407);
            ((s >> 11) as f64 / (1u64 << 53) as f64 - 0.5) * scale
        })
        .collect()
}

fn math_cases(g: &mut Golden) {
    let mut tensors: Vec<[f64; 6]> = vec![
        [-150., 0., 0., 0., 0., 0.],
        [0., 0., 0., 10., 0., 0.],
        [2., 5., -1., 0., 0., 0.],
        [1., 1., 1., 0., 0., 0.],
        [1., 1., 1., 1., 1., 1.],
        [3., 3., 3., 1e-9, 0., 0.],
        [f64::NAN, 1., 2., 3., 4., 5.],
        [f64::NAN, 0., 0., 0., 0., 0.],
        [f64::INFINITY, 0., 0., 1., 0., 0.],
        [0.; 6],
        [1e200, -1e200, 0., 1e200, 0., 0.],
    ];
    for (i, c) in sequence(6 * 60, 1.0).chunks(6).enumerate() {
        let s = 10f64.powi(i as i32 % 9 - 4);
        tensors.push([c[0] * s, c[1] * s, c[2] * s, c[3] * s, c[4] * s, c[5] * s]);
    }
    let flat: Vec<f64> = tensors.concat();
    let full: Vec<f64> = sequence(9 * 20, 300.0);
    g.custom(
        "math/tensors",
        &[],
        json!({"op": "tensors", "sym": nums(&flat), "full": nums(&full)}),
        || {
            let comps = [
                ("von_mises", Component::VonMises),
                ("max_principal", Component::MaxPrincipal),
                ("min_principal", Component::MinPrincipal),
                ("magnitude", Component::Magnitude),
                ("auto", Component::Auto),
            ];
            let mut out = serde_json::Map::new();
            for (which, a) in [
                ("sym", Array::new("s", 6, flat.clone())),
                ("full", Array::new("s", 9, full.clone())),
            ] {
                for (n, c) in comps {
                    out.insert(format!("{which}_{n}"), nums(&scalar(&a, c).unwrap()));
                }
            }
            out.insert(
                "principal".into(),
                Value::Array(
                    tensors
                        .iter()
                        .map(|t| {
                            let (hi, lo) = principal(t);
                            json!([num(hi), num(lo)])
                        })
                        .collect(),
                ),
            );
            Value::Object(out)
        },
    );
    g.custom(
        "math/cell_to_point",
        &[],
        json!({"op": "cell_to_point", "points": 5, "cells": [[0, 1], [1, 2]], "components": 2, "values": [1.0, 10.0, 3.0, "NaN"]}),
        || {
            let ds = Dataset {
                points: vec![[0.; 3]; 5],
                cell_types: vec![3, 3],
                cell_offsets: vec![0, 2, 4],
                connectivity: vec![0, 1, 1, 2],
                ..Default::default()
            };
            let p = cell_to_point(&ds, &Array::new("v", 2, vec![1.0, 10.0, 3.0, f64::NAN]));
            json!({"values": nums(&p.values)})
        },
    );
    let pairs: Vec<(usize, usize)> = [0, 1, 2, 3, 5, 10, 59, 60, 61, 101, 1000, 12345]
        .iter()
        .flat_map(|&t| [0, 1, 2, 3, 7, 59, 60].map(|c| (t, c)))
        .collect();
    g.custom(
        "math/pick_steps",
        &[],
        json!({"op": "pick_steps", "total_count": pairs}),
        || json!({"picked": pairs.iter().map(|&(t, c)| pick_steps(t, c)).collect::<Vec<_>>()}),
    );
    let mut doubles = vec![
        "0",
        "-0",
        "1",
        "-1",
        "0.1",
        "1e-7",
        "1e-5",
        "0.00001",
        "1e15",
        "1e16",
        "1e17",
        "1e21",
        "1e22",
        "1e300",
        "5e-324",
        "1.7976931348623157e308",
        "123456.789",
        "100",
        "1234567890123456789",
        "nan",
        "inf",
        "-inf",
        "3.14159265358979",
    ]
    .iter()
    .map(|s| s.to_string())
    .collect::<Vec<_>>();
    for (i, v) in sequence(40, 2.0).iter().enumerate() {
        doubles.push(format!("{:e}", v * 10f64.powi((i as i32 % 20 - 10) * 3)));
    }
    g.custom(
        "math/format_numbers",
        &[],
        json!({"op": "format_numbers", "doubles": doubles}),
        || {
            let parsed: Vec<f64> = doubles.iter().map(|s| s.parse().unwrap()).collect();
            json!({
                "f64": parsed.iter().map(|&v| serde_json::to_string(&v).unwrap()).collect::<Vec<_>>(),
                "f32": parsed.iter().map(|&v| serde_json::to_string(&(v as f32)).unwrap()).collect::<Vec<_>>(),
                "f32_in_pages": parsed.iter().map(|&v| json!(v as f32).to_string()).collect::<Vec<_>>(),
            })
        },
    );
    // A whole dataset from the bar series, for checking the reading of a time series with data.
    let files = bar(true);
    g.custom(
        "math/bar_dataset",
        &files,
        json!({"op": "read", "file": "bar.pvd"}),
        || json!({"dataset": dataset_json(&read_dataset(Path::new("bar.pvd")).unwrap())}),
    );
}

pub fn all(g: &mut Golden) {
    mesh_cases(g);
    stream_cases(g);
    convert_cases(g);
    math_cases(g);
}
