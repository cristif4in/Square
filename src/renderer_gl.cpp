/* OpenGL 3.1 backend
 */

#include "renderer_gl.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iostream>

namespace sqrl {

/* things that idk. */
#if defined(_WIN32) || defined(__MINGW32__)
typedef HGLRC (WINAPI *PFNWGLCREATECONTEXT)(HDC);
typedef BOOL  (WINAPI *PFNWGLMAKECURRENT)(HDC, HGLRC);
typedef BOOL  (WINAPI *PFNWGLDELETECONTEXT)(HGLRC);
typedef PROC  (WINAPI *PFNWGLGETPROCADDRESS)(LPCSTR);
typedef BOOL  (WINAPI *PFNWGLSHARELISTS)(HGLRC, HGLRC);

static PFNWGLCREATECONTEXT   p_wglCreateContext = nullptr;
static PFNWGLMAKECURRENT     p_wglMakeCurrent = nullptr;
static PFNWGLDELETECONTEXT   p_wglDeleteContext = nullptr;
static PFNWGLGETPROCADDRESS  p_wglGetProcAddress = nullptr;
static PFNWGLSHARELISTS      p_wglShareLists = nullptr;

/* OpenGL 3.1 types/constants not present in Windows gl.h (GL 1.1 only). */
#ifndef GL_GLEXT_PROTOTYPES
typedef char GLchar;
typedef long long GLsizeiptr;

#define GL_VERTEX_SHADER          0x8B31
#define GL_FRAGMENT_SHADER        0x8B30
#define GL_COMPILE_STATUS         0x8B81
#define GL_LINK_STATUS            0x8B82
#define GL_INFO_LOG_LENGTH        0x8B84
#define GL_FRAMEBUFFER            0x8D40
#define GL_RENDERBUFFER           0x8D41
#define GL_COLOR_ATTACHMENT0      0x8CE0
#define GL_FRAMEBUFFER_COMPLETE   0x8CD5
#define GL_RGBA8                  0x8058
#define GL_BGRA                   0x80E1
#define GL_UNSIGNED_BYTE          0x1401
#define GL_CLAMP_TO_EDGE          0x812F
#define GL_TEXTURE_2D             0x0DE1
#define GL_TEXTURE_MIN_FILTER     0x2801
#define GL_TEXTURE_MAG_FILTER     0x2800
#define GL_TEXTURE_WRAP_S         0x2802
#define GL_TEXTURE_WRAP_T         0x2803
#define GL_LINEAR                 0x2601
#define GL_FRAMEBUFFER_BINDING    0x8CA6
#define GL_VIEWPORT               0x0BA2
#define GL_COLOR_BUFFER_BIT       0x00004000
#define GL_FALSE                  0
#define GL_TRUE                   1
#define GL_TRIANGLE_STRIP         0x0005
#define GL_ARRAY_BUFFER           0x8892
#define GL_STATIC_DRAW            0x88E4
#define GL_DYNAMIC_DRAW           0x88E8
#define GL_FLOAT                  0x1406
#define GL_TRIANGLES              0x0004
#define GL_ELEMENT_ARRAY_BUFFER   0x8893
#define GL_VERTEX_ARRAY           0x8074
#define GL_NORMAL_ARRAY           0x8075
#define GL_COLOR_ARRAY            0x8076
#define GL_TEXTURE_COORD_ARRAY    0x8078
#define GL_CURRENT_RASTER_POSITION 0x0B07
#define GL_TEXTURE0               0x84C0
#define GL_SCISSOR_BOX            0x0C10
#define GL_SCISSOR_TEST           0x0C11
#define GL_DITHER                 0x0BD0
#define GL_CULL_FACE              0x0B44
#define GL_DEPTH_TEST             0x0B71
#define GL_BLEND                  0x0BE2
#define GL_STENCIL_TEST           0x0B90 /* i think these are errors..  ? */
#define GL_LINE_WIDTH             0x0B21
#define GL_POLYGON_MODE           0x0B40
#define GL_POLYGON_OFFSET_FACTOR  0x8038
#define GL_POLYGON_OFFSET_UNITS   0x2A00
#define GL_POLYGON_OFFSET_FILL    0x8037
#define GL_SAMPLE_ALPHA_TO_COVERAGE 0x809E
#define GL_SAMPLE_COVERAGE        0x80A0
#define GL_BLEND_SRC_RGB          0x80C9
#define GL_BLEND_DST_RGB          0x80CA
#define GL_BLEND_SRC_ALPHA        0x80CB
#define GL_BLEND_DST_ALPHA        0x80CC
#define GL_FUNC_ADD               0x8006
#define GL_SRC_ALPHA              0x0302
#define GL_ONE_MINUS_SRC_ALPHA    0x0303
#define GL_ONE                    1
#define GL_ZERO                   0
#define GL_SRC_COLOR              0x0300
#define GL_DST_COLOR              0x0306
#define GL_ONE_MINUS_DST_COLOR    0x0307
#define GL_ONE_MINUS_DST_ALPHA    0x0305
#define GL_ONE_MINUS_SRC_COLOR    0x0301
#define GL_FUNC_SUBTRACT          0x800A
#define GL_FUNC_REVERSE_SUBTRACT  0x800B
#define GL_CONSTANT_COLOR         0x8001
#define GL_ONE_MINUS_CONSTANT_COLOR 0x8002
#define GL_CONSTANT_ALPHA         0x8003
#define GL_ONE_MINUS_CONSTANT_ALPHA 0x8004
#define GL_BLEND_COLOR            0x800D
#define GL_ARRAY_BUFFER_BINDING   0x8894
#define GL_VERTEX_ATTRIB_ARRAY_ENABLED 0x8622
#define GL_VERTEX_ATTRIB_ARRAY_SIZE 0x8623
#define GL_VERTEX_ATTRIB_ARRAY_STRIDE 0x8624
#define GL_VERTEX_ATTRIB_ARRAY_TYPE 0x8625
#define GL_VERTEX_ATTRIB_ARRAY_NORMALIZED 0x8626
#define GL_VERTEX_ATTRIB_ARRAY_POINTER 0x8627
#define GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING 0x889F
#define GL_MAX_VERTEX_ATTRIBS     0x8869
#define GL_MAX_VERTEX_UNIFORM_COMPONENTS 0x8DE6
#define GL_MAX_FRAGMENT_UNIFORM_COMPONENTS 0x8DE4
#define GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS 0x8B4D
#define GL_MAX_TEXTURE_IMAGE_UNITS 0x8872
#define GL_MAX_VERTEX_TEXTURE_IMAGE_UNITS 0x8B4C
#define GL_MAX_RENDERBUFFER_SIZE  0x84E8
#define GL_MAX_VIEWPORT_DIMS      0x0D3A
#define GL_LINEAR_MIPMAP_LINEAR   0x2703
#define GL_LINEAR_MIPMAP_NEAREST  0x2701
#define GL_NEAREST_MIPMAP_LINEAR  0x2702
#define GL_NEAREST_MIPMAP_NEAREST 0x2700
#define GL_GENERATE_MIPMAP        0x8291
#define GL_TEXTURE_MAX_ANISOTROPY_EXT 0x84FE
#define GL_RGBA                   0x1908
#define GL_RGB                    0x1907
#define GL_LUMINANCE              0x1909
#ifndef GL_ALPHA
#define GL_ALPHA                  0x1902
#endif
#define GL_UNSIGNED_SHORT_5_6_5   0x8363
#define GL_UNSIGNED_SHORT_4_4_4_4 0x8033
#define GL_UNSIGNED_SHORT_5_5_5_1 0x8034
#define GL_UNSIGNED_INT_8_8_8_8   0x8035
#define GL_UNSIGNED_INT_8_8_8_8_REV 0x8367
#define GL_UNSIGNED_SHORT_5_6_5_REV 0x8364
#define GL_UNSIGNED_SHORT_4_4_4_4_REV 0x8365
#define GL_UNSIGNED_SHORT_5_5_5_1_REV 0x8366
#define GL_DEPTH_COMPONENT        0x1902
#define GL_STENCIL_INDEX          0x1901
#define GL_DEPTH_STENCIL          0x84F9
#define GL_DEPTH24_STENCIL8       0x88F0
#define GL_UNSIGNED_INT_24_8      0x84FA
#define GL_FLOAT_32_UNSIGNED_INT_24_8_REV 0x8DAD
#define GL_UNSIGNED_NORMALIZED    0x8C17
#define GL_SRGB                   0x8C40
#define GL_SRGB8                  0x8C41
#define GL_SRGB8_ALPHA8           0x8C43
#define GL_COMPARE_REF_TO_TEXTURE 0x884E
#define GL_TEXTURE_COMPARE_MODE   0x884C
#define GL_TEXTURE_COMPARE_FUNC   0x884D
#define GL_TEXTURE_CUBE_MAP       0x8513
#define GL_TEXTURE_CUBE_MAP_POSITIVE_X 0x8515
#define GL_TEXTURE_CUBE_MAP_NEGATIVE_X 0x8516
#define GL_TEXTURE_CUBE_MAP_POSITIVE_Y 0x8517
#define GL_TEXTURE_CUBE_MAP_NEGATIVE_Y 0x8518
#define GL_TEXTURE_CUBE_MAP_POSITIVE_Z 0x8519
#define GL_TEXTURE_CUBE_MAP_NEGATIVE_Z 0x851A
#define GL_MAX_CUBE_MAP_TEXTURE_SIZE 0x851C
#define GL_TEXTURE1               0x84C1
#define GL_TEXTURE2               0x84C2
#define GL_TEXTURE3               0x84C3
#define GL_TEXTURE4               0x84C4
#define GL_TEXTURE5               0x84C5
#define GL_TEXTURE6               0x84C6
#define GL_TEXTURE7               0x84C7
#define GL_ACTIVE_TEXTURE         0x84E0
#define GL_CLIENT_ACTIVE_TEXTURE  0x84E1
#define GL_MAX_TEXTURE_UNITS      0x84E2
#define GL_NORMALIZE              0x0BA1
#define GL_RESCALE_NORMAL         0x803A
#define GL_ALIASED_POINT_SIZE_RANGE 0x846D
#define GL_ALIASED_LINE_WIDTH_RANGE 0x846E
#define GL_RED                    0x1903
#define GL_GREEN                  0x1904
#define GL_BLUE                   0x1905
#ifndef GL_RED_BITS
#define GL_RED_BITS               0x0D51
#endif
#ifndef GL_GREEN_BITS
#define GL_GREEN_BITS             0x0D52
#endif
#ifndef GL_BLUE_BITS
#define GL_BLUE_BITS              0x0D53
#endif
#ifndef GL_ALPHA_BITS
#define GL_ALPHA_BITS             0x0D53
#endif
#define GL_DEPTH_BITS             0x0D56
#define GL_STENCIL_BITS           0x0D57
#define GL_DOUBLEBUFFER           0x0C32
#define GL_STEREO                 0x0C33
#define GL_SAMPLE_BUFFERS         0x80A8
#define GL_SAMPLES                0x80A9
#endif

/* core function pointers. */
typedef GLuint (APIENTRY *PFNGLCREATESHADERPROC)(GLenum);
typedef void (APIENTRY *PFNGLSHADERSOURCEPROC)(GLuint, GLsizei, const GLchar* const*, const GLint*);
typedef void (APIENTRY *PFNGLCOMPILESHADERPROC)(GLuint);
typedef GLuint (APIENTRY *PFNGLCREATEPROGRAMPROC)(void);
typedef void (APIENTRY *PFNGLATTACHSHADERPROC)(GLuint, GLuint);
typedef void (APIENTRY *PFNGLLINKPROGRAMPROC)(GLuint);
typedef void (APIENTRY *PFNGLUSEPROGRAMPROC)(GLuint);
typedef void (APIENTRY *PFNGLDELETEPROGRAMPROC)(GLuint);
typedef void (APIENTRY *PFNGLDELETESHADERPROC)(GLuint);
typedef void (APIENTRY *PFNGLGETSHADERIVPROC)(GLuint, GLenum, GLint*);
typedef void (APIENTRY *PFNGLGETSHADERINFOLOGPROC)(GLuint, GLsizei, GLsizei*, GLchar*);
typedef void (APIENTRY *PFNGLGETPROGRAMIVPROC)(GLuint, GLenum, GLint*);
typedef void (APIENTRY *PFNGLGETPROGRAMINFOLOGPROC)(GLuint, GLsizei, GLsizei*, GLchar*);
typedef void (APIENTRY *PFNGLDETACHSHADERPROC)(GLuint, GLuint);
typedef void (APIENTRY *PFNGLGENVERTEXARRAYSPROC)(GLsizei, GLuint*);
typedef void (APIENTRY *PFNGLGENBUFFERSPROC)(GLsizei, GLuint*);
typedef void (APIENTRY *PFNGLBINDVERTEXARRAYPROC)(GLuint);
typedef void (APIENTRY *PFNGLBINDBUFFERPROC)(GLenum, GLuint);
typedef void (APIENTRY *PFNGLBUFFERDATAPROC)(GLenum, GLsizeiptr, const void*, GLenum);
typedef void (APIENTRY *PFNGLVERTEXATTRIBPOINTERPROC)(GLuint, GLint, GLenum, GLboolean, GLsizei, const void*);
typedef void (APIENTRY *PFNGLENABLEVERTEXATTRIBARRAYPROC)(GLuint);
typedef void (APIENTRY *PFNGLDISABLEVERTEXATTRIBARRAYPROC)(GLuint);
typedef void (APIENTRY *PFNGLDRAWARRAYSPROC)(GLenum, GLint, GLsizei);
typedef void (APIENTRY *PFNGLGENFRAMEBUFFERSPROC)(GLsizei, GLuint*);
typedef void (APIENTRY *PFNGLBINDFRAMEBUFFERPROC)(GLenum, GLuint);
typedef void (APIENTRY *PFNGLFRAMEBUFFERTEXTURE2DPROC)(GLenum, GLenum, GLenum, GLuint, GLint);
typedef GLenum (APIENTRY *PFNGLCHECKFRAMEBUFFERSTATUSPROC)(GLenum);
typedef void (APIENTRY *PFNGLREADPIXELSPROC)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void*);
typedef void (APIENTRY *PFNGLGENTEXTURESPROC)(GLsizei, GLuint*);
typedef void (APIENTRY *PFNGLBINDTEXTUREPROC)(GLenum, GLuint);
typedef void (APIENTRY *PFNGLTEXPARAMETERIPROC)(GLenum, GLenum, GLint);
typedef void (APIENTRY *PFNGLTEXIMAGE2DPROC)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void*);
typedef void (APIENTRY *PFNGLDELETEFRAMEBUFFERSPROC)(GLsizei, const GLuint*);
typedef void (APIENTRY *PFNGLDELETETEXTURESPROC)(GLsizei, const GLuint*);
typedef void (APIENTRY *PFNGLDELETEVERTEXARRAYSPROC)(GLsizei, const GLuint*);
typedef void (APIENTRY *PFNGLDELETEBUFFERSPROC)(GLsizei, const GLuint*);
typedef const GLubyte* (APIENTRY *PFNGLGETSTRINGPROC)(GLenum);
typedef GLenum (APIENTRY *PFNGLGETERRORPROC)(void);
typedef void (APIENTRY *PFNGLVIEWPORTPROC)(GLint, GLint, GLsizei, GLsizei);
typedef void (APIENTRY *PFNGLCLEARCOLORPROC)(GLfloat, GLfloat, GLfloat, GLfloat);
typedef void (APIENTRY *PFNGLCLEARPROC)(GLbitfield);
typedef void (APIENTRY *PFNGLUNIFORMMATRIX4FVPROC)(GLint, GLsizei, GLboolean, const GLfloat*);
typedef void (APIENTRY *PFNGLUNIFORM1IPROC)(GLint, GLint);
typedef void (APIENTRY *PFNGLBLENDFUNCSEPARATEPROC)(GLenum, GLenum, GLenum, GLenum);
typedef void (APIENTRY *PFNGLACTIVETEXTUREPROC)(GLenum);
typedef GLint (APIENTRY *PFNGLGETUNIFORMLOCATIONPROC)(GLuint, const GLchar*);
static PFNGLCREATESHADERPROC        p_glCreateShader = nullptr;
static PFNGLSHADERSOURCEPROC        p_glShaderSource = nullptr;
static PFNGLCOMPILESHADERPROC       p_glCompileShader = nullptr;
static PFNGLCREATEPROGRAMPROC       p_glCreateProgram = nullptr;
static PFNGLATTACHSHADERPROC        p_glAttachShader = nullptr;
static PFNGLLINKPROGRAMPROC         p_glLinkProgram = nullptr;
static PFNGLUSEPROGRAMPROC          p_glUseProgram = nullptr;
static PFNGLDELETEPROGRAMPROC       p_glDeleteProgram = nullptr;
static PFNGLDELETESHADERPROC        p_glDeleteShader = nullptr;
static PFNGLGETSHADERIVPROC         p_glGetShaderiv = nullptr;
static PFNGLGETSHADERINFOLOGPROC    p_glGetShaderInfoLog = nullptr;
static PFNGLGETPROGRAMIVPROC        p_glGetProgramiv = nullptr;
static PFNGLGETPROGRAMINFOLOGPROC   p_glGetProgramInfoLog = nullptr;
static PFNGLDETACHSHADERPROC        p_glDetachShader = nullptr;
static PFNGLGENVERTEXARRAYSPROC     p_glGenVertexArrays = nullptr;
static PFNGLGENBUFFERSPROC          p_glGenBuffers = nullptr;
static PFNGLBINDVERTEXARRAYPROC     p_glBindVertexArray = nullptr;
static PFNGLBINDBUFFERPROC          p_glBindBuffer = nullptr;
static PFNGLBUFFERDATAPROC          p_glBufferData = nullptr;
static PFNGLVERTEXATTRIBPOINTERPROC p_glVertexAttribPointer = nullptr;
static PFNGLENABLEVERTEXATTRIBARRAYPROC p_glEnableVertexAttribArray = nullptr;
static PFNGLDISABLEVERTEXATTRIBARRAYPROC p_glDisableVertexAttribArray = nullptr;
static PFNGLDRAWARRAYSPROC          p_glDrawArrays = nullptr;
static PFNGLGENFRAMEBUFFERSPROC     p_glGenFramebuffers = nullptr;
static PFNGLBINDFRAMEBUFFERPROC     p_glBindFramebuffer = nullptr;
static PFNGLFRAMEBUFFERTEXTURE2DPROC p_glFramebufferTexture2D = nullptr;
static PFNGLCHECKFRAMEBUFFERSTATUSPROC p_glCheckFramebufferStatus = nullptr;
static PFNGLREADPIXELSPROC          p_glReadPixels = nullptr;
static PFNGLGENTEXTURESPROC         p_glGenTextures = nullptr;
static PFNGLBINDTEXTUREPROC         p_glBindTexture = nullptr;
static PFNGLTEXPARAMETERIPROC       p_glTexParameteri = nullptr;
static PFNGLTEXIMAGE2DPROC          p_glTexImage2D = nullptr;
static PFNGLDELETEFRAMEBUFFERSPROC  p_glDeleteFramebuffers = nullptr;
static PFNGLDELETETEXTURESPROC      p_glDeleteTextures = nullptr;
static PFNGLDELETEVERTEXARRAYSPROC  p_glDeleteVertexArrays = nullptr;
static PFNGLDELETEBUFFERSPROC       p_glDeleteBuffers = nullptr;
static PFNGLGETSTRINGPROC           p_glGetString = nullptr;
static PFNGLGETERRORPROC            p_glGetError = nullptr;
static PFNGLVIEWPORTPROC            p_glViewport = nullptr;
static PFNGLCLEARCOLORPROC          p_glClearColor = nullptr;
static PFNGLCLEARPROC               p_glClear = nullptr;
static PFNGLUNIFORMMATRIX4FVPROC    p_glUniformMatrix4fv = nullptr;
static PFNGLUNIFORM1IPROC           p_glUniform1i = nullptr;
static PFNGLBLENDFUNCSEPARATEPROC   p_glBlendFuncSeparate = nullptr;
static PFNGLACTIVETEXTUREPROC       p_glActiveTexture = nullptr;
static PFNGLGETUNIFORMLOCATIONPROC  p_glGetUniformLocation = nullptr;
/* quite long, RIGHT? */
#define glCreateShader          p_glCreateShader
#define glShaderSource          p_glShaderSource
#define glCompileShader         p_glCompileShader
#define glCreateProgram         p_glCreateProgram
#define glAttachShader          p_glAttachShader
#define glLinkProgram           p_glLinkProgram
#define glUseProgram            p_glUseProgram
#define glDeleteProgram         p_glDeleteProgram
#define glDeleteShader          p_glDeleteShader
#define glGetShaderiv           p_glGetShaderiv
#define glGetShaderInfoLog      p_glGetShaderInfoLog
#define glGetProgramiv          p_glGetProgramiv
#define glGetProgramInfoLog     p_glGetProgramInfoLog
#define glDetachShader          p_glDetachShader
#define glGenVertexArrays       p_glGenVertexArrays
#define glGenBuffers            p_glGenBuffers
#define glBindVertexArray       p_glBindVertexArray
#define glBindBuffer            p_glBindBuffer
#define glBufferData            p_glBufferData
#define glVertexAttribPointer   p_glVertexAttribPointer
#define glEnableVertexAttribArray p_glEnableVertexAttribArray
#define glDisableVertexAttribArray p_glDisableVertexAttribArray
#define glDrawArrays            p_glDrawArrays
#define glGenFramebuffers       p_glGenFramebuffers
#define glBindFramebuffer       p_glBindFramebuffer
#define glFramebufferTexture2D  p_glFramebufferTexture2D
#define glCheckFramebufferStatus p_glCheckFramebufferStatus
#define glReadPixels            p_glReadPixels
#define glGenTextures           p_glGenTextures
#define glBindTexture           p_glBindTexture
#define glTexParameteri         p_glTexParameteri
#define glTexImage2D            p_glTexImage2D
#define glDeleteFramebuffers    p_glDeleteFramebuffers
#define glDeleteTextures        p_glDeleteTextures
#define glDeleteVertexArrays    p_glDeleteVertexArrays
#define glDeleteBuffers         p_glDeleteBuffers
#define glGetString             p_glGetString
#define glGetError              p_glGetError
#define glViewport              p_glViewport
#define glClearColor            p_glClearColor
#define glClear                 p_glClear
#define glUniformMatrix4fv      p_glUniformMatrix4fv
#define glUniform1i             p_glUniform1i
#define glBlendFuncSeparate     p_glBlendFuncSeparate
#define glActiveTexture         p_glActiveTexture
#define glGetUniformLocation    p_glGetUniformLocation

/* gL function via wglgetprocaddress. */
static void* gl_load_proc(const char* name) {
  void* proc = (void*)p_wglGetProcAddress(name);
  if (!proc) {
    /* Some drivers don't export core functions via wglGetProcAddress;
     * try GetProcAddress on opengl32.dll as fallback. */
    HMODULE mod = GetModuleHandleA("opengl32.dll");
    if (mod) proc = (void*)GetProcAddress(mod, name);
  }
  return proc;
}

static bool gl_load_all() {
  p_glCreateShader        = (PFNGLCREATESHADERPROC)gl_load_proc("glCreateShader");
  p_glShaderSource        = (PFNGLSHADERSOURCEPROC)gl_load_proc("glShaderSource");
  p_glCompileShader       = (PFNGLCOMPILESHADERPROC)gl_load_proc("glCompileShader");
  p_glCreateProgram       = (PFNGLCREATEPROGRAMPROC)gl_load_proc("glCreateProgram");
  p_glAttachShader        = (PFNGLATTACHSHADERPROC)gl_load_proc("glAttachShader");
  p_glLinkProgram         = (PFNGLLINKPROGRAMPROC)gl_load_proc("glLinkProgram");
  p_glUseProgram          = (PFNGLUSEPROGRAMPROC)gl_load_proc("glUseProgram");
  p_glDeleteProgram       = (PFNGLDELETEPROGRAMPROC)gl_load_proc("glDeleteProgram");
  p_glDeleteShader        = (PFNGLDELETESHADERPROC)gl_load_proc("glDeleteShader");
  p_glGetShaderiv         = (PFNGLGETSHADERIVPROC)gl_load_proc("glGetShaderiv");
  p_glGetShaderInfoLog    = (PFNGLGETSHADERINFOLOGPROC)gl_load_proc("glGetShaderInfoLog");
  p_glGetProgramiv        = (PFNGLGETPROGRAMIVPROC)gl_load_proc("glGetProgramiv");
  p_glGetProgramInfoLog   = (PFNGLGETPROGRAMINFOLOGPROC)gl_load_proc("glGetProgramInfoLog");
  p_glDetachShader        = (PFNGLDETACHSHADERPROC)gl_load_proc("glDetachShader");
  p_glGenVertexArrays     = (PFNGLGENVERTEXARRAYSPROC)gl_load_proc("glGenVertexArrays");
  p_glGenBuffers          = (PFNGLGENBUFFERSPROC)gl_load_proc("glGenBuffers");
  p_glBindVertexArray     = (PFNGLBINDVERTEXARRAYPROC)gl_load_proc("glBindVertexArray");
  p_glBindBuffer          = (PFNGLBINDBUFFERPROC)gl_load_proc("glBindBuffer");
  p_glBufferData          = (PFNGLBUFFERDATAPROC)gl_load_proc("glBufferData");
  p_glVertexAttribPointer = (PFNGLVERTEXATTRIBPOINTERPROC)gl_load_proc("glVertexAttribPointer");
  p_glEnableVertexAttribArray = (PFNGLENABLEVERTEXATTRIBARRAYPROC)gl_load_proc("glEnableVertexAttribArray");
  p_glDisableVertexAttribArray = (PFNGLDISABLEVERTEXATTRIBARRAYPROC)gl_load_proc("glDisableVertexAttribArray");
  p_glDrawArrays          = (PFNGLDRAWARRAYSPROC)gl_load_proc("glDrawArrays");
  p_glGenFramebuffers     = (PFNGLGENFRAMEBUFFERSPROC)gl_load_proc("glGenFramebuffers");
  p_glBindFramebuffer     = (PFNGLBINDFRAMEBUFFERPROC)gl_load_proc("glBindFramebuffer");
  p_glFramebufferTexture2D = (PFNGLFRAMEBUFFERTEXTURE2DPROC)gl_load_proc("glFramebufferTexture2D");
  p_glCheckFramebufferStatus = (PFNGLCHECKFRAMEBUFFERSTATUSPROC)gl_load_proc("glCheckFramebufferStatus");
  p_glReadPixels          = (PFNGLREADPIXELSPROC)gl_load_proc("glReadPixels");
  p_glGenTextures         = (PFNGLGENTEXTURESPROC)gl_load_proc("glGenTextures");
  p_glBindTexture         = (PFNGLBINDTEXTUREPROC)gl_load_proc("glBindTexture");
  p_glTexParameteri       = (PFNGLTEXPARAMETERIPROC)gl_load_proc("glTexParameteri");
  p_glTexImage2D          = (PFNGLTEXIMAGE2DPROC)gl_load_proc("glTexImage2D");
  p_glDeleteFramebuffers  = (PFNGLDELETEFRAMEBUFFERSPROC)gl_load_proc("glDeleteFramebuffers");
  p_glDeleteTextures      = (PFNGLDELETETEXTURESPROC)gl_load_proc("glDeleteTextures");
  p_glDeleteVertexArrays  = (PFNGLDELETEVERTEXARRAYSPROC)gl_load_proc("glDeleteVertexArrays");
  p_glDeleteBuffers       = (PFNGLDELETEBUFFERSPROC)gl_load_proc("glDeleteBuffers");
  p_glGetString           = (PFNGLGETSTRINGPROC)gl_load_proc("glGetString");
  p_glGetError            = (PFNGLGETERRORPROC)gl_load_proc("glGetError");
  p_glViewport            = (PFNGLVIEWPORTPROC)gl_load_proc("glViewport");
  p_glClearColor          = (PFNGLCLEARCOLORPROC)gl_load_proc("glClearColor");
  p_glClear               = (PFNGLCLEARPROC)gl_load_proc("glClear");
  p_glUniformMatrix4fv    = (PFNGLUNIFORMMATRIX4FVPROC)gl_load_proc("glUniformMatrix4fv");
  p_glUniform1i           = (PFNGLUNIFORM1IPROC)gl_load_proc("glUniform1i");
  p_glBlendFuncSeparate   = (PFNGLBLENDFUNCSEPARATEPROC)gl_load_proc("glBlendFuncSeparate");
  p_glActiveTexture       = (PFNGLACTIVETEXTUREPROC)gl_load_proc("glActiveTexture");
  p_glGetUniformLocation  = (PFNGLGETUNIFORMLOCATIONPROC)gl_load_proc("glGetUniformLocation");

  if (!p_glCreateShader || !p_glCreateProgram || !p_glBindFramebuffer ||
      !p_glGenFramebuffers || !p_glFramebufferTexture2D || !p_glReadPixels ||
      !p_glGenTextures || !p_glTexImage2D || !p_glUseProgram ||
      !p_glBlendFuncSeparate) {
    engine_log(2, "[gl] failed to load required OpenGL 3.1 functions");
    return false;
  }
  return true;
}
#else
/* Linux: GL_GLEXT_PROTOTYPES already defined in renderer_gl.h (IMPORTANTTT) */
#endif


static const float g_quad_verts[] = {
    /* x,   y,   u,   v */
    -1.0f, -1.0f, 0.0f, 1.0f,
     1.0f, -1.0f, 1.0f, 1.0f,
    -1.0f,  1.0f, 0.0f, 0.0f,
     1.0f,  1.0f, 1.0f, 0.0f,
};

/* shader source version 150 i think */
static const char* g_vs_solid =
"#version 150 core\n"
"uniform mat4 u_mvp;\n"
"in vec2 a_position;\n"
"in vec4 a_color;\n"
"out vec4 v_color;\n"
"void main() {\n"
"  gl_Position = u_mvp * vec4(a_position, 0.0, 1.0);\n"
"  v_color = a_color;\n"
"}\n";

static const char* g_fs_solid =
"#version 150 core\n"
"in vec4 v_color;\n"
"out vec4 f_color;\n"
"void main() {\n"
"  f_color = v_color;\n"
"}\n";

static const char* g_vs_tex =
"#version 150 core\n"
"uniform mat4 u_mvp;\n"
"in vec2 a_position;\n"
"in vec2 a_texcoord;\n"
"in vec4 a_color;\n"
"out vec2 v_texcoord;\n"
"out vec4 v_color;\n"
"void main() {\n"
"  gl_Position = u_mvp * vec4(a_position, 0.0, 1.0);\n"
"  v_texcoord = a_texcoord;\n"
"  v_color = a_color;\n"
"}\n";

static const char* g_fs_tex =
"#version 150 core\n"
"uniform sampler2D u_tex;\n"
"in vec2 v_texcoord;\n"
"in vec4 v_color;\n"
"out vec4 f_color;\n"
"void main() {\n"
"  f_color = texture(u_tex, v_texcoord) * v_color;\n"
"}\n";


/* check gl eror and then log mf. */
static void gl_check(const char* where) {
#if defined(_WIN32) || defined(__MINGW32__)
  (void)where;
#else
  GLenum err = glGetError();
  if (err != GL_NO_ERROR)
    engine_log(2, "[gl] error 0x%04x at %s", (unsigned)err, where);
#endif
}


bool GlRendererBackend::compile_program(GLuint* out, const char* vs_src,
                                        const char* fs_src) {
  GLuint vs = glCreateShader(GL_VERTEX_SHADER);
  glShaderSource(vs, 1, &vs_src, nullptr);
  glCompileShader(vs);
  GLint ok = 0;
  glGetShaderiv(vs, GL_COMPILE_STATUS, &ok);
  if (!ok) {
    char log[1024];
    glGetShaderInfoLog(vs, sizeof(log), nullptr, log);
    engine_log(2, "[gl] vertex shader compile failed: %s", log);
    glDeleteShader(vs);
    return false;
  }

  GLuint fs = glCreateShader(GL_FRAGMENT_SHADER);
  glShaderSource(fs, 1, &fs_src, nullptr);
  glCompileShader(fs);
  glGetShaderiv(fs, GL_COMPILE_STATUS, &ok);
  if (!ok) {
    char log[1024];
    glGetShaderInfoLog(fs, sizeof(log), nullptr, log);
    engine_log(2, "[gl] fragment shader compile failed: %s", log);
    glDeleteShader(vs);
    glDeleteShader(fs);
    return false;
  }

  GLuint prog = glCreateProgram();
  glAttachShader(prog, vs);
  glAttachShader(prog, fs);
  glLinkProgram(prog);
  glGetProgramiv(prog, GL_LINK_STATUS, &ok);
  if (!ok) {
    char log[1024];
    glGetProgramInfoLog(prog, sizeof(log), nullptr, log);
    engine_log(2, "[gl] program link failed: %s", log);
    glDeleteShader(vs);
    glDeleteShader(fs);
    glDeleteProgram(prog);
    return false;
  }

  glDetachShader(prog, vs);
  glDetachShader(prog, fs);
  glDeleteShader(vs);
  glDeleteShader(fs);

  *out = prog;
  gl_check("compile_program");
  return true;
}


/* pornographic projection (Y down, matching surface space).          */
void GlRendererBackend::ortho_matrix(float* m, float l, float r, float b, float t) {
  float rl = r - l, tb = t - b;
  if (rl == 0) rl = 1.f;
  if (tb == 0) tb = 1.f;
  m[0] = 2.f / rl; m[1] = 0;        m[2] = 0;        m[3] = 0;
  m[4] = 0;        m[5] = 2.f / tb; m[6] = 0;        m[7] = 0;
  m[8] = 0;        m[9] = 0;        m[10] = -1.f;    m[11] = 0;
  m[12] = -(r + l) / rl; m[13] = -(t + b) / tb; m[14] = 0; m[15] = 1.f;
}

/* out = a * b for column-major matrices (column-vector convention). */
static void gl_mat4_mul(float* out, const float* a, const float* b) {
  for (int col = 0; col < 4; col++) {
    for (int row = 0; row < 4; row++) {
      out[col * 4 + row] =
        a[0 * 4 + row] * b[col * 4 + 0] +
        a[1 * 4 + row] * b[col * 4 + 1] +
        a[2 * 4 + row] * b[col * 4 + 2] +
        a[3 * 4 + row] * b[col * 4 + 3];
    }
  }
}

/* creation context or whatever */
#if defined(_WIN32) || defined(__MINGW32__)
/* Create a hidden message-only window, choose a pixel format, and create
 * a WGL OpenGL context. */
bool GlRendererBackend::make_current() {
  if (!hdc_ || !hglrc_) return false;
  return p_wglMakeCurrent(hdc_, hglrc_) == TRUE;
}
#else
bool GlRendererBackend::make_current() {
  return display_ != EGL_NO_DISPLAY && surface_ != EGL_NO_SURFACE &&
         context_ != EGL_NO_CONTEXT &&
         eglMakeCurrent(display_, surface_, surface_, context_) == EGL_TRUE;
}
#endif

bool GlRendererBackend::initialize(Surface* surface, const RendererConfig& cfg) {
  if (initialized_) return true;

#if defined(_WIN32) || defined(__MINGW32__)
  /* Load WGL entry points from opengl32.dll. */
  HMODULE opengl32 = GetModuleHandleA("opengl32.dll");
  if (!opengl32) {
    engine_log(2, "[OpenGL] opengl32.dll not loaded");
    return false;
  }
  p_wglCreateContext = (PFNWGLCREATECONTEXT)GetProcAddress(opengl32, "wglCreateContext");
  p_wglMakeCurrent = (PFNWGLMAKECURRENT)GetProcAddress(opengl32, "wglMakeCurrent");
  p_wglDeleteContext = (PFNWGLDELETECONTEXT)GetProcAddress(opengl32, "wglDeleteContext");
  p_wglGetProcAddress = (PFNWGLGETPROCADDRESS)GetProcAddress(opengl32, "wglGetProcAddress");
  p_wglShareLists = (PFNWGLSHARELISTS)GetProcAddress(opengl32, "wglShareLists");
  if (!p_wglCreateContext || !p_wglMakeCurrent || !p_wglDeleteContext ||
      !p_wglGetProcAddress) {
    engine_log(2, "[OpenGL] failed to load WGL entry points");
    return false;
  }

  /* spooky hidden window window window. */
  WNDCLASSA wc = {};
  wc.lpfnWndProc = DefWindowProcA;
  wc.hInstance = GetModuleHandleA(nullptr);
  wc.lpszClassName = "SquareGLHidden";
  if (!RegisterClassA(&wc)) {
    engine_log(2, "[gl] RegisterClassA failed");
    return false;
  }
  hwnd_ = CreateWindowExA(0, wc.lpszClassName, "", 0,
                          0, 0, 1, 1, HWND_MESSAGE, nullptr, wc.hInstance, nullptr);
  if (!hwnd_) {
    engine_log(2, "[OpenGL] CreateWindowExA failed");
    return false;
  }

  hdc_ = GetDC(hwnd_);
  if (!hdc_) {
    engine_log(2, "[OpenGL] GetDC failed");
    return false;
  }

  PIXELFORMATDESCRIPTOR pfd = {};
  pfd.nSize = sizeof(PIXELFORMATDESCRIPTOR);
  pfd.nVersion = 1;
  pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
  pfd.iPixelType = PFD_TYPE_RGBA;
  pfd.cColorBits = 32;
  pfd.cDepthBits = 24;
  pfd.iLayerType = PFD_MAIN_PLANE;
  int pf = ChoosePixelFormat(hdc_, &pfd);
  if (pf == 0 || SetPixelFormat(hdc_, pf, &pfd) == FALSE) {
    engine_log(2, "[gl] ChoosePixelFormat/SetPixelFormat failed");
    return false;
  }

  hglrc_ = p_wglCreateContext(hdc_);
  if (!hglrc_) {
    engine_log(2, "[gl] wglCreateContext failed");
    return false;
  }
  if (!p_wglMakeCurrent(hdc_, hglrc_)) {
    engine_log(2, "[gl] wglMakeCurrent failed");
    return false;
  }

  /* Load OpenGL 3.1 function pointers. */
  if (!gl_load_all()) return false;

  
  const char* version = (const char*)glGetString(GL_VERSION);
  engine_log(1, "[gl] OpenGL context created: %s", version ? version : "(unknown)");
  if (!version || strstr(version, "OpenGL ES") != nullptr) {
    engine_log(2, "[gl] not desktop OpenGL; refusing");
    return false;
  }

#else  /* Linux: EGL */
  display_ = eglGetDisplay(EGL_DEFAULT_DISPLAY);
  if (display_ == EGL_NO_DISPLAY) {
    engine_log(2, "[gl] eglGetDisplay failed");
    return false;
  }
  EGLint major, minor;
  if (!eglInitialize(display_, &major, &minor)) {
    engine_log(2, "[gl] eglInitialize failed");
    return false;
  }

  static const EGLint config_attrs[] = {
    EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
    EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
    EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
    EGL_DEPTH_SIZE, 24,
    EGL_NONE
  };
  EGLint num_configs = 0;
  if (!eglChooseConfig(display_, config_attrs, &config_, 1, &num_configs) ||
      num_configs == 0) {
    engine_log(2, "[gl] eglChooseConfig failed");
    return false;
  }

  EGLint pbuffer_attrs[] = { EGL_WIDTH, surface && surface->w > 0 ? surface->w : 1,
                             EGL_HEIGHT, surface && surface->h > 0 ? surface->h : 1,
                             EGL_NONE };
  surface_ = eglCreatePbufferSurface(display_, config_, pbuffer_attrs);
  if (surface_ == EGL_NO_SURFACE) {
    engine_log(2, "[gl] eglCreatePbufferSurface failed");
    return false;
  }

  static const EGLint ctx_attrs[] = { EGL_CONTEXT_MAJOR_VERSION, 3,
                                      EGL_CONTEXT_MINOR_VERSION, 1,
                                      EGL_NONE };
  context_ = eglCreateContext(display_, config_, EGL_NO_CONTEXT, ctx_attrs);
  if (context_ == EGL_NO_CONTEXT) {
    /* Fall back to default context creation. */
    context_ = eglCreateContext(display_, config_, EGL_NO_CONTEXT, nullptr);
    if (context_ == EGL_NO_CONTEXT) {
      engine_log(2, "[gl] eglCreateContext failed");
      return false;
    }
  }

  if (!eglMakeCurrent(display_, surface_, surface_, context_)) {
    engine_log(2, "[gl] eglMakeCurrent failed");
    return false;
  }

  const char* version = (const char*)glGetString(GL_VERSION);
  engine_log(1, "[gl] OpenGL context created (EGL): %s", version ? version : "(unknown)");
#endif

   /* we use the statically declared GL functions. */

  /* Setup shaders. */
  if (!setup_shaders()) {
    engine_log(2, "[opengl] shader setup failed");
    return false;
  }

  
  glGenVertexArrays(1, &vao_);
  glGenBuffers(1, &vbo_);
  glBindVertexArray(vao_);
  glBindBuffer(GL_ARRAY_BUFFER, vbo_);
  glBufferData(GL_ARRAY_BUFFER, sizeof(g_quad_verts), g_quad_verts, GL_STATIC_DRAW);

  /* position = attribute 0 (vec2, offset 0) */
  glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), (void*)0);
  glEnableVertexAttribArray(0);
  /* texcoord = attribute 1 (vec2, offset 2*sizeof(float)) */
  glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float),
                        (void*)(2 * sizeof(float)));
  glEnableVertexAttribArray(1);
  /* interleave color per-draw */
  glBindVertexArray(0);

  if (surface && surface->w > 0 && surface->h > 0)
    setup_framebuffer(surface->w, surface->h);

  initialized_ = true;
  gl_check("initialize");
  return true;
}

void GlRendererBackend::shutdown() {
  /* Release GL objects only when init completed far enough to have a
   * current context and loaded entry points; always release the window /
   * context even on partial init failure. */
  if (initialized_) {
    if (!frame_image_textures_.empty()) {
      std::vector<GLuint> ids;
      ids.reserve(frame_image_textures_.size());
      for (const auto& entry : frame_image_textures_) ids.push_back(entry.second);
      glDeleteTextures((GLsizei)ids.size(), ids.data());
    }
    frame_image_textures_.clear();
    frame_image_bytes_ = 0;
    teardown_framebuffer();

    if (prog_solid_) glDeleteProgram(prog_solid_);
    if (prog_tex_) glDeleteProgram(prog_tex_);
    if (vbo_) glDeleteBuffers(1, &vbo_);
    if (vao_) glDeleteVertexArrays(1, &vao_);
  }
  prog_solid_ = 0;
  prog_tex_ = 0;
  vbo_ = 0;
  vao_ = 0;

#if defined(_WIN32) || defined(__MINGW32__)
  if (hglrc_) {
    if (p_wglMakeCurrent) p_wglMakeCurrent(nullptr, nullptr);
    if (p_wglDeleteContext) p_wglDeleteContext(hglrc_);
    hglrc_ = nullptr;
  }
  if (hdc_) { ReleaseDC(hwnd_, hdc_); hdc_ = nullptr; }
  if (hwnd_) { DestroyWindow(hwnd_); hwnd_ = nullptr; }
#else
  if (display_ != EGL_NO_DISPLAY) {
    if (context_ != EGL_NO_CONTEXT)
      eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (context_ != EGL_NO_CONTEXT) eglDestroyContext(display_, context_);
    if (surface_ != EGL_NO_SURFACE) eglDestroySurface(display_, surface_);
    eglTerminate(display_);
  }
  display_ = EGL_NO_DISPLAY;
  config_ = nullptr;
  surface_ = EGL_NO_SURFACE;
  context_ = EGL_NO_CONTEXT;
#endif

  initialized_ = false;
  fw_ = fh_ = 0;
}

bool GlRendererBackend::resize(Surface* surface, int w, int h) {
  if (!initialized_) return false;
  if (w == fw_ && h == fh_) return true;
  teardown_framebuffer();
  return setup_framebuffer(w, h);
}

bool GlRendererBackend::healthy() {
  if (!initialized_) return false;
  if (!make_current()) return false;
  GLenum err = glGetError();
  return err == GL_NO_ERROR;
}

RendererCapabilities GlRendererBackend::capabilities() const {
  RendererCapabilities cap;
  cap.gpu_available = initialized_;
  cap.texture_upload = true;
  cap.readback = true;
  cap.max_texture_size = 4096;
  cap.max_layer_size = 2048;
  cap.backend_name = "opengl31";
  return cap;
}

/* framebuffer stuffw */
bool GlRendererBackend::setup_framebuffer(int w, int h) {
  if (w < 1) w = 1;
  if (h < 1) h = 1;

  glGenTextures(1, &tex_);
  glBindTexture(GL_TEXTURE_2D, tex_);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_BGRA, GL_UNSIGNED_BYTE, nullptr);

  glGenFramebuffers(1, &fbo_);
  glBindFramebuffer(GL_FRAMEBUFFER, fbo_);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex_, 0);

  GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
  if (status != GL_FRAMEBUFFER_COMPLETE) {
    engine_log(2, "[gl] FBO incomplete: 0x%04x glerr=0x%04x size=%dx%d tex=%u fbo=%u",
               (unsigned)status, (unsigned)glGetError(), w, h, (unsigned)tex_, (unsigned)fbo_);
    teardown_framebuffer();
    return false;
  }

  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  glBindTexture(GL_TEXTURE_2D, 0);
  fw_ = w; fh_ = h;
  gl_check("setup_framebuffer");
  return true;
}

void GlRendererBackend::teardown_framebuffer() {
  if (fbo_) { glDeleteFramebuffers(1, &fbo_); fbo_ = 0; }
  if (tex_) { glDeleteTextures(1, &tex_); tex_ = 0; }
}

/* Minecraft shaders */
bool GlRendererBackend::setup_shaders() {
  if (!compile_program(&prog_solid_, g_vs_solid, g_fs_solid)) return false;
  if (!compile_program(&prog_tex_, g_vs_tex, g_fs_tex)) return false;

  uni_mvp_solid_ = glGetUniformLocation(prog_solid_, "u_mvp");
  uni_mvp_tex_ = glGetUniformLocation(prog_tex_, "u_mvp");
  uni_tex_tex_ = glGetUniformLocation(prog_tex_, "u_tex");

  gl_check("setup_shaders");
  return true;
}


void GlRendererBackend::draw_solid_rect(float x, float y, float w, float h,
                                        uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
  if (!initialized_ || !make_current()) return;
  glBindFramebuffer(GL_FRAMEBUFFER, fbo_);
  glViewport(0, 0, fw_, fh_);

  float ortho[16];
  ortho_matrix(ortho, 0.f, (float)fw_, (float)fh_, 0.f);

  /* [-1,1] quad -> screen rect (x,y,w,h), column-major. */
  float model[16] = {
    w * 0.5f, 0, 0, 0,
    0, h * 0.5f, 0, 0,
    0, 0, 1, 0,
    x + w * 0.5f, y + h * 0.5f, 0, 1,
  };
  float m[16];
  gl_mat4_mul(m, ortho, model);

  glUseProgram(prog_solid_);
  glUniformMatrix4fv(uni_mvp_solid_, 1, GL_FALSE, m);

  
  float col[4] = {r / 255.0f, g / 255.0f, b / 255.0f, a / 255.0f};
  float verts[4 * 6]; /* x,y,r,g,b,a per vertex */
  for (int i = 0; i < 4; i++) {
    verts[i * 6 + 0] = g_quad_verts[i * 4 + 0];
    verts[i * 6 + 1] = g_quad_verts[i * 4 + 1];
    verts[i * 6 + 2] = col[0];
    verts[i * 6 + 3] = col[1];
    verts[i * 6 + 4] = col[2];
    verts[i * 6 + 5] = col[3];
  }

  glBindVertexArray(vao_);
  glBindBuffer(GL_ARRAY_BUFFER, vbo_);
  /* Override VBO with position+color data. Attribute 0 = vec2 position,
   * attribute 2 = vec4 color. */
  glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_DYNAMIC_DRAW);
  glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 6 * sizeof(float), (void*)0);
  glEnableVertexAttribArray(0);
  glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, 6 * sizeof(float),
                        (void*)(2 * sizeof(float)));
  glEnableVertexAttribArray(2);
  glDisableVertexAttribArray(1); /* texcoord unused */

  glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
  glBindVertexArray(0);
  gl_check("draw_solid_rect");
}

void GlRendererBackend::draw_rounded_rect(float x, float y, float w, float h,
                                          const float radius[4], uint8_t r, uint8_t g,
                                          uint8_t b, uint8_t a) {
  if (!initialized_ || !make_current()) return;
  float maxr = std::min(w, h) * 0.5f;
  float rr[4];
  for (int i = 0; i < 4; ++i) rr[i] = std::max(0.f, std::min(maxr, radius[i]));
  std::vector<float> verts;
  const float cx = x + w * 0.5f, cy = y + h * 0.5f;
  auto emit = [&](float px, float py) {
    verts.push_back(2.f * px / fw_ - 1.f);
    verts.push_back(1.f - 2.f * py / fh_);
    verts.push_back(r / 255.f); verts.push_back(g / 255.f);
    verts.push_back(b / 255.f); verts.push_back(a / 255.f);
  };
  emit(cx, cy);
  const float centers[4][2] = {{x + rr[0], y + rr[0]}, {x + w - rr[1], y + rr[1]},
                              {x + w - rr[2], y + h - rr[2]}, {x + rr[3], y + h - rr[3]}};
  const float starts[4] = {3.1415926535f, 4.7123889804f, 0.f, 1.5707963268f};
  for (int c = 0; c < 4; ++c) {
    for (int i = 0; i <= 8; ++i) {
      float t = starts[c] + (3.1415926535f * 0.5f) * i / 8.f;
      emit(centers[c][0] + cosf(t) * rr[c], centers[c][1] + sinf(t) * rr[c]);
    }
  }
  float ident[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
  glBindFramebuffer(GL_FRAMEBUFFER, fbo_);
  glViewport(0, 0, fw_, fh_);
  glUseProgram(prog_solid_);
  glUniformMatrix4fv(uni_mvp_solid_, 1, GL_FALSE, ident);
  glBindVertexArray(vao_);
  glBindBuffer(GL_ARRAY_BUFFER, vbo_);
  glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(verts.size() * sizeof(float)), verts.data(), GL_DYNAMIC_DRAW);
  glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 6 * sizeof(float), (void*)0);
  glEnableVertexAttribArray(0);
  glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, 6 * sizeof(float), (void*)(2 * sizeof(float)));
  glEnableVertexAttribArray(2);
  glDisableVertexAttribArray(1);
  glDrawArrays(GL_TRIANGLE_FAN, 0, (GLsizei)(verts.size() / 6));
  glBindVertexArray(0);
}

void GlRendererBackend::flush_rect_batch() {
  if (pending_rects_.empty() || !initialized_ || !make_current()) return;
  std::vector<float> verts;
  verts.reserve(pending_rects_.size() * 24);
  for (const auto& q : pending_rects_) {
    float x0 = 2.f * q.x / fw_ - 1.f, x1 = 2.f * (q.x + q.w) / fw_ - 1.f;
    float y0 = 1.f - 2.f * q.y / fh_, y1 = 1.f - 2.f * (q.y + q.h) / fh_;
    const float v[4][6] = {{x0,y0,q.r/255.f,q.g/255.f,q.b/255.f,q.a/255.f},
                           {x1,y0,q.r/255.f,q.g/255.f,q.b/255.f,q.a/255.f},
                           {x0,y1,q.r/255.f,q.g/255.f,q.b/255.f,q.a/255.f},
                           {x1,y1,q.r/255.f,q.g/255.f,q.b/255.f,q.a/255.f}};
    const int order[6] = {0,1,2,2,1,3};
    for (int oi : order) verts.insert(verts.end(), v[oi], v[oi] + 6);
  }
  float ident[16] = {1,0,0,0,0,1,0,0,0,0,1,0,0,0,0,1};
  glBindFramebuffer(GL_FRAMEBUFFER, fbo_); glViewport(0,0,fw_,fh_);
  glUseProgram(prog_solid_); glUniformMatrix4fv(uni_mvp_solid_,1,GL_FALSE,ident);
  glBindVertexArray(vao_); glBindBuffer(GL_ARRAY_BUFFER,vbo_);
  glBufferData(GL_ARRAY_BUFFER,(GLsizeiptr)(verts.size()*sizeof(float)),verts.data(),GL_DYNAMIC_DRAW);
  glVertexAttribPointer(0,2,GL_FLOAT,GL_FALSE,6*sizeof(float),(void*)0); glEnableVertexAttribArray(0);
  glVertexAttribPointer(2,4,GL_FLOAT,GL_FALSE,6*sizeof(float),(void*)(2*sizeof(float))); glEnableVertexAttribArray(2);
  glDisableVertexAttribArray(1); glDrawArrays(GL_TRIANGLES,0,(GLsizei)(verts.size()/6)); glBindVertexArray(0);
  pending_rects_.clear();
}

/* Draw a texture region into the current FBO. */
void GlRendererBackend::draw_texture(GLuint tex_id, float x, float y, float w, float h,
                                     float tx0, float ty0, float tx1, float ty1,
                                     uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
  if (!initialized_ || !make_current()) return;
  glBindFramebuffer(GL_FRAMEBUFFER, fbo_);
  glViewport(0, 0, fw_, fh_);

  float ortho[16];
  ortho_matrix(ortho, 0.f, (float)fw_, (float)fh_, 0.f);

  float model[16] = {
    w * 0.5f, 0, 0, 0,
    0, h * 0.5f, 0, 0,
    0, 0, 1, 0,
    x + w * 0.5f, y + h * 0.5f, 0, 1,
  };
  float m[16];
  gl_mat4_mul(m, ortho, model);

  glUseProgram(prog_tex_);
  glUniformMatrix4fv(uni_mvp_tex_, 1, GL_FALSE, m);
  glUniform1i(uni_tex_tex_, 0);
  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_2D, tex_id);

  float col[4] = {r / 255.0f, g / 255.0f, b / 255.0f, a / 255.0f};
  float verts[4 * 8]; /* x,y,u,v,r,g,b,a per vertex */
  /* top-left, top-right, bottom-left, bottom-right; row 0 is v=0. */
  float tex_uvs[4][2] = {
    {tx0, ty0}, {tx1, ty0}, {tx0, ty1}, {tx1, ty1},
  };
  for (int i = 0; i < 4; i++) {
    verts[i * 8 + 0] = g_quad_verts[i * 4 + 0];
    verts[i * 8 + 1] = g_quad_verts[i * 4 + 1];
    verts[i * 8 + 2] = tex_uvs[i][0];
    verts[i * 8 + 3] = tex_uvs[i][1];
    verts[i * 8 + 4] = col[0];
    verts[i * 8 + 5] = col[1];
    verts[i * 8 + 6] = col[2];
    verts[i * 8 + 7] = col[3];
  }

  glBindVertexArray(vao_);
  glBindBuffer(GL_ARRAY_BUFFER, vbo_);
  glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_DYNAMIC_DRAW);
  glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8 * sizeof(float), (void*)0);
  glEnableVertexAttribArray(0);
  glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 8 * sizeof(float),
                        (void*)(2 * sizeof(float)));
  glEnableVertexAttribArray(1);
  glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, 8 * sizeof(float),
                        (void*)(4 * sizeof(float)));
  glEnableVertexAttribArray(2);

  glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
  glBindVertexArray(0);
  glBindTexture(GL_TEXTURE_2D, 0);
  gl_check("draw_texture");
}

void GlRendererBackend::draw_texture_matrix(GLuint tex_id, const float mat[6],
                                            float px, float py,
                                            uint8_t r, uint8_t g, uint8_t b,
                                            uint8_t a) {
   /* We build a model matrix and combine with ortho MVP. */
  if (!initialized_ || !make_current()) return;
  glBindFramebuffer(GL_FRAMEBUFFER, fbo_);
  glViewport(0, 0, fw_, fh_);

  float ortho[16];
  ortho_matrix(ortho, 0.f, (float)fw_, (float)fh_, 0.f);

  float m00 = mat[0], m01 = mat[1], m02 = mat[2], m03 = mat[3], m04 = mat[4], m05 = mat[5];
  float model[16] = {
    m00, m01, 0, 0,
    m02, m03,  0, 0,
    0, 0,  1, 0,
    m04, m05,  0, 1,
  };
  float m[16];
  gl_mat4_mul(m, ortho, model);

  glUseProgram(prog_tex_);
  glUniformMatrix4fv(uni_mvp_tex_, 1, GL_FALSE, m);
  glUniform1i(uni_tex_tex_, 0);
  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_2D, tex_id);

  float col[4] = {r / 255.0f, g / 255.0f, b / 255.0f, a / 255.0f};
  float verts[4 * 8];
  float tex_uvs[4][2] = {
    {0.f, 0.f}, {1.f, 0.f}, {0.f, 1.f}, {1.f, 1.f},
  };
  for (int i = 0; i < 4; i++) {
    verts[i * 8 + 0] = g_quad_verts[i * 4 + 0];
    verts[i * 8 + 1] = g_quad_verts[i * 4 + 1];
    verts[i * 8 + 2] = tex_uvs[i][0];
    verts[i * 8 + 3] = tex_uvs[i][1];
    verts[i * 8 + 4] = col[0];
    verts[i * 8 + 5] = col[1];
    verts[i * 8 + 6] = col[2];
    verts[i * 8 + 7] = col[3];
  }

  glBindVertexArray(vao_);
  glBindBuffer(GL_ARRAY_BUFFER, vbo_);
  glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_DYNAMIC_DRAW);
  glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 8 * sizeof(float), (void*)0);
  glEnableVertexAttribArray(0);
  glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 8 * sizeof(float),
                        (void*)(2 * sizeof(float)));
  glEnableVertexAttribArray(1);
  glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, 8 * sizeof(float),
                        (void*)(4 * sizeof(float)));
  glEnableVertexAttribArray(2);

  glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
  glBindVertexArray(0);
  glBindTexture(GL_TEXTURE_2D, 0);
  gl_check("draw_texture_matrix");
}

/* FBO or CBO? --> (to) central processing unit Pixels.. */
static void gl_readback_rgba_to_bgra(GLuint fbo, int w, int h, uint8_t* dst,
                                     int stride) {
  glBindFramebuffer(GL_FRAMEBUFFER, fbo);
  glReadBuffer(GL_COLOR_ATTACHMENT0);
  std::vector<uint8_t> rgba((size_t)w * (size_t)h * 4);
  glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
  glBindFramebuffer(GL_FRAMEBUFFER, 0);

  /* Convert RGBA -> BGRA (Surface stores BGRA) and flip rows:
   * glReadPixels returns the FBO bottom-up, Surface is top-down. */
  for (int y = 0; y < h; y++) {
    uint8_t* row = dst + (size_t)y * stride;
    const uint8_t* src = rgba.data() + (size_t)(h - 1 - y) * (size_t)w * 4;
    for (int x = 0; x < w; x++) {
      row[x * 4 + 0] = src[x * 4 + 2]; /* B */
      row[x * 4 + 1] = src[x * 4 + 1]; /* G */
      row[x * 4 + 2] = src[x * 4 + 0]; /* R */
      row[x * 4 + 3] = src[x * 4 + 3]; /* A */
    }
  }
}

bool GlRendererBackend::begin_hybrid_frame(Surface* surface, Color clear) {
  if (!surface || !surface->pix || !initialized_ || !make_current()) return false;
  if (surface->w != fw_ || surface->h != fh_)
    if (!resize(surface, surface->w, surface->h)) return false;
  if (!frame_image_textures_.empty()) {
    std::vector<GLuint> ids;
    ids.reserve(frame_image_textures_.size());
    for (const auto& entry : frame_image_textures_) ids.push_back(entry.second);
    glDeleteTextures((GLsizei)ids.size(), ids.data());
    frame_image_textures_.clear();
    frame_image_bytes_ = 0;
  }
  glBindFramebuffer(GL_FRAMEBUFFER, fbo_);
  glViewport(0, 0, fw_, fh_);
  glDisable(GL_SCISSOR_TEST);
  glEnable(GL_BLEND);
  glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA,
                      GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
  /* The engine may repaint only a damage clip. Preserve the rest of the
   * previous BGRA frame instead of clearing it transparent (which the host
   * window commonly composites as black). */
  glBindTexture(GL_TEXTURE_2D, tex_);
  glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
  const uint8_t* seed = surface->pix;
  std::vector<uint8_t> packed;
  if (surface->stride != surface->w * 4) {
    try { packed.resize((size_t)surface->w * (size_t)surface->h * 4); }
    catch (...) { return false; }
    for (int y = 0; y < surface->h; ++y)
      memcpy(packed.data() + (size_t)y * surface->w * 4,
             surface->pix + (size_t)y * surface->stride,
             (size_t)surface->w * 4);
    seed = packed.data();
  }
  glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, fw_, fh_, GL_BGRA,
                  GL_UNSIGNED_BYTE, seed);
  glBindTexture(GL_TEXTURE_2D, 0);
  if (glGetError() != GL_NO_ERROR) {
    engine_log(2, "[gl] frame seed upload failed");
    return false;
  }
  (void)clear;
  return true;
}

bool GlRendererBackend::draw_fill_rect(Surface* surface, const Rect& rect, Color color,
                                       const float radius[4], const Rect* clip,
                                       const RoundedClip* rc, float alpha) {
  if (!surface || !initialized_) return false;
  if (rc && rc->active && radius && (radius[0] > .001f || radius[1] > .001f || radius[2] > .001f)) return false;
  float clip_radius[4] = {0,0,0,0};
  if (rc && rc->active) { for (int i=0;i<4;++i) clip_radius[i]=rc->radius[i]; radius=clip_radius; }
  uint8_t a = (uint8_t)std::min(255.f, color.a * alpha);
  if (a == 0 || rect.empty()) return true;
  if (!make_current()) return false;
  bool rounded = radius && (radius[0] > 0.001f || radius[1] > 0.001f || radius[2] > 0.001f || radius[3] > 0.001f);
  Rect effective = rect;
  if (rc && rc->active) {
    float x0=std::max(rect.x,rc->bounds.x), y0=std::max(rect.y,rc->bounds.y);
    float x1=std::min(rect.x+rect.w,rc->bounds.x+rc->bounds.w), y1=std::min(rect.y+rect.h,rc->bounds.y+rc->bounds.h);
    effective={x0,y0,std::max(0.f,x1-x0),std::max(0.f,y1-y0)};
  }
  bool full_clip = !clip && !(rc && rc->active);
  if (!rounded && full_clip) {
    pending_rects_.push_back({effective.x, effective.y, effective.w, effective.h, color.r, color.g, color.b, a, {}, false});
    return true;
  }
  flush_rect_batch();
  if (clip && clip->w > 0 && clip->h > 0) {
    glEnable(GL_SCISSOR_TEST);
    int x0 = std::max(0, (int)floorf(clip->x));
    int y0 = std::max(0, (int)floorf(clip->y));
    int x1 = std::min(fw_, (int)ceilf(clip->x + clip->w));
    int y1 = std::min(fh_, (int)ceilf(clip->y + clip->h));
    glScissor(x0, std::max(0, fh_ - y1), std::max(0, x1 - x0), std::max(0, y1 - y0));
  } else glDisable(GL_SCISSOR_TEST);
  if (rounded) draw_rounded_rect(effective.x, effective.y, effective.w, effective.h, radius, color.r, color.g, color.b, a);
  else draw_solid_rect(effective.x, effective.y, effective.w, effective.h, color.r, color.g, color.b, a);
  glDisable(GL_SCISSOR_TEST);
  return glGetError() == GL_NO_ERROR;
}

bool GlRendererBackend::draw_ring_rect(Surface* surface, const Rect& rect,
                                       const float radius[4], const float widths[4],
                                       Color color, const Rect* clip,
                                       const RoundedClip* rc, float alpha) {
  if (!surface || !radius || !widths || (rc && rc->active)) return false;
  for (int i = 0; i < 4; ++i) if (radius[i] > 0.001f) return false;
  bool ok = true;
  if (widths[0] > 0) ok = draw_fill_rect(surface, {rect.x, rect.y, rect.w, widths[0]}, color, nullptr, clip, rc, alpha) && ok;
  if (widths[2] > 0) ok = draw_fill_rect(surface, {rect.x, rect.y + rect.h - widths[2], rect.w, widths[2]}, color, nullptr, clip, rc, alpha) && ok;
  if (widths[3] > 0) ok = draw_fill_rect(surface, {rect.x, rect.y + widths[0], widths[3], std::max(0.f, rect.h - widths[0] - widths[2])}, color, nullptr, clip, rc, alpha) && ok;
  if (widths[1] > 0) ok = draw_fill_rect(surface, {rect.x + rect.w - widths[1], rect.y + widths[0], widths[1], std::max(0.f, rect.h - widths[0] - widths[2])}, color, nullptr, clip, rc, alpha) && ok;
  return ok;
}

void GlRendererBackend::flush_to_cpu(Surface* surface) {
  if (!surface || !surface->pix || !initialized_ || !make_current()) return;
  flush_rect_batch();
  gl_readback_rgba_to_bgra(fbo_, surface->w, surface->h, surface->pix, surface->stride);
}

/* upload stuff */
static GLuint gl_upload_texture(int w, int h, const uint8_t* bgra) {
  GLuint tex = 0;
  glGenTextures(1, &tex);
  glBindTexture(GL_TEXTURE_2D, tex);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_BGRA, GL_UNSIGNED_BYTE, bgra);
  glBindTexture(GL_TEXTURE_2D, 0);
  return tex;
}

bool GlRendererBackend::draw_surface(Surface* dst, const Surface* src, float alpha,
                                     const Rect* clip, const RoundedClip* rc) {
  if (!dst || !src || !src->pix || (rc && rc->active) || !initialized_) return false;
  flush_rect_batch();
  GLuint tex = gl_upload_texture(src->w, src->h, src->pix);
  if (!tex) return false;
  uint8_t a = (uint8_t)std::min(255.f, 255.f * alpha);
  if (clip && clip->w > 0 && clip->h > 0) {
    glEnable(GL_SCISSOR_TEST);
    int x0=std::max(0,(int)floorf(clip->x)), y0=std::max(0,(int)floorf(clip->y));
    int x1=std::min(fw_,(int)ceilf(clip->x+clip->w)), y1=std::min(fh_,(int)ceilf(clip->y+clip->h));
    glScissor(x0, std::max(0,fh_-y1), std::max(0,x1-x0), std::max(0,y1-y0));
  }
  draw_texture(tex, 0, 0, (float)src->w, (float)src->h, 0, 0, 1, 1, 255, 255, 255, a);
  glDisable(GL_SCISSOR_TEST); glDeleteTextures(1, &tex);
  return true;
}

bool GlRendererBackend::draw_image_pixels(Surface* dst, int iw, int ih,
                                          const uint8_t* bgra,
                                          const Rect& source, const Rect& dest,
                                          const Rect* clip, float alpha,
                                          bool cache_texture) {
  if (!dst || !bgra || iw <= 0 || ih <= 0 || !initialized_ ||
      source.empty() || dest.empty() || !make_current()) return false;
  if (iw > 4096 || ih > 4096) return false;
  size_t image_bytes = (size_t)iw * (size_t)ih * 4;
  if (image_bytes > 64u * 1024u * 1024u) return false;
  flush_rect_batch();
  GLuint tex = 0;
  auto cached = cache_texture ? frame_image_textures_.find(bgra) : frame_image_textures_.end();
  if (cached != frame_image_textures_.end()) tex = cached->second;
  else {
    if (cache_texture && image_bytes > 64u * 1024u * 1024u - frame_image_bytes_) return false;
    tex = gl_upload_texture(iw, ih, bgra);
    if (!tex) return false;
    if (cache_texture) {
      frame_image_textures_[bgra] = tex;
      frame_image_bytes_ += image_bytes;
    }
  }
  glDisable(GL_SCISSOR_TEST);
  if (clip) {
    glEnable(GL_SCISSOR_TEST);
    int x0 = std::max(0, (int)floorf(clip->x));
    int y0 = std::max(0, (int)floorf(clip->y));
    int x1 = std::min(fw_, (int)ceilf(clip->x + clip->w));
    int y1 = std::min(fh_, (int)ceilf(clip->y + clip->h));
    glScissor(x0, std::max(0, fh_ - y1), std::max(0, x1 - x0),
              std::max(0, y1 - y0));
  }
  float tx0 = source.x / (float)iw, ty0 = source.y / (float)ih;
  float tx1 = (source.x + source.w) / (float)iw;
  float ty1 = (source.y + source.h) / (float)ih;
  uint8_t a = (uint8_t)std::min(255.f, std::max(0.f, 255.f * alpha));
  draw_texture(tex, dest.x, dest.y, dest.w, dest.h, tx0, ty0, tx1, ty1,
               255, 255, 255, a);
  glDisable(GL_SCISSOR_TEST);
  if (!cache_texture) glDeleteTextures(1, &tex);
  return glGetError() == GL_NO_ERROR;
}


void GlRendererBackend::paint_document(Document* doc, Box* root, Surface* surface,
                                       ImageCacheView* images, float scroll_y,
                                       const TextSelection* sel, const Rect* clip) {
  if (!doc || !surface || !surface->pix) return;
  // this is a temp hack
  /* Keep OpenGL as the configured backend, but use the CPU reference painter
   * for page documents until the GPU gradient path is corrected. */
  cpu_renderer_backend()->paint_document(doc, root, surface, images,
                                         scroll_y, sel, clip);
}

/* THE ENDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDDD */
GlRendererBackend::GlRendererBackend() = default;
GlRendererBackend::~GlRendererBackend() { shutdown(); }

RendererBackend* gl_renderer_backend() {
  static GlRendererBackend backend;
  return &backend;
}

} // namespace sqrl
