# Rigid-body module (src/nodes/phys, target vfx_nodes_phys). Spec: docs/spec/17-rigid-bodies.md
#
# The simulation uses Jolt Physics (MIT licence, https://github.com/jrouwe/JoltPhysics), fetched at a
# fixed release tag. Only the core library is built (no samples, unit tests, viewer, compute shaders,
# debug renderer, profiler or object streams) and its warnings are silenced.
#
# VFX_BUILD_PHYS=OFF skips the download: the module then compiles without Jolt (VFX_HAVE_JOLT=0). The
# node types stay registered (so the node catalogue, recipes and the spec trace do not change), but
# sim.rigidbody passes the pieces through unsimulated with a warning and geo.convexhull fails clearly.
option(VFX_BUILD_PHYS "Build the rigid-body simulation (fetches Jolt Physics)" ON)

if(VFX_BUILD_PHYS)
  include(FetchContent)
  # Options of Jolt's Build/CMakeLists.txt (v5.7.0). Set as cache values so the subproject's option()
  # calls keep them.
  set(TARGET_UNIT_TESTS OFF CACHE BOOL "" FORCE)
  set(TARGET_HELLO_WORLD OFF CACHE BOOL "" FORCE)
  set(TARGET_PERFORMANCE_TEST OFF CACHE BOOL "" FORCE)
  set(TARGET_SAMPLES OFF CACHE BOOL "" FORCE)
  set(TARGET_VIEWER OFF CACHE BOOL "" FORCE)
  set(ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
  set(ENABLE_ALL_WARNINGS OFF CACHE BOOL "" FORCE)
  set(USE_ASSERTS OFF CACHE BOOL "" FORCE)
  set(DOUBLE_PRECISION OFF CACHE BOOL "" FORCE)
  set(GENERATE_DEBUG_SYMBOLS OFF CACHE BOOL "" FORCE)
  set(INTERPROCEDURAL_OPTIMIZATION OFF CACHE BOOL "" FORCE)
  # Determinism: no FMA contraction, identical results for identical inputs run to run.
  set(CROSS_PLATFORM_DETERMINISTIC ON CACHE BOOL "" FORCE)
  set(FLOATING_POINT_EXCEPTIONS_ENABLED OFF CACHE BOOL "" FORCE)
  set(CPP_EXCEPTIONS_ENABLED OFF CACHE BOOL "" FORCE)
  set(CPP_RTTI_ENABLED OFF CACHE BOOL "" FORCE)
  set(DEBUG_RENDERER_IN_DEBUG_AND_RELEASE OFF CACHE BOOL "" FORCE)
  set(PROFILER_IN_DEBUG_AND_RELEASE OFF CACHE BOOL "" FORCE)
  set(ENABLE_OBJECT_STREAM OFF CACHE BOOL "" FORCE)
  set(JPH_USE_DX12 OFF CACHE BOOL "" FORCE)
  set(JPH_USE_VK OFF CACHE BOOL "" FORCE)
  set(JPH_USE_MTL OFF CACHE BOOL "" FORCE)
  set(JPH_USE_CPU_COMPUTE OFF CACHE BOOL "" FORCE)
  set(JPH_BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
  FetchContent_Declare(
    JoltPhysics
    GIT_REPOSITORY https://github.com/jrouwe/JoltPhysics.git
    GIT_TAG v5.7.0
    GIT_SHALLOW TRUE
    SOURCE_SUBDIR Build
    SYSTEM
    EXCLUDE_FROM_ALL)
  FetchContent_MakeAvailable(JoltPhysics)
  if(MSVC)
    target_compile_options(Jolt PRIVATE /W0)
  else()
    target_compile_options(Jolt PRIVATE -w)
  endif()
  set_target_properties(Jolt PROPERTIES POSITION_INDEPENDENT_CODE ON)
  target_link_libraries(vfx_nodes_phys PUBLIC Jolt)
  target_compile_definitions(vfx_nodes_phys PUBLIC VFX_HAVE_JOLT=1)
else()
  target_compile_definitions(vfx_nodes_phys PUBLIC VFX_HAVE_JOLT=0)
endif()
