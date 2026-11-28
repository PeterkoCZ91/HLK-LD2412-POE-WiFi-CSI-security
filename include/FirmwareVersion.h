#pragma once

#ifndef FW_VERSION
#error "FW_VERSION must be defined by the PlatformIO environment"
#endif

// Stable, machine-readable marker for release tooling. Framework binaries also
// contain semantic-version strings, so a bare vX.Y.Z search is ambiguous.
#define FW_VERSION_BINARY_MARKER "POE2412_FW_VERSION=" FW_VERSION

// Commit the image was built from. Injected by tools/pio_build_info.py; falls
// back to "unknown" outside a git checkout / without the script.
#ifndef FW_GIT_SHA
#define FW_GIT_SHA "unknown"
#endif
#ifndef FW_GIT_DIRTY
#define FW_GIT_DIRTY 0
#endif
