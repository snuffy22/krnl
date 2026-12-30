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

// OpenGL 1.1..1.5 (+ VBOs & GLSL ES 2.0) C/C++ frontend built on gpu/core/ + /dev/dri/card$GPU_CARD (default 0).
// Runs identically on VirtIO-GPU VirGL (Tier 3), Matrox G400 / ATI RV100 (Tier 1), and the software pipe (Tier 0).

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
typedef uint16_t  GLhalfNV;
typedef uint32_t  GLuint;
typedef int32_t   GLsizei;
typedef float     GLfloat;
typedef float     GLclampf;
typedef int32_t   GLfixed;
typedef double    GLdouble;
typedef double    GLclampd;
typedef void      GLvoid;
typedef char      GLchar;
typedef ptrdiff_t GLintptr;
typedef ptrdiff_t GLsizeiptr;
typedef int64_t   GLint64EXT;
typedef uint64_t  GLuint64EXT;
typedef int64_t   GLint64;
typedef uint64_t  GLuint64;
typedef struct __GLsync* GLsync;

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
// GL_ARB_gpu_shader5
#define GL_GEOMETRY_SHADER_INVOCATIONS         0x887F
#define GL_MAX_GEOMETRY_SHADER_INVOCATIONS     0x8E5A
#define GL_MIN_FRAGMENT_INTERPOLATION_OFFSET   0x8E5B
#define GL_MAX_FRAGMENT_INTERPOLATION_OFFSET   0x8E5C
#define GL_FRAGMENT_INTERPOLATION_OFFSET_BITS  0x8E5D

// GL_ARB_shader_subroutine
#define GL_ACTIVE_SUBROUTINES                   0x8DE5
#define GL_ACTIVE_SUBROUTINE_UNIFORMS           0x8DE6
#define GL_MAX_SUBROUTINES                      0x8DE7
#define GL_MAX_SUBROUTINE_UNIFORM_LOCATIONS     0x8DE8
#define GL_ACTIVE_SUBROUTINE_UNIFORM_LOCATIONS  0x8E47
#define GL_ACTIVE_SUBROUTINE_MAX_LENGTH         0x8E48
#define GL_ACTIVE_SUBROUTINE_UNIFORM_MAX_LENGTH 0x8E49
#define GL_NUM_COMPATIBLE_SUBROUTINES           0x8E4A
#define GL_COMPATIBLE_SUBROUTINES               0x8E4B
#define GL_VERTEX_SUBROUTINE                    0x92E8
#define GL_TESS_CONTROL_SUBROUTINE              0x92E9
#define GL_TESS_EVALUATION_SUBROUTINE           0x92EA
#define GL_GEOMETRY_SUBROUTINE                  0x92EB
#define GL_FRAGMENT_SUBROUTINE                  0x92EC
#define GL_COMPUTE_SUBROUTINE                   0x92ED
#define GL_VERTEX_SUBROUTINE_UNIFORM            0x92EE
#define GL_TESS_CONTROL_SUBROUTINE_UNIFORM      0x92EF
#define GL_TESS_EVALUATION_SUBROUTINE_UNIFORM   0x92F0
#define GL_GEOMETRY_SUBROUTINE_UNIFORM          0x92F1
#define GL_FRAGMENT_SUBROUTINE_UNIFORM          0x92F2
#define GL_COMPUTE_SUBROUTINE_UNIFORM           0x92F3
GLint glGetSubroutineUniformLocation(GLuint program, GLenum shadertype, const GLchar *name);
GLuint glGetSubroutineIndex(GLuint program, GLenum shadertype, const GLchar *name);
void glGetActiveSubroutineUniformiv(GLuint program, GLenum shadertype, GLuint index, GLenum pname, GLint *values);
void glGetActiveSubroutineUniformName(GLuint program, GLenum shadertype, GLuint index, GLsizei bufsize, GLsizei *length, GLchar *name);
void glGetActiveSubroutineName(GLuint program, GLenum shadertype, GLuint index, GLsizei bufsize, GLsizei *length, GLchar *name);
void glUniformSubroutinesuiv(GLenum shadertype, GLsizei count, const GLuint *indices);
void glGetUniformSubroutineuiv(GLenum shadertype, GLint location, GLuint *params);
void glGetProgramStageiv(GLuint program, GLenum shadertype, GLenum pname, GLint *values);

// GL_ARB_tessellation_shader
#define GL_PATCHES                  0x000Eu
#define GL_PATCH_VERTICES                                    0x8E72
#define GL_PATCH_DEFAULT_INNER_LEVEL                         0x8E73
#define GL_PATCH_DEFAULT_OUTER_LEVEL                         0x8E74
#define GL_TESS_CONTROL_OUTPUT_VERTICES                      0x8E75
#define GL_TESS_GEN_MODE                                     0x8E76
#define GL_TESS_GEN_SPACING                                  0x8E77
#define GL_TESS_GEN_VERTEX_ORDER                             0x8E78
#define GL_TESS_GEN_POINT_MODE                               0x8E79
#define GL_ISOLINES                                          0x8E7A
#define GL_FRACTIONAL_ODD                                    0x8E7B
#define GL_FRACTIONAL_EVEN                                   0x8E7C
#define GL_MAX_PATCH_VERTICES                                0x8E7D
#define GL_MAX_TESS_GEN_LEVEL                                0x8E7E
#define GL_MAX_TESS_CONTROL_UNIFORM_COMPONENTS               0x8E7F
#define GL_MAX_TESS_EVALUATION_UNIFORM_COMPONENTS            0x8E80
#define GL_MAX_TESS_CONTROL_TEXTURE_IMAGE_UNITS              0x8E81
#define GL_MAX_TESS_EVALUATION_TEXTURE_IMAGE_UNITS           0x8E82
#define GL_MAX_TESS_CONTROL_OUTPUT_COMPONENTS                0x8E83
#define GL_MAX_TESS_PATCH_COMPONENTS                         0x8E84
#define GL_MAX_TESS_CONTROL_TOTAL_OUTPUT_COMPONENTS          0x8E85
#define GL_MAX_TESS_EVALUATION_OUTPUT_COMPONENTS             0x8E86
#define GL_TESS_EVALUATION_SHADER                            0x8E87
#define GL_TESS_CONTROL_SHADER                               0x8E88
#define GL_MAX_TESS_CONTROL_UNIFORM_BLOCKS                   0x8E89
#define GL_MAX_TESS_EVALUATION_UNIFORM_BLOCKS                0x8E8A
#define GL_MAX_TESS_CONTROL_INPUT_COMPONENTS                 0x886C
#define GL_MAX_TESS_EVALUATION_INPUT_COMPONENTS              0x886D
#define GL_MAX_COMBINED_TESS_CONTROL_UNIFORM_COMPONENTS      0x8E1E
#define GL_MAX_COMBINED_TESS_EVALUATION_UNIFORM_COMPONENTS   0x8E1F
#define GL_UNIFORM_BLOCK_REFERENCED_BY_TESS_CONTROL_SHADER    0x84F0
#define GL_UNIFORM_BLOCK_REFERENCED_BY_TESS_EVALUATION_SHADER 0x84F1
#define GL_IS_PER_PATCH                                      0x92E7
#define GL_REFERENCED_BY_TESS_CONTROL_SHADER                 0x9307
#define GL_REFERENCED_BY_TESS_EVALUATION_SHADER              0x9308
#define GL_PRIMITIVE_RESTART_FOR_PATCHES_SUPPORTED           0x8221
void glPatchParameteri(GLenum pname, GLint value);
void glPatchParameterfv(GLenum pname, const GLfloat *values);
// GL 3.2: geometry shaders
#define GL_LINES_ADJACENCY          0x000Au
#define GL_LINE_STRIP_ADJACENCY     0x000Bu
#define GL_TRIANGLES_ADJACENCY      0x000Cu
#define GL_TRIANGLE_STRIP_ADJACENCY 0x000Du
#define GL_GEOMETRY_SHADER          0x8DD9u
#define GL_GEOMETRY_VERTICES_OUT    0x8916u
#define GL_GEOMETRY_INPUT_TYPE      0x8917u
#define GL_GEOMETRY_OUTPUT_TYPE     0x8918u
#define GL_MAX_GEOMETRY_TEXTURE_IMAGE_UNITS     0x8C29u
#define GL_MAX_GEOMETRY_UNIFORM_COMPONENTS      0x8DDFu
#define GL_MAX_GEOMETRY_OUTPUT_VERTICES         0x8DE0u
#define GL_MAX_GEOMETRY_TOTAL_OUTPUT_COMPONENTS 0x8DE1u
#define GL_MAX_VERTEX_OUTPUT_COMPONENTS         0x9122u
#define GL_MAX_GEOMETRY_INPUT_COMPONENTS        0x9123u
#define GL_MAX_GEOMETRY_OUTPUT_COMPONENTS       0x9124u
#define GL_MAX_FRAGMENT_INPUT_COMPONENTS        0x9125u
#define GL_CONTEXT_PROFILE_MASK                 0x9126u
#define GL_CONTEXT_CORE_PROFILE_BIT             0x00000001u
#define GL_CONTEXT_COMPATIBILITY_PROFILE_BIT    0x00000002u
#define GL_PROGRAM_POINT_SIZE                   0x8642u
#define GL_FRAMEBUFFER_ATTACHMENT_LAYERED       0x8DA7u
#define GL_FRAMEBUFFER_INCOMPLETE_LAYER_TARGETS 0x8DA8u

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
#define GL_POLYGON_OFFSET_CLAMP     0x8E1Bu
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
#define GL_HALF_FLOAT                  0x140Bu
#define GL_HALF_FLOAT_NV               0x140Bu
#define GL_FIXED                       0x140Cu
#define GL_UNSIGNED_SHORT_4_4_4_4      0x8033u
#define GL_UNSIGNED_SHORT_5_5_5_1      0x8034u
#define GL_UNSIGNED_INT_8_8_8_8        0x8035u
#define GL_UNSIGNED_INT_8_8_8_8_REV    0x8367u
#define GL_UNSIGNED_SHORT_5_6_5        0x8363u

// Pixel / Texture formats & internal formats
#define GL_COLOR_INDEX      0x1900u
#define GL_RED              0x1903u
#define GL_RG               0x8227u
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
#define GL_MIRROR_CLAMP_TO_EDGE       0x8743u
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
#define GL_UNPACK_SKIP_ROWS            0x0CF3u
#define GL_UNPACK_SKIP_PIXELS          0x0CF4u
#define GL_UNPACK_ALIGNMENT            0x0CF5u
#define GL_PACK_ROW_LENGTH             0x0D02u
#define GL_PACK_SKIP_ROWS              0x0D03u
#define GL_PACK_SKIP_PIXELS            0x0D04u
#define GL_PACK_ALIGNMENT              0x0D05u
#define GL_CLIP_PLANE0                 0x3000u
#define GL_CLIP_PLANE1                 0x3001u
#define GL_CLIP_PLANE2                 0x3002u
#define GL_CLIP_PLANE3                 0x3003u
#define GL_CLIP_PLANE4                 0x3004u
#define GL_CLIP_PLANE5                 0x3005u
#define GL_CURRENT_BIT                 0x00000001u
#define GL_POINT_BIT                   0x00000002u
#define GL_LINE_BIT                    0x00000004u
#define GL_POLYGON_BIT                 0x00000008u
#define GL_LIGHTING_BIT                0x00000040u
#define GL_FOG_BIT                     0x00000080u
#define GL_VIEWPORT_BIT                0x00000800u
#define GL_ENABLE_BIT                  0x00002000u
#define GL_TEXTURE_BIT                 0x00040000u
#define GL_SCISSOR_BIT                 0x00080000u
#define GL_ALL_ATTRIB_BITS             0xFFFFFFFFu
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
// GL_ARB_pipeline_statistics_query, with GL_GEOMETRY_SHADER_INVOCATIONS
#define GL_VERTICES_SUBMITTED                  0x82EE
#define GL_PRIMITIVES_SUBMITTED                0x82EF
#define GL_VERTEX_SHADER_INVOCATIONS           0x82F0
#define GL_TESS_CONTROL_SHADER_PATCHES         0x82F1
#define GL_TESS_EVALUATION_SHADER_INVOCATIONS  0x82F2
#define GL_GEOMETRY_SHADER_PRIMITIVES_EMITTED  0x82F3
#define GL_FRAGMENT_SHADER_INVOCATIONS         0x82F4
#define GL_COMPUTE_SHADER_INVOCATIONS          0x82F5
#define GL_CLIPPING_INPUT_PRIMITIVES           0x82F6
#define GL_CLIPPING_OUTPUT_PRIMITIVES          0x82F7
#define GL_VERTICES_SUBMITTED_ARB                 GL_VERTICES_SUBMITTED
#define GL_PRIMITIVES_SUBMITTED_ARB               GL_PRIMITIVES_SUBMITTED
#define GL_VERTEX_SHADER_INVOCATIONS_ARB          GL_VERTEX_SHADER_INVOCATIONS
#define GL_TESS_CONTROL_SHADER_PATCHES_ARB        GL_TESS_CONTROL_SHADER_PATCHES
#define GL_TESS_EVALUATION_SHADER_INVOCATIONS_ARB GL_TESS_EVALUATION_SHADER_INVOCATIONS
#define GL_GEOMETRY_SHADER_PRIMITIVES_EMITTED_ARB GL_GEOMETRY_SHADER_PRIMITIVES_EMITTED
#define GL_FRAGMENT_SHADER_INVOCATIONS_ARB        GL_FRAGMENT_SHADER_INVOCATIONS
#define GL_COMPUTE_SHADER_INVOCATIONS_ARB         GL_COMPUTE_SHADER_INVOCATIONS
#define GL_CLIPPING_INPUT_PRIMITIVES_ARB          GL_CLIPPING_INPUT_PRIMITIVES
#define GL_CLIPPING_OUTPUT_PRIMITIVES_ARB         GL_CLIPPING_OUTPUT_PRIMITIVES
#define GL_ANY_SAMPLES_PASSED         0x8C2Fu
#define GL_ANY_SAMPLES_PASSED_CONSERVATIVE 0x8D6Au // GL_ARB_ES3_compatibility
#define GL_PRIMITIVE_RESTART_FIXED_INDEX 0x8D69u
#define GL_MAX_ELEMENT_INDEX          0x8D6Bu
#define GL_QUERY_WAIT                 0x8E13u
#define GL_TRANSFORM_FEEDBACK_VARYING_MAX_LENGTH        0x8C76u
#define GL_TRANSFORM_FEEDBACK_BUFFER_MODE               0x8C7Fu
#define GL_MAX_TRANSFORM_FEEDBACK_SEPARATE_COMPONENTS   0x8C80u
#define GL_TRANSFORM_FEEDBACK_VARYINGS                  0x8C83u
#define GL_TRANSFORM_FEEDBACK_BUFFER_START              0x8C84u
#define GL_TRANSFORM_FEEDBACK_BUFFER_SIZE               0x8C85u
#define GL_PRIMITIVES_GENERATED                         0x8C87u
#define GL_TRANSFORM_FEEDBACK_PRIMITIVES_WRITTEN        0x8C88u
#define GL_RASTERIZER_DISCARD                           0x8C89u
#define GL_MAX_TRANSFORM_FEEDBACK_INTERLEAVED_COMPONENTS 0x8C8Au
#define GL_MAX_TRANSFORM_FEEDBACK_BUFFERS               0x8E70u
#define GL_MAX_TRANSFORM_FEEDBACK_SEPARATE_ATTRIBS      0x8C8Bu
#define GL_INTERLEAVED_ATTRIBS                          0x8C8Cu
#define GL_SEPARATE_ATTRIBS                             0x8C8Du
#define GL_TRANSFORM_FEEDBACK_BUFFER                    0x8C8Eu
#define GL_TRANSFORM_FEEDBACK_BUFFER_BINDING            0x8C8Fu
#define GL_QUERY_NO_WAIT              0x8E14u
#define GL_QUERY_BY_REGION_WAIT       0x8E15u
#define GL_QUERY_BY_REGION_NO_WAIT    0x8E16u
// GL_ARB_conditional_render_inverted
#define GL_PARAMETER_BUFFER_ARB             0x80EEu
#define GL_PARAMETER_BUFFER                 GL_PARAMETER_BUFFER_ARB
#define GL_PARAMETER_BUFFER_BINDING_ARB     0x80EFu
#define GL_PARAMETER_BUFFER_BINDING         GL_PARAMETER_BUFFER_BINDING_ARB
#define GL_TRANSFORM_FEEDBACK_OVERFLOW_ARB  0x82ECu
#define GL_TRANSFORM_FEEDBACK_OVERFLOW      GL_TRANSFORM_FEEDBACK_OVERFLOW_ARB
#define GL_TRANSFORM_FEEDBACK_STREAM_OVERFLOW_ARB 0x82EDu
#define GL_TRANSFORM_FEEDBACK_STREAM_OVERFLOW GL_TRANSFORM_FEEDBACK_STREAM_OVERFLOW_ARB
#define GL_QUERY_WAIT_INVERTED              0x8E17u
#define GL_QUERY_NO_WAIT_INVERTED           0x8E18u
#define GL_QUERY_BY_REGION_WAIT_INVERTED    0x8E19u
#define GL_QUERY_BY_REGION_NO_WAIT_INVERTED 0x8E1Au
#define GL_SAMPLE_BUFFERS             0x80A8u
#define GL_SAMPLES                    0x80A9u
#define GL_TEXTURE_1D                 0x0DE0u
#define GL_COLOR_LOGIC_OP             0x0BF2u
#define GL_LOGIC_OP_MODE              0x0BF0u
#define GL_QUERY_RESULT               0x8866u
#define GL_QUERY_RESULT_AVAILABLE     0x8867u
#define GL_TIME_ELAPSED_EXT           0x88BFu
#define GL_TIME_ELAPSED               0x88BFu
#define GL_TIMESTAMP                  0x8E28u
#define GL_SRC0_RGB                   0x8580u
#define GL_SRC1_RGB                   0x8581u
#define GL_SRC2_RGB                   0x8582u
#define GL_SRC1_COLOR                 0x88F9u
#define GL_ONE_MINUS_SRC1_COLOR       0x88FAu
#define GL_ONE_MINUS_SRC1_ALPHA       0x88FBu
#define GL_MAX_DUAL_SOURCE_DRAW_BUFFERS 0x88FCu
#define GL_SRC0_ALPHA                 0x8588u
#define GL_SRC1_ALPHA                 0x8589u
#define GL_SRC2_ALPHA                 0x858Au

// Shaders (GLSL ES 2.0)
#define GL_FRAGMENT_SHADER 0x8B30u
#define GL_VERTEX_SHADER   0x8B31u

// Context lifecycle (krnl /dev/dri/card0 bridge)
GLboolean   glCreateContextWithBuffering(GLboolean double_buffer);
// Window of width x height pixels at the bottom left of the screen; 0 takes the screen size
GLboolean   glCreateWindowContext(GLboolean double_buffer, GLsizei width, GLsizei height);
// Before glCreateWindowContext: GL_FALSE asks for window colour buffers without alpha bits (default GL_TRUE)
void        glWindowAlpha(GLboolean alpha);
void        glWindowBits(GLint color_bpp, GLint depth_bits);
void        glWindowTitle(const char* title);
void        glWindowPointer(unsigned int flags, int x, int y, unsigned int width, unsigned int height);
int         glPollWmEvent(void* ev_out, unsigned int max_bytes);
// Version, profile (from 3.2 on) and forward compatibility of the next context; its creation fails when the device
// has less. Contexts without a request are of the highest compatibility version.
void        glContextAttribs(GLint major, GLint minor, GLboolean core, GLboolean forward);
void        glContextDebug(GLboolean on); // the next context is a debug context
void        glContextNoError(GLboolean on); // its errors are undefined behaviour; not together with debug or robustness
// The next context has robust buffer access, or is lost with a GPU reset (GL_LOSE_CONTEXT_ON_RESET, which makes
// glGetGraphicsResetStatus report it)
void        glContextRobustness(GLboolean access, GLboolean lose_on_reset);
uint32_t    glGetSubmissionCount(void); // Successful DRM command streams since context creation
#ifdef __cplusplus
bool        glCreateContext(void);
void        glDestroyContext(void);
void        glSwapBuffers(bool vsync = true);
const char* glGetDriverName(void);
// Size of the colour buffers, which is that of the screen or larger, not that of the window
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
void           glBlendEquationSeparate(GLenum modeRGB, GLenum modeAlpha);
void           glPushAttrib(GLbitfield mask);
void           glPopAttrib(void);
void           glClipPlane(GLenum plane, const GLdouble* equation);
void           glGetClipPlane(GLenum plane, GLdouble* equation);
void           glSampleCoverage(GLclampf value, GLboolean invert);
void           glAlphaFunc(GLenum func, GLclampf ref);
void           glDepthFunc(GLenum func);
void           glClearColor(GLclampf r, GLclampf g, GLclampf b, GLclampf a);
void           glClearDepth(GLclampd depth);
void           glClear(GLbitfield mask);
void           glEnable(GLenum cap);
// GL_EXT_draw_buffers2, GL_ARB_draw_buffers_blend
void           glEnableIndexedEXT(GLenum target, GLuint index);
void           glDisableIndexedEXT(GLenum target, GLuint index);
GLboolean      glIsEnabledIndexedEXT(GLenum target, GLuint index);
void           glColorMaskIndexedEXT(GLuint buf, GLboolean r, GLboolean g, GLboolean b, GLboolean a);
void           glGetBooleanIndexedvEXT(GLenum target, GLuint index, GLboolean* data);
void           glGetIntegerIndexedvEXT(GLenum target, GLuint index, GLint* data);
void           glGetInteger64i_v(GLenum target, GLuint index, GLint64* data);
void           glBlendEquationiARB(GLuint buf, GLenum mode);
void           glBlendEquationSeparateiARB(GLuint buf, GLenum modeRGB, GLenum modeAlpha);
void           glBlendFunciARB(GLuint buf, GLenum src, GLenum dst);
void           glBlendFuncSeparateiARB(GLuint buf, GLenum srcRGB, GLenum dstRGB, GLenum srcAlpha, GLenum dstAlpha);
// GL_EXT_provoking_vertex, GL_ARB_provoking_vertex
void           glProvokingVertexEXT(GLenum mode);
void           glClipControl(GLenum origin, GLenum depth); // GL_ARB_clip_control
void           glClampColor(GLenum target, GLenum clamp);
void           glDisable(GLenum cap);
GLboolean      glIsEnabled(GLenum cap);
void           glFrontFace(GLenum mode);
void           glCullFace(GLenum mode);
void           glDepthMask(GLboolean flag);
void           glColorMask(GLboolean r, GLboolean g, GLboolean b, GLboolean a);
void           glShadeModel(GLenum mode);
void           glPolygonMode(GLenum face, GLenum mode);
void           glPolygonOffset(GLfloat factor, GLfloat units);
void           glPolygonOffsetClamp(GLfloat factor, GLfloat units, GLfloat clamp);
void           glPolygonOffsetClampEXT(GLfloat factor, GLfloat units, GLfloat clamp);
void           glPointSize(GLfloat size);
void           glLineWidth(GLfloat width);
void           glHint(GLenum target, GLenum mode);
void           glPixelStorei(GLenum pname, GLint param);
void           glDrawBuffer(GLenum mode);
void           glDrawBuffers(GLsizei n, const GLenum* bufs);
void           glReadBuffer(GLenum mode);
void           glReadPixels(GLint x, GLint y, GLsizei width, GLsizei height,
                            GLenum format, GLenum type, GLvoid* pixels);
void           glFlush(void);
void           glFinish(void);
GLenum         glGetError(void);
const GLubyte* glGetString(GLenum name);
const GLubyte* glGetStringi(GLenum name, GLuint index);
void           glGetIntegerv(GLenum pname, GLint* params);
void           glGetFloatv(GLenum pname, GLfloat* params);
void           glGetBooleanv(GLenum pname, GLboolean* params);

// Matrix stack
void glMatrixMode(GLenum mode);
void glLoadIdentity(void);
void glLoadMatrixf(const GLfloat* m16);
void glLoadMatrixd(const GLdouble* m16);
void glLoadTransposeMatrixf(const GLfloat* m16);
void glPushMatrix(void);
void glPopMatrix(void);
void glMultMatrixf(const GLfloat* m16);
void glMultMatrixd(const GLdouble* m16);
void glMultTransposeMatrixf(const GLfloat* m16);
void glTranslatef(GLfloat x, GLfloat y, GLfloat z);
void glScalef(GLfloat x, GLfloat y, GLfloat z);
void glScaled(GLdouble x, GLdouble y, GLdouble z);
void glRotatef(GLfloat angle_deg, GLfloat x, GLfloat y, GLfloat z);
void glOrtho(GLdouble left, GLdouble right, GLdouble bottom, GLdouble top, GLdouble znear, GLdouble zfar);
void glFrustum(GLdouble left, GLdouble right, GLdouble bottom, GLdouble top, GLdouble znear, GLdouble zfar);
void glPerspective(GLfloat fovy_deg, GLfloat aspect, GLfloat znear, GLfloat zfar);

// Lighting, Materials & Fog
void glNormal3f(GLfloat nx, GLfloat ny, GLfloat nz);
void glNormal3fv(const GLfloat* v);
void glLightf(GLenum light, GLenum pname, GLfloat param);
void glLightfv(GLenum light, GLenum pname, const GLfloat* params);
void glLightModelfv(GLenum pname, const GLfloat* params);
void glLightModeli(GLenum pname, GLint param);
void glMaterialfv(GLenum face, GLenum pname, const GLfloat* params);
void glMaterialf(GLenum face, GLenum pname, GLfloat param);
void glGetMaterialfv(GLenum face, GLenum pname, GLfloat* params);
void glGetMaterialiv(GLenum face, GLenum pname, GLint* params);
void glGetLightfv(GLenum light, GLenum pname, GLfloat* params);
void glGetLightiv(GLenum light, GLenum pname, GLint* params);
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
GLboolean glIsTexture(GLuint texture);
GLboolean glAreTexturesResident(GLsizei n, const GLuint* textures, GLboolean* residences);
void glPrioritizeTextures(GLsizei n, const GLuint* textures, const GLclampf* priorities);
void glBindTexture(GLenum target, GLuint texture);
void glTexParameteri(GLenum target, GLenum pname, GLint param);
void glTexParameterf(GLenum target, GLenum pname, GLfloat param);
void glTexParameteriv(GLenum target, GLenum pname, const GLint* params);
void glTexParameterfv(GLenum target, GLenum pname, const GLfloat* params);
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
void glCompressedTexImage1D(GLenum target, GLint level, GLenum internalformat, GLsizei width, GLint border,
                            GLsizei imageSize, const void* data);
void glCompressedTexImage3D(GLenum target, GLint level, GLenum internalformat, GLsizei width, GLsizei height,
                            GLsizei depth, GLint border, GLsizei imageSize, const void* data);
void glCompressedTexSubImage1D(GLenum target, GLint level, GLint xoffset, GLsizei width, GLenum format,
                               GLsizei imageSize, const void* data);
void glCompressedTexSubImage3D(GLenum target, GLint level, GLint xoffset, GLint yoffset, GLint zoffset, GLsizei width,
                               GLsizei height, GLsizei depth, GLenum format, GLsizei imageSize, const void* data);
void glGetCompressedTexImage(GLenum target, GLint level, void* img);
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
void      glCallLists(GLsizei n, GLenum type, const GLvoid* lists);
void      glListBase(GLuint base);
GLboolean glIsList(GLuint list);

// Buffer objects (GL 1.5 VBO / IBO)
void      glGenBuffers(GLsizei n, GLuint* buffers);
void      glDeleteBuffers(GLsizei n, const GLuint* buffers);
void      glBindBuffer(GLenum target, GLuint buffer);
void      glBufferData(GLenum target, GLsizeiptr size, const GLvoid* data, GLenum usage);
// GL_ARB_copy_buffer
void      glClearBufferData(GLenum target, GLenum internalformat, GLenum format, GLenum type, const void* data);
void      glClearBufferSubData(GLenum target, GLenum internalformat, GLintptr offset, GLsizeiptr size, GLenum format,
                               GLenum type, const void* data);
void      glCopyBufferSubData(GLenum readTarget, GLenum writeTarget, GLintptr readOffset, GLintptr writeOffset,
                              GLsizeiptr size);
void      glBufferSubData(GLenum target, GLintptr offset, GLsizeiptr size, const GLvoid* data);
GLvoid*   glMapBuffer(GLenum target, GLenum access);
GLboolean glUnmapBuffer(GLenum target);
GLvoid*   glMapBufferRange(GLenum target, GLintptr offset, GLsizeiptr length, GLbitfield access);
void      glFlushMappedBufferRange(GLenum target, GLintptr offset, GLsizeiptr length);
void      glGetBufferPointerv(GLenum target, GLenum pname, GLvoid** params);
GLboolean glIsBuffer(GLuint buffer);
void      glGetBufferSubData(GLenum target, GLintptr offset, GLsizeiptr size, GLvoid* data);
void      glGetBufferParameteriv(GLenum target, GLenum pname, GLint* params);
void      glGetBufferParameteri64v(GLenum target, GLenum pname, GLint64* params);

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
void      glBeginConditionalRender(GLuint id, GLenum mode);
void      glBindBufferBase(GLenum target, GLuint index, GLuint buffer);
void      glBindBufferOffsetEXT(GLenum target, GLuint index, GLuint buffer, GLintptr offset);
void      glBindBufferRange(GLenum target, GLuint index, GLuint buffer, GLintptr offset, GLsizeiptr size);
void      glBeginTransformFeedback(GLenum mode);
void      glGetUniformIndices(GLuint program, GLsizei count, const GLchar* const* names, GLuint* indices);
void      glGetActiveUniformsiv(GLuint program, GLsizei count, const GLuint* indices, GLenum pname, GLint* params);
void      glGetActiveUniformName(GLuint program, GLuint index, GLsizei bufsize, GLsizei* length, GLchar* name);
GLuint    glGetUniformBlockIndex(GLuint program, const GLchar* name);
void      glGetActiveUniformBlockiv(GLuint program, GLuint index, GLenum pname, GLint* params);
void      glGetActiveUniformBlockName(GLuint program, GLuint index, GLsizei bufsize, GLsizei* length, GLchar* name);
void      glUniformBlockBinding(GLuint program, GLuint index, GLuint binding);
GLsync    glFenceSync(GLenum condition, GLbitfield flags);
GLboolean glIsSync(GLsync sync);
void      glDeleteSync(GLsync sync);
GLenum    glClientWaitSync(GLsync sync, GLbitfield flags, GLuint64 timeout);
void      glWaitSync(GLsync sync, GLbitfield flags, GLuint64 timeout);
void      glGetSynciv(GLsync sync, GLenum pname, GLsizei size, GLsizei* length, GLint* values);
void      glGetInteger64v(GLenum pname, GLint64* params);
void      glDrawElementsBaseVertex(GLenum mode, GLsizei count, GLenum type, const GLvoid* indices, GLint base);
void      glDrawRangeElementsBaseVertex(GLenum mode, GLuint start, GLuint end, GLsizei count, GLenum type, const GLvoid* indices, GLint base);
#define GL_DRAW_INDIRECT_BUFFER             0x8F3F
#define GL_DRAW_INDIRECT_BUFFER_BINDING     0x8F43
void      glDrawArraysInstancedBaseInstance(GLenum mode, GLint first, GLsizei count, GLsizei instances, GLuint baseinstance);
void      glDrawElementsInstancedBaseInstance(GLenum mode, GLsizei count, GLenum type, const GLvoid* indices, GLsizei instances,
                                              GLuint baseinstance);
void      glDrawElementsInstancedBaseVertexBaseInstance(GLenum mode, GLsizei count, GLenum type, const GLvoid* indices,
                                                        GLsizei instances, GLint base, GLuint baseinstance);
void      glDrawArraysIndirect(GLenum mode, const GLvoid* indirect);
void      glDrawElementsIndirect(GLenum mode, GLenum type, const GLvoid* indirect);
void      glMultiDrawArraysIndirect(GLenum mode, const GLvoid* indirect, GLsizei drawcount, GLsizei stride);
void      glMultiDrawElementsIndirect(GLenum mode, GLenum type, const GLvoid* indirect, GLsizei drawcount, GLsizei stride);
void      glDrawElementsInstancedBaseVertex(GLenum mode, GLsizei count, GLenum type, const GLvoid* indices, GLsizei instances, GLint base);
void      glMultiDrawElementsBaseVertex(GLenum mode, const GLsizei* count, GLenum type, const GLvoid* const* indices, GLsizei draws, const GLint* base);
void      glTexBuffer(GLenum target, GLenum internalformat, GLuint buffer);
void      glTexBufferRange(GLenum target, GLenum internalformat, GLuint buffer, GLintptr offset, GLsizeiptr size);
void      glPrimitiveRestartIndex(GLuint index);
void      glPrimitiveRestartIndexNV(GLuint index);
void      glPrimitiveRestartNV(void);
// NV_half_float
void      glVertex2hNV(GLhalfNV x, GLhalfNV y);
void      glVertex2hvNV(const GLhalfNV* v);
void      glVertex3hNV(GLhalfNV x, GLhalfNV y, GLhalfNV z);
void      glVertex3hvNV(const GLhalfNV* v);
void      glVertex4hNV(GLhalfNV x, GLhalfNV y, GLhalfNV z, GLhalfNV w);
void      glVertex4hvNV(const GLhalfNV* v);
void      glNormal3hNV(GLhalfNV x, GLhalfNV y, GLhalfNV z);
void      glNormal3hvNV(const GLhalfNV* v);
void      glColor3hNV(GLhalfNV r, GLhalfNV g, GLhalfNV b);
void      glColor3hvNV(const GLhalfNV* v);
void      glColor4hNV(GLhalfNV r, GLhalfNV g, GLhalfNV b, GLhalfNV a);
void      glColor4hvNV(const GLhalfNV* v);
void      glTexCoord1hNV(GLhalfNV s);
void      glTexCoord1hvNV(const GLhalfNV* v);
void      glTexCoord2hNV(GLhalfNV s, GLhalfNV t);
void      glTexCoord2hvNV(const GLhalfNV* v);
void      glTexCoord3hNV(GLhalfNV s, GLhalfNV t, GLhalfNV r);
void      glTexCoord3hvNV(const GLhalfNV* v);
void      glTexCoord4hNV(GLhalfNV s, GLhalfNV t, GLhalfNV r, GLhalfNV q);
void      glTexCoord4hvNV(const GLhalfNV* v);
void      glMultiTexCoord1hNV(GLenum target, GLhalfNV s);
void      glMultiTexCoord1hvNV(GLenum target, const GLhalfNV* v);
void      glMultiTexCoord2hNV(GLenum target, GLhalfNV s, GLhalfNV t);
void      glMultiTexCoord2hvNV(GLenum target, const GLhalfNV* v);
void      glMultiTexCoord3hNV(GLenum target, GLhalfNV s, GLhalfNV t, GLhalfNV r);
void      glMultiTexCoord3hvNV(GLenum target, const GLhalfNV* v);
void      glMultiTexCoord4hNV(GLenum target, GLhalfNV s, GLhalfNV t, GLhalfNV r, GLhalfNV q);
void      glMultiTexCoord4hvNV(GLenum target, const GLhalfNV* v);
void      glFogCoordhNV(GLhalfNV fog);
void      glFogCoordhvNV(const GLhalfNV* fog);
void      glSecondaryColor3hNV(GLhalfNV r, GLhalfNV g, GLhalfNV b);
void      glSecondaryColor3hvNV(const GLhalfNV* v);
void      glEndTransformFeedback(void);
void      glTransformFeedbackVaryings(GLuint program, GLsizei count, const GLchar* const* varyings, GLenum mode);
void      glGetTransformFeedbackVarying(GLuint program, GLuint index, GLsizei bufsize, GLsizei* length, GLsizei* size,
                                        GLenum* type, GLchar* name);
void      glEndConditionalRender(void);
void      glGetQueryObjectiv(GLuint id, GLenum pname, GLint* params);
void      glGetQueryObjectuiv(GLuint id, GLenum pname, GLuint* params);
void      glGetQueryObjecti64vEXT(GLuint id, GLenum pname, GLint64EXT* params);
void      glGetQueryObjectui64vEXT(GLuint id, GLenum pname, GLuint64EXT* params);
// GL_ARB_timer_query
void      glQueryCounter(GLuint id, GLenum target);
void      glGetQueryObjecti64v(GLuint id, GLenum pname, GLint64* params);
void      glGetQueryObjectui64v(GLuint id, GLenum pname, GLuint64* params);

// Vertex arrays & indexed draws (standard GL 1.1 signatures)
void glEnableClientState(GLenum array);
void glDisableClientState(GLenum array);
void glVertexPointer(GLint size, GLenum type, GLsizei stride, const GLvoid* ptr);
void glColorPointer(GLint size, GLenum type, GLsizei stride, const GLvoid* ptr);
void glNormalPointer(GLenum type, GLsizei stride, const GLvoid* ptr);
void glTexCoordPointer(GLint size, GLenum type, GLsizei stride, const GLvoid* ptr);
void glDrawArrays(GLenum mode, GLint first, GLsizei count);
void glDrawArraysInstanced(GLenum mode, GLint first, GLsizei count, GLsizei instances);
void glDrawElementsInstanced(GLenum mode, GLsizei count, GLenum type, const GLvoid* indices, GLsizei instances);
void glVertexAttribDivisor(GLuint index, GLuint divisor);
void glGenVertexArrays(GLsizei n, GLuint* arrays);
void glBindVertexArray(GLuint array);
void glDeleteVertexArrays(GLsizei n, const GLuint* arrays);
GLboolean glIsVertexArray(GLuint array);
void glGenVertexArraysAPPLE(GLsizei n, GLuint* arrays);
void glBindVertexArrayAPPLE(GLuint array);
void glArrayElement(GLint i);
void glDrawElements(GLenum mode, GLsizei count, GLenum type, const GLvoid* indices);
void glDrawRangeElements(GLenum mode, GLuint start, GLuint end, GLsizei count, GLenum type, const GLvoid* indices);

// Shaders & Programs (GL 2.0 / 2.1, GLSL 1.10 / 1.20 on the programmable pipeline)
#ifndef GL_COMPILE_STATUS
#define GL_SHADING_LANGUAGE_VERSION           0x8B8C
#define GL_NUM_SHADING_LANGUAGE_VERSIONS      0x82E9
#define GL_COMPILE_STATUS                     0x8B81
#define GL_LINK_STATUS                        0x8B82
#define GL_VALIDATE_STATUS                    0x8B83
#define GL_INFO_LOG_LENGTH                    0x8B84
#define GL_ATTACHED_SHADERS                   0x8B85
#define GL_ACTIVE_UNIFORMS                    0x8B86
#define GL_ACTIVE_UNIFORM_MAX_LENGTH          0x8B87
#define GL_SHADER_SOURCE_LENGTH               0x8B88
#define GL_ACTIVE_ATTRIBUTES                  0x8B89
#define GL_ACTIVE_ATTRIBUTE_MAX_LENGTH        0x8B8A
#define GL_SHADER_TYPE                        0x8B4F
#define GL_DELETE_STATUS                      0x8B80
#define GL_CURRENT_PROGRAM                    0x8B8D
#define GL_PROGRAM_OBJECT_ARB                 0x8B40
#define GL_SHADER_OBJECT_ARB                  0x8B48
#define GL_OBJECT_TYPE_ARB                    0x8B4E
#define GL_MAX_VERTEX_ATTRIBS                 0x8869
#define GL_MAX_TEXTURE_IMAGE_UNITS            0x8872
#define GL_MAX_VERTEX_TEXTURE_IMAGE_UNITS     0x8B4C
#define GL_MAX_COMBINED_TEXTURE_IMAGE_UNITS   0x8B4D
#define GL_MAX_VERTEX_UNIFORM_COMPONENTS      0x8B4A
#define GL_MAX_UNIFORM_LOCATIONS              0x826E
#define GL_MAX_FRAGMENT_UNIFORM_COMPONENTS    0x8B49
#define GL_MAX_VARYING_FLOATS                 0x8B4B
#define GL_MIN_PROGRAM_TEXEL_OFFSET           0x8904
#define GL_MAX_PROGRAM_TEXEL_OFFSET           0x8905
#define GL_MIN_PROGRAM_TEXTURE_GATHER_OFFSET_ARB     0x8E5E
#define GL_MAX_PROGRAM_TEXTURE_GATHER_OFFSET_ARB     0x8E5F
#define GL_MIN_PROGRAM_TEXTURE_GATHER_OFFSET         0x8E5E
#define GL_MAX_PROGRAM_TEXTURE_GATHER_OFFSET         0x8E5F
#define GL_MAX_PROGRAM_TEXTURE_GATHER_COMPONENTS_ARB 0x8F9F
#define GL_MAX_DRAW_BUFFERS                   0x8824
#define GL_MAX_TEXTURE_COORDS                 0x8871
#define GL_VERTEX_PROGRAM_POINT_SIZE          0x8642
#define GL_VERTEX_PROGRAM_TWO_SIDE            0x8643
// GL_ARB_vertex_program / GL_ARB_fragment_program
#ifndef GL_VERTEX_PROGRAM_ARB
#define GL_VERTEX_PROGRAM_ARB                  0x8620u
#endif
#ifndef GL_FRAGMENT_PROGRAM_ARB
#define GL_FRAGMENT_PROGRAM_ARB                0x8804u
#endif
#ifndef GL_PROGRAM_FORMAT_ASCII_ARB
#define GL_PROGRAM_FORMAT_ASCII_ARB            0x8875u
#endif
#ifndef GL_PROGRAM_LENGTH_ARB
#define GL_PROGRAM_LENGTH_ARB                  0x8627u
#endif
#ifndef GL_PROGRAM_FORMAT_ARB
#define GL_PROGRAM_FORMAT_ARB                  0x8876u
#endif
#ifndef GL_PROGRAM_BINDING_ARB
#define GL_PROGRAM_BINDING_ARB                 0x8677u
#endif
#ifndef GL_PROGRAM_INSTRUCTIONS_ARB
#define GL_PROGRAM_INSTRUCTIONS_ARB            0x88A0u
#endif
#ifndef GL_MAX_PROGRAM_INSTRUCTIONS_ARB
#define GL_MAX_PROGRAM_INSTRUCTIONS_ARB        0x88A1u
#endif
#ifndef GL_PROGRAM_NATIVE_INSTRUCTIONS_ARB
#define GL_PROGRAM_NATIVE_INSTRUCTIONS_ARB     0x88A2u
#endif
#ifndef GL_MAX_PROGRAM_NATIVE_INSTRUCTIONS_ARB
#define GL_MAX_PROGRAM_NATIVE_INSTRUCTIONS_ARB  0x88A3u
#endif
#ifndef GL_PROGRAM_TEMPORARIES_ARB
#define GL_PROGRAM_TEMPORARIES_ARB             0x88A4u
#endif
#ifndef GL_MAX_PROGRAM_TEMPORARIES_ARB
#define GL_MAX_PROGRAM_TEMPORARIES_ARB         0x88A5u
#endif
#ifndef GL_PROGRAM_NATIVE_TEMPORARIES_ARB
#define GL_PROGRAM_NATIVE_TEMPORARIES_ARB      0x88A6u
#endif
#ifndef GL_MAX_PROGRAM_NATIVE_TEMPORARIES_ARB
#define GL_MAX_PROGRAM_NATIVE_TEMPORARIES_ARB  0x88A7u
#endif
#ifndef GL_PROGRAM_PARAMETERS_ARB
#define GL_PROGRAM_PARAMETERS_ARB              0x88A8u
#endif
#ifndef GL_MAX_PROGRAM_PARAMETERS_ARB
#define GL_MAX_PROGRAM_PARAMETERS_ARB          0x88A9u
#endif
#ifndef GL_PROGRAM_NATIVE_PARAMETERS_ARB
#define GL_PROGRAM_NATIVE_PARAMETERS_ARB       0x88AAu
#endif
#ifndef GL_MAX_PROGRAM_NATIVE_PARAMETERS_ARB
#define GL_MAX_PROGRAM_NATIVE_PARAMETERS_ARB   0x88ABu
#endif
#ifndef GL_PROGRAM_ATTRIBS_ARB
#define GL_PROGRAM_ATTRIBS_ARB                 0x88ACu
#endif
#ifndef GL_MAX_PROGRAM_ATTRIBS_ARB
#define GL_MAX_PROGRAM_ATTRIBS_ARB             0x88ADu
#endif
#ifndef GL_PROGRAM_NATIVE_ATTRIBS_ARB
#define GL_PROGRAM_NATIVE_ATTRIBS_ARB          0x88AEu
#endif
#ifndef GL_MAX_PROGRAM_NATIVE_ATTRIBS_ARB
#define GL_MAX_PROGRAM_NATIVE_ATTRIBS_ARB      0x88AFu
#endif
#ifndef GL_PROGRAM_ADDRESS_REGISTERS_ARB
#define GL_PROGRAM_ADDRESS_REGISTERS_ARB       0x88B0u
#endif
#ifndef GL_MAX_PROGRAM_ADDRESS_REGISTERS_ARB
#define GL_MAX_PROGRAM_ADDRESS_REGISTERS_ARB   0x88B1u
#endif
#ifndef GL_PROGRAM_NATIVE_ADDRESS_REGISTERS_ARB
#define GL_PROGRAM_NATIVE_ADDRESS_REGISTERS_ARB  0x88B2u
#endif
#ifndef GL_MAX_PROGRAM_NATIVE_ADDRESS_REGISTERS_ARB
#define GL_MAX_PROGRAM_NATIVE_ADDRESS_REGISTERS_ARB  0x88B3u
#endif
#ifndef GL_MAX_PROGRAM_LOCAL_PARAMETERS_ARB
#define GL_MAX_PROGRAM_LOCAL_PARAMETERS_ARB    0x88B4u
#endif
#ifndef GL_MAX_PROGRAM_ENV_PARAMETERS_ARB
#define GL_MAX_PROGRAM_ENV_PARAMETERS_ARB      0x88B5u
#endif
#ifndef GL_PROGRAM_UNDER_NATIVE_LIMITS_ARB
#define GL_PROGRAM_UNDER_NATIVE_LIMITS_ARB     0x88B6u
#endif
#ifndef GL_PROGRAM_ALU_INSTRUCTIONS_ARB
#define GL_PROGRAM_ALU_INSTRUCTIONS_ARB        0x8805u
#endif
#ifndef GL_PROGRAM_TEX_INSTRUCTIONS_ARB
#define GL_PROGRAM_TEX_INSTRUCTIONS_ARB        0x8806u
#endif
#ifndef GL_PROGRAM_TEX_INDIRECTIONS_ARB
#define GL_PROGRAM_TEX_INDIRECTIONS_ARB        0x8807u
#endif
#ifndef GL_PROGRAM_NATIVE_ALU_INSTRUCTIONS_ARB
#define GL_PROGRAM_NATIVE_ALU_INSTRUCTIONS_ARB  0x8808u
#endif
#ifndef GL_PROGRAM_NATIVE_TEX_INSTRUCTIONS_ARB
#define GL_PROGRAM_NATIVE_TEX_INSTRUCTIONS_ARB  0x8809u
#endif
#ifndef GL_PROGRAM_NATIVE_TEX_INDIRECTIONS_ARB
#define GL_PROGRAM_NATIVE_TEX_INDIRECTIONS_ARB  0x880Au
#endif
#ifndef GL_MAX_PROGRAM_ALU_INSTRUCTIONS_ARB
#define GL_MAX_PROGRAM_ALU_INSTRUCTIONS_ARB    0x880Bu
#endif
#ifndef GL_MAX_PROGRAM_TEX_INSTRUCTIONS_ARB
#define GL_MAX_PROGRAM_TEX_INSTRUCTIONS_ARB    0x880Cu
#endif
#ifndef GL_MAX_PROGRAM_TEX_INDIRECTIONS_ARB
#define GL_MAX_PROGRAM_TEX_INDIRECTIONS_ARB    0x880Du
#endif
#ifndef GL_MAX_PROGRAM_NATIVE_ALU_INSTRUCTIONS_ARB
#define GL_MAX_PROGRAM_NATIVE_ALU_INSTRUCTIONS_ARB  0x880Eu
#endif
#ifndef GL_MAX_PROGRAM_NATIVE_TEX_INSTRUCTIONS_ARB
#define GL_MAX_PROGRAM_NATIVE_TEX_INSTRUCTIONS_ARB  0x880Fu
#endif
#ifndef GL_MAX_PROGRAM_NATIVE_TEX_INDIRECTIONS_ARB
#define GL_MAX_PROGRAM_NATIVE_TEX_INDIRECTIONS_ARB  0x8810u
#endif
#ifndef GL_PROGRAM_STRING_ARB
#define GL_PROGRAM_STRING_ARB                  0x8628u
#endif
#ifndef GL_PROGRAM_ERROR_POSITION_ARB
#define GL_PROGRAM_ERROR_POSITION_ARB          0x864Bu
#endif
#ifndef GL_PROGRAM_ERROR_STRING_ARB
#define GL_PROGRAM_ERROR_STRING_ARB            0x8874u
#endif
#ifndef GL_CURRENT_MATRIX_ARB
#define GL_CURRENT_MATRIX_ARB                  0x8641u
#endif
#ifndef GL_TRANSPOSE_CURRENT_MATRIX_ARB
#define GL_TRANSPOSE_CURRENT_MATRIX_ARB        0x88B7u
#endif
#ifndef GL_CURRENT_MATRIX_STACK_DEPTH_ARB
#define GL_CURRENT_MATRIX_STACK_DEPTH_ARB      0x8640u
#endif
#ifndef GL_MAX_PROGRAM_MATRICES_ARB
#define GL_MAX_PROGRAM_MATRICES_ARB            0x862Fu
#endif
#ifndef GL_MAX_PROGRAM_MATRIX_STACK_DEPTH_ARB
#define GL_MAX_PROGRAM_MATRIX_STACK_DEPTH_ARB  0x862Eu
#endif
#ifndef GL_MATRIX0_ARB
#define GL_MATRIX0_ARB                         0x88C0u
#endif
#define GL_VERTEX_ATTRIB_ARRAY_ENABLED        0x8622
#define GL_VERTEX_ATTRIB_ARRAY_SIZE           0x8623
#define GL_VERTEX_ATTRIB_ARRAY_STRIDE         0x8624
#define GL_VERTEX_ATTRIB_ARRAY_TYPE           0x8625
#define GL_CURRENT_VERTEX_ATTRIB              0x8626
#define GL_VERTEX_ATTRIB_ARRAY_NORMALIZED     0x886A
#define GL_VERTEX_ATTRIB_ARRAY_POINTER        0x8645
#define GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING 0x889F
#define GL_VERTEX_ATTRIB_ARRAY_DIVISOR 0x88FEu
#define GL_VERTEX_ATTRIB_ARRAY_INTEGER 0x88FDu
#define GL_VERTEX_ARRAY_BINDING 0x85B5u
#define GL_FLOAT_VEC2                         0x8B50
#define GL_FLOAT_VEC3                         0x8B51
#define GL_FLOAT_VEC4                         0x8B52
#define GL_INT_VEC2                           0x8B53
#define GL_INT_VEC3                           0x8B54
#define GL_INT_VEC4                           0x8B55
#define GL_BOOL                               0x8B56
#define GL_BOOL_VEC2                          0x8B57
#define GL_BOOL_VEC3                          0x8B58
#define GL_BOOL_VEC4                          0x8B59
#define GL_FLOAT_MAT2                         0x8B5A
#define GL_FLOAT_MAT3                         0x8B5B
#define GL_FLOAT_MAT4                         0x8B5C
#define GL_SAMPLER_1D                         0x8B5D
#define GL_SAMPLER_2D                         0x8B5E
#define GL_SAMPLER_3D                         0x8B5F
#define GL_SAMPLER_CUBE                       0x8B60
#define GL_SAMPLER_1D_SHADOW                  0x8B61
#define GL_SAMPLER_2D_SHADOW                  0x8B62
#define GL_SAMPLER_2D_RECT                    0x8B63
#define GL_SAMPLER_2D_RECT_SHADOW             0x8B64
#define GL_FLOAT_MAT2x3                       0x8B65
#define GL_FLOAT_MAT2x4                       0x8B66
#define GL_FLOAT_MAT3x2                       0x8B67
#define GL_FLOAT_MAT3x4                       0x8B68
#define GL_FLOAT_MAT4x2                       0x8B69
#define GL_FLOAT_MAT4x3                       0x8B6A
#endif
GLuint glCreateShader(GLenum type);
// GL_ARB_ES2_compatibility
#define GL_IMPLEMENTATION_COLOR_READ_TYPE   0x8B9Au
#define GL_IMPLEMENTATION_COLOR_READ_FORMAT 0x8B9Bu
#define GL_LOW_FLOAT                        0x8DF0u
#define GL_MEDIUM_FLOAT                     0x8DF1u
#define GL_HIGH_FLOAT                       0x8DF2u
#define GL_LOW_INT                          0x8DF3u
#define GL_MEDIUM_INT                       0x8DF4u
#define GL_HIGH_INT                         0x8DF5u
#define GL_SHADER_BINARY_FORMATS            0x8DF8u
#define GL_NUM_SHADER_BINARY_FORMATS        0x8DF9u
#define GL_SHADER_COMPILER                  0x8DFAu
#define GL_MAX_VERTEX_UNIFORM_VECTORS       0x8DFBu
#define GL_MAX_VARYING_VECTORS              0x8DFCu
#define GL_MAX_FRAGMENT_UNIFORM_VECTORS     0x8DFDu
void   glReleaseShaderCompiler(void);
#define GL_SHADER_BINARY_FORMAT_SPIR_V      0x9551u
#define GL_SPIR_V_BINARY                    0x9552u
#define GL_SPIR_V_EXTENSIONS                0x9553u
#define GL_NUM_SPIR_V_EXTENSIONS            0x9554u
void   glSpecializeShader(GLuint shader, const GLchar* entry, GLuint count, const GLuint* index, const GLuint* value);
void   glShaderBinary(GLsizei count, const GLuint* shaders, GLenum binaryformat, const void* binary, GLsizei length);
void   glGetShaderPrecisionFormat(GLenum shadertype, GLenum precisiontype, GLint* range, GLint* precision);
void   glDepthRangef(GLfloat n, GLfloat f);
void   glClearDepthf(GLfloat d);
void   glShaderSource(GLuint shader, GLsizei count, const GLchar* const* strings, const GLint* lengths);
void   glCompileShader(GLuint shader);
void   glDeleteShader(GLuint shader);
GLboolean glIsShader(GLuint shader);
void   glGetShaderiv(GLuint shader, GLenum pname, GLint* params);
void   glGetShaderInfoLog(GLuint shader, GLsizei bufsize, GLsizei* length, GLchar* log);
void   glGetShaderSource(GLuint shader, GLsizei bufsize, GLsizei* length, GLchar* source);
GLuint glCreateProgram(void);
void   glAttachShader(GLuint program, GLuint shader);
void   glDetachShader(GLuint program, GLuint shader);
void   glLinkProgram(GLuint program);
void   glUseProgram(GLuint program);
void   glValidateProgram(GLuint program);
void   glDeleteProgram(GLuint program);
GLboolean glIsProgram(GLuint program);
void   glGetProgramiv(GLuint program, GLenum pname, GLint* params);
void   glGetProgramInfoLog(GLuint program, GLsizei bufsize, GLsizei* length, GLchar* log);
void   glGetAttachedShaders(GLuint program, GLsizei maxcount, GLsizei* count, GLuint* shaders);
// GL_ARB_shader_objects entry points without a GL 2.0 equivalent (GLhandleARB is GLuint)
void   glDeleteObjectARB(GLuint obj);
GLuint glGetHandleARB(GLenum pname);
void   glGetObjectParameterivARB(GLuint obj, GLenum pname, GLint* params);
void   glGetObjectParameterfvARB(GLuint obj, GLenum pname, GLfloat* params);
void   glGetInfoLogARB(GLuint obj, GLsizei maxlen, GLsizei* length, GLchar* log);
void   glBindAttribLocation(GLuint program, GLuint index, const GLchar* name);
GLint  glGetAttribLocation(GLuint program, const GLchar* name);
void   glGetActiveAttrib(GLuint program, GLuint index, GLsizei bufsize, GLsizei* length, GLint* size, GLenum* type,
                         GLchar* name);
GLint  glGetUniformLocation(GLuint program, const GLchar* name);
void   glGetActiveUniform(GLuint program, GLuint index, GLsizei bufsize, GLsizei* length, GLint* size, GLenum* type,
                          GLchar* name);
void   glGetUniformfv(GLuint program, GLint location, GLfloat* params);
void   glGetUniformiv(GLuint program, GLint location, GLint* params);
void   glUniform1f(GLint location, GLfloat v0);
void   glUniform2f(GLint location, GLfloat v0, GLfloat v1);
void   glUniform3f(GLint location, GLfloat v0, GLfloat v1, GLfloat v2);
void   glUniform4f(GLint location, GLfloat v0, GLfloat v1, GLfloat v2, GLfloat v3);
void   glUniform1i(GLint location, GLint v0);
void   glUniform2i(GLint location, GLint v0, GLint v1);
void   glUniform3i(GLint location, GLint v0, GLint v1, GLint v2);
void   glUniform4i(GLint location, GLint v0, GLint v1, GLint v2, GLint v3);
void   glUniform1fv(GLint location, GLsizei count, const GLfloat* value);
void   glUniform2fv(GLint location, GLsizei count, const GLfloat* value);
void   glUniform3fv(GLint location, GLsizei count, const GLfloat* value);
void   glUniform4fv(GLint location, GLsizei count, const GLfloat* value);
void   glUniform1iv(GLint location, GLsizei count, const GLint* value);
void   glUniform2iv(GLint location, GLsizei count, const GLint* value);
void   glUniform3iv(GLint location, GLsizei count, const GLint* value);
void   glUniform4iv(GLint location, GLsizei count, const GLint* value);
void   glUniform1ui(GLint location, GLuint x);
void   glUniform2ui(GLint location, GLuint x, GLuint y);
void   glUniform3ui(GLint location, GLuint x, GLuint y, GLuint z);
void   glUniform4ui(GLint location, GLuint x, GLuint y, GLuint z, GLuint w);
void   glUniform1uiv(GLint location, GLsizei count, const GLuint* value);
void   glUniform2uiv(GLint location, GLsizei count, const GLuint* value);
void   glUniform3uiv(GLint location, GLsizei count, const GLuint* value);
void   glUniform4uiv(GLint location, GLsizei count, const GLuint* value);
void   glGetUniformuiv(GLuint program, GLint location, GLuint* params);
void   glBindFragDataLocation(GLuint program, GLuint color, const GLchar* name);
GLint  glGetFragDataLocation(GLuint program, const GLchar* name);
void   glBindFragDataLocationIndexed(GLuint program, GLuint colorNumber, GLuint index, const GLchar* name);
GLint  glGetFragDataIndex(GLuint program, const GLchar* name);
void   glUniformMatrix2fv(GLint location, GLsizei count, GLboolean transpose, const GLfloat* value);
void   glUniformMatrix3fv(GLint location, GLsizei count, GLboolean transpose, const GLfloat* value);
void   glUniformMatrix4fv(GLint location, GLsizei count, GLboolean transpose, const GLfloat* value);
void   glUniformMatrix2x3fv(GLint location, GLsizei count, GLboolean transpose, const GLfloat* value);
void   glUniformMatrix3x2fv(GLint location, GLsizei count, GLboolean transpose, const GLfloat* value);
void   glUniformMatrix2x4fv(GLint location, GLsizei count, GLboolean transpose, const GLfloat* value);
void   glUniformMatrix4x2fv(GLint location, GLsizei count, GLboolean transpose, const GLfloat* value);
void   glUniformMatrix3x4fv(GLint location, GLsizei count, GLboolean transpose, const GLfloat* value);
void   glUniformMatrix4x3fv(GLint location, GLsizei count, GLboolean transpose, const GLfloat* value);
void   glVertexAttribPointer(GLuint index, GLint size, GLenum type, GLboolean normalized, GLsizei stride,
                             const GLvoid* pointer);
void   glEnableVertexAttribArray(GLuint index);
void   glDisableVertexAttribArray(GLuint index);
void   glVertexAttrib1f(GLuint index, GLfloat x);
void   glVertexAttrib2f(GLuint index, GLfloat x, GLfloat y);
void   glVertexAttrib3f(GLuint index, GLfloat x, GLfloat y, GLfloat z);
void   glVertexAttrib4f(GLuint index, GLfloat x, GLfloat y, GLfloat z, GLfloat w);
void   glVertexAttrib1fv(GLuint index, const GLfloat* v);
void   glVertexAttrib2fv(GLuint index, const GLfloat* v);
void   glVertexAttrib3fv(GLuint index, const GLfloat* v);
void   glVertexAttrib4fv(GLuint index, const GLfloat* v);
void   glGetVertexAttribfv(GLuint index, GLenum pname, GLfloat* params);
void   glGetVertexAttribiv(GLuint index, GLenum pname, GLint* params);
void   glGetVertexAttribdv(GLuint index, GLenum pname, GLdouble* params);
void   glGetVertexAttribPointerv(GLuint index, GLenum pname, GLvoid** pointer);

// Framebuffer Objects (GL_EXT_framebuffer_object / GL 3.0)
#define GL_FRAMEBUFFER                        0x8D40
#define GL_FRAMEBUFFER_EXT                    0x8D40
#define GL_FRAMEBUFFER_BINDING                0x8CA6
#define GL_COLOR_ATTACHMENT0                  0x8CE0
#define GL_COLOR_ATTACHMENT0_EXT              0x8CE0
#define GL_FRAMEBUFFER_COMPLETE               0x8CD5
#define GL_FRAMEBUFFER_COMPLETE_EXT           0x8CD5
#define GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT  0x8CD6
// GL_ARB_framebuffer_object, GL_EXT_framebuffer_blit, GL_EXT_packed_depth_stencil
#define GL_INVALID_FRAMEBUFFER_OPERATION      0x0506
#define GL_FRAMEBUFFER_DEFAULT                0x8218
#define GL_FRAMEBUFFER_UNDEFINED              0x8219
#define GL_DEPTH_STENCIL_ATTACHMENT           0x821A
#define GL_DEPTH_STENCIL                      0x84F9
#define GL_UNSIGNED_INT_24_8                  0x84FA
#define GL_DEPTH24_STENCIL8                   0x88F0
#define GL_DEPTH_COMPONENT32F                 0x8CAC
#define GL_DEPTH32F_STENCIL8                  0x8CAD
// GL_ARB_texture_float, GL_ARB_color_buffer_float
#define GL_RGBA32F                            0x8814
#define GL_RGB32F                             0x8815
#define GL_ALPHA32F_ARB                       0x8816
#define GL_INTENSITY32F_ARB                   0x8817
#define GL_LUMINANCE32F_ARB                   0x8818
#define GL_LUMINANCE_ALPHA32F_ARB             0x8819
#define GL_RGBA16F                            0x881A
#define GL_R11F_G11F_B10F                     0x8C3A
#define GL_UNSIGNED_INT_10F_11F_11F_REV       0x8C3B
#define GL_RGBA_SIGNED_COMPONENTS_EXT         0x8C3C
#define GL_RGB9_E5                            0x8C3D
#define GL_UNSIGNED_INT_5_9_9_9_REV           0x8C3E
#define GL_TEXTURE_SHARED_SIZE                0x8C3F
#define GL_TEXTURE_SRGB_DECODE_EXT            0x8A48
#define GL_DECODE_EXT                         0x8A49
#define GL_SKIP_DECODE_EXT                    0x8A4A
#define GL_SAMPLER_BINDING                    0x8919
#define GL_TEXTURE_IMMUTABLE_FORMAT           0x912F
#define GL_ABGR_EXT                           0x8000
#define GL_TEXTURE_CUBE_MAP_SEAMLESS          0x884F
#define GL_SAMPLE_POSITION                    0x8E50
#define GL_SAMPLE_MASK                        0x8E51
#define GL_SAMPLE_MASK_VALUE                  0x8E52
#define GL_MAX_SAMPLE_MASK_WORDS              0x8E59
#define GL_TEXTURE_2D_MULTISAMPLE             0x9100
#define GL_PROXY_TEXTURE_2D_MULTISAMPLE       0x9101
#define GL_TEXTURE_2D_MULTISAMPLE_ARRAY       0x9102
// GL 3.2: fence sync objects
#define GL_MAX_SERVER_WAIT_TIMEOUT            0x9111
#define GL_OBJECT_TYPE                        0x9112
#define GL_SYNC_CONDITION                     0x9113
#define GL_SYNC_STATUS                        0x9114
#define GL_SYNC_FLAGS                         0x9115
#define GL_SYNC_FENCE                         0x9116
#define GL_SYNC_GPU_COMMANDS_COMPLETE         0x9117
#define GL_UNSIGNALED                         0x9118
#define GL_SIGNALED                           0x9119
#define GL_ALREADY_SIGNALED                   0x911A
#define GL_TIMEOUT_EXPIRED                    0x911B
#define GL_CONDITION_SATISFIED                0x911C
#define GL_WAIT_FAILED                        0x911D
#define GL_SYNC_FLUSH_COMMANDS_BIT            0x00000001
#define GL_TIMEOUT_IGNORED                    0xFFFFFFFFFFFFFFFFull
// GL 3.1: buffer textures and primitive restart
#define GL_TEXTURE_BUFFER                     0x8C2A
#define GL_TEXTURE_BUFFER_ARB                 GL_TEXTURE_BUFFER
#define GL_TEXTURE_BUFFER_BINDING             GL_TEXTURE_BUFFER
#define GL_MAX_TEXTURE_BUFFER_SIZE            0x8C2B
#define GL_MAX_TEXTURE_BUFFER_SIZE_ARB        GL_MAX_TEXTURE_BUFFER_SIZE
#define GL_TEXTURE_BINDING_BUFFER             0x8C2C
#define GL_TEXTURE_BINDING_BUFFER_ARB         GL_TEXTURE_BINDING_BUFFER
#define GL_TEXTURE_BUFFER_DATA_STORE_BINDING  0x8C2D
#define GL_TEXTURE_BUFFER_DATA_STORE_BINDING_ARB GL_TEXTURE_BUFFER_DATA_STORE_BINDING
#define GL_TEXTURE_BUFFER_FORMAT_ARB          0x8C2E
#define GL_TEXTURE_BUFFER_OFFSET              0x919D
#define GL_TEXTURE_BUFFER_SIZE                0x919E
#define GL_TEXTURE_BUFFER_OFFSET_ALIGNMENT    0x919F
#define GL_SAMPLER_BUFFER                     0x8DC2
#define GL_INT_SAMPLER_2D_RECT                0x8DCD
#define GL_INT_SAMPLER_BUFFER                 0x8DD0
#define GL_UNSIGNED_INT_SAMPLER_2D_RECT       0x8DD5
#define GL_UNSIGNED_INT_SAMPLER_BUFFER        0x8DD8
#define GL_PRIMITIVE_RESTART                  0x8F9D
#define GL_PRIMITIVE_RESTART_INDEX            0x8F9E
#define GL_PRIMITIVE_RESTART_NV               0x8558 // NV_primitive_restart: a client state
#define GL_PRIMITIVE_RESTART_INDEX_NV         0x8559
#define GL_PROXY_TEXTURE_2D_MULTISAMPLE_ARRAY 0x9103
#define GL_TEXTURE_BINDING_2D_MULTISAMPLE     0x9104
#define GL_TEXTURE_BINDING_2D_MULTISAMPLE_ARRAY 0x9105
#define GL_TEXTURE_SAMPLES                    0x9106
#define GL_TEXTURE_FIXED_SAMPLE_LOCATIONS     0x9107
#define GL_SAMPLER_2D_MULTISAMPLE             0x9108
#define GL_INT_SAMPLER_2D_MULTISAMPLE         0x9109
#define GL_UNSIGNED_INT_SAMPLER_2D_MULTISAMPLE 0x910A
#define GL_SAMPLER_2D_MULTISAMPLE_ARRAY       0x910B
#define GL_INT_SAMPLER_2D_MULTISAMPLE_ARRAY   0x910C
#define GL_UNSIGNED_INT_SAMPLER_2D_MULTISAMPLE_ARRAY 0x910D
#define GL_MAX_COLOR_TEXTURE_SAMPLES          0x910E
#define GL_UNIFORM_BUFFER                     0x8A11
#define GL_UNIFORM_BUFFER_BINDING             0x8A28
#define GL_UNIFORM_BUFFER_START               0x8A29
#define GL_UNIFORM_BUFFER_SIZE                0x8A2A
#define GL_MAX_VERTEX_UNIFORM_BLOCKS          0x8A2B
#define GL_MAX_GEOMETRY_UNIFORM_BLOCKS        0x8A2C
#define GL_MAX_FRAGMENT_UNIFORM_BLOCKS        0x8A2D
#define GL_MAX_COMBINED_UNIFORM_BLOCKS        0x8A2E
#define GL_MAX_UNIFORM_BUFFER_BINDINGS        0x8A2F
#define GL_MAX_UNIFORM_BLOCK_SIZE             0x8A30
#define GL_MAX_COMBINED_VERTEX_UNIFORM_COMPONENTS 0x8A31
#define GL_MAX_COMBINED_GEOMETRY_UNIFORM_COMPONENTS 0x8A32
#define GL_MAX_COMBINED_FRAGMENT_UNIFORM_COMPONENTS 0x8A33
#define GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT    0x8A34
#define GL_ACTIVE_UNIFORM_BLOCK_MAX_NAME_LENGTH 0x8A35
#define GL_ACTIVE_UNIFORM_BLOCKS              0x8A36
#define GL_UNIFORM_TYPE                       0x8A37
#define GL_UNIFORM_SIZE                       0x8A38
#define GL_UNIFORM_NAME_LENGTH                0x8A39
#define GL_UNIFORM_BLOCK_INDEX                0x8A3A
#define GL_UNIFORM_OFFSET                     0x8A3B
#define GL_UNIFORM_ARRAY_STRIDE               0x8A3C
#define GL_UNIFORM_MATRIX_STRIDE              0x8A3D
#define GL_UNIFORM_IS_ROW_MAJOR               0x8A3E
#define GL_UNIFORM_BLOCK_BINDING              0x8A3F
#define GL_UNIFORM_BLOCK_DATA_SIZE            0x8A40
#define GL_UNIFORM_BLOCK_NAME_LENGTH          0x8A41
#define GL_UNIFORM_BLOCK_ACTIVE_UNIFORMS      0x8A42
#define GL_UNIFORM_BLOCK_ACTIVE_UNIFORM_INDICES 0x8A43
#define GL_UNIFORM_BLOCK_REFERENCED_BY_VERTEX_SHADER 0x8A44
#define GL_UNIFORM_BLOCK_REFERENCED_BY_GEOMETRY_SHADER 0x8A45
#define GL_UNIFORM_BLOCK_REFERENCED_BY_FRAGMENT_SHADER 0x8A46
#define GL_INVALID_INDEX                      0xFFFFFFFFu
#define GL_MAX_DEPTH_TEXTURE_SAMPLES          0x910F
#define GL_MAX_INTEGER_SAMPLES                0x9110
#define GL_TEXTURE_SWIZZLE_R                  0x8E42
#define GL_TEXTURE_SWIZZLE_G                  0x8E43
#define GL_TEXTURE_SWIZZLE_B                  0x8E44
#define GL_TEXTURE_SWIZZLE_A                  0x8E45
#define GL_TEXTURE_SWIZZLE_RGBA               0x8E46
#define GL_RGB16F                             0x881B
#define GL_ALPHA16F_ARB                       0x881C
#define GL_INTENSITY16F_ARB                   0x881D
#define GL_LUMINANCE16F_ARB                   0x881E
#define GL_LUMINANCE_ALPHA16F_ARB             0x881F
#define GL_R16F                               0x822D
#define GL_R32F                               0x822E
#define GL_RG16F                              0x822F
#define GL_RG32F                              0x8230
#define GL_TEXTURE_RED_TYPE                   0x8C10
#define GL_TEXTURE_GREEN_TYPE                 0x8C11
#define GL_TEXTURE_BLUE_TYPE                  0x8C12
#define GL_TEXTURE_ALPHA_TYPE                 0x8C13
#define GL_TEXTURE_LUMINANCE_TYPE             0x8C14
#define GL_TEXTURE_INTENSITY_TYPE             0x8C15
#define GL_TEXTURE_DEPTH_TYPE                 0x8C16
#define GL_RGBA_FLOAT_MODE_ARB                0x8820
#define GL_CLAMP_VERTEX_COLOR                 0x891A
#define GL_CLAMP_FRAGMENT_COLOR               0x891B
#define GL_CLAMP_READ_COLOR                   0x891C
#define GL_FIXED_ONLY                         0x891D
#define GL_FLOAT_32_UNSIGNED_INT_24_8_REV     0x8DAD
#define GL_TEXTURE_STENCIL_SIZE               0x88F1
#define GL_DRAW_FRAMEBUFFER_BINDING           0x8CA6
#define GL_RENDERBUFFER_BINDING               0x8CA7
#define GL_READ_FRAMEBUFFER                   0x8CA8
#define GL_DRAW_FRAMEBUFFER                   0x8CA9
#define GL_READ_FRAMEBUFFER_BINDING           0x8CAA
#define GL_RENDERBUFFER_SAMPLES               0x8CAB

// GL_EXT_texture_integer and the integer formats of GL_ARB_texture_rg
#define GL_RGBA32UI                               0x8D70
#define GL_RGB32UI                                0x8D71
#define GL_ALPHA32UI_EXT                          0x8D72
#define GL_INTENSITY32UI_EXT                      0x8D73
#define GL_LUMINANCE32UI_EXT                      0x8D74
#define GL_LUMINANCE_ALPHA32UI_EXT                0x8D75
#define GL_RGBA16UI                               0x8D76
#define GL_RGB16UI                                0x8D77
#define GL_ALPHA16UI_EXT                          0x8D78
#define GL_INTENSITY16UI_EXT                      0x8D79
#define GL_LUMINANCE16UI_EXT                      0x8D7A
#define GL_LUMINANCE_ALPHA16UI_EXT                0x8D7B
#define GL_RGBA8UI                                0x8D7C
#define GL_RGB8UI                                 0x8D7D
#define GL_ALPHA8UI_EXT                           0x8D7E
#define GL_INTENSITY8UI_EXT                       0x8D7F
#define GL_LUMINANCE8UI_EXT                       0x8D80
#define GL_LUMINANCE_ALPHA8UI_EXT                 0x8D81
#define GL_RGBA32I                                0x8D82
#define GL_RGB32I                                 0x8D83
#define GL_ALPHA32I_EXT                           0x8D84
#define GL_INTENSITY32I_EXT                       0x8D85
#define GL_LUMINANCE32I_EXT                       0x8D86
#define GL_LUMINANCE_ALPHA32I_EXT                 0x8D87
#define GL_RGBA16I                                0x8D88
#define GL_RGB16I                                 0x8D89
#define GL_ALPHA16I_EXT                           0x8D8A
#define GL_INTENSITY16I_EXT                       0x8D8B
#define GL_LUMINANCE16I_EXT                       0x8D8C
#define GL_LUMINANCE_ALPHA16I_EXT                 0x8D8D
#define GL_RGBA8I                                 0x8D8E
#define GL_RGB8I                                  0x8D8F
#define GL_ALPHA8I_EXT                            0x8D90
#define GL_INTENSITY8I_EXT                        0x8D91
#define GL_LUMINANCE8I_EXT                        0x8D92
#define GL_LUMINANCE_ALPHA8I_EXT                  0x8D93
#define GL_R8I                                    0x8231
#define GL_R8UI                                   0x8232
#define GL_R16I                                   0x8233
#define GL_R16UI                                  0x8234
#define GL_R32I                                   0x8235
#define GL_R32UI                                  0x8236
#define GL_RG8I                                   0x8237
#define GL_RG8UI                                  0x8238
#define GL_RG16I                                  0x8239
#define GL_RG16UI                                 0x823A
#define GL_RG32I                                  0x823B
#define GL_RG32UI                                 0x823C
#define GL_RED_INTEGER                            0x8D94
#define GL_GREEN_INTEGER                          0x8D95
#define GL_BLUE_INTEGER                           0x8D96
#define GL_ALPHA_INTEGER                          0x8D97
#define GL_RGB_INTEGER                            0x8D98
#define GL_RGBA_INTEGER                           0x8D99
#define GL_BGR_INTEGER                            0x8D9A
#define GL_BGRA_INTEGER                           0x8D9B
#define GL_LUMINANCE_INTEGER_EXT                  0x8D9C
#define GL_LUMINANCE_ALPHA_INTEGER_EXT            0x8D9D
#define GL_RG_INTEGER                             0x8228
#define GL_RGBA_INTEGER_MODE_EXT                  0x8D9E
#define GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE 0x8CD0
#define GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME 0x8CD1
#define GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_LEVEL 0x8CD2
#define GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_CUBE_MAP_FACE 0x8CD3
#define GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_LAYER 0x8CD4
#define GL_FRAMEBUFFER_ATTACHMENT_COLOR_ENCODING 0x8210
#define GL_FRAMEBUFFER_ATTACHMENT_COMPONENT_TYPE 0x8211
#define GL_FRAMEBUFFER_ATTACHMENT_RED_SIZE    0x8212
#define GL_FRAMEBUFFER_ATTACHMENT_GREEN_SIZE  0x8213
#define GL_FRAMEBUFFER_ATTACHMENT_BLUE_SIZE   0x8214
#define GL_FRAMEBUFFER_ATTACHMENT_ALPHA_SIZE  0x8215
#define GL_FRAMEBUFFER_ATTACHMENT_DEPTH_SIZE  0x8216
#define GL_FRAMEBUFFER_ATTACHMENT_STENCIL_SIZE 0x8217
#define GL_FRAMEBUFFER_INCOMPLETE_MISSING_ATTACHMENT 0x8CD7
#define GL_FRAMEBUFFER_INCOMPLETE_DIMENSIONS_EXT 0x8CD9
#define GL_FRAMEBUFFER_INCOMPLETE_FORMATS_EXT 0x8CDA
#define GL_FRAMEBUFFER_INCOMPLETE_DRAW_BUFFER 0x8CDB
#define GL_FRAMEBUFFER_INCOMPLETE_READ_BUFFER 0x8CDC
#define GL_FRAMEBUFFER_UNSUPPORTED            0x8CDD
#define GL_MAX_COLOR_ATTACHMENTS              0x8CDF
#define GL_COLOR_ATTACHMENT1                  0x8CE1
#define GL_COLOR_ATTACHMENT2                  0x8CE2
#define GL_COLOR_ATTACHMENT3                  0x8CE3
#define GL_COLOR_ATTACHMENT4                  0x8CE4
#define GL_COLOR_ATTACHMENT5                  0x8CE5
#define GL_COLOR_ATTACHMENT6                  0x8CE6
#define GL_COLOR_ATTACHMENT7                  0x8CE7
#define GL_COLOR_ATTACHMENT8                  0x8CE8
#define GL_COLOR_ATTACHMENT9                  0x8CE9
#define GL_COLOR_ATTACHMENT10                 0x8CEA
#define GL_COLOR_ATTACHMENT11                 0x8CEB
#define GL_COLOR_ATTACHMENT12                 0x8CEC
#define GL_COLOR_ATTACHMENT13                 0x8CED
#define GL_COLOR_ATTACHMENT14                 0x8CEE
#define GL_COLOR_ATTACHMENT15                 0x8CEF
#define GL_DEPTH_ATTACHMENT                   0x8D00
#define GL_STENCIL_ATTACHMENT                 0x8D20
#define GL_RENDERBUFFER                       0x8D41
#define GL_RENDERBUFFER_WIDTH                 0x8D42
#define GL_RENDERBUFFER_HEIGHT                0x8D43
#define GL_RENDERBUFFER_INTERNAL_FORMAT       0x8D44
#define GL_STENCIL_INDEX1                     0x8D46
#define GL_STENCIL_INDEX4                     0x8D47
#define GL_STENCIL_INDEX8                     0x8D48
#define GL_STENCIL_INDEX16                    0x8D49
#define GL_RENDERBUFFER_RED_SIZE              0x8D50
#define GL_RENDERBUFFER_GREEN_SIZE            0x8D51
#define GL_RENDERBUFFER_BLUE_SIZE             0x8D52
#define GL_RENDERBUFFER_ALPHA_SIZE            0x8D53
#define GL_RENDERBUFFER_DEPTH_SIZE            0x8D54
#define GL_RENDERBUFFER_STENCIL_SIZE          0x8D55
#define GL_FRAMEBUFFER_INCOMPLETE_MULTISAMPLE 0x8D56
#define GL_MAX_SAMPLES                        0x8D57
#define GL_MAX_RENDERBUFFER_SIZE              0x84E8
#define GL_UNSIGNED_NORMALIZED                0x8C17
void   glGenFramebuffers(GLsizei n, GLuint* framebuffers);
void   glDeleteFramebuffers(GLsizei n, const GLuint* framebuffers);
void   glBindFramebuffer(GLenum target, GLuint framebuffer);
GLboolean glIsFramebuffer(GLuint framebuffer);
void   glFramebufferTexture1D(GLenum target, GLenum attachment, GLenum textarget, GLuint texture, GLint level);
void   glFramebufferTexture2D(GLenum target, GLenum attachment, GLenum textarget, GLuint texture, GLint level);
void   glFramebufferTexture3D(GLenum target, GLenum attachment, GLenum textarget, GLuint texture, GLint level,
                              GLint zoffset);
void   glFramebufferTextureLayer(GLenum target, GLenum attachment, GLuint texture, GLint level, GLint layer);
void   glFramebufferTexture(GLenum target, GLenum attachment, GLuint texture, GLint level);
void   glFramebufferRenderbuffer(GLenum target, GLenum attachment, GLenum rbtarget, GLuint renderbuffer);
void   glGetFramebufferAttachmentParameteriv(GLenum target, GLenum attachment, GLenum pname, GLint* params);
GLenum glCheckFramebufferStatus(GLenum target);
void   glBlitFramebuffer(GLint sx0, GLint sy0, GLint sx1, GLint sy1, GLint dx0, GLint dy0, GLint dx1, GLint dy1,
                         GLbitfield mask, GLenum filter);
void   glGenRenderbuffers(GLsizei n, GLuint* renderbuffers);
void   glDeleteRenderbuffers(GLsizei n, const GLuint* renderbuffers);
void   glBindRenderbuffer(GLenum target, GLuint renderbuffer);
GLboolean glIsRenderbuffer(GLuint renderbuffer);
void glGenSamplers(GLsizei count, GLuint* samplers);
void glDeleteSamplers(GLsizei count, const GLuint* samplers);
GLboolean glIsSampler(GLuint sampler);
void glBindSampler(GLuint unit, GLuint sampler);
void glSamplerParameteri(GLuint sampler, GLenum pname, GLint param);
void glSamplerParameterf(GLuint sampler, GLenum pname, GLfloat param);
void glSamplerParameteriv(GLuint sampler, GLenum pname, const GLint* params);
void glSamplerParameterfv(GLuint sampler, GLenum pname, const GLfloat* params);
void glSamplerParameterIiv(GLuint sampler, GLenum pname, const GLint* params);
void glSamplerParameterIuiv(GLuint sampler, GLenum pname, const GLuint* params);
void glGetSamplerParameteriv(GLuint sampler, GLenum pname, GLint* params);
void glGetSamplerParameterfv(GLuint sampler, GLenum pname, GLfloat* params);
void glGetSamplerParameterIiv(GLuint sampler, GLenum pname, GLint* params);
void glGetSamplerParameterIuiv(GLuint sampler, GLenum pname, GLuint* params);
void glClearColorIiEXT(GLint red, GLint green, GLint blue, GLint alpha);
void glClearColorIuiEXT(GLuint red, GLuint green, GLuint blue, GLuint alpha);
void glTexParameterIiv(GLenum target, GLenum pname, const GLint* params);
void glTexParameterIuiv(GLenum target, GLenum pname, const GLuint* params);
void glGetTexParameterIiv(GLenum target, GLenum pname, GLint* params);
void glGetTexParameterIuiv(GLenum target, GLenum pname, GLuint* params);
void glVertexAttribIPointer(GLuint index, GLint size, GLenum type, GLsizei stride, const GLvoid* pointer);
void glGetVertexAttribIiv(GLuint index, GLenum pname, GLint* params);
void glGetVertexAttribIuiv(GLuint index, GLenum pname, GLuint* params);
void glVertexAttribI1i(GLuint index, GLint x);
void glVertexAttribI2i(GLuint index, GLint x, GLint y);
void glVertexAttribI3i(GLuint index, GLint x, GLint y, GLint z);
void glVertexAttribI4i(GLuint index, GLint x, GLint y, GLint z, GLint w);
void glVertexAttribI1ui(GLuint index, GLuint x);
void glVertexAttribI2ui(GLuint index, GLuint x, GLuint y);
void glVertexAttribI3ui(GLuint index, GLuint x, GLuint y, GLuint z);
void glVertexAttribI4ui(GLuint index, GLuint x, GLuint y, GLuint z, GLuint w);
void glVertexAttribI1iv(GLuint index, const GLint* v);
void glVertexAttribI2iv(GLuint index, const GLint* v);
void glVertexAttribI3iv(GLuint index, const GLint* v);
void glVertexAttribI4iv(GLuint index, const GLint* v);
void glVertexAttribI1uiv(GLuint index, const GLuint* v);
void glVertexAttribI2uiv(GLuint index, const GLuint* v);
void glVertexAttribI3uiv(GLuint index, const GLuint* v);
void glVertexAttribI4uiv(GLuint index, const GLuint* v);
void glVertexAttribI4bv(GLuint index, const GLbyte* v);
void glVertexAttribI4sv(GLuint index, const GLshort* v);
void glVertexAttribI4ubv(GLuint index, const GLubyte* v);
void glVertexAttribI4usv(GLuint index, const GLushort* v);
void glClearBufferiv(GLenum buffer, GLint drawbuffer, const GLint* value);
void glClearBufferuiv(GLenum buffer, GLint drawbuffer, const GLuint* value);
void glClearBufferfv(GLenum buffer, GLint drawbuffer, const GLfloat* value);
void glClearBufferfi(GLenum buffer, GLint drawbuffer, GLfloat depth, GLint stencil);
void glTexStorage1D(GLenum target, GLsizei levels, GLenum internalformat, GLsizei width);
void glTexStorage2D(GLenum target, GLsizei levels, GLenum internalformat, GLsizei width, GLsizei height);
void glTexStorage3D(GLenum target, GLsizei levels, GLenum internalformat, GLsizei width, GLsizei height, GLsizei depth);
void glTexStorage2DMultisample(GLenum target, GLsizei samples, GLenum internalformat, GLsizei width, GLsizei height, GLboolean fixedsamplelocations);
void glTexStorage3DMultisample(GLenum target, GLsizei samples, GLenum internalformat, GLsizei width, GLsizei height, GLsizei depth, GLboolean fixedsamplelocations);
void glTexImage2DMultisample(GLenum target, GLsizei samples, GLenum internalformat, GLsizei width, GLsizei height, GLboolean fixedsamplelocations);
void glTexImage3DMultisample(GLenum target, GLsizei samples, GLenum internalformat, GLsizei width, GLsizei height, GLsizei depth, GLboolean fixedsamplelocations);
void glGetMultisamplefv(GLenum pname, GLuint index, GLfloat* val);
void glSampleMaski(GLuint maskNumber, GLbitfield mask);
void   glRenderbufferStorage(GLenum target, GLenum internalformat, GLsizei width, GLsizei height);
void   glRenderbufferStorageMultisample(GLenum target, GLsizei samples, GLenum internalformat, GLsizei width,
                                        GLsizei height);
void   glGetRenderbufferParameteriv(GLenum target, GLenum pname, GLint* params);
void   glGetTexImage(GLenum target, GLint level, GLenum format, GLenum type, GLvoid* pixels);

#ifndef GL_MAX_VIEWPORT_DIMS
#define GL_MAX_VIEWPORT_DIMS                  0x0D3Au
#endif
#ifndef GL_SCISSOR_BOX
#define GL_SCISSOR_BOX                        0x0C10u
#endif
#ifndef GL_DRAW_BUFFER
#define GL_DRAW_BUFFER                        0x0C01u
#endif
#ifndef GL_READ_BUFFER
#define GL_READ_BUFFER                        0x0C02u
#endif
#ifndef GL_COLOR_CLEAR_VALUE
#define GL_COLOR_CLEAR_VALUE                  0x0C22u
#endif
#ifndef GL_DEPTH_CLEAR_VALUE
#define GL_DEPTH_CLEAR_VALUE                  0x0B73u
#endif
#ifndef GL_DEPTH_RANGE
#define GL_DEPTH_RANGE                        0x0B70u
#endif
#ifndef GL_LINE_WIDTH_RANGE
#define GL_LINE_WIDTH_RANGE                   0x0B22u
#endif
#ifndef GL_ALIASED_LINE_WIDTH_RANGE
#define GL_ALIASED_LINE_WIDTH_RANGE           0x846Eu
#endif
#ifndef GL_POINT_SIZE_RANGE
#define GL_POINT_SIZE_RANGE                   0x0B12u
#endif
#ifndef GL_ALIASED_POINT_SIZE_RANGE
#define GL_ALIASED_POINT_SIZE_RANGE           0x846Du
#endif
#ifndef GL_MAX_CLIP_PLANES
#define GL_MAX_CLIP_PLANES                    0x0D32u
#endif
#ifndef GL_MAX_LIGHTS
#define GL_MAX_LIGHTS                         0x0D31u
#endif
#ifndef GL_MAX_MODELVIEW_STACK_DEPTH
#define GL_MAX_MODELVIEW_STACK_DEPTH          0x0D36u
#endif
#ifndef GL_MAX_PROJECTION_STACK_DEPTH
#define GL_MAX_PROJECTION_STACK_DEPTH         0x0D38u
#endif
#ifndef GL_MAX_TEXTURE_STACK_DEPTH
#define GL_MAX_TEXTURE_STACK_DEPTH            0x0D39u
#endif
#ifndef GL_MAX_ATTRIB_STACK_DEPTH
#define GL_MAX_ATTRIB_STACK_DEPTH             0x0D35u
#endif
#ifndef GL_ARRAY_BUFFER_BINDING
#define GL_ARRAY_BUFFER_BINDING               0x8894u
#endif
#ifndef GL_ELEMENT_ARRAY_BUFFER_BINDING
#define GL_ELEMENT_ARRAY_BUFFER_BINDING       0x8895u
#endif
#ifndef GL_TEXTURE_BINDING_2D
#define GL_TEXTURE_BINDING_2D                 0x8069u
#endif
#ifndef GL_MAJOR_VERSION
#define GL_MAJOR_VERSION                      0x821Bu
#endif
#ifndef GL_MINOR_VERSION
#define GL_MINOR_VERSION                      0x821Cu
#endif
#ifndef GL_RED
#define GL_RED                                0x1903u
#endif
#ifndef GL_GREEN
#define GL_GREEN                              0x1904u
#endif
#ifndef GL_BLUE
#define GL_BLUE                               0x1905u
#endif

void   glGetDoublev(GLenum pname, GLdouble* params);
void   glVertex2fv(const GLfloat* v);
void   glVertex4f(GLfloat x, GLfloat y, GLfloat z, GLfloat w);
void   glVertex4fv(const GLfloat* v);
void   glVertex2d(GLdouble x, GLdouble y);
void   glVertex3d(GLdouble x, GLdouble y, GLdouble z);
void   glVertex4d(GLdouble x, GLdouble y, GLdouble z, GLdouble w);
void   glColor3d(GLdouble r, GLdouble g, GLdouble b);
void   glColor4d(GLdouble r, GLdouble g, GLdouble b, GLdouble a);
void   glTexCoord1f(GLfloat s);
void   glTexCoord3f(GLfloat s, GLfloat t, GLfloat r);
void   glTexCoord4f(GLfloat s, GLfloat t, GLfloat r, GLfloat q);
void   glTexCoord4fv(const GLfloat* v);
void   glEdgeFlag(GLboolean flag);
void   glEdgeFlagv(const GLboolean* flag);
void   glLineStipple(GLint factor, GLushort pattern);
void   glRasterPos2f(GLfloat x, GLfloat y);
void   glRasterPos2i(GLint x, GLint y);
void   glRasterPos2fv(const GLfloat* v);
void   glRasterPos3f(GLfloat x, GLfloat y, GLfloat z);
void   glRasterPos3fv(const GLfloat* v);
void   glWindowPos2i(GLint x, GLint y);
void   glWindowPos2f(GLfloat x, GLfloat y);
void   glWindowPos3f(GLfloat x, GLfloat y, GLfloat z);
void   glLogicOp(GLenum opcode);
void   glClearAccum(GLfloat red, GLfloat green, GLfloat blue, GLfloat alpha);
void   glPixelTransferi(GLenum pname, GLint param);
void   glPixelTransferf(GLenum pname, GLfloat param);
void   glPixelMapfv(GLenum map, GLsizei mapsize, const GLfloat* values);
void   glPushClientAttrib(GLbitfield mask);
void   glPopClientAttrib(void);
void   glGetPointerv(GLenum pname, GLvoid** params);
void   glInterleavedArrays(GLenum format, GLsizei stride, const GLvoid* pointer);
void   glPixelMapuiv(GLenum map, GLsizei mapsize, const GLuint* values);
void   glPixelMapusv(GLenum map, GLsizei mapsize, const GLushort* values);
void   glGetPixelMapfv(GLenum map, GLfloat* values);
void   glGetPixelMapuiv(GLenum map, GLuint* values);
void   glGetPixelMapusv(GLenum map, GLushort* values);
void   glFeedbackBuffer(GLsizei size, GLenum type, GLfloat* buffer);
void   glEdgeFlagPointer(GLsizei stride, const GLvoid* pointer);
void   glIndexPointer(GLenum type, GLsizei stride, const GLvoid* pointer);
void   glPolygonStipple(const GLubyte* mask);
void   glGetPolygonStipple(GLubyte* mask);
void   glTexGeni(GLenum coord, GLenum pname, GLint param);
void   glTexGenf(GLenum coord, GLenum pname, GLfloat param);
void   glTexGenfv(GLenum coord, GLenum pname, const GLfloat* params);
void   glTexGend(GLenum coord, GLenum pname, GLdouble param);
void   glTexGeniv(GLenum coord, GLenum pname, const GLint* params);
void   glTexGendv(GLenum coord, GLenum pname, const GLdouble* params);
void   glGetTexGenfv(GLenum coord, GLenum pname, GLfloat* params);
void   glGetTexGeniv(GLenum coord, GLenum pname, GLint* params);
void   glGetTexGendv(GLenum coord, GLenum pname, GLdouble* params);
void   glTexImage1D(GLenum target, GLint level, GLint internalformat, GLsizei width,
                    GLint border, GLenum format, GLenum type, const GLvoid* pixels);
void   glTexSubImage1D(GLenum target, GLint level, GLint xoffset, GLsizei width, GLenum format, GLenum type,
                       const GLvoid* pixels);
void   glCopyTexImage1D(GLenum target, GLint level, GLenum internalformat, GLint x, GLint y, GLsizei width,
                        GLint border);
void   glCopyTexSubImage1D(GLenum target, GLint level, GLint xoffset, GLint x, GLint y, GLsizei width);
void   glTexImage3D(GLenum target, GLint level, GLint internalformat, GLsizei width, GLsizei height, GLsizei depth,
                    GLint border, GLenum format, GLenum type, const GLvoid* pixels);
void   glTexSubImage3D(GLenum target, GLint level, GLint xoffset, GLint yoffset, GLint zoffset, GLsizei width,
                       GLsizei height, GLsizei depth, GLenum format, GLenum type, const GLvoid* pixels);
void   glCopyTexSubImage3D(GLenum target, GLint level, GLint xoffset, GLint yoffset, GLint zoffset, GLint x, GLint y,
                           GLsizei width, GLsizei height);
void   glBitmap(GLsizei width, GLsizei height, GLfloat xorig, GLfloat yorig,
                GLfloat xmove, GLfloat ymove, const GLubyte* bitmap);
void   glDrawPixels(GLsizei width, GLsizei height, GLenum format, GLenum type, const GLvoid* pixels);
void   glCopyPixels(GLint x, GLint y, GLsizei width, GLsizei height, GLenum type);
void   glAccum(GLenum op, GLfloat value);
GLint  glRenderMode(GLenum mode);
// EXT_vertex_array
#define GL_VERTEX_ARRAY_COUNT_EXT        0x807Du
#define GL_NORMAL_ARRAY_COUNT_EXT        0x8080u
#define GL_COLOR_ARRAY_COUNT_EXT         0x8084u
#define GL_INDEX_ARRAY_COUNT_EXT         0x8087u
#define GL_TEXTURE_COORD_ARRAY_COUNT_EXT 0x808Bu
#define GL_EDGE_FLAG_ARRAY_COUNT_EXT     0x808Du
void   glArrayElementEXT(GLint i);
void   glLockArraysEXT(GLint first, GLsizei count);
void   glUnlockArraysEXT(void);
void   glDrawArraysEXT(GLenum mode, GLint first, GLsizei count);
void   glGetPointervEXT(GLenum pname, GLvoid** params);
void   glVertexPointerEXT(GLint size, GLenum type, GLsizei stride, GLsizei count, const GLvoid* ptr);
void   glNormalPointerEXT(GLenum type, GLsizei stride, GLsizei count, const GLvoid* ptr);
void   glColorPointerEXT(GLint size, GLenum type, GLsizei stride, GLsizei count, const GLvoid* ptr);
void   glIndexPointerEXT(GLenum type, GLsizei stride, GLsizei count, const GLvoid* ptr);
void   glTexCoordPointerEXT(GLint size, GLenum type, GLsizei stride, GLsizei count, const GLvoid* ptr);
void   glEdgeFlagPointerEXT(GLsizei stride, GLsizei count, const GLboolean* ptr);
void   glSelectBuffer(GLsizei size, GLuint* buffer);
void   glInitNames(void);
void   glPushName(GLuint name);
void   glPopName(void);
void   glLoadName(GLuint name);
void   glPassThrough(GLfloat token);
void   glMap1f(GLenum target, GLfloat u1, GLfloat u2, GLint stride, GLint order, const GLfloat* points);
void   glMap1d(GLenum target, GLdouble u1, GLdouble u2, GLint stride, GLint order, const GLdouble* points);
void   glMap2f(GLenum target, GLfloat u1, GLfloat u2, GLint ustride, GLint uorder, GLfloat v1, GLfloat v2,
               GLint vstride, GLint vorder, const GLfloat* points);
void   glMap2d(GLenum target, GLdouble u1, GLdouble u2, GLint ustride, GLint uorder, GLdouble v1, GLdouble v2,
               GLint vstride, GLint vorder, const GLdouble* points);
void   glGetMapfv(GLenum target, GLenum query, GLfloat* v);
void   glGetMapdv(GLenum target, GLenum query, GLdouble* v);
void   glGetMapiv(GLenum target, GLenum query, GLint* v);
void   glEvalCoord1f(GLfloat u);
void   glEvalCoord1d(GLdouble u);
void   glEvalCoord1fv(const GLfloat* u);
void   glEvalCoord1dv(const GLdouble* u);
void   glEvalCoord2f(GLfloat u, GLfloat v);
void   glEvalCoord2d(GLdouble u, GLdouble v);
void   glEvalCoord2fv(const GLfloat* u);
void   glEvalCoord2dv(const GLdouble* u);
void   glEvalPoint1(GLint i);
void   glEvalPoint2(GLint i, GLint j);
void   glMapGrid1f(GLint un, GLfloat u1, GLfloat u2);
void   glMapGrid1d(GLint un, GLdouble u1, GLdouble u2);
void   glMapGrid2f(GLint un, GLfloat u1, GLfloat u2, GLint vn, GLfloat v1, GLfloat v2);
void   glMapGrid2d(GLint un, GLdouble u1, GLdouble u2, GLint vn, GLdouble v1, GLdouble v2);
void   glEvalMesh1(GLenum mode, GLint i1, GLint i2);
void   glEvalMesh2(GLenum mode, GLint i1, GLint i2, GLint j1, GLint j2);
void   glPixelZoom(GLfloat xfactor, GLfloat yfactor);
void   glCopyTexImage2D(GLenum target, GLint level, GLenum internalformat,
                        GLint x, GLint y, GLsizei width, GLsizei height, GLint border);
void   glGetTexLevelParameteriv(GLenum target, GLint level, GLenum pname, GLint* params);
void   glGetTexLevelParameterfv(GLenum target, GLint level, GLenum pname, GLfloat* params);
void   glPixelStoref(GLenum pname, GLfloat param);
void   glGetQueryiv(GLenum target, GLenum pname, GLint* params);
void   glStencilFuncSeparate(GLenum face, GLenum func, GLint ref, GLuint mask);
void   glStencilOpSeparate(GLenum face, GLenum sfail, GLenum dpfail, GLenum dppass);
void   glStencilMaskSeparate(GLenum face, GLuint mask);

// Remaining GL 1.0 - 2.1 tokens (Khronos gl.xml)
#define GL_POINT_SIZE                           0x0B11u
#define GL_POINT_SIZE_GRANULARITY               0x0B13u
#define GL_LINE_SMOOTH                          0x0B20u
#define GL_LINE_WIDTH                           0x0B21u
#define GL_LINE_WIDTH_GRANULARITY               0x0B23u
#define GL_POLYGON_MODE                         0x0B40u
#define GL_POLYGON_SMOOTH                       0x0B41u
#define GL_CULL_FACE_MODE                       0x0B45u
#define GL_FRONT_FACE                           0x0B46u
#define GL_DEPTH_WRITEMASK                      0x0B72u
#define GL_DEPTH_FUNC                           0x0B74u
#define GL_STENCIL_CLEAR_VALUE                  0x0B91u
#define GL_STENCIL_FUNC                         0x0B92u
#define GL_STENCIL_VALUE_MASK                   0x0B93u
#define GL_STENCIL_FAIL                         0x0B94u
#define GL_STENCIL_PASS_DEPTH_FAIL              0x0B95u
#define GL_STENCIL_PASS_DEPTH_PASS              0x0B96u
#define GL_STENCIL_REF                          0x0B97u
#define GL_STENCIL_WRITEMASK                    0x0B98u
#define GL_BLEND_DST                            0x0BE0u
#define GL_BLEND_SRC                            0x0BE1u
#define GL_LOGIC_OP_MODE                        0x0BF0u
#define GL_COLOR_WRITEMASK                      0x0C23u
#define GL_STEREO                               0x0C33u
#define GL_LINE_SMOOTH_HINT                     0x0C52u
#define GL_POLYGON_SMOOTH_HINT                  0x0C53u
#define GL_UNPACK_SWAP_BYTES                    0x0CF0u
#define GL_UNPACK_LSB_FIRST                     0x0CF1u
#define GL_PACK_SWAP_BYTES                      0x0D00u
#define GL_PACK_LSB_FIRST                       0x0D01u
#define GL_TEXTURE_1D                           0x0DE0u
#define GL_TEXTURE_WIDTH                        0x1000u
#define GL_TEXTURE_HEIGHT                       0x1001u
#define GL_TEXTURE_BORDER_COLOR                 0x1004u
#define GL_CLEAR                                0x1500u
#define GL_AND                                  0x1501u
#define GL_AND_REVERSE                          0x1502u
#define GL_COPY                                 0x1503u
#define GL_AND_INVERTED                         0x1504u
#define GL_NOOP                                 0x1505u
#define GL_XOR                                  0x1506u
#define GL_OR                                   0x1507u
#define GL_NOR                                  0x1508u
#define GL_EQUIV                                0x1509u
#define GL_OR_REVERSE                           0x150Bu
#define GL_COPY_INVERTED                        0x150Cu
#define GL_OR_INVERTED                          0x150Du
#define GL_NAND                                 0x150Eu
#define GL_SET                                  0x150Fu
#define GL_COLOR                                0x1800u
#define GL_DEPTH                                0x1801u
#define GL_STENCIL                              0x1802u
#define GL_STENCIL_INDEX                        0x1901u
#define GL_DEPTH_COMPONENT                      0x1902u
#define GL_POLYGON_STIPPLE_BIT                  0x00000010u
#define GL_PIXEL_MODE_BIT                       0x00000020u
#define GL_TRANSFORM_BIT                        0x00001000u
#define GL_HINT_BIT                             0x00008000u
#define GL_EVAL_BIT                             0x00010000u
#define GL_LIST_BIT                             0x00020000u
#define GL_ACCUM                                0x0100u
#define GL_LOAD                                 0x0101u
#define GL_RETURN                               0x0102u
#define GL_MULT                                 0x0103u
#define GL_AUX0                                 0x0409u
#define GL_AUX1                                 0x040Au
#define GL_AUX2                                 0x040Bu
#define GL_AUX3                                 0x040Cu
#define GL_2D                                   0x0600u
#define GL_3D                                   0x0601u
#define GL_3D_COLOR                             0x0602u
#define GL_3D_COLOR_TEXTURE                     0x0603u
#define GL_4D_COLOR_TEXTURE                     0x0604u
#define GL_PASS_THROUGH_TOKEN                   0x0700u
#define GL_POINT_TOKEN                          0x0701u
#define GL_LINE_TOKEN                           0x0702u
#define GL_POLYGON_TOKEN                        0x0703u
#define GL_BITMAP_TOKEN                         0x0704u
#define GL_DRAW_PIXEL_TOKEN                     0x0705u
#define GL_COPY_PIXEL_TOKEN                     0x0706u
#define GL_LINE_RESET_TOKEN                     0x0707u
#define GL_COEFF                                0x0A00u
#define GL_ORDER                                0x0A01u
#define GL_DOMAIN                               0x0A02u
#define GL_PIXEL_MAP_I_TO_I                     0x0C70u
#define GL_PIXEL_MAP_S_TO_S                     0x0C71u
#define GL_PIXEL_MAP_I_TO_R                     0x0C72u
#define GL_PIXEL_MAP_I_TO_G                     0x0C73u
#define GL_PIXEL_MAP_I_TO_B                     0x0C74u
#define GL_PIXEL_MAP_I_TO_A                     0x0C75u
#define GL_PIXEL_MAP_R_TO_R                     0x0C76u
#define GL_PIXEL_MAP_G_TO_G                     0x0C77u
#define GL_PIXEL_MAP_B_TO_B                     0x0C78u
#define GL_PIXEL_MAP_A_TO_A                     0x0C79u
#define GL_CURRENT_COLOR                        0x0B00u
#define GL_CURRENT_INDEX                        0x0B01u
#define GL_CURRENT_NORMAL                       0x0B02u
#define GL_CURRENT_TEXTURE_COORDS               0x0B03u
#define GL_CURRENT_RASTER_COLOR                 0x0B04u
#define GL_CURRENT_RASTER_INDEX                 0x0B05u
#define GL_CURRENT_RASTER_TEXTURE_COORDS        0x0B06u
#define GL_CURRENT_RASTER_POSITION              0x0B07u
#define GL_CURRENT_RASTER_POSITION_VALID        0x0B08u
#define GL_CURRENT_RASTER_DISTANCE              0x0B09u
#define GL_POINT_SMOOTH                         0x0B10u
#define GL_LINE_STIPPLE                         0x0B24u
#define GL_LINE_STIPPLE_PATTERN                 0x0B25u
#define GL_LINE_STIPPLE_REPEAT                  0x0B26u
#define GL_LIST_MODE                            0x0B30u
#define GL_MAX_LIST_NESTING                     0x0B31u
#define GL_LIST_BASE                            0x0B32u
#define GL_LIST_INDEX                           0x0B33u
#define GL_POLYGON_STIPPLE                      0x0B42u
#define GL_EDGE_FLAG                            0x0B43u
#define GL_LIGHT_MODEL_LOCAL_VIEWER             0x0B51u
#define GL_LIGHT_MODEL_TWO_SIDE                 0x0B52u
#define GL_SHADE_MODEL                          0x0B54u
#define GL_COLOR_MATERIAL_FACE                  0x0B55u
#define GL_COLOR_MATERIAL_PARAMETER             0x0B56u
#define GL_FOG_INDEX                            0x0B61u
#define GL_ACCUM_CLEAR_VALUE                    0x0B80u
#define GL_MATRIX_MODE                          0x0BA0u
#define GL_MODELVIEW_STACK_DEPTH                0x0BA3u
#define GL_PROJECTION_STACK_DEPTH               0x0BA4u
#define GL_TEXTURE_STACK_DEPTH                  0x0BA5u
#define GL_ATTRIB_STACK_DEPTH                   0x0BB0u
#define GL_ALPHA_TEST_FUNC                      0x0BC1u
#define GL_ALPHA_TEST_REF                       0x0BC2u
#define GL_LOGIC_OP                             0x0BF1u
#define GL_AUX_BUFFERS                          0x0C00u
#define GL_INDEX_CLEAR_VALUE                    0x0C20u
#define GL_INDEX_WRITEMASK                      0x0C21u
#define GL_INDEX_MODE                           0x0C30u
#define GL_RGBA_MODE                            0x0C31u
#define GL_RENDER_MODE                          0x0C40u
#define GL_POINT_SMOOTH_HINT                    0x0C51u
#define GL_TEXTURE_GEN_S                        0x0C60u
#define GL_TEXTURE_GEN_T                        0x0C61u
#define GL_TEXTURE_GEN_R                        0x0C62u
#define GL_TEXTURE_GEN_Q                        0x0C63u
#define GL_PIXEL_MAP_I_TO_I_SIZE                0x0CB0u
#define GL_PIXEL_MAP_S_TO_S_SIZE                0x0CB1u
#define GL_PIXEL_MAP_I_TO_R_SIZE                0x0CB2u
#define GL_PIXEL_MAP_I_TO_G_SIZE                0x0CB3u
#define GL_PIXEL_MAP_I_TO_B_SIZE                0x0CB4u
#define GL_PIXEL_MAP_I_TO_A_SIZE                0x0CB5u
#define GL_PIXEL_MAP_R_TO_R_SIZE                0x0CB6u
#define GL_PIXEL_MAP_G_TO_G_SIZE                0x0CB7u
#define GL_PIXEL_MAP_B_TO_B_SIZE                0x0CB8u
#define GL_PIXEL_MAP_A_TO_A_SIZE                0x0CB9u
#define GL_MAP_COLOR                            0x0D10u
#define GL_MAP_STENCIL                          0x0D11u
#define GL_INDEX_SHIFT                          0x0D12u
#define GL_INDEX_OFFSET                         0x0D13u
#define GL_RED_SCALE                            0x0D14u
#define GL_RED_BIAS                             0x0D15u
#define GL_ZOOM_X                               0x0D16u
#define GL_ZOOM_Y                               0x0D17u
#define GL_GREEN_SCALE                          0x0D18u
#define GL_GREEN_BIAS                           0x0D19u
#define GL_BLUE_SCALE                           0x0D1Au
#define GL_BLUE_BIAS                            0x0D1Bu
#define GL_ALPHA_BIAS                           0x0D1Du
#define GL_DEPTH_SCALE                          0x0D1Eu
#define GL_DEPTH_BIAS                           0x0D1Fu
#define GL_MAX_EVAL_ORDER                       0x0D30u
#define GL_MAX_PIXEL_MAP_TABLE                  0x0D34u
#define GL_MAX_NAME_STACK_DEPTH                 0x0D37u
#define GL_INDEX_BITS                           0x0D51u
#define GL_ACCUM_RED_BITS                       0x0D58u
#define GL_ACCUM_GREEN_BITS                     0x0D59u
#define GL_ACCUM_BLUE_BITS                      0x0D5Au
#define GL_ACCUM_ALPHA_BITS                     0x0D5Bu
#define GL_NAME_STACK_DEPTH                     0x0D70u
#define GL_AUTO_NORMAL                          0x0D80u
#define GL_MAP1_COLOR_4                         0x0D90u
#define GL_MAP1_INDEX                           0x0D91u
#define GL_MAP1_NORMAL                          0x0D92u
#define GL_MAP1_TEXTURE_COORD_1                 0x0D93u
#define GL_MAP1_TEXTURE_COORD_2                 0x0D94u
#define GL_MAP1_TEXTURE_COORD_3                 0x0D95u
#define GL_MAP1_TEXTURE_COORD_4                 0x0D96u
#define GL_MAP1_VERTEX_3                        0x0D97u
#define GL_MAP1_VERTEX_4                        0x0D98u
#define GL_MAP2_COLOR_4                         0x0DB0u
#define GL_MAP2_INDEX                           0x0DB1u
#define GL_MAP2_NORMAL                          0x0DB2u
#define GL_MAP2_TEXTURE_COORD_1                 0x0DB3u
#define GL_MAP2_TEXTURE_COORD_2                 0x0DB4u
#define GL_MAP2_TEXTURE_COORD_3                 0x0DB5u
#define GL_MAP2_TEXTURE_COORD_4                 0x0DB6u
#define GL_MAP2_VERTEX_3                        0x0DB7u
#define GL_MAP2_VERTEX_4                        0x0DB8u
#define GL_MAP1_GRID_DOMAIN                     0x0DD0u
#define GL_MAP1_GRID_SEGMENTS                   0x0DD1u
#define GL_MAP2_GRID_DOMAIN                     0x0DD2u
#define GL_MAP2_GRID_SEGMENTS                   0x0DD3u
#define GL_TEXTURE_COMPONENTS                   0x1003u
#define GL_TEXTURE_BORDER                       0x1005u
#define GL_SPOT_DIRECTION                       0x1204u
#define GL_SPOT_EXPONENT                        0x1205u
#define GL_SPOT_CUTOFF                          0x1206u
#define GL_CONSTANT_ATTENUATION                 0x1207u
#define GL_LINEAR_ATTENUATION                   0x1208u
#define GL_QUADRATIC_ATTENUATION                0x1209u
#define GL_COLOR_INDEXES                        0x1603u
#define GL_BITMAP                               0x1A00u
#define GL_RENDER                               0x1C00u
#define GL_FEEDBACK                             0x1C01u
#define GL_SELECT                               0x1C02u
#define GL_S                                    0x2000u
#define GL_T                                    0x2001u
#define GL_R                                    0x2002u
#define GL_Q                                    0x2003u
#define GL_EYE_LINEAR                           0x2400u
#define GL_OBJECT_LINEAR                        0x2401u
#define GL_SPHERE_MAP                           0x2402u
#define GL_TEXTURE_GEN_MODE                     0x2500u
#define GL_OBJECT_PLANE                         0x2501u
#define GL_EYE_PLANE                            0x2502u
#define GL_LIGHT4                               0x4004u
#define GL_LIGHT5                               0x4005u
#define GL_LIGHT6                               0x4006u
#define GL_LIGHT7                               0x4007u
#define GL_COLOR_LOGIC_OP                       0x0BF2u
#define GL_TEXTURE_BINDING_1D                   0x8068u
#define GL_TEXTURE_INTERNAL_FORMAT              0x1003u
#define GL_TEXTURE_RED_SIZE                     0x805Cu
#define GL_TEXTURE_GREEN_SIZE                   0x805Du
#define GL_TEXTURE_BLUE_SIZE                    0x805Eu
#define GL_TEXTURE_ALPHA_SIZE                   0x805Fu
#define GL_PROXY_TEXTURE_1D                     0x8063u
#define GL_PROXY_TEXTURE_2D                     0x8064u
#define GL_R3_G3_B2                             0x2A10u
#define GL_RGB10                                0x8052u
#define GL_RGB12                                0x8053u
#define GL_RGB16                                0x8054u
#define GL_RGB565                               0x8D62u
#define GL_RGB10_A2                             0x8059u
#define GL_RGB10_A2UI                           0x906Fu
#define GL_RGBA12                               0x805Au
#define GL_RGBA16                               0x805Bu
#define GL_CLIENT_PIXEL_STORE_BIT               0x00000001u
#define GL_CLIENT_VERTEX_ARRAY_BIT              0x00000002u
#define GL_CLIENT_ALL_ATTRIB_BITS               0xFFFFFFFFu
#define GL_VERTEX_ARRAY_POINTER                 0x808Eu
#define GL_NORMAL_ARRAY_POINTER                 0x808Fu
#define GL_COLOR_ARRAY_POINTER                  0x8090u
#define GL_INDEX_ARRAY_POINTER                  0x8091u
#define GL_TEXTURE_COORD_ARRAY_POINTER          0x8092u
#define GL_EDGE_FLAG_ARRAY_POINTER              0x8093u
#define GL_FEEDBACK_BUFFER_POINTER              0x0DF0u
#define GL_SELECTION_BUFFER_POINTER             0x0DF3u
#define GL_CLIENT_ATTRIB_STACK_DEPTH            0x0BB1u
#define GL_INDEX_LOGIC_OP                       0x0BF1u
#define GL_MAX_CLIENT_ATTRIB_STACK_DEPTH        0x0D3Bu
#define GL_FEEDBACK_BUFFER_SIZE                 0x0DF1u
#define GL_FEEDBACK_BUFFER_TYPE                 0x0DF2u
#define GL_SELECTION_BUFFER_SIZE                0x0DF4u
#define GL_INDEX_ARRAY                          0x8077u
#define GL_EDGE_FLAG_ARRAY                      0x8079u
#define GL_ARRAY_ELEMENT_LOCK_FIRST_EXT         0x81A8u
#define GL_ARRAY_ELEMENT_LOCK_COUNT_EXT         0x81A9u
#define GL_VERTEX_ARRAY_SIZE                    0x807Au
#define GL_VERTEX_ARRAY_TYPE                    0x807Bu
#define GL_VERTEX_ARRAY_STRIDE                  0x807Cu
#define GL_NORMAL_ARRAY_TYPE                    0x807Eu
#define GL_NORMAL_ARRAY_STRIDE                  0x807Fu
#define GL_COLOR_ARRAY_SIZE                     0x8081u
#define GL_COLOR_ARRAY_TYPE                     0x8082u
#define GL_COLOR_ARRAY_STRIDE                   0x8083u
#define GL_INDEX_ARRAY_TYPE                     0x8085u
#define GL_INDEX_ARRAY_STRIDE                   0x8086u
#define GL_TEXTURE_COORD_ARRAY_SIZE             0x8088u
#define GL_TEXTURE_COORD_ARRAY_TYPE             0x8089u
#define GL_TEXTURE_COORD_ARRAY_STRIDE           0x808Au
#define GL_EDGE_FLAG_ARRAY_STRIDE               0x808Cu
#define GL_TEXTURE_LUMINANCE_SIZE               0x8060u
#define GL_TEXTURE_INTENSITY_SIZE               0x8061u
#define GL_TEXTURE_RESIDENT                     0x8067u
#define GL_ALPHA12                              0x803Du
#define GL_ALPHA16                              0x803Eu
#define GL_LUMINANCE12                          0x8041u
#define GL_LUMINANCE16                          0x8042u
#define GL_LUMINANCE6_ALPHA2                    0x8044u
#define GL_LUMINANCE12_ALPHA4                   0x8046u
#define GL_LUMINANCE12_ALPHA12                  0x8047u
#define GL_LUMINANCE16_ALPHA16                  0x8048u
#define GL_INTENSITY12                          0x804Cu
#define GL_INTENSITY16                          0x804Du
#define GL_V2F                                  0x2A20u
#define GL_V3F                                  0x2A21u
#define GL_C4UB_V2F                             0x2A22u
#define GL_C4UB_V3F                             0x2A23u
#define GL_C3F_V3F                              0x2A24u
#define GL_N3F_V3F                              0x2A25u
#define GL_C4F_N3F_V3F                          0x2A26u
#define GL_T2F_V3F                              0x2A27u
#define GL_T4F_V4F                              0x2A28u
#define GL_T2F_C4UB_V3F                         0x2A29u
#define GL_T2F_C3F_V3F                          0x2A2Au
#define GL_T2F_N3F_V3F                          0x2A2Bu
#define GL_T2F_C4F_N3F_V3F                      0x2A2Cu
#define GL_T4F_C4F_N3F_V4F                      0x2A2Du
#define GL_UNSIGNED_BYTE_3_3_2                  0x8032u
#define GL_UNSIGNED_INT_10_10_10_2              0x8036u
#define GL_TEXTURE_BINDING_3D                   0x806Au
#define GL_PACK_SKIP_IMAGES                     0x806Bu
#define GL_PACK_IMAGE_HEIGHT                    0x806Cu
#define GL_UNPACK_SKIP_IMAGES                   0x806Du
#define GL_UNPACK_IMAGE_HEIGHT                  0x806Eu
#define GL_TEXTURE_3D                           0x806Fu
#define GL_PROXY_TEXTURE_3D                     0x8070u
#define GL_TEXTURE_1D_ARRAY                     0x8C18u
#define GL_PROXY_TEXTURE_1D_ARRAY               0x8C19u
#define GL_TEXTURE_2D_ARRAY                     0x8C1Au
#define GL_PROXY_TEXTURE_2D_ARRAY               0x8C1Bu
#define GL_TEXTURE_BINDING_1D_ARRAY             0x8C1Cu
#define GL_TEXTURE_BINDING_2D_ARRAY             0x8C1Du
// GL_ARB_texture_cube_map_array
#define GL_TEXTURE_CUBE_MAP_ARRAY               0x9009u
#define GL_TEXTURE_BINDING_CUBE_MAP_ARRAY       0x900Au
#define GL_PROXY_TEXTURE_CUBE_MAP_ARRAY         0x900Bu
#define GL_SAMPLER_CUBE_MAP_ARRAY               0x900Cu
#define GL_SAMPLER_CUBE_MAP_ARRAY_SHADOW        0x900Du
#define GL_INT_SAMPLER_CUBE_MAP_ARRAY           0x900Eu
#define GL_UNSIGNED_INT_SAMPLER_CUBE_MAP_ARRAY  0x900Fu
#define GL_MAX_ARRAY_TEXTURE_LAYERS             0x88FFu
#define GL_TEXTURE_DEPTH                        0x8071u
#define GL_TEXTURE_WRAP_R                       0x8072u
#define GL_MAX_3D_TEXTURE_SIZE                  0x8073u
#define GL_UNSIGNED_BYTE_2_3_3_REV              0x8362u
#define GL_UNSIGNED_SHORT_5_6_5_REV             0x8364u
#define GL_UNSIGNED_SHORT_4_4_4_4_REV           0x8365u
#define GL_UNSIGNED_SHORT_1_5_5_5_REV           0x8366u
#define GL_UNSIGNED_INT_2_10_10_10_REV          0x8368u
#define GL_SMOOTH_POINT_SIZE_RANGE              0x0B12u
#define GL_SMOOTH_POINT_SIZE_GRANULARITY        0x0B13u
#define GL_SMOOTH_LINE_WIDTH_RANGE              0x0B22u
#define GL_SMOOTH_LINE_WIDTH_GRANULARITY        0x0B23u
#define GL_TEXTURE4                             0x84C4u
#define GL_TEXTURE5                             0x84C5u
#define GL_TEXTURE6                             0x84C6u
#define GL_TEXTURE7                             0x84C7u
#define GL_TEXTURE8                             0x84C8u
#define GL_TEXTURE9                             0x84C9u
#define GL_TEXTURE10                            0x84CAu
#define GL_TEXTURE11                            0x84CBu
#define GL_TEXTURE12                            0x84CCu
#define GL_TEXTURE13                            0x84CDu
#define GL_TEXTURE14                            0x84CEu
#define GL_TEXTURE15                            0x84CFu
#define GL_TEXTURE16                            0x84D0u
#define GL_TEXTURE17                            0x84D1u
#define GL_TEXTURE18                            0x84D2u
#define GL_TEXTURE19                            0x84D3u
#define GL_TEXTURE20                            0x84D4u
#define GL_TEXTURE21                            0x84D5u
#define GL_TEXTURE22                            0x84D6u
#define GL_TEXTURE23                            0x84D7u
#define GL_TEXTURE24                            0x84D8u
#define GL_TEXTURE25                            0x84D9u
#define GL_TEXTURE26                            0x84DAu
#define GL_TEXTURE27                            0x84DBu
#define GL_TEXTURE28                            0x84DCu
#define GL_TEXTURE29                            0x84DDu
#define GL_TEXTURE30                            0x84DEu
#define GL_TEXTURE31                            0x84DFu
#define GL_SAMPLE_ALPHA_TO_ONE                  0x809Fu
#define GL_SAMPLE_COVERAGE                      0x80A0u
#define GL_SAMPLE_BUFFERS                       0x80A8u
#define GL_SAMPLES                              0x80A9u
#define GL_SAMPLE_COVERAGE_VALUE                0x80AAu
#define GL_SAMPLE_COVERAGE_INVERT               0x80ABu
#define GL_TEXTURE_CUBE_MAP                     0x8513u
#define GL_TEXTURE_BINDING_CUBE_MAP             0x8514u
#define GL_TEXTURE_CUBE_MAP_POSITIVE_X          0x8515u
#define GL_TEXTURE_CUBE_MAP_NEGATIVE_X          0x8516u
#define GL_TEXTURE_CUBE_MAP_POSITIVE_Y          0x8517u
#define GL_TEXTURE_CUBE_MAP_NEGATIVE_Y          0x8518u
#define GL_TEXTURE_CUBE_MAP_POSITIVE_Z          0x8519u
#define GL_TEXTURE_CUBE_MAP_NEGATIVE_Z          0x851Au
#define GL_PROXY_TEXTURE_CUBE_MAP               0x851Bu
#define GL_MAX_CUBE_MAP_TEXTURE_SIZE            0x851Cu
// ARB_texture_rectangle
#define GL_TEXTURE_RECTANGLE                    0x84F5u
#define GL_TEXTURE_BINDING_RECTANGLE            0x84F6u
#define GL_PROXY_TEXTURE_RECTANGLE              0x84F7u
#define GL_MAX_RECTANGLE_TEXTURE_SIZE           0x84F8u
#define GL_TEXTURE_RECTANGLE_ARB                GL_TEXTURE_RECTANGLE
#define GL_TEXTURE_BINDING_RECTANGLE_ARB        GL_TEXTURE_BINDING_RECTANGLE
#define GL_PROXY_TEXTURE_RECTANGLE_ARB          GL_PROXY_TEXTURE_RECTANGLE
#define GL_MAX_RECTANGLE_TEXTURE_SIZE_ARB       GL_MAX_RECTANGLE_TEXTURE_SIZE
#define GL_COMPRESSED_RGB                       0x84EDu
#define GL_COMPRESSED_RGBA                      0x84EEu
#define GL_TEXTURE_COMPRESSION_HINT             0x84EFu
#define GL_TEXTURE_COMPRESSED_IMAGE_SIZE        0x86A0u
#define GL_TEXTURE_COMPRESSED                   0x86A1u
#define GL_COMPRESSED_RGB_S3TC_DXT1_EXT         0x83F0u
#define GL_COMPRESSED_RGBA_S3TC_DXT1_EXT        0x83F1u
#define GL_COMPRESSED_RGBA_S3TC_DXT3_EXT        0x83F2u
#define GL_COMPRESSED_RGBA_S3TC_DXT5_EXT        0x83F3u
#define GL_COMPRESSED_SRGB_S3TC_DXT1_EXT        0x8C4Cu
#define GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT1_EXT  0x8C4Du
#define GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT3_EXT  0x8C4Eu
#define GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT5_EXT  0x8C4Fu
#define GL_CLAMP_TO_BORDER                      0x812Du
#define GL_TRANSPOSE_MODELVIEW_MATRIX           0x84E3u
#define GL_TRANSPOSE_PROJECTION_MATRIX          0x84E4u
#define GL_TRANSPOSE_TEXTURE_MATRIX             0x84E5u
#define GL_TRANSPOSE_COLOR_MATRIX               0x84E6u
#define GL_MULTISAMPLE_BIT                      0x20000000u
#define GL_NORMAL_MAP                           0x8511u
#define GL_REFLECTION_MAP                       0x8512u
#define GL_COMPRESSED_ALPHA                     0x84E9u
#define GL_COMPRESSED_LUMINANCE                 0x84EAu
#define GL_COMPRESSED_LUMINANCE_ALPHA           0x84EBu
#define GL_COMPRESSED_INTENSITY                 0x84ECu
#define GL_BLEND_DST_RGB                        0x80C8u
#define GL_BLEND_SRC_RGB                        0x80C9u
#define GL_BLEND_DST_ALPHA                      0x80CAu
#define GL_BLEND_SRC_ALPHA                      0x80CBu
#define GL_DEPTH_COMPONENT16                    0x81A5u
#define GL_DEPTH_COMPONENT24                    0x81A6u
#define GL_DEPTH_COMPONENT32                    0x81A7u
#define GL_MAX_TEXTURE_LOD_BIAS                 0x84FDu
#define GL_TEXTURE_LOD_BIAS                     0x8501u
#define GL_TEXTURE_DEPTH_SIZE                   0x884Au
#define GL_TEXTURE_COMPARE_MODE                 0x884Cu
#define GL_TEXTURE_COMPARE_FUNC                 0x884Du
#define GL_GENERATE_MIPMAP_HINT                 0x8192u
#define GL_FOG_COORDINATE_SOURCE                0x8450u
#define GL_FOG_COORDINATE                       0x8451u
#define GL_CURRENT_FOG_COORDINATE               0x8453u
#define GL_FOG_COORDINATE_ARRAY_TYPE            0x8454u
#define GL_FOG_COORDINATE_ARRAY_STRIDE          0x8455u
#define GL_FOG_COORDINATE_ARRAY_POINTER         0x8456u
#define GL_FOG_COORDINATE_ARRAY                 0x8457u
#define GL_CURRENT_SECONDARY_COLOR              0x8459u
#define GL_SECONDARY_COLOR_ARRAY_SIZE           0x845Au
#define GL_SECONDARY_COLOR_ARRAY_TYPE           0x845Bu
#define GL_SECONDARY_COLOR_ARRAY_STRIDE         0x845Cu
#define GL_SECONDARY_COLOR_ARRAY_POINTER        0x845Du
#define GL_TEXTURE_FILTER_CONTROL               0x8500u
#define GL_DEPTH_TEXTURE_MODE                   0x884Bu
#define GL_COMPARE_R_TO_TEXTURE                 0x884Eu
#define GL_BLEND_COLOR                          0x8005u
// GL_ARB_copy_buffer, GL_ARB_depth_clamp, GL_EXT_provoking_vertex
#define GL_COPY_READ_BUFFER                     0x8F36u
#define GL_COPY_WRITE_BUFFER                    0x8F37u
#define GL_COPY_READ_BUFFER_BINDING             0x8F36u
#define GL_COPY_WRITE_BUFFER_BINDING            0x8F37u
#define GL_DEPTH_CLAMP                          0x864Fu
// GL_ARB_framebuffer_sRGB, GL_EXT_framebuffer_sRGB
#define GL_FRAMEBUFFER_SRGB                     0x8DB9u
#define GL_FRAMEBUFFER_SRGB_CAPABLE_EXT         0x8DBAu
#define GL_QUADS_FOLLOW_PROVOKING_VERTEX_CONVENTION 0x8E4Cu
#define GL_FIRST_VERTEX_CONVENTION              0x8E4Du
#define GL_LAST_VERTEX_CONVENTION               0x8E4Eu
#define GL_CLIP_ORIGIN                          0x935Cu
#define GL_CLIP_DEPTH_MODE                      0x935Du
#define GL_NEGATIVE_ONE_TO_ONE                  0x935Eu
#define GL_ZERO_TO_ONE                          0x935Fu
#define GL_PROVOKING_VERTEX                     0x8E4Fu
#define GL_BLEND_EQUATION                       0x8009u
#define GL_QUERY_COUNTER_BITS                   0x8864u
#define GL_CURRENT_QUERY                        0x8865u
#define GL_BUFFER_ACCESS                        0x88BBu
#define GL_BUFFER_MAPPED                        0x88BCu
#define GL_BUFFER_MAP_POINTER                   0x88BDu
#define GL_MAP_READ_BIT                         0x0001u
#define GL_MAP_WRITE_BIT                        0x0002u
#define GL_MAP_INVALIDATE_RANGE_BIT             0x0004u
#define GL_MAP_INVALIDATE_BUFFER_BIT            0x0008u
#define GL_MAP_FLUSH_EXPLICIT_BIT               0x0010u
#define GL_MAP_UNSYNCHRONIZED_BIT               0x0020u
#define GL_BUFFER_ACCESS_FLAGS                  0x911Fu
#define GL_BUFFER_MAP_LENGTH                    0x9120u
#define GL_BUFFER_MAP_OFFSET                    0x9121u
#define GL_STREAM_READ                          0x88E1u
#define GL_STREAM_COPY                          0x88E2u
#define GL_STATIC_READ                          0x88E5u
#define GL_STATIC_COPY                          0x88E6u
#define GL_DYNAMIC_READ                         0x88E9u
#define GL_DYNAMIC_COPY                         0x88EAu
#define GL_VERTEX_ARRAY_BUFFER_BINDING          0x8896u
#define GL_NORMAL_ARRAY_BUFFER_BINDING          0x8897u
#define GL_COLOR_ARRAY_BUFFER_BINDING           0x8898u
#define GL_INDEX_ARRAY_BUFFER_BINDING           0x8899u
#define GL_TEXTURE_COORD_ARRAY_BUFFER_BINDING   0x889Au
#define GL_EDGE_FLAG_ARRAY_BUFFER_BINDING       0x889Bu
#define GL_SECONDARY_COLOR_ARRAY_BUFFER_BINDING 0x889Cu
#define GL_FOG_COORDINATE_ARRAY_BUFFER_BINDING  0x889Du
#define GL_WEIGHT_ARRAY_BUFFER_BINDING          0x889Eu
#define GL_CURRENT_FOG_COORD                    0x8453u
#define GL_FOG_COORD_ARRAY_TYPE                 0x8454u
#define GL_FOG_COORD_ARRAY_STRIDE               0x8455u
#define GL_FOG_COORD_ARRAY_POINTER              0x8456u
#define GL_FOG_COORD_ARRAY_BUFFER_BINDING       0x889Du
#define GL_BLEND_EQUATION_RGB                   0x8009u
#define GL_STENCIL_BACK_FUNC                    0x8800u
#define GL_STENCIL_BACK_FAIL                    0x8801u
#define GL_STENCIL_BACK_PASS_DEPTH_FAIL         0x8802u
#define GL_STENCIL_BACK_PASS_DEPTH_PASS         0x8803u
#define GL_DRAW_BUFFER0                         0x8825u
#define GL_DRAW_BUFFER1                         0x8826u
#define GL_DRAW_BUFFER2                         0x8827u
#define GL_DRAW_BUFFER3                         0x8828u
#define GL_DRAW_BUFFER4                         0x8829u
#define GL_DRAW_BUFFER5                         0x882Au
#define GL_DRAW_BUFFER6                         0x882Bu
#define GL_DRAW_BUFFER7                         0x882Cu
#define GL_DRAW_BUFFER8                         0x882Du
#define GL_DRAW_BUFFER9                         0x882Eu
#define GL_DRAW_BUFFER10                        0x882Fu
#define GL_DRAW_BUFFER11                        0x8830u
#define GL_DRAW_BUFFER12                        0x8831u
#define GL_DRAW_BUFFER13                        0x8832u
#define GL_DRAW_BUFFER14                        0x8833u
#define GL_DRAW_BUFFER15                        0x8834u
#define GL_BLEND_EQUATION_ALPHA                 0x883Du
#define GL_FRAGMENT_SHADER_DERIVATIVE_HINT      0x8B8Bu
#define GL_POINT_SPRITE_COORD_ORIGIN            0x8CA0u
#define GL_LOWER_LEFT                           0x8CA1u
#define GL_UPPER_LEFT                           0x8CA2u
#define GL_STENCIL_BACK_REF                     0x8CA3u
#define GL_STENCIL_BACK_VALUE_MASK              0x8CA4u
#define GL_STENCIL_BACK_WRITEMASK               0x8CA5u
#define GL_POINT_SPRITE                         0x8861u
#define GL_COORD_REPLACE                        0x8862u
#define GL_PIXEL_PACK_BUFFER                    0x88EBu
#define GL_PIXEL_UNPACK_BUFFER                  0x88ECu
#define GL_PIXEL_PACK_BUFFER_BINDING            0x88EDu
#define GL_PIXEL_UNPACK_BUFFER_BINDING          0x88EFu
#define GL_SRGB                                 0x8C40u
#define GL_SRGB8                                0x8C41u
#define GL_SRGB_ALPHA                           0x8C42u
#define GL_SRGB8_ALPHA8                         0x8C43u
#define GL_COMPRESSED_SRGB                      0x8C48u
#define GL_COMPRESSED_SRGB_ALPHA                0x8C49u
// GL_ARB_texture_rg (no float or integer formats)
#define GL_COMPRESSED_RED                       0x8225u
#define GL_COMPRESSED_RG                        0x8226u
#define GL_COMPRESSED_RGBA_BPTC_UNORM           0x8E8Cu // GL_ARB_texture_compression_bptc
#define GL_COMPRESSED_SRGB_ALPHA_BPTC_UNORM     0x8E8Du
#define GL_COMPRESSED_RGB_BPTC_SIGNED_FLOAT     0x8E8Eu
#define GL_COMPRESSED_RGB_BPTC_UNSIGNED_FLOAT   0x8E8Fu
#define GL_COMPRESSED_R11_EAC                   0x9270u // GL_ARB_ES3_compatibility
#define GL_COMPRESSED_SIGNED_R11_EAC            0x9271u
#define GL_COMPRESSED_RG11_EAC                  0x9272u
#define GL_COMPRESSED_SIGNED_RG11_EAC           0x9273u
#define GL_COMPRESSED_RGB8_ETC2                 0x9274u
#define GL_COMPRESSED_SRGB8_ETC2                0x9275u
#define GL_COMPRESSED_RGB8_PUNCHTHROUGH_ALPHA1_ETC2 0x9276u
#define GL_COMPRESSED_SRGB8_PUNCHTHROUGH_ALPHA1_ETC2 0x9277u
#define GL_COMPRESSED_RGBA8_ETC2_EAC            0x9278u
#define GL_COMPRESSED_SRGB8_ALPHA8_ETC2_EAC     0x9279u
#define GL_COMPRESSED_RED_RGTC1                 0x8DBBu
#define GL_COMPRESSED_SIGNED_RED_RGTC1          0x8DBCu
#define GL_COMPRESSED_RG_RGTC2                  0x8DBDu
#define GL_COMPRESSED_SIGNED_RG_RGTC2           0x8DBEu
// Remaining names of GL 3.0
#define GL_COMPARE_REF_TO_TEXTURE               0x884Eu
#define GL_CLIP_DISTANCE0                       0x3000u
#define GL_CLIP_DISTANCE1                       0x3001u
#define GL_CLIP_DISTANCE2                       0x3002u
#define GL_CLIP_DISTANCE3                       0x3003u
#define GL_CLIP_DISTANCE4                       0x3004u
#define GL_CLIP_DISTANCE5                       0x3005u
#define GL_CLIP_DISTANCE6                       0x3006u
#define GL_CLIP_DISTANCE7                       0x3007u
#define GL_MAX_CLIP_DISTANCES                   0x0D32u
#define GL_NUM_EXTENSIONS                       0x821Du
#define GL_CONTEXT_FLAGS                        0x821Eu
#define GL_CONTEXT_FLAG_FORWARD_COMPATIBLE_BIT  0x0001u
#define GL_MAX_VARYING_COMPONENTS               0x8B4Bu
#define GL_SAMPLER_1D_ARRAY                     0x8DC0u
#define GL_SAMPLER_2D_ARRAY                     0x8DC1u
#define GL_SAMPLER_1D_ARRAY_SHADOW              0x8DC3u
#define GL_SAMPLER_2D_ARRAY_SHADOW              0x8DC4u
#define GL_SAMPLER_CUBE_SHADOW                  0x8DC5u
#define GL_UNSIGNED_INT_VEC2                    0x8DC6u
#define GL_UNSIGNED_INT_VEC3                    0x8DC7u
#define GL_UNSIGNED_INT_VEC4                    0x8DC8u
#define GL_INT_SAMPLER_1D                       0x8DC9u
#define GL_INT_SAMPLER_2D                       0x8DCAu
#define GL_INT_SAMPLER_3D                       0x8DCBu
#define GL_INT_SAMPLER_CUBE                     0x8DCCu
#define GL_INT_SAMPLER_1D_ARRAY                 0x8DCEu
#define GL_INT_SAMPLER_2D_ARRAY                 0x8DCFu
#define GL_UNSIGNED_INT_SAMPLER_1D              0x8DD1u
#define GL_UNSIGNED_INT_SAMPLER_2D              0x8DD2u
#define GL_UNSIGNED_INT_SAMPLER_3D              0x8DD3u
#define GL_UNSIGNED_INT_SAMPLER_CUBE            0x8DD4u
#define GL_UNSIGNED_INT_SAMPLER_1D_ARRAY        0x8DD6u
#define GL_UNSIGNED_INT_SAMPLER_2D_ARRAY        0x8DD7u
#define GL_COLOR_ATTACHMENT16                   0x8CF0u
#define GL_COLOR_ATTACHMENT17                   0x8CF1u
#define GL_COLOR_ATTACHMENT18                   0x8CF2u
#define GL_COLOR_ATTACHMENT19                   0x8CF3u
#define GL_COLOR_ATTACHMENT20                   0x8CF4u
#define GL_COLOR_ATTACHMENT21                   0x8CF5u
#define GL_COLOR_ATTACHMENT22                   0x8CF6u
#define GL_COLOR_ATTACHMENT23                   0x8CF7u
#define GL_COLOR_ATTACHMENT24                   0x8CF8u
#define GL_COLOR_ATTACHMENT25                   0x8CF9u
#define GL_COLOR_ATTACHMENT26                   0x8CFAu
#define GL_COLOR_ATTACHMENT27                   0x8CFBu
#define GL_COLOR_ATTACHMENT28                   0x8CFCu
#define GL_COLOR_ATTACHMENT29                   0x8CFDu
#define GL_COLOR_ATTACHMENT30                   0x8CFEu
#define GL_COLOR_ATTACHMENT31                   0x8CFFu
#define GL_INDEX                                0x8222u
#define GL_RED_SNORM                            0x8F90u
#define GL_RG_SNORM                             0x8F91u
#define GL_RGB_SNORM                            0x8F92u
#define GL_RGBA_SNORM                           0x8F93u
#define GL_R8_SNORM                             0x8F94u
#define GL_RG8_SNORM                            0x8F95u
#define GL_RGB8_SNORM                           0x8F96u
#define GL_RGBA8_SNORM                          0x8F97u
#define GL_R16_SNORM                            0x8F98u
#define GL_RG16_SNORM                           0x8F99u
#define GL_RGB16_SNORM                          0x8F9Au
#define GL_RGBA16_SNORM                         0x8F9Bu
#define GL_ALPHA_SNORM                          0x9010u
#define GL_LUMINANCE_SNORM                      0x9011u
#define GL_LUMINANCE_ALPHA_SNORM                0x9012u
#define GL_INTENSITY_SNORM                      0x9013u
#define GL_ALPHA8_SNORM                         0x9014u
#define GL_LUMINANCE8_SNORM                     0x9015u
#define GL_LUMINANCE8_ALPHA8_SNORM              0x9016u
#define GL_INTENSITY8_SNORM                     0x9017u
#define GL_ALPHA16_SNORM                        0x9018u
#define GL_LUMINANCE16_SNORM                    0x9019u
#define GL_LUMINANCE16_ALPHA16_SNORM            0x901Au
#define GL_INTENSITY16_SNORM                    0x901Bu
#define GL_SIGNED_NORMALIZED                    0x8F9Cu
#define GL_RG                                   0x8227u
#define GL_R8                                   0x8229u
#define GL_R16                                  0x822Au
#define GL_RG8                                  0x822Bu
#define GL_RG16                                 0x822Cu
#define GL_CURRENT_RASTER_SECONDARY_COLOR       0x845Fu
#define GL_SLUMINANCE_ALPHA                     0x8C44u
#define GL_SLUMINANCE8_ALPHA8                   0x8C45u
#define GL_SLUMINANCE                           0x8C46u
#define GL_SLUMINANCE8                          0x8C47u
#define GL_COMPRESSED_SLUMINANCE                0x8C4Au
#define GL_COMPRESSED_SLUMINANCE_ALPHA          0x8C4Bu

// GL 1.0 - 2.1 entry points of the type variants, raster position and parameter calls
void glClearIndex(GLfloat c);
void glColor3b(GLbyte red, GLbyte green, GLbyte blue);
void glColor3bv(const GLbyte *v);
void glColor3dv(const GLdouble *v);
void glColor3i(GLint red, GLint green, GLint blue);
void glColor3iv(const GLint *v);
void glColor3s(GLshort red, GLshort green, GLshort blue);
void glColor3sv(const GLshort *v);
void glColor3ubv(const GLubyte *v);
void glColor3ui(GLuint red, GLuint green, GLuint blue);
void glColor3uiv(const GLuint *v);
void glColor3us(GLushort red, GLushort green, GLushort blue);
void glColor3usv(const GLushort *v);
void glColor4b(GLbyte red, GLbyte green, GLbyte blue, GLbyte alpha);
void glColor4bv(const GLbyte *v);
void glColor4dv(const GLdouble *v);
void glColor4i(GLint red, GLint green, GLint blue, GLint alpha);
void glColor4iv(const GLint *v);
void glColor4s(GLshort red, GLshort green, GLshort blue, GLshort alpha);
void glColor4sv(const GLshort *v);
void glColor4ui(GLuint red, GLuint green, GLuint blue, GLuint alpha);
void glColor4uiv(const GLuint *v);
void glColor4us(GLushort red, GLushort green, GLushort blue, GLushort alpha);
void glColor4usv(const GLushort *v);
void glFogCoordd(GLdouble coord);
void glFogCoorddv(const GLdouble *coord);
void glFogiv(GLenum pname, const GLint *params);
void glGetTexEnvfv(GLenum target, GLenum pname, GLfloat *params);
void glGetTexEnviv(GLenum target, GLenum pname, GLint *params);
void glGetTexParameteriv(GLenum target, GLenum pname, GLint *params);
void glIndexMask(GLuint mask);
void glIndexd(GLdouble c);
void glIndexdv(const GLdouble *c);
void glIndexf(GLfloat c);
void glIndexfv(const GLfloat *c);
void glIndexi(GLint c);
void glIndexiv(const GLint *c);
void glIndexs(GLshort c);
void glIndexsv(const GLshort *c);
void glIndexub(GLubyte c);
void glIndexubv(const GLubyte *c);
void glLightModelf(GLenum pname, GLfloat param);
void glLightModeliv(GLenum pname, const GLint *params);
void glLightf(GLenum light, GLenum pname, GLfloat param);
void glLighti(GLenum light, GLenum pname, GLint param);
void glLightiv(GLenum light, GLenum pname, const GLint *params);
void glLoadMatrixd(const GLdouble *m);
void glLoadTransposeMatrixd(const GLdouble *m);
void glMateriali(GLenum face, GLenum pname, GLint param);
void glMaterialiv(GLenum face, GLenum pname, const GLint *params);
void glMultMatrixd(const GLdouble *m);
void glMultTransposeMatrixd(const GLdouble *m);
void glMultiTexCoord1d(GLenum target, GLdouble s);
void glMultiTexCoord1dv(GLenum target, const GLdouble *v);
void glMultiTexCoord1f(GLenum target, GLfloat s);
void glMultiTexCoord1fv(GLenum target, const GLfloat *v);
void glMultiTexCoord1i(GLenum target, GLint s);
void glMultiTexCoord1iv(GLenum target, const GLint *v);
void glMultiTexCoord1s(GLenum target, GLshort s);
void glMultiTexCoord1sv(GLenum target, const GLshort *v);
void glMultiTexCoord2d(GLenum target, GLdouble s, GLdouble t);
void glMultiTexCoord2dv(GLenum target, const GLdouble *v);
void glMultiTexCoord2i(GLenum target, GLint s, GLint t);
void glMultiTexCoord2iv(GLenum target, const GLint *v);
void glMultiTexCoord2s(GLenum target, GLshort s, GLshort t);
void glMultiTexCoord2sv(GLenum target, const GLshort *v);
void glMultiTexCoord3d(GLenum target, GLdouble s, GLdouble t, GLdouble r);
void glMultiTexCoord3dv(GLenum target, const GLdouble *v);
void glMultiTexCoord3f(GLenum target, GLfloat s, GLfloat t, GLfloat r);
void glMultiTexCoord3fv(GLenum target, const GLfloat *v);
void glMultiTexCoord3i(GLenum target, GLint s, GLint t, GLint r);
void glMultiTexCoord3iv(GLenum target, const GLint *v);
void glMultiTexCoord3s(GLenum target, GLshort s, GLshort t, GLshort r);
void glMultiTexCoord3sv(GLenum target, const GLshort *v);
void glMultiTexCoord4d(GLenum target, GLdouble s, GLdouble t, GLdouble r, GLdouble q);
void glMultiTexCoord4dv(GLenum target, const GLdouble *v);
void glMultiTexCoord4f(GLenum target, GLfloat s, GLfloat t, GLfloat r, GLfloat q);
void glMultiTexCoord4fv(GLenum target, const GLfloat *v);
void glMultiTexCoord4i(GLenum target, GLint s, GLint t, GLint r, GLint q);
void glMultiTexCoord4iv(GLenum target, const GLint *v);
void glMultiTexCoord4s(GLenum target, GLshort s, GLshort t, GLshort r, GLshort q);
void glMultiTexCoord4sv(GLenum target, const GLshort *v);
void glNormal3b(GLbyte nx, GLbyte ny, GLbyte nz);
void glNormal3bv(const GLbyte *v);
void glNormal3d(GLdouble nx, GLdouble ny, GLdouble nz);
void glNormal3dv(const GLdouble *v);
void glNormal3i(GLint nx, GLint ny, GLint nz);
void glNormal3iv(const GLint *v);
void glNormal3s(GLshort nx, GLshort ny, GLshort nz);
void glNormal3sv(const GLshort *v);
void glPixelStoref(GLenum pname, GLfloat param);
void glPixelTransferf(GLenum pname, GLfloat param);
void glPixelTransferi(GLenum pname, GLint param);
void glPointParameteri(GLenum pname, GLint param);
void glPointParameteriv(GLenum pname, const GLint *params);
void glRasterPos2d(GLdouble x, GLdouble y);
void glRasterPos2dv(const GLdouble *v);
void glRasterPos2f(GLfloat x, GLfloat y);
void glRasterPos2fv(const GLfloat *v);
void glRasterPos2i(GLint x, GLint y);
void glRasterPos2iv(const GLint *v);
void glRasterPos2s(GLshort x, GLshort y);
void glRasterPos2sv(const GLshort *v);
void glRasterPos3d(GLdouble x, GLdouble y, GLdouble z);
void glRasterPos3dv(const GLdouble *v);
void glRasterPos3f(GLfloat x, GLfloat y, GLfloat z);
void glRasterPos3fv(const GLfloat *v);
void glRasterPos3i(GLint x, GLint y, GLint z);
void glRasterPos3iv(const GLint *v);
void glRasterPos3s(GLshort x, GLshort y, GLshort z);
void glRasterPos3sv(const GLshort *v);
void glRasterPos4d(GLdouble x, GLdouble y, GLdouble z, GLdouble w);
void glRasterPos4dv(const GLdouble *v);
void glRasterPos4f(GLfloat x, GLfloat y, GLfloat z, GLfloat w);
void glRasterPos4fv(const GLfloat *v);
void glRasterPos4i(GLint x, GLint y, GLint z, GLint w);
void glRasterPos4iv(const GLint *v);
void glRasterPos4s(GLshort x, GLshort y, GLshort z, GLshort w);
void glRasterPos4sv(const GLshort *v);
void glRectd(GLdouble x1, GLdouble y1, GLdouble x2, GLdouble y2);
void glRectdv(const GLdouble *v1, const GLdouble *v2);
void glRectfv(const GLfloat *v1, const GLfloat *v2);
void glRecti(GLint x1, GLint y1, GLint x2, GLint y2);
void glRectiv(const GLint *v1, const GLint *v2);
void glRects(GLshort x1, GLshort y1, GLshort x2, GLshort y2);
void glRectsv(const GLshort *v1, const GLshort *v2);
void glRotated(GLdouble angle, GLdouble x, GLdouble y, GLdouble z);
void glScaled(GLdouble x, GLdouble y, GLdouble z);
void glSecondaryColor3b(GLbyte red, GLbyte green, GLbyte blue);
void glSecondaryColor3bv(const GLbyte *v);
void glSecondaryColor3d(GLdouble red, GLdouble green, GLdouble blue);
void glSecondaryColor3dv(const GLdouble *v);
void glSecondaryColor3i(GLint red, GLint green, GLint blue);
void glSecondaryColor3iv(const GLint *v);
void glSecondaryColor3s(GLshort red, GLshort green, GLshort blue);
void glSecondaryColor3sv(const GLshort *v);
void glSecondaryColor3ub(GLubyte red, GLubyte green, GLubyte blue);
void glSecondaryColor3ubv(const GLubyte *v);
void glSecondaryColor3ui(GLuint red, GLuint green, GLuint blue);
void glSecondaryColor3uiv(const GLuint *v);
void glSecondaryColor3us(GLushort red, GLushort green, GLushort blue);
void glSecondaryColor3usv(const GLushort *v);
void glTexCoord1d(GLdouble s);
void glTexCoord1dv(const GLdouble *v);
void glTexCoord1fv(const GLfloat *v);
void glTexCoord1i(GLint s);
void glTexCoord1iv(const GLint *v);
void glTexCoord1s(GLshort s);
void glTexCoord1sv(const GLshort *v);
void glTexCoord2d(GLdouble s, GLdouble t);
void glTexCoord2dv(const GLdouble *v);
void glTexCoord2i(GLint s, GLint t);
void glTexCoord2iv(const GLint *v);
void glTexCoord2s(GLshort s, GLshort t);
void glTexCoord2sv(const GLshort *v);
void glTexCoord3d(GLdouble s, GLdouble t, GLdouble r);
void glTexCoord3dv(const GLdouble *v);
void glTexCoord3fv(const GLfloat *v);
void glTexCoord3i(GLint s, GLint t, GLint r);
void glTexCoord3iv(const GLint *v);
void glTexCoord3s(GLshort s, GLshort t, GLshort r);
void glTexCoord3sv(const GLshort *v);
void glTexCoord4d(GLdouble s, GLdouble t, GLdouble r, GLdouble q);
void glTexCoord4dv(const GLdouble *v);
void glTexCoord4fv(const GLfloat *v);
void glTexCoord4i(GLint s, GLint t, GLint r, GLint q);
void glTexCoord4iv(const GLint *v);
void glTexCoord4s(GLshort s, GLshort t, GLshort r, GLshort q);
void glTexCoord4sv(const GLshort *v);
void glTexEnviv(GLenum target, GLenum pname, const GLint *params);
void glTexParameterfv(GLenum target, GLenum pname, const GLfloat *params);
void glTexParameteriv(GLenum target, GLenum pname, const GLint *params);
void glTranslated(GLdouble x, GLdouble y, GLdouble z);
void glVertex2dv(const GLdouble *v);
void glVertex2iv(const GLint *v);
void glVertex2s(GLshort x, GLshort y);
void glVertex2sv(const GLshort *v);
void glVertex3dv(const GLdouble *v);
void glVertex3i(GLint x, GLint y, GLint z);
void glVertex3iv(const GLint *v);
void glVertex3s(GLshort x, GLshort y, GLshort z);
void glVertex3sv(const GLshort *v);
void glVertex4dv(const GLdouble *v);
void glVertex4i(GLint x, GLint y, GLint z, GLint w);
void glVertex4iv(const GLint *v);
void glVertex4s(GLshort x, GLshort y, GLshort z, GLshort w);
void glVertex4sv(const GLshort *v);
void glVertexAttrib1d(GLuint index, GLdouble x);
void glVertexAttrib1dv(GLuint index, const GLdouble *v);
void glVertexAttrib1s(GLuint index, GLshort x);
void glVertexAttrib1sv(GLuint index, const GLshort *v);
void glVertexAttrib2d(GLuint index, GLdouble x, GLdouble y);
void glVertexAttrib2dv(GLuint index, const GLdouble *v);
void glVertexAttrib2s(GLuint index, GLshort x, GLshort y);
void glVertexAttrib2sv(GLuint index, const GLshort *v);
void glVertexAttrib3d(GLuint index, GLdouble x, GLdouble y, GLdouble z);
void glVertexAttrib3dv(GLuint index, const GLdouble *v);
void glVertexAttrib3s(GLuint index, GLshort x, GLshort y, GLshort z);
void glVertexAttrib3sv(GLuint index, const GLshort *v);
void glVertexAttrib4Nbv(GLuint index, const GLbyte *v);
void glVertexAttrib4Niv(GLuint index, const GLint *v);
void glVertexAttrib4Nsv(GLuint index, const GLshort *v);
void glVertexAttrib4Nub(GLuint index, GLubyte x, GLubyte y, GLubyte z, GLubyte w);
void glVertexAttrib4Nubv(GLuint index, const GLubyte *v);
void glVertexAttrib4Nuiv(GLuint index, const GLuint *v);
void glVertexAttrib4Nusv(GLuint index, const GLushort *v);
void glVertexAttrib4bv(GLuint index, const GLbyte *v);
void glVertexAttrib4d(GLuint index, GLdouble x, GLdouble y, GLdouble z, GLdouble w);
void glVertexAttrib4dv(GLuint index, const GLdouble *v);
void glVertexAttrib4iv(GLuint index, const GLint *v);
void glVertexAttrib4s(GLuint index, GLshort x, GLshort y, GLshort z, GLshort w);
void glVertexAttrib4sv(GLuint index, const GLshort *v);
void glVertexAttrib4ubv(GLuint index, const GLubyte *v);
// GL_ARB_vertex_type_2_10_10_10_rev
#define GL_INT_2_10_10_10_REV                   0x8D9Fu
void glVertexAttribP1ui(GLuint index, GLenum type, GLboolean normalized, GLuint value);
void glVertexAttribP1uiv(GLuint index, GLenum type, GLboolean normalized, const GLuint* value);
void glVertexAttribP2ui(GLuint index, GLenum type, GLboolean normalized, GLuint value);
void glVertexAttribP2uiv(GLuint index, GLenum type, GLboolean normalized, const GLuint* value);
void glVertexAttribP3ui(GLuint index, GLenum type, GLboolean normalized, GLuint value);
void glVertexAttribP3uiv(GLuint index, GLenum type, GLboolean normalized, const GLuint* value);
void glVertexAttribP4ui(GLuint index, GLenum type, GLboolean normalized, GLuint value);
void glVertexAttribP4uiv(GLuint index, GLenum type, GLboolean normalized, const GLuint* value);
void glVertexP2ui(GLenum type, GLuint value);
void glVertexP2uiv(GLenum type, const GLuint* value);
void glVertexP3ui(GLenum type, GLuint value);
void glVertexP3uiv(GLenum type, const GLuint* value);
void glVertexP4ui(GLenum type, GLuint value);
void glVertexP4uiv(GLenum type, const GLuint* value);
void glTexCoordP1ui(GLenum type, GLuint coords);
void glTexCoordP1uiv(GLenum type, const GLuint* coords);
void glTexCoordP2ui(GLenum type, GLuint coords);
void glTexCoordP2uiv(GLenum type, const GLuint* coords);
void glTexCoordP3ui(GLenum type, GLuint coords);
void glTexCoordP3uiv(GLenum type, const GLuint* coords);
void glTexCoordP4ui(GLenum type, GLuint coords);
void glTexCoordP4uiv(GLenum type, const GLuint* coords);
void glMultiTexCoordP1ui(GLenum texture, GLenum type, GLuint coords);
void glMultiTexCoordP1uiv(GLenum texture, GLenum type, const GLuint* coords);
void glMultiTexCoordP2ui(GLenum texture, GLenum type, GLuint coords);
void glMultiTexCoordP2uiv(GLenum texture, GLenum type, const GLuint* coords);
void glMultiTexCoordP3ui(GLenum texture, GLenum type, GLuint coords);
void glMultiTexCoordP3uiv(GLenum texture, GLenum type, const GLuint* coords);
void glMultiTexCoordP4ui(GLenum texture, GLenum type, GLuint coords);
void glMultiTexCoordP4uiv(GLenum texture, GLenum type, const GLuint* coords);
void glColorP3ui(GLenum type, GLuint color);
void glColorP3uiv(GLenum type, const GLuint* color);
void glColorP4ui(GLenum type, GLuint color);
void glColorP4uiv(GLenum type, const GLuint* color);
void glNormalP3ui(GLenum type, GLuint coords);
void glNormalP3uiv(GLenum type, const GLuint* coords);
void glSecondaryColorP3ui(GLenum type, GLuint color);
void glSecondaryColorP3uiv(GLenum type, const GLuint* color);
void glVertexAttrib4uiv(GLuint index, const GLuint *v);
void glVertexAttrib4usv(GLuint index, const GLushort *v);
void glWindowPos2d(GLdouble x, GLdouble y);
void glWindowPos2dv(const GLdouble *v);
void glWindowPos2f(GLfloat x, GLfloat y);
void glWindowPos2fv(const GLfloat *v);
void glWindowPos2i(GLint x, GLint y);
void glWindowPos2iv(const GLint *v);
void glWindowPos2s(GLshort x, GLshort y);
void glWindowPos2sv(const GLshort *v);
void glWindowPos3d(GLdouble x, GLdouble y, GLdouble z);
void glWindowPos3dv(const GLdouble *v);
void glWindowPos3f(GLfloat x, GLfloat y, GLfloat z);
void glWindowPos3fv(const GLfloat *v);
void glWindowPos3i(GLint x, GLint y, GLint z);
void glWindowPos3iv(const GLint *v);
void glWindowPos3s(GLshort x, GLshort y, GLshort z);
void glWindowPos3sv(const GLshort *v);

// GL_ARB_internalformat_query, GL_ARB_internalformat_query2, GL_ARB_clear_texture, GL_ARB_copy_image,
// GL_ARB_get_texture_sub_image, GL_ARB_texture_view, GL_ARB_invalidate_subdata
#define GL_NUM_SAMPLE_COUNTS                        0x9380u
#define GL_IMAGE_FORMAT_COMPATIBILITY_TYPE          0x90C7u
#define GL_INTERNALFORMAT_SUPPORTED                 0x826Fu
#define GL_INTERNALFORMAT_PREFERRED                 0x8270u
#define GL_INTERNALFORMAT_RED_SIZE                  0x8271u
#define GL_INTERNALFORMAT_GREEN_SIZE                0x8272u
#define GL_INTERNALFORMAT_BLUE_SIZE                 0x8273u
#define GL_INTERNALFORMAT_ALPHA_SIZE                0x8274u
#define GL_INTERNALFORMAT_DEPTH_SIZE                0x8275u
#define GL_INTERNALFORMAT_STENCIL_SIZE              0x8276u
#define GL_INTERNALFORMAT_SHARED_SIZE               0x8277u
#define GL_INTERNALFORMAT_RED_TYPE                  0x8278u
#define GL_INTERNALFORMAT_GREEN_TYPE                0x8279u
#define GL_INTERNALFORMAT_BLUE_TYPE                 0x827Au
#define GL_INTERNALFORMAT_ALPHA_TYPE                0x827Bu
#define GL_INTERNALFORMAT_DEPTH_TYPE                0x827Cu
#define GL_INTERNALFORMAT_STENCIL_TYPE              0x827Du
#define GL_MAX_WIDTH                                0x827Eu
#define GL_MAX_HEIGHT                               0x827Fu
#define GL_MAX_DEPTH                                0x8280u
#define GL_MAX_LAYERS                               0x8281u
#define GL_MAX_COMBINED_DIMENSIONS                  0x8282u
#define GL_COLOR_COMPONENTS                         0x8283u
#define GL_DEPTH_COMPONENTS                         0x8284u
#define GL_STENCIL_COMPONENTS                       0x8285u
#define GL_COLOR_RENDERABLE                         0x8286u
#define GL_DEPTH_RENDERABLE                         0x8287u
#define GL_STENCIL_RENDERABLE                       0x8288u
#define GL_FRAMEBUFFER_RENDERABLE                   0x8289u
#define GL_FRAMEBUFFER_RENDERABLE_LAYERED           0x828Au
#define GL_FRAMEBUFFER_BLEND                        0x828Bu
#define GL_READ_PIXELS                              0x828Cu
#define GL_READ_PIXELS_FORMAT                       0x828Du
#define GL_READ_PIXELS_TYPE                         0x828Eu
#define GL_TEXTURE_IMAGE_FORMAT                     0x828Fu
#define GL_TEXTURE_IMAGE_TYPE                       0x8290u
#define GL_GET_TEXTURE_IMAGE_FORMAT                 0x8291u
#define GL_GET_TEXTURE_IMAGE_TYPE                   0x8292u
#define GL_MIPMAP                                   0x8293u
#define GL_MANUAL_GENERATE_MIPMAP                   0x8294u
#define GL_AUTO_GENERATE_MIPMAP                     0x8295u
#define GL_COLOR_ENCODING                           0x8296u
#define GL_SRGB_READ                                0x8297u
#define GL_SRGB_WRITE                               0x8298u
#define GL_SRGB_DECODE_ARB                          0x8299u
#define GL_FILTER                                   0x829Au
#define GL_VERTEX_TEXTURE                           0x829Bu
#define GL_TESS_CONTROL_TEXTURE                     0x829Cu
#define GL_TESS_EVALUATION_TEXTURE                  0x829Du
#define GL_GEOMETRY_TEXTURE                         0x829Eu
#define GL_FRAGMENT_TEXTURE                         0x829Fu
#define GL_COMPUTE_TEXTURE                          0x82A0u
#define GL_TEXTURE_SHADOW                           0x82A1u
#define GL_TEXTURE_GATHER                           0x82A2u
#define GL_TEXTURE_GATHER_SHADOW                    0x82A3u
#define GL_SHADER_IMAGE_LOAD                        0x82A4u
#define GL_SHADER_IMAGE_STORE                       0x82A5u
#define GL_SHADER_IMAGE_ATOMIC                      0x82A6u
#define GL_IMAGE_TEXEL_SIZE                         0x82A7u
#define GL_IMAGE_COMPATIBILITY_CLASS                0x82A8u
#define GL_IMAGE_PIXEL_FORMAT                       0x82A9u
#define GL_IMAGE_PIXEL_TYPE                         0x82AAu
#define GL_SIMULTANEOUS_TEXTURE_AND_DEPTH_TEST      0x82ACu
#define GL_SIMULTANEOUS_TEXTURE_AND_STENCIL_TEST    0x82ADu
#define GL_SIMULTANEOUS_TEXTURE_AND_DEPTH_WRITE     0x82AEu
#define GL_SIMULTANEOUS_TEXTURE_AND_STENCIL_WRITE   0x82AFu
#define GL_TEXTURE_COMPRESSED_BLOCK_WIDTH           0x82B1u
#define GL_TEXTURE_COMPRESSED_BLOCK_HEIGHT          0x82B2u
#define GL_TEXTURE_COMPRESSED_BLOCK_SIZE            0x82B3u
#define GL_CLEAR_BUFFER                             0x82B4u
#define GL_TEXTURE_VIEW                             0x82B5u
#define GL_VIEW_COMPATIBILITY_CLASS                 0x82B6u
#define GL_FULL_SUPPORT                             0x82B7u
#define GL_CAVEAT_SUPPORT                           0x82B8u
#define GL_IMAGE_CLASS_4_X_32                       0x82B9u
#define GL_IMAGE_CLASS_2_X_32                       0x82BAu
#define GL_IMAGE_CLASS_1_X_32                       0x82BBu
#define GL_IMAGE_CLASS_4_X_16                       0x82BCu
#define GL_IMAGE_CLASS_2_X_16                       0x82BDu
#define GL_IMAGE_CLASS_1_X_16                       0x82BEu
#define GL_IMAGE_CLASS_4_X_8                        0x82BFu
#define GL_IMAGE_CLASS_2_X_8                        0x82C0u
#define GL_IMAGE_CLASS_1_X_8                        0x82C1u
#define GL_IMAGE_CLASS_11_11_10                     0x82C2u
#define GL_IMAGE_CLASS_10_10_10_2                   0x82C3u
#define GL_VIEW_CLASS_128_BITS                      0x82C4u
#define GL_VIEW_CLASS_96_BITS                       0x82C5u
#define GL_VIEW_CLASS_64_BITS                       0x82C6u
#define GL_VIEW_CLASS_48_BITS                       0x82C7u
#define GL_VIEW_CLASS_32_BITS                       0x82C8u
#define GL_VIEW_CLASS_24_BITS                       0x82C9u
#define GL_VIEW_CLASS_16_BITS                       0x82CAu
#define GL_VIEW_CLASS_8_BITS                        0x82CBu
#define GL_VIEW_CLASS_S3TC_DXT1_RGB                 0x82CCu
#define GL_VIEW_CLASS_S3TC_DXT1_RGBA                0x82CDu
#define GL_VIEW_CLASS_S3TC_DXT3_RGBA                0x82CEu
#define GL_VIEW_CLASS_S3TC_DXT5_RGBA                0x82CFu
#define GL_VIEW_CLASS_RGTC1_RED                     0x82D0u
#define GL_VIEW_CLASS_RGTC2_RG                      0x82D1u
#define GL_VIEW_CLASS_BPTC_UNORM                    0x82D2u
#define GL_VIEW_CLASS_BPTC_FLOAT                    0x82D3u
#define GL_VIEW_CLASS_EAC_R11                       0x9383u
#define GL_VIEW_CLASS_EAC_RG11                      0x9384u
#define GL_VIEW_CLASS_ETC2_RGB                      0x9385u
#define GL_VIEW_CLASS_ETC2_RGBA                     0x9386u
#define GL_VIEW_CLASS_ETC2_EAC_RGBA                 0x9387u
#define GL_VIEW_CLASS_ASTC_4x4_RGBA                 0x9388u
#define GL_VIEW_CLASS_ASTC_5x4_RGBA                 0x9389u
#define GL_VIEW_CLASS_ASTC_5x5_RGBA                 0x938Au
#define GL_VIEW_CLASS_ASTC_6x5_RGBA                 0x938Bu
#define GL_VIEW_CLASS_ASTC_6x6_RGBA                 0x938Cu
#define GL_VIEW_CLASS_ASTC_8x5_RGBA                 0x938Du
#define GL_VIEW_CLASS_ASTC_8x6_RGBA                 0x938Eu
#define GL_VIEW_CLASS_ASTC_8x8_RGBA                 0x938Fu
#define GL_VIEW_CLASS_ASTC_10x5_RGBA                0x9390u
#define GL_VIEW_CLASS_ASTC_10x6_RGBA                0x9391u
#define GL_VIEW_CLASS_ASTC_10x8_RGBA                0x9392u
#define GL_VIEW_CLASS_ASTC_10x10_RGBA               0x9393u
#define GL_VIEW_CLASS_ASTC_12x10_RGBA               0x9394u
#define GL_VIEW_CLASS_ASTC_12x12_RGBA               0x9395u
#define GL_CLEAR_TEXTURE                            0x9365u
#define GL_TEXTURE_VIEW_MIN_LEVEL                   0x82DBu
#define GL_TEXTURE_VIEW_NUM_LEVELS                  0x82DCu
#define GL_TEXTURE_VIEW_MIN_LAYER                   0x82DDu
#define GL_TEXTURE_VIEW_NUM_LAYERS                  0x82DEu
#define GL_TEXTURE_IMMUTABLE_LEVELS                 0x82DFu
void glGetInternalformativ(GLenum target, GLenum internalformat, GLenum pname, GLsizei count, GLint *params);
void glGetInternalformati64v(GLenum target, GLenum internalformat, GLenum pname, GLsizei count, GLint64 *params);
void glClearTexImage(GLuint texture, GLint level, GLenum format, GLenum type, const void *data);
void glClearTexSubImage(GLuint texture, GLint level, GLint xoffset, GLint yoffset, GLint zoffset, GLsizei width, GLsizei height, GLsizei depth, GLenum format, GLenum type, const void *data);
void glCopyImageSubData(GLuint srcName, GLenum srcTarget, GLint srcLevel, GLint srcX, GLint srcY, GLint srcZ, GLuint dstName, GLenum dstTarget, GLint dstLevel, GLint dstX, GLint dstY, GLint dstZ, GLsizei srcWidth, GLsizei srcHeight, GLsizei srcDepth);
void glGetTextureSubImage(GLuint texture, GLint level, GLint xoffset, GLint yoffset, GLint zoffset, GLsizei width, GLsizei height, GLsizei depth, GLenum format, GLenum type, GLsizei bufSize, void *pixels);
void glGetCompressedTextureSubImage(GLuint texture, GLint level, GLint xoffset, GLint yoffset, GLint zoffset, GLsizei width, GLsizei height, GLsizei depth, GLsizei bufSize, void *pixels);
void glTextureView(GLuint texture, GLenum target, GLuint origtexture, GLenum internalformat, GLuint minlevel, GLuint numlevels, GLuint minlayer, GLuint numlayers);
void glInvalidateTexSubImage(GLuint texture, GLint level, GLint xoffset, GLint yoffset, GLint zoffset, GLsizei width, GLsizei height, GLsizei depth);
void glInvalidateTexImage(GLuint texture, GLint level);
void glInvalidateBufferSubData(GLuint buffer, GLintptr offset, GLsizeiptr length);
void glInvalidateBufferData(GLuint buffer);
void glInvalidateFramebuffer(GLenum target, GLsizei numAttachments, const GLenum *attachments);
void glInvalidateSubFramebuffer(GLenum target, GLsizei numAttachments, const GLenum *attachments, GLint x, GLint y, GLsizei width, GLsizei height);

void glGenProgramsARB(GLsizei n, GLuint *programs);
void glDeleteProgramsARB(GLsizei n, const GLuint *programs);
GLboolean glIsProgramARB(GLuint program);
void glBindProgramARB(GLenum target, GLuint program);
void glProgramStringARB(GLenum target, GLenum format, GLsizei len, const void *string);
void glProgramEnvParameter4fARB(GLenum target, GLuint index, GLfloat x, GLfloat y, GLfloat z, GLfloat w);
void glProgramEnvParameter4dARB(GLenum target, GLuint index, GLdouble x, GLdouble y, GLdouble z, GLdouble w);
void glProgramEnvParameter4fvARB(GLenum target, GLuint index, const GLfloat *params);
void glProgramEnvParameter4dvARB(GLenum target, GLuint index, const GLdouble *params);
void glProgramLocalParameter4fARB(GLenum target, GLuint index, GLfloat x, GLfloat y, GLfloat z, GLfloat w);
void glProgramLocalParameter4dARB(GLenum target, GLuint index, GLdouble x, GLdouble y, GLdouble z, GLdouble w);
void glProgramLocalParameter4fvARB(GLenum target, GLuint index, const GLfloat *params);
void glProgramLocalParameter4dvARB(GLenum target, GLuint index, const GLdouble *params);
void glGetProgramEnvParameterfvARB(GLenum target, GLuint index, GLfloat *params);
void glGetProgramEnvParameterdvARB(GLenum target, GLuint index, GLdouble *params);
void glGetProgramLocalParameterfvARB(GLenum target, GLuint index, GLfloat *params);
void glGetProgramLocalParameterdvARB(GLenum target, GLuint index, GLdouble *params);
void glGetProgramivARB(GLenum target, GLenum pname, GLint *params);
void glGetProgramStringARB(GLenum target, GLenum pname, void *string);

// GL_ARB_separate_shader_objects
#define GL_VERTEX_SHADER_BIT                   0x00000001u
#define GL_FRAGMENT_SHADER_BIT                 0x00000002u
#define GL_GEOMETRY_SHADER_BIT                 0x00000004u
#define GL_TESS_CONTROL_SHADER_BIT             0x00000008u
#define GL_TESS_EVALUATION_SHADER_BIT          0x00000010u
#define GL_ALL_SHADER_BITS                     0xffffffffu
#define GL_PROGRAM_SEPARABLE                   0x8258
#define GL_ACTIVE_PROGRAM                      0x8259
#define GL_PROGRAM_PIPELINE_BINDING            0x825A
void glProgramParameteri(GLuint program, GLenum pname, GLint value);
GLuint glCreateShaderProgramv(GLenum type, GLsizei count, const GLchar *const *strings);
void glGenProgramPipelines(GLsizei n, GLuint *pipelines);
void glDeleteProgramPipelines(GLsizei n, const GLuint *pipelines);
GLboolean glIsProgramPipeline(GLuint pipeline);
void glBindProgramPipeline(GLuint pipeline);
void glUseProgramStages(GLuint pipeline, GLbitfield stages, GLuint program);
void glActiveShaderProgram(GLuint pipeline, GLuint program);
void glGetProgramPipelineiv(GLuint pipeline, GLenum pname, GLint *params);
void glValidateProgramPipeline(GLuint pipeline);
void glGetProgramPipelineInfoLog(GLuint pipeline, GLsizei bufSize, GLsizei *length, GLchar *infoLog);
void glProgramUniform1f(GLuint program, GLint location, GLfloat v0);
void glProgramUniform1fv(GLuint program, GLint location, GLsizei count, const GLfloat *value);
void glProgramUniform2f(GLuint program, GLint location, GLfloat v0, GLfloat v1);
void glProgramUniform2fv(GLuint program, GLint location, GLsizei count, const GLfloat *value);
void glProgramUniform3f(GLuint program, GLint location, GLfloat v0, GLfloat v1, GLfloat v2);
void glProgramUniform3fv(GLuint program, GLint location, GLsizei count, const GLfloat *value);
void glProgramUniform4f(GLuint program, GLint location, GLfloat v0, GLfloat v1, GLfloat v2, GLfloat v3);
void glProgramUniform4fv(GLuint program, GLint location, GLsizei count, const GLfloat *value);
void glProgramUniform1i(GLuint program, GLint location, GLint v0);
void glProgramUniform1iv(GLuint program, GLint location, GLsizei count, const GLint *value);
void glProgramUniform2i(GLuint program, GLint location, GLint v0, GLint v1);
void glProgramUniform2iv(GLuint program, GLint location, GLsizei count, const GLint *value);
void glProgramUniform3i(GLuint program, GLint location, GLint v0, GLint v1, GLint v2);
void glProgramUniform3iv(GLuint program, GLint location, GLsizei count, const GLint *value);
void glProgramUniform4i(GLuint program, GLint location, GLint v0, GLint v1, GLint v2, GLint v3);
void glProgramUniform4iv(GLuint program, GLint location, GLsizei count, const GLint *value);
void glProgramUniform1ui(GLuint program, GLint location, GLuint v0);
void glProgramUniform1uiv(GLuint program, GLint location, GLsizei count, const GLuint *value);
void glProgramUniform2ui(GLuint program, GLint location, GLuint v0, GLuint v1);
void glProgramUniform2uiv(GLuint program, GLint location, GLsizei count, const GLuint *value);
void glProgramUniform3ui(GLuint program, GLint location, GLuint v0, GLuint v1, GLuint v2);
void glProgramUniform3uiv(GLuint program, GLint location, GLsizei count, const GLuint *value);
void glProgramUniform4ui(GLuint program, GLint location, GLuint v0, GLuint v1, GLuint v2, GLuint v3);
void glProgramUniform4uiv(GLuint program, GLint location, GLsizei count, const GLuint *value);
void glProgramUniformMatrix2fv(GLuint program, GLint location, GLsizei count, GLboolean transpose, const GLfloat *value);
void glProgramUniformMatrix3fv(GLuint program, GLint location, GLsizei count, GLboolean transpose, const GLfloat *value);
void glProgramUniformMatrix4fv(GLuint program, GLint location, GLsizei count, GLboolean transpose, const GLfloat *value);
void glProgramUniformMatrix2x3fv(GLuint program, GLint location, GLsizei count, GLboolean transpose, const GLfloat *value);
void glProgramUniformMatrix3x2fv(GLuint program, GLint location, GLsizei count, GLboolean transpose, const GLfloat *value);
void glProgramUniformMatrix2x4fv(GLuint program, GLint location, GLsizei count, GLboolean transpose, const GLfloat *value);
void glProgramUniformMatrix4x2fv(GLuint program, GLint location, GLsizei count, GLboolean transpose, const GLfloat *value);
void glProgramUniformMatrix3x4fv(GLuint program, GLint location, GLsizei count, GLboolean transpose, const GLfloat *value);
void glProgramUniformMatrix4x3fv(GLuint program, GLint location, GLsizei count, GLboolean transpose, const GLfloat *value);

// GL_ARB_gpu_shader_fp64
#define GL_DOUBLE_VEC2                         0x8FFC
#define GL_DOUBLE_VEC3                         0x8FFD
#define GL_DOUBLE_VEC4                         0x8FFE
#define GL_DOUBLE_MAT2                         0x8F46
#define GL_DOUBLE_MAT3                         0x8F47
#define GL_DOUBLE_MAT4                         0x8F48
#define GL_DOUBLE_MAT2x3                       0x8F49
#define GL_DOUBLE_MAT2x4                       0x8F4A
#define GL_DOUBLE_MAT3x2                       0x8F4B
#define GL_DOUBLE_MAT3x4                       0x8F4C
#define GL_DOUBLE_MAT4x2                       0x8F4D
#define GL_DOUBLE_MAT4x3                       0x8F4E
void glUniform1d(GLint location, GLdouble x);
void glUniform1dv(GLint location, GLsizei count, const GLdouble *value);
void glUniform2d(GLint location, GLdouble x, GLdouble y);
void glUniform2dv(GLint location, GLsizei count, const GLdouble *value);
void glUniform3d(GLint location, GLdouble x, GLdouble y, GLdouble z);
void glUniform3dv(GLint location, GLsizei count, const GLdouble *value);
void glUniform4d(GLint location, GLdouble x, GLdouble y, GLdouble z, GLdouble w);
void glUniform4dv(GLint location, GLsizei count, const GLdouble *value);
void glUniformMatrix2dv(GLint location, GLsizei count, GLboolean transpose, const GLdouble *value);
void glUniformMatrix3dv(GLint location, GLsizei count, GLboolean transpose, const GLdouble *value);
void glUniformMatrix4dv(GLint location, GLsizei count, GLboolean transpose, const GLdouble *value);
void glUniformMatrix2x3dv(GLint location, GLsizei count, GLboolean transpose, const GLdouble *value);
void glUniformMatrix3x2dv(GLint location, GLsizei count, GLboolean transpose, const GLdouble *value);
void glUniformMatrix2x4dv(GLint location, GLsizei count, GLboolean transpose, const GLdouble *value);
void glUniformMatrix4x2dv(GLint location, GLsizei count, GLboolean transpose, const GLdouble *value);
void glUniformMatrix3x4dv(GLint location, GLsizei count, GLboolean transpose, const GLdouble *value);
void glUniformMatrix4x3dv(GLint location, GLsizei count, GLboolean transpose, const GLdouble *value);
void glProgramUniform1d(GLuint program, GLint location, GLdouble x);
void glProgramUniform1dv(GLuint program, GLint location, GLsizei count, const GLdouble *value);
void glProgramUniform2d(GLuint program, GLint location, GLdouble x, GLdouble y);
void glProgramUniform2dv(GLuint program, GLint location, GLsizei count, const GLdouble *value);
void glProgramUniform3d(GLuint program, GLint location, GLdouble x, GLdouble y, GLdouble z);
void glProgramUniform3dv(GLuint program, GLint location, GLsizei count, const GLdouble *value);
void glProgramUniform4d(GLuint program, GLint location, GLdouble x, GLdouble y, GLdouble z, GLdouble w);
void glProgramUniform4dv(GLuint program, GLint location, GLsizei count, const GLdouble *value);
void glProgramUniformMatrix2dv(GLuint program, GLint location, GLsizei count, GLboolean transpose, const GLdouble *value);
void glProgramUniformMatrix3dv(GLuint program, GLint location, GLsizei count, GLboolean transpose, const GLdouble *value);
void glProgramUniformMatrix4dv(GLuint program, GLint location, GLsizei count, GLboolean transpose, const GLdouble *value);
void glProgramUniformMatrix2x3dv(GLuint program, GLint location, GLsizei count, GLboolean transpose, const GLdouble *value);
void glProgramUniformMatrix3x2dv(GLuint program, GLint location, GLsizei count, GLboolean transpose, const GLdouble *value);
void glProgramUniformMatrix2x4dv(GLuint program, GLint location, GLsizei count, GLboolean transpose, const GLdouble *value);
void glProgramUniformMatrix4x2dv(GLuint program, GLint location, GLsizei count, GLboolean transpose, const GLdouble *value);
void glProgramUniformMatrix3x4dv(GLuint program, GLint location, GLsizei count, GLboolean transpose, const GLdouble *value);
void glProgramUniformMatrix4x3dv(GLuint program, GLint location, GLsizei count, GLboolean transpose, const GLdouble *value);
void glGetUniformdv(GLuint program, GLint location, GLdouble *params);
void glGetnUniformdv(GLuint program, GLint location, GLsizei bufSize, GLdouble *params);

// GL_ARB_vertex_attrib_64bit
void glVertexAttribL1d(GLuint index, GLdouble x);
void glVertexAttribL1dv(GLuint index, const GLdouble *v);
void glVertexAttribL2d(GLuint index, GLdouble x, GLdouble y);
void glVertexAttribL2dv(GLuint index, const GLdouble *v);
void glVertexAttribL3d(GLuint index, GLdouble x, GLdouble y, GLdouble z);
void glVertexAttribL3dv(GLuint index, const GLdouble *v);
void glVertexAttribL4d(GLuint index, GLdouble x, GLdouble y, GLdouble z, GLdouble w);
void glVertexAttribL4dv(GLuint index, const GLdouble *v);
void glVertexAttribLPointer(GLuint index, GLint size, GLenum type, GLsizei stride, const GLvoid *pointer);
void glGetVertexAttribLdv(GLuint index, GLenum pname, GLdouble *params);

// GL_ARB_program_interface_query
#define GL_UNIFORM                             0x92E1
#define GL_UNIFORM_BLOCK                       0x92E2
#define GL_PROGRAM_INPUT                       0x92E3
#define GL_PROGRAM_OUTPUT                      0x92E4
#define GL_BUFFER_VARIABLE                     0x92E5
#define GL_SHADER_STORAGE_BLOCK                0x92E6
#define GL_ATOMIC_COUNTER_BUFFER               0x92C0
#define GL_TRANSFORM_FEEDBACK_VARYING          0x92F4
#define GL_ACTIVE_RESOURCES                    0x92F5
#define GL_MAX_NAME_LENGTH                     0x92F6
#define GL_MAX_NUM_ACTIVE_VARIABLES            0x92F7
#define GL_MAX_NUM_COMPATIBLE_SUBROUTINES      0x92F8
#define GL_NAME_LENGTH                         0x92F9
#define GL_TYPE                                0x92FA
#define GL_ARRAY_SIZE                          0x92FB
#define GL_OFFSET                              0x92FC
#define GL_BLOCK_INDEX                         0x92FD
#define GL_ARRAY_STRIDE                        0x92FE
#define GL_MATRIX_STRIDE                       0x92FF
#define GL_IS_ROW_MAJOR                        0x9300
#define GL_BUFFER_BINDING                      0x9302
#define GL_BUFFER_DATA_SIZE                    0x9303
#define GL_NUM_ACTIVE_VARIABLES                0x9304
#define GL_ACTIVE_VARIABLES                    0x9305
#define GL_REFERENCED_BY_VERTEX_SHADER         0x9306
#define GL_REFERENCED_BY_GEOMETRY_SHADER       0x9309
#define GL_REFERENCED_BY_FRAGMENT_SHADER       0x930A
#define GL_LOCATION                            0x930E
#define GL_LOCATION_INDEX                      0x930F
#define GL_LOCATION_COMPONENT                  0x934A
#define GL_TRANSFORM_FEEDBACK_BUFFER_INDEX     0x934B
#define GL_TRANSFORM_FEEDBACK_BUFFER_STRIDE    0x934C
void glGetProgramInterfaceiv(GLuint program, GLenum programInterface, GLenum pname, GLint *params);
GLuint glGetProgramResourceIndex(GLuint program, GLenum programInterface, const GLchar *name);
void glGetProgramResourceName(GLuint program, GLenum programInterface, GLuint index, GLsizei bufSize, GLsizei *length, GLchar *name);
void glGetProgramResourceiv(GLuint program, GLenum programInterface, GLuint index, GLsizei propCount, const GLenum *props, GLsizei bufSize, GLsizei *length, GLint *params);
GLint glGetProgramResourceLocation(GLuint program, GLenum programInterface, const GLchar *name);
GLint glGetProgramResourceLocationIndex(GLuint program, GLenum programInterface, const GLchar *name);

// GL_ARB_shader_storage_buffer_object
#define GL_TOP_LEVEL_ARRAY_SIZE                              0x930C
#define GL_TOP_LEVEL_ARRAY_STRIDE                            0x930D
#define GL_SHADER_STORAGE_BUFFER                             0x90D2
#define GL_SHADER_STORAGE_BUFFER_BINDING                     0x90D3
#define GL_SHADER_STORAGE_BUFFER_START                       0x90D4
#define GL_SHADER_STORAGE_BUFFER_SIZE                        0x90D5
#define GL_MAX_VERTEX_SHADER_STORAGE_BLOCKS                  0x90D6
#define GL_MAX_GEOMETRY_SHADER_STORAGE_BLOCKS                0x90D7
#define GL_MAX_TESS_CONTROL_SHADER_STORAGE_BLOCKS            0x90D8
#define GL_MAX_TESS_EVALUATION_SHADER_STORAGE_BLOCKS         0x90D9
#define GL_MAX_FRAGMENT_SHADER_STORAGE_BLOCKS                0x90DA
#define GL_MAX_COMPUTE_SHADER_STORAGE_BLOCKS                 0x90DB
#define GL_MAX_COMBINED_SHADER_STORAGE_BLOCKS                0x90DC
#define GL_MAX_SHADER_STORAGE_BUFFER_BINDINGS                0x90DD
#define GL_MAX_SHADER_STORAGE_BLOCK_SIZE                     0x90DE
#define GL_SHADER_STORAGE_BUFFER_OFFSET_ALIGNMENT            0x90DF
#define GL_SHADER_STORAGE_BARRIER_BIT                        0x00002000
#define GL_MAX_COMBINED_SHADER_OUTPUT_RESOURCES              0x8F39
void glShaderStorageBlockBinding(GLuint program, GLuint storageBlockIndex, GLuint storageBlockBinding);

// GL_ARB_shader_atomic_counters
#define GL_ATOMIC_COUNTER_BUFFER_BINDING                     0x92C1
#define GL_ATOMIC_COUNTER_BUFFER_START                       0x92C2
#define GL_ATOMIC_COUNTER_BUFFER_SIZE                        0x92C3
#define GL_ATOMIC_COUNTER_BUFFER_DATA_SIZE                   0x92C4
#define GL_ATOMIC_COUNTER_BUFFER_ACTIVE_ATOMIC_COUNTERS      0x92C5
#define GL_ATOMIC_COUNTER_BUFFER_ACTIVE_ATOMIC_COUNTER_INDICES 0x92C6
#define GL_ATOMIC_COUNTER_BUFFER_REFERENCED_BY_VERTEX_SHADER 0x92C7
#define GL_ATOMIC_COUNTER_BUFFER_REFERENCED_BY_TESS_CONTROL_SHADER 0x92C8
#define GL_ATOMIC_COUNTER_BUFFER_REFERENCED_BY_TESS_EVALUATION_SHADER 0x92C9
#define GL_ATOMIC_COUNTER_BUFFER_REFERENCED_BY_GEOMETRY_SHADER 0x92CA
#define GL_ATOMIC_COUNTER_BUFFER_REFERENCED_BY_FRAGMENT_SHADER 0x92CB
#define GL_MAX_VERTEX_ATOMIC_COUNTER_BUFFERS                 0x92CC
#define GL_MAX_TESS_CONTROL_ATOMIC_COUNTER_BUFFERS           0x92CD
#define GL_MAX_TESS_EVALUATION_ATOMIC_COUNTER_BUFFERS        0x92CE
#define GL_MAX_GEOMETRY_ATOMIC_COUNTER_BUFFERS               0x92CF
#define GL_MAX_FRAGMENT_ATOMIC_COUNTER_BUFFERS               0x92D0
#define GL_MAX_COMBINED_ATOMIC_COUNTER_BUFFERS               0x92D1
#define GL_MAX_VERTEX_ATOMIC_COUNTERS                        0x92D2
#define GL_MAX_TESS_CONTROL_ATOMIC_COUNTERS                  0x92D3
#define GL_MAX_TESS_EVALUATION_ATOMIC_COUNTERS               0x92D4
#define GL_MAX_GEOMETRY_ATOMIC_COUNTERS                      0x92D5
#define GL_MAX_FRAGMENT_ATOMIC_COUNTERS                      0x92D6
#define GL_MAX_COMBINED_ATOMIC_COUNTERS                      0x92D7
#define GL_MAX_ATOMIC_COUNTER_BUFFER_SIZE                    0x92D8
#define GL_MAX_ATOMIC_COUNTER_BUFFER_BINDINGS                0x92DC
#define GL_ACTIVE_ATOMIC_COUNTER_BUFFERS                     0x92D9
#define GL_UNIFORM_ATOMIC_COUNTER_BUFFER_INDEX               0x92DA
#define GL_UNSIGNED_INT_ATOMIC_COUNTER                       0x92DB
#define GL_ATOMIC_COUNTER_BUFFER_INDEX                       0x9301
void glGetActiveAtomicCounterBufferiv(GLuint program, GLuint bufferIndex, GLenum pname, GLint *params);

// GL_ARB_shader_image_load_store
#define GL_VERTEX_ATTRIB_ARRAY_BARRIER_BIT                   0x00000001
#define GL_ELEMENT_ARRAY_BARRIER_BIT                         0x00000002
#define GL_UNIFORM_BARRIER_BIT                               0x00000004
#define GL_TEXTURE_FETCH_BARRIER_BIT                         0x00000008
#define GL_SHADER_IMAGE_ACCESS_BARRIER_BIT                   0x00000020
#define GL_COMMAND_BARRIER_BIT                               0x00000040
#define GL_PIXEL_BUFFER_BARRIER_BIT                          0x00000080
#define GL_TEXTURE_UPDATE_BARRIER_BIT                        0x00000100
#define GL_BUFFER_UPDATE_BARRIER_BIT                         0x00000200
#define GL_FRAMEBUFFER_BARRIER_BIT                           0x00000400
#define GL_TRANSFORM_FEEDBACK_BARRIER_BIT                    0x00000800
#define GL_ATOMIC_COUNTER_BARRIER_BIT                        0x00001000
#define GL_ALL_BARRIER_BITS                                  0xFFFFFFFF
#define GL_MAX_IMAGE_UNITS                                   0x8F38
#define GL_MAX_COMBINED_IMAGE_UNITS_AND_FRAGMENT_OUTPUTS     0x8F39
#define GL_IMAGE_BINDING_NAME                                0x8F3A
#define GL_IMAGE_BINDING_LEVEL                               0x8F3B
#define GL_IMAGE_BINDING_LAYERED                             0x8F3C
#define GL_IMAGE_BINDING_LAYER                               0x8F3D
#define GL_IMAGE_BINDING_ACCESS                              0x8F3E
#define GL_IMAGE_1D                                          0x904C
#define GL_IMAGE_2D                                          0x904D
#define GL_IMAGE_3D                                          0x904E
#define GL_IMAGE_2D_RECT                                     0x904F
#define GL_IMAGE_CUBE                                        0x9050
#define GL_IMAGE_BUFFER                                      0x9051
#define GL_IMAGE_1D_ARRAY                                    0x9052
#define GL_IMAGE_2D_ARRAY                                    0x9053
#define GL_IMAGE_CUBE_MAP_ARRAY                              0x9054
#define GL_IMAGE_2D_MULTISAMPLE                              0x9055
#define GL_IMAGE_2D_MULTISAMPLE_ARRAY                        0x9056
#define GL_INT_IMAGE_1D                                      0x9057
#define GL_INT_IMAGE_2D                                      0x9058
#define GL_INT_IMAGE_3D                                      0x9059
#define GL_INT_IMAGE_2D_RECT                                 0x905A
#define GL_INT_IMAGE_CUBE                                    0x905B
#define GL_INT_IMAGE_BUFFER                                  0x905C
#define GL_INT_IMAGE_1D_ARRAY                                0x905D
#define GL_INT_IMAGE_2D_ARRAY                                0x905E
#define GL_INT_IMAGE_CUBE_MAP_ARRAY                          0x905F
#define GL_INT_IMAGE_2D_MULTISAMPLE                          0x9060
#define GL_INT_IMAGE_2D_MULTISAMPLE_ARRAY                    0x9061
#define GL_UNSIGNED_INT_IMAGE_1D                             0x9062
#define GL_UNSIGNED_INT_IMAGE_2D                             0x9063
#define GL_UNSIGNED_INT_IMAGE_3D                             0x9064
#define GL_UNSIGNED_INT_IMAGE_2D_RECT                        0x9065
#define GL_UNSIGNED_INT_IMAGE_CUBE                           0x9066
#define GL_UNSIGNED_INT_IMAGE_BUFFER                         0x9067
#define GL_UNSIGNED_INT_IMAGE_1D_ARRAY                       0x9068
#define GL_UNSIGNED_INT_IMAGE_2D_ARRAY                       0x9069
#define GL_UNSIGNED_INT_IMAGE_CUBE_MAP_ARRAY                 0x906A
#define GL_UNSIGNED_INT_IMAGE_2D_MULTISAMPLE                 0x906B
#define GL_UNSIGNED_INT_IMAGE_2D_MULTISAMPLE_ARRAY           0x906C
#define GL_MAX_IMAGE_SAMPLES                                 0x906D
#define GL_IMAGE_BINDING_FORMAT                              0x906E
#define GL_IMAGE_FORMAT_COMPATIBILITY_BY_SIZE                0x90C8
#define GL_IMAGE_FORMAT_COMPATIBILITY_BY_CLASS               0x90C9
#define GL_MAX_VERTEX_IMAGE_UNIFORMS                         0x90CA
#define GL_MAX_TESS_CONTROL_IMAGE_UNIFORMS                   0x90CB
#define GL_MAX_TESS_EVALUATION_IMAGE_UNIFORMS                0x90CC
#define GL_MAX_GEOMETRY_IMAGE_UNIFORMS                       0x90CD
#define GL_MAX_FRAGMENT_IMAGE_UNIFORMS                       0x90CE
#define GL_MAX_COMBINED_IMAGE_UNIFORMS                       0x90CF
void glBindImageTexture(GLuint unit, GLuint texture, GLint level, GLboolean layered, GLint layer, GLenum access, GLenum format);
void glMemoryBarrier(GLbitfield barriers);
void glMemoryBarrierByRegion(GLbitfield barriers); // GL_ARB_ES3_1_compatibility
void glTextureBarrier();
void glTextureBarrierNV();
void glMultiDrawArraysIndirectCount(GLenum mode, const GLvoid* indirect, GLintptr drawcount, GLsizei maxdrawcount, GLsizei stride);
void glMultiDrawArraysIndirectCountARB(GLenum mode, const GLvoid* indirect, GLintptr drawcount, GLsizei maxdrawcount, GLsizei stride);
void glMultiDrawElementsIndirectCount(GLenum mode, GLenum type, const GLvoid* indirect, GLintptr drawcount, GLsizei maxdrawcount, GLsizei stride);
void glMultiDrawElementsIndirectCountARB(GLenum mode, GLenum type, const GLvoid* indirect, GLintptr drawcount, GLsizei maxdrawcount, GLsizei stride);

// GL_ARB_compute_shader
#define GL_COMPUTE_SHADER                                    0x91B9
#define GL_MAX_COMPUTE_UNIFORM_BLOCKS                        0x91BB
#define GL_MAX_COMPUTE_TEXTURE_IMAGE_UNITS                   0x91BC
#define GL_MAX_COMPUTE_IMAGE_UNIFORMS                        0x91BD
#define GL_MAX_COMPUTE_SHARED_MEMORY_SIZE                    0x8262
#define GL_MAX_COMPUTE_UNIFORM_COMPONENTS                    0x8263
#define GL_MAX_COMPUTE_ATOMIC_COUNTER_BUFFERS                0x8264
#define GL_MAX_COMPUTE_ATOMIC_COUNTERS                       0x8265
#define GL_MAX_COMBINED_COMPUTE_UNIFORM_COMPONENTS           0x8266
#define GL_MAX_COMPUTE_WORK_GROUP_INVOCATIONS                0x90EB
#define GL_MAX_COMPUTE_WORK_GROUP_COUNT                      0x91BE
#define GL_MAX_COMPUTE_WORK_GROUP_SIZE                       0x91BF
#define GL_COMPUTE_WORK_GROUP_SIZE                           0x8267
#define GL_UNIFORM_BLOCK_REFERENCED_BY_COMPUTE_SHADER        0x90EC
#define GL_ATOMIC_COUNTER_BUFFER_REFERENCED_BY_COMPUTE_SHADER 0x90ED
#define GL_DISPATCH_INDIRECT_BUFFER                          0x90EE
#define GL_DISPATCH_INDIRECT_BUFFER_BINDING                  0x90EF
#define GL_COMPUTE_SHADER_BIT                                0x00000020
#define GL_REFERENCED_BY_COMPUTE_SHADER                      0x930B
void glDispatchCompute(GLuint num_groups_x, GLuint num_groups_y, GLuint num_groups_z);
void glDispatchComputeIndirect(GLintptr indirect);

// GL_ARB_get_program_binary
#define GL_PROGRAM_BINARY_RETRIEVABLE_HINT     0x8257
#define GL_PROGRAM_BINARY_LENGTH               0x8741
#define GL_NUM_PROGRAM_BINARY_FORMATS          0x87FE
#define GL_PROGRAM_BINARY_FORMATS              0x87FF
#define GL_PROGRAM_BINARY_FORMAT_KRNL          0x6B47 // the one format; experimental range, not registered with Khronos
void glGetProgramBinary(GLuint program, GLsizei bufSize, GLsizei *length, GLenum *binaryFormat, GLvoid *binary);
void glProgramBinary(GLuint program, GLenum binaryFormat, const GLvoid *binary, GLsizei length);

// GL_ARB_buffer_storage
#define GL_MAP_PERSISTENT_BIT                  0x0040u
#define GL_MAP_COHERENT_BIT                    0x0080u
#define GL_DYNAMIC_STORAGE_BIT                 0x0100u
#define GL_CLIENT_STORAGE_BIT                  0x0200u
#define GL_CLIENT_MAPPED_BUFFER_BARRIER_BIT    0x00004000u
#define GL_BUFFER_IMMUTABLE_STORAGE            0x821F
#define GL_BUFFER_STORAGE_FLAGS                0x8220
void glBufferStorage(GLenum target, GLsizeiptr size, const GLvoid *data, GLbitfield flags);

// GL_ARB_vertex_attrib_binding
#define GL_VERTEX_ATTRIB_BINDING               0x82D4
#define GL_VERTEX_ATTRIB_RELATIVE_OFFSET       0x82D5
#define GL_VERTEX_BINDING_DIVISOR              0x82D6
#define GL_VERTEX_BINDING_OFFSET               0x82D7
#define GL_VERTEX_BINDING_STRIDE               0x82D8
#define GL_MAX_VERTEX_ATTRIB_RELATIVE_OFFSET   0x82D9
#define GL_MAX_VERTEX_ATTRIB_STRIDE            0x82E5
#define GL_MAX_VERTEX_ATTRIB_BINDINGS          0x82DA
#define GL_VERTEX_BINDING_BUFFER               0x8F4F
void glBindVertexBuffer(GLuint bindingindex, GLuint buffer, GLintptr offset, GLsizei stride);
void glVertexAttribFormat(GLuint attribindex, GLint size, GLenum type, GLboolean normalized, GLuint relativeoffset);
void glVertexAttribIFormat(GLuint attribindex, GLint size, GLenum type, GLuint relativeoffset);
void glVertexAttribLFormat(GLuint attribindex, GLint size, GLenum type, GLuint relativeoffset);
void glVertexAttribBinding(GLuint attribindex, GLuint bindingindex);
void glVertexBindingDivisor(GLuint bindingindex, GLuint divisor);

// GL_ARB_multi_bind
void glBindBuffersBase(GLenum target, GLuint first, GLsizei count, const GLuint *buffers);
void glBindBuffersRange(GLenum target, GLuint first, GLsizei count, const GLuint *buffers, const GLintptr *offsets, const GLsizeiptr *sizes);
void glBindTextures(GLuint first, GLsizei count, const GLuint *textures);
void glBindSamplers(GLuint first, GLsizei count, const GLuint *samplers);
void glBindImageTextures(GLuint first, GLsizei count, const GLuint *textures);
void glBindVertexBuffers(GLuint first, GLsizei count, const GLuint *buffers, const GLintptr *offsets, const GLsizei *strides);

// GL_ARB_transform_feedback2, GL_ARB_transform_feedback_instanced
#define GL_TRANSFORM_FEEDBACK                  0x8E22
#define GL_TRANSFORM_FEEDBACK_BUFFER_PAUSED    0x8E23
#define GL_TRANSFORM_FEEDBACK_PAUSED           0x8E23
#define GL_TRANSFORM_FEEDBACK_BUFFER_ACTIVE    0x8E24
#define GL_TRANSFORM_FEEDBACK_ACTIVE           0x8E24
#define GL_TRANSFORM_FEEDBACK_BINDING          0x8E25
void glGenTransformFeedbacks(GLsizei n, GLuint *ids);
void glDeleteTransformFeedbacks(GLsizei n, const GLuint *ids);
GLboolean glIsTransformFeedback(GLuint id);
void glBindTransformFeedback(GLenum target, GLuint id);
void glPauseTransformFeedback(void);
void glResumeTransformFeedback(void);
void glDrawTransformFeedback(GLenum mode, GLuint id);
void glDrawTransformFeedbackInstanced(GLenum mode, GLuint id, GLsizei instances);

// GL_ARB_transform_feedback3
#define GL_MAX_VERTEX_STREAMS                  0x8E71
void glBeginQueryIndexed(GLenum target, GLuint index, GLuint id);
void glEndQueryIndexed(GLenum target, GLuint index);
void glGetQueryIndexediv(GLenum target, GLuint index, GLenum pname, GLint* params);
void glDrawTransformFeedbackStream(GLenum mode, GLuint id, GLuint stream);
void glDrawTransformFeedbackStreamInstanced(GLenum mode, GLuint id, GLuint stream, GLsizei instances);

// GL_ARB_query_buffer_object
#define GL_QUERY_BUFFER                        0x9192
#define GL_QUERY_BUFFER_BINDING                0x9193
#define GL_QUERY_RESULT_NO_WAIT                0x9194
#define GL_QUERY_BUFFER_BARRIER_BIT            0x00008000u

// GL_ARB_direct_state_access
#define GL_TEXTURE_TARGET                      0x1006
#define GL_QUERY_TARGET                        0x82EA
#define GL_VERTEX_ATTRIB_ARRAY_LONG            0x874E
void glCreateTransformFeedbacks(GLsizei n, GLuint *ids);
void glTransformFeedbackBufferBase(GLuint xfb, GLuint index, GLuint buffer);
void glTransformFeedbackBufferRange(GLuint xfb, GLuint index, GLuint buffer, GLintptr offset, GLsizeiptr size);
void glGetTransformFeedbackiv(GLuint xfb, GLenum pname, GLint *param);
void glGetTransformFeedbacki_v(GLuint xfb, GLenum pname, GLuint index, GLint *param);
void glGetTransformFeedbacki64_v(GLuint xfb, GLenum pname, GLuint index, GLint64 *param);
void glCreateBuffers(GLsizei n, GLuint *buffers);
void glNamedBufferStorage(GLuint buffer, GLsizeiptr size, const GLvoid *data, GLbitfield flags);
void glNamedBufferData(GLuint buffer, GLsizeiptr size, const GLvoid *data, GLenum usage);
void glNamedBufferSubData(GLuint buffer, GLintptr offset, GLsizeiptr size, const GLvoid *data);
void glCopyNamedBufferSubData(GLuint readBuffer, GLuint writeBuffer, GLintptr readOffset, GLintptr writeOffset, GLsizeiptr size);
void glClearNamedBufferData(GLuint buffer, GLenum internalformat, GLenum format, GLenum type, const GLvoid *data);
void glClearNamedBufferSubData(GLuint buffer, GLenum internalformat, GLintptr offset, GLsizeiptr size, GLenum format, GLenum type, const GLvoid *data);
void *glMapNamedBuffer(GLuint buffer, GLenum access);
void *glMapNamedBufferRange(GLuint buffer, GLintptr offset, GLsizeiptr length, GLbitfield access);
GLboolean glUnmapNamedBuffer(GLuint buffer);
void glFlushMappedNamedBufferRange(GLuint buffer, GLintptr offset, GLsizeiptr length);
void glGetNamedBufferParameteriv(GLuint buffer, GLenum pname, GLint *params);
void glGetNamedBufferParameteri64v(GLuint buffer, GLenum pname, GLint64 *params);
void glGetNamedBufferPointerv(GLuint buffer, GLenum pname, GLvoid **params);
void glGetNamedBufferSubData(GLuint buffer, GLintptr offset, GLsizeiptr size, GLvoid *data);
void glCreateFramebuffers(GLsizei n, GLuint *framebuffers);
void glNamedFramebufferRenderbuffer(GLuint framebuffer, GLenum attachment, GLenum renderbuffertarget, GLuint renderbuffer);
void glNamedFramebufferParameteri(GLuint framebuffer, GLenum pname, GLint param);
void glNamedFramebufferTexture(GLuint framebuffer, GLenum attachment, GLuint texture, GLint level);
void glNamedFramebufferTextureLayer(GLuint framebuffer, GLenum attachment, GLuint texture, GLint level, GLint layer);
void glNamedFramebufferDrawBuffer(GLuint framebuffer, GLenum buf);
void glNamedFramebufferDrawBuffers(GLuint framebuffer, GLsizei n, const GLenum *bufs);
void glNamedFramebufferReadBuffer(GLuint framebuffer, GLenum src);
void glInvalidateNamedFramebufferData(GLuint framebuffer, GLsizei numAttachments, const GLenum *attachments);
void glInvalidateNamedFramebufferSubData(GLuint framebuffer, GLsizei numAttachments, const GLenum *attachments, GLint x, GLint y, GLsizei width, GLsizei height);
void glClearNamedFramebufferiv(GLuint framebuffer, GLenum buffer, GLint drawbuffer, const GLint *value);
void glClearNamedFramebufferuiv(GLuint framebuffer, GLenum buffer, GLint drawbuffer, const GLuint *value);
void glClearNamedFramebufferfv(GLuint framebuffer, GLenum buffer, GLint drawbuffer, const GLfloat *value);
void glClearNamedFramebufferfi(GLuint framebuffer, GLenum buffer, GLint drawbuffer, GLfloat depth, GLint stencil);
void glBlitNamedFramebuffer(GLuint readFramebuffer, GLuint drawFramebuffer, GLint srcX0, GLint srcY0, GLint srcX1, GLint srcY1, GLint dstX0, GLint dstY0, GLint dstX1, GLint dstY1, GLbitfield mask, GLenum filter);
GLenum glCheckNamedFramebufferStatus(GLuint framebuffer, GLenum target);
void glGetNamedFramebufferParameteriv(GLuint framebuffer, GLenum pname, GLint *param);
void glGetNamedFramebufferAttachmentParameteriv(GLuint framebuffer, GLenum attachment, GLenum pname, GLint *params);
void glCreateRenderbuffers(GLsizei n, GLuint *renderbuffers);
void glNamedRenderbufferStorage(GLuint renderbuffer, GLenum internalformat, GLsizei width, GLsizei height);
void glNamedRenderbufferStorageMultisample(GLuint renderbuffer, GLsizei samples, GLenum internalformat, GLsizei width, GLsizei height);
void glGetNamedRenderbufferParameteriv(GLuint renderbuffer, GLenum pname, GLint *params);
void glCreateTextures(GLenum target, GLsizei n, GLuint *textures);
void glTextureBuffer(GLuint texture, GLenum internalformat, GLuint buffer);
void glTextureBufferRange(GLuint texture, GLenum internalformat, GLuint buffer, GLintptr offset, GLsizeiptr size);
void glTextureStorage1D(GLuint texture, GLsizei levels, GLenum internalformat, GLsizei width);
void glTextureStorage2D(GLuint texture, GLsizei levels, GLenum internalformat, GLsizei width, GLsizei height);
void glTextureStorage3D(GLuint texture, GLsizei levels, GLenum internalformat, GLsizei width, GLsizei height, GLsizei depth);
void glTextureStorage2DMultisample(GLuint texture, GLsizei samples, GLenum internalformat, GLsizei width, GLsizei height, GLboolean fixedsamplelocations);
void glTextureStorage3DMultisample(GLuint texture, GLsizei samples, GLenum internalformat, GLsizei width, GLsizei height, GLsizei depth, GLboolean fixedsamplelocations);
void glTextureSubImage1D(GLuint texture, GLint level, GLint xoffset, GLsizei width, GLenum format, GLenum type, const GLvoid *pixels);
void glTextureSubImage2D(GLuint texture, GLint level, GLint xoffset, GLint yoffset, GLsizei width, GLsizei height, GLenum format, GLenum type, const GLvoid *pixels);
void glTextureSubImage3D(GLuint texture, GLint level, GLint xoffset, GLint yoffset, GLint zoffset, GLsizei width, GLsizei height, GLsizei depth, GLenum format, GLenum type, const GLvoid *pixels);
void glCompressedTextureSubImage1D(GLuint texture, GLint level, GLint xoffset, GLsizei width, GLenum format, GLsizei imageSize, const GLvoid *data);
void glCompressedTextureSubImage2D(GLuint texture, GLint level, GLint xoffset, GLint yoffset, GLsizei width, GLsizei height, GLenum format, GLsizei imageSize, const GLvoid *data);
void glCompressedTextureSubImage3D(GLuint texture, GLint level, GLint xoffset, GLint yoffset, GLint zoffset, GLsizei width, GLsizei height, GLsizei depth, GLenum format, GLsizei imageSize, const GLvoid *data);
void glCopyTextureSubImage1D(GLuint texture, GLint level, GLint xoffset, GLint x, GLint y, GLsizei width);
void glCopyTextureSubImage2D(GLuint texture, GLint level, GLint xoffset, GLint yoffset, GLint x, GLint y, GLsizei width, GLsizei height);
void glCopyTextureSubImage3D(GLuint texture, GLint level, GLint xoffset, GLint yoffset, GLint zoffset, GLint x, GLint y, GLsizei width, GLsizei height);
void glTextureParameterf(GLuint texture, GLenum pname, GLfloat param);
void glTextureParameterfv(GLuint texture, GLenum pname, const GLfloat *param);
void glTextureParameteri(GLuint texture, GLenum pname, GLint param);
void glTextureParameterIiv(GLuint texture, GLenum pname, const GLint *params);
void glTextureParameterIuiv(GLuint texture, GLenum pname, const GLuint *params);
void glTextureParameteriv(GLuint texture, GLenum pname, const GLint *param);
void glGenerateTextureMipmap(GLuint texture);
void glBindTextureUnit(GLuint unit, GLuint texture);
void glGetTextureImage(GLuint texture, GLint level, GLenum format, GLenum type, GLsizei bufSize, GLvoid *pixels);
void glGetCompressedTextureImage(GLuint texture, GLint level, GLsizei bufSize, GLvoid *pixels);
void glGetTextureLevelParameterfv(GLuint texture, GLint level, GLenum pname, GLfloat *params);
void glGetTextureLevelParameteriv(GLuint texture, GLint level, GLenum pname, GLint *params);
void glGetTextureParameterfv(GLuint texture, GLenum pname, GLfloat *params);
void glGetTextureParameterIiv(GLuint texture, GLenum pname, GLint *params);
void glGetTextureParameterIuiv(GLuint texture, GLenum pname, GLuint *params);
void glGetTextureParameteriv(GLuint texture, GLenum pname, GLint *params);
void glCreateVertexArrays(GLsizei n, GLuint *arrays);
void glDisableVertexArrayAttrib(GLuint vaobj, GLuint index);
void glEnableVertexArrayAttrib(GLuint vaobj, GLuint index);
void glVertexArrayElementBuffer(GLuint vaobj, GLuint buffer);
void glVertexArrayVertexBuffer(GLuint vaobj, GLuint bindingindex, GLuint buffer, GLintptr offset, GLsizei stride);
void glVertexArrayVertexBuffers(GLuint vaobj, GLuint first, GLsizei count, const GLuint *buffers, const GLintptr *offsets, const GLsizei *strides);
void glVertexArrayAttribBinding(GLuint vaobj, GLuint attribindex, GLuint bindingindex);
void glVertexArrayAttribFormat(GLuint vaobj, GLuint attribindex, GLint size, GLenum type, GLboolean normalized, GLuint relativeoffset);
void glVertexArrayAttribIFormat(GLuint vaobj, GLuint attribindex, GLint size, GLenum type, GLuint relativeoffset);
void glVertexArrayAttribLFormat(GLuint vaobj, GLuint attribindex, GLint size, GLenum type, GLuint relativeoffset);
void glVertexArrayBindingDivisor(GLuint vaobj, GLuint bindingindex, GLuint divisor);
void glGetVertexArrayiv(GLuint vaobj, GLenum pname, GLint *param);
void glGetVertexArrayIndexediv(GLuint vaobj, GLuint index, GLenum pname, GLint *param);
void glGetVertexArrayIndexed64iv(GLuint vaobj, GLuint index, GLenum pname, GLint64 *param);
void glCreateSamplers(GLsizei n, GLuint *samplers);
void glCreateProgramPipelines(GLsizei n, GLuint *pipelines);
void glCreateQueries(GLenum target, GLsizei n, GLuint *ids);
// GL_ARB_framebuffer_no_attachments
#define GL_FRAMEBUFFER_DEFAULT_WIDTH            0x9310u
#define GL_FRAMEBUFFER_DEFAULT_HEIGHT           0x9311u
#define GL_FRAMEBUFFER_DEFAULT_LAYERS           0x9312u
#define GL_FRAMEBUFFER_DEFAULT_SAMPLES          0x9313u
#define GL_FRAMEBUFFER_DEFAULT_FIXED_SAMPLE_LOCATIONS 0x9314u
#define GL_MAX_FRAMEBUFFER_WIDTH                0x9315u
#define GL_MAX_FRAMEBUFFER_HEIGHT               0x9316u
#define GL_MAX_FRAMEBUFFER_LAYERS               0x9317u
#define GL_MAX_FRAMEBUFFER_SAMPLES              0x9318u
void glFramebufferParameteri(GLenum target, GLenum pname, GLint param);
void glGetFramebufferParameteriv(GLenum target, GLenum pname, GLint *params);

// GL_ARB_stencil_texturing
#define GL_DEPTH_STENCIL_TEXTURE_MODE           0x90EAu

// GL_ARB_cull_distance
#define GL_MAX_CULL_DISTANCES                   0x82F9u
#define GL_MAX_COMBINED_CLIP_AND_CULL_DISTANCES 0x82FAu

// GL_ARB_viewport_array
#define GL_MAX_VIEWPORTS                  0x825B
#define GL_VIEWPORT_SUBPIXEL_BITS         0x825C
#define GL_VIEWPORT_BOUNDS_RANGE          0x825D
#define GL_LAYER_PROVOKING_VERTEX         0x825E
#define GL_VIEWPORT_INDEX_PROVOKING_VERTEX 0x825F
#define GL_UNDEFINED_VERTEX               0x8260
void glViewportArrayv(GLuint first, GLsizei count, const GLfloat *v);
void glViewportIndexedf(GLuint index, GLfloat x, GLfloat y, GLfloat w, GLfloat h);
void glViewportIndexedfv(GLuint index, const GLfloat *v);
void glScissorArrayv(GLuint first, GLsizei count, const GLint *v);
void glScissorIndexed(GLuint index, GLint left, GLint bottom, GLsizei width, GLsizei height);
void glScissorIndexedv(GLuint index, const GLint *v);
void glDepthRangeArrayv(GLuint first, GLsizei count, const GLclampd *v);
void glDepthRangeIndexed(GLuint index, GLclampd n, GLclampd f);
void glGetFloati_v(GLenum target, GLuint index, GLfloat *data);
void glGetDoublei_v(GLenum target, GLuint index, GLdouble *data);
void glGetQueryBufferObjecti64v(GLuint id, GLuint buffer, GLenum pname, GLintptr offset);
void glGetQueryBufferObjectiv(GLuint id, GLuint buffer, GLenum pname, GLintptr offset);
void glGetQueryBufferObjectui64v(GLuint id, GLuint buffer, GLenum pname, GLintptr offset);
void glGetQueryBufferObjectuiv(GLuint id, GLuint buffer, GLenum pname, GLintptr offset);

// GL_ARB_sample_shading
#define GL_SAMPLE_SHADING                      0x8C36
#define GL_SAMPLE_SHADING_ARB                  0x8C36
#define GL_MIN_SAMPLE_SHADING_VALUE            0x8C37
#define GL_MIN_SAMPLE_SHADING_VALUE_ARB        0x8C37
void glMinSampleShading(GLfloat value);

// GL_KHR_debug, GL_ARB_debug_output
#define GL_DEBUG_OUTPUT_SYNCHRONOUS            0x8242
#define GL_DEBUG_NEXT_LOGGED_MESSAGE_LENGTH    0x8243
#define GL_DEBUG_CALLBACK_FUNCTION             0x8244
#define GL_DEBUG_CALLBACK_USER_PARAM           0x8245
#define GL_DEBUG_SOURCE_API                    0x8246
#define GL_DEBUG_SOURCE_WINDOW_SYSTEM          0x8247
#define GL_DEBUG_SOURCE_SHADER_COMPILER        0x8248
#define GL_DEBUG_SOURCE_THIRD_PARTY            0x8249
#define GL_DEBUG_SOURCE_APPLICATION            0x824A
#define GL_DEBUG_SOURCE_OTHER                  0x824B
#define GL_DEBUG_TYPE_ERROR                    0x824C
#define GL_DEBUG_TYPE_DEPRECATED_BEHAVIOR      0x824D
#define GL_DEBUG_TYPE_UNDEFINED_BEHAVIOR       0x824E
#define GL_DEBUG_TYPE_PORTABILITY              0x824F
#define GL_DEBUG_TYPE_PERFORMANCE              0x8250
#define GL_DEBUG_TYPE_OTHER                    0x8251
#define GL_DEBUG_TYPE_MARKER                   0x8268
#define GL_DEBUG_TYPE_PUSH_GROUP               0x8269
#define GL_DEBUG_TYPE_POP_GROUP                0x826A
#define GL_DEBUG_SEVERITY_NOTIFICATION         0x826B
#define GL_MAX_DEBUG_GROUP_STACK_DEPTH         0x826C
#define GL_DEBUG_GROUP_STACK_DEPTH             0x826D
#define GL_BUFFER                              0x82E0
#define GL_SHADER                              0x82E1
#define GL_PROGRAM                             0x82E2
#define GL_QUERY                               0x82E3
#define GL_PROGRAM_PIPELINE                    0x82E4
#define GL_SAMPLER                             0x82E6
#define GL_DISPLAY_LIST                        0x82E7
#define GL_MAX_LABEL_LENGTH                    0x82E8
#define GL_MAX_DEBUG_MESSAGE_LENGTH            0x9143
#define GL_MAX_DEBUG_LOGGED_MESSAGES           0x9144
#define GL_DEBUG_LOGGED_MESSAGES               0x9145
#define GL_DEBUG_SEVERITY_HIGH                 0x9146
#define GL_DEBUG_SEVERITY_MEDIUM               0x9147
#define GL_DEBUG_SEVERITY_LOW                  0x9148
#define GL_DEBUG_OUTPUT                        0x92E0
#define GL_CONTEXT_FLAG_DEBUG_BIT              0x00000002
typedef void (GLAPIENTRY *GLDEBUGPROC)(GLenum source, GLenum type, GLuint id, GLenum severity, GLsizei length, const GLchar *message, const void *userParam);
void glDebugMessageControl(GLenum source, GLenum type, GLenum severity, GLsizei count, const GLuint *ids, GLboolean enabled);
void glDebugMessageInsert(GLenum source, GLenum type, GLuint id, GLenum severity, GLsizei length, const GLchar *buf);
void glDebugMessageCallback(GLDEBUGPROC callback, const void *userParam);
GLuint glGetDebugMessageLog(GLuint count, GLsizei bufSize, GLenum *sources, GLenum *types, GLuint *ids, GLenum *severities, GLsizei *lengths, GLchar *messageLog);
void glPushDebugGroup(GLenum source, GLuint id, GLsizei length, const GLchar *message);
void glPopDebugGroup(void);
void glObjectLabel(GLenum identifier, GLuint name, GLsizei length, const GLchar *label);
void glGetObjectLabel(GLenum identifier, GLuint name, GLsizei bufSize, GLsizei *length, GLchar *label);
void glObjectPtrLabel(const void *ptr, GLsizei length, const GLchar *label);
void glGetObjectPtrLabel(const void *ptr, GLsizei bufSize, GLsizei *length, GLchar *label);
void glDebugMessageControlARB(GLenum source, GLenum type, GLenum severity, GLsizei count, const GLuint *ids, GLboolean enabled);
void glDebugMessageInsertARB(GLenum source, GLenum type, GLuint id, GLenum severity, GLsizei length, const GLchar *buf);
void glDebugMessageCallbackARB(GLDEBUGPROC callback, const void *userParam);
GLuint glGetDebugMessageLogARB(GLuint count, GLsizei bufSize, GLenum *sources, GLenum *types, GLuint *ids, GLenum *severities, GLsizei *lengths, GLchar *messageLog);

// GL_ARB_compressed_texture_pixel_storage
#define GL_UNPACK_COMPRESSED_BLOCK_WIDTH       0x9127
#define GL_UNPACK_COMPRESSED_BLOCK_HEIGHT      0x9128
#define GL_UNPACK_COMPRESSED_BLOCK_DEPTH       0x9129
#define GL_UNPACK_COMPRESSED_BLOCK_SIZE        0x912A
#define GL_PACK_COMPRESSED_BLOCK_WIDTH         0x912B
#define GL_PACK_COMPRESSED_BLOCK_HEIGHT        0x912C
#define GL_PACK_COMPRESSED_BLOCK_DEPTH         0x912D
#define GL_PACK_COMPRESSED_BLOCK_SIZE          0x912E

// GL_KHR_robustness, GL_ARB_robustness
#define GL_CONTEXT_LOST                        0x0507
#define GL_LOSE_CONTEXT_ON_RESET               0x8252
#define GL_GUILTY_CONTEXT_RESET                0x8253
#define GL_INNOCENT_CONTEXT_RESET              0x8254
#define GL_UNKNOWN_CONTEXT_RESET               0x8255
#define GL_RESET_NOTIFICATION_STRATEGY         0x8256
#define GL_NO_RESET_NOTIFICATION               0x8261
#define GL_CONTEXT_ROBUST_ACCESS               0x90F3
#define GL_CONTEXT_FLAG_ROBUST_ACCESS_BIT      0x00000004
// GL_KHR_no_error
#define GL_CONTEXT_FLAG_NO_ERROR_BIT           0x00000008
#define GL_CONTEXT_FLAG_NO_ERROR_BIT_KHR       0x00000008
// GL_KHR_context_flush_control
#define GL_CONTEXT_RELEASE_BEHAVIOR            0x82FB
#define GL_CONTEXT_RELEASE_BEHAVIOR_FLUSH      0x82FC
// GL_ARB_map_buffer_alignment
#define GL_MIN_MAP_BUFFER_ALIGNMENT            0x90BC
GLenum glGetGraphicsResetStatus(void);
void glReadnPixels(GLint x, GLint y, GLsizei width, GLsizei height, GLenum format, GLenum type, GLsizei bufSize, GLvoid *data);
void glGetnUniformfv(GLuint program, GLint location, GLsizei bufSize, GLfloat *params);
void glGetnUniformiv(GLuint program, GLint location, GLsizei bufSize, GLint *params);
void glGetnUniformuiv(GLuint program, GLint location, GLsizei bufSize, GLuint *params);
void glGetnTexImage(GLenum target, GLint level, GLenum format, GLenum type, GLsizei bufSize, GLvoid *pixels);
void glGetnCompressedTexImage(GLenum target, GLint level, GLsizei bufSize, GLvoid *pixels);
void glGetnPolygonStipple(GLsizei bufSize, GLubyte *pattern);
void glGetnMapfv(GLenum target, GLenum query, GLsizei bufSize, GLfloat *v);
void glGetnMapdv(GLenum target, GLenum query, GLsizei bufSize, GLdouble *v);
void glGetnMapiv(GLenum target, GLenum query, GLsizei bufSize, GLint *v);
void glGetnPixelMapfv(GLenum map, GLsizei bufSize, GLfloat *values);
void glGetnPixelMapuiv(GLenum map, GLsizei bufSize, GLuint *values);
void glGetnPixelMapusv(GLenum map, GLsizei bufSize, GLushort *values);

// Extension lookup helper (used by SDL_GL_GetProcAddress / eglGetProcAddress)
void*  krnl_gl_get_proc_address(const char* name);

#ifdef __cplusplus
} // extern "C"
#endif
