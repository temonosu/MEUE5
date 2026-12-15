cmake_minimum_required(VERSION 3.24)
project(VFXTool VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

option(VFX_BUILD_GUI "Build the desktop application (fetches Dear ImGui and GLFW)" ON)
option(VFX_BUILD_TESTS "Build unit tests" ON)

if(MSVC)
  add_compile_options(/W3 /utf-8 /bigobj)
  add_compile_definitions(_CRT_SECURE_NO_WARNINGS NOMINMAX)
else()
  add_compile_options(-Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers)
endif()

find_package(Threads REQUIRED)

# ---------------------------------------------------------------- third party (vendored single headers)
add_library(vfx_third_party INTERFACE)
target_include_directories(vfx_third_party SYSTEM INTERFACE ${CMAKE_SOURCE_DIR}/third_party ${CMAKE_SOURCE_DIR}/third_party/stb
                                                          ${CMAKE_SOURCE_DIR}/third_party/doctest ${CMAKE_SOURCE_DIR}/third_party/httplib)

# ---------------------------------------------------------------- libraries
# Sources are globbed per module so that adding a node file needs no build-system edit.
function(vfx_module name kind dir)
  file(GLOB_RECURSE srcs CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/${dir}/*.cpp ${CMAKE_SOURCE_DIR}/${dir}/*.h)
  if(NOT srcs)
    set(srcs ${CMAKE_SOURCE_DIR}/cmake/empty.cpp)
  endif()
  add_library(${name} ${kind} ${srcs})
  target_include_directories(${name} PUBLIC ${CMAKE_SOURCE_DIR}/src)
  target_link_libraries(${name} PUBLIC vfx_third_party Threads::Threads ${ARGN})
endfunction()

vfx_module(vfx_core STATIC src/core)
# Node modules self-register through static initialisers, so they are OBJECT libraries: every object
# file is linked into the final binary (a static library would drop "unreferenced" node files).
set(VFX_NODE_MODULES)
function(vfx_node_module name dir)
  vfx_module(${name} OBJECT ${dir} vfx_core ${ARGN})
  set(VFX_NODE_MODULES ${VFX_NODE_MODULES} ${name} PARENT_SCOPE)
endfunction()
vfx_node_module(vfx_nodes_base src/nodes/base)      # reference nodes + typed utilities (stable)
vfx_node_module(vfx_nodes_geo src/nodes/geo)        # geometry generators and curve tools
vfx_node_module(vfx_nodes_geomod src/nodes/geomod)  # geometry deformers and topology tools
vfx_node_module(vfx_nodes_geoattr src/nodes/geoattr) # attribute, UV and colour tools
vfx_node_module(vfx_nodes_img src/nodes/img)        # image generators, colour and channel ops
vfx_node_module(vfx_nodes_imgfx src/nodes/imgfx)    # image filters and time-based image nodes
vfx_node_module(vfx_nodes_sim src/nodes/sim)        # particle and fluid simulations
vfx_node_module(vfx_nodes_vol src/nodes/vol)        # volumes and vector fields
vfx_node_module(vfx_nodes_flow src/nodes/flow)      # subnet inputs / outputs, loops, asset plumbing
vfx_node_module(vfx_nodes_io src/nodes/io)          # external mesh import (OBJ, glTF, FBX, PLY, STL)
vfx_node_module(vfx_nodes_phys src/nodes/phys)      # rigid-body simulation
vfx_node_module(vfx_nodes_liquid src/nodes/liquid)  # liquid simulation, particle surfacing
vfx_node_module(vfx_nodes_fx src/nodes/fx)          # effect layers and scenes (complete-effect preview)
vfx_node_module(vfx_render src/render)              # renderers (CPU reference, backend dispatch) + render nodes
option(VFX_BUILD_GPU "Build the GPU renderer (OpenGL)" ON)
if(VFX_BUILD_GPU)
  vfx_node_module(vfx_gpu src/gpu)                  # GPU renderer; registers itself like a node module
endif()
vfx_node_module(vfx_export src/export)              # file writers + export nodes
vfx_module(vfx_session STATIC src/session vfx_core vfx_render)
# Per-module build settings (third-party dependencies, platform libraries) live next to the build
# script so that a module can change them without touching this file.
foreach(part NodesFlow NodesIo NodesPhys NodesLiquid NodesFx Gpu)
  if(EXISTS ${CMAKE_SOURCE_DIR}/cmake/${part}.cmake)
    include(cmake/${part}.cmake)
  endif()
endforeach()
include(cmake/EmbedRecipes.cmake) # presets/recipes/*.json -> generated source
target_sources(vfx_session PRIVATE ${VFX_RECIPES_SOURCE})
vfx_module(vfx_mcp STATIC src/mcp vfx_session)

# Everything a full application needs.
add_library(vfx_all INTERFACE)
target_link_libraries(vfx_all INTERFACE vfx_mcp vfx_session ${VFX_NODE_MODULES} vfx_core)
foreach(m ${VFX_NODE_MODULES})
  target_link_libraries(vfx_all INTERFACE $<TARGET_OBJECTS:${m}>)
endforeach()

# ---------------------------------------------------------------- executables
file(GLOB cli_srcs CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/src/cli/*.cpp)
if(cli_srcs)
  add_executable(vfxtool-cli ${cli_srcs})
  target_link_libraries(vfxtool-cli PRIVATE vfx_all)
endif()

if(VFX_BUILD_GUI AND EXISTS ${CMAKE_SOURCE_DIR}/cmake/Gui.cmake)
  include(cmake/Gui.cmake)
endif()

# ---------------------------------------------------------------- tests
if(VFX_BUILD_TESTS)
  enable_testing()
  # vfx_test(<name> <libs...>): builds tests/<name>/*.cpp into test_<name>.
  function(vfx_test name)
    file(GLOB srcs CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/tests/${name}/*.cpp)
    if(NOT srcs)
      return()
    endif()
    add_executable(test_${name} ${srcs} ${CMAKE_SOURCE_DIR}/tests/test_main.cpp)
    target_link_libraries(test_${name} PRIVATE ${ARGN} vfx_core vfx_third_party)
    target_include_directories(test_${name} PRIVATE ${CMAKE_SOURCE_DIR}/tests)
    target_compile_definitions(test_${name} PRIVATE VFX_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
    add_test(NAME ${name} COMMAND test_${name})
  endfunction()

  vfx_test(core)
  vfx_test(base vfx_nodes_base)
  vfx_test(geo vfx_nodes_geo vfx_nodes_base)
  vfx_test(geomod vfx_nodes_geomod vfx_nodes_base)
  vfx_test(geoattr vfx_nodes_geoattr vfx_nodes_base)
  vfx_test(img vfx_nodes_img vfx_nodes_base)
  vfx_test(imgfx vfx_nodes_imgfx vfx_nodes_base)
  vfx_test(sim vfx_nodes_sim vfx_nodes_base)
  vfx_test(vol vfx_nodes_vol vfx_nodes_base)
  vfx_test(render vfx_render vfx_nodes_base)
  vfx_test(export vfx_export vfx_nodes_base)
  vfx_test(flow vfx_nodes_flow vfx_nodes_geo vfx_nodes_geomod vfx_nodes_geoattr vfx_nodes_img vfx_nodes_base)
  vfx_test(io vfx_nodes_io vfx_export vfx_nodes_geo vfx_nodes_geomod vfx_nodes_base)
  vfx_test(phys vfx_nodes_phys vfx_export vfx_nodes_geo vfx_nodes_geomod vfx_nodes_geoattr vfx_nodes_base)
  vfx_test(liquid vfx_nodes_liquid vfx_export vfx_nodes_vol vfx_nodes_geo vfx_nodes_geomod vfx_nodes_base)
  vfx_test(fx vfx_nodes_fx vfx_render vfx_export vfx_nodes_sim vfx_nodes_geo vfx_nodes_img vfx_nodes_imgfx vfx_nodes_base)
  if(TARGET vfx_gpu)
    vfx_test(gpu vfx_gpu vfx_render vfx_export vfx_nodes_fx vfx_nodes_sim vfx_nodes_vol vfx_nodes_geo vfx_nodes_geomod vfx_nodes_img vfx_nodes_imgfx vfx_nodes_base)
  endif()
  vfx_test(session vfx_all)
  vfx_test(mcp vfx_all)

  # Command-line front end: a scripted session, the node catalogue and the spec <-> code trace.
  if(TARGET vfxtool-cli)
    add_test(NAME cli_batch COMMAND vfxtool-cli batch ${CMAKE_SOURCE_DIR}/tests/cli/smoke.json)
    add_test(NAME cli_nodes COMMAND vfxtool-cli nodes --json)
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND AND EXISTS ${CMAKE_SOURCE_DIR}/tools/trace.py AND EXISTS ${CMAKE_SOURCE_DIR}/docs/spec)
      add_test(NAME spec_trace COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/trace.py --check --cli $<TARGET_FILE:vfxtool-cli>
               WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    endif()
    # The command tables, recipe list and counts in the documents are generated from the binary.
    if(Python3_Interpreter_FOUND AND EXISTS ${CMAKE_SOURCE_DIR}/tools/gen_docs.py AND EXISTS ${CMAKE_SOURCE_DIR}/docs/spec)
      add_test(NAME docs_generated COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/gen_docs.py --check --cli $<TARGET_FILE:vfxtool-cli>
               WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    endif()
  endif()
  # Desktop application: its built-in self-test (hidden window, offscreen framebuffer; needs OpenGL 3.2).
  if(TARGET vfxtool)
    add_test(NAME gui_selftest COMMAND vfxtool --selftest ${CMAKE_BINARY_DIR}/gui_selftest)
    set_tests_properties(gui_selftest PROPERTIES TIMEOUT 600 LABELS "gui")
  endif()
endif()
