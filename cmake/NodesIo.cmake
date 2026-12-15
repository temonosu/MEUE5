# External mesh import (src/nodes/io): cgltf (glTF 2.0) and ufbx (FBX), vendored under third_party.
# Spec: docs/spec/15-mesh-import.md. The third-party translation units are compiled without warnings
# (their code is unmodified upstream); our own sources keep the project warning flags.
set(VFX_IO_THIRD_PARTY ${CMAKE_SOURCE_DIR}/third_party/cgltf/cgltf.c ${CMAKE_SOURCE_DIR}/third_party/ufbx/ufbx.c)
target_sources(vfx_nodes_io PRIVATE ${VFX_IO_THIRD_PARTY})
if(MSVC)
  set_source_files_properties(${VFX_IO_THIRD_PARTY} PROPERTIES COMPILE_OPTIONS "/w")
else()
  set_source_files_properties(${VFX_IO_THIRD_PARTY} PROPERTIES COMPILE_OPTIONS "-w")
endif()
