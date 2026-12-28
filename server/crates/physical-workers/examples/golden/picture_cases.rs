//! The software renderer, the 3MF reader and the preview picture in the G-code.

use crate::render::{self, Triangle};
use crate::{sha, thumbnail, write, write_json};
use base64::Engine;
use serde_json::{Value, json};
use std::io::{Cursor, Write};
use std::path::Path;

const ROOT: &str = "3D/3dmodel.model";

fn zip_bytes(entries: &[(&str, &str)]) -> Vec<u8> {
    let mut zip = zip::ZipWriter::new(Cursor::new(Vec::new()));
    let opts = zip::write::SimpleFileOptions::default()
        .compression_method(zip::CompressionMethod::Deflated)
        .last_modified_time(zip::DateTime::default());
    for (name, text) in entries {
        zip.start_file(*name, opts).unwrap();
        zip.write_all(text.as_bytes()).unwrap();
    }
    zip.finish().unwrap().into_inner()
}

const TETRA: &str = r#"<mesh><vertices><vertex x="0" y="0" z="0"/><vertex x="10" y="0" z="0"/>
    <vertex x="0" y="10" z="0"/><vertex x="0" y="0" z="10"/></vertices><triangles>
    <triangle v1="0" v2="2" v3="1"/><triangle v1="0" v2="1" v3="3"/>
    <triangle v1="0" v2="3" v3="2"/><triangle v1="1" v2="2" v3="3"/></triangles></mesh>"#;

fn model(resources: &str, build: &str) -> String {
    format!(r#"<model xmlns:p="x"><resources>{resources}</resources><build>{build}</build></model>"#)
}
fn object(id: &str, kind: &str, inner: &str) -> String {
    format!(r#"<object id="{id}" type="{kind}">{inner}</object>"#)
}

/// The test project of the crate: the mesh in a file of its own, and a modifier that does not print.
fn standard_project() -> Vec<u8> {
    let root = model(
        r#"<object id="2" type="model"><components>
            <component p:path="/3D/Objects/a.model" objectid="1" transform="1 0 0 0 1 0 0 0 1 5 0 0"/>
            <component p:path="/3D/Objects/a.model" objectid="7"/></components></object>"#,
        r#"<item objectid="2" transform="2 0 0 0 2 0 0 0 2 100 100 0" printable="1"/>
            <item objectid="404" printable="0"/>"#,
    );
    let mesh = model(&(object("1", "model", TETRA) + &object("7", "other", TETRA)), "");
    zip_bytes(&[(ROOT, &root), ("3D/Objects/a.model", &mesh)])
}

fn projects() -> Vec<(&'static str, Vec<u8>)> {
    let one = |resources: String, build: &str| zip_bytes(&[(ROOT, &model(&resources, build))]);
    let tetra = || object("1", "model", TETRA);
    let item = r#"<item objectid="1"/>"#;
    let nest = |depth: usize| {
        let mut r = object("1", "model", TETRA);
        for i in 2..=depth {
            let c = format!(r#"<components><component objectid="{}"/></components>"#, i - 1);
            r += &object(&i.to_string(), "model", &c);
        }
        one(r, &format!(r#"<item objectid="{depth}"/>"#))
    };
    let mesh = |vertices: &str, triangles: &str| {
        one(object("1", "model", &format!("<mesh><vertices>{vertices}</vertices><triangles>{triangles}</triangles></mesh>")), item)
    };
    let three = r#"<vertex x="0" y="0" z="0"/><vertex x="10" y="0" z="0"/><vertex x="0" y="10" z="5"/>"#;
    vec![
        ("standard", standard_project()),
        ("plain", one(tetra(), item)),
        // Rotated 90 degrees about z, sheared, mirrored: three items of one object.
        ("transforms", one(tetra(), r#"<item objectid="1" transform="0 1 0 -1 0 0 0 0 1 30 0 0"/>
            <item objectid="1" transform="1 0 0 0.5 1 0 0 0.25 1.5 0.125 40.3 0"/>
            <item objectid="1" transform="-1 0 0 0 1 0 0 0 1 -5 -5 0"/>"#)),
        ("nested_components", one(tetra() + &object("2", "model",
            r#"<components><component objectid="1" transform="0 1 0 -1 0 0 0 0 1 1 2 3"/></components>"#),
            r#"<item objectid="2" transform="3 0 0 0 1 0 0 0 1 10 0 0"/>"#)),
        ("no_type_is_solid", one(format!(r#"<object id="1">{TETRA}</object>"#), item)),
        ("nothing_printable", one(tetra(), r#"<item objectid="1" printable="0"/>"#)),
        ("only_modifier", one(object("1", "support", TETRA), item)),
        ("no_items", one(tetra(), "")),
        ("missing_object", one(tetra(), r#"<item objectid="9"/>"#)),
        ("missing_file", one(tetra(), r#"<item objectid="1" p:path="/3D/Objects/none.model"/>"#)),
        ("eight_deep", nest(8)),
        ("nine_deep", nest(9)),
        ("circle", one(object("1", "model", r#"<components><component objectid="1"/></components>"#), item)),
        ("no_such_vertex", mesh(three, r#"<triangle v1="0" v2="1" v3="3"/>"#)),
        ("bad_vertex", mesh(r#"<vertex x="a" y="0" z="0"/>"#, "")),
        ("vertex_without_z", mesh(r#"<vertex x="1" y="0"/>"#, "")),
        ("bad_triangle", mesh(three, r#"<triangle v1="0" v2="1" v3="-1"/>"#)),
        ("spaced_numbers", mesh(r#"<vertex x=" 0 " y="0" z="0"/><vertex x="1e1" y="+0" z="0"/><vertex x="0" y="10.5" z="5"/>"#,
            r#"<triangle v1="0" v2="1" v3="2" paint="x"/>"#)),
        ("non_finite_vertex", mesh(&format!(r#"{three}<vertex x="inf" y="0" z="0"/><vertex x="nan" y="0" z="0"/>"#),
            r#"<triangle v1="0" v2="1" v3="3"/><triangle v1="0" v2="1" v3="2"/><triangle v1="4" v2="1" v3="2"/>"#)),
        ("short_transform", one(tetra(), r#"<item objectid="1" transform="1 0 0"/>"#)),
        ("item_without_id", one(tetra(), "<item/>")),
        ("object_without_id", one(format!(r#"<object type="model">{TETRA}</object>"#), item)),
        ("malformed_xml", zip_bytes(&[(ROOT, "<model><resources></model>")])),
        ("no_root_model", zip_bytes(&[("3D/other.model", "<model/>")])),
        ("not_a_zip", b"not a zip".to_vec()),
    ]
}

fn mesh_json(t: &[Triangle]) -> Value {
    json!(t.iter().map(|t| t.concat()).collect::<Vec<_>>())
}

fn tri(a: [f32; 3], b: [f32; 3], c: [f32; 3]) -> Triangle {
    [a, b, c]
}

/// An axis-aligned box as 12 triangles.
fn cuboid(o: [f32; 3], s: [f32; 3]) -> Vec<Triangle> {
    let v = |i: usize| [
        o[0] + if i & 1 != 0 { s[0] } else { 0. },
        o[1] + if i & 2 != 0 { s[1] } else { 0. },
        o[2] + if i & 4 != 0 { s[2] } else { 0. },
    ];
    [[0, 2, 3], [0, 3, 1], [4, 5, 7], [4, 7, 6], [0, 1, 5], [0, 5, 4], [2, 6, 7], [2, 7, 3], [0, 4, 6], [0, 6, 2],
     [1, 3, 7], [1, 7, 5]]
        .iter()
        .map(|f| tri(v(f[0]), v(f[1]), v(f[2])))
        .collect()
}

fn sphere(n: usize) -> Vec<Triangle> {
    let p = |i: usize, j: usize| {
        let (a, b) = (std::f32::consts::PI * i as f32 / n as f32, std::f32::consts::TAU * j as f32 / n as f32);
        [128. + 20. * a.sin() * b.cos(), 128. + 20. * a.sin() * b.sin(), 20. - 20. * a.cos()]
    };
    let mut out = Vec::new();
    for i in 0..n {
        for j in 0..n {
            out.push(tri(p(i, j), p(i + 1, j), p(i + 1, j + 1)));
            out.push(tri(p(i, j), p(i + 1, j + 1), p(i, j + 1)));
        }
    }
    out
}

pub fn run(golden: &Path, scratch: &Path) {
    let dir = golden.join("thumbnail");
    let project_dir = dir.join("projects");

    // Reading projects.
    let mut read = Vec::new();
    for (name, bytes) in projects() {
        let path = project_dir.join(format!("{name}.3mf"));
        write(&path, &bytes);
        let mut entry = json!({"project": format!("projects/{name}.3mf")});
        match render::triangles(&path) {
            Ok(t) => entry["triangles"] = mesh_json(&t),
            Err(e) => entry["error"] = json!(e),
        }
        read.push(entry);
    }
    let gone = render::triangles(&scratch.join("none.3mf")).unwrap_err();
    read.push(json!({"project": "projects/does-not-exist.3mf", "error": gone}));
    write_json(&dir.join("read.json"), &json!(read));
    // The stub slicer's PREVIEW model uses this one.
    write(&golden.join("orca/preview-project.3mf"), standard_project());

    // Drawing.
    let standard = render::triangles(&project_dir.join("standard.3mf")).unwrap();
    let mut two = cuboid([0., 0., 0.], [40., 40., 5.]);
    two.extend(cuboid([10., 10., 3.], [10., 10., 30.]));
    let flipped: Vec<Triangle> = two.iter().map(|t| [t[0], t[2], t[1]]).collect();
    let meshes: Vec<(&str, Vec<Triangle>)> = vec![
        ("tetrahedra", standard),
        ("cube", cuboid([118., 118., 0.], [20., 20., 10.])),
        ("overlap", two),
        ("flipped", flipped),
        ("sphere", sphere(16)),
        ("rod", cuboid([0., 0., 0.], [200., 2., 2.])),
        ("tower", cuboid([0., 0., 0.], [3., 3., 250.])),
        ("plane", vec![tri([0., 0., 0.], [10., 0., 0.], [0., 10., 0.])]),
        ("degenerate", vec![tri([0., 0., 0.], [10., 0., 0.], [20., 0., 0.]), tri([0., 0., 0.], [0., 0., 8.], [9., 3., 0.])]),
        ("point", vec![tri([5., 5., 5.], [5., 5., 5.], [5., 5., 5.])]),
        ("tiny", cuboid([0., 0., 0.], [0.0001, 0.0001, 0.0001])),
    ];
    let sizes: &[(&str, u32, u32)] = &[
        ("tetrahedra", 144, 144), ("tetrahedra", 230, 110), ("tetrahedra", 1, 1), ("tetrahedra", 7, 3),
        ("cube", 144, 144), ("cube", 300, 300), ("overlap", 144, 144), ("flipped", 144, 144), ("sphere", 144, 144),
        ("sphere", 48, 48), ("rod", 140, 110), ("tower", 144, 144), ("plane", 64, 64), ("degenerate", 64, 64),
        ("point", 16, 16), ("tiny", 32, 32),
    ];
    let render_dir = golden.join("render");
    let mut map = serde_json::Map::new();
    for (name, m) in &meshes {
        map.insert((*name).into(), mesh_json(m));
    }
    write(&render_dir.join("meshes.json"), serde_json::to_string(&map).unwrap() + "\n");
    let mut cases = Vec::new();
    for (name, w, h) in sizes {
        let mesh = &meshes.iter().find(|m| m.0 == *name).unwrap().1;
        let picture = render::draw(mesh, *w, *h);
        let file = format!("{name}_{w}x{h}.png");
        picture.save(render_dir.join(&file)).unwrap();
        cases.push(json!({"mesh": name, "width": w, "height": h, "png": file, "rgba_sha256": sha(picture.as_raw())}));
    }
    write_json(&render_dir.join("cases.json"), &json!(cases));

    // The picture in the G-code.
    let header = "; HEADER_BLOCK_START\n; HEADER_BLOCK_END\nG28\n";
    let machines = [
        r#"{"thumbnails": ["144x144"]}"#,
        r#"{"thumbnails": ["16x16/QOI", "64x48/PNG"]}"#,
        r#"{"thumbnails": "23x11/PNG"}"#,
        r#"{"thumbnails": "48x48, 16x16/png ,8x8/JPG"}"#,
        r#"{"thumbnails": ["0x16", "16x0", "axb", "16", "16x16x16", "-1x4", " 12x12 ", 7, "+10x10"]}"#,
        r#"{"thumbnails": []}"#,
        r#"{"thumbnails": 5}"#,
        r#"{}"#,
        "not json",
    ];
    let mut runs: Vec<(&str, &str, &str)> = machines.iter().map(|m| (*m, header, "standard")).collect();
    let m = r#"{"thumbnails": ["32x32"]}"#;
    runs.extend([
        (m, "G28\n", "standard"),
        (m, "; HEADER_BLOCK_END", "standard"),
        (m, "; HEADER_BLOCK_END\n; HEADER_BLOCK_END\nG28\n", "standard"),
        (m, header, "not_a_zip"),
        (m, header, "nothing_printable"),
        (r#"{}"#, header, "not_a_zip"),
    ]);
    let mut embed = Vec::new();
    for (i, (machine, gcode, project)) in runs.into_iter().enumerate() {
        let mut out = gcode.as_bytes().to_vec();
        let result = thumbnail::embed(&mut out, &project_dir.join(format!("{project}.3mf")), machine);
        let text = String::from_utf8(out).unwrap();
        let mut entry = json!({"machine": machine, "gcode": gcode, "project": format!("projects/{project}.3mf")});
        match result {
            Err(e) => {
                assert_eq!(text, gcode);
                entry["error"] = json!(e);
            }
            Ok(()) => {
                let (skeleton, pictures) = take_pictures(&text);
                entry["out_without_data"] = json!(skeleton);
                entry["pictures"] = json!(pictures);
                if i == 0 {
                    write(&dir.join("example.gcode"), &text);
                }
            }
        }
        embed.push(entry);
    }
    write_json(&dir.join("embed.json"), &json!(embed));
}

/// Replace every picture's length and base64 lines by a marker, and describe the decoded pixels.
fn take_pictures(text: &str) -> (String, Vec<Value>) {
    let mut out = String::new();
    let mut data: Option<(String, usize, String)> = None;
    let mut pictures = Vec::new();
    for line in text.split_inclusive('\n') {
        if let Some(rest) = line.strip_prefix("; thumbnail begin ") {
            let (size, len) = rest.trim_end().split_once(' ').unwrap();
            data = Some((size.into(), len.parse().unwrap(), String::new()));
            out.push_str(&format!("; thumbnail begin {size} <LENGTH>\n<DATA>\n"));
        } else if line == "; thumbnail end\n" {
            let (size, len, b64) = data.take().unwrap();
            assert_eq!(b64.len(), len);
            let png = base64::engine::general_purpose::STANDARD.decode(b64).unwrap();
            let picture = image::load_from_memory(&png).unwrap().to_rgba8();
            pictures.push(json!({"size": size, "rgba_sha256": sha(picture.as_raw())}));
            out.push_str(line);
        } else if let Some((_, _, b64)) = &mut data {
            let chunk = line.strip_prefix("; ").unwrap().trim_end_matches('\n');
            assert!(chunk.len() <= 78);
            b64.push_str(chunk);
        } else {
            out.push_str(line);
        }
    }
    (out, pictures)
}
