// The JSON Schema of the API and the events, as the Rust server printed it (with its final newline).
#include "types/types.h"

static const char schema[] = {
#embed "print-schema.json"
};

Str print_schema(void) { return (Str){schema, sizeof(schema)}; }
