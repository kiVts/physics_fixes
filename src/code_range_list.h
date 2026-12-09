#pragma once
#include "code_ranges.h"

// The DLL's blocks of generated code with call frames (cut_probes, overlay_cells), described for the diagnostics
// sampler through the one swml_code_ranges export (code_range_list.cpp). A block is never freed; up to 8.
// Returns false when the list is full (the block then works, but sampled stacks stop at it).
bool publish_code_range(const SwmlCodeRange& range);
