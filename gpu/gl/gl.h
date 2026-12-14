// OpenGL 1.3 client library public header
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef APIENTRY
#define APIENTRY
#endif
#ifndef GLAPI
#define GLAPI extern
#endif
#ifndef GLAPIENTRY
#define GLAPIENTRY
#endif

// OpenGL 1.1..1.5 (+ VBOs & GLSL ES 2.0) C/C++ frontend built on gpu/core/ + /dev/dri/card0.
// Runs identically on VirtIO-GPU VirGL (Tier 3), Matrox G400 / ATI RV100 (Tier 1), and sw_rast (Tier 0).

#define GL_VERSION_1_1 1
#define GL_VERSION_1_2 1
#define GL_VERSION_1_3 1
#define GL_VERSION_1_4 1
#define GL_VERSION_1_5 1

typedef uint32_t  GLenum;
typedef uint8_t   GLboolean;
typedef uint32_t  GLbitfield;
typedef int8_t    GLbyte;
typedef int16_t   GLshort;
typedef int32_t   GLint;
typedef uint8_t   GLubyte;
typedef uint16_t  GLushort;
typedef uint32_t  GLuint;
typedef int32_t   GLsizei;
typedef float     GLfloat;
typedef float     GLclampf;
typedef double    GLdouble;
typedef double    GLclampd;
typedef void      GLvoid;
typedef char      GLchar;
typedef ptrdiff_t GLintptr;
typedef ptrdiff_t GLsizeiptr;

#define GL_FALSE 0u
#define GL_TRUE  1u

// Error codes
#define GL_NO_ERROR          0x0000u
#define GL_INVALID_ENUM      0x0500u
#define GL_INVALID_VALUE     0x0501u
#define GL_INVALID_OPERATION 0x0502u
#define GL_STACK_OVERFLOW    0x0503u
#define GL_STACK_UNDERFLOW   0x0504u
#define GL_OUT_OF_MEMORY     0x0505u

// Primitive types (full GL 1.1 set)
#define GL_POINTS         0x0000u
#define GL_LINES          0x0001u
#define GL_LINE_LOOP      0x0002u
#define GL_LINE_STRIP     0x0003u
#define GL_TRIANGLES      0x0004u
#define GL_TRIANGLE_STRIP 0x0005u
#define GL_TRIANGLE_FAN   0x0006u
#define GL_QUADS          0x0007u
#define GL_QUAD_STRIP     0x0008u
#define GL_POLYGON        0x0009u

// Clear buffer bits
#define GL_DEPTH_BUFFER_BIT   0x00000100u
#define GL_ACCUM_BUFFER_BIT   0x00000200u
#define GL_STENCIL_BUFFER_BIT 0x00000400u
#define GL_COLOR_BUFFER_BIT   0x00004000u

// Comparison functions (Depth & Alpha test)
#define GL_NEVER    0x0200u
#define GL_LESS     0x0201u
#define GL_EQUAL    0x0202u
#define GL_LEQUAL   0x0203u
#define GL_GREATER  0x0204u
#define GL_NOTEQUAL 0x0205u
#define GL_GEQUAL   0x0206u
#define GL_ALWAYS   0x0207u

// Enable / Disable capabilities
#define GL_CULL_FACE                0x0B44u
#define GL_LIGHTING                 0x0B50u
#define GL_COLOR_MATERIAL           0x0B57u
#define GL_FOG                      0x0B60u
#define GL_DEPTH_TEST               0x0B71u
#define GL_STENCIL_TEST             0x0B90u
#define GL_NORMALIZE                0x0BA1u
#define GL_ALPHA_TEST               0x0BC0u
#define GL_DITHER                   0x0BD0u
#define GL_BLEND                    0x0BE2u
#define GL_SCISSOR_TEST             0x0C11u
#define GL_TEXTURE_2D               0x0DE1u
#define GL_POLYGON_OFFSET_POINT     0x2A01u
#define GL_POLYGON_OFFSET_LINE      0x2A02u
#define GL_POLYGON_OFFSET_FILL      0x8037u
#define GL_POLYGON_OFFSET_FACTOR    0x8038u
#define GL_POLYGON_OFFSET_UNITS     0x2A00u
#define GL_RESCALE_NORMAL           0x803Au
#define GL_MULTISAMPLE              0x809Du
#define GL_SAMPLE_ALPHA_TO_COVERAGE 0x809Eu
#define GL_LIGHT0                   0x4000u
#define GL_LIGHT1                   0x4001u
#define GL_LIGHT2                   0x4002u
#define GL_LIGHT3                   0x4003u

// Draw / Read buffers & face winding & culling & polygon mode
#define GL_NONE           0x0000u
#define GL_FRONT_LEFT     0x0400u
#define GL_FRONT_RIGHT    0x0401u
#define GL_BACK_LEFT      0x0402u
#define GL_BACK_RIGHT     0x0403u
#define GL_FRONT          0x0404u
#define GL_BACK           0x0405u
#define GL_LEFT           0x0406u
#define GL_RIGHT          0x0407u
#define GL_FRONT_AND_BACK 0x0408u
#define GL_CW             0x0900u
#define GL_CCW            0x0901u
#define GL_POINT          0x1B00u
#define GL_LINE           0x1B01u
#define GL_FILL           0x1B02u

// Shading model
#define GL_FLAT   0x1D00u
#define GL_SMOOTH 0x1D01u

// Blend factors & equations (GL 1.1 / 1.2 / 1.4)
#define GL_ZERO                     0x0000u
#define GL_ONE                      0x0001u
#define GL_SRC_COLOR                0x0300u
#define GL_ONE_MINUS_SRC_COLOR      0x0301u
#define GL_SRC_ALPHA                0x0302u
#define GL_ONE_MINUS_SRC_ALPHA      0x0303u
#define GL_DST_ALPHA                0x0304u
#define GL_ONE_MINUS_DST_ALPHA      0x0305u
#define GL_DST_COLOR                0x0306u
#define GL_ONE_MINUS_DST_COLOR      0x0307u
#define GL_SRC_ALPHA_SATURATE       0x0308u
#define GL_CONSTANT_COLOR           0x8001u
#define GL_ONE_MINUS_CONSTANT_COLOR 0x8002u
#define GL_CONSTANT_ALPHA           0x8003u
#define GL_ONE_MINUS_CONSTANT_ALPHA 0x8004u
#define GL_FUNC_ADD                 0x8006u
#define GL_MIN                      0x8007u
#define GL_MAX                      0x8008u
#define GL_FUNC_SUBTRACT            0x800Au
#define GL_FUNC_REVERSE_SUBTRACT    0x800Bu

// Matrix modes
#define GL_MODELVIEW  0x1700u
#define GL_PROJECTION 0x1701u
#define GL_TEXTURE    0x1702u

// Lighting & material parameters
#define GL_AMBIENT                   0x1200u
#define GL_DIFFUSE                   0x1201u
#define GL_SPECULAR                  0x1202u
#define GL_POSITION                  0x1203u
#define GL_EMISSION                  0x1600u
#define GL_SHININESS                 0x1601u
#define GL_AMBIENT_AND_DIFFUSE       0x1602u
#define GL_LIGHT_MODEL_AMBIENT       0x0B53u
#define GL_LIGHT_MODEL_COLOR_CONTROL 0x81F8u
#define GL_SINGLE_COLOR              0x81F9u
#define GL_SEPARATE_SPECULAR_COLOR   0x81FAu

// Fog parameters & modes
#define GL_EXP         0x0800u
#define GL_EXP2        0x0801u
#define GL_LINEAR      0x2601u
#define GL_FOG_DENSITY 0x0B62u
#define GL_FOG_START   0x0B63u
#define GL_FOG_END     0x0B64u
#define GL_FOG_MODE    0x0B65u
#define GL_FOG_COLOR   0x0B66u

// Data types
#define GL_BYTE                        0x1400u
#define GL_UNSIGNED_BYTE               0x1401u
#define GL_SHORT                       0x1402u
#define GL_UNSIGNED_SHORT              0x1403u
#define GL_INT                         0x1404u
#define GL_UNSIGNED_INT                0x1405u
#define GL_FLOAT                       0x1406u
#define GL_2_BYTES                     0x1407u
#define GL_3_BYTES                     0x1408u
#define GL_4_BYTES                     0x1409u
#define GL_DOUBLE                      0x140Au
#define GL_UNSIGNED_SHORT_4_4_4_4      0x8033u
#define GL_UNSIGNED_SHORT_5_5_5_1      0x8034u
#define GL_UNSIGNED_INT_8_8_8_8        0x8035u
#define GL_UNSIGNED_INT_8_8_8_8_REV    0x8367u
#define GL_UNSIGNED_SHORT_5_6_5        0x8363u

// Pixel / Texture formats & internal formats
#define GL_COLOR_INDEX      0x1900u
#define GL_RED              0x1903u
#define GL_GREEN            0x1904u
#define GL_BLUE             0x1905u
#define GL_ALPHA            0x1906u
#define GL_RGB              0x1907u
#define GL_RGBA             0x1908u
#define GL_LUMINANCE        0x1909u
#define GL_LUMINANCE_ALPHA  0x190Au
#define GL_ALPHA4           0x803Bu
#define GL_ALPHA8           0x803Cu
#define GL_LUMINANCE4       0x803Fu
#define GL_LUMINANCE8       0x8040u
#define GL_LUMINANCE4_ALPHA4 0x8043u
#define GL_LUMINANCE8_ALPHA8 0x8045u
#define GL_INTENSITY        0x8049u
#define GL_INTENSITY4       0x804Au
#define GL_INTENSITY8       0x804Bu
#define GL_RGB4             0x804Fu
#define GL_RGB5             0x8050u
#define GL_RGB8             0x8051u
#define GL_RGBA2            0x8055u
#define GL_RGBA4            0x8056u
#define GL_RGB5_A1          0x8057u
#define GL_RGBA8            0x8058u
#define GL_BGR              0x80E0u
#define GL_BGRA             0x80E1u

// Texture parameters, filtering, multitexture & combiners (GL 1.1 / 1.2 / 1.3)
#define GL_NEAREST                    0x2600u
#define GL_NEAREST_MIPMAP_NEAREST     0x2700u
#define GL_LINEAR_MIPMAP_NEAREST      0x2701u
#define GL_NEAREST_MIPMAP_LINEAR      0x2702u
#define GL_LINEAR_MIPMAP_LINEAR       0x2703u
#define GL_TEXTURE_MAG_FILTER         0x2800u
#define GL_TEXTURE_MIN_FILTER         0x2801u
#define GL_TEXTURE_WRAP_S             0x2802u
#define GL_TEXTURE_WRAP_T             0x2803u
#define GL_TEXTURE_PRIORITY           0x8066u
#define GL_TEXTURE_BINDING_2D         0x8069u
#define GL_TEXTURE_MIN_LOD            0x813Au
#define GL_TEXTURE_MAX_LOD            0x813Bu
#define GL_TEXTURE_BASE_LEVEL         0x813Cu
#define GL_TEXTURE_MAX_LEVEL          0x813Du
#define GL_CLAMP                      0x2900u
#define GL_REPEAT                     0x2901u
#define GL_CLAMP_TO_EDGE              0x812Fu
#define GL_MIRRORED_REPEAT            0x8370u
#define GL_TEXTURE_ENV                0x2300u
#define GL_TEXTURE_ENV_MODE           0x2200u
#define GL_TEXTURE_ENV_COLOR          0x2201u
#define GL_MODULATE                   0x2100u
#define GL_DECAL                      0x2101u
#define GL_ADD                        0x0104u
#define GL_KEEP                       0x1E00u
#define GL_REPLACE                    0x1E01u
#define GL_INCR                       0x1E02u
#define GL_DECR                       0x1E03u
#define GL_INVERT                     0x150Au
#define GL_TEXTURE0                   0x84C0u
#define GL_TEXTURE1                   0x84C1u
#define GL_TEXTURE2                   0x84C2u
#define GL_TEXTURE3                   0x84C3u
#define GL_ACTIVE_TEXTURE             0x84E0u
#define GL_CLIENT_ACTIVE_TEXTURE      0x84E1u
#define GL_MAX_TEXTURE_UNITS          0x84E2u
#define GL_COMBINE                    0x8570u
#define GL_COMBINE_RGB                0x8571u
#define GL_COMBINE_ALPHA              0x8572u
#define GL_RGB_SCALE                  0x8573u
#define GL_ALPHA_SCALE                0x0D1Cu
#define GL_ADD_SIGNED                 0x8574u
#define GL_INTERPOLATE                0x8575u
#define GL_SUBTRACT                   0x84E7u
#define GL_CONSTANT                   0x8576u
#define GL_PRIMARY_COLOR              0x8577u
#define GL_PREVIOUS                   0x8578u
#define GL_SOURCE0_RGB                0x8580u
#define GL_SOURCE1_RGB                0x8581u
#define GL_SOURCE2_RGB                0x8582u
#define GL_SOURCE0_ALPHA              0x8588u
#define GL_SOURCE1_ALPHA              0x8589u
#define GL_SOURCE2_ALPHA              0x858Au
#define GL_OPERAND0_RGB               0x8590u
#define GL_OPERAND1_RGB               0x8591u
#define GL_OPERAND2_RGB               0x8592u
#define GL_OPERAND0_ALPHA             0x8598u
#define GL_OPERAND1_ALPHA             0x8599u
#define GL_OPERAND2_ALPHA             0x859Au
#define GL_DOT3_RGB                   0x86AEu
#define GL_DOT3_RGBA                  0x86AFu
#define GL_TEXTURE_MAX_ANISOTROPY_EXT     0x84FE
#define GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT 0x84FF

// Client state arrays
#define GL_VERTEX_ARRAY        0x8074u
#define GL_NORMAL_ARRAY        0x8075u
#define GL_COLOR_ARRAY         0x8076u
#define GL_TEXTURE_COORD_ARRAY 0x8078u

// Display list modes
#define GL_COMPILE             0x1300u
#define GL_COMPILE_AND_EXECUTE 0x1301u

// Queries, hints, and pixel store
#define GL_VENDOR                      0x1F00u
#define GL_RENDERER                    0x1F01u
#define GL_VERSION                     0x1F02u
#define GL_EXTENSIONS                  0x1F03u
#define GL_VIEWPORT                    0x0BA2u
#define GL_MODELVIEW_MATRIX            0x0BA6u
#define GL_PROJECTION_MATRIX           0x0BA7u
#define GL_TEXTURE_MATRIX              0x0BA8u
#define GL_DOUBLEBUFFER                0x0C32u
#define GL_PERSPECTIVE_CORRECTION_HINT 0x0C50u
#define GL_FOG_HINT                    0x0C54u
#define GL_UNPACK_ROW_LENGTH           0x0CF2u
#define GL_UNPACK_ALIGNMENT            0x0CF5u
#define GL_PACK_ROW_LENGTH             0x0D02u
#define GL_PACK_ALIGNMENT              0x0D05u
#define GL_MAX_TEXTURE_SIZE            0x0D33u
#define GL_SUBPIXEL_BITS               0x0D50u
#define GL_RED_BITS                    0x0D52u
#define GL_GREEN_BITS                  0x0D53u
#define GL_BLUE_BITS                   0x0D54u
#define GL_ALPHA_BITS                  0x0D55u
#define GL_DEPTH_BITS                  0x0D56u
#define GL_STENCIL_BITS                0x0D57u
#define GL_DONT_CARE                   0x1100u
#define GL_FASTEST                     0x1101u
#define GL_NICEST                      0x1102u
#define GL_MAX_ELEMENTS_VERTICES       0x80E8u
#define GL_MAX_ELEMENTS_INDICES        0x80E9u
#define GL_NUM_COMPRESSED_TEXTURE_FORMATS 0x86A2u
#define GL_COMPRESSED_TEXTURE_FORMATS     0x86A3u

// Buffer objects (GL 1.5 VBO / IBO)
#define GL_ARRAY_BUFFER         0x8892u
#define GL_ELEMENT_ARRAY_BUFFER 0x8893u
#define GL_READ_ONLY            0x88B8u
#define GL_WRITE_ONLY           0x88B9u
#define GL_READ_WRITE           0x88BAu
#define GL_STREAM_DRAW          0x88E0u
#define GL_STATIC_DRAW          0x88E4u
#define GL_DYNAMIC_DRAW         0x88E8u
#define GL_BUFFER_SIZE          0x8764u
#define GL_BUFFER_USAGE         0x8765u

// GL 1.4 / 1.5 enums
#define GL_COLOR_SUM                  0x8458u
#define GL_SECONDARY_COLOR_ARRAY      0x845Eu
#define GL_FOG_COORD_SRC              0x8450u
#define GL_FOG_COORD                  0x8451u
#define GL_FRAGMENT_DEPTH             0x8452u
#define GL_FOG_COORD_ARRAY            0x8457u
#define GL_POINT_SIZE_MIN             0x8126u
#define GL_POINT_SIZE_MAX             0x8127u
#define GL_POINT_FADE_THRESHOLD_SIZE  0x8128u
#define GL_POINT_DISTANCE_ATTENUATION 0x8129u
#define GL_GENERATE_MIPMAP            0x8191u
#define GL_INCR_WRAP                  0x8507u
#define GL_DECR_WRAP                  0x8508u
#define GL_SAMPLES_PASSED             0x8914u
#define GL_QUERY_RESULT               0x8866u
#define GL_QUERY_RESULT_AVAILABLE     0x8867u
#define GL_SRC0_RGB                   0x8580u
#define GL_SRC1_RGB                   0x8581u
#define GL_SRC2_RGB                   0x8582u
#define GL_SRC0_ALPHA                 0x8588u
#define GL_SRC1_ALPHA                 0x8589u
#define GL_SRC2_ALPHA                 0x858Au

// Shaders (GLSL ES 2.0)
#define GL_FRAGMENT_SHADER 0x8B30u
#define GL_VERTEX_SHADER   0x8B31u

// Context lifecycle (krnl /dev/dri/card0 bridge)
#ifdef __cplusplus
bool        glCreateContext(void);
void        glDestroyContext(void);
void        glSwapBuffers(bool vsync = true);
const char* glGetDriverName(void);
uint32_t    glGetWidth(void);
uint32_t    glGetHeight(void);
bool        glHasHw3d(void);
bool        glHasDoubleBuffer(void);
bool        glHasDepthBuffer(void);
#else
GLboolean   glCreateContext(void);
void        glDestroyContext(void);
void        glSwapBuffers(GLboolean vsync);
const char* glGetDriverName(void);
uint32_t    glGetWidth(void);
uint32_t    glGetHeight(void);
GLboolean   glHasHw3d(void);
GLboolean   glHasDoubleBuffer(void);
GLboolean   glHasDepthBuffer(void);
#endif

// State management & queries
void           glViewport(GLint x, GLint y, GLsizei width, GLsizei height);
void           glDepthRange(GLclampd znear, GLclampd zfar);
void           glScissor(GLint x, GLint y, GLsizei width, GLsizei height);
void           glBlendFunc(GLenum sfactor, GLenum dfactor);
void           glBlendColor(GLclampf r, GLclampf g, GLclampf b, GLclampf a);
void           glBlendEquation(GLenum mode);
void           glSampleCoverage(GLclampf value, GLboolean invert);
void           glAlphaFunc(GLenum func, GLclampf ref);
void           glDepthFunc(GLenum func);
void           glClearColor(GLclampf r, GLclampf g, GLclampf b, GLclampf a);
void           glClearDepth(GLclampd depth);
void           glClear(GLbitfield mask);
void           glEnable(GLenum cap);
void           glDisable(GLenum cap);
GLboolean      glIsEnabled(GLenum cap);
void           glFrontFace(GLenum mode);
void           glCullFace(GLenum mode);
void           glDepthMask(GLboolean flag);
void           glColorMask(GLboolean r, GLboolean g, GLboolean b, GLboolean a);
void           glShadeModel(GLenum mode);
void           glPolygonMode(GLenum face, GLenum mode);
void           glPolygonOffset(GLfloat factor, GLfloat units);
void           glPointSize(GLfloat size);
void           glLineWidth(GLfloat width);
void           glHint(GLenum target, GLenum mode);
void           glPixelStorei(GLenum pname, GLint param);
void           glDrawBuffer(GLenum mode);
void           glReadBuffer(GLenum mode);
void           glReadPixels(GLint x, GLint y, GLsizei width, GLsizei height,
                            GLenum format, GLenum type, GLvoid* pixels);
void           glFlush(void);
void           glFinish(void);
GLenum         glGetError(void);
const GLubyte* glGetString(GLenum name);
void           glGetIntegerv(GLenum pname, GLint* params);
void           glGetFloatv(GLenum pname, GLfloat* params);
void           glGetBooleanv(GLenum pname, GLboolean* params);

// Matrix stack
void glMatrixMode(GLenum mode);
void glLoadIdentity(void);
void glLoadMatrixf(const GLfloat* m16);
void glLoadTransposeMatrixf(const GLfloat* m16);
void glPushMatrix(void);
void glPopMatrix(void);
void glMultMatrixf(const GLfloat* m16);
void glMultTransposeMatrixf(const GLfloat* m16);
void glTranslatef(GLfloat x, GLfloat y, GLfloat z);
void glScalef(GLfloat x, GLfloat y, GLfloat z);
void glRotatef(GLfloat angle_deg, GLfloat x, GLfloat y, GLfloat z);
void glOrtho(GLdouble left, GLdouble right, GLdouble bottom, GLdouble top, GLdouble znear, GLdouble zfar);
void glFrustum(GLdouble left, GLdouble right, GLdouble bottom, GLdouble top, GLdouble znear, GLdouble zfar);
void glPerspective(GLfloat fovy_deg, GLfloat aspect, GLfloat znear, GLfloat zfar);

// Lighting, Materials & Fog
void glNormal3f(GLfloat nx, GLfloat ny, GLfloat nz);
void glNormal3fv(const GLfloat* v);
void glLightfv(GLenum light, GLenum pname, const GLfloat* params);
void glLightModelfv(GLenum pname, const GLfloat* params);
void glLightModeli(GLenum pname, GLint param);
void glMaterialfv(GLenum face, GLenum pname, const GLfloat* params);
void glMaterialf(GLenum face, GLenum pname, GLfloat param);
void glColorMaterial(GLenum face, GLenum mode);
void glFogi(GLenum pname, GLint param);
void glFogf(GLenum pname, GLfloat param);
void glFogfv(GLenum pname, const GLfloat* params);

// Textures & Multitexture (GL 1.1 / 1.2 / 1.3)
void glActiveTexture(GLenum texture);
void glClientActiveTexture(GLenum texture);
void glMultiTexCoord2f(GLenum target, GLfloat s, GLfloat t);
void glMultiTexCoord2fv(GLenum target, const GLfloat* v);
void glGenTextures(GLsizei n, GLuint* textures);
void glDeleteTextures(GLsizei n, const GLuint* textures);
void glBindTexture(GLenum target, GLuint texture);
void glTexParameteri(GLenum target, GLenum pname, GLint param);
void glTexParameterf(GLenum target, GLenum pname, GLfloat param);
void glGetTexParameterfv(GLenum target, GLenum pname, GLfloat* params);
void glTexEnvi(GLenum target, GLenum pname, GLint param);
void glTexEnvf(GLenum target, GLenum pname, GLfloat param);
void glTexEnvfv(GLenum target, GLenum pname, const GLfloat* params);
void glTexImage2D(GLenum target, GLint level, GLint internalformat,
                  GLsizei width, GLsizei height, GLint border,
                  GLenum format, GLenum type, const GLvoid* pixels);
void glTexSubImage2D(GLenum target, GLint level, GLint xoffset, GLint yoffset,
                     GLsizei width, GLsizei height, GLenum format, GLenum type,
                     const GLvoid* pixels);
void glCopyTexSubImage2D(GLenum target, GLint level, GLint xoffset, GLint yoffset,
                         GLint x, GLint y, GLsizei width, GLsizei height);
void glCompressedTexImage2D(GLenum target, GLint level, GLenum internalformat,
                            GLsizei width, GLsizei height, GLint border,
                            GLsizei imageSize, const GLvoid* data);
void glCompressedTexSubImage2D(GLenum target, GLint level, GLint xoffset, GLint yoffset,
                               GLsizei width, GLsizei height, GLenum format,
                               GLsizei imageSize, const GLvoid* data);
void glGenerateMipmap(GLenum target);

// Immediate-mode geometry
void glBegin(GLenum mode);
void glEnd(void);
void glColor3f(GLfloat r, GLfloat g, GLfloat b);
void glColor4f(GLfloat r, GLfloat g, GLfloat b, GLfloat a);
void glColor3ub(GLubyte r, GLubyte g, GLubyte b);
void glColor4ub(GLubyte r, GLubyte g, GLubyte b, GLubyte a);
void glColor4ubv(const GLubyte* v);
void glColor3fv(const GLfloat* v);
void glColor4fv(const GLfloat* v);
void glTexCoord2f(GLfloat u, GLfloat v);
void glTexCoord2fv(const GLfloat* v);
void glVertex2f(GLfloat x, GLfloat y);
void glVertex2i(GLint x, GLint y);
void glVertex3f(GLfloat x, GLfloat y, GLfloat z);
void glVertex3fv(const GLfloat* v);
void glRectf(GLfloat x1, GLfloat y1, GLfloat x2, GLfloat y2);

// Display lists
GLuint    glGenLists(GLsizei range);
void      glDeleteLists(GLuint list, GLsizei range);
void      glNewList(GLuint list, GLenum mode);
void      glEndList(void);
void      glCallList(GLuint list);
GLboolean glIsList(GLuint list);

// Buffer objects (GL 1.5 VBO / IBO)
void      glGenBuffers(GLsizei n, GLuint* buffers);
void      glDeleteBuffers(GLsizei n, const GLuint* buffers);
void      glBindBuffer(GLenum target, GLuint buffer);
void      glBufferData(GLenum target, GLsizeiptr size, const GLvoid* data, GLenum usage);
void      glBufferSubData(GLenum target, GLintptr offset, GLsizeiptr size, const GLvoid* data);
GLvoid*   glMapBuffer(GLenum target, GLenum access);
GLboolean glUnmapBuffer(GLenum target);
GLboolean glIsBuffer(GLuint buffer);
void      glGetBufferSubData(GLenum target, GLintptr offset, GLsizeiptr size, GLvoid* data);
void      glGetBufferParameteriv(GLenum target, GLenum pname, GLint* params);

// GL 1.4 / 1.5 entry points
void      glBlendFuncSeparate(GLenum sfactorRGB, GLenum dfactorRGB, GLenum sfactorAlpha, GLenum dfactorAlpha);
void      glSecondaryColor3f(GLfloat r, GLfloat g, GLfloat b);
void      glSecondaryColor3fv(const GLfloat* v);
void      glSecondaryColorPointer(GLint size, GLenum type, GLsizei stride, const GLvoid* ptr);
void      glFogCoordf(GLfloat coord);
void      glFogCoordfv(const GLfloat* coord);
void      glFogCoordPointer(GLenum type, GLsizei stride, const GLvoid* ptr);
void      glMultiDrawArrays(GLenum mode, const GLint* first, const GLsizei* count, GLsizei drawcount);
void      glMultiDrawElements(GLenum mode, const GLsizei* count, GLenum type, const GLvoid* const* indices, GLsizei drawcount);
void      glPointParameterf(GLenum pname, GLfloat param);
void      glPointParameterfv(GLenum pname, const GLfloat* params);

// Stencil buffer (GL 1.0 / hardware 24-bit Z + 8-bit stencil on Matrox G400/G450/G550)
void      glStencilFunc(GLenum func, GLint ref, GLuint mask);
void      glStencilOp(GLenum sfail, GLenum dpfail, GLenum dppass);
void      glStencilMask(GLuint mask);
void      glClearStencil(GLint s);
void      glGenQueries(GLsizei n, GLuint* ids);
void      glDeleteQueries(GLsizei n, const GLuint* ids);
GLboolean glIsQuery(GLuint id);
void      glBeginQuery(GLenum target, GLuint id);
void      glEndQuery(GLenum target);
void      glGetQueryObjectiv(GLuint id, GLenum pname, GLint* params);
void      glGetQueryObjectuiv(GLuint id, GLenum pname, GLuint* params);

// Vertex arrays & indexed draws (standard GL 1.1 signatures)
void glEnableClientState(GLenum array);
void glDisableClientState(GLenum array);
void glVertexPointer(GLint size, GLenum type, GLsizei stride, const GLvoid* ptr);
void glColorPointer(GLint size, GLenum type, GLsizei stride, const GLvoid* ptr);
void glNormalPointer(GLenum type, GLsizei stride, const GLvoid* ptr);
void glTexCoordPointer(GLint size, GLenum type, GLsizei stride, const GLvoid* ptr);
void glDrawArrays(GLenum mode, GLint first, GLsizei count);
void glDrawElements(GLenum mode, GLsizei count, GLenum type, const GLvoid* indices);
void glDrawRangeElements(GLenum mode, GLuint start, GLuint end, GLsizei count, GLenum type, const GLvoid* indices);

// Shaders & Programs (GL 2.0 / GLSL -> GfxIr -> TGSI)
#define GL_COMPILE_STATUS                     0x8B81
#define GL_LINK_STATUS                        0x8B82
GLuint glCreateShader(GLenum type);
void   glShaderSource(GLuint shader, GLsizei count, const GLchar* const* strings, const GLint* lengths);
void   glCompileShader(GLuint shader);
void   glDeleteShader(GLuint shader);
void   glGetShaderiv(GLuint shader, GLenum pname, GLint* params);
GLuint glCreateProgram(void);
void   glAttachShader(GLuint program, GLuint shader);
void   glLinkProgram(GLuint program);
void   glUseProgram(GLuint program);
void   glDeleteProgram(GLuint program);
void   glGetProgramiv(GLuint program, GLenum pname, GLint* params);

// Framebuffer Objects (GL_EXT_framebuffer_object / GL 3.0)
#define GL_FRAMEBUFFER                        0x8D40
#define GL_FRAMEBUFFER_EXT                    0x8D40
#define GL_FRAMEBUFFER_BINDING                0x8CA6
#define GL_COLOR_ATTACHMENT0                  0x8CE0
#define GL_COLOR_ATTACHMENT0_EXT              0x8CE0
#define GL_FRAMEBUFFER_COMPLETE               0x8CD5
#define GL_FRAMEBUFFER_COMPLETE_EXT           0x8CD5
#define GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT  0x8CD6
void   glGenFramebuffers(GLsizei n, GLuint* framebuffers);
void   glDeleteFramebuffers(GLsizei n, const GLuint* framebuffers);
void   glBindFramebuffer(GLenum target, GLuint framebuffer);
void   glFramebufferTexture2D(GLenum target, GLenum attachment, GLenum textarget, GLuint texture, GLint level);
GLenum glCheckFramebufferStatus(GLenum target);

// Extension lookup helper (used by SDL_GL_GetProcAddress)
void*  krnl_gl_get_proc_address(const char* name);

#ifdef __cplusplus
} // extern "C"
#endif
