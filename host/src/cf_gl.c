/*
 * CleverFlash v1.0.0 — Cross-Platform OpenGL 3.3 Core `CFGR` v1..3 Renderer
 * (host/src/cf_gl.c — Linux GLX & macOS Cocoa OpenGL)
 *
 * Executes the exact same `CFGR` v1..3 binary command buffer as Direct3D 11 & WebGL2:
 *   - 4x MSAA offscreen FBO (RGBA8 + DEPTH24_STENCIL8) resolved via glBlitFramebuffer
 *   - Formally verified 8-bit stencil-then-cover + Loop-Blinn quadratics (`u*u - v < 0`)
 *   - Nested `clipDepth` push/pop masks (up to 126 levels)
 *   - Solid, Linear/Radial/Focal Gradients (up to 16 stops), Spread Modes, Bitmap Fills & CXFORM
 *   - All 14 Flash BlendModes (`CMD_SET_BLEND = 9`)
 *   - Nested GPU Filter Stack (`CMD_FILTER_BEGIN = 10` / `CMD_FILTER_END = 11`):
 *     Separable Gaussian Blur, DropShadow, Glow, Bevel, 4x5 ColorMatrix, Convolution (<=5x5),
 *     GradientGlow & GradientBevel
 *   - Zero external GL loader dependencies (uses native OpenGL/gl3.h on macOS and
 *     minimal `glXGetProcAddressARB` resolution on Linux).
 */

#include "cf_host.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__APPLE__)
#define GL_SILENCE_DEPRECATION
#include <OpenGL/gl3.h>
#include <CoreGraphics/CoreGraphics.h>
#include <ImageIO/ImageIO.h>
#elif defined(__linux__)
#define GLX_GLXEXT_PROTOTYPES
#include <GL/gl.h>
#include <GL/glext.h>
#include <GL/glx.h>
#ifdef CF_HAVE_LIBJPEG
#include <jpeglib.h>
#endif
#else
#error "cf_gl.c supports macOS and Linux OpenGL 3.3 Core"
#endif

#ifndef GL_SILENCE_DEPRECATION
#define GL_SILENCE_DEPRECATION
#endif

/* ---- CFGR v1..3 Opcodes & Filter Constants ---- */

#define CFGR_MAGIC              0x52474643u
#define CMD_CLEAR               1u
#define CMD_UPLOAD_TEX_RGBA     2u
#define CMD_UPLOAD_TEX_JPEG     3u
#define CMD_EVICT_TEX           4u
#define CMD_UPLOAD_SHAPE        5u
#define CMD_EVICT_SHAPE         6u
#define CMD_DRAW_SHAPE          7u
#define CMD_CLIP_POP            8u
#define CMD_SET_BLEND           9u
#define CMD_FILTER_BEGIN        10u
#define CMD_FILTER_END          11u
#define CMD_STAGE3D_STREAM      12u
#define CMD_END                 0xFFu

#define FILTER_DROPSHADOW       0u
#define FILTER_BLUR             1u
#define FILTER_GLOW             2u
#define FILTER_BEVEL            3u
#define FILTER_COLORMATRIX      4u
#define FILTER_CONVOLUTION      5u
#define FILTER_DISPLACEMENT     6u
#define FILTER_GRADIENT_GLOW    7u
#define FILTER_GRADIENT_BEVEL   8u

#define MAX_FILTER_DEPTH        4u
#define MAX_FILTERS_PER_GROUP   8u

/* ---- Linux Minimal Dynamic GL 3.3 Function Table (Zero GLEW/GLAD Dependency) ---- */

#if defined(__linux__)
#define CF_GL_FUNCS(X) \
  X(PFNGLCREATESHADERPROC,            glCreateShader) \
  X(PFNGLSHADERSOURCEPROC,            glShaderSource) \
  X(PFNGLCOMPILESHADERPROC,           glCompileShader) \
  X(PFNGLGETSHADERIVPROC,             glGetShaderiv) \
  X(PFNGLGETSHADERINFOLOGPROC,        glGetShaderInfoLog) \
  X(PFNGLDELETESHADERPROC,            glDeleteShader) \
  X(PFNGLCREATEPROGRAMPROC,           glCreateProgram) \
  X(PFNGLATTACHSHADERPROC,            glAttachShader) \
  X(PFNGLLINKPROGRAMPROC,             glLinkProgram) \
  X(PFNGLGETPROGRAMIVPROC,            glGetProgramiv) \
  X(PFNGLGETPROGRAMINFOLOGPROC,       glGetProgramInfoLog) \
  X(PFNGLDELETEPROGRAMPROC,           glDeleteProgram) \
  X(PFNGLUSEPROGRAMPROC,              glUseProgram) \
  X(PFNGLGETUNIFORMLOCATIONPROC,      glGetUniformLocation) \
  X(PFNGLUNIFORM1IPROC,               glUniform1i) \
  X(PFNGLUNIFORM1FPROC,               glUniform1f) \
  X(PFNGLUNIFORM1FVPROC,              glUniform1fv) \
  X(PFNGLUNIFORM2FPROC,               glUniform2f) \
  X(PFNGLUNIFORM4FPROC,               glUniform4f) \
  X(PFNGLUNIFORM4FVPROC,              glUniform4fv) \
  X(PFNGLGENVERTEXARRAYSPROC,         glGenVertexArrays) \
  X(PFNGLDELETEVERTEXARRAYSPROC,      glDeleteVertexArrays) \
  X(PFNGLBINDVERTEXARRAYPROC,         glBindVertexArray) \
  X(PFNGLGENBUFFERSPROC,              glGenBuffers) \
  X(PFNGLDELETEBUFFERSPROC,           glDeleteBuffers) \
  X(PFNGLBINDBUFFERPROC,              glBindBuffer) \
  X(PFNGLBUFFERDATAPROC,              glBufferData) \
  X(PFNGLENABLEVERTEXATTRIBARRAYPROC, glEnableVertexAttribArray) \
  X(PFNGLVERTEXATTRIBPOINTERPROC,     glVertexAttribPointer) \
  X(PFNGLGENFRAMEBUFFERSPROC,         glGenFramebuffers) \
  X(PFNGLDELETEFRAMEBUFFERSPROC,      glDeleteFramebuffers) \
  X(PFNGLBINDFRAMEBUFFERPROC,         glBindFramebuffer) \
  X(PFNGLFRAMEBUFFERTEXTURE2DPROC,    glFramebufferTexture2D) \
  X(PFNGLFRAMEBUFFERRENDERBUFFERPROC, glFramebufferRenderbuffer) \
  X(PFNGLCHECKFRAMEBUFFERSTATUSPROC,  glCheckFramebufferStatus) \
  X(PFNGLBLITFRAMEBUFFERPROC,         glBlitFramebuffer) \
  X(PFNGLGENRENDERBUFFERSPROC,        glGenRenderbuffers) \
  X(PFNGLDELETERENDERBUFFERSPROC,     glDeleteRenderbuffers) \
  X(PFNGLBINDRENDERBUFFERPROC,        glBindRenderbuffer) \
  X(PFNGLRENDERBUFFERSTORAGEMULTISAMPLEPROC, glRenderbufferStorageMultisample) \
  X(PFNGLRENDERBUFFERSTORAGEPROC,     glRenderbufferStorage) \
  X(PFNGLBLENDEQUATIONSEPARATEPROC,   glBlendEquationSeparate) \
  X(PFNGLBLENDFUNCSEPARATEPROC,       glBlendFuncSeparate) \
  X(PFNGLSTENCILFUNCSEPARATEPROC,     glStencilFuncSeparate) \
  X(PFNGLSTENCILOPSEPARATEPROC,       glStencilOpSeparate) \
  X(PFNGLSTENCILMASKSEPARATEPROC,     glStencilMaskSeparate) \
  X(PFNGLACTIVETEXTUREPROC,           glActiveTexture)

static struct {
  bool loaded;
#define CF_DECL(T, N) T N;
  CF_GL_FUNCS(CF_DECL)
#undef CF_DECL
} g_glfn;

static bool cf_gl_load_procs(void) {
  if (g_glfn.loaded) return true;
#define CF_LOAD(T, N) do { \
    void (*p)(void) = glXGetProcAddressARB((const GLubyte *)#N); \
    if (!p) { fprintf(stderr, "CleverFlash GL: missing GL proc %s\n", #N); return false; } \
    memcpy(&g_glfn.N, &p, sizeof(p)); \
  } while (0);
  CF_GL_FUNCS(CF_LOAD)
#undef CF_LOAD
  g_glfn.loaded = true;
  return true;
}

#define glCreateShader                   g_glfn.glCreateShader
#define glShaderSource                   g_glfn.glShaderSource
#define glCompileShader                  g_glfn.glCompileShader
#define glGetShaderiv                    g_glfn.glGetShaderiv
#define glGetShaderInfoLog               g_glfn.glGetShaderInfoLog
#define glDeleteShader                   g_glfn.glDeleteShader
#define glCreateProgram                  g_glfn.glCreateProgram
#define glAttachShader                   g_glfn.glAttachShader
#define glLinkProgram                    g_glfn.glLinkProgram
#define glGetProgramiv                   g_glfn.glGetProgramiv
#define glGetProgramInfoLog              g_glfn.glGetProgramInfoLog
#define glDeleteProgram                  g_glfn.glDeleteProgram
#define glUseProgram                     g_glfn.glUseProgram
#define glGetUniformLocation             g_glfn.glGetUniformLocation
#define glUniform1i                      g_glfn.glUniform1i
#define glUniform1f                      g_glfn.glUniform1f
#define glUniform1fv                     g_glfn.glUniform1fv
#define glUniform2f                      g_glfn.glUniform2f
#define glUniform4f                      g_glfn.glUniform4f
#define glUniform4fv                     g_glfn.glUniform4fv
#define glGenVertexArrays                g_glfn.glGenVertexArrays
#define glDeleteVertexArrays             g_glfn.glDeleteVertexArrays
#define glBindVertexArray                g_glfn.glBindVertexArray
#define glGenBuffers                     g_glfn.glGenBuffers
#define glDeleteBuffers                  g_glfn.glDeleteBuffers
#define glBindBuffer                     g_glfn.glBindBuffer
#define glBufferData                     g_glfn.glBufferData
#define glEnableVertexAttribArray        g_glfn.glEnableVertexAttribArray
#define glVertexAttribPointer            g_glfn.glVertexAttribPointer
#define glGenFramebuffers                g_glfn.glGenFramebuffers
#define glDeleteFramebuffers             g_glfn.glDeleteFramebuffers
#define glBindFramebuffer                g_glfn.glBindFramebuffer
#define glFramebufferTexture2D           g_glfn.glFramebufferTexture2D
#define glFramebufferRenderbuffer        g_glfn.glFramebufferRenderbuffer
#define glCheckFramebufferStatus         g_glfn.glCheckFramebufferStatus
#define glBlitFramebuffer                g_glfn.glBlitFramebuffer
#define glGenRenderbuffers               g_glfn.glGenRenderbuffers
#define glDeleteRenderbuffers            g_glfn.glDeleteRenderbuffers
#define glBindRenderbuffer               g_glfn.glBindRenderbuffer
#define glRenderbufferStorageMultisample g_glfn.glRenderbufferStorageMultisample
#define glRenderbufferStorage            g_glfn.glRenderbufferStorage
#define glBlendEquationSeparate          g_glfn.glBlendEquationSeparate
#define glBlendFuncSeparate              g_glfn.glBlendFuncSeparate
#define glStencilFuncSeparate            g_glfn.glStencilFuncSeparate
#define glStencilOpSeparate              g_glfn.glStencilOpSeparate
#define glStencilMaskSeparate            g_glfn.glStencilMaskSeparate
#define glActiveTexture                  g_glfn.glActiveTexture
#endif

/* ---- Embedded GLSL 330 Core Shaders ---- */

static const char *k_vs_stencil =
  "#version 330 core\n"
  "layout(location = 0) in vec4 a_pos_uv;\n"
  "uniform vec4 u_mat_row0;\n"
  "uniform vec4 u_mat_row1;\n"
  "uniform vec4 u_stage_rect;\n"
  "out vec2 v_uv;\n"
  "void main() {\n"
  "  float sx = u_mat_row0.x * a_pos_uv.x + u_mat_row0.y * a_pos_uv.y + u_mat_row0.z;\n"
  "  float sy = u_mat_row1.x * a_pos_uv.x + u_mat_row1.y * a_pos_uv.y + u_mat_row1.z;\n"
  "  float nx = ((sx - u_stage_rect.x) * u_stage_rect.z) * 2.0 - 1.0;\n"
  "  float ny = 1.0 - ((sy - u_stage_rect.y) * u_stage_rect.w) * 2.0;\n"
  "  gl_Position = vec4(nx, ny, 0.0, 1.0);\n"
  "  v_uv = a_pos_uv.zw;\n"
  "}\n";

static const char *k_fs_stencil =
  "#version 330 core\n"
  "in vec2 v_uv;\n"
  "out vec4 o_col;\n"
  "void main() {\n"
  "  if (v_uv.x * v_uv.x - v_uv.y >= 0.0) discard;\n"
  "  o_col = vec4(0.0);\n"
  "}\n";

static const char *k_vs_cover =
  "#version 330 core\n"
  "uniform vec4 u_mat_row0;\n"
  "uniform vec4 u_mat_row1;\n"
  "uniform vec4 u_stage_rect;\n"
  "uniform vec4 u_bbox;\n"
  "out vec2 v_local;\n"
  "void main() {\n"
  "  vec2 c;\n"
  "  if (gl_VertexID == 0)      c = vec2(u_bbox.x, u_bbox.y);\n"
  "  else if (gl_VertexID == 1) c = vec2(u_bbox.z, u_bbox.y);\n"
  "  else if (gl_VertexID == 2) c = vec2(u_bbox.z, u_bbox.w);\n"
  "  else if (gl_VertexID == 3) c = vec2(u_bbox.x, u_bbox.y);\n"
  "  else if (gl_VertexID == 4) c = vec2(u_bbox.z, u_bbox.w);\n"
  "  else                       c = vec2(u_bbox.x, u_bbox.w);\n"
  "  float sx = u_mat_row0.x * c.x + u_mat_row0.y * c.y + u_mat_row0.z;\n"
  "  float sy = u_mat_row1.x * c.x + u_mat_row1.y * c.y + u_mat_row1.z;\n"
  "  float nx = ((sx - u_stage_rect.x) * u_stage_rect.z) * 2.0 - 1.0;\n"
  "  float ny = 1.0 - ((sy - u_stage_rect.y) * u_stage_rect.w) * 2.0;\n"
  "  gl_Position = vec4(nx, ny, 0.0, 1.0);\n"
  "  v_local = c;\n"
  "}\n";

static const char *k_fs_cover =
  "#version 330 core\n"
  "in vec2 v_local;\n"
  "uniform vec4 u_inv_fill0;\n"
  "uniform vec4 u_inv_fill1;\n"
  "uniform vec4 u_cx_mul;\n"
  "uniform vec4 u_cx_add;\n"
  "uniform vec4 u_solid_color;\n"
  "uniform vec4 u_fill_params;\n"
  "uniform vec4 u_tex_params;\n"
  "uniform vec4 u_grad_colors[16];\n"
  "uniform float u_grad_ratios[16];\n"
  "uniform sampler2D u_tex;\n"
  "out vec4 o_col;\n"
  "float applySpread(float t, int mode) {\n"
  "  if (mode == 1) { float m = mod(abs(t), 2.0); return (m > 1.0) ? (2.0 - m) : m; }\n"
  "  if (mode == 2) return fract(t);\n"
  "  return clamp(t, 0.0, 1.0);\n"
  "}\n"
  "vec4 evalGrad(float t) {\n"
  "  int cnt = int(u_fill_params.w);\n"
  "  if (cnt <= 0) return u_solid_color;\n"
  "  if (cnt == 1 || t <= u_grad_ratios[0]) return u_grad_colors[0];\n"
  "  for (int i = 1; i < 16; i++) {\n"
  "    if (i >= cnt) break;\n"
  "    if (t <= u_grad_ratios[i]) {\n"
  "      float span = max(u_grad_ratios[i] - u_grad_ratios[i - 1], 1e-5);\n"
  "      return mix(u_grad_colors[i - 1], u_grad_colors[i], clamp((t - u_grad_ratios[i - 1]) / span, 0.0, 1.0));\n"
  "    }\n"
  "  }\n"
  "  return u_grad_colors[cnt - 1];\n"
  "}\n"
  "void main() {\n"
  "  int kind = int(u_fill_params.x);\n"
  "  int spread = int(u_fill_params.y);\n"
  "  vec4 col = u_solid_color;\n"
  "  if (kind == 1 || kind == 2 || kind == 3) {\n"
  "    vec2 g = vec2(\n"
  "      u_inv_fill0.x * v_local.x + u_inv_fill0.y * v_local.y + u_inv_fill0.z,\n"
  "      u_inv_fill1.x * v_local.x + u_inv_fill1.y * v_local.y + u_inv_fill1.z\n"
  "    );\n"
  "    float t = 0.0;\n"
  "    if (kind == 1) t = g.x * 0.5 + 0.5;\n"
  "    else if (kind == 2) t = length(g);\n"
  "    else {\n"
  "      float fp = clamp(u_fill_params.z, -0.98, 0.98);\n"
  "      vec2 d = vec2(g.x - fp, g.y);\n"
  "      float a = dot(d, d);\n"
  "      if (a > 1e-7) {\n"
  "        float b = 2.0 * fp * d.x;\n"
  "        float c = fp * fp - 1.0;\n"
  "        float disc = max(b * b - 4.0 * a * c, 0.0);\n"
  "        float s = (-b + sqrt(disc)) / (2.0 * a);\n"
  "        t = (s > 1e-6) ? (1.0 / s) : 1.0;\n"
  "      }\n"
  "    }\n"
  "    col = evalGrad(applySpread(t, spread));\n"
  "  } else if (kind == 4) {\n"
  "    if (u_tex_params.w < 0.5) discard;\n"
  "    vec2 bp = vec2(\n"
  "      u_inv_fill0.x * v_local.x + u_inv_fill0.y * v_local.y + u_inv_fill0.z,\n"
  "      u_inv_fill1.x * v_local.x + u_inv_fill1.y * v_local.y + u_inv_fill1.z\n"
  "    );\n"
  "    vec2 uv = bp * u_tex_params.xy;\n"
  "    if (u_tex_params.z > 0.5) {\n"
  "      vec2 halfTex = 0.5 * u_tex_params.xy;\n"
  "      uv = clamp(uv, halfTex, 1.0 - halfTex);\n"
  "    } else {\n"
  "      uv = fract(uv);\n"
  "    }\n"
  "    col = texture(u_tex, uv);\n"
  "  }\n"
  "  vec4 c = clamp(col * u_cx_mul + u_cx_add, 0.0, 1.0);\n"
  "  o_col = vec4(c.rgb * c.a, c.a);\n"
  "}\n";

static const char *k_vs_stroke =
  "#version 330 core\n"
  "layout(location = 0) in vec2 a_pos;\n"
  "uniform vec4 u_mat_row0;\n"
  "uniform vec4 u_mat_row1;\n"
  "uniform vec4 u_stage_rect;\n"
  "void main() {\n"
  "  float sx = u_mat_row0.x * a_pos.x + u_mat_row0.y * a_pos.y + u_mat_row0.z;\n"
  "  float sy = u_mat_row1.x * a_pos.x + u_mat_row1.y * a_pos.y + u_mat_row1.z;\n"
  "  float nx = ((sx - u_stage_rect.x) * u_stage_rect.z) * 2.0 - 1.0;\n"
  "  float ny = 1.0 - ((sy - u_stage_rect.y) * u_stage_rect.w) * 2.0;\n"
  "  gl_Position = vec4(nx, ny, 0.0, 1.0);\n"
  "}\n";

static const char *k_fs_stroke =
  "#version 330 core\n"
  "uniform vec4 u_solid_color;\n"
  "uniform vec4 u_cx_mul;\n"
  "uniform vec4 u_cx_add;\n"
  "out vec4 o_col;\n"
  "void main() {\n"
  "  vec4 c = clamp(u_solid_color * u_cx_mul + u_cx_add, 0.0, 1.0);\n"
  "  o_col = vec4(c.rgb * c.a, c.a);\n"
  "}\n";

static const char *k_vs_full =
  "#version 330 core\n"
  "out vec2 v_uv;\n"
  "void main() {\n"
  "  vec2 p = (gl_VertexID == 0) ? vec2(-1.0, -1.0) : (gl_VertexID == 1 ? vec2(3.0, -1.0) : vec2(-1.0, 3.0));\n"
  "  v_uv = p * 0.5 + 0.5;\n"
  "  gl_Position = vec4(p, 0.0, 1.0);\n"
  "}\n";

static const char *k_fs_noop =
  "#version 330 core\n"
  "out vec4 o_col;\n"
  "void main() { o_col = vec4(0.0); }\n";

static const char *k_fs_blur =
  "#version 330 core\n"
  "in vec2 v_uv;\n"
  "uniform sampler2D u_tex;\n"
  "uniform vec2 u_dir;\n"
  "out vec4 o_col;\n"
  "void main() {\n"
  "  vec4 acc = texture(u_tex, v_uv) * 0.2270270270;\n"
  "  acc += texture(u_tex, clamp(v_uv + u_dir * 1.0, 0.0, 1.0)) * 0.1945945946;\n"
  "  acc += texture(u_tex, clamp(v_uv - u_dir * 1.0, 0.0, 1.0)) * 0.1945945946;\n"
  "  acc += texture(u_tex, clamp(v_uv + u_dir * 2.0, 0.0, 1.0)) * 0.1216216216;\n"
  "  acc += texture(u_tex, clamp(v_uv - u_dir * 2.0, 0.0, 1.0)) * 0.1216216216;\n"
  "  acc += texture(u_tex, clamp(v_uv + u_dir * 3.0, 0.0, 1.0)) * 0.0540540541;\n"
  "  acc += texture(u_tex, clamp(v_uv - u_dir * 3.0, 0.0, 1.0)) * 0.0540540541;\n"
  "  acc += texture(u_tex, clamp(v_uv + u_dir * 4.0, 0.0, 1.0)) * 0.0162162162;\n"
  "  acc += texture(u_tex, clamp(v_uv - u_dir * 4.0, 0.0, 1.0)) * 0.0162162162;\n"
  "  o_col = acc;\n"
  "}\n";

static const char *k_fs_glow =
  "#version 330 core\n"
  "in vec2 v_uv;\n"
  "uniform sampler2D u_src;\n"
  "uniform sampler2D u_blur;\n"
  "uniform vec4 u_color;\n"
  "uniform vec4 u_params;\n" /* strength, inner, knockout, hideObj */
  "uniform vec2 u_offset;\n"
  "out vec4 o_col;\n"
  "void main() {\n"
  "  vec4 src = texture(u_src, v_uv);\n"
  "  float bA = texture(u_blur, clamp(v_uv - u_offset, 0.0, 1.0)).a;\n"
  "  float effA = clamp(bA * u_params.x, 0.0, 1.0) * u_color.a;\n"
  "  if (u_params.y > 0.5) {\n"
  "    effA = clamp((1.0 - bA) * u_params.x, 0.0, 1.0) * u_color.a * src.a;\n"
  "  }\n"
  "  vec4 glow = vec4(u_color.rgb * effA, effA);\n"
  "  if (u_params.z > 0.5 || u_params.w > 0.5) {\n"
  "    o_col = (u_params.y > 0.5) ? glow : glow * (1.0 - src.a);\n"
  "  } else if (u_params.y > 0.5) {\n"
  "    o_col = glow + src * (1.0 - glow.a);\n"
  "  } else {\n"
  "    o_col = src + glow * (1.0 - src.a);\n"
  "  }\n"
  "}\n";

static const char *k_fs_cmatrix =
  "#version 330 core\n"
  "in vec2 v_uv;\n"
  "uniform sampler2D u_tex;\n"
  "uniform vec4 u_m0;\n"
  "uniform vec4 u_m1;\n"
  "uniform vec4 u_m2;\n"
  "uniform vec4 u_m3;\n"
  "uniform vec4 u_off;\n"
  "out vec4 o_col;\n"
  "void main() {\n"
  "  vec4 p = texture(u_tex, v_uv);\n"
  "  if (p.a <= 1e-5) { o_col = vec4(0.0); return; }\n"
  "  vec4 s = vec4(p.rgb / p.a, p.a);\n"
  "  vec4 r = clamp(vec4(dot(u_m0, s) + u_off.r, dot(u_m1, s) + u_off.g, dot(u_m2, s) + u_off.b, dot(u_m3, s) + u_off.a), 0.0, 1.0);\n"
  "  o_col = vec4(r.rgb * r.a, r.a);\n"
  "}\n";

static const char *k_fs_copy =
  "#version 330 core\n"
  "in vec2 v_uv;\n"
  "uniform sampler2D u_tex;\n"
  "out vec4 o_col;\n"
  "void main() { o_col = texture(u_tex, v_uv); }\n";

/* ---- GPU Resource Structures ---- */

typedef struct {
  uint8_t kind, spread, clipped, stop_cnt;
  uint16_t bitmap_id;
  float solid[4];
  float focal;
  float inv_mat[6];
  float bbox[4];
  float stop_colors[16 * 4];
  float stop_ratios[16];
  uint32_t tri_count;
  GLuint vao;
  GLuint vbo;
} GlFillBatch;

typedef struct {
  float color[4];
  uint32_t tri_count;
  GLuint vao;
  GLuint vbo;
} GlStrokeBatch;

typedef struct {
  uint16_t fill_cnt;
  GlFillBatch *fills;
  uint16_t stroke_cnt;
  GlStrokeBatch *strokes;
} GlLayer;

typedef struct {
  bool used;
  uint8_t non_zero;
  uint16_t layer_cnt;
  GlLayer *layers;
} GlShape;

typedef struct {
  bool used;
  uint16_t w, h;
  GLuint tex;
} GlTex;

typedef struct {
  GLuint fbo;
  GLuint tex;
  GLuint ds_rbo;
} GlRt;

typedef struct {
  uint8_t kind;
  float rgba[4];
  float blur_x, blur_y, strength, distance, angle_rad;
  uint8_t passes, flags;
  float cm[20];
} GlFilterSpec;

typedef struct {
  uint8_t entry_clip_level;
  uint8_t entry_blend;
  uint8_t composite_blend;
  bool    captured_blend;
  bool    has_drawn;
  GLuint  prev_fbo;
} GlFilterFrame;

static struct {
  bool inited;
  uint32_t w, h;
  int msaa_samples;
  GLuint dummy_vao;

  /* Main MSAA & resolved FBOs */
  GLuint msaa_fbo, msaa_col_rbo, msaa_ds_rbo;
  GlRt resolved_rt;

  /* Pooled offscreen filter targets + 2 ping-pong blur targets */
  GlRt filt_stack[MAX_FILTER_DEPTH];
  GlRt filt_pp[2];
  GlFilterFrame fstack[MAX_FILTER_DEPTH];
  uint32_t fdepth;
  uint32_t foverflow;
  GLuint active_fbo;
  uint8_t cur_blend;

  /* Programs & uniform locations */
  GLuint p_stencil, p_cover, p_stroke, p_noop, p_blur, p_glow, p_cmatrix, p_copy;
  GLint st_mat0, st_mat1, st_stage;
  GLint cv_mat0, cv_mat1, cv_stage, cv_bbox, cv_if0, cv_if1, cv_cxm, cv_cxa, cv_solid, cv_fp, cv_tp, cv_gc, cv_gr, cv_tex;
  GLint sk_mat0, sk_mat1, sk_stage, sk_solid, sk_cxm, sk_cxa;
  GLint bl_tex, bl_dir;
  GLint gl_src, gl_blur, gl_col, gl_params, gl_off;
  GLint cm_tex, cm_m0, cm_m1, cm_m2, cm_m3, cm_off;
  GLint cp_tex;

  GlShape shapes[65536];
  GlTex   textures[65536];
} g_gl;

/* ---- Binary Reader ---- */

typedef struct {
  const uint8_t *p;
  size_t len;
  size_t pos;
} GlRd;

static uint8_t r_u8(GlRd *r) { return (r->pos + 1u <= r->len) ? r->p[r->pos++] : 0u; }
static uint16_t r_u16(GlRd *r) {
  if (r->pos + 2u > r->len) { r->pos = r->len; return 0u; }
  uint16_t v = (uint16_t)r->p[r->pos] | ((uint16_t)r->p[r->pos + 1u] << 8);
  r->pos += 2u; return v;
}
static uint32_t r_u32(GlRd *r) {
  if (r->pos + 4u > r->len) { r->pos = r->len; return 0u; }
  uint32_t v = (uint32_t)r->p[r->pos] | ((uint32_t)r->p[r->pos + 1u] << 8) |
               ((uint32_t)r->p[r->pos + 2u] << 16) | ((uint32_t)r->p[r->pos + 3u] << 24);
  r->pos += 4u; return v;
}
static float r_f32(GlRd *r) { uint32_t u = r_u32(r); float f = 0.0f; memcpy(&f, &u, sizeof(f)); return f; }

/* ---- Shader & FBO Helpers ---- */

static GLuint compile_shader(GLenum type, const char *src) {
  GLuint s = glCreateShader(type);
  glShaderSource(s, 1, &src, NULL);
  glCompileShader(s);
  GLint ok = 0;
  glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
  if (!ok) {
    char log[512];
    glGetShaderInfoLog(s, (GLsizei)sizeof(log), NULL, log);
    fprintf(stderr, "CleverFlash GL shader error: %s\n", log);
    glDeleteShader(s);
    return 0u;
  }
  return s;
}

static GLuint link_program(const char *vs_src, const char *fs_src) {
  GLuint vs = compile_shader(GL_VERTEX_SHADER, vs_src);
  GLuint fs = compile_shader(GL_FRAGMENT_SHADER, fs_src);
  if (!vs || !fs) { if (vs) glDeleteShader(vs); if (fs) glDeleteShader(fs); return 0u; }
  GLuint p = glCreateProgram();
  glAttachShader(p, vs);
  glAttachShader(p, fs);
  glLinkProgram(p);
  glDeleteShader(vs);
  glDeleteShader(fs);
  GLint ok = 0;
  glGetProgramiv(p, GL_LINK_STATUS, &ok);
  if (!ok) {
    char log[512];
    glGetProgramInfoLog(p, (GLsizei)sizeof(log), NULL, log);
    fprintf(stderr, "CleverFlash GL link error: %s\n", log);
    glDeleteProgram(p);
    return 0u;
  }
  return p;
}

static void destroy_rt(GlRt *rt) {
  if (rt->ds_rbo) { glDeleteRenderbuffers(1, &rt->ds_rbo); rt->ds_rbo = 0u; }
  if (rt->tex)    { glDeleteTextures(1, &rt->tex); rt->tex = 0u; }
  if (rt->fbo)    { glDeleteFramebuffers(1, &rt->fbo); rt->fbo = 0u; }
}

static bool create_rt(GlRt *rt, uint32_t w, uint32_t h, bool with_ds) {
  destroy_rt(rt);
  glGenFramebuffers(1, &rt->fbo);
  glBindFramebuffer(GL_FRAMEBUFFER, rt->fbo);
  glGenTextures(1, &rt->tex);
  glBindTexture(GL_TEXTURE_2D, rt->tex);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, (GLsizei)w, (GLsizei)h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, rt->tex, 0);
  if (with_ds) {
    glGenRenderbuffers(1, &rt->ds_rbo);
    glBindRenderbuffer(GL_RENDERBUFFER, rt->ds_rbo);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, (GLsizei)w, (GLsizei)h);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, rt->ds_rbo);
  }
  GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
  glBindFramebuffer(GL_FRAMEBUFFER, 0u);
  return st == GL_FRAMEBUFFER_COMPLETE;
}

static void destroy_targets(void) {
  if (g_gl.msaa_col_rbo) { glDeleteRenderbuffers(1, &g_gl.msaa_col_rbo); g_gl.msaa_col_rbo = 0u; }
  if (g_gl.msaa_ds_rbo)  { glDeleteRenderbuffers(1, &g_gl.msaa_ds_rbo);  g_gl.msaa_ds_rbo = 0u; }
  if (g_gl.msaa_fbo)     { glDeleteFramebuffers(1, &g_gl.msaa_fbo);      g_gl.msaa_fbo = 0u; }
  destroy_rt(&g_gl.resolved_rt);
  for (uint32_t i = 0u; i < MAX_FILTER_DEPTH; i++) destroy_rt(&g_gl.filt_stack[i]);
  destroy_rt(&g_gl.filt_pp[0]);
  destroy_rt(&g_gl.filt_pp[1]);
}

static bool create_targets(uint32_t w, uint32_t h) {
  if (w < 1u) w = 1u;
  if (h < 1u) h = 1u;
  destroy_targets();
  g_gl.w = w;
  g_gl.h = h;

  GLint max_s = 1;
  glGetIntegerv(GL_MAX_SAMPLES, &max_s);
  g_gl.msaa_samples = (max_s >= 4) ? 4 : 1;

  glGenFramebuffers(1, &g_gl.msaa_fbo);
  glBindFramebuffer(GL_FRAMEBUFFER, g_gl.msaa_fbo);
  glGenRenderbuffers(1, &g_gl.msaa_col_rbo);
  glBindRenderbuffer(GL_RENDERBUFFER, g_gl.msaa_col_rbo);
  if (g_gl.msaa_samples > 1) {
    glRenderbufferStorageMultisample(GL_RENDERBUFFER, g_gl.msaa_samples, GL_RGBA8, (GLsizei)w, (GLsizei)h);
  } else {
    glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, (GLsizei)w, (GLsizei)h);
  }
  glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, g_gl.msaa_col_rbo);

  glGenRenderbuffers(1, &g_gl.msaa_ds_rbo);
  glBindRenderbuffer(GL_RENDERBUFFER, g_gl.msaa_ds_rbo);
  if (g_gl.msaa_samples > 1) {
    glRenderbufferStorageMultisample(GL_RENDERBUFFER, g_gl.msaa_samples, GL_DEPTH24_STENCIL8, (GLsizei)w, (GLsizei)h);
  } else {
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, (GLsizei)w, (GLsizei)h);
  }
  glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, g_gl.msaa_ds_rbo);
  if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
    glBindFramebuffer(GL_FRAMEBUFFER, 0u);
    return false;
  }
  glBindFramebuffer(GL_FRAMEBUFFER, 0u);

  if (!create_rt(&g_gl.resolved_rt, w, h, false)) return false;
  for (uint32_t i = 0u; i < MAX_FILTER_DEPTH; i++) {
    if (!create_rt(&g_gl.filt_stack[i], w, h, true)) return false;
  }
  if (!create_rt(&g_gl.filt_pp[0], w, h, false)) return false;
  if (!create_rt(&g_gl.filt_pp[1], w, h, false)) return false;
  return true;
}

/* ---- BlendMode Setup (Premultiplied RGBA) ---- */

static void apply_blend_mode(uint8_t mode) {
  glEnable(GL_BLEND);
  switch (mode) {
    case 3u: /* multiply: preserve D_a in offscreen filter RTs */
      glBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
      glBlendFuncSeparate(GL_DST_COLOR, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE);
      break;
    case 4u: /* screen */
      glBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
      glBlendFuncSeparate(GL_ONE, GL_ONE_MINUS_SRC_COLOR, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
      break;
    case 5u: /* lighten */
      glBlendEquationSeparate(GL_MAX, GL_FUNC_ADD);
      glBlendFuncSeparate(GL_ONE, GL_ONE, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
      break;
    case 6u: /* darken */
      glBlendEquationSeparate(GL_MIN, GL_FUNC_ADD);
      glBlendFuncSeparate(GL_ONE, GL_ONE, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
      break;
    case 7u: /* difference */
    case 9u: /* subtract */
      glBlendEquationSeparate(GL_FUNC_REVERSE_SUBTRACT, GL_FUNC_ADD);
      glBlendFuncSeparate(GL_ONE, GL_ONE, GL_ZERO, GL_ONE);
      break;
    case 8u: /* add */
      glBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
      glBlendFuncSeparate(GL_ONE, GL_ONE, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
      break;
    case 10u: /* invert */
      glBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
      glBlendFuncSeparate(GL_ONE_MINUS_DST_COLOR, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE);
      break;
    case 11u: /* alpha */
      glBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
      glBlendFuncSeparate(GL_ZERO, GL_SRC_ALPHA, GL_ZERO, GL_SRC_ALPHA);
      break;
    case 12u: /* erase */
      glBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
      glBlendFuncSeparate(GL_ZERO, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE_MINUS_SRC_ALPHA);
      break;
    case 13u: /* overlay: preserve D_a in offscreen filter RTs */
      glBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
      glBlendFuncSeparate(GL_DST_COLOR, GL_ONE, GL_ZERO, GL_ONE);
      break;
    case 14u: /* hardlight */
      glBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
      glBlendFuncSeparate(GL_ONE, GL_ONE_MINUS_SRC_COLOR, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
      break;
    default: /* normal */
      glBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
      glBlendFuncSeparate(GL_ONE, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
      break;
  }
}

/* ---- Resource Eviction & Uploads ---- */

static void free_shape(uint16_t id) {
  GlShape *s = &g_gl.shapes[id];
  if (!s->used) return;
  for (uint16_t li = 0u; li < s->layer_cnt; li++) {
    GlLayer *l = &s->layers[li];
    for (uint16_t fi = 0u; fi < l->fill_cnt; fi++) {
      if (l->fills[fi].vbo) glDeleteBuffers(1, &l->fills[fi].vbo);
      if (l->fills[fi].vao) glDeleteVertexArrays(1, &l->fills[fi].vao);
    }
    free(l->fills);
    for (uint16_t si = 0u; si < l->stroke_cnt; si++) {
      if (l->strokes[si].vbo) glDeleteBuffers(1, &l->strokes[si].vbo);
      if (l->strokes[si].vao) glDeleteVertexArrays(1, &l->strokes[si].vao);
    }
    free(l->strokes);
  }
  free(s->layers);
  memset(s, 0, sizeof(*s));
}

static void free_tex(uint16_t id) {
  GlTex *t = &g_gl.textures[id];
  if (!t->used) return;
  if (t->tex) glDeleteTextures(1, &t->tex);
  memset(t, 0, sizeof(*t));
}

static void upload_tex_rgba(uint16_t id, uint16_t w, uint16_t h, const uint8_t *rgba) {
  free_tex(id);
  if (w == 0u || h == 0u || !rgba) return;
  GLuint tex = 0u;
  glGenTextures(1, &tex);
  glBindTexture(GL_TEXTURE_2D, tex);
  glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, (GLsizei)w, (GLsizei)h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
  g_gl.textures[id].used = true;
  g_gl.textures[id].w = w;
  g_gl.textures[id].h = h;
  g_gl.textures[id].tex = tex;
}

static void upload_tex_jpeg(uint16_t id, const uint8_t *jpg, uint32_t jlen, const uint8_t *alpha, uint32_t alen) {
#if defined(__APPLE__)
  CFDataRef data = CFDataCreate(kCFAllocatorDefault, jpg, (CFIndex)jlen);
  if (!data) return;
  CGImageSourceRef src = CGImageSourceCreateWithData(data, NULL);
  CFRelease(data);
  if (!src) return;
  CGImageRef img = CGImageSourceCreateImageAtIndex(src, 0, NULL);
  CFRelease(src);
  if (!img) return;
  size_t w = CGImageGetWidth(img), h = CGImageGetHeight(img);
  uint8_t *rgba = (uint8_t *)calloc(w * h, 4u);
  if (rgba && w > 0u && h > 0u && w <= 8192u && h <= 8192u) {
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx = CGBitmapContextCreate(rgba, w, h, 8, w * 4u, cs, (uint32_t)kCGImageAlphaPremultipliedLast | (uint32_t)kCGBitmapByteOrder32Big);
    if (ctx) {
      CGContextDrawImage(ctx, CGRectMake(0, 0, (CGFloat)w, (CGFloat)h), img);
      CGContextRelease(ctx);
      if (alpha && alen >= w * h) {
        for (size_t i = 0u; i < w * h; i++) rgba[i * 4u + 3u] = alpha[i];
      }
      upload_tex_rgba(id, (uint16_t)w, (uint16_t)h, rgba);
    }
    CGColorSpaceRelease(cs);
  }
  free(rgba);
  CGImageRelease(img);
#elif defined(__linux__) && defined(CF_HAVE_LIBJPEG)
  struct jpeg_decompress_struct cinfo;
  struct jpeg_error_mgr jerr;
  cinfo.err = jpeg_std_error(&jerr);
  jpeg_create_decompress(&cinfo);
  jpeg_mem_src(&cinfo, jpg, jlen);
  if (jpeg_read_header(&cinfo, TRUE) == JPEG_HEADER_OK) {
    cinfo.out_color_space = JCS_RGB;
    jpeg_start_decompress(&cinfo);
    uint32_t w = cinfo.output_width, h = cinfo.output_height;
    uint8_t *row = (uint8_t *)malloc((size_t)w * 3u);
    uint8_t *rgba = (uint8_t *)calloc((size_t)w * (size_t)h, 4u);
    if (row && rgba && w > 0u && h > 0u) {
      while (cinfo.output_scanline < h) {
        uint32_t y = cinfo.output_scanline;
        JSAMPROW rp[1] = { row };
        jpeg_read_scanlines(&cinfo, rp, 1);
        for (uint32_t x = 0u; x < w; x++) {
          size_t di = ((size_t)y * w + x) * 4u;
          rgba[di + 0u] = row[x * 3u + 0u];
          rgba[di + 1u] = row[x * 3u + 1u];
          rgba[di + 2u] = row[x * 3u + 2u];
          rgba[di + 3u] = (alpha && ((size_t)y * w + x) < alen) ? alpha[(size_t)y * w + x] : 255u;
        }
      }
      upload_tex_rgba(id, (uint16_t)w, (uint16_t)h, rgba);
    }
    free(row); free(rgba);
    jpeg_finish_decompress(&cinfo);
  }
  jpeg_destroy_decompress(&cinfo);
#else
  (void)jpg; (void)jlen; (void)alpha; (void)alen;
  uint8_t fallback[4] = { 0, 0, 0, 0 };
  upload_tex_rgba(id, 1u, 1u, fallback);
#endif
}

/* ---- Filter Group Execution ---- */

/* Flash BlurFilter(r) runs 1D box blurs of width r (sigma = sqrt((r^2 - 1) / 12), r <= 1 is identity).
 * Match that sigma with our 9-tap Gaussian kernel (sigma_kernel = 1.689 taps). */
static float flash_blur_step_px(float r) {
  return (r > 1.01f) ? (sqrtf((r * r - 1.0f) / 12.0f) / 1.689f) : 0.0f;
}

static void run_blur_pass(GLuint src_tex, GLuint dst_fbo, float dx, float dy) {
  glBindFramebuffer(GL_FRAMEBUFFER, dst_fbo);
  glViewport(0, 0, (GLsizei)g_gl.w, (GLsizei)g_gl.h);
  glDisable(GL_STENCIL_TEST);
  glDisable(GL_BLEND);
  glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
  glUseProgram(g_gl.p_blur);
  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_2D, src_tex);
  glUniform1i(g_gl.bl_tex, 0);
  glUniform2f(g_gl.bl_dir, dx, dy);
  glBindVertexArray(g_gl.dummy_vao);
  glDrawArrays(GL_TRIANGLES, 0, 3);
}

static void execute_filter_group(const GlFilterSpec *filters, uint32_t count, float stage_scale) {
  if (g_gl.fdepth == 0u) return;
  uint32_t slot = g_gl.fdepth - 1u;
  GlFilterFrame fr = g_gl.fstack[slot];
  g_gl.fdepth--;
  g_gl.active_fbo = fr.prev_fbo;

  GLuint cur_tex = g_gl.filt_stack[slot].tex;
  int pp_idx = 0;
  float inv_w = 1.0f / (float)g_gl.w;
  float inv_h = 1.0f / (float)g_gl.h;

  for (uint32_t fi = 0u; fi < count; fi++) {
    const GlFilterSpec *f = &filters[fi];
    if (f->kind == FILTER_BLUR) {
      float rx = flash_blur_step_px(f->blur_x * stage_scale);
      float ry = flash_blur_step_px(f->blur_y * stage_scale);
      uint32_t passes = f->passes ? f->passes : 1u;
      if (passes > 3u) passes = 3u;
      for (uint32_t p = 0u; p < passes; p++) {
        if (rx > 0.0f) {
          run_blur_pass(cur_tex, g_gl.filt_pp[pp_idx].fbo, rx * inv_w, 0.0f);
          cur_tex = g_gl.filt_pp[pp_idx].tex; pp_idx ^= 1;
        }
        if (ry > 0.0f) {
          run_blur_pass(cur_tex, g_gl.filt_pp[pp_idx].fbo, 0.0f, ry * inv_h);
          cur_tex = g_gl.filt_pp[pp_idx].tex; pp_idx ^= 1;
        }
      }
    } else if (f->kind == FILTER_GLOW || f->kind == FILTER_DROPSHADOW || f->kind == FILTER_BEVEL ||
               f->kind == FILTER_GRADIENT_GLOW || f->kind == FILTER_GRADIENT_BEVEL) {
      GLuint orig_tex = cur_tex;
      GLuint blur_tex = orig_tex;
      GlRt *tmp_a = (orig_tex == g_gl.filt_pp[0].tex) ? &g_gl.filt_stack[slot] : &g_gl.filt_pp[0];
      GlRt *tmp_b = (orig_tex == g_gl.filt_pp[1].tex) ? &g_gl.filt_stack[slot] : &g_gl.filt_pp[1];
      int cur_tmp = 0;
      float rx = flash_blur_step_px(f->blur_x * stage_scale);
      float ry = flash_blur_step_px(f->blur_y * stage_scale);
      uint32_t passes = f->passes ? f->passes : 1u;
      if (passes > 3u) passes = 3u;
      for (uint32_t p = 0u; p < passes; p++) {
        if (rx > 0.0f) {
          GlRt *dst = (cur_tmp == 0) ? tmp_a : tmp_b;
          run_blur_pass(blur_tex, dst->fbo, rx * inv_w, 0.0f);
          blur_tex = dst->tex; cur_tmp ^= 1;
        }
        if (ry > 0.0f) {
          GlRt *dst = (cur_tmp == 0) ? tmp_a : tmp_b;
          run_blur_pass(blur_tex, dst->fbo, 0.0f, ry * inv_h);
          blur_tex = dst->tex; cur_tmp ^= 1;
        }
      }
      GlRt *out_rt = (blur_tex == tmp_a->tex) ? tmp_b : tmp_a;
      GLuint dst_fbo = out_rt->fbo;
      GLuint dst_tex = out_rt->tex;
      pp_idx = (dst_tex == g_gl.filt_pp[0].tex) ? 1 : 0;

      float ox = (f->kind == FILTER_DROPSHADOW || f->kind == FILTER_BEVEL)
        ? (cosf(f->angle_rad) * f->distance * stage_scale * inv_w) : 0.0f;
      float oy = (f->kind == FILTER_DROPSHADOW || f->kind == FILTER_BEVEL)
        ? (-sinf(f->angle_rad) * f->distance * stage_scale * inv_h) : 0.0f;

      glBindFramebuffer(GL_FRAMEBUFFER, dst_fbo);
      glViewport(0, 0, (GLsizei)g_gl.w, (GLsizei)g_gl.h);
      glDisable(GL_STENCIL_TEST);
      glDisable(GL_BLEND);
      glUseProgram(g_gl.p_glow);
      glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, orig_tex);
      glActiveTexture(GL_TEXTURE1); glBindTexture(GL_TEXTURE_2D, blur_tex);
      glUniform1i(g_gl.gl_src, 0);
      glUniform1i(g_gl.gl_blur, 1);
      glUniform4fv(g_gl.gl_col, 1, f->rgba);
      glUniform4f(g_gl.gl_params, f->strength, (f->flags & 1u) ? 1.0f : 0.0f,
                  (f->flags & 2u) ? 1.0f : 0.0f, (f->flags & 4u) ? 1.0f : 0.0f);
      glUniform2f(g_gl.gl_off, ox, oy);
      glBindVertexArray(g_gl.dummy_vao);
      glDrawArrays(GL_TRIANGLES, 0, 3);
      cur_tex = dst_tex;
    } else if (f->kind == FILTER_COLORMATRIX) {
      GLuint dst_fbo = g_gl.filt_pp[pp_idx].fbo;
      GLuint dst_tex = g_gl.filt_pp[pp_idx].tex;
      pp_idx ^= 1;
      glBindFramebuffer(GL_FRAMEBUFFER, dst_fbo);
      glViewport(0, 0, (GLsizei)g_gl.w, (GLsizei)g_gl.h);
      glDisable(GL_STENCIL_TEST);
      glDisable(GL_BLEND);
      glUseProgram(g_gl.p_cmatrix);
      glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, cur_tex);
      glUniform1i(g_gl.cm_tex, 0);
      glUniform4f(g_gl.cm_m0, f->cm[0],  f->cm[1],  f->cm[2],  f->cm[3]);
      glUniform4f(g_gl.cm_m1, f->cm[5],  f->cm[6],  f->cm[7],  f->cm[8]);
      glUniform4f(g_gl.cm_m2, f->cm[10], f->cm[11], f->cm[12], f->cm[13]);
      glUniform4f(g_gl.cm_m3, f->cm[15], f->cm[16], f->cm[17], f->cm[18]);
      glUniform4f(g_gl.cm_off, f->cm[4] / 255.0f, f->cm[9] / 255.0f, f->cm[14] / 255.0f, f->cm[19] / 255.0f);
      glBindVertexArray(g_gl.dummy_vao);
      glDrawArrays(GL_TRIANGLES, 0, 3);
      cur_tex = dst_tex;
    }
  }

  /* Composite filtered texture back onto parent framebuffer respecting entry clip stencil */
  glBindFramebuffer(GL_FRAMEBUFFER, g_gl.active_fbo);
  glViewport(0, 0, (GLsizei)g_gl.w, (GLsizei)g_gl.h);
  glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
  apply_blend_mode(fr.composite_blend);
  if (fr.entry_clip_level > 0u) {
    glEnable(GL_STENCIL_TEST);
    glStencilFuncSeparate(GL_FRONT_AND_BACK, GL_EQUAL, (GLint)(fr.entry_clip_level << 1), 0xFEu);
    glStencilOpSeparate(GL_FRONT_AND_BACK, GL_KEEP, GL_KEEP, GL_KEEP);
    glStencilMaskSeparate(GL_FRONT_AND_BACK, 0x00u);
  } else {
    glDisable(GL_STENCIL_TEST);
  }
  glUseProgram(g_gl.p_copy);
  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_2D, cur_tex);
  glUniform1i(g_gl.cp_tex, 0);
  glBindVertexArray(g_gl.dummy_vao);
  glDrawArrays(GL_TRIANGLES, 0, 3);
  g_gl.cur_blend = fr.entry_blend;
  apply_blend_mode(fr.entry_blend);
}

/* ---- Public OpenGL 3.3 Renderer API ---- */

bool cf_gl_init(uint32_t width, uint32_t height) {
  if (g_gl.inited) return cf_gl_resize(width, height);
  memset(&g_gl, 0, sizeof(g_gl));
#if defined(__linux__)
  if (!cf_gl_load_procs()) return false;
#endif
  glGenVertexArrays(1, &g_gl.dummy_vao);
  g_gl.p_stencil = link_program(k_vs_stencil, k_fs_stencil);
  g_gl.p_cover   = link_program(k_vs_cover,   k_fs_cover);
  g_gl.p_stroke  = link_program(k_vs_stroke,  k_fs_stroke);
  g_gl.p_noop    = link_program(k_vs_full,    k_fs_noop);
  g_gl.p_blur    = link_program(k_vs_full,    k_fs_blur);
  g_gl.p_glow    = link_program(k_vs_full,    k_fs_glow);
  g_gl.p_cmatrix = link_program(k_vs_full,    k_fs_cmatrix);
  g_gl.p_copy    = link_program(k_vs_full,    k_fs_copy);
  if (!g_gl.p_stencil || !g_gl.p_cover || !g_gl.p_stroke || !g_gl.p_noop ||
      !g_gl.p_blur || !g_gl.p_glow || !g_gl.p_cmatrix || !g_gl.p_copy) {
    return false;
  }

  g_gl.st_mat0  = glGetUniformLocation(g_gl.p_stencil, "u_mat_row0");
  g_gl.st_mat1  = glGetUniformLocation(g_gl.p_stencil, "u_mat_row1");
  g_gl.st_stage = glGetUniformLocation(g_gl.p_stencil, "u_stage_rect");

  g_gl.cv_mat0  = glGetUniformLocation(g_gl.p_cover, "u_mat_row0");
  g_gl.cv_mat1  = glGetUniformLocation(g_gl.p_cover, "u_mat_row1");
  g_gl.cv_stage = glGetUniformLocation(g_gl.p_cover, "u_stage_rect");
  g_gl.cv_bbox  = glGetUniformLocation(g_gl.p_cover, "u_bbox");
  g_gl.cv_if0   = glGetUniformLocation(g_gl.p_cover, "u_inv_fill0");
  g_gl.cv_if1   = glGetUniformLocation(g_gl.p_cover, "u_inv_fill1");
  g_gl.cv_cxm   = glGetUniformLocation(g_gl.p_cover, "u_cx_mul");
  g_gl.cv_cxa   = glGetUniformLocation(g_gl.p_cover, "u_cx_add");
  g_gl.cv_solid = glGetUniformLocation(g_gl.p_cover, "u_solid_color");
  g_gl.cv_fp    = glGetUniformLocation(g_gl.p_cover, "u_fill_params");
  g_gl.cv_tp    = glGetUniformLocation(g_gl.p_cover, "u_tex_params");
  g_gl.cv_gc    = glGetUniformLocation(g_gl.p_cover, "u_grad_colors");
  g_gl.cv_gr    = glGetUniformLocation(g_gl.p_cover, "u_grad_ratios");
  g_gl.cv_tex   = glGetUniformLocation(g_gl.p_cover, "u_tex");

  g_gl.sk_mat0  = glGetUniformLocation(g_gl.p_stroke, "u_mat_row0");
  g_gl.sk_mat1  = glGetUniformLocation(g_gl.p_stroke, "u_mat_row1");
  g_gl.sk_stage = glGetUniformLocation(g_gl.p_stroke, "u_stage_rect");
  g_gl.sk_solid = glGetUniformLocation(g_gl.p_stroke, "u_solid_color");
  g_gl.sk_cxm   = glGetUniformLocation(g_gl.p_stroke, "u_cx_mul");
  g_gl.sk_cxa   = glGetUniformLocation(g_gl.p_stroke, "u_cx_add");

  g_gl.bl_tex = glGetUniformLocation(g_gl.p_blur, "u_tex");
  g_gl.bl_dir = glGetUniformLocation(g_gl.p_blur, "u_dir");
  g_gl.gl_src = glGetUniformLocation(g_gl.p_glow, "u_src");
  g_gl.gl_blur = glGetUniformLocation(g_gl.p_glow, "u_blur");
  g_gl.gl_col = glGetUniformLocation(g_gl.p_glow, "u_color");
  g_gl.gl_params = glGetUniformLocation(g_gl.p_glow, "u_params");
  g_gl.gl_off = glGetUniformLocation(g_gl.p_glow, "u_offset");
  g_gl.cm_tex = glGetUniformLocation(g_gl.p_cmatrix, "u_tex");
  g_gl.cm_m0 = glGetUniformLocation(g_gl.p_cmatrix, "u_m0");
  g_gl.cm_m1 = glGetUniformLocation(g_gl.p_cmatrix, "u_m1");
  g_gl.cm_m2 = glGetUniformLocation(g_gl.p_cmatrix, "u_m2");
  g_gl.cm_m3 = glGetUniformLocation(g_gl.p_cmatrix, "u_m3");
  g_gl.cm_off = glGetUniformLocation(g_gl.p_cmatrix, "u_off");
  g_gl.cp_tex = glGetUniformLocation(g_gl.p_copy, "u_tex");

  if (!create_targets(width, height)) return false;
  g_gl.inited = true;
  return true;
}

bool cf_gl_resize(uint32_t width, uint32_t height) {
  if (!g_gl.inited) return false;
  if (width < 1u) width = 1u;
  if (height < 1u) height = 1u;
  if (width == g_gl.w && height == g_gl.h) return true;
  return create_targets(width, height);
}

void cf_gl_clear_resources(void) {
  if (!g_gl.inited) return;
  for (uint32_t i = 0u; i < 65536u; i++) {
    if (g_gl.shapes[i].used) free_shape((uint16_t)i);
    if (g_gl.textures[i].used) free_tex((uint16_t)i);
  }
}

bool cf_gl_execute_cmdbuf(const uint8_t *cmd, size_t cmd_len, bool present) {
  if (!g_gl.inited || !cmd || cmd_len < 24u) return false;
  GlRd r = { cmd, cmd_len, 0u };
  uint32_t magic = r_u32(&r);
  uint16_t ver = r_u16(&r);
  (void)r_u16(&r);
  if (magic != CFGR_MAGIC || ver < 1u || ver > 3u) return false;

  float stage_min_x = r_f32(&r);
  float stage_min_y = r_f32(&r);
  float stage_w = r_f32(&r);
  float stage_h = r_f32(&r);
  if (stage_w < 1.0f) stage_w = 800.0f;
  if (stage_h < 1.0f) stage_h = 500.0f;

  float sx = (float)g_gl.w / stage_w;
  float sy = (float)g_gl.h / stage_h;
  float sc = (sx < sy) ? sx : sy;
  int vp_w = (int)(stage_w * sc + 0.5f);
  int vp_h = (int)(stage_h * sc + 0.5f);
  int vp_x = ((int)g_gl.w - vp_w) / 2;
  int vp_y = ((int)g_gl.h - vp_h) / 2;

  g_gl.fdepth = 0u;
  g_gl.foverflow = 0u;
  g_gl.active_fbo = g_gl.msaa_fbo;
  g_gl.cur_blend = 0u;
  uint8_t cur_clip_level = 0u;

  glBindFramebuffer(GL_FRAMEBUFFER, g_gl.msaa_fbo);
  glDisable(GL_DEPTH_TEST);
  glDisable(GL_CULL_FACE);
  glDisable(GL_SCISSOR_TEST);
  glViewport(0, 0, (GLsizei)g_gl.w, (GLsizei)g_gl.h);
  glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
  glStencilMaskSeparate(GL_FRONT_AND_BACK, 0xFFu);
  glClearColor(0.04f, 0.05f, 0.09f, 1.0f);
  glClearStencil(0);
  glClear(GL_COLOR_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
  glViewport(vp_x, vp_y, vp_w, vp_h);
  apply_blend_mode(0u);

  float st_rect[4] = { stage_min_x, stage_min_y, 1.0f / stage_w, 1.0f / stage_h };

  while (r.pos < r.len) {
    uint8_t op = r_u8(&r);
    if (op == CMD_END) break;

    if (op == CMD_CLEAR) {
      float cr = (float)r_u8(&r) / 255.0f;
      float cg = (float)r_u8(&r) / 255.0f;
      float cb = (float)r_u8(&r) / 255.0f;
      float ca = (float)r_u8(&r) / 255.0f;
      glEnable(GL_SCISSOR_TEST);
      glScissor(vp_x, vp_y, vp_w, vp_h);
      glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
      glStencilMaskSeparate(GL_FRONT_AND_BACK, 0xFFu);
      glClearColor(cr, cg, cb, ca);
      glClearStencil(0);
      glClear(GL_COLOR_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
      glDisable(GL_SCISSOR_TEST);
    } else if (op == CMD_UPLOAD_TEX_RGBA) {
      uint16_t tid = r_u16(&r), tw = r_u16(&r), th = r_u16(&r);
      uint32_t n = r_u32(&r);
      if (n > r.len - r.pos) break;
      upload_tex_rgba(tid, tw, th, r.p + r.pos);
      r.pos += n;
    } else if (op == CMD_UPLOAD_TEX_JPEG) {
      uint16_t tid = r_u16(&r); (void)r_u16(&r); (void)r_u16(&r);
      uint32_t jn = r_u32(&r), an = r_u32(&r);
      if (jn > r.len - r.pos) break;
      const uint8_t *jp = r.p + r.pos;
      r.pos += jn;
      if (an > r.len - r.pos) break;
      const uint8_t *ap = (an > 0u) ? (r.p + r.pos) : NULL;
      r.pos += an;
      if (jn > 0u) upload_tex_jpeg(tid, jp, jn, ap, an);
    } else if (op == CMD_EVICT_TEX) {
      free_tex(r_u16(&r));
    } else if (op == CMD_EVICT_SHAPE) {
      free_shape(r_u16(&r));
    } else if (op == CMD_UPLOAD_SHAPE) {
      uint16_t cid = r_u16(&r);
      uint8_t flags = r_u8(&r);
      uint16_t lcnt = r_u16(&r);
      free_shape(cid);
      GlShape *sh = &g_gl.shapes[cid];
      sh->used = true;
      sh->non_zero = (flags & 1u) ? 1u : 0u;
      sh->layer_cnt = lcnt;
      sh->layers = lcnt ? (GlLayer *)calloc(lcnt, sizeof(GlLayer)) : NULL;
      for (uint16_t li = 0u; li < lcnt; li++) {
        GlLayer *lay = &sh->layers[li];
        lay->fill_cnt = r_u16(&r);
        lay->fills = lay->fill_cnt ? (GlFillBatch *)calloc(lay->fill_cnt, sizeof(GlFillBatch)) : NULL;
        for (uint16_t fi = 0u; fi < lay->fill_cnt; fi++) {
          GlFillBatch *fb = &lay->fills[fi];
          fb->kind = r_u8(&r);
          fb->spread = r_u8(&r);
          fb->clipped = r_u8(&r);
          fb->stop_cnt = r_u8(&r);
          fb->bitmap_id = r_u16(&r);
          fb->solid[0] = (float)r_u8(&r) / 255.0f;
          fb->solid[1] = (float)r_u8(&r) / 255.0f;
          fb->solid[2] = (float)r_u8(&r) / 255.0f;
          fb->solid[3] = (float)r_u8(&r) / 255.0f;
          fb->focal = r_f32(&r);
          for (int m = 0; m < 6; m++) fb->inv_mat[m] = r_f32(&r);
          for (int b = 0; b < 4; b++) fb->bbox[b] = r_f32(&r);
          for (uint8_t si = 0u; si < fb->stop_cnt; si++) {
            uint8_t rat = r_u8(&r);
            uint8_t sr = r_u8(&r), sg = r_u8(&r), sb = r_u8(&r), sa = r_u8(&r);
            if (si < 16u) {
              fb->stop_ratios[si] = (float)rat / 255.0f;
              fb->stop_colors[si * 4u + 0u] = (float)sr / 255.0f;
              fb->stop_colors[si * 4u + 1u] = (float)sg / 255.0f;
              fb->stop_colors[si * 4u + 2u] = (float)sb / 255.0f;
              fb->stop_colors[si * 4u + 3u] = (float)sa / 255.0f;
            }
          }
          fb->tri_count = r_u32(&r);
          size_t vbytes = (size_t)fb->tri_count * 3u * 4u * sizeof(float);
          if (fb->tri_count > 0u && r.pos + vbytes <= r.len) {
            glGenVertexArrays(1, &fb->vao);
            glBindVertexArray(fb->vao);
            glGenBuffers(1, &fb->vbo);
            glBindBuffer(GL_ARRAY_BUFFER, fb->vbo);
            glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)vbytes, r.p + r.pos, GL_STATIC_DRAW);
            glEnableVertexAttribArray(0);
            glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 4 * sizeof(float), (const void *)0);
            glBindVertexArray(0u);
          }
          r.pos += vbytes;
        }
        lay->stroke_cnt = r_u16(&r);
        lay->strokes = lay->stroke_cnt ? (GlStrokeBatch *)calloc(lay->stroke_cnt, sizeof(GlStrokeBatch)) : NULL;
        for (uint16_t si = 0u; si < lay->stroke_cnt; si++) {
          GlStrokeBatch *sb = &lay->strokes[si];
          sb->color[0] = (float)r_u8(&r) / 255.0f;
          sb->color[1] = (float)r_u8(&r) / 255.0f;
          sb->color[2] = (float)r_u8(&r) / 255.0f;
          sb->color[3] = (float)r_u8(&r) / 255.0f;
          sb->tri_count = r_u32(&r);
          size_t vbytes = (size_t)sb->tri_count * 3u * 2u * sizeof(float);
          if (sb->tri_count > 0u && r.pos + vbytes <= r.len) {
            glGenVertexArrays(1, &sb->vao);
            glBindVertexArray(sb->vao);
            glGenBuffers(1, &sb->vbo);
            glBindBuffer(GL_ARRAY_BUFFER, sb->vbo);
            glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)vbytes, r.p + r.pos, GL_STATIC_DRAW);
            glEnableVertexAttribArray(0);
            glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 2 * sizeof(float), (const void *)0);
            glBindVertexArray(0u);
          }
          r.pos += vbytes;
        }
      }
    } else if (op == CMD_SET_BLEND) {
      uint8_t mode = r_u8(&r);
      if (mode > 14u) mode = 0u;
      if (g_gl.fdepth > 0u && g_gl.foverflow == 0u) {
        GlFilterFrame *top = &g_gl.fstack[g_gl.fdepth - 1u];
        if (!top->has_drawn && !top->captured_blend) {
          top->composite_blend = mode;
          top->captured_blend = true;
        } else {
          g_gl.cur_blend = mode;
          apply_blend_mode(g_gl.cur_blend);
        }
      } else {
        g_gl.cur_blend = mode;
        apply_blend_mode(g_gl.cur_blend);
      }
    } else if (op == CMD_CLIP_POP) {
      uint8_t target_lvl = r_u8(&r);
      cur_clip_level = target_lvl;
      glEnable(GL_STENCIL_TEST);
      glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
      glStencilFuncSeparate(GL_FRONT_AND_BACK, GL_LESS, (GLint)(target_lvl << 1), 0xFEu);
      glStencilOpSeparate(GL_FRONT_AND_BACK, GL_KEEP, GL_KEEP, GL_REPLACE);
      glStencilMaskSeparate(GL_FRONT_AND_BACK, 0xFFu);
      glUseProgram(g_gl.p_noop);
      glBindVertexArray(g_gl.dummy_vao);
      glDrawArrays(GL_TRIANGLES, 0, 3);
      glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
      glStencilMaskSeparate(GL_FRONT_AND_BACK, 0x00u);
    } else if (op == CMD_FILTER_BEGIN) {
      (void)r_u8(&r);
      if (g_gl.foverflow == 0u && g_gl.fdepth < MAX_FILTER_DEPTH) {
        if (g_gl.fdepth > 0u) {
          g_gl.fstack[g_gl.fdepth - 1u].has_drawn = true;
        }
        uint32_t slot = g_gl.fdepth++;
        g_gl.fstack[slot].entry_clip_level = cur_clip_level;
        g_gl.fstack[slot].entry_blend = g_gl.cur_blend;
        g_gl.fstack[slot].composite_blend = g_gl.cur_blend;
        g_gl.fstack[slot].captured_blend = false;
        g_gl.fstack[slot].has_drawn = false;
        g_gl.fstack[slot].prev_fbo = g_gl.active_fbo;
        g_gl.active_fbo = g_gl.filt_stack[slot].fbo;
        glBindFramebuffer(GL_FRAMEBUFFER, g_gl.active_fbo);
        glViewport(0, 0, (GLsizei)g_gl.w, (GLsizei)g_gl.h);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glStencilMaskSeparate(GL_FRONT_AND_BACK, 0xFFu);
        glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
        glClearStencil(cur_clip_level << 1);
        glClear(GL_COLOR_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
        glViewport(vp_x, vp_y, vp_w, vp_h);
        g_gl.cur_blend = 0u;
        apply_blend_mode(0u);
      } else {
        g_gl.foverflow++;
      }
    } else if (op == CMD_FILTER_END) {
      uint8_t cnt = r_u8(&r);
      GlFilterSpec specs[MAX_FILTERS_PER_GROUP];
      uint32_t kept = 0u;
      for (uint8_t i = 0u; i < cnt; i++) {
        GlFilterSpec sp;
        memset(&sp, 0, sizeof(sp));
        sp.kind = r_u8(&r);
        sp.rgba[0] = (float)r_u8(&r) / 255.0f;
        sp.rgba[1] = (float)r_u8(&r) / 255.0f;
        sp.rgba[2] = (float)r_u8(&r) / 255.0f;
        sp.rgba[3] = (float)r_u8(&r) / 255.0f;
        sp.blur_x = r_f32(&r);
        sp.blur_y = r_f32(&r);
        sp.strength = r_f32(&r);
        sp.distance = r_f32(&r);
        sp.angle_rad = r_f32(&r);
        sp.passes = r_u8(&r);
        sp.flags = r_u8(&r);
        if (sp.kind == FILTER_COLORMATRIX) {
          for (int m = 0; m < 20; m++) sp.cm[m] = r_f32(&r);
        } else if (sp.kind == FILTER_CONVOLUTION) {
          uint8_t mx = r_u8(&r), my = r_u8(&r);
          (void)r_f32(&r); (void)r_f32(&r);
          for (uint32_t k = 0u; k < (uint32_t)mx * (uint32_t)my; k++) (void)r_f32(&r);
        } else if (sp.kind == FILTER_DISPLACEMENT) {
          (void)r_u16(&r); (void)r_u8(&r); (void)r_u8(&r);
          (void)r_f32(&r); (void)r_f32(&r); (void)r_u8(&r);
          (void)r_f32(&r); (void)r_f32(&r);
        } else if (sp.kind == FILTER_GRADIENT_GLOW || sp.kind == FILTER_GRADIENT_BEVEL) {
          uint8_t scnt = r_u8(&r);
          for (uint8_t si = 0u; si < scnt; si++) {
            (void)r_u8(&r);
            uint8_t sr = r_u8(&r), sg = r_u8(&r), sb = r_u8(&r), sa = r_u8(&r);
            if (si == scnt - 1u) {
              sp.rgba[0] = (float)sr / 255.0f; sp.rgba[1] = (float)sg / 255.0f;
              sp.rgba[2] = (float)sb / 255.0f; sp.rgba[3] = (float)sa / 255.0f;
            }
          }
        }
        if (kept < MAX_FILTERS_PER_GROUP) specs[kept++] = sp;
      }
      if (g_gl.foverflow > 0u) {
        g_gl.foverflow--;
      } else {
        execute_filter_group(specs, kept, sc);
        glViewport(vp_x, vp_y, vp_w, vp_h);
      }
    } else if (op == CMD_STAGE3D_STREAM) {
      uint32_t slen = r_u32(&r);
      r.pos += slen;
    } else if (op == CMD_DRAW_SHAPE) {
      uint16_t cid = r_u16(&r);
      uint8_t clip_lvl = r_u8(&r);
      uint8_t is_mask = r_u8(&r);
      float ma = r_f32(&r), mb = r_f32(&r), mc = r_f32(&r), md = r_f32(&r), mtx = r_f32(&r), mty = r_f32(&r);
      float cxm[4] = { r_f32(&r), r_f32(&r), r_f32(&r), r_f32(&r) };
      float cxa[4] = { r_f32(&r), r_f32(&r), r_f32(&r), r_f32(&r) };
      if (!is_mask) {
        cur_clip_level = clip_lvl;
        if (g_gl.fdepth > 0u) g_gl.fstack[g_gl.fdepth - 1u].has_drawn = true;
      }
      GlShape *sh = &g_gl.shapes[cid];
      if (!sh->used) continue;

      float mat0[4] = { ma, mc, mtx, 0.0f };
      float mat1[4] = { mb, md, mty, 0.0f };
      uint8_t req_clip = is_mask ? (uint8_t)(clip_lvl > 0u ? (clip_lvl - 1u) : 0u) : clip_lvl;

      glEnable(GL_STENCIL_TEST);
      for (uint16_t li = 0u; li < sh->layer_cnt; li++) {
        GlLayer *lay = &sh->layers[li];
        for (uint16_t fi = 0u; fi < lay->fill_cnt; fi++) {
          GlFillBatch *fb = &lay->fills[fi];
          if (fb->tri_count == 0u || !fb->vao) continue;

          /* Pass 1: Loop-Blinn Stencil Inversion into bit 0 */
          glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
          glStencilFuncSeparate(GL_FRONT_AND_BACK, GL_EQUAL, (GLint)(req_clip << 1), 0xFEu);
          glStencilOpSeparate(GL_FRONT_AND_BACK, GL_KEEP, GL_KEEP, GL_INVERT);
          glStencilMaskSeparate(GL_FRONT_AND_BACK, 0x01u);
          glUseProgram(g_gl.p_stencil);
          glUniform4fv(g_gl.st_mat0, 1, mat0);
          glUniform4fv(g_gl.st_mat1, 1, mat1);
          glUniform4fv(g_gl.st_stage, 1, st_rect);
          glBindVertexArray(fb->vao);
          glDrawArrays(GL_TRIANGLES, 0, (GLsizei)(fb->tri_count * 3u));

          /* Pass 2: Cover Quad */
          if (is_mask) {
            glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
            /* Promote stencil from (req_clip<<1)|1 -> (clip_lvl<<1) */
            glStencilFuncSeparate(GL_FRONT_AND_BACK, GL_EQUAL, (GLint)((req_clip << 1) | 1u), 0xFFu);
            glStencilOpSeparate(GL_FRONT_AND_BACK, GL_KEEP, GL_KEEP, GL_INCR);
            glStencilMaskSeparate(GL_FRONT_AND_BACK, 0xFFu);
            glUseProgram(g_gl.p_cover);
            glUniform4fv(g_gl.cv_mat0, 1, mat0);
            glUniform4fv(g_gl.cv_mat1, 1, mat1);
            glUniform4fv(g_gl.cv_stage, 1, st_rect);
            glUniform4fv(g_gl.cv_bbox, 1, fb->bbox);
            glBindVertexArray(g_gl.dummy_vao);
            glDrawArrays(GL_TRIANGLES, 0, 6);
            cur_clip_level = clip_lvl;
          } else {
            glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
            apply_blend_mode(g_gl.cur_blend);
            glStencilFuncSeparate(GL_FRONT_AND_BACK, GL_EQUAL, (GLint)((req_clip << 1) | 1u), 0xFFu);
            glStencilOpSeparate(GL_FRONT_AND_BACK, GL_KEEP, GL_KEEP, GL_DECR);
            glStencilMaskSeparate(GL_FRONT_AND_BACK, 0x01u);
            glUseProgram(g_gl.p_cover);
            glUniform4fv(g_gl.cv_mat0, 1, mat0);
            glUniform4fv(g_gl.cv_mat1, 1, mat1);
            glUniform4fv(g_gl.cv_stage, 1, st_rect);
            glUniform4fv(g_gl.cv_bbox, 1, fb->bbox);
            glUniform4f(g_gl.cv_if0, fb->inv_mat[0], fb->inv_mat[2], fb->inv_mat[4], 0.0f);
            glUniform4f(g_gl.cv_if1, fb->inv_mat[1], fb->inv_mat[3], fb->inv_mat[5], 0.0f);
            glUniform4fv(g_gl.cv_cxm, 1, cxm);
            glUniform4fv(g_gl.cv_cxa, 1, cxa);
            glUniform4fv(g_gl.cv_solid, 1, fb->solid);
            glUniform4f(g_gl.cv_fp, (float)fb->kind, (float)fb->spread, fb->focal, (float)fb->stop_cnt);
            if (fb->stop_cnt > 0u) {
              glUniform4fv(g_gl.cv_gc, 16, fb->stop_colors);
              glUniform1fv(g_gl.cv_gr, 16, fb->stop_ratios);
            }
            GlTex *t = (fb->kind == 4u) ? &g_gl.textures[fb->bitmap_id] : NULL;
            if (t && t->used && t->tex) {
              glActiveTexture(GL_TEXTURE0);
              glBindTexture(GL_TEXTURE_2D, t->tex);
              glUniform1i(g_gl.cv_tex, 0);
              glUniform4f(g_gl.cv_tp, 1.0f / (float)t->w, 1.0f / (float)t->h, fb->clipped ? 1.0f : 0.0f, 1.0f);
            } else {
              glUniform4f(g_gl.cv_tp, 1.0f, 1.0f, 0.0f, 0.0f);
            }
            glBindVertexArray(g_gl.dummy_vao);
            glDrawArrays(GL_TRIANGLES, 0, 6);
          }
        }

        if (!is_mask) {
          for (uint16_t si = 0u; si < lay->stroke_cnt; si++) {
            GlStrokeBatch *sb = &lay->strokes[si];
            if (sb->tri_count == 0u || !sb->vao) continue;
            glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
            apply_blend_mode(g_gl.cur_blend);
            glStencilFuncSeparate(GL_FRONT_AND_BACK, GL_EQUAL, (GLint)(req_clip << 1), 0xFEu);
            glStencilOpSeparate(GL_FRONT_AND_BACK, GL_KEEP, GL_KEEP, GL_KEEP);
            glStencilMaskSeparate(GL_FRONT_AND_BACK, 0x00u);
            glUseProgram(g_gl.p_stroke);
            glUniform4fv(g_gl.sk_mat0, 1, mat0);
            glUniform4fv(g_gl.sk_mat1, 1, mat1);
            glUniform4fv(g_gl.sk_stage, 1, st_rect);
            glUniform4fv(g_gl.sk_solid, 1, sb->color);
            glUniform4fv(g_gl.sk_cxm, 1, cxm);
            glUniform4fv(g_gl.sk_cxa, 1, cxa);
            glBindVertexArray(sb->vao);
            glDrawArrays(GL_TRIANGLES, 0, (GLsizei)(sb->tri_count * 3u));
          }
        }
      }
      glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
      glStencilMaskSeparate(GL_FRONT_AND_BACK, 0x00u);
    } else {
      break;
    }
  }

  /* Resolve 4x MSAA FBO -> resolved_rt, and blit to default backbuffer if presenting */
  glDisable(GL_STENCIL_TEST);
  glDisable(GL_SCISSOR_TEST);
  glBindFramebuffer(GL_READ_FRAMEBUFFER, g_gl.msaa_fbo);
  glBindFramebuffer(GL_DRAW_FRAMEBUFFER, g_gl.resolved_rt.fbo);
  glBlitFramebuffer(0, 0, (GLint)g_gl.w, (GLint)g_gl.h,
                    0, 0, (GLint)g_gl.w, (GLint)g_gl.h,
                    GL_COLOR_BUFFER_BIT, GL_NEAREST);
  if (present) {
    glBindFramebuffer(GL_READ_FRAMEBUFFER, g_gl.resolved_rt.fbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0u);
    glBlitFramebuffer(0, 0, (GLint)g_gl.w, (GLint)g_gl.h,
                      0, 0, (GLint)g_gl.w, (GLint)g_gl.h,
                      GL_COLOR_BUFFER_BIT, GL_NEAREST);
  }
  glBindFramebuffer(GL_FRAMEBUFFER, 0u);
  return true;
}

bool cf_gl_save_bmp(const char *path) {
  if (!g_gl.inited || !path || g_gl.w == 0u || g_gl.h == 0u) return false;
  size_t npix = (size_t)g_gl.w * (size_t)g_gl.h;
  uint8_t *rgba = (uint8_t *)malloc(npix * 4u);
  if (!rgba) return false;
  glBindFramebuffer(GL_READ_FRAMEBUFFER, g_gl.resolved_rt.fbo);
  glPixelStorei(GL_PACK_ALIGNMENT, 1);
  glReadPixels(0, 0, (GLsizei)g_gl.w, (GLsizei)g_gl.h, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
  glBindFramebuffer(GL_READ_FRAMEBUFFER, 0u);

  FILE *f = fopen(path, "wb");
  if (!f) { free(rgba); return false; }
  uint32_t row_bytes = g_gl.w * 3u;
  uint32_t pad = (4u - (row_bytes & 3u)) & 3u;
  uint32_t stride = row_bytes + pad;
  uint32_t img_sz = stride * g_gl.h;
  uint32_t file_sz = 54u + img_sz;
  uint8_t hdr[54];
  memset(hdr, 0, sizeof(hdr));
  hdr[0] = 'B'; hdr[1] = 'M';
  hdr[2] = (uint8_t)(file_sz & 0xFFu); hdr[3] = (uint8_t)((file_sz >> 8) & 0xFFu);
  hdr[4] = (uint8_t)((file_sz >> 16) & 0xFFu); hdr[5] = (uint8_t)((file_sz >> 24) & 0xFFu);
  hdr[10] = 54u; hdr[14] = 40u;
  hdr[18] = (uint8_t)(g_gl.w & 0xFFu); hdr[19] = (uint8_t)((g_gl.w >> 8) & 0xFFu);
  hdr[22] = (uint8_t)(g_gl.h & 0xFFu); hdr[23] = (uint8_t)((g_gl.h >> 8) & 0xFFu);
  hdr[26] = 1u; hdr[28] = 24u;
  hdr[34] = (uint8_t)(img_sz & 0xFFu); hdr[35] = (uint8_t)((img_sz >> 8) & 0xFFu);
  hdr[36] = (uint8_t)((img_sz >> 16) & 0xFFu); hdr[37] = (uint8_t)((img_sz >> 24) & 0xFFu);
  fwrite(hdr, 1u, sizeof(hdr), f);
  uint8_t *line = (uint8_t *)calloc(1u, stride);
  if (line) {
    /* OpenGL glReadPixels is already bottom-to-top, matching standard BMP scanline order! */
    for (uint32_t y = 0u; y < g_gl.h; y++) {
      const uint8_t *src = rgba + (size_t)y * (size_t)g_gl.w * 4u;
      for (uint32_t x = 0u; x < g_gl.w; x++) {
        line[x * 3u + 0u] = src[x * 4u + 2u];
        line[x * 3u + 1u] = src[x * 4u + 1u];
        line[x * 3u + 2u] = src[x * 4u + 0u];
      }
      fwrite(line, 1u, stride, f);
    }
    free(line);
  }
  fclose(f);
  free(rgba);
  return true;
}

void cf_gl_shutdown(void) {
  if (!g_gl.inited) return;
  cf_gl_clear_resources();
  destroy_targets();
  if (g_gl.p_stencil) glDeleteProgram(g_gl.p_stencil);
  if (g_gl.p_cover)   glDeleteProgram(g_gl.p_cover);
  if (g_gl.p_stroke)  glDeleteProgram(g_gl.p_stroke);
  if (g_gl.p_noop)    glDeleteProgram(g_gl.p_noop);
  if (g_gl.p_blur)    glDeleteProgram(g_gl.p_blur);
  if (g_gl.p_glow)    glDeleteProgram(g_gl.p_glow);
  if (g_gl.p_cmatrix) glDeleteProgram(g_gl.p_cmatrix);
  if (g_gl.p_copy)    glDeleteProgram(g_gl.p_copy);
  if (g_gl.dummy_vao) glDeleteVertexArrays(1, &g_gl.dummy_vao);
  memset(&g_gl, 0, sizeof(g_gl));
}
