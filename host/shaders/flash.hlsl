// ============================================================================
// CleverFlash — Direct3D 11 HLSL 5.0 Shaders (host/shaders/flash.hlsl)
//
// Implements:
//   1. Hardware 4x MSAA Per-Sample Loop-Blinn Quadratic Bezier Stencil Pass
//      (`vs_stencil` / `ps_stencil` with `SV_SampleIndex`)
//   2. Stencil-Then-Cover Fill Shading Pass (`vs_cover` / `ps_cover`):
//      Solid, Linear Gradient, Radial Gradient, Focal Gradient, Bitmap Fill,
//      Spread Modes (Pad / Reflect / Repeat), Flash CXFORM, Premultiplied Out
//   3. 4x MSAA Vector Stroke Pass (`vs_stroke` / `ps_stroke`)
//   4. Hardware Nested `clipDepth` Mask Push / Pop (`vs_fullscreen` / `ps_noop`)
//   5. Pooled Offscreen GPU Pixel Filters (`VS_Fullscreen`, `PS_FilterBlur`,
//      `PS_FilterGlowShadow`, `PS_FilterColorMatrix`, `PS_FilterConvolution`,
//      `PS_FilterDisplacement`, `PS_FilterGradientGlow`, `PS_FilterComposite`)
// ============================================================================

cbuffer DrawCB : register(b0) {
  float4 u_mat_row0;     // (a, c, tx, 0)
  float4 u_mat_row1;     // (b, d, ty, 0)
  float4 u_stage_rect;   // (stageMinX, stageMinY, 1/stageW, 1/stageH)
  float4 u_inv_fill0;    // (ia, ic, itx, 0)
  float4 u_inv_fill1;    // (ib, id, ity, 0)
  float4 u_cx_mul;       // (rMul, gMul, bMul, aMul)
  float4 u_cx_add;       // (rAdd, gAdd, bAdd, aAdd)
  float4 u_solid_color;  // (r, g, b, a) in 0..1
  float4 u_bbox;         // (minX, minY, maxX, maxY) in shape-local px
  float4 u_fill_params;  // (fillKind, spreadMode, focalPoint, stopCount)
  float4 u_tex_params;   // (1/texW, 1/texH, bitmapClipped, hasTex)
  float4 u_grad_colors[16]; // rgba 0..1
  float4 u_grad_ratios[4];  // 16 stop ratios in 0..1 packed 4 per float4
};

cbuffer FilterCB : register(b1) {
  float4 u_filt_texel;      // (stepUvX, stepUvY, blurRadius, strength)
  float4 u_filt_color;      // (r, g, b, a) in 0..1
  float4 u_filt_offset;     // (shiftUvX, shiftUvY, flagsMask, kind)
  float4 u_cm_row0;         // ColorMatrix row 0 (m0..m3)
  float4 u_cm_row1;         // ColorMatrix row 1 (m5..m8)
  float4 u_cm_row2;         // ColorMatrix row 2 (m10..m13)
  float4 u_cm_row3;         // ColorMatrix row 3 (m15..m18)
  float4 u_cm_off;          // ColorMatrix offsets (m4/255, m9/255, m14/255, m19/255)
  float4 u_extra0;          // Conv: (matX, matY, invDiv, biasNorm) | Disp: (mapX, mapY, 1/mapW, 1/mapH) | Grad: (stopCount, 0, 0, 0)
  float4 u_extra1;          // Disp: (scaleX_uv, scaleY_uv, compX, compY)
  float4 u_extra2;          // Disp: (vpX, vpY, invStageScale, mode)
  float4 u_extra3;          // Disp: (rtW, rtH, stageMinX, stageMinY)
  float4 u_conv_w[7];       // Up to 25 convolution weights packed 4 per float4
  float4 u_fgrad_colors[8]; // Up to 8 gradient glow/bevel stop RGBA colors
  float4 u_fgrad_ratios[2]; // Up to 8 gradient stop ratios packed 4 per float4
  float4 u_filt_rect_uv;    // (u0, v0, u1, v1) quad bounds in 0..1 RT UV space
  float4 u_filt_uv_bounds;  // (minU, minV, maxU, maxV) valid texel center clamp; outside -> 0
};

Texture2D           g_tex        : register(t0);
Texture2D           g_tex1       : register(t1);
Texture2DMS<float4> g_tex_ms     : register(t2);
SamplerState        g_samp       : register(s0);
SamplerState        g_samp_clamp : register(s1);

float2 stageToNdc(float2 localPx) {
  float sx = u_mat_row0.x * localPx.x + u_mat_row0.y * localPx.y + u_mat_row0.z;
  float sy = u_mat_row1.x * localPx.x + u_mat_row1.y * localPx.y + u_mat_row1.z;
  float nx = ((sx - u_stage_rect.x) * u_stage_rect.z) * 2.0 - 1.0;
  float ny = 1.0 - ((sy - u_stage_rect.y) * u_stage_rect.w) * 2.0;
  return float2(nx, ny);
}

// ---- 1. Pass 1: Per-Sample 4x MSAA Loop-Blinn Quadratic Bezier Stencil -----

struct VSStencilIn {
  float4 pos_uv : POSITION; // (x, y, u, v)
};

struct PSStencilIn {
  float4 pos : SV_POSITION;
  float2 uv  : TEXCOORD0;
};

PSStencilIn vs_stencil(VSStencilIn inp) {
  PSStencilIn o;
  o.pos = float4(stageToNdc(inp.pos_uv.xy), 0.0, 1.0);
  o.uv = inp.pos_uv.zw;
  return o;
}

float4 ps_stencil(PSStencilIn inp, uint sampleIdx : SV_SampleIndex) : SV_TARGET {
  // Straight fan tris carry uv = (0, 1) -> f = -1.0 < 0 (always kept).
  // Quadratic Bezier lens tris carry (0,0)-(0.5,0)-(1,1) -> exact curve at f < 0!
  float f = inp.uv.x * inp.uv.x - inp.uv.y;
  if (f >= 0.0) {
    discard;
  }
  return float4(0.0, 0.0, 0.0, 0.0);
}

// ---- 2. Pass 2: Cover Quad (Solid / Gradients / Bitmap + CXFORM) -----------

struct PSCoverIn {
  float4 pos     : SV_POSITION;
  float2 localPx : TEXCOORD0;
};

PSCoverIn vs_cover(uint vid : SV_VertexID) {
  float2 c;
  if (vid == 0u)      c = float2(u_bbox.x, u_bbox.y);
  else if (vid == 1u) c = float2(u_bbox.z, u_bbox.y);
  else if (vid == 2u) c = float2(u_bbox.z, u_bbox.w);
  else if (vid == 3u) c = float2(u_bbox.x, u_bbox.y);
  else if (vid == 4u) c = float2(u_bbox.z, u_bbox.w);
  else                c = float2(u_bbox.x, u_bbox.w);

  PSCoverIn o;
  o.pos = float4(stageToNdc(c), 0.0, 1.0);
  o.localPx = c;
  return o;
}

float getGradRatio(uint idx) {
  float4 v = u_grad_ratios[idx >> 2u];
  uint lane = idx & 3u;
  if (lane == 0u) return v.x;
  if (lane == 1u) return v.y;
  if (lane == 2u) return v.z;
  return v.w;
}

float applySpread(float t, uint spreadMode) {
  if (spreadMode == 1u) {
    // Reflect
    float m = fmod(abs(t), 2.0);
    return (m > 1.0) ? (2.0 - m) : m;
  }
  if (spreadMode == 2u) {
    // Repeat
    return frac(t);
  }
  return saturate(t);
}

float4 evalGradient(float t) {
  uint count = (uint)u_fill_params.w;
  if (count == 0u) return u_solid_color;
  if (count == 1u) return u_grad_colors[0];

  float r0 = getGradRatio(0u);
  if (t <= r0) return u_grad_colors[0];

  [unroll]
  for (uint i = 1u; i < 16u; i++) {
    if (i >= count) break;
    float ri = getGradRatio(i);
    if (t <= ri) {
      float rPrev = getGradRatio(i - 1u);
      float span = max(ri - rPrev, 1e-5);
      float f = saturate((t - rPrev) / span);
      return lerp(u_grad_colors[i - 1u], u_grad_colors[i], f);
    }
  }
  return u_grad_colors[count - 1u];
}

float4 ps_cover(PSCoverIn inp) : SV_TARGET {
  uint kind = (uint)u_fill_params.x;
  uint spread = (uint)u_fill_params.y;
  float4 col = u_solid_color;

  if (kind == 1u || kind == 2u || kind == 3u) {
    float2 g;
    g.x = u_inv_fill0.x * inp.localPx.x + u_inv_fill0.y * inp.localPx.y + u_inv_fill0.z;
    g.y = u_inv_fill1.x * inp.localPx.x + u_inv_fill1.y * inp.localPx.y + u_inv_fill1.z;
    float t = 0.0;
    if (kind == 1u) {
      t = g.x * 0.5 + 0.5;
    } else if (kind == 2u) {
      t = length(g);
    } else {
      // Exact Flash focal radial gradient
      float fp = clamp(u_fill_params.z, -0.98, 0.98);
      float2 d = float2(g.x - fp, g.y);
      float a = dot(d, d);
      if (a > 1e-7) {
        float b = 2.0 * fp * d.x;
        float c = fp * fp - 1.0;
        float disc = max(b * b - 4.0 * a * c, 0.0);
        float s = (-b + sqrt(disc)) / (2.0 * a);
        t = (s > 1e-6) ? (1.0 / s) : 1.0;
      }
    }
    col = evalGradient(applySpread(t, spread));
  } else if (kind == 4u && u_tex_params.w > 0.5) {
    float2 bp;
    bp.x = u_inv_fill0.x * inp.localPx.x + u_inv_fill0.y * inp.localPx.y + u_inv_fill0.z;
    bp.y = u_inv_fill1.x * inp.localPx.x + u_inv_fill1.y * inp.localPx.y + u_inv_fill1.z;
    float2 uv = bp * u_tex_params.xy;
    if (u_tex_params.z > 0.5) {
      uv = saturate(uv);
    } else {
      uv = frac(uv);
    }
    col = g_tex.Sample(g_samp, uv);
  }

  // Apply Flash CXFORM (multiplier + additive offset) and output premultiplied RGBA
  col = saturate(col * u_cx_mul + u_cx_add);
  return float4(col.rgb * col.a, col.a);
}

// ---- 3. 4x MSAA Vector Stroke Pass -----------------------------------------

struct VSStrokeIn {
  float2 pos : POSITION;
};

struct PSStrokeIn {
  float4 pos : SV_POSITION;
};

PSStrokeIn vs_stroke(VSStrokeIn inp) {
  PSStrokeIn o;
  o.pos = float4(stageToNdc(inp.pos), 0.0, 1.0);
  return o;
}

float4 ps_stroke(PSStrokeIn inp) : SV_TARGET {
  float4 col = saturate(u_solid_color * u_cx_mul + u_cx_add);
  return float4(col.rgb * col.a, col.a);
}

// ---- 4. Fullscreen Clip-Pop & Post-Process Triangle ------------------------

struct PSFullIn {
  float4 pos : SV_POSITION;
  float2 uv  : TEXCOORD0;
};

PSFullIn vs_fullscreen(uint vid : SV_VertexID) {
  float2 uv;
  if (vid == 0u)      uv = float2(0.0, 0.0);
  else if (vid == 1u) uv = float2(2.0, 0.0);
  else                uv = float2(0.0, 2.0);
  PSFullIn o;
  o.pos = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 0.0, 1.0);
  o.uv = uv;
  return o;
}

PSFullIn VS_Fullscreen(uint vid : SV_VertexID) {
  return vs_fullscreen(vid);
}

PSFullIn VS_FilterRect(uint vid : SV_VertexID) {
  float2 uv;
  if (vid == 0u)      uv = float2(u_filt_rect_uv.x, u_filt_rect_uv.y);
  else if (vid == 1u) uv = float2(u_filt_rect_uv.z, u_filt_rect_uv.y);
  else if (vid == 2u) uv = float2(u_filt_rect_uv.z, u_filt_rect_uv.w);
  else if (vid == 3u) uv = float2(u_filt_rect_uv.x, u_filt_rect_uv.y);
  else if (vid == 4u) uv = float2(u_filt_rect_uv.z, u_filt_rect_uv.w);
  else                uv = float2(u_filt_rect_uv.x, u_filt_rect_uv.w);
  PSFullIn o;
  o.pos = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 0.0, 1.0);
  o.uv = uv;
  return o;
}

float4 ps_noop(PSFullIn inp) : SV_TARGET {
  return float4(0.0, 0.0, 0.0, 0.0);
}

float4 PS_FilterClear(PSFullIn inp) : SV_TARGET {
  return float4(0.0, 0.0, 0.0, 0.0);
}

float4 PS_FilterResolveMS(PSFullIn inp) : SV_TARGET {
  int2 p = int2(inp.pos.xy);
  uint sc = clamp((uint)(u_filt_texel.w + 0.5), 1u, 8u);
  float4 acc = float4(0.0, 0.0, 0.0, 0.0);
  for (uint s = 0u; s < sc; s++) {
    acc += g_tex_ms.Load(p, (int)s);
  }
  return acc / (float)sc;
}

float4 PS_FilterResolve1x(PSFullIn inp) : SV_TARGET {
  return g_tex.Load(int3(int2(inp.pos.xy), 0));
}

// ---- 5. Pooled Offscreen GPU Pixel Filters (Premultiplied RGBA8) -----------

float4 sampleFiltTex(Texture2D tex, float2 uv) {
  if (uv.x < u_filt_uv_bounds.x || uv.x > u_filt_uv_bounds.z ||
      uv.y < u_filt_uv_bounds.y || uv.y > u_filt_uv_bounds.w) {
    return float4(0.0, 0.0, 0.0, 0.0);
  }
  return tex.Sample(g_samp_clamp, uv);
}

float4 PS_FilterBlur(PSFullIn inp) : SV_TARGET {
  if (u_filt_texel.z <= 0.01) {
    return sampleFiltTex(g_tex, inp.uv);
  }
  float2 st = u_filt_texel.xy;
  float4 sum = sampleFiltTex(g_tex, inp.uv) * 0.22702703;
  sum += (sampleFiltTex(g_tex, inp.uv + st * 1.0) + sampleFiltTex(g_tex, inp.uv - st * 1.0)) * 0.19459459;
  sum += (sampleFiltTex(g_tex, inp.uv + st * 2.0) + sampleFiltTex(g_tex, inp.uv - st * 2.0)) * 0.12162162;
  sum += (sampleFiltTex(g_tex, inp.uv + st * 3.0) + sampleFiltTex(g_tex, inp.uv - st * 3.0)) * 0.05405405;
  sum += (sampleFiltTex(g_tex, inp.uv + st * 4.0) + sampleFiltTex(g_tex, inp.uv - st * 4.0)) * 0.01621622;
  return sum;
}

float4 PS_FilterGlowShadow(PSFullIn inp) : SV_TARGET {
  float4 src = sampleFiltTex(g_tex, inp.uv);
  float2 shUv = inp.uv - u_filt_offset.xy;
  float blurA = sampleFiltTex(g_tex1, shUv).a;
  float strength = max(u_filt_texel.w, 0.0);
  uint flags = (uint)(u_filt_offset.z + 0.5);
  uint kind  = (uint)(u_filt_offset.w + 0.5);

  bool inner    = (flags & 1u) != 0u;
  bool knockout = (flags & 2u) != 0u;
  bool compSrc  = (flags & 4u) != 0u;

  float effA = inner
    ? saturate((1.0 - blurA) * u_filt_color.a * strength)
    : saturate(blurA * u_filt_color.a * strength);
  float4 fx = float4(u_filt_color.rgb * effA, effA);

  if (kind == 3u) {
    // Bevel: add subtle opposite-direction highlight ridge inside source
    float hiBlur = sampleFiltTex(g_tex1, inp.uv + u_filt_offset.xy).a;
    float hiA = saturate((1.0 - hiBlur) * strength * 0.55) * src.a;
    float4 hi = float4(hiA, hiA, hiA, hiA);
    fx = saturate(fx * src.a + hi);
  }

  if (inner) {
    fx *= src.a;
    if (knockout || !compSrc) {
      return fx;
    }
    return fx + src * (1.0 - fx.a);
  }

  if (knockout) {
    return fx * (1.0 - src.a);
  }
  if (!compSrc) {
    return fx;
  }
  // Source composited over outer glow/shadow (both premultiplied)
  return src + fx * (1.0 - src.a);
}

float4 PS_FilterColorMatrix(PSFullIn inp) : SV_TARGET {
  float4 c = g_tex.Sample(g_samp_clamp, inp.uv);
  if (c.a <= 1e-5) {
    return float4(0.0, 0.0, 0.0, 0.0);
  }
  float4 s = float4(c.rgb / c.a, c.a);
  float4 res;
  res.r = dot(u_cm_row0, s) + u_cm_off.r;
  res.g = dot(u_cm_row1, s) + u_cm_off.g;
  res.b = dot(u_cm_row2, s) + u_cm_off.b;
  res.a = dot(u_cm_row3, s) + u_cm_off.a;
  res = saturate(res);
  return float4(res.rgb * res.a, res.a);
}

float getConvWeight(uint idx) {
  float4 v = u_conv_w[idx >> 2u];
  uint lane = idx & 3u;
  if (lane == 0u) return v.x;
  if (lane == 1u) return v.y;
  if (lane == 2u) return v.z;
  return v.w;
}

float4 PS_FilterConvolution(PSFullIn inp) : SV_TARGET {
  uint mx = clamp((uint)(u_extra0.x + 0.5), 1u, 5u);
  uint my = clamp((uint)(u_extra0.y + 0.5), 1u, 5u);
  float invDiv = u_extra0.z;
  float bias = u_extra0.w;
  uint flags = (uint)(u_filt_offset.z + 0.5);
  bool preserveAlpha = (flags & 1u) != 0u;
  bool doClamp       = (flags & 2u) != 0u;

  float4 src = sampleFiltTex(g_tex, inp.uv);
  int halfX = (int)(mx >> 1u);
  int halfY = (int)(my >> 1u);
  float4 defPremul = float4(u_filt_color.rgb * u_filt_color.a, u_filt_color.a);
  float4 acc = float4(0.0, 0.0, 0.0, 0.0);

  [unroll]
  for (uint ky = 0u; ky < 5u; ky++) {
    if (ky >= my) break;
    [unroll]
    for (uint kx = 0u; kx < 5u; kx++) {
      if (kx >= mx) break;
      float w = getConvWeight(ky * mx + kx);
      float2 suv = inp.uv + float2((float)((int)kx - halfX) * u_filt_texel.x,
                                   (float)((int)ky - halfY) * u_filt_texel.y);
      float4 s;
      if (!doClamp && (suv.x < 0.0 || suv.x > 1.0 || suv.y < 0.0 || suv.y > 1.0)) {
        s = defPremul;
      } else {
        s = sampleFiltTex(g_tex, saturate(suv));
      }
      acc += s * w;
    }
  }

  float outA = preserveAlpha ? src.a : saturate(acc.a * invDiv + bias);
  if (outA <= 1e-5) {
    return float4(0.0, 0.0, 0.0, 0.0);
  }
  float3 rgbPremul = clamp(acc.rgb * invDiv + bias * outA, 0.0, outA);
  return float4(rgbPremul, outA);
}

float extractDispComp(float4 m, uint comp) {
  if (comp == 1u) return m.r;
  if (comp == 2u) return m.g;
  if (comp == 4u) return m.b;
  if (comp == 8u) return m.a;
  return 0.5;
}

float4 PS_FilterDisplacement(PSFullIn inp) : SV_TARGET {
  float4 src = g_tex.Sample(g_samp_clamp, inp.uv);
  float2 screenPx = inp.uv * u_extra3.xy;
  float2 stagePx = (screenPx - u_extra2.xy) * u_extra2.z + u_extra3.zw;
  float2 mapUv = (stagePx - u_extra0.xy) * u_extra0.zw;
  if (mapUv.x < 0.0 || mapUv.x > 1.0 || mapUv.y < 0.0 || mapUv.y > 1.0) {
    return src;
  }

  float4 mp = g_tex1.Sample(g_samp_clamp, mapUv);
  uint compX = (uint)(u_extra1.z + 0.5);
  uint compY = (uint)(u_extra1.w + 0.5);
  float dx = (extractDispComp(mp, compX) - 0.5) * u_extra1.x;
  float dy = (extractDispComp(mp, compY) - 0.5) * u_extra1.y;
  float2 suv = inp.uv + float2(dx, dy);

  uint mode = (uint)(u_extra2.w + 0.5);
  if (mode == 0u) {
    // Wrap
    return g_tex.Sample(g_samp_clamp, frac(suv));
  }
  if (mode == 1u) {
    // Clamp
    return g_tex.Sample(g_samp_clamp, saturate(suv));
  }
  bool oob = (suv.x < 0.0 || suv.x > 1.0 || suv.y < 0.0 || suv.y > 1.0);
  if (mode == 2u) {
    // Ignore
    return oob ? src : g_tex.Sample(g_samp_clamp, suv);
  }
  // Mode 3: Color
  if (oob) {
    return float4(u_filt_color.rgb * u_filt_color.a, u_filt_color.a);
  }
  return g_tex.Sample(g_samp_clamp, suv);
}

float getFiltGradRatio(uint idx) {
  float4 v = u_fgrad_ratios[idx >> 2u];
  uint lane = idx & 3u;
  if (lane == 0u) return v.x;
  if (lane == 1u) return v.y;
  if (lane == 2u) return v.z;
  return v.w;
}

float4 evalFiltGradient(float t) {
  uint count = clamp((uint)(u_extra0.x + 0.5), 0u, 8u);
  if (count == 0u) return u_filt_color;
  if (count == 1u) return u_fgrad_colors[0];

  float r0 = getFiltGradRatio(0u);
  if (t <= r0) return u_fgrad_colors[0];

  [unroll]
  for (uint i = 1u; i < 8u; i++) {
    if (i >= count) break;
    float ri = getFiltGradRatio(i);
    if (t <= ri) {
      float rPrev = getFiltGradRatio(i - 1u);
      float span = max(ri - rPrev, 1e-5);
      float f = saturate((t - rPrev) / span);
      return lerp(u_fgrad_colors[i - 1u], u_fgrad_colors[i], f);
    }
  }
  return u_fgrad_colors[count - 1u];
}

float4 PS_FilterGradientGlow(PSFullIn inp) : SV_TARGET {
  float4 src = sampleFiltTex(g_tex, inp.uv);
  float strength = max(u_filt_texel.w, 0.0);
  uint flags = (uint)(u_filt_offset.z + 0.5);
  uint kind  = (uint)(u_filt_offset.w + 0.5);

  bool inner    = (flags & 1u) != 0u;
  bool knockout = (flags & 2u) != 0u;
  bool compSrc  = (flags & 4u) != 0u;

  float4 fx;
  if (kind == 8u) {
    // GradientBevel: directional ridge mapped through 8-stop RGBA LUT
    float a1 = sampleFiltTex(g_tex1, inp.uv - u_filt_offset.xy).a;
    float a2 = sampleFiltTex(g_tex1, inp.uv + u_filt_offset.xy).a;
    float t = saturate(0.5 + (a1 - a2) * 0.5 * strength);
    float4 gc = evalFiltGradient(t);
    float cov = saturate((a1 + a2) * 2.0);
    float effA = gc.a * cov;
    fx = float4(gc.rgb * effA, effA);
  } else {
    // GradientGlow: blurred silhouette alpha mapped through 8-stop RGBA LUT
    float blurA = sampleFiltTex(g_tex1, inp.uv - u_filt_offset.xy).a;
    float t = inner
      ? saturate((1.0 - blurA) * strength)
      : saturate(blurA * strength);
    float4 gc = evalFiltGradient(t);
    float cov = inner ? src.a : saturate(blurA * 4.0);
    float effA = gc.a * cov;
    fx = float4(gc.rgb * effA, effA);
  }

  if (inner) {
    fx *= src.a;
    if (knockout || !compSrc) {
      return fx;
    }
    return fx + src * (1.0 - fx.a);
  }

  if (knockout) {
    return fx * (1.0 - src.a);
  }
  if (!compSrc) {
    return fx;
  }
  // Source composited over outer gradient glow/bevel (both premultiplied)
  return src + fx * (1.0 - src.a);
}

float4 PS_FilterComposite(PSFullIn inp) : SV_TARGET {
  float4 c = g_tex.Sample(g_samp_clamp, inp.uv);
  if (c.a <= 0.0005) {
    discard;
  }
  return c;
}
