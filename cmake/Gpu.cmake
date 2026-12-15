# GPU renderer (docs/spec/18-gpu-renderer.md). Included by the top-level CMakeLists.txt when this file
# exists; the vfx_gpu target only exists with VFX_BUILD_GPU=ON, and everything builds without it.
#
# Platforms: macOS uses an off-screen CGL context (OpenGL 4.1 Core Profile, OpenGL.framework; no
# window, no GLFW). Linux (EGL) and Windows (WGL) are not implemented yet: on those platforms the
# module compiles a stub that reports the GPU as unavailable with a reason, and every render call
# falls back to the CPU renderer.
if(TARGET vfx_gpu)
  if(APPLE)
    find_library(VFX_OPENGL_FRAMEWORK OpenGL REQUIRED)
    target_compile_definitions(vfx_gpu PRIVATE VFX_GPU_CGL=1 GL_SILENCE_DEPRECATION)
    # PUBLIC so that every binary that links the module's objects (tests, CLI, GUI) gets the framework.
    target_link_libraries(vfx_gpu PUBLIC ${VFX_OPENGL_FRAMEWORK})
  endif()
endif()
