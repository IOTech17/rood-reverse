// Shared between the editor's files (not part of the C interface).
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace ed {

// The inspector (inspector.cpp): Globals list and the value tree, from the
// type database written by port/tools/typedb.py (EXE.types).
void inspector_windows(bool* showGlobals, bool* showInspector);
extern const char* const kGlobals;
extern const char* const kInspector;
// Opens a global (by name) in the Inspector.
void inspector_open(const char* name);

// Memory the editor may read: the process's readable mappings
// (/proc/self/maps), so a stale or garbage pointer is shown, never followed.
bool readable(uintptr_t addr, size_t size);

} // namespace ed
