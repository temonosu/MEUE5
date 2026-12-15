# Desktop GUI (docs/spec/12-gui.md): Dear ImGui (docking branch) + GLFW + OpenGL 3.2 Core.
# Included by the top-level CMakeLists.txt when VFX_BUILD_GUI is ON. Only the vfxtool target depends on
# the fetched libraries, so VFX_BUILD_GUI=OFF still builds the CLI, the MCP server and the tests.
#
# Platforms: macOS (Apple Silicon) is the verified target. The Windows / Linux branches below are
# provided but untested.

include(FetchContent)

set(VFX_IMGUI_TAG "v1.91.9b-docking" CACHE STRING "Dear ImGui git tag (docking branch)")
set(VFX_GLFW_TAG "3.4" CACHE STRING "GLFW git tag")

FetchContent_Declare(vfx_imgui
  GIT_REPOSITORY https://github.com/ocornut/imgui.git
  GIT_TAG ${VFX_IMGUI_TAG}
  GIT_SHALLOW TRUE)

set(GLFW_BUILD_DOCS OFF CACHE BOOL "" FORCE)
set(GLFW_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(GLFW_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(GLFW_INSTALL OFF CACHE BOOL "" FORCE)
FetchContent_Declare(vfx_glfw
  GIT_REPOSITORY https://github.com/glfw/glfw.git
  GIT_TAG ${VFX_GLFW_TAG}
  GIT_SHALLOW TRUE)

FetchContent_MakeAvailable(vfx_imgui vfx_glfw)

find_package(OpenGL REQUIRED)

# GLFW is built by its own CMake project: silence its warnings so they do not pollute the build.
if(TARGET glfw AND NOT MSVC)
  target_compile_options(glfw PRIVATE -w)
endif()

# ---------------------------------------------------------------- Dear ImGui (static)
set(VFX_IMGUI_DIR ${vfx_imgui_SOURCE_DIR})
add_library(vfx_imgui STATIC
  ${VFX_IMGUI_DIR}/imgui.cpp
  ${VFX_IMGUI_DIR}/imgui_draw.cpp
  ${VFX_IMGUI_DIR}/imgui_tables.cpp
  ${VFX_IMGUI_DIR}/imgui_widgets.cpp
  ${VFX_IMGUI_DIR}/imgui_demo.cpp
  ${VFX_IMGUI_DIR}/backends/imgui_impl_glfw.cpp
  ${VFX_IMGUI_DIR}/backends/imgui_impl_opengl3.cpp
  ${VFX_IMGUI_DIR}/misc/cpp/imgui_stdlib.cpp)
target_include_directories(vfx_imgui SYSTEM PUBLIC ${VFX_IMGUI_DIR} ${VFX_IMGUI_DIR}/backends ${VFX_IMGUI_DIR}/misc/cpp)
target_link_libraries(vfx_imgui PUBLIC glfw OpenGL::GL)
target_compile_definitions(vfx_imgui PUBLIC IMGUI_DISABLE_OBSOLETE_FUNCTIONS)
if(APPLE)
  target_compile_definitions(vfx_imgui PUBLIC GL_SILENCE_DEPRECATION)
endif()
if(MSVC)
  target_compile_options(vfx_imgui PRIVATE /W0)
else()
  target_compile_options(vfx_imgui PRIVATE -w)
endif()
# GLFW headers are third-party too.
get_target_property(_vfx_glfw_inc glfw INTERFACE_INCLUDE_DIRECTORIES)
if(_vfx_glfw_inc)
  set_target_properties(glfw PROPERTIES INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${_vfx_glfw_inc}")
endif()

# ---------------------------------------------------------------- vfxtool
file(GLOB VFX_APP_SOURCES CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/src/app/*.cpp ${CMAKE_SOURCE_DIR}/src/app/*.h)
if(VFX_APP_SOURCES)
  add_executable(vfxtool ${VFX_APP_SOURCES})
  target_link_libraries(vfxtool PRIVATE vfx_all vfx_imgui glfw OpenGL::GL Threads::Threads)
  target_include_directories(vfxtool PRIVATE ${CMAKE_SOURCE_DIR}/src)
  if(APPLE)
    target_compile_definitions(vfxtool PRIVATE GL_SILENCE_DEPRECATION)
  elseif(WIN32)
    target_compile_definitions(vfxtool PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
  endif()
endif()
