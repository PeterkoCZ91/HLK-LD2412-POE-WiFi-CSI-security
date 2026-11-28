#pragma once
// Pure formatting of the build id ("<sha>" or "<sha>-dirty"). No Arduino deps.
#include <stddef.h>
#include <stdio.h>

// Writes the id into out (always NUL-terminated when size > 0). A null/empty
// sha becomes "unknown". Returns the number of characters written.
inline size_t fwBuildId(char* out, size_t size, const char* sha, bool dirty) {
    if (!out || size == 0) return 0;
    const char* s = (sha && sha[0]) ? sha : "unknown";
    int n = snprintf(out, size, dirty ? "%s-dirty" : "%s", s);
    return n < 0 ? 0 : ((size_t)n < size ? (size_t)n : size - 1);
}
