#!/usr/bin/env python3
"""Writes the small hand-made conda packages of tests/golden/sims/link/packages/. Needs the `zstd` program.
Output is byte-for-byte reproducible. Run: python3 -I make_link_packages.py"""

import bz2, hashlib, io, json, os, subprocess, tarfile, zipfile

OUT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "../../../tests/golden/sims/link/packages")
MTIME = 1600000000
# 255 characters, as long as conda-build's placeholder.
PH = ("/opt/anaconda1anaconda2anaconda3" + "_placehold" * 30)[:255]
SHORT_PH = "/ph"


def sha(b):
    return hashlib.sha256(b).hexdigest()


class F:
    def __init__(self, path, data=b"", mode=0o644, kind="file", link=None, ph=None, ph_mode=None, no_link=False, listed=True):
        self.path, self.data, self.mode, self.kind, self.link = path, data if isinstance(data, bytes) else data.encode(), mode, kind, link
        self.ph, self.ph_mode, self.no_link, self.listed = ph, ph_mode, no_link, listed


def tar_bytes(files):
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode="w", format=tarfile.GNU_FORMAT) as t:
        for f in files:
            ti = tarfile.TarInfo(f.path)
            ti.mtime, ti.mode, ti.uid, ti.gid = MTIME, f.mode, 0, 0
            if f.kind == "symlink":
                ti.type, ti.linkname = tarfile.SYMTYPE, f.link
                t.addfile(ti)
            elif f.kind == "hardlink":
                ti.type, ti.linkname = tarfile.LNKTYPE, f.link
                t.addfile(ti)
            elif f.kind == "dir":
                ti.type = tarfile.DIRTYPE
                t.addfile(ti)
            else:
                ti.size = len(f.data)
                t.addfile(ti, io.BytesIO(f.data))
    return buf.getvalue()


def paths_json(files):
    out = []
    by_path = {f.path: f for f in files}
    for f in files:
        if not f.listed:
            continue
        e = {"_path": f.path, "path_type": {"file": "hardlink", "hardlink": "hardlink", "symlink": "softlink", "dir": "directory"}[f.kind]}
        data = by_path[f.link].data if f.kind == "hardlink" else f.data
        if f.kind in ("file", "hardlink"):
            e["sha256"], e["size_in_bytes"] = sha(data), len(data)
        if f.ph:
            e["prefix_placeholder"], e["file_mode"] = f.ph, f.ph_mode
        if f.no_link:
            e["no_link"] = True
        out.append(e)
    return json.dumps({"paths": out, "paths_version": 1}, indent=2).encode()


def index(name, version, build, subdir, depends, extra=None):
    d = {"arch": None, "build": build, "build_number": 0, "depends": depends, "name": name, "subdir": subdir, "version": version}
    d.update(extra or {})
    return json.dumps(d, indent=2).encode()


def zstd(b):
    return subprocess.run(["zstd", "-q", "-19", "-c"], input=b, stdout=subprocess.PIPE, check=True).stdout


def conda(stem, files, info):
    path = os.path.join(OUT, stem + ".conda")
    with zipfile.ZipFile(path, "w", zipfile.ZIP_STORED) as z:
        for n, b in [("metadata.json", b'{"conda_pkg_format_version": 2}'), (f"pkg-{stem}.tar.zst", zstd(tar_bytes(files))),
                     (f"info-{stem}.tar.zst", zstd(tar_bytes(info)))]:
            z.writestr(zipfile.ZipInfo(n, (2020, 9, 13, 12, 26, 40)), b)


def tarbz2(stem, files, info):
    with open(os.path.join(OUT, stem + ".tar.bz2"), "wb") as o:
        o.write(bz2.compress(tar_bytes(info + files), 9))


about = F("info/about.json", "{}")


def modern(stem, idx, files, extra_info=()):
    conda(stem, files, [about, F("info/index.json", idx), F("info/paths.json", paths_json(files)), *extra_info])


def main():
    os.makedirs(OUT, exist_ok=True)
    u = lambda enc, s: s.encode(enc)
    text = f"prefix={PH}\ntwice {PH}/a:{PH}/b end\n{PH}"
    base = [
        F("share/plain.txt", "plain\n"),
        F("share/private.txt", "p\n", 0o600),
        F("share/group.sh", "#!/bin/sh\n", 0o775),
        F("share/setuid", "s\n", 0o4755),
        F("share/nolink.txt", "copied, not linked\n", no_link=True),
        F("share/tarlink.txt", kind="hardlink", link="share/plain.txt"),
        F("share/unlisted.txt", "not in paths.json\n", listed=False),
        F("bin/rel-link", kind="symlink", link="../share/plain.txt", mode=0o777),
        F("bin/abs-outside", kind="symlink", link="/usr/bin/env", mode=0o777),
        F("bin/dangling", kind="symlink", link="nowhere", mode=0o777),
        F("bin/dirlink", kind="symlink", link="../share", mode=0o777),
        F("bin/tool-py", f"#!{PH}/bin/python3.12 -E\nimport os\nP = '{PH}'\n", 0o755, ph=PH, ph_mode="text"),
        F("bin/tool-bash", f"#!{PH}/bin/bash -e\necho {PH}\n", 0o755, ph=PH, ph_mode="text"),
        F("bin/tool-env", f"#!/usr/bin/env python\n# {PH}\n", 0o755, ph=PH, ph_mode="text"),
        F("bin/tool-nonewline", f"#!{PH}/bin/perl", 0o755, ph=PH, ph_mode="text"),
        F("bin/tool-space", f"#! {PH}/bin/python -s {PH}\nx\n", 0o755, ph=PH, ph_mode="text"),
        F("etc/conf.txt", text, 0o640, ph=PH, ph_mode="text"),
        F("etc/conf-none.txt", "no placeholder inside\n", ph=PH, ph_mode="text"),
        F("etc/conf-utf16.txt", b"a\0" + u("utf-16-le", PH + "/x") + b"\n\0" + u("utf-16-be", PH) + u("utf-32-le", PH) + u("utf-32-be", PH), ph=PH, ph_mode="text"),
        F("lib/bin.dat", b"\x7fELF\x01\x02" + u("utf-8", f"{PH}/lib:{PH}/lib64") + b"\0mid" + PH.encode() + b"\0\0tail\0" + PH.encode() + b"/eof", 0o755, ph=PH, ph_mode="binary"),
        F("lib/wide.dat", b"\x01\x00" + u("utf-16-le", PH + "/w:" + PH) + b"\0\0XY" + u("utf-32-le", PH + "/z") + b"\0\0\0\0end", ph=PH, ph_mode="binary"),
        F("etc/conda/env_vars.d/fix.json", json.dumps({"FIX_HOME": "set-by-env-vars.d", "Fix_Mixed": "a b $HOME \"q\"", "FIX_NUM": 3})),
        F("etc/conda/activate.d/b_second.sh", 'export FIX_ORDER="${FIX_ORDER}b"\nexport FIX_SEES="$FIX_HOME"\n'),
        F("etc/conda/activate.d/a_first.sh", 'export FIX_ORDER=a\nexport FIX_PREFIX_SEEN="$CONDA_PREFIX"\nexport PATH="$CONDA_PREFIX/extra:$PATH"\nunset TERM\n'),
        F("etc/conda/activate.d/c_other.csh", "setenv NOT_RUN 1\n"),
        F("bin/.fix-base-post-link.sh", 'echo ran > "$PREFIX/post-link-ran"\n', 0o755),
    ]
    modern("fix-base-1.0-h0_0", index("fix-base", "1.0", "h0_0", "linux-64", []), base)
    python = [F("bin/python3.12", "#!/bin/sh\necho fake python\n", 0o755), F("bin/python", kind="symlink", link="python3.12", mode=0o777)]
    modern("python-3.12.1-h0_0", index("python", "3.12.1", "h0_0", "linux-64", []), python)
    noarch = [
        F("site-packages/fixmod/__init__.py", "def main():\n    pass\n"),
        F("site-packages/fixmod/data.txt", f"{PH}\n", ph=PH, ph_mode="text"),
        F("python-scripts/fix-script", f"#!{PH}/bin/python\nprint()\n", 0o755, ph=PH, ph_mode="text"),
        F("share/fix-noarch/readme", "r\n"),
    ]
    link = json.dumps({"noarch": {"type": "python", "entry_points": ["fix-ep = fixmod:main", "fix-ep2 = fixmod.sub:App.run"]}, "package_metadata_version": 1})
    modern("fix-noarch-1.0-pyh0_0", index("fix-noarch", "1.0", "pyh0_0", "noarch", ["python"], {"noarch": "python"}), noarch, [F("info/link.json", link)])
    # The old layout: no paths.json, the facts are in info/files, info/has_prefix and info/no_link.
    legacy = [
        F("share/legacy.txt", "legacy\n"),
        F("bin/legacy-sh", f"#!{PH}/bin/sh\n", 0o755),
        F("etc/legacy.conf", "path=/opt/anaconda1anaconda2anaconda3/x\n"),
        F("lib/legacy.bin", b"\0" + PH.encode() + b"/l\0"),
        F("share/legacy-nolink", "n\n"),
        F("bin/legacy-link", kind="symlink", link="legacy-sh", mode=0o777),
    ]
    info = [about, F("info/index.json", index("fix-legacy", "0.1", "0", "linux-64", [])),
            F("info/files", "".join(f.path + "\n" for f in legacy)),
            F("info/has_prefix", f"{PH} text bin/legacy-sh\netc/legacy.conf\n{PH} binary lib/legacy.bin\n"),
            F("info/no_link", "share/legacy-nolink\n")]
    tarbz2("fix-legacy-0.1-0", legacy, info)
    # Two packages owning the same files: the later one in the dependency order wins.
    modern("fix-clash-a-1-0", index("fix-clash-a", "1", "0", "linux-64", []), [F("share/clash.txt", "from a\n"), F("share/a.txt", "a\n")])
    modern("fix-clash-b-1-0", index("fix-clash-b", "1", "0", "linux-64", ["fix-clash-a"]), [F("share/clash.txt", "from b\n")])
    modern("fix-clash-c-1-0", index("fix-clash-c", "1", "0", "linux-64", []), [F("share/clash.txt", "from c\n")])
    # A `directory` entry in paths.json: the installer fails on it.
    modern("fix-dir-1-0", index("fix-dir", "1", "0", "linux-64", []), [F("share/emptydir", kind="dir", mode=0o755)])
    # A placeholder shorter than the prefix: binary replacement cannot grow.
    modern("fix-grow-1-0", index("fix-grow", "1", "0", "linux-64", []),
           [F("lib/grow.bin", b"x" + SHORT_PH.encode() + b"/lib\0", ph=SHORT_PH, ph_mode="binary")])
    modern("fix-growtext-1-0", index("fix-growtext", "1", "0", "linux-64", []),
           [F("etc/grow.txt", f"a={SHORT_PH}/x\n", ph=SHORT_PH, ph_mode="text")])


main()
