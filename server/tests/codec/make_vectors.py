#!/usr/bin/env python3
"""Test vectors for the codec tests, made with the standard library only.

make_vectors.py            write tests/codec/data/core/ (committed)
make_vectors.py check DIR  verify what the C tests wrote into DIR, and compress its *.plain files for them
"""

import gzip
import io
import pathlib
import random
import struct
import sys
import tarfile
import zipfile
import zlib

DATA = pathlib.Path(__file__).resolve().parent / "data" / "core"


# ---- inflate -----------------------------------------------------------------------------------------------------
def plains():
    rng = random.Random(1)
    words = [b"G1", b"X%d" % 7, b"layer", b"extrude", b"the", b"printer", b"\n", b" ", b"E0.0421", b"Z"]
    floats = b"".join(struct.pack("<f", (i % 977) * 0.125 + rng.random() * 1e-3) for i in range(6000))
    far = bytes(rng.randrange(256) for _ in range(300))
    return {
        "empty": b"",
        "one": b"a",
        "text": b"".join(rng.choice(words) for _ in range(12000)),
        "zeros": bytes(200000),
        "random": bytes(rng.randrange(256) for _ in range(9000)),
        "floats": floats,
        "far": far + bytes(32768 - 300) + far + b"abc" * 700 + far,
    }


def raw_deflate(data, level=6, strategy=zlib.Z_DEFAULT_STRATEGY, flush_every=0):
    c = zlib.compressobj(level, zlib.DEFLATED, -15, 9, strategy)
    if not flush_every:
        return c.compress(data) + c.flush()
    out = b""
    for i in range(0, len(data), flush_every):
        out += c.compress(data[i : i + flush_every]) + c.flush(zlib.Z_SYNC_FLUSH if i % 2 else zlib.Z_FULL_FLUSH)
    return out + c.flush()


def gzip_with_fields(data):
    head = b"\x1f\x8b\x08\x1e" + bytes(4) + b"\x00\x03"
    head += struct.pack("<H", 5) + b"extra" + b"name.txt\0" + b"a comment\0"
    head += struct.pack("<H", zlib.crc32(head) & 0xFFFF)
    return head + raw_deflate(data) + struct.pack("<II", zlib.crc32(data), len(data))


def make_inflate():
    all_plain = plains()
    sums = "".join(f"{name} {len(data)} {zlib.crc32(data)}\n" for name, data in all_plain.items())
    (DATA / "sums").write_text(sums)
    variants = {
        "l1": dict(level=1),
        "l9": dict(level=9),
        "fixed": dict(strategy=zlib.Z_FIXED),
        "huffman": dict(strategy=zlib.Z_HUFFMAN_ONLY),
        "rle": dict(strategy=zlib.Z_RLE),
        "flushes": dict(flush_every=1777),
    }
    for name in ("text", "far"):
        for v, args in variants.items():
            (DATA / f"{name}.{v}.raw").write_bytes(raw_deflate(all_plain[name], **args))
    for name, data in all_plain.items():
        (DATA / f"{name}.l6.zlib").write_bytes(zlib.compress(data, 6))
        (DATA / f"{name}.l6.raw").write_bytes(raw_deflate(data))
    (DATA / "random.l0.raw").write_bytes(raw_deflate(all_plain["random"], 0))
    (DATA / "one.l0.raw").write_bytes(raw_deflate(all_plain["one"], 0))
    (DATA / "text.fields.gz").write_bytes(gzip_with_fields(all_plain["text"]))
    text = all_plain["text"]
    members = b"".join(gzip.compress(p, mtime=0) for p in (text[:10000], b"", text[10000:]))
    (DATA / "text.members.gz").write_bytes(members)
    (DATA / "text.padded.gz").write_bytes(gzip.compress(text, mtime=0) + bytes(700))
    (DATA / "zeros.l9.gz").write_bytes(gzip.compress(all_plain["zeros"], 9, mtime=0))


# ---- tar -----------------------------------------------------------------------------------------------------------
def tar_bytes(entries, fmt=tarfile.PAX_FORMAT):
    out = io.BytesIO()
    with tarfile.open(fileobj=out, mode="w", format=fmt) as tar:
        for e in entries:
            info = tarfile.TarInfo(e["name"])
            info.type = e.get("type", tarfile.REGTYPE)
            info.linkname = e.get("link", "")
            info.mode = e.get("mode", 0o644)
            info.mtime = e.get("mtime", 1_700_000_000)
            data = e.get("data", b"")
            info.size = len(data)
            tar.addfile(info, io.BytesIO(data))
    return out.getvalue()


LONG_DIR = "d" * 90 + "/" + "e" * 80
LONG_NAME = "n" * 150


def normal_entries(long_names):
    entries = [
        {"name": "./", "type": tarfile.DIRTYPE, "mode": 0o755},
        {"name": "bin", "type": tarfile.DIRTYPE, "mode": 0o555},
        {"name": "bin/tool", "data": b"#!/bin/sh\n", "mode": 0o4755},
        {"name": "lib/libx.so.1", "data": b"x" * 1500},
        {"name": "lib/libx.so", "type": tarfile.SYMTYPE, "link": "libx.so.1"},
        {"name": "lib/again", "type": tarfile.LNKTYPE, "link": "lib/libx.so.1"},
        {"name": "lib/up", "type": tarfile.SYMTYPE, "link": "../bin/./tool"},
        {"name": "lib/fifo", "type": tarfile.FIFOTYPE},
        {"name": "empty", "data": b""},
        {"name": "block", "data": b"b" * 512},
        {"name": "block", "data": b"again" * 100, "mode": 0o600},
        {"name": "block", "type": tarfile.LNKTYPE, "link": "block"},
    ]
    if long_names:
        entries += [
            {"name": f"{LONG_DIR}/{LONG_NAME}", "data": b"long"},
            {"name": "longlink", "type": tarfile.SYMTYPE, "link": f"{LONG_DIR}/{LONG_NAME}"},
            {"name": "unicode/ü-ß.txt", "data": b"u"},
        ]
    else:
        entries += [{"name": "p" * 100 + "/" + "q" * 60, "data": b"prefix"}]  # ustar's prefix field
    return entries


def hostile():
    link = lambda name, to: {"name": name, "type": tarfile.SYMTYPE, "link": to}
    hard = lambda name, to: {"name": name, "type": tarfile.LNKTYPE, "link": to}
    file = lambda name: {"name": name, "data": b"evil"}
    folder = lambda name: {"name": name, "type": tarfile.DIRTYPE, "mode": 0o755}
    return {
        "absolute": [file("/tmp/physical-codec-escape")],
        "dotdot": [file("../escape")],
        "dotdot-inside": [file("a/../../escape")],
        "link-absolute": [link("out", "/tmp")],
        "link-up": [link("out", "..")],
        "link-up-deep": [link("a/out", "../..")],
        "link-down-up": [link("d/up", ".."), link("evil", "d/up/..")],
        "through-link": [folder("d"), link("s", "d"), file("s/f")],
        "through-self": [link("s", "."), file("s/s/f")],
        "dir-on-link": [link("s", "."), folder("s")],
        "hard-out": [hard("h", "../x")],
        "hard-absolute": [hard("h", "/etc/passwd")],
        "hard-to-link": [folder("a"), folder("a/b"), link("a/b/l", "../.."), hard("moved", "a/b/l")],
        "hard-through-link": [link("s", "."), file("f"), hard("h", "s/f")],
        "hard-missing": [hard("h", "nothing")],
        "file-on-dir": [folder("d"), file("d")],
        "empty-name": [file(".")],
    }


def make_tar():
    for fmt, name, long_names in (
        (tarfile.PAX_FORMAT, "pax", True),
        (tarfile.GNU_FORMAT, "gnu", True),
        (tarfile.USTAR_FORMAT, "ustar", False),
    ):
        (DATA / f"{name}.tar.gz").write_bytes(gzip.compress(tar_bytes(normal_entries(long_names), fmt), mtime=0))
    for name, entries in hostile().items():
        (DATA / f"hostile-{name}.tar.gz").write_bytes(gzip.compress(tar_bytes(entries), mtime=0))


# ---- zip -----------------------------------------------------------------------------------------------------------
def zip_bytes(prefix=b"", force64=False):
    text = plains()["text"][:5000]
    out = io.BytesIO()
    out.write(prefix)
    with zipfile.ZipFile(out, "a" if not prefix else "w") as z:
        for name, data, method, mode in (
            ("stored.txt", b"stored bytes", zipfile.ZIP_STORED, 0o644),
            ("dir/", b"", zipfile.ZIP_STORED, 0o755),
            ("dir/text.txt", text, zipfile.ZIP_DEFLATED, 0o755),
            ("ü.txt", "ü".encode(), zipfile.ZIP_DEFLATED, 0o600),
            ("empty", b"", zipfile.ZIP_DEFLATED, 0o644),
            ("bzip2", text, zipfile.ZIP_BZIP2, 0o644),
        ):
            info = zipfile.ZipInfo(name, (2020, 1, 1, 0, 0, 0))
            info.external_attr = (0o100000 | mode) << 16
            info.create_system = 3
            info.compress_type = method
            with z.open(info, "w", force_zip64=force64) as f:
                f.write(data)
        z.comment = b"a comment with PK\x05\x06 inside"
    return out.getvalue()


def zip64_bytes():
    """A small archive that keeps its sizes, offsets and counts only in the Zip64 records."""
    data = b"zip64 " * 100
    packed = raw_deflate(data)
    crc, name, full = zlib.crc32(data), b"big.bin", 0xFFFFFFFF
    local = struct.pack("<IHHHHHIIIHH", 0x04034B50, 45, 0, 8, 0, 33, crc, len(packed), len(data), len(name), 0)
    local += name + packed
    extra = struct.pack("<HHQQQ", 1, 24, len(data), len(packed), 0)
    central = struct.pack(
        "<IHHHHHHIIIHHHHHII", 0x02014B50, 45, 45, 0, 8, 0, 33, crc, full, full, len(name), len(extra), 0, 0, 0, 0, full
    )
    central += name + extra
    end64 = struct.pack("<IQHHIIQQQQ", 0x06064B50, 44, 45, 45, 0, 0, 1, 1, len(central), len(local))
    locator = struct.pack("<IIQI", 0x07064B50, 0, len(local) + len(central), 1)
    end = struct.pack("<IHHHHIIH", 0x06054B50, 0, 0, 0xFFFF, 0xFFFF, full, full, 0)
    return local + central + end64 + locator + end


def lying_zip(claimed):
    """One entry of a megabyte of zeros whose directory says it is `claimed` bytes long."""
    out = io.BytesIO()
    with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED) as z:
        z.writestr(zipfile.ZipInfo("bomb"), bytes(1 << 20), zipfile.ZIP_DEFLATED)
    data = bytearray(out.getvalue())
    at = data.index(b"PK\x01\x02")
    data[at + 24 : at + 28] = struct.pack("<I", claimed)
    return bytes(data)


def make_zip():
    (DATA / "normal.zip").write_bytes(zip_bytes())
    (DATA / "prefixed.zip").write_bytes(zip_bytes(prefix=b"#!/bin/sh\nexit 0\n" * 9))
    (DATA / "local64.zip").write_bytes(zip_bytes(force64=True))
    (DATA / "zip64.zip").write_bytes(zip64_bytes())
    (DATA / "bomb.zip").write_bytes(lying_zip(100))


# ---- png -----------------------------------------------------------------------------------------------------------
ADAM7 = [(0, 0, 8, 8), (4, 0, 8, 8), (0, 4, 4, 8), (2, 0, 4, 4), (0, 2, 2, 4), (1, 0, 2, 2), (0, 1, 1, 2)]
SAMPLES = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}


def chunk(kind, body):
    return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body))


def pack_row(values, depth):
    if depth == 16:
        return b"".join(struct.pack(">H", v) for v in values)
    if depth == 8:
        return bytes(values)
    bits = "".join(format(v, f"0{depth}b") for v in values)
    bits += "0" * (-len(bits) % 8)
    return bytes(int(bits[i : i + 8], 2) for i in range(0, len(bits), 8))


def paeth(a, b, c):
    p = a + b - c
    pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
    return a if pa <= pb and pa <= pc else b if pb <= pc else c


def filtered(kind, row, above, bpp):
    out = bytearray([kind])
    for i, x in enumerate(row):
        a = row[i - bpp] if i >= bpp else 0
        b = above[i] if above else 0
        c = above[i - bpp] if above and i >= bpp else 0
        out.append((x - [0, a, b, (a + b) // 2, paeth(a, b, c)][kind]) & 255)
    return bytes(out)


def picture(width, height, colour, depth, interlace, trns, seed):
    """A PNG and the 8-bit RGB(A) pixels it stands for."""
    rng = random.Random(seed)
    top = (1 << depth) - 1
    samples = SAMPLES[colour]
    entries = min(top + 1, 40) if colour == 3 else 0
    palette = [tuple(rng.randrange(256) for _ in range(3)) for _ in range(entries)]
    alphas = [rng.randrange(256) for _ in range(entries // 2)] if colour == 3 and trns else []
    pixels = [
        [[rng.randrange(entries if colour == 3 else top + 1) for _ in range(samples)] for _ in range(width)]
        for _ in range(height)
    ]
    key = pixels[height // 2][width // 2][:] if trns and colour in (0, 2) else None
    has_alpha = colour in (4, 6) or trns
    scale = lambda v: (v * 255 + top // 2) // top
    expected = bytearray()
    for row in pixels:
        for px in row:
            if colour == 3:
                i = px[0]
                expected += bytes(palette[i])
                if has_alpha:
                    expected.append(alphas[i] if i < len(alphas) else 255)
                continue
            expected += bytes([scale(px[0])] * 3) if colour in (0, 4) else bytes(scale(v) for v in px[:3])
            if colour in (4, 6):
                expected.append(scale(px[-1]))
            elif has_alpha:
                expected.append(0 if px == key else 255)
    body = bytearray()
    bpp = max(1, samples * depth // 8)
    kind = 0
    for x0, y0, dx, dy in ADAM7 if interlace else [(0, 0, 1, 1)]:
        columns = range(x0, width, dx)
        above = None
        for y in range(y0, height, dy):
            if not columns:
                break
            row = pack_row([v for x in columns for v in pixels[y][x]], depth)
            body += filtered(kind % 5, row, above, bpp)
            kind += 1
            above = row
    out = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, depth, colour, 0, 0, interlace))
    out += chunk(b"tEXt", b"made\0by the tests")
    if palette:
        out += chunk(b"PLTE", bytes(v for c in palette for v in c))
    if alphas:
        out += chunk(b"tRNS", bytes(alphas))
    if key is not None:
        out += chunk(b"tRNS", b"".join(struct.pack(">H", v) for v in key))
    packed = zlib.compress(bytes(body), 6)
    out += chunk(b"IDAT", packed[:11]) + chunk(b"IDAT", packed[11:]) + chunk(b"IEND", b"")
    return out, bytes(expected), 4 if has_alpha else 3


def make_png():
    seed = 0
    depths = {0: (1, 2, 4, 8, 16), 2: (8, 16), 3: (1, 2, 4, 8), 4: (8, 16), 6: (8, 16)}
    for colour, all_depths in depths.items():
        for depth in all_depths:
            for interlace in (0, 1):
                for trns in (False, True) if colour in (0, 2, 3) else (False,):
                    seed += 1
                    size = (19, 11) if seed % 3 else (33, 9)
                    png, pixels, channels = picture(*size, colour, depth, interlace, trns, seed)
                    name = f"c{colour}-d{depth}-i{interlace}-t{int(trns)}"
                    (DATA / f"{name}.png").write_bytes(png)
                    (DATA / f"{name}.pix").write_bytes(struct.pack("<III", *size, channels) + pixels)
    for w, h in ((1, 1), (2, 3), (5, 1), (1, 9)):  # some interlace passes are empty
        png, pixels, channels = picture(w, h, 2, 8, 1, False, w * 10 + h)
        (DATA / f"tiny-{w}x{h}.png").write_bytes(png)
        (DATA / f"tiny-{w}x{h}.pix").write_bytes(struct.pack("<III", w, h, channels) + pixels)


# ---- checking what the C code wrote -----------------------------------------------------------------------------
def read_png(data):
    """8-bit, not interlaced, as ours are. Returns width, height, channels, pixels."""
    assert data[:8] == b"\x89PNG\r\n\x1a\n", "signature"
    at, idat, palette, trns = 8, b"", b"", b""
    while at < len(data):
        n = struct.unpack(">I", data[at : at + 4])[0]
        kind, body = data[at + 4 : at + 8], data[at + 8 : at + 8 + n]
        assert struct.unpack(">I", data[at + 8 + n : at + 12 + n])[0] == zlib.crc32(kind + body), "chunk CRC"
        if kind == b"IHDR":
            w, h, depth, colour, _, _, interlace = struct.unpack(">IIBBBBB", body)
        idat += body if kind == b"IDAT" else b""
        palette = body if kind == b"PLTE" else palette
        trns = body if kind == b"tRNS" else trns
        at += 12 + n
    assert not interlace
    raw = zlib.decompress(idat)
    samples = SAMPLES[colour]
    stride = (w * samples * depth + 7) // 8
    bpp = max(1, samples * depth // 8)
    above, rows = bytearray(stride), []
    assert len(raw) == h * (stride + 1), "data length"
    for y in range(h):
        kind, row = raw[y * (stride + 1)], bytearray(raw[y * (stride + 1) + 1 : (y + 1) * (stride + 1)])
        if kind:
            for i in range(stride):
                a = row[i - bpp] if i >= bpp else 0
                b = above[i]
                c = above[i - bpp] if i >= bpp else 0
                row[i] = (row[i] + [0, a, b, (a + b) // 2, paeth(a, b, c)][kind]) & 255
        rows.append(bytes(row))
        above = row
    if colour != 3:
        assert depth == 8
        return w, h, samples, b"".join(rows)
    alpha = list(trns) + [255] * (256 - len(trns))
    out = bytearray()
    for row in rows:
        for x in range(w):
            i = (row[x * depth // 8] >> (8 - depth - x * depth % 8)) & ((1 << depth) - 1)
            out += palette[3 * i : 3 * i + 3]
            if trns:
                out.append(alpha[i])
    return w, h, 4 if trns else 3, bytes(out)


def check(folder):
    folder = pathlib.Path(folder)
    for path in sorted(folder.iterdir()):
        name, _, kind = path.name.rpartition(".")
        if kind == "raw":
            got = zlib.decompress(path.read_bytes(), -15)
            assert got == (folder / f"{name}.plain").read_bytes(), path.name
        elif kind == "zlib":
            assert zlib.decompress(path.read_bytes()) == (folder / f"{name}.plain").read_bytes(), path.name
        elif kind == "plain":
            data = path.read_bytes()
            (folder / f"{name}.py1").write_bytes(zlib.compress(data, 1))
            (folder / f"{name}.py9").write_bytes(zlib.compress(data, 9))
            (folder / f"{name}.pygz").write_bytes(gzip.compress(data, 6, mtime=0))
            sys.stdout.write(f"SIZE {name} {len(zlib.compress(data, 6))}\n")
        elif kind == "zip":
            with zipfile.ZipFile(path) as z:
                assert z.testzip() is None, path.name
                for i, info in enumerate(z.infolist()):
                    assert z.read(info) == (folder / f"{path.name}.{i}").read_bytes(), (path.name, info.filename)
                assert [n.filename for n in z.infolist()] == (folder / f"{path.name}.list").read_text(encoding="utf-8").split("\n")[:-1]
        elif kind == "png":
            w, h, channels, pixels = read_png(path.read_bytes())
            want = (folder / f"{name}.pix").read_bytes()
            assert struct.pack("<III", w, h, channels) == want[:12], (path.name, w, h, channels)
            assert pixels == want[12:], path.name
        elif kind == "golden":  # a path to a golden picture, and what the C code decoded from it
            w, h, channels, pixels = read_png(pathlib.Path(path.read_text(encoding="utf-8")).read_bytes())
            got = (folder / f"{name}.decoded").read_bytes()
            gw, gh, gc = struct.unpack("<III", got[:12])
            assert (gw, gh) == (w, h), path.name
            if gc != channels:
                assert (channels, gc) == (1, 3), (path.name, channels, gc)
                pixels = bytes(v for v in pixels for _ in range(3))
            assert got[12:] == pixels, path.name


def main():
    if len(sys.argv) == 3 and sys.argv[1] == "check":
        check(sys.argv[2])
        return
    DATA.mkdir(parents=True, exist_ok=True)
    for old in DATA.iterdir():
        old.unlink()
    make_inflate()
    make_tar()
    make_zip()
    make_png()
    total = sum(p.stat().st_size for p in DATA.iterdir())
    print(f"{len(list(DATA.iterdir()))} files, {total} bytes")


if __name__ == "__main__":
    main()
