# third_party

Vendored single-header dependencies (unmodified upstream files).

| Library | Version | License | Used for |
|---|---|---|---|
| nlohmann/json | v3.12.0 | MIT | JSON (project files, MCP) |
| stb_image / stb_image_write | master (2026-12) | MIT / Public Domain | PNG/TGA/HDR/JPG I/O |
| doctest | v2.5.3 | MIT | Unit tests |
| cpp-httplib | v0.70.0 | MIT | MCP Streamable HTTP transport |

Dear ImGui (docking) and GLFW are fetched by CMake `FetchContent` only when `VFX_BUILD_GUI=ON`.
