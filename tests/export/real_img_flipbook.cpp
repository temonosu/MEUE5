// Compiles the real img.flipbook node (src/nodes/imgfx) into this test binary: test_export links only the
// export and base modules, and REQ-EXPORT-011 requires out.flipbook to build the same atlas as img.flipbook.
// The node registers itself.
#include "nodes/imgfx/img_flipbook.cpp" // NOLINT(bugprone-suspicious-include)
