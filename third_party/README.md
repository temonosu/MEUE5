# third_party

Vendored single-header dependencies (unmodified upstream files).

| Library | Version | License | Used for |
|---|---|---|---|
| nlohmann/json | v3.12.0 | MIT | JSON (project files, MCP) |
| stb_image / stb_image_write | master (2026-12) | MIT / Public Domain | PNG/TGA/HDR/JPG I/O |
| doctest | v2.5.3 | MIT | Unit tests |
| cpp-httplib | v0.70.0 | MIT | MCP Streamable HTTP transport |
| cgltf (`cgltf/cgltf.h`) | v1.15 (github.com/jkuhlmann/cgltf, tag v1.15) | MIT (`cgltf/LICENSE`) | glTF 2.0 import (`geo.load`); `cgltf/cgltf.c` is our one-line implementation unit |
| ufbx (`ufbx/ufbx.h`, `ufbx/ufbx.c`) | v0.25.0 (github.com/ufbx/ufbx, tag v0.25.0) | MIT or public domain (Unlicense), see `ufbx/LICENSE` | FBX import (`geo.load`) |

Dear ImGui (docking) and GLFW are fetched by CMake `FetchContent` only when `VFX_BUILD_GUI=ON`.

cgltf and ufbx are compiled into `vfx_nodes_io` by `cmake/NodesIo.cmake` with warnings disabled for those translation units only.
