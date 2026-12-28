"""Writes aileron.hints: what FreeType's hinter does to Aileron at the two sizes the pictures use (14 and 18 px), so our
letters come out as Pillow's did without FreeType in the program. A developer tool, run once; needs a libfreetype.

    python3 aileron_hints.py /usr/lib/libfreetype.so aileron.ttf aileron.hints

The file: "AHNT", u8 number of sizes; per size u8 pixels, u16 glyphs; per glyph u8 advance in pixels, u16 points, and per
point i8 dx, i8 dy: the hinted point minus the plainly scaled one, in 1/64 px. Numbers are little endian.
"""

import ctypes as c
import struct
import sys

L, P = c.c_long, c.c_void_p


class Vector(c.Structure):
    _fields_ = [("x", L), ("y", L)]


class Outline(c.Structure):
    _fields_ = [("n_contours", c.c_ushort), ("n_points", c.c_ushort), ("points", c.POINTER(Vector)), ("tags", P),
                ("contours", P), ("flags", c.c_int)]


class Bitmap(c.Structure):
    _fields_ = [("rows", c.c_uint), ("width", c.c_uint), ("pitch", c.c_int), ("buffer", P), ("num_grays", c.c_ushort),
                ("pixel_mode", c.c_ubyte), ("palette_mode", c.c_ubyte), ("palette", P)]


class Slot(c.Structure):
    _fields_ = [("library", P), ("face", P), ("next", P), ("glyph_index", c.c_uint), ("generic", P * 2),
                ("metrics", L * 8), ("linear_h", L), ("linear_v", L), ("advance", Vector), ("format", c.c_int),
                ("bitmap", Bitmap), ("left", c.c_int), ("top", c.c_int), ("outline", Outline)]


class Face(c.Structure):
    _fields_ = [("num_faces", L), ("face_index", L), ("face_flags", L), ("style_flags", L), ("num_glyphs", L),
                ("family", P), ("style", P), ("num_fixed", c.c_int), ("sizes", P), ("num_charmaps", c.c_int),
                ("charmaps", P), ("generic", P * 2), ("bbox", L * 4), ("upem", c.c_ushort), ("short", c.c_short * 7),
                ("glyph", c.POINTER(Slot))]


def main(library, font, out):
    ft = c.CDLL(library)
    lib, face = P(), c.POINTER(Face)()
    assert not ft.FT_Init_FreeType(c.byref(lib))
    assert not ft.FT_New_Face(lib, font.encode(), L(0), c.byref(face))
    upem, glyphs = face.contents.upem, face.contents.num_glyphs
    unscaled = []
    for g in range(glyphs):  # FT_LOAD_NO_SCALE: the points in font units, composites put together
        assert not ft.FT_Load_Glyph(face, g, 1)
        o = face.contents.glyph.contents.outline
        unscaled.append([(o.points[i].x, o.points[i].y) for i in range(o.n_points)])
    data = bytearray(b"AHNT" + struct.pack("<B", 2))
    for size in (14, 18):
        assert not ft.FT_Set_Pixel_Sizes(face, 0, size)
        data += struct.pack("<BH", size, glyphs)
        for g in range(glyphs):
            assert not ft.FT_Load_Glyph(face, g, 0)  # FT_LOAD_DEFAULT, as Pillow's basic layout loads
            slot = face.contents.glyph.contents
            o = slot.outline
            assert o.n_points == len(unscaled[g])
            data += struct.pack("<BH", slot.advance.x >> 6, o.n_points)
            for i, (x, y) in enumerate(unscaled[g]):
                # floor(v * size * 64 / upem + 1/2), as font.c scales
                dx = o.points[i].x - (x * size * 128 + upem) // (2 * upem)
                dy = o.points[i].y - (y * size * 128 + upem) // (2 * upem)
                data += struct.pack("<bb", dx, dy)
    with open(out, "wb") as f:
        f.write(data)
    print(f"{glyphs} glyphs, {len(data)} bytes")


main(*sys.argv[1:])
