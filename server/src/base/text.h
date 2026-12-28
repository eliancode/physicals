// TOML and XML readers.
#pragma once
#include "base/json.h"

// A TOML 1.0 document as a JSON tree (dates become strings). Messages name the line and column.
bool toml_parse(Arena *a, Str text, Json *out, Err *err);

// A pull parser for XML. Checks that tags match. No DTDs, no external entities, at most 256 levels deep.
typedef enum XmlEvent { XML_START, XML_EMPTY, XML_END, XML_TEXT, XML_EOF, XML_ERROR } XmlEvent;
typedef struct XmlAttr {
    Str name, value;
} XmlAttr; // the value has its entities replaced
typedef struct Xml {
    Arena *a;
    Str src;
    size_t pos;
    Str name;            // XML_START, XML_EMPTY, XML_END, with its prefix
    LIST(XmlAttr) attrs; // XML_START, XML_EMPTY
    Str text;            // XML_TEXT: entities replaced, CDATA included; raw slice of src when nothing had to change
    Str stack[256];
    int depth;
    Err err; // XML_ERROR
} Xml;
void xml_open(Xml *x, Arena *a, Str src);
XmlEvent xml_next(Xml *x);
Str xml_attr(const Xml *x, const char *name); // STR_NONE when absent
Str xml_escape(Arena *a, Str s);
