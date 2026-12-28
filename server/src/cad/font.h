// Text on pictures: a small TrueType reader (cmap format 4, glyf, hmtx) and an anti-aliased rasteriser with exact
// coverage. Text is placed and anchored as Pillow's `ImageDraw.text` does with its basic layout: no kerning, one glyph
// per character, whole-pixel advances.
#pragma once
#include "codec/codec.h"

typedef struct Font Font;

// `hints` moves the points at some sizes the way FreeType's hinter does (see aileron_hints.py); it may be empty. Both
// must live as long as the font. A damaged glyph is found when it is drawn and then left out.
bool font_open(Arena *a, Str ttf, Str hints, const Font **out, Err *err);
const Font *font_default(Arena *a); // Aileron Regular with its hints, built in

typedef struct TextStyle {
    int size; // pixels per em
    uint8_t colour[3];
    const char *anchor; // where (x, y) is: "la", "ma", "ra", "mm", "rm", "rs", as Pillow names them
    int outline;        // width of a border around the letters, in pixels; 0: none
    uint8_t outline_colour[3];
} TextStyle;

int font_width(const Font *f, Str text, int size);                                        // in pixels
void font_draw(const Font *f, Image *img, double x, double y, Str text, TextStyle style); // img has 3 channels
