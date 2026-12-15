// OpenGL 3.2 Core declarations. macOS ships them in OpenGL/gl3.h; on Linux the system headers with
// prototypes are used. (Windows / Linux builds are provided but untested, see docs/spec/12-gui.md §6.)
#pragma once
#if defined(__APPLE__)
#include <OpenGL/gl3.h>
#else
#define GL_GLEXT_PROTOTYPES 1
#include <GL/gl.h>
#include <GL/glext.h>
#endif
