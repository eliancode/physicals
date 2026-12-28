// Comparing an answer with a golden as tests/golden/cad/compare.py does: the same tolerances by field, numbers inside
// texts, lists that may come in any order, and the thinnest walls. Keep the two in step.
#pragma once
#include "base/json.h"

// True when `got` matches `want`. Otherwise one line per difference goes into `why`.
bool json_near(const Json *want, const Json *got, Buf *why);
