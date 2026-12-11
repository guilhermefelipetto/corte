#pragma once
// OpenGL 3.3 core, every function loaded at runtime through SDL (no libGL link, no GLEW).
#define SDL_MAIN_HANDLED
#define GL_GLEXT_PROTOTYPES 1   // prototypes only so decltype() can name the pointer types; never called directly
#include <SDL.h>
#include <SDL_opengl.h>

#define CORTE_GL_FUNCS(X)                                                                                   \
    X(glGenTextures) X(glDeleteTextures) X(glBindTexture) X(glTexImage2D) X(glTexSubImage2D)               \
    X(glTexParameteri) X(glPixelStorei) X(glViewport) X(glClear) X(glClearColor) X(glEnable) X(glDisable)  \
    X(glBlendFuncSeparate) X(glScissor) X(glDrawArrays) X(glReadPixels) X(glGetString) X(glGetIntegerv)    \
    X(glGetError) X(glFlush) X(glFinish) X(glActiveTexture) X(glGenFramebuffers) X(glDeleteFramebuffers)   \
    X(glBindFramebuffer) X(glFramebufferTexture2D) X(glCheckFramebufferStatus) X(glCreateShader)           \
    X(glShaderSource) X(glCompileShader) X(glGetShaderiv) X(glGetShaderInfoLog) X(glCreateProgram)         \
    X(glAttachShader) X(glLinkProgram) X(glGetProgramiv) X(glGetProgramInfoLog) X(glDeleteShader)          \
    X(glDeleteProgram) X(glUseProgram) X(glGetUniformLocation) X(glUniform1i) X(glUniform1f)              \
    X(glUniform4f) X(glGenVertexArrays) X(glBindVertexArray) X(glDeleteVertexArrays) X(glGenBuffers)       \
    X(glBindBuffer) X(glBufferData) X(glDeleteBuffers) X(glVertexAttribPointer)                            \
    X(glEnableVertexAttribArray) X(glGenSamplers) X(glBindSampler) X(glSamplerParameteri)                  \
    X(glDeleteSamplers)

#define CORTE_GL_DECL(name) extern decltype(&::name) p_##name;
CORTE_GL_FUNCS(CORTE_GL_DECL)
#undef CORTE_GL_DECL

// From here on, glFoo means the loaded pointer.
#define glGenTextures p_glGenTextures
#define glDeleteTextures p_glDeleteTextures
#define glBindTexture p_glBindTexture
#define glTexImage2D p_glTexImage2D
#define glTexSubImage2D p_glTexSubImage2D
#define glTexParameteri p_glTexParameteri
#define glPixelStorei p_glPixelStorei
#define glViewport p_glViewport
#define glClear p_glClear
#define glClearColor p_glClearColor
#define glEnable p_glEnable
#define glDisable p_glDisable
#define glBlendFuncSeparate p_glBlendFuncSeparate
#define glScissor p_glScissor
#define glDrawArrays p_glDrawArrays
#define glReadPixels p_glReadPixels
#define glGetString p_glGetString
#define glGetIntegerv p_glGetIntegerv
#define glGetError p_glGetError
#define glFlush p_glFlush
#define glFinish p_glFinish
#define glActiveTexture p_glActiveTexture
#define glGenFramebuffers p_glGenFramebuffers
#define glDeleteFramebuffers p_glDeleteFramebuffers
#define glBindFramebuffer p_glBindFramebuffer
#define glFramebufferTexture2D p_glFramebufferTexture2D
#define glCheckFramebufferStatus p_glCheckFramebufferStatus
#define glCreateShader p_glCreateShader
#define glShaderSource p_glShaderSource
#define glCompileShader p_glCompileShader
#define glGetShaderiv p_glGetShaderiv
#define glGetShaderInfoLog p_glGetShaderInfoLog
#define glCreateProgram p_glCreateProgram
#define glAttachShader p_glAttachShader
#define glLinkProgram p_glLinkProgram
#define glGetProgramiv p_glGetProgramiv
#define glGetProgramInfoLog p_glGetProgramInfoLog
#define glDeleteShader p_glDeleteShader
#define glDeleteProgram p_glDeleteProgram
#define glUseProgram p_glUseProgram
#define glGetUniformLocation p_glGetUniformLocation
#define glUniform1i p_glUniform1i
#define glUniform1f p_glUniform1f
#define glUniform4f p_glUniform4f
#define glGenVertexArrays p_glGenVertexArrays
#define glBindVertexArray p_glBindVertexArray
#define glDeleteVertexArrays p_glDeleteVertexArrays
#define glGenBuffers p_glGenBuffers
#define glBindBuffer p_glBindBuffer
#define glBufferData p_glBufferData
#define glDeleteBuffers p_glDeleteBuffers
#define glVertexAttribPointer p_glVertexAttribPointer
#define glEnableVertexAttribArray p_glEnableVertexAttribArray
#define glGenSamplers p_glGenSamplers
#define glBindSampler p_glBindSampler
#define glSamplerParameteri p_glSamplerParameteri
#define glDeleteSamplers p_glDeleteSamplers

bool loadGL(std::string& missing);   // after a context is current
bool glThreadOK();                   // true on the thread that owns the context, while it exists
