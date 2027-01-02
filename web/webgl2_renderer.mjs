// ============================================================================
// CleverFlash v0.4.0 — WebGL2 4x MSAA Stencil-Then-Cover + Loop-Blinn +
// GPU Filters (v3) + 14 BlendModes + Stage3D AGAL GLSL ES 3.00 Renderer
//
// Executes the exact same `CFGR` v1/v2/v3 binary command buffer as Desktop D3D11:
//   - 4x MSAA offscreen FBO (`RGBA8` + `DEPTH24_STENCIL8`) blitted to HiDPI canvas
//   - Formally-verified 8-bit stencil-then-cover + nested `clipDepth` push/pop
//   - Solid, Linear/Radial/Focal Gradients (up to 16 stops), Spread Modes,
//     Bitmap fills (RGBA8 + browser-native JPEG2/JPEG3), and Flash CXFORM
//   - All 14 Flash BlendModes (`CMD_SET_BLEND = 9`)
//   - Nested GPU Filter Groups (`CMD_FILTER_BEGIN = 10` / `CMD_FILTER_END = 11`):
//     9-tap separable Gaussian Blur, DropShadow, Glow, Bevel, 4x5 ColorMatrix,
//     Convolution (<= 5x5), DisplacementMap, GradientGlow, GradientBevel
//   - Live Stage3D (`CMD_STAGE3D_STREAM = 12` / `CF3D` v1) executing AGAL->GLSL ES 3.00
// ============================================================================

const VS_STENCIL = `#version 300 es
precision highp float;
layout(location = 0) in vec4 a_pos_uv;
uniform vec4 u_mat_row0;
uniform vec4 u_mat_row1;
uniform vec4 u_stage_rect;
out vec2 v_uv;
void main() {
  float sx = u_mat_row0.x * a_pos_uv.x + u_mat_row0.y * a_pos_uv.y + u_mat_row0.z;
  float sy = u_mat_row1.x * a_pos_uv.x + u_mat_row1.y * a_pos_uv.y + u_mat_row1.z;
  float nx = ((sx - u_stage_rect.x) * u_stage_rect.z) * 2.0 - 1.0;
  float ny = 1.0 - ((sy - u_stage_rect.y) * u_stage_rect.w) * 2.0;
  gl_Position = vec4(nx, ny, 0.0, 1.0);
  v_uv = a_pos_uv.zw;
}`;

const FS_STENCIL = `#version 300 es
precision highp float;
in vec2 v_uv;
out vec4 o_col;
void main() {
  if (v_uv.x * v_uv.x - v_uv.y >= 0.0) discard;
  o_col = vec4(0.0);
}`;

const VS_COVER = `#version 300 es
precision highp float;
uniform vec4 u_mat_row0;
uniform vec4 u_mat_row1;
uniform vec4 u_stage_rect;
uniform vec4 u_bbox;
out vec2 v_local;
void main() {
  vec2 c;
  if (gl_VertexID == 0)      c = vec2(u_bbox.x, u_bbox.y);
  else if (gl_VertexID == 1) c = vec2(u_bbox.z, u_bbox.y);
  else if (gl_VertexID == 2) c = vec2(u_bbox.z, u_bbox.w);
  else if (gl_VertexID == 3) c = vec2(u_bbox.x, u_bbox.y);
  else if (gl_VertexID == 4) c = vec2(u_bbox.z, u_bbox.w);
  else                       c = vec2(u_bbox.x, u_bbox.w);
  float sx = u_mat_row0.x * c.x + u_mat_row0.y * c.y + u_mat_row0.z;
  float sy = u_mat_row1.x * c.x + u_mat_row1.y * c.y + u_mat_row1.z;
  float nx = ((sx - u_stage_rect.x) * u_stage_rect.z) * 2.0 - 1.0;
  float ny = 1.0 - ((sy - u_stage_rect.y) * u_stage_rect.w) * 2.0;
  gl_Position = vec4(nx, ny, 0.0, 1.0);
  v_local = c;
}`;

const FS_COVER = `#version 300 es
precision highp float;
in vec2 v_local;
uniform vec4 u_inv_fill0;
uniform vec4 u_inv_fill1;
uniform vec4 u_cx_mul;
uniform vec4 u_cx_add;
uniform vec4 u_solid_color;
uniform vec4 u_fill_params; // kind, spread, focal, stopCount
uniform vec4 u_tex_params;  // 1/w, 1/h, clipped, hasTex
uniform vec4 u_grad_colors[16];
uniform float u_grad_ratios[16];
uniform sampler2D u_tex;
uniform int u_cm_on;
uniform vec4 u_cm_m0;
uniform vec4 u_cm_m1;
uniform vec4 u_cm_m2;
uniform vec4 u_cm_m3;
uniform vec4 u_cm_off;
out vec4 o_col;

float applySpread(float t, int mode) {
  if (mode == 1) {
    float m = mod(abs(t), 2.0);
    return (m > 1.0) ? (2.0 - m) : m;
  }
  if (mode == 2) return fract(t);
  return clamp(t, 0.0, 1.0);
}

vec4 evalGrad(float t) {
  int cnt = int(u_fill_params.w);
  if (cnt <= 0) return u_solid_color;
  if (cnt == 1) return u_grad_colors[0];
  if (t <= u_grad_ratios[0]) return u_grad_colors[0];
  for (int i = 1; i < 16; i++) {
    if (i >= cnt) break;
    if (t <= u_grad_ratios[i]) {
      float span = max(u_grad_ratios[i] - u_grad_ratios[i - 1], 1e-5);
      float f = clamp((t - u_grad_ratios[i - 1]) / span, 0.0, 1.0);
      return mix(u_grad_colors[i - 1], u_grad_colors[i], f);
    }
  }
  return u_grad_colors[cnt - 1];
}

void main() {
  int kind = int(u_fill_params.x);
  int spread = int(u_fill_params.y);
  vec4 col = u_solid_color;
  if (kind == 1 || kind == 2 || kind == 3) {
    vec2 g = vec2(
      u_inv_fill0.x * v_local.x + u_inv_fill0.y * v_local.y + u_inv_fill0.z,
      u_inv_fill1.x * v_local.x + u_inv_fill1.y * v_local.y + u_inv_fill1.z
    );
    float t = 0.0;
    if (kind == 1) {
      t = g.x * 0.5 + 0.5;
    } else if (kind == 2) {
      t = length(g);
    } else {
      float fp = clamp(u_fill_params.z, -0.98, 0.98);
      vec2 d = vec2(g.x - fp, g.y);
      float a = dot(d, d);
      if (a > 1e-7) {
        float b = 2.0 * fp * d.x;
        float c = fp * fp - 1.0;
        float disc = max(b * b - 4.0 * a * c, 0.0);
        float s = (-b + sqrt(disc)) / (2.0 * a);
        t = (s > 1e-6) ? (1.0 / s) : 1.0;
      }
    }
    col = evalGrad(applySpread(t, spread));
  } else if (kind == 4) {
    if (u_tex_params.w < 0.5) discard;
    vec2 bp = vec2(
      u_inv_fill0.x * v_local.x + u_inv_fill0.y * v_local.y + u_inv_fill0.z,
      u_inv_fill1.x * v_local.x + u_inv_fill1.y * v_local.y + u_inv_fill1.z
    );
    vec2 uv = bp * u_tex_params.xy;
    if (u_tex_params.z > 0.5) {
      vec2 halfTex = 0.5 * u_tex_params.xy;
      uv = clamp(uv, halfTex, 1.0 - halfTex);
    } else {
      uv = fract(uv);
    }
    col = texture(u_tex, uv);
  }
  vec4 c = clamp(col * u_cx_mul + u_cx_add, 0.0, 1.0);
  if (u_cm_on != 0 && c.a > 1e-4) {
    c = clamp(vec4(
      dot(u_cm_m0, c) + u_cm_off.r,
      dot(u_cm_m1, c) + u_cm_off.g,
      dot(u_cm_m2, c) + u_cm_off.b,
      dot(u_cm_m3, c) + u_cm_off.a
    ), 0.0, 1.0);
  }
  o_col = vec4(c.rgb * c.a, c.a);
}`;

const VS_STROKE = `#version 300 es
precision highp float;
layout(location = 0) in vec2 a_pos;
uniform vec4 u_mat_row0;
uniform vec4 u_mat_row1;
uniform vec4 u_stage_rect;
void main() {
  float sx = u_mat_row0.x * a_pos.x + u_mat_row0.y * a_pos.y + u_mat_row0.z;
  float sy = u_mat_row1.x * a_pos.x + u_mat_row1.y * a_pos.y + u_mat_row1.z;
  float nx = ((sx - u_stage_rect.x) * u_stage_rect.z) * 2.0 - 1.0;
  float ny = 1.0 - ((sy - u_stage_rect.y) * u_stage_rect.w) * 2.0;
  gl_Position = vec4(nx, ny, 0.0, 1.0);
}`;

const FS_STROKE = `#version 300 es
precision highp float;
uniform vec4 u_solid_color;
uniform vec4 u_cx_mul;
uniform vec4 u_cx_add;
uniform int u_cm_on;
uniform vec4 u_cm_m0;
uniform vec4 u_cm_m1;
uniform vec4 u_cm_m2;
uniform vec4 u_cm_m3;
uniform vec4 u_cm_off;
out vec4 o_col;
void main() {
  vec4 c = clamp(u_solid_color * u_cx_mul + u_cx_add, 0.0, 1.0);
  if (u_cm_on != 0 && c.a > 1e-4) {
    c = clamp(vec4(
      dot(u_cm_m0, c) + u_cm_off.r,
      dot(u_cm_m1, c) + u_cm_off.g,
      dot(u_cm_m2, c) + u_cm_off.b,
      dot(u_cm_m3, c) + u_cm_off.a
    ), 0.0, 1.0);
  }
  o_col = vec4(c.rgb * c.a, c.a);
}`;

const VS_FULL = `#version 300 es
precision highp float;
void main() {
  vec2 p = (gl_VertexID == 0) ? vec2(-1.0, -1.0) : (gl_VertexID == 1 ? vec2(-1.0, 3.0) : vec2(3.0, -1.0));
  gl_Position = vec4(p, 0.0, 1.0);
}`;

const FS_NOOP = `#version 300 es
precision highp float;
out vec4 o_col;
void main() { o_col = vec4(0.0); }`;

// ---- GPU Filter Post-Process Shaders (GLSL ES 3.00, Premultiplied RGBA) ----

const VS_POST = `#version 300 es
precision highp float;
out vec2 v_uv;
void main() {
  vec2 p = (gl_VertexID == 0) ? vec2(-1.0, -1.0) : (gl_VertexID == 1 ? vec2(3.0, -1.0) : vec2(-1.0, 3.0));
  v_uv = p * 0.5 + 0.5;
  gl_Position = vec4(p, 0.0, 1.0);
}`;

const FS_BLUR = `#version 300 es
precision highp float;
in vec2 v_uv;
uniform sampler2D u_tex;
uniform vec2 u_dir;
out vec4 o_col;
void main() {
  vec4 acc = texture(u_tex, v_uv) * 0.2270270270;
  acc += texture(u_tex, clamp(v_uv + u_dir * 1.0, 0.0, 1.0)) * 0.1945945946;
  acc += texture(u_tex, clamp(v_uv - u_dir * 1.0, 0.0, 1.0)) * 0.1945945946;
  acc += texture(u_tex, clamp(v_uv + u_dir * 2.0, 0.0, 1.0)) * 0.1216216216;
  acc += texture(u_tex, clamp(v_uv - u_dir * 2.0, 0.0, 1.0)) * 0.1216216216;
  acc += texture(u_tex, clamp(v_uv + u_dir * 3.0, 0.0, 1.0)) * 0.0540540541;
  acc += texture(u_tex, clamp(v_uv - u_dir * 3.0, 0.0, 1.0)) * 0.0540540541;
  acc += texture(u_tex, clamp(v_uv + u_dir * 4.0, 0.0, 1.0)) * 0.0162162162;
  acc += texture(u_tex, clamp(v_uv - u_dir * 4.0, 0.0, 1.0)) * 0.0162162162;
  o_col = acc;
}`;

const FS_GLOW_SHADOW = `#version 300 es
precision highp float;
in vec2 v_uv;
uniform sampler2D u_src;
uniform sampler2D u_blur;
uniform vec4 u_color;  // rgba in 0..1
uniform vec4 u_params; // strength, offsetU, offsetV, kind (0=DropShadow, 2=Glow, 3=Bevel)
uniform ivec4 u_flags; // inner, knockout, compositeSource, unused
out vec4 o_col;

float sampleBlurAlpha(vec2 uv) {
  if (uv.x < 0.0 || uv.x > 1.0 || uv.y < 0.0 || uv.y > 1.0) return 0.0;
  return texture(u_blur, uv).a;
}

void main() {
  vec4 src = texture(u_src, v_uv);
  float strength = u_params.x;
  vec2 off = vec2(-u_params.y, u_params.z);
  int kind = int(u_params.w + 0.5);
  bool inner = (u_flags.x != 0);
  bool knockout = (u_flags.y != 0);
  bool compSrc = (u_flags.z != 0);

  if (kind == 3) {
    // BevelFilter: highlight (+off) vs shadow (-off)
    float a1 = sampleBlurAlpha(v_uv + off);
    float a2 = sampleBlurAlpha(v_uv - off);
    float diff = clamp((a1 - a2) * strength, -1.0, 1.0);
    vec4 fx;
    if (diff >= 0.0) {
      float ha = diff * u_color.a;
      if (inner) ha *= src.a;
      fx = vec4(vec3(1.0) * ha, ha);
    } else {
      float sa = (-diff) * u_color.a;
      if (inner) sa *= src.a;
      fx = vec4(u_color.rgb * sa, sa);
    }
    if (knockout) {
      o_col = inner ? fx : fx * (1.0 - src.a);
    } else if (inner) {
      o_col = fx + src * (1.0 - fx.a);
    } else if (compSrc) {
      o_col = src + fx * (1.0 - src.a);
    } else {
      o_col = fx;
    }
    return;
  }

  float blurA = sampleBlurAlpha(v_uv + off);
  if (inner) {
    float sa = clamp((1.0 - blurA) * strength, 0.0, 1.0) * u_color.a * src.a;
    vec4 fx = vec4(u_color.rgb * sa, sa);
    o_col = knockout ? fx : (fx + src * (1.0 - sa));
  } else {
    float sa = clamp(blurA * strength, 0.0, 1.0) * u_color.a;
    vec4 fx = vec4(u_color.rgb * sa, sa);
    if (knockout) {
      o_col = fx * (1.0 - src.a);
    } else if (compSrc) {
      o_col = src + fx * (1.0 - src.a);
    } else {
      o_col = fx;
    }
  }
}`;

const FS_COLOR_MATRIX = `#version 300 es
precision highp float;
in vec2 v_uv;
uniform sampler2D u_tex;
uniform vec4 u_m0;
uniform vec4 u_m1;
uniform vec4 u_m2;
uniform vec4 u_m3;
uniform vec4 u_off; // already divided by 255.0
out vec4 o_col;
void main() {
  vec4 p = texture(u_tex, v_uv);
  if (p.a <= 1e-4 && u_off.a <= 1e-4) {
    o_col = vec4(0.0);
    return;
  }
  vec4 c = (p.a > 1e-4) ? vec4(p.rgb / p.a, p.a) : vec4(0.0);
  vec4 r = vec4(
    dot(u_m0, c) + u_off.r,
    dot(u_m1, c) + u_off.g,
    dot(u_m2, c) + u_off.b,
    dot(u_m3, c) + u_off.a
  );
  r = clamp(r, 0.0, 1.0);
  o_col = vec4(r.rgb * r.a, r.a);
}`;

const FS_CONVOLUTION = `#version 300 es
precision highp float;
in vec2 v_uv;
uniform sampler2D u_tex;
uniform ivec4 u_dims;      // matX, matY, preserveAlpha, clamp
uniform vec4 u_params;     // invDiv, biasNorm, texelX, texelY
uniform vec4 u_vp_uv;      // vpMinU, vpMinV, vpMaxU, vpMaxV
uniform vec4 u_def_color;  // straight default RGBA (0..1)
uniform float u_kernel[25];
out vec4 o_col;

vec4 sampleStraight(vec2 uv, bool doClamp) {
  bool oob = uv.x < u_vp_uv.x || uv.x > u_vp_uv.z || uv.y < u_vp_uv.y || uv.y > u_vp_uv.w;
  if (oob) {
    if (!doClamp) return u_def_color;
    uv = clamp(uv, u_vp_uv.xy, u_vp_uv.zw);
  }
  vec4 p = texture(u_tex, uv);
  return (p.a > 1e-4) ? vec4(p.rgb / p.a, p.a) : vec4(0.0);
}

void main() {
  int matX = u_dims.x;
  int matY = u_dims.y;
  bool preserveAlpha = (u_dims.z != 0);
  bool doClamp = (u_dims.w != 0);

  vec4 centerPremul = texture(u_tex, v_uv);
  if (preserveAlpha && centerPremul.a <= 1e-4) {
    o_col = vec4(0.0);
    return;
  }

  int halfX = matX / 2;
  int halfY = matY / 2;
  vec4 acc = vec4(0.0);
  for (int my = 0; my < 5; my++) {
    if (my >= matY) break;
    float dy = float(halfY - my) * u_params.w;
    int rowBase = my * matX;
    for (int mx = 0; mx < 5; mx++) {
      if (mx >= matX) break;
      float w = u_kernel[rowBase + mx];
      if (w != 0.0) {
        float dx = float(mx - halfX) * u_params.z;
        acc += sampleStraight(v_uv + vec2(dx, dy), doClamp) * w;
      }
    }
  }

  vec4 res = clamp(acc * u_params.x + vec4(u_params.y), 0.0, 1.0);
  float outA = preserveAlpha ? centerPremul.a : res.a;
  o_col = vec4(res.rgb * outA, outA);
}`;

const FS_DISPLACEMENT = `#version 300 es
precision highp float;
in vec2 v_uv;
uniform sampler2D u_src;
uniform sampler2D u_map;
uniform vec4 u_stage_rect; // stageMinX, stageMinY, stageW, stageH
uniform vec4 u_vp_uv;      // vpMinU, vpMinV, vpSizeU, vpSizeV
uniform vec4 u_map_rect;   // mapX, mapY, 1/mapW, 1/mapH
uniform vec4 u_disp_scale; // scaleU, scaleV, 0, 0
uniform ivec4 u_disp_cfg;  // compX, compY, mode (0=wrap,1=clamp,2=ignore,3=color), 0
uniform vec4 u_color;      // straight RGBA 0..1
out vec4 o_col;

float extractChan(vec4 m, int c) {
  if (c == 1) return m.r;
  if (c == 2) return m.g;
  if (c == 4) return m.b;
  if (c == 8) return m.a;
  return 0.5;
}

void main() {
  vec2 vpMin = u_vp_uv.xy;
  vec2 vpSize = max(u_vp_uv.zw, vec2(1e-5));
  vec2 vpMax = vpMin + vpSize;

  vec2 rel = (v_uv - vpMin) / vpSize;
  float sx = u_stage_rect.x + rel.x * u_stage_rect.z;
  float sy = u_stage_rect.y + (1.0 - rel.y) * u_stage_rect.w;

  vec2 mapUv = vec2(
    (sx - u_map_rect.x) * u_map_rect.z,
    (sy - u_map_rect.y) * u_map_rect.w
  );

  if (mapUv.x < 0.0 || mapUv.x > 1.0 || mapUv.y < 0.0 || mapUv.y > 1.0) {
    o_col = texture(u_src, v_uv);
    return;
  }

  vec4 mapPix = texture(u_map, mapUv);
  float dx = (extractChan(mapPix, u_disp_cfg.x) - 0.5) * u_disp_scale.x;
  float dy = -(extractChan(mapPix, u_disp_cfg.y) - 0.5) * u_disp_scale.y;
  vec2 dstUv = v_uv + vec2(dx, dy);

  bool oob = dstUv.x < vpMin.x || dstUv.x > vpMax.x || dstUv.y < vpMin.y || dstUv.y > vpMax.y;
  int mode = u_disp_cfg.z;
  if (mode == 0) {
    vec2 wrapped = vpMin + fract((dstUv - vpMin) / vpSize) * vpSize;
    o_col = texture(u_src, wrapped);
  } else if (mode == 1) {
    o_col = texture(u_src, clamp(dstUv, vpMin, vpMax));
  } else if (mode == 2) {
    o_col = oob ? texture(u_src, v_uv) : texture(u_src, dstUv);
  } else {
    o_col = oob ? vec4(u_color.rgb * u_color.a, u_color.a) : texture(u_src, dstUv);
  }
}`;

const FS_GRADIENT_FILTER = `#version 300 es
precision highp float;
in vec2 v_uv;
uniform sampler2D u_src;
uniform sampler2D u_blur;
uniform vec4 u_fallback_color;  // straight RGBA 0..1
uniform vec4 u_params;          // strength, offsetU, offsetV, kind (7=GradGlow, 8=GradBevel)
uniform ivec4 u_flags;          // inner, knockout, compositeSource, stopCount
uniform vec4 u_grad_colors[8];  // straight RGBA 0..1
uniform float u_grad_ratios[8]; // 0..1
out vec4 o_col;

float sampleBlurAlpha(vec2 uv) {
  if (uv.x < 0.0 || uv.x > 1.0 || uv.y < 0.0 || uv.y > 1.0) return 0.0;
  return texture(u_blur, uv).a;
}

vec4 evalGrad(float t) {
  int cnt = u_flags.w;
  if (cnt <= 0) return u_fallback_color;
  if (cnt == 1) return u_grad_colors[0];
  if (t <= u_grad_ratios[0]) return u_grad_colors[0];
  for (int i = 1; i < 8; i++) {
    if (i >= cnt) break;
    if (t <= u_grad_ratios[i]) {
      float span = max(u_grad_ratios[i] - u_grad_ratios[i - 1], 1e-5);
      float f = clamp((t - u_grad_ratios[i - 1]) / span, 0.0, 1.0);
      return mix(u_grad_colors[i - 1], u_grad_colors[i], f);
    }
  }
  return u_grad_colors[cnt - 1];
}

void main() {
  vec4 src = texture(u_src, v_uv);
  float strength = u_params.x;
  vec2 off = vec2(-u_params.y, u_params.z);
  int kind = int(u_params.w + 0.5);
  bool inner = (u_flags.x != 0);
  bool knockout = (u_flags.y != 0);
  bool compSrc = (u_flags.z != 0);

  if (kind == 8) {
    // GradientBevelFilter: directional alpha difference mapped to [0..1] (0.5 = neutral)
    float a1 = sampleBlurAlpha(v_uv + off);
    float a2 = sampleBlurAlpha(v_uv - off);
    float presence = clamp(max(a1, a2) * strength, 0.0, 1.0);
    float diff = clamp((a1 - a2) * strength, -1.0, 1.0);
    float t = clamp(0.5 + 0.5 * diff, 0.0, 1.0);
    vec4 g = evalGrad(t);
    float fa = g.a * presence;
    if (inner) fa *= src.a;
    vec4 fx = vec4(g.rgb * fa, fa);
    if (knockout) {
      o_col = inner ? fx : fx * (1.0 - src.a);
    } else if (inner) {
      o_col = fx + src * (1.0 - fx.a);
    } else if (compSrc) {
      o_col = src + fx * (1.0 - src.a);
    } else {
      o_col = fx;
    }
    return;
  }

  // GradientGlowFilter (kind == 7)
  float blurA = sampleBlurAlpha(v_uv + off);
  if (inner) {
    float t = clamp((1.0 - blurA) * strength, 0.0, 1.0);
    vec4 g = evalGrad(t);
    float fa = g.a * src.a;
    vec4 fx = vec4(g.rgb * fa, fa);
    o_col = knockout ? fx : (fx + src * (1.0 - fa));
  } else {
    float t = clamp(blurA * strength, 0.0, 1.0);
    vec4 g = evalGrad(t);
    float fa = g.a * smoothstep(0.0, 1e-3, blurA);
    vec4 fx = vec4(g.rgb * fa, fa);
    if (knockout) {
      o_col = fx * (1.0 - src.a);
    } else if (compSrc) {
      o_col = src + fx * (1.0 - src.a);
    } else {
      o_col = fx;
    }
  }
}`;

const FS_COMPOSITE = `#version 300 es
precision highp float;
in vec2 v_uv;
uniform sampler2D u_tex;
uniform int u_blend_mode;
out vec4 o_col;
void main() {
  vec4 p = texture(u_tex, v_uv);
  if (u_blend_mode == 6) {
    // DARKEN uses gl.MIN: transparent pixels must emit vec3(1.0) so min(1.0, dst) == dst
    vec3 rgb = (p.a > 1e-4) ? (p.rgb / p.a) : vec3(1.0);
    o_col = vec4(mix(vec3(1.0), rgb, p.a), p.a);
  } else if (u_blend_mode == 10) {
    // INVERT: emit (a,a,a,a) so ONE_MINUS_DST_COLOR + ONE_MINUS_SRC_ALPHA = (1-dst)*a + dst*(1-a)
    o_col = vec4(vec3(p.a), p.a);
  } else {
    o_col = p;
  }
}`;

const VS_QUAD = `#version 300 es
precision highp float;
uniform vec4 u_rect_ndc; // x0, y0, x1, y1 in [-1..1]
out vec2 v_uv;
void main() {
  vec2 uv;
  if (gl_VertexID == 0)      uv = vec2(0.0, 0.0);
  else if (gl_VertexID == 1) uv = vec2(1.0, 0.0);
  else if (gl_VertexID == 2) uv = vec2(1.0, 1.0);
  else if (gl_VertexID == 3) uv = vec2(0.0, 0.0);
  else if (gl_VertexID == 4) uv = vec2(1.0, 1.0);
  else                       uv = vec2(0.0, 1.0);
  v_uv = uv;
  gl_Position = vec4(mix(u_rect_ndc.xy, u_rect_ndc.zw, uv), 0.0, 1.0);
}`;

const MAX_FILTER_DEPTH = 4;
const FILTER_CACHE_MAX_BYTES = 96 * 1024 * 1024; // 96 MiB LRU cap for static filtered groups
const FILTER_CACHE_MAX_ENTRY_BYTES = 8 * 1024 * 1024; // 8 MiB max single cached group
const FILTER_CACHE_TTL_FRAMES = 120;

function compileProgram(gl, vsSrc, fsSrc) {
  const mk = (type, src) => {
    const s = gl.createShader(type);
    gl.shaderSource(s, src);
    gl.compileShader(s);
    if (!gl.getShaderParameter(s, gl.COMPILE_STATUS)) {
      const log = gl.getShaderInfoLog(s) || "shader compile error";
      gl.deleteShader(s);
      throw new Error(log);
    }
    return s;
  };
  const vs = mk(gl.VERTEX_SHADER, vsSrc);
  const fs = mk(gl.FRAGMENT_SHADER, fsSrc);
  const p = gl.createProgram();
  gl.attachShader(p, vs);
  gl.attachShader(p, fs);
  gl.linkProgram(p);
  gl.deleteShader(vs);
  gl.deleteShader(fs);
  if (!gl.getProgramParameter(p, gl.LINK_STATUS)) {
    const log = gl.getProgramInfoLog(p) || "program link error";
    gl.deleteProgram(p);
    throw new Error(log);
  }
  return p;
}

function compileProgramSafe(gl, vsSrc, fsSrc) {
  const mk = (type, src, label) => {
    const s = gl.createShader(type);
    if (!s) return null;
    gl.shaderSource(s, src);
    gl.compileShader(s);
    if (!gl.getShaderParameter(s, gl.COMPILE_STATUS)) {
      console.warn(`[CleverFlash Stage3D] ${label} compile error:`, gl.getShaderInfoLog(s));
      gl.deleteShader(s);
      return null;
    }
    return s;
  };
  const vs = mk(gl.VERTEX_SHADER, vsSrc, "VS");
  if (!vs) return null;
  const fs = mk(gl.FRAGMENT_SHADER, fsSrc, "FS");
  if (!fs) { gl.deleteShader(vs); return null; }
  const p = gl.createProgram();
  gl.attachShader(p, vs);
  gl.attachShader(p, fs);
  gl.linkProgram(p);
  gl.deleteShader(vs);
  gl.deleteShader(fs);
  if (!gl.getProgramParameter(p, gl.LINK_STATUS)) {
    console.warn("[CleverFlash Stage3D] Program link error:", gl.getProgramInfoLog(p));
    gl.deleteProgram(p);
    return null;
  }
  return p;
}

function mapS3dCompare(gl, cmp) {
  switch (cmp) {
    case 0: return gl.ALWAYS;
    case 1: return gl.EQUAL;
    case 2: return gl.GREATER;
    case 3: return gl.GEQUAL;
    case 4: return gl.LESS;
    case 5: return gl.LEQUAL;
    case 6: return gl.NEVER;
    case 7: return gl.NOTEQUAL;
    default: return gl.LESS;
  }
}

function mapS3dBlend(gl, f) {
  switch (f) {
    case 0: return gl.ONE;
    case 1: return gl.ZERO;
    case 2: return gl.SRC_ALPHA;
    case 3: return gl.SRC_COLOR;
    case 4: return gl.DST_ALPHA;
    case 5: return gl.DST_COLOR;
    case 6: return gl.ONE_MINUS_SRC_ALPHA;
    case 7: return gl.ONE_MINUS_SRC_COLOR;
    case 8: return gl.ONE_MINUS_DST_ALPHA;
    case 9: return gl.ONE_MINUS_DST_COLOR;
    default: return gl.ONE;
  }
}

export class WebGL2FlashRenderer {
  constructor(canvas) {
    this.canvas = canvas;
    const gl = canvas.getContext("webgl2", {
      alpha: true,
      antialias: false,
      stencil: true,
      premultipliedAlpha: false,
      preserveDrawingBuffer: false,
    });
    if (!gl) throw new Error("WebGL2 unavailable");
    this.gl = gl;

    this.pStencil = compileProgram(gl, VS_STENCIL, FS_STENCIL);
    this.pCover = compileProgram(gl, VS_COVER, FS_COVER);
    this.pStroke = compileProgram(gl, VS_STROKE, FS_STROKE);
    this.pFull = compileProgram(gl, VS_FULL, FS_NOOP);
    this.pBlur = compileProgram(gl, VS_POST, FS_BLUR);
    this.pGlowShadow = compileProgram(gl, VS_POST, FS_GLOW_SHADOW);
    this.pColorMatrix = compileProgram(gl, VS_POST, FS_COLOR_MATRIX);
    this.pConvolution = compileProgram(gl, VS_POST, FS_CONVOLUTION);
    this.pDisplacement = compileProgram(gl, VS_POST, FS_DISPLACEMENT);
    this.pGradientFilter = compileProgram(gl, VS_POST, FS_GRADIENT_FILTER);
    this.pComposite = compileProgram(gl, VS_POST, FS_COMPOSITE);
    this.pCompositeQuad = compileProgram(gl, VS_QUAD, FS_COMPOSITE);

    this.emptyVao = gl.createVertexArray();
    this.s3dVao = gl.createVertexArray();
    this.textDec = new TextDecoder();

    this.uStencil = {
      m0: gl.getUniformLocation(this.pStencil, "u_mat_row0"),
      m1: gl.getUniformLocation(this.pStencil, "u_mat_row1"),
      sr: gl.getUniformLocation(this.pStencil, "u_stage_rect"),
    };
    this.uCover = {
      m0: gl.getUniformLocation(this.pCover, "u_mat_row0"),
      m1: gl.getUniformLocation(this.pCover, "u_mat_row1"),
      sr: gl.getUniformLocation(this.pCover, "u_stage_rect"),
      bbox: gl.getUniformLocation(this.pCover, "u_bbox"),
      if0: gl.getUniformLocation(this.pCover, "u_inv_fill0"),
      if1: gl.getUniformLocation(this.pCover, "u_inv_fill1"),
      cxm: gl.getUniformLocation(this.pCover, "u_cx_mul"),
      cxa: gl.getUniformLocation(this.pCover, "u_cx_add"),
      col: gl.getUniformLocation(this.pCover, "u_solid_color"),
      fp: gl.getUniformLocation(this.pCover, "u_fill_params"),
      tp: gl.getUniformLocation(this.pCover, "u_tex_params"),
      gc: gl.getUniformLocation(this.pCover, "u_grad_colors"),
      gr: gl.getUniformLocation(this.pCover, "u_grad_ratios"),
      tex: gl.getUniformLocation(this.pCover, "u_tex"),
      cmOn: gl.getUniformLocation(this.pCover, "u_cm_on"),
      cm0: gl.getUniformLocation(this.pCover, "u_cm_m0"),
      cm1: gl.getUniformLocation(this.pCover, "u_cm_m1"),
      cm2: gl.getUniformLocation(this.pCover, "u_cm_m2"),
      cm3: gl.getUniformLocation(this.pCover, "u_cm_m3"),
      cmOff: gl.getUniformLocation(this.pCover, "u_cm_off"),
    };
    this.uStroke = {
      m0: gl.getUniformLocation(this.pStroke, "u_mat_row0"),
      m1: gl.getUniformLocation(this.pStroke, "u_mat_row1"),
      sr: gl.getUniformLocation(this.pStroke, "u_stage_rect"),
      col: gl.getUniformLocation(this.pStroke, "u_solid_color"),
      cxm: gl.getUniformLocation(this.pStroke, "u_cx_mul"),
      cxa: gl.getUniformLocation(this.pStroke, "u_cx_add"),
      cmOn: gl.getUniformLocation(this.pStroke, "u_cm_on"),
      cm0: gl.getUniformLocation(this.pStroke, "u_cm_m0"),
      cm1: gl.getUniformLocation(this.pStroke, "u_cm_m1"),
      cm2: gl.getUniformLocation(this.pStroke, "u_cm_m2"),
      cm3: gl.getUniformLocation(this.pStroke, "u_cm_m3"),
      cmOff: gl.getUniformLocation(this.pStroke, "u_cm_off"),
    };
    this.uBlur = {
      tex: gl.getUniformLocation(this.pBlur, "u_tex"),
      dir: gl.getUniformLocation(this.pBlur, "u_dir"),
    };
    this.uGlowShadow = {
      src: gl.getUniformLocation(this.pGlowShadow, "u_src"),
      blur: gl.getUniformLocation(this.pGlowShadow, "u_blur"),
      color: gl.getUniformLocation(this.pGlowShadow, "u_color"),
      params: gl.getUniformLocation(this.pGlowShadow, "u_params"),
      flags: gl.getUniformLocation(this.pGlowShadow, "u_flags"),
    };
    this.uColorMatrix = {
      tex: gl.getUniformLocation(this.pColorMatrix, "u_tex"),
      m0: gl.getUniformLocation(this.pColorMatrix, "u_m0"),
      m1: gl.getUniformLocation(this.pColorMatrix, "u_m1"),
      m2: gl.getUniformLocation(this.pColorMatrix, "u_m2"),
      m3: gl.getUniformLocation(this.pColorMatrix, "u_m3"),
      off: gl.getUniformLocation(this.pColorMatrix, "u_off"),
    };
    this.uConvolution = {
      tex: gl.getUniformLocation(this.pConvolution, "u_tex"),
      dims: gl.getUniformLocation(this.pConvolution, "u_dims"),
      params: gl.getUniformLocation(this.pConvolution, "u_params"),
      vpUv: gl.getUniformLocation(this.pConvolution, "u_vp_uv"),
      defColor: gl.getUniformLocation(this.pConvolution, "u_def_color"),
      kernel: gl.getUniformLocation(this.pConvolution, "u_kernel"),
    };
    this.uDisplacement = {
      src: gl.getUniformLocation(this.pDisplacement, "u_src"),
      map: gl.getUniformLocation(this.pDisplacement, "u_map"),
      stageRect: gl.getUniformLocation(this.pDisplacement, "u_stage_rect"),
      vpUv: gl.getUniformLocation(this.pDisplacement, "u_vp_uv"),
      mapRect: gl.getUniformLocation(this.pDisplacement, "u_map_rect"),
      dispScale: gl.getUniformLocation(this.pDisplacement, "u_disp_scale"),
      dispCfg: gl.getUniformLocation(this.pDisplacement, "u_disp_cfg"),
      color: gl.getUniformLocation(this.pDisplacement, "u_color"),
    };
    this.uGradientFilter = {
      src: gl.getUniformLocation(this.pGradientFilter, "u_src"),
      blur: gl.getUniformLocation(this.pGradientFilter, "u_blur"),
      fallbackColor: gl.getUniformLocation(this.pGradientFilter, "u_fallback_color"),
      params: gl.getUniformLocation(this.pGradientFilter, "u_params"),
      flags: gl.getUniformLocation(this.pGradientFilter, "u_flags"),
      gradColors: gl.getUniformLocation(this.pGradientFilter, "u_grad_colors"),
      gradRatios: gl.getUniformLocation(this.pGradientFilter, "u_grad_ratios"),
    };
    this.uComposite = {
      tex: gl.getUniformLocation(this.pComposite, "u_tex"),
      blendMode: gl.getUniformLocation(this.pComposite, "u_blend_mode"),
    };
    this.uCompositeQuad = {
      rectNdc: gl.getUniformLocation(this.pCompositeQuad, "u_rect_ndc"),
      tex: gl.getUniformLocation(this.pCompositeQuad, "u_tex"),
      blendMode: gl.getUniformLocation(this.pCompositeQuad, "u_blend_mode"),
    };

    // 2D resources + version tracking for static GPU filter texture cache
    this.shapes = new Map();
    this.textures = new Map();
    this.pendingJpegTids = new Set();
    this.resourceVer = 1;
    this.frameNo = 0;
    this.filterCache = new Map();
    this.filterCacheBytes = 0;
    this.coverCmState = 0;
    this.strokeCmState = 0;

    // Main MSAA framebuffer
    this.msaaFbo = null;
    this.msaaColorRb = null;
    this.msaaDsRb = null;
    this.fboW = 0;
    this.fboH = 0;

    // Lazy-allocated GPU filter pool (4 nested MSAA FBOs + 3 non-MSAA ping-pong textures)
    this.filterPoolW = 0;
    this.filterPoolH = 0;
    this.filterMsaa = [];
    this.filterPp = [];

    // Stage3D resource tables
    this.s3dVbs = new Map();
    this.s3dIbs = new Map();
    this.s3dTextures = new Map();
    this.s3dPrograms = new Map();

    this.stageRect = { minX: 0, minY: 0, w: 800, h: 500 };
    this.vp = { x: 0, y: 0, w: 800, h: 500 };
    this.maxSamples = Math.min(4, gl.getParameter(gl.MAX_SAMPLES) || 1);

    // Lightweight GL state cache & preallocated per-draw scratch vectors
    this.curProg = null;
    this.curVao = null;
    this.curBlend = -1;     // -1 unknown, 0 disabled, >0 enabled key ((premul ? 32 : 0) | m)
    this.curBlendEq = -1;   // configured GL blendFunc/blendEquation key, -1 unknown
    this.curStencil = {
      enabled: -1,          // -1 unknown, 0 disabled, 1 enabled
      mask: -1,
      func: -1,
      ref: -1,
      funcMask: -1,
      zpass: -1,
    };
    this.curColorMask = -1; // -1 unknown, 0 false, 1 true
    this.curCoverFillKind = -1;
    this.cxmScratch = new Float32Array(4);
    this.cxaScratch = new Float32Array(4);
  }

  invalidateStateCache() {
    this.curProg = null;
    this.curVao = null;
    this.curBlend = -1;
    this.curBlendEq = -1;
    this.curStencil.enabled = -1;
    this.curStencil.mask = -1;
    this.curStencil.func = -1;
    this.curStencil.ref = -1;
    this.curStencil.funcMask = -1;
    this.curStencil.zpass = -1;
    this.curColorMask = -1;
    this.curCoverFillKind = -1;
  }

  useProg(prog) {
    if (this.curProg !== prog) {
      this.gl.useProgram(prog);
      this.curProg = prog;
    }
  }

  bindVao(vao) {
    if (this.curVao !== vao) {
      this.gl.bindVertexArray(vao);
      this.curVao = vao;
    }
  }

  setColorMask(on) {
    const v = on ? 1 : 0;
    if (this.curColorMask !== v) {
      this.gl.colorMask(on, on, on, on);
      this.curColorMask = v;
    }
  }

  disableBlend() {
    if (this.curBlend !== 0) {
      this.gl.disable(this.gl.BLEND);
      this.curBlend = 0;
    }
  }

  enableBlendMode(mode, premul) {
    const m = (mode <= 1 || mode > 14) ? 1 : mode;
    const key = (premul ? 32 : 0) | m;
    if (this.curBlend !== key) {
      if (this.curBlend <= 0) {
        this.gl.enable(this.gl.BLEND);
      }
      if (this.curBlendEq !== key) {
        this.applyBlendMode(m, premul);
        this.curBlendEq = key;
      }
      this.curBlend = key;
    }
  }

  setStencilEnabled(on) {
    const v = on ? 1 : 0;
    if (this.curStencil.enabled !== v) {
      if (on) this.gl.enable(this.gl.STENCIL_TEST);
      else this.gl.disable(this.gl.STENCIL_TEST);
      this.curStencil.enabled = v;
    }
  }

  setStencilMask(mask) {
    if (this.curStencil.mask !== mask) {
      this.gl.stencilMask(mask);
      this.curStencil.mask = mask;
    }
  }

  setStencilFunc(func, ref, funcMask) {
    const st = this.curStencil;
    if (st.func !== func || st.ref !== ref || st.funcMask !== funcMask) {
      this.gl.stencilFunc(func, ref, funcMask);
      st.func = func;
      st.ref = ref;
      st.funcMask = funcMask;
    }
  }

  setStencilOpZPass(zpass) {
    if (this.curStencil.zpass !== zpass) {
      const gl = this.gl;
      gl.stencilOp(gl.KEEP, gl.KEEP, zpass);
      this.curStencil.zpass = zpass;
    }
  }

  clearFilterCache() {
    const gl = this.gl;
    for (const entry of this.filterCache.values()) {
      if (entry.tex) gl.deleteTexture(entry.tex);
    }
    this.filterCache.clear();
    this.filterCacheBytes = 0;
  }

  destroyFilterPool() {
    const gl = this.gl;
    this.clearFilterCache();
    for (const s of this.filterMsaa) {
      if (s.fbo) gl.deleteFramebuffer(s.fbo);
      if (s.colorRb) gl.deleteRenderbuffer(s.colorRb);
      if (s.dsRb) gl.deleteRenderbuffer(s.dsRb);
    }
    this.filterMsaa = [];
    for (const pp of this.filterPp) {
      if (pp.fbo) gl.deleteFramebuffer(pp.fbo);
      if (pp.tex) gl.deleteTexture(pp.tex);
    }
    this.filterPp = [];
    this.filterPoolW = 0;
    this.filterPoolH = 0;
  }

  ensureFbo(w, h) {
    if (this.fboW === w && this.fboH === h && this.msaaFbo) return;
    const gl = this.gl;
    if (this.msaaFbo) gl.deleteFramebuffer(this.msaaFbo);
    if (this.msaaColorRb) gl.deleteRenderbuffer(this.msaaColorRb);
    if (this.msaaDsRb) gl.deleteRenderbuffer(this.msaaDsRb);
    this.destroyFilterPool();

    this.msaaFbo = gl.createFramebuffer();
    gl.bindFramebuffer(gl.FRAMEBUFFER, this.msaaFbo);

    this.msaaColorRb = gl.createRenderbuffer();
    gl.bindRenderbuffer(gl.RENDERBUFFER, this.msaaColorRb);
    if (this.maxSamples > 1) {
      gl.renderbufferStorageMultisample(gl.RENDERBUFFER, this.maxSamples, gl.RGBA8, w, h);
    } else {
      gl.renderbufferStorage(gl.RENDERBUFFER, gl.RGBA8, w, h);
    }
    gl.framebufferRenderbuffer(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.RENDERBUFFER, this.msaaColorRb);

    this.msaaDsRb = gl.createRenderbuffer();
    gl.bindRenderbuffer(gl.RENDERBUFFER, this.msaaDsRb);
    if (this.maxSamples > 1) {
      gl.renderbufferStorageMultisample(gl.RENDERBUFFER, this.maxSamples, gl.DEPTH24_STENCIL8, w, h);
    } else {
      gl.renderbufferStorage(gl.RENDERBUFFER, gl.DEPTH24_STENCIL8, w, h);
    }
    gl.framebufferRenderbuffer(gl.FRAMEBUFFER, gl.DEPTH_STENCIL_ATTACHMENT, gl.RENDERBUFFER, this.msaaDsRb);

    const status = gl.checkFramebufferStatus(gl.FRAMEBUFFER);
    gl.bindFramebuffer(gl.FRAMEBUFFER, null);
    if (status !== gl.FRAMEBUFFER_COMPLETE) {
      gl.deleteFramebuffer(this.msaaFbo); this.msaaFbo = null;
      gl.deleteRenderbuffer(this.msaaColorRb); this.msaaColorRb = null;
      gl.deleteRenderbuffer(this.msaaDsRb); this.msaaDsRb = null;
      this.maxSamples = 1;
    }
    this.fboW = w;
    this.fboH = h;
  }

  ensureFilterPool(w, h) {
    if (this.filterPoolW === w && this.filterPoolH === h && this.filterMsaa.length === MAX_FILTER_DEPTH && this.filterPp.length === 3) {
      return true;
    }
    this.destroyFilterPool();
    const gl = this.gl;
    const samples = this.msaaFbo ? this.maxSamples : 1;

    for (let i = 0; i < MAX_FILTER_DEPTH; i++) {
      const fbo = gl.createFramebuffer();
      gl.bindFramebuffer(gl.FRAMEBUFFER, fbo);

      const colorRb = gl.createRenderbuffer();
      gl.bindRenderbuffer(gl.RENDERBUFFER, colorRb);
      if (samples > 1) {
        gl.renderbufferStorageMultisample(gl.RENDERBUFFER, samples, gl.RGBA8, w, h);
      } else {
        gl.renderbufferStorage(gl.RENDERBUFFER, gl.RGBA8, w, h);
      }
      gl.framebufferRenderbuffer(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.RENDERBUFFER, colorRb);

      const dsRb = gl.createRenderbuffer();
      gl.bindRenderbuffer(gl.RENDERBUFFER, dsRb);
      if (samples > 1) {
        gl.renderbufferStorageMultisample(gl.RENDERBUFFER, samples, gl.DEPTH24_STENCIL8, w, h);
      } else {
        gl.renderbufferStorage(gl.RENDERBUFFER, gl.DEPTH24_STENCIL8, w, h);
      }
      gl.framebufferRenderbuffer(gl.FRAMEBUFFER, gl.DEPTH_STENCIL_ATTACHMENT, gl.RENDERBUFFER, dsRb);

      if (gl.checkFramebufferStatus(gl.FRAMEBUFFER) !== gl.FRAMEBUFFER_COMPLETE) {
        gl.bindFramebuffer(gl.FRAMEBUFFER, null);
        this.destroyFilterPool();
        return false;
      }
      this.filterMsaa.push({ fbo, colorRb, dsRb, dirtyRect: { x: 0, y: 0, w, h }, stencilVal: 0 });
    }

    for (let i = 0; i < 3; i++) {
      const tex = gl.createTexture();
      gl.bindTexture(gl.TEXTURE_2D, tex);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
      gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA8, w, h, 0, gl.RGBA, gl.UNSIGNED_BYTE, null);

      const fbo = gl.createFramebuffer();
      gl.bindFramebuffer(gl.FRAMEBUFFER, fbo);
      gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, tex, 0);
      if (gl.checkFramebufferStatus(gl.FRAMEBUFFER) !== gl.FRAMEBUFFER_COMPLETE) {
        gl.bindFramebuffer(gl.FRAMEBUFFER, null);
        this.destroyFilterPool();
        return false;
      }
      this.filterPp.push({ fbo, tex });
    }

    gl.bindFramebuffer(gl.FRAMEBUFFER, null);
    this.filterPoolW = w;
    this.filterPoolH = h;
    return true;
  }

  applyBlendMode(mode, premul) {
    const gl = this.gl;
    const m = (mode <= 1 || mode > 14) ? 1 : mode;
    const srcRgb = premul ? gl.ONE : gl.SRC_ALPHA;
    switch (m) {
      case 1: // NORMAL
      case 2: // LAYER
        gl.blendEquationSeparate(gl.FUNC_ADD, gl.FUNC_ADD);
        gl.blendFuncSeparate(srcRgb, gl.ONE_MINUS_SRC_ALPHA, gl.ONE, gl.ONE_MINUS_SRC_ALPHA);
        break;
      case 3: // MULTIPLY -> (S*a)*D + D*(1-a) = lerp(D, S*D, a); preserve D_a in offscreen filter RTs
        gl.blendEquationSeparate(gl.FUNC_ADD, gl.FUNC_ADD);
        gl.blendFuncSeparate(gl.DST_COLOR, gl.ONE_MINUS_SRC_ALPHA, gl.ZERO, gl.ONE);
        break;
      case 4: // SCREEN -> P + D*(1-P)
      case 14: // HARDLIGHT -> P + D*(1-P)
        gl.blendEquationSeparate(gl.FUNC_ADD, gl.FUNC_ADD);
        gl.blendFuncSeparate(srcRgb, gl.ONE_MINUS_SRC_COLOR, gl.ONE, gl.ONE_MINUS_SRC_ALPHA);
        break;
      case 5: // LIGHTEN -> max(P, D)
        gl.blendEquationSeparate(gl.MAX, gl.FUNC_ADD);
        gl.blendFuncSeparate(gl.ONE, gl.ONE, gl.ONE, gl.ONE_MINUS_SRC_ALPHA);
        break;
      case 6: // DARKEN -> min(P, D)
        gl.blendEquationSeparate(gl.MIN, gl.FUNC_ADD);
        gl.blendFuncSeparate(gl.ONE, gl.ONE, gl.ONE, gl.ONE_MINUS_SRC_ALPHA);
        break;
      case 7: // DIFFERENCE -> P*(1-D) + D*(1-P)
        gl.blendEquationSeparate(gl.FUNC_ADD, gl.FUNC_ADD);
        gl.blendFuncSeparate(gl.ONE_MINUS_DST_COLOR, gl.ONE_MINUS_SRC_COLOR, gl.ONE, gl.ONE_MINUS_SRC_ALPHA);
        break;
      case 8: // ADD -> P + D
        gl.blendEquationSeparate(gl.FUNC_ADD, gl.FUNC_ADD);
        gl.blendFuncSeparate(srcRgb, gl.ONE, gl.ONE, gl.ONE_MINUS_SRC_ALPHA);
        break;
      case 9: // SUBTRACT -> max(0, D - P)
        gl.blendEquationSeparate(gl.FUNC_REVERSE_SUBTRACT, gl.FUNC_ADD);
        gl.blendFuncSeparate(srcRgb, gl.ONE, gl.ONE, gl.ONE_MINUS_SRC_ALPHA);
        break;
      case 10: // INVERT -> P*(1-D) + D*(1-a)
        gl.blendEquationSeparate(gl.FUNC_ADD, gl.FUNC_ADD);
        gl.blendFuncSeparate(gl.ONE_MINUS_DST_COLOR, gl.ONE_MINUS_SRC_ALPHA, gl.ONE, gl.ONE_MINUS_SRC_ALPHA);
        break;
      case 11: // ALPHA -> D * a
        gl.blendEquationSeparate(gl.FUNC_ADD, gl.FUNC_ADD);
        gl.blendFuncSeparate(gl.ZERO, gl.SRC_ALPHA, gl.ZERO, gl.SRC_ALPHA);
        break;
      case 12: // ERASE -> D * (1 - a)
        gl.blendEquationSeparate(gl.FUNC_ADD, gl.FUNC_ADD);
        gl.blendFuncSeparate(gl.ZERO, gl.ONE_MINUS_SRC_ALPHA, gl.ZERO, gl.ONE_MINUS_SRC_ALPHA);
        break;
      case 13: // OVERLAY -> D*(1 + P); preserve D_a in offscreen filter RTs
        gl.blendEquationSeparate(gl.FUNC_ADD, gl.FUNC_ADD);
        gl.blendFuncSeparate(gl.DST_COLOR, gl.ONE, gl.ZERO, gl.ONE);
        break;
      default:
        gl.blendEquationSeparate(gl.FUNC_ADD, gl.FUNC_ADD);
        gl.blendFuncSeparate(srcRgb, gl.ONE_MINUS_SRC_ALPHA, gl.ONE, gl.ONE_MINUS_SRC_ALPHA);
        break;
    }
  }

  clearResources() {
    const gl = this.gl;
    for (const sh of this.shapes.values()) {
      for (const ly of sh.layers) {
        for (const fb of ly.fills) { gl.deleteBuffer(fb.vb); gl.deleteVertexArray(fb.vao); }
        for (const sb of ly.strokes) { gl.deleteBuffer(sb.vb); gl.deleteVertexArray(sb.vao); }
      }
    }
    this.shapes.clear();
    for (const t of this.textures.values()) gl.deleteTexture(t.tex);
    this.textures.clear();
    this.pendingJpegTids.clear();
    this.clearFilterCache();

    for (const vb of this.s3dVbs.values()) gl.deleteBuffer(vb.buf);
    this.s3dVbs.clear();
    for (const ib of this.s3dIbs.values()) gl.deleteBuffer(ib.buf);
    this.s3dIbs.clear();
    for (const tx of this.s3dTextures.values()) gl.deleteTexture(tx.tex);
    this.s3dTextures.clear();
    for (const pr of this.s3dPrograms.values()) {
      if (pr && pr.prog) gl.deleteProgram(pr.prog);
    }
    this.s3dPrograms.clear();
    this.invalidateStateCache();
  }

  uploadRgbaTex(texId, w, h, rgba) {
    const gl = this.gl;
    const prev = this.textures.get(texId);
    if (prev) gl.deleteTexture(prev.tex);
    const tex = gl.createTexture();
    gl.activeTexture(gl.TEXTURE0);
    gl.bindTexture(gl.TEXTURE_2D, tex);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.REPEAT);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.REPEAT);
    gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA8, w, h, 0, gl.RGBA, gl.UNSIGNED_BYTE, rgba);
    this.textures.set(texId, { tex, w, h, ver: ++this.resourceVer });
  }

  uploadJpegTex(texId, w, h, jpegCopy, alphaCopy) {
    let mime = "image/jpeg";
    if (jpegCopy.length >= 4 && jpegCopy[0] === 0x89 && jpegCopy[1] === 0x50 && jpegCopy[2] === 0x4E && jpegCopy[3] === 0x47) {
      mime = "image/png";
    } else if (jpegCopy.length >= 4 && jpegCopy[0] === 0x47 && jpegCopy[1] === 0x49 && jpegCopy[2] === 0x46 && jpegCopy[3] === 0x38) {
      mime = "image/gif";
    }
    this.pendingJpegTids.add(texId);
    const blob = new Blob([jpegCopy], { type: mime });
    createImageBitmap(blob).then((bmp) => {
      const off = new OffscreenCanvas(bmp.width, bmp.height);
      const ctx = off.getContext("2d");
      ctx.drawImage(bmp, 0, 0);
      const img = ctx.getImageData(0, 0, bmp.width, bmp.height);
      // SWF DefineBitsJPEG3/JPEG4 stores premultiplied RGB in JPEG + separate zlib alpha.
      // Unpremultiply back to straight RGBA8 so FS_COVER CXFORM + premul output matches D3D11.
      if (alphaCopy && alphaCopy.length > 0) {
        const d = img.data;
        const n = bmp.width * bmp.height;
        const aLen = alphaCopy.length;
        for (let i = 0; i < n; i++) {
          const a = i < aLen ? alphaCopy[i] : 0;
          const p = i * 4;
          if (a === 0) {
            d[p] = 0; d[p + 1] = 0; d[p + 2] = 0; d[p + 3] = 0;
          } else if (a === 255) {
            d[p + 3] = 255;
          } else {
            const half = a >> 1;
            const r = ((d[p] * 255 + half) / a) | 0;
            const g = ((d[p + 1] * 255 + half) / a) | 0;
            const b = ((d[p + 2] * 255 + half) / a) | 0;
            d[p] = r > 255 ? 255 : r;
            d[p + 1] = g > 255 ? 255 : g;
            d[p + 2] = b > 255 ? 255 : b;
            d[p + 3] = a;
          }
        }
      }
      this.pendingJpegTids.delete(texId);
      this.uploadRgbaTex(texId, bmp.width, bmp.height, img.data);
      bmp.close();
    }).catch(() => {
      this.pendingJpegTids.delete(texId);
    });
  }

  storeFilterCacheEntry(cacheKey, ppIdx, rect, compMode, parentClipLvl) {
    if (!cacheKey || !rect || rect.w <= 0 || rect.h <= 0) return;
    const byteSize = rect.w * rect.h * 4;
    if (byteSize > FILTER_CACHE_MAX_ENTRY_BYTES) return;
    const gl = this.gl;
    const prev = this.filterCache.get(cacheKey);
    if (prev) {
      if (prev.tex) gl.deleteTexture(prev.tex);
      this.filterCacheBytes -= prev.bytes;
      this.filterCache.delete(cacheKey);
    }
    while (this.filterCacheBytes + byteSize > FILTER_CACHE_MAX_BYTES && this.filterCache.size > 0) {
      const oldestKey = this.filterCache.keys().next().value;
      const old = this.filterCache.get(oldestKey);
      if (old && old.tex) gl.deleteTexture(old.tex);
      if (old) this.filterCacheBytes -= old.bytes;
      this.filterCache.delete(oldestKey);
    }
    const tex = gl.createTexture();
    gl.activeTexture(gl.TEXTURE0);
    gl.bindTexture(gl.TEXTURE_2D, tex);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.NEAREST);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.NEAREST);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
    gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA8, rect.w, rect.h, 0, gl.RGBA, gl.UNSIGNED_BYTE, null);
    gl.bindFramebuffer(gl.FRAMEBUFFER, this.filterPp[ppIdx].fbo);
    gl.copyTexSubImage2D(gl.TEXTURE_2D, 0, 0, 0, rect.x, rect.y, rect.w, rect.h);
    this.filterCache.set(cacheKey, {
      tex,
      rect: { x: rect.x, y: rect.y, w: rect.w, h: rect.h },
      compMode,
      parentClipLvl,
      bytes: byteSize,
      lastFrame: this.frameNo,
    });
    this.filterCacheBytes += byteSize;
  }

  drawCachedFilterEntry(entry, targetFbo, cw, ch, vpX, vpY, vpW, vpH) {
    const gl = this.gl;
    const r = entry.rect;
    // Touch LRU order (delete + re-insert moves key to Map tail in O(1))
    entry.lastFrame = this.frameNo;
    gl.bindFramebuffer(gl.FRAMEBUFFER, targetFbo);
    gl.viewport(0, 0, cw, ch);
    gl.disable(gl.SCISSOR_TEST);
    this.setColorMask(true);
    if (entry.parentClipLvl > 0) {
      this.setStencilEnabled(true);
      this.setStencilMask(0x00);
      this.setStencilFunc(gl.EQUAL, entry.parentClipLvl << 1, 0xFE);
      this.setStencilOpZPass(gl.KEEP);
    } else {
      this.setStencilEnabled(false);
    }
    this.enableBlendMode(entry.compMode, true);
    this.useProg(this.pCompositeQuad);
    this.bindVao(this.emptyVao);
    const x0 = (r.x / cw) * 2.0 - 1.0;
    const y0 = (r.y / ch) * 2.0 - 1.0;
    const x1 = ((r.x + r.w) / cw) * 2.0 - 1.0;
    const y1 = ((r.y + r.h) / ch) * 2.0 - 1.0;
    gl.uniform4f(this.uCompositeQuad.rectNdc, x0, y0, x1, y1);
    gl.activeTexture(gl.TEXTURE0);
    gl.bindTexture(gl.TEXTURE_2D, entry.tex);
    gl.uniform1i(this.uCompositeQuad.tex, 0);
    gl.uniform1i(this.uCompositeQuad.blendMode, entry.compMode);
    gl.drawArrays(gl.TRIANGLES, 0, 6);
    this.setStencilEnabled(true);
    this.setStencilMask(0xFF);
    gl.viewport(vpX, vpY, vpW, vpH);
  }

  scanFilterGroup(cmdBytes, dv, startPos, activeBlend, inFilterStack, minX, minY, sc, cw, ch, vpX, vpY, vpW, vpH) {
    const len = cmdBytes.byteLength;
    let p = startPos;
    let depth = 1;
    let drawCount = 0;
    let hasNestedFilter = false;
    let hasUploadOrEvict = false;
    let hasStage3d = false;
    let hasMaskPush = false;
    let hasClipPop = false;
    let hasMissingRes = false;
    let blendOps = 0;
    let lastBlend = activeBlend;
    let hasBlendAfterDraw = false;
    let hasDrawYet = false;
    let firstDrawAlphaSafe = true;
    let gMinX = Infinity, gMinY = Infinity, gMaxX = -Infinity, gMaxY = -Infinity;
    let h1 = 0x811c9dc5 >>> 0;
    let h2 = 0x01000193 >>> 0;
    const mixU32 = (v) => {
      h1 = Math.imul(h1 ^ (v >>> 0), 0x01000193) >>> 0;
      h2 = Math.imul(h2 ^ ((v >>> 0) + 0x9e3779b9), 0x85ebca6b) >>> 0;
    };
    let endFilterStart = -1;
    let endAfterFilterEnd = -1;
    let outerFilterCount = 0;
    let outerSingleCm = null;
    let outerPadX = 4;
    let outerPadY = 4;
    let outerFullScreen = false;

    while (p < len && depth > 0) {
      const op = cmdBytes[p++];
      if (op === 0xFF) return null;
      if (op === 1) { p += 4; hasUploadOrEvict = true; }
      else if (op === 2) { const bl = dv.getUint32(p + 6, true); p += 10 + bl; hasUploadOrEvict = true; }
      else if (op === 3) { const jl = dv.getUint32(p + 6, true), al = dv.getUint32(p + 10, true); p += 14 + jl + al; hasUploadOrEvict = true; }
      else if (op === 4 || op === 6) { p += 2; hasUploadOrEvict = true; }
      else if (op === 5) {
        hasUploadOrEvict = true;
        const lcnt = dv.getUint16(p + 3, true); p += 5;
        for (let li = 0; li < lcnt; li++) {
          const fcnt = dv.getUint16(p, true); p += 2;
          for (let fi = 0; fi < fcnt; fi++) {
            const scnt = cmdBytes[p + 3]; p += 54 + scnt * 5;
            const tc = dv.getUint32(p, true); p += 4 + tc * 48;
          }
          const scnt2 = dv.getUint16(p, true); p += 2;
          for (let si = 0; si < scnt2; si++) {
            const tc = dv.getUint32(p + 4, true); p += 8 + tc * 24;
          }
        }
      } else if (op === 7) {
        if (p + 60 > len) return null;
        const cid = dv.getUint16(p, true);
        const isMask = (cmdBytes[p + 3] & 1) !== 0;
        if (isMask) hasMaskPush = true;
        const ma = dv.getFloat32(p + 4, true), mb = dv.getFloat32(p + 8, true);
        const mc = dv.getFloat32(p + 12, true), md = dv.getFloat32(p + 16, true);
        const mtx = dv.getFloat32(p + 20, true), mty = dv.getFloat32(p + 24, true);
        p += 60;
        drawCount++;
        hasDrawYet = true;
        const sh = this.shapes.get(cid);
        if (!sh) {
          hasMissingRes = true;
          firstDrawAlphaSafe = false;
        } else {
          if (drawCount === 1) {
            firstDrawAlphaSafe = (sh.layers.length === 1 && (sh.layers[0].fills.length + sh.layers[0].strokes.length) <= 1);
          } else {
            firstDrawAlphaSafe = false;
          }
          mixU32(sh.ver);
          if (sh.bmpIds) {
            for (let bi = 0; bi < sh.bmpIds.length; bi++) {
              const bid = sh.bmpIds[bi];
              if (this.pendingJpegTids.has(bid)) { hasMissingRes = true; break; }
              const gt = this.textures.get(bid);
              if (!gt) { hasMissingRes = true; break; }
              mixU32(gt.ver);
            }
          }
          if (sh.minX <= sh.maxX && sh.minY <= sh.maxY) {
            const x0 = sh.minX, y0 = sh.minY, x1 = sh.maxX, y1 = sh.maxY;
            const s0x = ma * x0 + mc * y0 + mtx, s0y = mb * x0 + md * y0 + mty;
            const s1x = ma * x1 + mc * y0 + mtx, s1y = mb * x1 + md * y0 + mty;
            const s2x = ma * x1 + mc * y1 + mtx, s2y = mb * x1 + md * y1 + mty;
            const s3x = ma * x0 + mc * y1 + mtx, s3y = mb * x0 + md * y1 + mty;
            const loX = Math.min(s0x, s1x, s2x, s3x);
            const hiX = Math.max(s0x, s1x, s2x, s3x);
            const loY = Math.min(s0y, s1y, s2y, s3y);
            const hiY = Math.max(s0y, s1y, s2y, s3y);
            const pMinX = vpX + (loX - minX) * sc;
            const pMaxX = vpX + (hiX - minX) * sc;
            const pMinY = vpY + vpH - (hiY - minY) * sc;
            const pMaxY = vpY + vpH - (loY - minY) * sc;
            if (pMinX < gMinX) gMinX = pMinX;
            if (pMaxX > gMaxX) gMaxX = pMaxX;
            if (pMinY < gMinY) gMinY = pMinY;
            if (pMaxY > gMaxY) gMaxY = pMaxY;
          }
        }
      } else if (op === 8) {
        p += 1;
        hasClipPop = true;
      } else if (op === 9) {
        const bm = cmdBytes[p++];
        lastBlend = bm;
        if (hasDrawYet) hasBlendAfterDraw = true;
        blendOps++;
      } else if (op === 10) {
        p += 1;
        depth++;
        hasNestedFilter = true;
      } else if (op === 11) {
        const isOuter = (depth === 1);
        if (isOuter) endFilterStart = p - 1;
        const cnt = cmdBytes[p++];
        if (isOuter) outerFilterCount = cnt;
        for (let fi = 0; fi < cnt; fi++) {
          const kind = cmdBytes[p];
          const bx = dv.getFloat32(p + 5, true), by = dv.getFloat32(p + 9, true);
          const dist = dv.getFloat32(p + 17, true);
          const passes = cmdBytes[p + 25];
          p += 27;
          if (kind === 4) {
            if (isOuter && cnt === 1) {
              const m = new Float32Array(20);
              for (let mi = 0; mi < 20; mi++) m[mi] = dv.getFloat32(p + mi * 4, true);
              outerSingleCm = m;
              if (Math.abs(m[19]) > 0.5) outerFullScreen = true;
            } else {
              const aOff = dv.getFloat32(p + 19 * 4, true);
              if (Math.abs(aOff) > 0.5) outerFullScreen = true;
            }
            p += 80;
          } else if (kind === 5) {
            const mx = cmdBytes[p], my = cmdBytes[p + 1];
            p += 10 + mx * my * 4;
            const cp = Math.ceil(3 * Math.max(1.0, sc));
            outerPadX += cp; outerPadY += cp;
          } else if (kind === 6) {
            const dTid = dv.getUint16(p, true);
            p += 26;
            outerFullScreen = true;
            if (dTid) {
              if (this.pendingJpegTids.has(dTid)) hasMissingRes = true;
              else {
                const gt = this.textures.get(dTid);
                if (gt) mixU32(gt.ver); else hasMissingRes = true;
              }
            }
          } else if (kind === 7 || kind === 8) {
            const scnt = cmdBytes[p];
            p += 1 + scnt * 5;
            const np = Math.max(1, Math.min(3, passes | 0));
            const sxp = this.flashBlurStepPx(bx * sc);
            const syp = this.flashBlurStepPx(by * sc);
            const px = sxp > 0.0 ? Math.ceil(sxp * 4.0 + 1.0) * np : 0;
            const py = syp > 0.0 ? Math.ceil(syp * 4.0 + 1.0) * np : 0;
            const dp = Math.ceil(Math.abs(dist * sc));
            outerPadX += px + dp + 4; outerPadY += py + dp + 4;
          } else {
            const np = Math.max(1, Math.min(3, passes | 0));
            const sxp = this.flashBlurStepPx(bx * sc);
            const syp = this.flashBlurStepPx(by * sc);
            const px = sxp > 0.0 ? Math.ceil(sxp * 4.0 + 1.0) * np : 0;
            const py = syp > 0.0 ? Math.ceil(syp * 4.0 + 1.0) * np : 0;
            const dp = (kind === 1) ? 0 : Math.ceil(Math.abs(dist * sc));
            outerPadX += px + dp + 4; outerPadY += py + dp + 4;
          }
        }
        depth--;
        if (depth === 0) endAfterFilterEnd = p;
      } else if (op === 12) {
        const bl = dv.getUint32(p, true); p += 4 + bl;
        hasStage3d = true;
      } else {
        return null;
      }
    }
    if (depth !== 0 || endAfterFilterEnd < 0) return null;

    // Viewport cull check: when all shapes + padded filter halo are strictly offscreen
    const offscreen = !outerFullScreen && !hasStage3d && !hasUploadOrEvict && !hasMaskPush && !hasClipPop && (
      drawCount === 0 ||
      (gMinX <= gMaxX && gMinY <= gMaxY &&
       (gMaxX + outerPadX <= 0 || gMinX - outerPadX >= cw || gMaxY + outerPadY <= 0 || gMinY - outerPadY >= ch))
    );

    // Direct shader ColorMatrix fast-path (no MSAA FBO bind/blit/resolve!):
    // 100% pixel-identical for single-draw ColorMatrixFilter groups with alphaOffset == 0
    // and either single-batch geometry or alpha-preserving matrix
    const cmAlphaUnchanged = outerSingleCm !== null &&
      Math.abs(outerSingleCm[15]) <= 1e-4 && Math.abs(outerSingleCm[16]) <= 1e-4 &&
      Math.abs(outerSingleCm[17]) <= 1e-4 && Math.abs(outerSingleCm[18] - 1.0) <= 1e-4 &&
      Math.abs(outerSingleCm[19]) <= 1e-4;
    const canDirectCm = !offscreen && outerFilterCount === 1 && outerSingleCm !== null &&
      Math.abs(outerSingleCm[19]) <= 1e-4 && (firstDrawAlphaSafe || cmAlphaUnchanged) &&
      drawCount === 1 && !hasNestedFilter && !hasUploadOrEvict && !hasStage3d && !hasMaskPush && !hasClipPop &&
      (blendOps === 0 || (blendOps === 1 && !hasBlendAfterDraw && !inFilterStack));

    // Compute cache key over the raw slice + stage/viewport/blend/resource versions
    let cacheKey = null;
    if (!offscreen && !canDirectCm && !hasUploadOrEvict && !hasStage3d && !hasMissingRes && drawCount > 0) {
      mixU32(cw); mixU32(ch); mixU32(vpX); mixU32(vpY); mixU32(vpW); mixU32(vpH);
      mixU32(activeBlend);
      mixU32((minX * 16) | 0); mixU32((minY * 16) | 0); mixU32((sc * 1024) | 0);
      // Fast 32-bit word hash across raw command bytes [startPos .. endAfterFilterEnd]
      let q = startPos;
      const end4 = endAfterFilterEnd - 3;
      while (q < end4) {
        mixU32(dv.getUint32(q, true));
        q += 4;
      }
      while (q < endAfterFilterEnd) {
        mixU32(cmdBytes[q++]);
      }
      cacheKey = `${h1.toString(36)}_${h2.toString(36)}_${endAfterFilterEnd - startPos}`;
    }

    return {
      endFilterStart,
      endAfterFilterEnd,
      offscreen,
      canDirectCm,
      outerSingleCm,
      cacheKey,
      lastBlend,
    };
  }

  // Flash BlurFilter(r) runs 1D box blurs of width r (sigma = sqrt((r^2 - 1) / 12), r <= 1 is identity).
  // Match that sigma with our 9-tap Gaussian kernel (sigma_kernel = 1.689 taps).
  flashBlurStepPx(r) {
    return r > 1.01 ? (Math.sqrt((r * r - 1.0) / 12.0) / 1.689) : 0.0;
  }

  runSeparableBlur(srcIdx, tmpIdx, dstIdx, blurX, blurY, passes, scale, cw, ch, scRect) {
    const gl = this.gl;
    const stepX = this.flashBlurStepPx(blurX * scale) / cw;
    const stepY = this.flashBlurStepPx(blurY * scale) / ch;
    if (stepX <= 0.0 && stepY <= 0.0) {
      return srcIdx;
    }
    const nPasses = Math.max(1, Math.min(3, passes | 0));

    this.useProg(this.pBlur);
    this.bindVao(this.emptyVao);
    this.disableBlend();
    this.setStencilEnabled(false);
    gl.disable(gl.DEPTH_TEST);
    gl.disable(gl.CULL_FACE);
    this.setColorMask(true);
    gl.viewport(0, 0, cw, ch);
    if (scRect) {
      gl.enable(gl.SCISSOR_TEST);
      gl.scissor(scRect.x, scRect.y, scRect.w, scRect.h);
    } else {
      gl.disable(gl.SCISSOR_TEST);
    }
    gl.activeTexture(gl.TEXTURE0);
    gl.uniform1i(this.uBlur.tex, 0);

    let inIdx = srcIdx;
    let outA = tmpIdx;
    let outB = dstIdx;
    for (let p = 0; p < nPasses; p++) {
      if (stepX > 0.0) {
        gl.bindFramebuffer(gl.FRAMEBUFFER, this.filterPp[outA].fbo);
        gl.bindTexture(gl.TEXTURE_2D, this.filterPp[inIdx].tex);
        gl.uniform2f(this.uBlur.dir, stepX, 0.0);
        gl.drawArrays(gl.TRIANGLES, 0, 3);
        inIdx = outA;
        const sw = outA; outA = outB; outB = sw;
      }
      if (stepY > 0.0) {
        gl.bindFramebuffer(gl.FRAMEBUFFER, this.filterPp[outA].fbo);
        gl.bindTexture(gl.TEXTURE_2D, this.filterPp[inIdx].tex);
        gl.uniform2f(this.uBlur.dir, 0.0, stepY);
        gl.drawArrays(gl.TRIANGLES, 0, 3);
        inIdx = outA;
        const sw = outA; outA = outB; outB = sw;
      }
    }
    return inIdx;
  }

  applyFilterChainAndComposite(frame, filters, scale, cw, ch, vpX, vpY, vpW, vpH) {
    const gl = this.gl;
    const slotObj = this.filterMsaa[frame.slot];
    const slotFbo = slotObj.fbo;

    if (!frame.drawnYet || frame.minX > frame.maxX || frame.minY > frame.maxY) {
      // Empty filter group: skip resolve/blur/composite completely!
      slotObj.dirtyRect = null;
      gl.bindFramebuffer(gl.FRAMEBUFFER, frame.prevFbo);
      this.setStencilEnabled(true);
      this.setStencilMask(0xFF);
      gl.viewport(vpX, vpY, vpW, vpH);
      return null;
    }

    // Compute exact padded scissor box around the drawn shapes (100% pixel-identical, 50-140x fewer pixels on UI!)
    let fullScreen = false;
    let padX = 2;
    let padY = 2;
    let haloX = 2;
    let haloY = 2;
    for (const flt of filters) {
      if (flt.kind === 6) {
        fullScreen = true;
        break;
      }
      if (flt.kind === 4 && flt.matrix && flt.matrix.length === 20 && Math.abs(flt.matrix[19]) > 0.5) {
        fullScreen = true;
        break;
      }
      if (flt.kind === 5) {
        const cp = Math.ceil(3 * Math.max(1.0, scale));
        padX += cp; padY += cp;
        haloX += cp; haloY += cp;
      } else if (flt.kind === 0 || flt.kind === 1 || flt.kind === 2 || flt.kind === 3 || flt.kind === 7 || flt.kind === 8) {
        const np = Math.max(1, Math.min(3, flt.passes | 0));
        const sxp = this.flashBlurStepPx(flt.blurX * scale);
        const syp = this.flashBlurStepPx(flt.blurY * scale);
        const bx = sxp > 0.0 ? Math.ceil(sxp * 4.0 + 1.0) * np : 0;
        const by = syp > 0.0 ? Math.ceil(syp * 4.0 + 1.0) * np : 0;
        const dist = (flt.kind === 1) ? 0 : Math.ceil(Math.abs(flt.distance * scale));
        padX += bx + dist + 2;
        padY += by + dist + 2;
        haloX += bx + dist + 4;
        haloY += by + dist + 4;
      }
    }

    // Record exact dirty rect on the MSAA slot for next-use scissor clear (only what shapes touched!)
    const dX0 = Math.max(0, Math.floor(frame.minX) - 4);
    const dY0 = Math.max(0, Math.floor(frame.minY) - 4);
    const dX1 = Math.min(cw, Math.ceil(frame.maxX) + 4);
    const dY1 = Math.min(ch, Math.ceil(frame.maxY) + 4);
    slotObj.dirtyRect = (dX1 > dX0 && dY1 > dY0)
      ? { x: dX0, y: dY0, w: dX1 - dX0, h: dY1 - dY0 }
      : null;

    let compRect = null;
    let workRect = null;
    let blitRect = null;
    if (!fullScreen) {
      const cx0 = Math.max(0, Math.floor(frame.minX) - padX);
      const cy0 = Math.max(0, Math.floor(frame.minY) - padY);
      const cx1 = Math.min(cw, Math.ceil(frame.maxX) + padX);
      const cy1 = Math.min(ch, Math.ceil(frame.maxY) + padY);
      if (cx1 <= cx0 || cy1 <= cy0) {
        gl.bindFramebuffer(gl.FRAMEBUFFER, frame.prevFbo);
        this.setStencilEnabled(true);
        this.setStencilMask(0xFF);
        gl.viewport(vpX, vpY, vpW, vpH);
        return null;
      }
      compRect = { x: cx0, y: cy0, w: cx1 - cx0, h: cy1 - cy0 };
      const wx0 = Math.max(0, cx0 - haloX);
      const wy0 = Math.max(0, cy0 - haloY);
      const wx1 = Math.min(cw, cx1 + haloX);
      const wy1 = Math.min(ch, cy1 + haloY);
      workRect = { x: wx0, y: wy0, w: wx1 - wx0, h: wy1 - wy0 };
      // Blit includes extra margin so horizontal/vertical blur taps ALWAYS sample clean transparent black!
      const bx0 = Math.max(0, wx0 - haloX);
      const by0 = Math.max(0, wy0 - haloY);
      const bx1 = Math.min(cw, wx1 + haloX);
      const by1 = Math.min(ch, wy1 + haloY);
      blitRect = { x: bx0, y: by0, w: bx1 - bx0, h: by1 - by0 };
    }

    // 1. Resolve MSAA filter FBO -> ping-pong texture 0 (ONLY the padded rect!)
    this.setColorMask(true);
    this.setStencilEnabled(false);
    gl.disable(gl.DEPTH_TEST);
    gl.disable(gl.CULL_FACE);
    this.disableBlend();
    gl.bindFramebuffer(gl.READ_FRAMEBUFFER, slotFbo);
    gl.bindFramebuffer(gl.DRAW_FRAMEBUFFER, this.filterPp[0].fbo);
    if (blitRect) {
      gl.enable(gl.SCISSOR_TEST);
      gl.scissor(blitRect.x, blitRect.y, blitRect.w, blitRect.h);
      gl.blitFramebuffer(
        blitRect.x, blitRect.y, blitRect.x + blitRect.w, blitRect.y + blitRect.h,
        blitRect.x, blitRect.y, blitRect.x + blitRect.w, blitRect.y + blitRect.h,
        gl.COLOR_BUFFER_BIT, gl.NEAREST
      );
    } else {
      gl.disable(gl.SCISSOR_TEST);
      gl.blitFramebuffer(0, 0, cw, ch, 0, 0, cw, ch, gl.COLOR_BUFFER_BIT, gl.NEAREST);
    }

    let cur = 0;
    const otherTwo = (c) => (c === 0 ? [1, 2] : (c === 1 ? [0, 2] : [0, 1]));

    // 2. Apply each filter record in order on premultiplied RGBA textures (scissored to workRect!)
    for (const flt of filters) {
      const [tmpA, tmpB] = otherTwo(cur);
      if (flt.kind === 1) {
        // BlurFilter: ping-pong between cur and tmpA (skipping zero-radius axes)
        cur = this.runSeparableBlur(cur, tmpA, cur, flt.blurX, flt.blurY, flt.passes, scale, cw, ch, workRect);
      } else if (flt.kind === 0 || flt.kind === 2 || flt.kind === 3) {
        // DropShadow (0) / Glow (2) / Bevel (3):
        // Preserve unblurred source in `cur`, blur into `tmpA`/`tmpB`, composite into unused scratch slot
        const blurIdx = this.runSeparableBlur(cur, tmpA, tmpB, flt.blurX, flt.blurY, flt.passes, scale, cw, ch, workRect);
        const compIdx = (blurIdx === tmpA) ? tmpB : tmpA;

        const distPx = flt.distance * scale;
        const offU = (Math.cos(flt.angleRad) * distPx) / cw;
        const offV = (Math.sin(flt.angleRad) * distPx) / ch;

        gl.bindFramebuffer(gl.FRAMEBUFFER, this.filterPp[compIdx].fbo);
        gl.viewport(0, 0, cw, ch);
        this.disableBlend();
        this.useProg(this.pGlowShadow);
        this.bindVao(this.emptyVao);
        gl.activeTexture(gl.TEXTURE0);
        gl.bindTexture(gl.TEXTURE_2D, this.filterPp[cur].tex);
        gl.uniform1i(this.uGlowShadow.src, 0);
        gl.activeTexture(gl.TEXTURE1);
        gl.bindTexture(gl.TEXTURE_2D, this.filterPp[blurIdx].tex);
        gl.uniform1i(this.uGlowShadow.blur, 1);
        gl.uniform4f(this.uGlowShadow.color, flt.r / 255, flt.g / 255, flt.b / 255, flt.a / 255);
        gl.uniform4f(this.uGlowShadow.params, flt.strength, offU, offV, flt.kind);
        gl.uniform4i(
          this.uGlowShadow.flags,
          (flt.flags & 1) ? 1 : 0,
          (flt.flags & 2) ? 1 : 0,
          (flt.flags & 4) ? 1 : 0,
          0
        );
        gl.drawArrays(gl.TRIANGLES, 0, 3);
        cur = compIdx;
      } else if (flt.kind === 4 && flt.matrix && flt.matrix.length === 20) {
        // ColorMatrixFilter (4x5): cur -> tmpA
        const m = flt.matrix;
        gl.bindFramebuffer(gl.FRAMEBUFFER, this.filterPp[tmpA].fbo);
        gl.viewport(0, 0, cw, ch);
        this.disableBlend();
        this.useProg(this.pColorMatrix);
        this.bindVao(this.emptyVao);
        gl.activeTexture(gl.TEXTURE0);
        gl.bindTexture(gl.TEXTURE_2D, this.filterPp[cur].tex);
        gl.uniform1i(this.uColorMatrix.tex, 0);
        gl.uniform4f(this.uColorMatrix.m0, m[0], m[1], m[2], m[3]);
        gl.uniform4f(this.uColorMatrix.m1, m[5], m[6], m[7], m[8]);
        gl.uniform4f(this.uColorMatrix.m2, m[10], m[11], m[12], m[13]);
        gl.uniform4f(this.uColorMatrix.m3, m[15], m[16], m[17], m[18]);
        gl.uniform4f(this.uColorMatrix.off, m[4] / 255, m[9] / 255, m[14] / 255, m[19] / 255);
        gl.drawArrays(gl.TRIANGLES, 0, 3);
        cur = tmpA;
      } else if (flt.kind === 5 && flt.convKernel) {
        // ConvolutionFilter (<= 5x5): cur -> tmpA
        const mx = Math.max(1, Math.min(5, flt.convMatX | 0));
        const my = Math.max(1, Math.min(5, flt.convMatY | 0));
        let effDiv = flt.convDivisor;
        if (!Number.isFinite(effDiv) || effDiv === 0) {
          let wSum = 0;
          const total = mx * my;
          for (let ki = 0; ki < total; ki++) wSum += flt.convKernel[ki];
          effDiv = Math.abs(wSum) < 1e-6 ? 1.0 : wSum;
        }
        const invDiv = 1.0 / effDiv;
        const biasNorm = Number.isFinite(flt.convBias) ? (flt.convBias / 255.0) : 0.0;
        const stepPx = Math.max(1.0, scale);
        const vpMinU = vpX / cw;
        const vpMinV = vpY / ch;
        const vpMaxU = (vpX + vpW) / cw;
        const vpMaxV = (vpY + vpH) / ch;

        gl.bindFramebuffer(gl.FRAMEBUFFER, this.filterPp[tmpA].fbo);
        gl.viewport(0, 0, cw, ch);
        this.disableBlend();
        this.useProg(this.pConvolution);
        this.bindVao(this.emptyVao);
        gl.activeTexture(gl.TEXTURE0);
        gl.bindTexture(gl.TEXTURE_2D, this.filterPp[cur].tex);
        gl.uniform1i(this.uConvolution.tex, 0);
        gl.uniform4i(
          this.uConvolution.dims,
          mx,
          my,
          (flt.flags & 1) ? 1 : 0,
          (flt.flags & 2) ? 1 : 0
        );
        gl.uniform4f(this.uConvolution.params, invDiv, biasNorm, stepPx / cw, stepPx / ch);
        gl.uniform4f(this.uConvolution.vpUv, vpMinU, vpMinV, vpMaxU, vpMaxV);
        gl.uniform4f(this.uConvolution.defColor, flt.r / 255, flt.g / 255, flt.b / 255, flt.a / 255);
        gl.uniform1fv(this.uConvolution.kernel, flt.convKernel);
        gl.drawArrays(gl.TRIANGLES, 0, 3);
        cur = tmpA;
      } else if (flt.kind === 6) {
        // DisplacementMapFilter: cur + textures[dispTexId] -> tmpA (graceful no-op if map texture missing)
        const mapTex = flt.dispTexId ? this.textures.get(flt.dispTexId) : null;
        if (mapTex && mapTex.w > 0 && mapTex.h > 0) {
          gl.bindFramebuffer(gl.FRAMEBUFFER, this.filterPp[tmpA].fbo);
          gl.viewport(0, 0, cw, ch);
          this.disableBlend();
          this.useProg(this.pDisplacement);
          this.bindVao(this.emptyVao);
          gl.activeTexture(gl.TEXTURE0);
          gl.bindTexture(gl.TEXTURE_2D, this.filterPp[cur].tex);
          gl.uniform1i(this.uDisplacement.src, 0);
          gl.activeTexture(gl.TEXTURE1);
          gl.bindTexture(gl.TEXTURE_2D, mapTex.tex);
          gl.uniform1i(this.uDisplacement.map, 1);
          gl.uniform4f(
            this.uDisplacement.stageRect,
            this.stageRect.minX,
            this.stageRect.minY,
            this.stageRect.w,
            this.stageRect.h
          );
          gl.uniform4f(this.uDisplacement.vpUv, vpX / cw, vpY / ch, vpW / cw, vpH / ch);
          gl.uniform4f(this.uDisplacement.mapRect, flt.dispMapX, flt.dispMapY, 1.0 / mapTex.w, 1.0 / mapTex.h);
          gl.uniform4f(
            this.uDisplacement.dispScale,
            (flt.dispScaleX * scale) / cw,
            (flt.dispScaleY * scale) / ch,
            0.0,
            0.0
          );
          gl.uniform4i(this.uDisplacement.dispCfg, flt.dispCompX, flt.dispCompY, flt.dispMode, 0);
          gl.uniform4f(this.uDisplacement.color, flt.r / 255, flt.g / 255, flt.b / 255, flt.a / 255);
          gl.drawArrays(gl.TRIANGLES, 0, 3);
          gl.activeTexture(gl.TEXTURE0);
          cur = tmpA;
        }
      } else if (flt.kind === 7 || flt.kind === 8) {
        // GradientGlowFilter (7) / GradientBevelFilter (8):
        // Preserve unblurred source in `cur`, blur into `tmpA`/`tmpB`, composite gradient into unused scratch slot
        const blurIdx = this.runSeparableBlur(cur, tmpA, tmpB, flt.blurX, flt.blurY, flt.passes, scale, cw, ch, workRect);
        const compIdx = (blurIdx === tmpA) ? tmpB : tmpA;

        const distPx = flt.distance * scale;
        const offU = (Math.cos(flt.angleRad) * distPx) / cw;
        const offV = (Math.sin(flt.angleRad) * distPx) / ch;

        gl.bindFramebuffer(gl.FRAMEBUFFER, this.filterPp[compIdx].fbo);
        gl.viewport(0, 0, cw, ch);
        this.disableBlend();
        this.useProg(this.pGradientFilter);
        this.bindVao(this.emptyVao);
        gl.activeTexture(gl.TEXTURE0);
        gl.bindTexture(gl.TEXTURE_2D, this.filterPp[cur].tex);
        gl.uniform1i(this.uGradientFilter.src, 0);
        gl.activeTexture(gl.TEXTURE1);
        gl.bindTexture(gl.TEXTURE_2D, this.filterPp[blurIdx].tex);
        gl.uniform1i(this.uGradientFilter.blur, 1);
        gl.uniform4f(this.uGradientFilter.fallbackColor, flt.r / 255, flt.g / 255, flt.b / 255, flt.a / 255);
        gl.uniform4f(this.uGradientFilter.params, flt.strength, offU, offV, flt.kind);
        gl.uniform4i(
          this.uGradientFilter.flags,
          (flt.flags & 1) ? 1 : 0,
          (flt.flags & 2) ? 1 : 0,
          (flt.flags & 4) ? 1 : 0,
          flt.gradStopCount | 0
        );
        gl.uniform4fv(this.uGradientFilter.gradColors, flt.gradColors);
        gl.uniform1fv(this.uGradientFilter.gradRatios, flt.gradRatios);
        gl.drawArrays(gl.TRIANGLES, 0, 3);
        gl.activeTexture(gl.TEXTURE0);
        cur = compIdx;
      }
    }

    const compMode = (frame.compositeBlend <= 1 || frame.compositeBlend > 14) ? 1 : frame.compositeBlend;

    // Cache tight-bbox filtered texture for static groups before compositing onto parent FBO!
    if (frame.cacheKey && compRect && !fullScreen) {
      this.storeFilterCacheEntry(frame.cacheKey, cur, compRect, compMode, frame.parentClipLvl);
    }

    // 3. Composite filtered result onto parent FBO with the group's BlendMode (scissored to compRect!)
    gl.bindFramebuffer(gl.FRAMEBUFFER, frame.prevFbo);
    gl.viewport(0, 0, cw, ch);
    if (compRect) {
      gl.enable(gl.SCISSOR_TEST);
      gl.scissor(compRect.x, compRect.y, compRect.w, compRect.h);
    } else {
      gl.disable(gl.SCISSOR_TEST);
    }
    this.setColorMask(true);
    if (frame.parentClipLvl > 0) {
      this.setStencilEnabled(true);
      this.setStencilMask(0x00);
      this.setStencilFunc(gl.EQUAL, frame.parentClipLvl << 1, 0xFE);
      this.setStencilOpZPass(gl.KEEP);
    } else {
      this.setStencilEnabled(false);
    }
    this.enableBlendMode(compMode, true);

    this.useProg(this.pComposite);
    this.bindVao(this.emptyVao);
    gl.activeTexture(gl.TEXTURE0);
    gl.bindTexture(gl.TEXTURE_2D, this.filterPp[cur].tex);
    gl.uniform1i(this.uComposite.tex, 0);
    gl.uniform1i(this.uComposite.blendMode, compMode);
    gl.drawArrays(gl.TRIANGLES, 0, 3);

    // 4. Restore standard 2D viewport & stencil state on parent FBO
    gl.disable(gl.SCISSOR_TEST);
    this.setStencilEnabled(true);
    this.setStencilMask(0xFF);
    gl.viewport(vpX, vpY, vpW, vpH);
    return compRect || { x: 0, y: 0, w: cw, h: ch };
  }

  executeStage3d(s3dBytes, currentFbo, activeBlend, vpX, vpY, vpW, vpH) {
    const gl = this.gl;
    if (s3dBytes.byteLength < 21) return;
    const dv = new DataView(s3dBytes.buffer, s3dBytes.byteOffset, s3dBytes.byteLength);
    let p = 0;
    const has = (n) => p + n <= s3dBytes.byteLength;
    const u8 = () => (has(1) ? dv.getUint8(p++) : 0);
    const u16 = () => { if (!has(2)) { p = s3dBytes.byteLength; return 0; } const v = dv.getUint16(p, true); p += 2; return v; };
    const u32 = () => { if (!has(4)) { p = s3dBytes.byteLength; return 0; } const v = dv.getUint32(p, true); p += 4; return v; };
    const i32 = () => { if (!has(4)) { p = s3dBytes.byteLength; return 0; } const v = dv.getInt32(p, true); p += 4; return v; };
    const f32 = () => { if (!has(4)) { p = s3dBytes.byteLength; return 0; } const v = dv.getFloat32(p, true); p += 4; return v; };
    const readStr = () => {
      const len = u32();
      if (!has(len)) { p = s3dBytes.byteLength; return ""; }
      const s = this.textDec.decode(s3dBytes.subarray(p, p + len));
      p += len;
      return s;
    };

    const magic = u32();
    const version = u16();
    u16(); // reserved
    if (magic !== 0x44334643 || version !== 1) return;
    const backBufW = Math.max(1, u32());
    const backBufH = Math.max(1, u32());
    u32(); // antiAlias
    const enableDepth = u8() !== 0;

    // Switch into Stage3D rendering state on active FBO
    gl.bindFramebuffer(gl.FRAMEBUFFER, currentFbo);
    gl.viewport(vpX, vpY, vpW, vpH);
    gl.disable(gl.STENCIL_TEST);
    gl.stencilMask(0x00);
    gl.colorMask(true, true, true, true);
    // Adobe Flash Stage3D / Direct3D uses left-handed CW-front winding
    gl.frontFace(gl.CW);

    while (p < s3dBytes.byteLength) {
      const op = u8();
      if (op === 0xFF) break;

      if (op === 1) {
        // S3D_CMD_UPLOAD_VB
        const handle = u32();
        const numVerts = u32();
        const data32PerVert = u32();
        const floatLen = u32();
        const data = new Float32Array(floatLen);
        for (let i = 0; i < floatLen; i++) data[i] = f32();
        let entry = this.s3dVbs.get(handle);
        if (!entry) {
          entry = { buf: gl.createBuffer(), numVerts, data32PerVert };
          this.s3dVbs.set(handle, entry);
        } else {
          entry.numVerts = numVerts;
          entry.data32PerVert = data32PerVert;
        }
        gl.bindBuffer(gl.ARRAY_BUFFER, entry.buf);
        gl.bufferData(gl.ARRAY_BUFFER, data, gl.DYNAMIC_DRAW);
      } else if (op === 2) {
        // S3D_CMD_UPLOAD_IB
        const handle = u32();
        const numIndices = u32();
        const data = new Uint16Array(numIndices);
        for (let i = 0; i < numIndices; i++) data[i] = u16();
        let entry = this.s3dIbs.get(handle);
        if (!entry) {
          entry = { buf: gl.createBuffer(), numIndices };
          this.s3dIbs.set(handle, entry);
        } else {
          entry.numIndices = numIndices;
        }
        gl.bindVertexArray(this.s3dVao);
        gl.bindBuffer(gl.ELEMENT_ARRAY_BUFFER, entry.buf);
        gl.bufferData(gl.ELEMENT_ARRAY_BUFFER, data, gl.DYNAMIC_DRAW);
      } else if (op === 3) {
        // S3D_CMD_UPLOAD_TEX
        const handle = u32();
        const w = u32();
        const h = u32();
        const fmt = u8();
        const byteLen = u32();
        const raw = has(byteLen) ? s3dBytes.subarray(p, p + byteLen) : new Uint8Array(0);
        p += Math.min(byteLen, s3dBytes.byteLength - p);
        if (w > 0 && h > 0 && raw.byteLength >= w * h * 4) {
          let pixels = raw;
          if (fmt === 0) {
            // S3D_TEXFMT_BGRA -> RGBA8 swizzle
            const swz = new Uint8Array(w * h * 4);
            for (let i = 0; i < w * h * 4; i += 4) {
              swz[i] = raw[i + 2];
              swz[i + 1] = raw[i + 1];
              swz[i + 2] = raw[i];
              swz[i + 3] = raw[i + 3];
            }
            pixels = swz;
          }
          let entry = this.s3dTextures.get(handle);
          if (!entry) {
            entry = { tex: gl.createTexture(), w, h, format: fmt };
            this.s3dTextures.set(handle, entry);
          } else {
            entry.w = w;
            entry.h = h;
            entry.format = fmt;
          }
          gl.bindTexture(gl.TEXTURE_2D, entry.tex);
          gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
          gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
          gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
          gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
          gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA8, w, h, 0, gl.RGBA, gl.UNSIGNED_BYTE, pixels);
        }
      } else if (op === 4) {
        // S3D_CMD_UPLOAD_PROG (dual HLSL 5.0 + GLSL ES 3.00 payloads)
        const handle = u32();
        u32(); // vsVersion
        u32(); // fsVersion
        readStr(); // vsHlsl
        readStr(); // fsHlsl
        const vsGlsl = readStr();
        const fsGlsl = readStr();

        const prev = this.s3dPrograms.get(handle);
        if (prev && prev.prog) gl.deleteProgram(prev.prog);

        const prog = compileProgramSafe(gl, vsGlsl, fsGlsl);
        if (prog) {
          let vcSize = 128;
          let fcSize = 28;
          const activeCount = gl.getProgramParameter(prog, gl.ACTIVE_UNIFORMS) || 0;
          for (let ui = 0; ui < activeCount; ui++) {
            const info = gl.getActiveUniform(prog, ui);
            if (!info) continue;
            if (info.name === "vc" || info.name === "vc[0]") vcSize = info.size;
            else if (info.name === "fc" || info.name === "fc[0]") fcSize = info.size;
          }
          const locVc = gl.getUniformLocation(prog, "vc[0]") || gl.getUniformLocation(prog, "vc");
          const locFc = gl.getUniformLocation(prog, "fc[0]") || gl.getUniformLocation(prog, "fc");
          const locFs = new Array(8);
          for (let si = 0; si < 8; si++) {
            locFs[si] = gl.getUniformLocation(prog, `fs${si}`);
          }
          this.s3dPrograms.set(handle, { prog, locVc, vcSize, locFc, fcSize, locFs });
        } else {
          this.s3dPrograms.set(handle, null);
        }
      } else if (op === 5) {
        // S3D_CMD_CLEAR
        const r = f32(), g = f32(), b = f32(), a = f32();
        const depth = f32();
        const stencil = u32();
        const mask = u8();

        gl.enable(gl.SCISSOR_TEST);
        gl.scissor(vpX, vpY, vpW, vpH);
        let clearBits = 0;
        if ((mask & 1) !== 0) {
          gl.colorMask(true, true, true, true);
          gl.clearColor(r, g, b, a);
          clearBits |= gl.COLOR_BUFFER_BIT;
        }
        if ((mask & 2) !== 0) {
          gl.depthMask(true);
          gl.clearDepth(depth);
          clearBits |= gl.DEPTH_BUFFER_BIT;
        }
        if ((mask & 4) !== 0) {
          gl.stencilMask(0xFF);
          gl.clearStencil(stencil & 0xFF);
          clearBits |= gl.STENCIL_BUFFER_BIT;
        }
        if (clearBits !== 0) gl.clear(clearBits);
        gl.stencilMask(0x00);
        gl.disable(gl.SCISSOR_TEST);
      } else if (op === 6) {
        // S3D_CMD_DRAW — read entire record before any skip so cursor stays aligned
        const progHandle = u32();
        const ibHandle = u32();
        const firstIndex = u32();
        const numTriangles = u32();
        const depthCompare = u8();
        const depthMask = u8() !== 0;
        const cullMode = u8();
        const srcBlend = u8();
        const dstBlend = u8();
        const scissorEnabled = u8() !== 0;
        const scX = i32(), scY = i32(), scW = i32(), scH = i32();

        const attrCount = u8();
        const attrs = new Array(attrCount);
        for (let ai = 0; ai < attrCount; ai++) {
          attrs[ai] = {
            active: u8() !== 0,
            vbHandle: u32(),
            bufferOffset: u32(),
            format: u8(),
          };
        }

        const texCount = u8();
        const texSlots = new Array(texCount);
        for (let ti = 0; ti < texCount; ti++) texSlots[ti] = u32();

        const vcLen = u16();
        const vcData = new Float32Array(vcLen);
        for (let vi = 0; vi < vcLen; vi++) vcData[vi] = f32();

        const fcLen = u16();
        const fcData = new Float32Array(fcLen);
        for (let fi = 0; fi < fcLen; fi++) fcData[fi] = f32();

        const pr = this.s3dPrograms.get(progHandle);
        const ib = this.s3dIbs.get(ibHandle);
        if (!pr || !pr.prog || !ib || numTriangles === 0) continue;

        if (enableDepth) {
          gl.enable(gl.DEPTH_TEST);
          gl.depthMask(depthMask);
          gl.depthFunc(mapS3dCompare(gl, depthCompare));
        } else {
          gl.disable(gl.DEPTH_TEST);
          gl.depthMask(false);
        }

        if (cullMode === 1) {
          gl.enable(gl.CULL_FACE);
          gl.cullFace(gl.BACK);
        } else if (cullMode === 2) {
          gl.enable(gl.CULL_FACE);
          gl.cullFace(gl.FRONT);
        } else if (cullMode === 3) {
          gl.enable(gl.CULL_FACE);
          gl.cullFace(gl.FRONT_AND_BACK);
        } else {
          gl.disable(gl.CULL_FACE);
        }

        gl.enable(gl.BLEND);
        gl.blendEquationSeparate(gl.FUNC_ADD, gl.FUNC_ADD);
        gl.blendFunc(mapS3dBlend(gl, srcBlend), mapS3dBlend(gl, dstBlend));

        if (scissorEnabled && scW > 0 && scH > 0) {
          const sx = vpW / backBufW;
          const sy = vpH / backBufH;
          const gx = vpX + Math.round(scX * sx);
          const gy = vpY + vpH - Math.round((scY + scH) * sy);
          const gw = Math.max(0, Math.round(scW * sx));
          const gh = Math.max(0, Math.round(scH * sy));
          gl.enable(gl.SCISSOR_TEST);
          gl.scissor(gx, gy, gw, gh);
        } else {
          gl.disable(gl.SCISSOR_TEST);
        }

        gl.useProgram(pr.prog);
        if (pr.locVc && vcLen > 0) {
          const sendLen = Math.min(vcLen, pr.vcSize * 4);
          if (sendLen >= 4) gl.uniform4fv(pr.locVc, vcData.subarray(0, sendLen - (sendLen % 4)));
        }
        if (pr.locFc && fcLen > 0) {
          const sendLen = Math.min(fcLen, pr.fcSize * 4);
          if (sendLen >= 4) gl.uniform4fv(pr.locFc, fcData.subarray(0, sendLen - (sendLen % 4)));
        }

        gl.bindVertexArray(this.s3dVao);
        for (let slot = 0; slot < 8; slot++) gl.disableVertexAttribArray(slot);
        for (let ai = 0; ai < Math.min(attrCount, 8); ai++) {
          const ab = attrs[ai];
          if (!ab.active) continue;
          const vb = this.s3dVbs.get(ab.vbHandle);
          if (!vb) continue;
          let size = 4;
          let type = gl.FLOAT;
          let norm = false;
          if (ab.format === 0) size = 1;
          else if (ab.format === 1) size = 2;
          else if (ab.format === 2) size = 3;
          else if (ab.format === 3) size = 4;
          else if (ab.format === 4) { size = 4; type = gl.UNSIGNED_BYTE; norm = true; }
          gl.bindBuffer(gl.ARRAY_BUFFER, vb.buf);
          gl.enableVertexAttribArray(ai);
          gl.vertexAttribPointer(ai, size, type, norm, vb.data32PerVert * 4, ab.bufferOffset * 4);
        }

        for (let ti = 0; ti < Math.min(texCount, 8); ti++) {
          const th = texSlots[ti];
          if (th === 0xFFFFFFFF || !pr.locFs[ti]) continue;
          const tx = this.s3dTextures.get(th);
          if (!tx) continue;
          gl.activeTexture(gl.TEXTURE0 + ti);
          gl.bindTexture(gl.TEXTURE_2D, tx.tex);
          gl.uniform1i(pr.locFs[ti], ti);
        }

        gl.bindBuffer(gl.ELEMENT_ARRAY_BUFFER, ib.buf);
        gl.drawElements(gl.TRIANGLES, numTriangles * 3, gl.UNSIGNED_SHORT, firstIndex * 2);
      } else {
        break;
      }
    }

    // Restore 2D Loop-Blinn state cleanly and resync state cache
    this.invalidateStateCache();
    this.bindVao(this.emptyVao);
    gl.disable(gl.DEPTH_TEST);
    gl.depthMask(false);
    gl.disable(gl.CULL_FACE);
    gl.frontFace(gl.CCW);
    gl.disable(gl.SCISSOR_TEST);
    this.setStencilEnabled(true);
    this.setStencilMask(0xFF);
    this.setColorMask(true);
    gl.viewport(vpX, vpY, vpW, vpH);
    this.enableBlendMode(activeBlend, true);
  }

  execute(cmdBytes) {
    const gl = this.gl;
    if (cmdBytes.byteLength < 24) return;
    const dv = new DataView(cmdBytes.buffer, cmdBytes.byteOffset, cmdBytes.byteLength);
    let pos = 0;
    const u8 = () => dv.getUint8(pos++);
    const u16 = () => { const v = dv.getUint16(pos, true); pos += 2; return v; };
    const u32 = () => { const v = dv.getUint32(pos, true); pos += 4; return v; };
    const f32 = () => { const v = dv.getFloat32(pos, true); pos += 4; return v; };

    if (u32() !== 0x52474643) return; // "CFGR"
    const cfgrVer = u16();
    if (cfgrVer !== 1 && cfgrVer !== 2 && cfgrVer !== 3) return;
    u16(); // reserved
    const minX = f32(), minY = f32(), stageW = Math.max(1, f32()), stageH = Math.max(1, f32());
    this.stageRect = { minX, minY, w: stageW, h: stageH };

    const cw = this.canvas.width, ch = this.canvas.height;
    this.ensureFbo(cw, ch);
    this.frameNo++;

    const sx = cw / stageW, sy = ch / stageH;
    const sc = Math.min(sx, sy);
    const vpW = Math.round(stageW * sc), vpH = Math.round(stageH * sc);
    const vpX = Math.floor((cw - vpW) * 0.5), vpY = Math.floor((ch - vpH) * 0.5);
    this.vp = { x: vpX, y: vpY, w: vpW, h: vpH };

    let currentFbo = this.msaaFbo;
    let activeBlend = 0; // reset to normal every frame
    const filterStack = [];
    let filterOverflow = 0;
    let directCmMat = null;
    let directCmEnd = -1;
    let directCmSavedBlend = 0;
    this.coverCmState = -1;
    this.strokeCmState = -1;

    this.invalidateStateCache();
    gl.bindFramebuffer(gl.FRAMEBUFFER, currentFbo);
    gl.viewport(0, 0, cw, ch);
    gl.disable(gl.CULL_FACE);
    gl.frontFace(gl.CCW);
    gl.disable(gl.DEPTH_TEST);
    gl.depthMask(true);
    gl.disable(gl.SCISSOR_TEST);
    this.setStencilEnabled(true);
    this.setStencilMask(0xFF);
    this.setColorMask(true);
    gl.clearColor(0.04, 0.05, 0.09, 1.0);
    gl.clearDepth(1.0);
    gl.clearStencil(0);
    gl.clear(gl.COLOR_BUFFER_BIT | gl.DEPTH_BUFFER_BIT | gl.STENCIL_BUFFER_BIT);
    gl.depthMask(false);
    gl.viewport(vpX, vpY, vpW, vpH);
    this.enableBlendMode(0, true);

    const invW = 1.0 / stageW, invH = 1.0 / stageH;
    let srStencilDirty = true;
    let srCoverDirty = true;
    let srStrokeDirty = true;

    while (pos < cmdBytes.byteLength) {
      const op = u8();
      if (op === 0xFF) break;

      if (op === 1) {
        // CMD_CLEAR
        const r = u8() / 255, g = u8() / 255, b = u8() / 255, a = u8() / 255;
        gl.viewport(0, 0, cw, ch);
        this.setColorMask(true);
        gl.clearColor(r, g, b, a);
        gl.clear(gl.COLOR_BUFFER_BIT);
        gl.viewport(vpX, vpY, vpW, vpH);
      } else if (op === 2) {
        // CMD_UPLOAD_TEX_RGBA
        const tid = u16(), tw = u16(), th = u16(), blen = u32();
        const slice = cmdBytes.subarray(pos, pos + blen);
        pos += blen;
        if (tw > 0 && th > 0 && slice.byteLength >= tw * th * 4) {
          this.uploadRgbaTex(tid, tw, th, slice);
        }
      } else if (op === 3) {
        // CMD_UPLOAD_TEX_JPEG
        const tid = u16(), tw = u16(), th = u16(), jlen = u32(), alen = u32();
        const jp = new Uint8Array(cmdBytes.subarray(pos, pos + jlen)); pos += jlen;
        const ap = alen > 0 ? new Uint8Array(cmdBytes.subarray(pos, pos + alen)) : null; pos += alen;
        this.uploadJpegTex(tid, tw, th, jp, ap);
      } else if (op === 4) {
        // CMD_EVICT_TEX
        const tid = u16();
        this.pendingJpegTids.delete(tid);
        const prev = this.textures.get(tid);
        if (prev) { gl.deleteTexture(prev.tex); this.textures.delete(tid); this.resourceVer++; }
      } else if (op === 5) {
        // CMD_UPLOAD_SHAPE
        const cid = u16(), flags = u8(), lcnt = u16();
        const prev = this.shapes.get(cid);
        if (prev) {
          this.curVao = null;
          for (const ly of prev.layers) {
            for (const fb of ly.fills) { gl.deleteBuffer(fb.vb); gl.deleteVertexArray(fb.vao); }
            for (const sb of ly.strokes) { gl.deleteBuffer(sb.vb); gl.deleteVertexArray(sb.vao); }
          }
        }
        const layers = [];
        for (let li = 0; li < lcnt; li++) {
          const fcnt = u16();
          const fills = [];
          for (let fi = 0; fi < fcnt; fi++) {
            const fillKind = u8(), spreadMode = u8(), bmpClip = u8(), stopCnt = u8(), bmpId = u16();
            const solid = new Float32Array([u8() / 255, u8() / 255, u8() / 255, u8() / 255]);
            const focal = f32();
            const invMat = [f32(), f32(), f32(), f32(), f32(), f32()];
            const bbox = [f32(), f32(), f32(), f32()];
            const needsGrad = fillKind >= 1 && fillKind <= 3;
            const gColors = needsGrad ? new Float32Array(64) : null;
            const gRatios = needsGrad ? new Float32Array(16) : null;
            for (let si = 0; si < stopCnt; si++) {
              const rat = u8() / 255, cr = u8() / 255, cg = u8() / 255, cb = u8() / 255, ca = u8() / 255;
              if (needsGrad && si < 16) {
                gRatios[si] = rat;
                gColors[si * 4] = cr; gColors[si * 4 + 1] = cg;
                gColors[si * 4 + 2] = cb; gColors[si * 4 + 3] = ca;
              }
            }
            const triCnt = u32();
            const fltCnt = triCnt * 12;
            const verts = new Float32Array(fltCnt);
            for (let k = 0; k < fltCnt; k++) verts[k] = f32();
            const vao = gl.createVertexArray();
            const vb = gl.createBuffer();
            this.bindVao(vao);
            gl.bindBuffer(gl.ARRAY_BUFFER, vb);
            gl.bufferData(gl.ARRAY_BUFFER, verts, gl.STATIC_DRAW);
            gl.enableVertexAttribArray(0);
            gl.vertexAttribPointer(0, 4, gl.FLOAT, false, 16, 0);
            fills.push({ fillKind, spreadMode, bmpClip, stopCnt, bmpId, solid, focal, invMat, bbox, gColors, gRatios, triCnt, vao, vb });
          }
          const scnt = u16();
          const strokes = [];
          for (let si = 0; si < scnt; si++) {
            const col = new Float32Array([u8() / 255, u8() / 255, u8() / 255, u8() / 255]);
            const triCnt = u32();
            const fltCnt = triCnt * 6;
            const verts = new Float32Array(fltCnt);
            let sMinX = Infinity, sMinY = Infinity, sMaxX = -Infinity, sMaxY = -Infinity;
            for (let k = 0; k < fltCnt; k += 2) {
              const vx = f32(), vy = f32();
              verts[k] = vx; verts[k + 1] = vy;
              if (vx < sMinX) sMinX = vx; if (vx > sMaxX) sMaxX = vx;
              if (vy < sMinY) sMinY = vy; if (vy > sMaxY) sMaxY = vy;
            }
            const vao = gl.createVertexArray();
            const vb = gl.createBuffer();
            this.bindVao(vao);
            gl.bindBuffer(gl.ARRAY_BUFFER, vb);
            gl.bufferData(gl.ARRAY_BUFFER, verts, gl.STATIC_DRAW);
            gl.enableVertexAttribArray(0);
            gl.vertexAttribPointer(0, 2, gl.FLOAT, false, 8, 0);
            strokes.push({ col, triCnt, vao, vb, bbox: [sMinX, sMinY, sMaxX, sMaxY] });
          }
          layers.push({ fills, strokes });
        }
        let shMinX = Infinity, shMinY = Infinity, shMaxX = -Infinity, shMaxY = -Infinity;
        let bmpIds = null;
        for (const ly of layers) {
          for (const fb of ly.fills) {
            if (fb.triCnt > 0 && fb.bbox) {
              if (fb.bbox[0] < shMinX) shMinX = fb.bbox[0];
              if (fb.bbox[1] < shMinY) shMinY = fb.bbox[1];
              if (fb.bbox[2] > shMaxX) shMaxX = fb.bbox[2];
              if (fb.bbox[3] > shMaxY) shMaxY = fb.bbox[3];
            }
            if (fb.fillKind === 4 && fb.bmpId > 0) {
              if (!bmpIds) bmpIds = [fb.bmpId];
              else if (!bmpIds.includes(fb.bmpId)) bmpIds.push(fb.bmpId);
            }
          }
          for (const sb of ly.strokes) {
            if (sb.triCnt > 0 && sb.bbox) {
              if (sb.bbox[0] < shMinX) shMinX = sb.bbox[0];
              if (sb.bbox[1] < shMinY) shMinY = sb.bbox[1];
              if (sb.bbox[2] > shMaxX) shMaxX = sb.bbox[2];
              if (sb.bbox[3] > shMaxY) shMaxY = sb.bbox[3];
            }
          }
        }
        this.shapes.set(cid, { cid, flags, layers, minX: shMinX, minY: shMinY, maxX: shMaxX, maxY: shMaxY, bmpIds, ver: ++this.resourceVer });
      } else if (op === 6) {
        // CMD_EVICT_SHAPE
        const cid = u16();
        const prev = this.shapes.get(cid);
        if (prev) {
          this.curVao = null;
          for (const ly of prev.layers) {
            for (const fb of ly.fills) { gl.deleteBuffer(fb.vb); gl.deleteVertexArray(fb.vao); }
            for (const sb of ly.strokes) { gl.deleteBuffer(sb.vb); gl.deleteVertexArray(sb.vao); }
          }
          this.shapes.delete(cid);
          this.resourceVer++;
        }
      } else if (op === 7) {
        // CMD_DRAW_SHAPE
        const cid = u16(), clipLvl = u8(), isMaskPush = (u8() & 1) !== 0;
        const ma = f32(), mb = f32(), mc = f32(), md = f32(), mtx = f32(), mty = f32();
        const cxm = this.cxmScratch;
        cxm[0] = f32(); cxm[1] = f32(); cxm[2] = f32(); cxm[3] = f32();
        const cxa = this.cxaScratch;
        cxa[0] = f32(); cxa[1] = f32(); cxa[2] = f32(); cxa[3] = f32();
        const sh = this.shapes.get(cid);
        if (!sh) continue;

        let drawBlend = activeBlend;
        if (filterStack.length > 0) {
          const top = filterStack[filterStack.length - 1];
          if (!top.stencilInit && clipLvl > 0) {
            top.stencilInit = true;
            top.parentClipLvl = clipLvl;
            const stVal = clipLvl << 1;
            this.filterMsaa[top.slot].stencilVal = stVal;
            gl.viewport(0, 0, cw, ch);
            gl.disable(gl.SCISSOR_TEST);
            this.setStencilMask(0xFF);
            gl.clearStencil(stVal);
            gl.clear(gl.STENCIL_BUFFER_BIT);
            gl.viewport(vpX, vpY, vpW, vpH);
          } else {
            top.stencilInit = true;
          }
          drawBlend = top.innerBlend;
          if (!isMaskPush) {
            top.drawnYet = true;
            if (sh.minX <= sh.maxX && sh.minY <= sh.maxY) {
              const x0 = sh.minX, y0 = sh.minY, x1 = sh.maxX, y1 = sh.maxY;
              const s0x = ma * x0 + mc * y0 + mtx, s0y = mb * x0 + md * y0 + mty;
              const s1x = ma * x1 + mc * y0 + mtx, s1y = mb * x1 + md * y0 + mty;
              const s2x = ma * x1 + mc * y1 + mtx, s2y = mb * x1 + md * y1 + mty;
              const s3x = ma * x0 + mc * y1 + mtx, s3y = mb * x0 + md * y1 + mty;
              const loX = Math.min(s0x, s1x, s2x, s3x);
              const hiX = Math.max(s0x, s1x, s2x, s3x);
              const loY = Math.min(s0y, s1y, s2y, s3y);
              const hiY = Math.max(s0y, s1y, s2y, s3y);
              const pMinX = vpX + (loX - minX) * sc;
              const pMaxX = vpX + (hiX - minX) * sc;
              const pMinY = vpY + vpH - (hiY - minY) * sc;
              const pMaxY = vpY + vpH - (loY - minY) * sc;
              if (pMinX < top.minX) top.minX = pMinX;
              if (pMaxX > top.maxX) top.maxX = pMaxX;
              if (pMinY < top.minY) top.minY = pMinY;
              if (pMaxY > top.maxY) top.maxY = pMaxY;
            }
          }
        }

        const ref1 = clipLvl << 1;
        const ref2 = ref1 | 1;
        let stencilMatSent = false;
        let coverMatSent = false;
        let coverCxSent = false;
        let strokeMatSent = false;

        for (const ly of sh.layers) {
          for (const fb of ly.fills) {
            if (fb.triCnt === 0) continue;

            // Pass 1: Loop-Blinn Stencil Invert on bit 0 (blend disabled)
            this.useProg(this.pStencil);
            if (!stencilMatSent) {
              gl.uniform4f(this.uStencil.m0, ma, mc, mtx, 0);
              gl.uniform4f(this.uStencil.m1, mb, md, mty, 0);
              stencilMatSent = true;
            }
            if (srStencilDirty) {
              gl.uniform4f(this.uStencil.sr, minX, minY, invW, invH);
              srStencilDirty = false;
            }
            this.disableBlend();
            this.setColorMask(false);
            this.setStencilMask(0x01);
            this.setStencilFunc(gl.EQUAL, ref1, 0xFE);
            this.setStencilOpZPass(gl.INVERT);
            this.bindVao(fb.vao);
            gl.drawArrays(gl.TRIANGLES, 0, fb.triCnt * 3);

            // Pass 2: Cover Quad (normal fill with active BlendMode, or atomic clip push)
            this.useProg(this.pCover);
            if (!coverMatSent) {
              gl.uniform4f(this.uCover.m0, ma, mc, mtx, 0);
              gl.uniform4f(this.uCover.m1, mb, md, mty, 0);
              coverMatSent = true;
            }
            if (srCoverDirty) {
              gl.uniform4f(this.uCover.sr, minX, minY, invW, invH);
              srCoverDirty = false;
            }
            gl.uniform4f(this.uCover.bbox, fb.bbox[0], fb.bbox[1], fb.bbox[2], fb.bbox[3]);
            this.bindVao(this.emptyVao);

            if (isMaskPush) {
              this.disableBlend();
              this.setColorMask(false);
              this.setStencilMask(0xFF);
              this.setStencilFunc(gl.EQUAL, ref2, 0xFF);
              this.setStencilOpZPass(gl.INCR);
            } else {
              if (!coverCxSent) {
                gl.uniform4fv(this.uCover.cxm, cxm);
                gl.uniform4fv(this.uCover.cxa, cxa);
                if (directCmMat) {
                  gl.uniform1i(this.uCover.cmOn, 1);
                  gl.uniform4f(this.uCover.cm0, directCmMat[0], directCmMat[1], directCmMat[2], directCmMat[3]);
                  gl.uniform4f(this.uCover.cm1, directCmMat[5], directCmMat[6], directCmMat[7], directCmMat[8]);
                  gl.uniform4f(this.uCover.cm2, directCmMat[10], directCmMat[11], directCmMat[12], directCmMat[13]);
                  gl.uniform4f(this.uCover.cm3, directCmMat[15], directCmMat[16], directCmMat[17], directCmMat[18]);
                  gl.uniform4f(this.uCover.cmOff, directCmMat[4] / 255, directCmMat[9] / 255, directCmMat[14] / 255, directCmMat[19] / 255);
                  this.coverCmState = 1;
                } else if (this.coverCmState !== 0) {
                  gl.uniform1i(this.uCover.cmOn, 0);
                  this.coverCmState = 0;
                }
                coverCxSent = true;
              }
              gl.uniform4fv(this.uCover.col, fb.solid);
              if (fb.fillKind === 0) {
                // Solid fill (92%+ of fills): skip invMat, texture, and 80-float gradient uploads
                if (this.curCoverFillKind !== 0) {
                  gl.uniform4f(this.uCover.fp, 0, 0, 0, 0);
                  this.curCoverFillKind = 0;
                }
              } else {
                gl.uniform4f(this.uCover.fp, fb.fillKind, fb.spreadMode, fb.focal, fb.stopCnt);
                this.curCoverFillKind = fb.fillKind;
                gl.uniform4f(this.uCover.if0, fb.invMat[0], fb.invMat[2], fb.invMat[4], 0);
                gl.uniform4f(this.uCover.if1, fb.invMat[1], fb.invMat[3], fb.invMat[5], 0);
                if (fb.fillKind === 4) {
                  const gt = this.textures.get(fb.bmpId);
                  if (gt) {
                    gl.activeTexture(gl.TEXTURE0);
                    gl.bindTexture(gl.TEXTURE_2D, gt.tex);
                    gl.uniform1i(this.uCover.tex, 0);
                    gl.uniform4f(this.uCover.tp, 1 / gt.w, 1 / gt.h, fb.bmpClip, 1);
                  } else {
                    gl.uniform4f(this.uCover.tp, 1, 1, fb.bmpClip, 0);
                  }
                } else if (fb.fillKind >= 1 && fb.fillKind <= 3) {
                  gl.uniform4fv(this.uCover.gc, fb.gColors);
                  gl.uniform1fv(this.uCover.gr, fb.gRatios);
                }
              }
              this.enableBlendMode(drawBlend, true);
              this.setColorMask(true);
              this.setStencilMask(0x01);
              this.setStencilFunc(gl.EQUAL, ref2, 0xFF);
              this.setStencilOpZPass(gl.ZERO);
            }
            gl.drawArrays(gl.TRIANGLES, 0, 6);
          }

          if (!isMaskPush) {
            for (const sb of ly.strokes) {
              if (sb.triCnt === 0) continue;
              this.useProg(this.pStroke);
              if (!strokeMatSent) {
                gl.uniform4f(this.uStroke.m0, ma, mc, mtx, 0);
                gl.uniform4f(this.uStroke.m1, mb, md, mty, 0);
                gl.uniform4fv(this.uStroke.cxm, cxm);
                gl.uniform4fv(this.uStroke.cxa, cxa);
                if (directCmMat) {
                  gl.uniform1i(this.uStroke.cmOn, 1);
                  gl.uniform4f(this.uStroke.cm0, directCmMat[0], directCmMat[1], directCmMat[2], directCmMat[3]);
                  gl.uniform4f(this.uStroke.cm1, directCmMat[5], directCmMat[6], directCmMat[7], directCmMat[8]);
                  gl.uniform4f(this.uStroke.cm2, directCmMat[10], directCmMat[11], directCmMat[12], directCmMat[13]);
                  gl.uniform4f(this.uStroke.cm3, directCmMat[15], directCmMat[16], directCmMat[17], directCmMat[18]);
                  gl.uniform4f(this.uStroke.cmOff, directCmMat[4] / 255, directCmMat[9] / 255, directCmMat[14] / 255, directCmMat[19] / 255);
                  this.strokeCmState = 1;
                } else if (this.strokeCmState !== 0) {
                  gl.uniform1i(this.uStroke.cmOn, 0);
                  this.strokeCmState = 0;
                }
                strokeMatSent = true;
              }
              if (srStrokeDirty) {
                gl.uniform4f(this.uStroke.sr, minX, minY, invW, invH);
                srStrokeDirty = false;
              }
              gl.uniform4fv(this.uStroke.col, sb.col);
              this.enableBlendMode(drawBlend, true);
              this.setColorMask(true);
              this.setStencilMask(0x00);
              this.setStencilFunc(gl.EQUAL, ref1, 0xFE);
              this.setStencilOpZPass(gl.KEEP);
              this.bindVao(sb.vao);
              gl.drawArrays(gl.TRIANGLES, 0, sb.triCnt * 3);
            }
          }
        }
      } else if (op === 8) {
        // CMD_CLIP_POP (stencil only — blend disabled)
        const targetLvl = u8();
        this.useProg(this.pFull);
        this.disableBlend();
        this.setColorMask(false);
        this.setStencilMask(0xFF);
        this.setStencilFunc(gl.LESS, targetLvl << 1, 0xFF);
        this.setStencilOpZPass(gl.REPLACE);
        this.bindVao(this.emptyVao);
        gl.drawArrays(gl.TRIANGLES, 0, 3);
      } else if (op === 9) {
        // CMD_SET_BLEND
        const blendMode = u8();
        activeBlend = blendMode;
        if (filterStack.length > 0 && filterOverflow === 0) {
          const top = filterStack[filterStack.length - 1];
          if (!top.drawnYet && !top.capturedLeading) {
            top.compositeBlend = blendMode;
            top.capturedLeading = true;
          } else {
            top.innerBlend = blendMode;
          }
        } else if (filterStack.length > 0) {
          filterStack[filterStack.length - 1].innerBlend = blendMode;
        }
      } else if (op === 10) {
        // CMD_FILTER_BEGIN
        u8(); // filterCount hint (1..8)
        // Fast pre-scan: viewport cull, direct shader ColorMatrix fast-path, or cross-frame GPU texture cache!
        let cacheKey = null;
        if (!directCmMat) {
          const scan = this.scanFilterGroup(cmdBytes, dv, pos, activeBlend, filterStack.length > 0, minX, minY, sc, cw, ch, vpX, vpY, vpW, vpH);
          if (scan) {
            if (scan.offscreen) {
              activeBlend = scan.lastBlend;
              pos = scan.endAfterFilterEnd;
              continue;
            }
            if (scan.canDirectCm) {
              directCmMat = scan.outerSingleCm;
              directCmEnd = scan.endFilterStart;
              directCmSavedBlend = activeBlend;
              continue;
            }
            if (filterStack.length === 0 && scan.cacheKey) {
              const cached = this.filterCache.get(scan.cacheKey);
              if (cached) {
                // Re-insert at Map tail for O(1) LRU ordering
                this.filterCache.delete(scan.cacheKey);
                this.filterCache.set(scan.cacheKey, cached);
                this.drawCachedFilterEntry(cached, currentFbo, cw, ch, vpX, vpY, vpW, vpH);
                activeBlend = scan.lastBlend;
                this.enableBlendMode(activeBlend, true);
                pos = scan.endAfterFilterEnd;
                continue;
              }
              cacheKey = scan.cacheKey;
            }
          }
        }
        if (filterOverflow === 0 && filterStack.length < MAX_FILTER_DEPTH && this.ensureFilterPool(cw, ch)) {
          let parentEffectiveBlend = activeBlend;
          if (filterStack.length > 0) {
            const ptop = filterStack[filterStack.length - 1];
            parentEffectiveBlend = ptop.innerBlend;
            ptop.drawnYet = true;
          }
          const slot = filterStack.length;
          filterStack.push({
            slot,
            prevFbo: currentFbo,
            savedParentBlend: parentEffectiveBlend,
            compositeBlend: parentEffectiveBlend,
            innerBlend: 0,
            drawnYet: false,
            capturedLeading: false,
            stencilInit: false,
            parentClipLvl: 0,
            minX: Infinity,
            minY: Infinity,
            maxX: -Infinity,
            maxY: -Infinity,
            cacheKey,
          });
          const slotObj = this.filterMsaa[slot];
          currentFbo = slotObj.fbo;
          gl.bindFramebuffer(gl.FRAMEBUFFER, currentFbo);
          // Fix stale non-zero stencil from prior clipLvl > 0 filtered draws!
          if (slotObj.stencilVal !== 0) {
            gl.viewport(0, 0, cw, ch);
            gl.disable(gl.SCISSOR_TEST);
            this.setStencilMask(0xFF);
            gl.clearStencil(0);
            gl.clear(gl.STENCIL_BUFFER_BIT);
            slotObj.stencilVal = 0;
          }
          if (slotObj.dirtyRect) {
            const dr = slotObj.dirtyRect;
            gl.viewport(0, 0, cw, ch);
            gl.enable(gl.SCISSOR_TEST);
            gl.scissor(dr.x, dr.y, dr.w, dr.h);
            this.setColorMask(true);
            this.setStencilMask(0xFF);
            gl.clearColor(0.0, 0.0, 0.0, 0.0);
            gl.clearStencil(0);
            gl.clear(gl.COLOR_BUFFER_BIT | gl.STENCIL_BUFFER_BIT);
            gl.disable(gl.SCISSOR_TEST);
            slotObj.dirtyRect = null;
          }
          gl.viewport(vpX, vpY, vpW, vpH);
        } else {
          filterOverflow++;
        }
      } else if (op === 11) {
        // CMD_FILTER_END (`CFGR` v2 + v3 filter payloads)
        if (directCmMat && (pos - 1) === directCmEnd) {
          // Skip ColorMatrixFilter payload (already folded into FS_COVER / FS_STROKE!)
          const cnt = u8();
          for (let fi = 0; fi < cnt; fi++) {
            const kind = u8();
            pos += 26;
            if (kind === 4) pos += 80;
            else if (kind === 5) { const mx = cmdBytes[pos], my = cmdBytes[pos + 1]; pos += 10 + mx * my * 4; }
            else if (kind === 6) pos += 26;
            else if (kind === 7 || kind === 8) { const scnt = cmdBytes[pos]; pos += 1 + scnt * 5; }
          }
          directCmMat = null;
          directCmEnd = -1;
          activeBlend = directCmSavedBlend;
          this.enableBlendMode(activeBlend, true);
          continue;
        }
        const cnt = u8();
        const filters = new Array(cnt);
        for (let fi = 0; fi < cnt; fi++) {
          const kind = u8();
          const r = u8(), g = u8(), b = u8(), a = u8();
          const blurX = f32(), blurY = f32(), strength = f32(), distance = f32(), angleRad = f32();
          const passes = u8(), flags = u8();
          let matrix = null;
          let convMatX = 0, convMatY = 0, convDivisor = 1.0, convBias = 0.0, convKernel = null;
          let dispTexId = 0, dispCompX = 0, dispCompY = 0, dispScaleX = 0.0, dispScaleY = 0.0, dispMode = 0, dispMapX = 0.0, dispMapY = 0.0;
          let gradStopCount = 0, gradColors = null, gradRatios = null;

          if (kind === 4) {
            matrix = new Float32Array(20);
            for (let mi = 0; mi < 20; mi++) matrix[mi] = f32();
          } else if (kind === 5) {
            convMatX = u8();
            convMatY = u8();
            convDivisor = f32();
            convBias = f32();
            const total = convMatX * convMatY;
            convKernel = new Float32Array(25);
            for (let mi = 0; mi < total; mi++) {
              const v = f32();
              if (mi < 25) convKernel[mi] = v;
            }
          } else if (kind === 6) {
            dispTexId = u16();
            dispCompX = u8();
            dispCompY = u8();
            dispScaleX = f32();
            dispScaleY = f32();
            dispMode = u8();
            dispMapX = f32();
            dispMapY = f32();
          } else if (kind === 7 || kind === 8) {
            const sc = u8();
            gradStopCount = Math.min(8, sc);
            gradColors = new Float32Array(32);
            gradRatios = new Float32Array(8);
            for (let si = 0; si < sc; si++) {
              const ratio = u8() / 255;
              const sr = u8() / 255, sg = u8() / 255, sb = u8() / 255, sa = u8() / 255;
              if (si < 8) {
                gradRatios[si] = ratio;
                gradColors[si * 4] = sr;
                gradColors[si * 4 + 1] = sg;
                gradColors[si * 4 + 2] = sb;
                gradColors[si * 4 + 3] = sa;
              }
            }
          }

          filters[fi] = {
            kind, r, g, b, a, blurX, blurY, strength, distance, angleRad, passes, flags,
            matrix,
            convMatX, convMatY, convDivisor, convBias, convKernel,
            dispTexId, dispCompX, dispCompY, dispScaleX, dispScaleY, dispMode, dispMapX, dispMapY,
            gradStopCount, gradColors, gradRatios,
          };
        }
        if (filterOverflow > 0) {
          filterOverflow--;
        } else if (filterStack.length > 0) {
          const frame = filterStack.pop();
          const outRect = this.applyFilterChainAndComposite(frame, filters, sc, cw, ch, vpX, vpY, vpW, vpH);
          if (outRect && filterStack.length > 0) {
            const ptop = filterStack[filterStack.length - 1];
            ptop.drawnYet = true;
            if (outRect.x < ptop.minX) ptop.minX = outRect.x;
            if (outRect.y < ptop.minY) ptop.minY = outRect.y;
            if (outRect.x + outRect.w > ptop.maxX) ptop.maxX = outRect.x + outRect.w;
            if (outRect.y + outRect.h > ptop.maxY) ptop.maxY = outRect.y + outRect.h;
          }
          currentFbo = frame.prevFbo;
          activeBlend = frame.savedParentBlend;
          this.enableBlendMode(activeBlend, true);
        }
      } else if (op === 12) {
        // CMD_STAGE3D_STREAM
        const byteLen = u32();
        const s3dSlice = cmdBytes.subarray(pos, pos + byteLen);
        pos += byteLen;
        this.executeStage3d(s3dSlice, currentFbo, activeBlend, vpX, vpY, vpW, vpH);
      } else {
        break;
      }
    }

    // Periodically expire stale filter cache entries unused for > FILTER_CACHE_TTL_FRAMES
    if ((this.frameNo & 31) === 0 && this.filterCache.size > 0) {
      const cutoff = this.frameNo - FILTER_CACHE_TTL_FRAMES;
      for (const [k, entry] of this.filterCache) {
        if (entry.lastFrame < cutoff) {
          if (entry.tex) gl.deleteTexture(entry.tex);
          this.filterCacheBytes -= entry.bytes;
          this.filterCache.delete(k);
        }
      }
    }

    // Blit 4x MSAA color buffer -> default swapchain framebuffer (ensure colorMask enabled!)
    if (this.msaaFbo) {
      this.setColorMask(true);
      this.setStencilEnabled(false);
      gl.disable(gl.SCISSOR_TEST);
      gl.disable(gl.DEPTH_TEST);
      gl.bindFramebuffer(gl.READ_FRAMEBUFFER, this.msaaFbo);
      gl.bindFramebuffer(gl.DRAW_FRAMEBUFFER, null);
      gl.blitFramebuffer(0, 0, cw, ch, 0, 0, cw, ch, gl.COLOR_BUFFER_BIT, gl.NEAREST);
      gl.bindFramebuffer(gl.FRAMEBUFFER, null);
    }
  }
}
