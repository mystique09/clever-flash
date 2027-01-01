// ============================================================================
// CleverFlash — WebGPU 4x MSAA Stencil-Then-Cover + Loop-Blinn +
// GPU Filters (v3) + 14 BlendModes + Live Stage3D AGAL->WGSL (`CF3D` v2)
// Renderer (`web/webgpu_renderer.mjs`)
//
// Drop-in peer of `WebGL2FlashRenderer` executing the exact same `CFGR` v1/v2/v3
// binary command stream emitted by the pure CleverLang core:
//   - 4x MSAA offscreen render target (`rgba8unorm` + `depth24plus-stencil8`)
//   - Formally-verified 8-bit hardware stencil protocol + 126-level `clipDepth`
//   - Solid, Linear/Radial/Focal Gradients (16 stops + Pad/Reflect/Repeat),
//     Bitmap fills (RGBA8 + browser-native JPEG/PNG/GIF + JPEG3 alpha), CXFORM
//   - All 14 Flash BlendModes (`CMD_SET_BLEND = 9`)
//   - Nested GPU Filter Groups (`CMD_FILTER_BEGIN = 10` / `CMD_FILTER_END = 11`):
//     9-tap separable Gaussian Blur, DropShadow, Glow, Bevel, 4x5 ColorMatrix
//     (plus direct single-draw ColorMatrix fast-path), Convolution (<= 5x5),
//     DisplacementMap, GradientGlow, GradientBevel, scissored dirty-rects &
//     cross-frame static GPU filter texture cache
//   - Single per-frame dynamic uniform ring buffer (`queue.writeBuffer` once)
// ============================================================================

const WGSL_SOLID_UNI = `
struct SolidUni {
  mat0: vec4<f32>,
  mat1: vec4<f32>,
  stageRect: vec4<f32>,
  bbox: vec4<f32>,
  cxMul: vec4<f32>,
  cxAdd: vec4<f32>,
  solidColor: vec4<f32>,
  cmMeta: vec4<f32>, // x = cmOn, y = blendMode
  cmM0: vec4<f32>,
  cmM1: vec4<f32>,
  cmM2: vec4<f32>,
  cmM3: vec4<f32>,
  cmOff: vec4<f32>,
};
`;

const WGSL_FULL_UNI = `
struct FullCoverUni {
  mat0: vec4<f32>,
  mat1: vec4<f32>,
  stageRect: vec4<f32>,
  bbox: vec4<f32>,
  cxMul: vec4<f32>,
  cxAdd: vec4<f32>,
  solidColor: vec4<f32>,
  cmMeta: vec4<f32>, // x = cmOn, y = blendMode
  cmM0: vec4<f32>,
  cmM1: vec4<f32>,
  cmM2: vec4<f32>,
  cmM3: vec4<f32>,
  cmOff: vec4<f32>,
  invFill0: vec4<f32>,
  invFill1: vec4<f32>,
  fillParams: vec4<f32>, // kind, spread, focal, stopCount
  texParams: vec4<f32>,  // 1/w, 1/h, clipped, hasTex
  gradColors: array<vec4<f32>, 16>,
  gradRatios: array<vec4<f32>, 4>,
};
`;

const WGSL_POST_UNI = `
struct PostUni {
  v0: vec4<f32>,
  v1: vec4<f32>,
  v2: vec4<f32>,
  v3: vec4<f32>,
  v4: vec4<f32>,
  v5: vec4<f32>,
  v6: vec4<f32>,
  v7: vec4<f32>,
  arr0: array<vec4<f32>, 8>,
  arr1: array<vec4<f32>, 2>,
};
`;

const WGSL_BLEND_ADJUST = `
fn adjustBlendOutput(premul: vec4<f32>, blendModeF: f32) -> vec4<f32> {
  let bm = i32(blendModeF + 0.5);
  if (bm == 6) {
    // DARKEN uses blend op 'min': transparent pixels must emit rgb = 1.0
    var rgb = vec3<f32>(1.0);
    if (premul.a > 1e-4) {
      rgb = premul.rgb / premul.a;
    }
    return vec4<f32>(mix(vec3<f32>(1.0), rgb, premul.a), premul.a);
  }
  if (bm == 10) {
    // INVERT: emit (a,a,a,a) so (1-dst)*a + dst*(1-a)
    return vec4<f32>(vec3<f32>(premul.a), premul.a);
  }
  return premul;
}
`;

// 1. Stencil Loop-Blinn Pass + Solid Cover + Stroke + Fullscreen Clear/ClipPop
const SHADER_2D_SOLID = `
${WGSL_SOLID_UNI}
${WGSL_BLEND_ADJUST}

@group(0) @binding(0) var<uniform> u: SolidUni;

struct StencilOut {
  @builtin(position) pos: vec4<f32>,
  @location(0) uv: vec2<f32>,
};

@vertex
fn vs_stencil(@location(0) a_pos_uv: vec4<f32>) -> StencilOut {
  let sx = u.mat0.x * a_pos_uv.x + u.mat0.y * a_pos_uv.y + u.mat0.z;
  let sy = u.mat1.x * a_pos_uv.x + u.mat1.y * a_pos_uv.y + u.mat1.z;
  let nx = ((sx - u.stageRect.x) * u.stageRect.z) * 2.0 - 1.0;
  let ny = 1.0 - ((sy - u.stageRect.y) * u.stageRect.w) * 2.0;
  var out: StencilOut;
  out.pos = vec4<f32>(nx, ny, 0.0, 1.0);
  out.uv = a_pos_uv.zw;
  return out;
}

@fragment
fn fs_stencil(in: StencilOut) -> @location(0) vec4<f32> {
  if (in.uv.x * in.uv.x - in.uv.y >= 0.0) {
    discard;
  }
  return vec4<f32>(0.0);
}

@vertex
fn vs_cover_solid(@builtin(vertex_index) vid: u32) -> @builtin(position) vec4<f32> {
  var c: vec2<f32>;
  switch (vid) {
    case 0u: { c = vec2<f32>(u.bbox.x, u.bbox.y); }
    case 1u: { c = vec2<f32>(u.bbox.z, u.bbox.y); }
    case 2u: { c = vec2<f32>(u.bbox.z, u.bbox.w); }
    case 3u: { c = vec2<f32>(u.bbox.x, u.bbox.y); }
    case 4u: { c = vec2<f32>(u.bbox.z, u.bbox.w); }
    default: { c = vec2<f32>(u.bbox.x, u.bbox.w); }
  }
  let sx = u.mat0.x * c.x + u.mat0.y * c.y + u.mat0.z;
  let sy = u.mat1.x * c.x + u.mat1.y * c.y + u.mat1.z;
  let nx = ((sx - u.stageRect.x) * u.stageRect.z) * 2.0 - 1.0;
  let ny = 1.0 - ((sy - u.stageRect.y) * u.stageRect.w) * 2.0;
  return vec4<f32>(nx, ny, 0.0, 1.0);
}

@vertex
fn vs_stroke(@location(0) a_pos: vec2<f32>) -> @builtin(position) vec4<f32> {
  let sx = u.mat0.x * a_pos.x + u.mat0.y * a_pos.y + u.mat0.z;
  let sy = u.mat1.x * a_pos.x + u.mat1.y * a_pos.y + u.mat1.z;
  let nx = ((sx - u.stageRect.x) * u.stageRect.z) * 2.0 - 1.0;
  let ny = 1.0 - ((sy - u.stageRect.y) * u.stageRect.w) * 2.0;
  return vec4<f32>(nx, ny, 0.0, 1.0);
}

@fragment
fn fs_solid() -> @location(0) vec4<f32> {
  var c = clamp(u.solidColor * u.cxMul + u.cxAdd, vec4<f32>(0.0), vec4<f32>(1.0));
  if (u.cmMeta.x > 0.5 && c.a > 1e-4) {
    c = clamp(vec4<f32>(
      dot(u.cmM0, c) + u.cmOff.r,
      dot(u.cmM1, c) + u.cmOff.g,
      dot(u.cmM2, c) + u.cmOff.b,
      dot(u.cmM3, c) + u.cmOff.a
    ), vec4<f32>(0.0), vec4<f32>(1.0));
  }
  return adjustBlendOutput(vec4<f32>(c.rgb * c.a, c.a), u.cmMeta.y);
}

@vertex
fn vs_full(@builtin(vertex_index) vid: u32) -> @builtin(position) vec4<f32> {
  var p: vec2<f32>;
  switch (vid) {
    case 0u: { p = vec2<f32>(-1.0, -1.0); }
    case 1u: { p = vec2<f32>( 3.0, -1.0); }
    default: { p = vec2<f32>(-1.0,  3.0); }
  }
  return vec4<f32>(p, 0.0, 1.0);
}

@fragment
fn fs_noop() -> @location(0) vec4<f32> {
  return vec4<f32>(0.0);
}

@fragment
fn fs_clear_color() -> @location(0) vec4<f32> {
  return u.solidColor;
}
`;

// 2. Full Cover Shader (Linear/Radial/Focal Gradients + Bitmap Fills + CXFORM + Direct CM)
const SHADER_2D_COVER_FULL = `
${WGSL_FULL_UNI}
${WGSL_BLEND_ADJUST}

@group(0) @binding(0) var<uniform> u: FullCoverUni;
@group(1) @binding(0) var u_tex: texture_2d<f32>;
@group(1) @binding(1) var u_samp: sampler;

struct CoverOut {
  @builtin(position) pos: vec4<f32>,
  @location(0) localPos: vec2<f32>,
};

@vertex
fn vs_cover_full(@builtin(vertex_index) vid: u32) -> CoverOut {
  var c: vec2<f32>;
  switch (vid) {
    case 0u: { c = vec2<f32>(u.bbox.x, u.bbox.y); }
    case 1u: { c = vec2<f32>(u.bbox.z, u.bbox.y); }
    case 2u: { c = vec2<f32>(u.bbox.z, u.bbox.w); }
    case 3u: { c = vec2<f32>(u.bbox.x, u.bbox.y); }
    case 4u: { c = vec2<f32>(u.bbox.z, u.bbox.w); }
    default: { c = vec2<f32>(u.bbox.x, u.bbox.w); }
  }
  let sx = u.mat0.x * c.x + u.mat0.y * c.y + u.mat0.z;
  let sy = u.mat1.x * c.x + u.mat1.y * c.y + u.mat1.z;
  let nx = ((sx - u.stageRect.x) * u.stageRect.z) * 2.0 - 1.0;
  let ny = 1.0 - ((sy - u.stageRect.y) * u.stageRect.w) * 2.0;
  var out: CoverOut;
  out.pos = vec4<f32>(nx, ny, 0.0, 1.0);
  out.localPos = c;
  return out;
}

fn getGradRatio(idx: i32) -> f32 {
  let v = u.gradRatios[idx >> 2];
  switch (idx & 3) {
    case 0: { return v.x; }
    case 1: { return v.y; }
    case 2: { return v.z; }
    default: { return v.w; }
  }
}

fn applySpread(t: f32, mode: i32) -> f32 {
  if (mode == 1) {
    let at = abs(t);
    let m = at - 2.0 * floor(at * 0.5);
    if (m > 1.0) { return 2.0 - m; }
    return m;
  }
  if (mode == 2) {
    return fract(t);
  }
  return clamp(t, 0.0, 1.0);
}

fn evalGrad(t: f32) -> vec4<f32> {
  let cnt = i32(u.fillParams.w + 0.5);
  if (cnt <= 0) { return u.solidColor; }
  if (cnt == 1) { return u.gradColors[0]; }
  if (t <= getGradRatio(0)) { return u.gradColors[0]; }
  for (var i = 1; i < 16; i = i + 1) {
    if (i >= cnt) { break; }
    let rCurr = getGradRatio(i);
    if (t <= rCurr) {
      let rPrev = getGradRatio(i - 1);
      let span = max(rCurr - rPrev, 1e-5);
      let f = clamp((t - rPrev) / span, 0.0, 1.0);
      return mix(u.gradColors[i - 1], u.gradColors[i], f);
    }
  }
  return u.gradColors[min(cnt - 1, 15)];
}

@fragment
fn fs_cover_full(in: CoverOut) -> @location(0) vec4<f32> {
  let kind = i32(u.fillParams.x + 0.5);
  let spread = i32(u.fillParams.y + 0.5);
  let bp = vec2<f32>(
    u.invFill0.x * in.localPos.x + u.invFill0.y * in.localPos.y + u.invFill0.z,
    u.invFill1.x * in.localPos.x + u.invFill1.y * in.localPos.y + u.invFill1.z
  );
  // Sample texture unconditionally in uniform control flow for WGSL derivative validity
  var uv = bp * u.texParams.xy;
  if (u.texParams.z > 0.5) {
    let halfTex = 0.5 * u.texParams.xy;
    uv = clamp(uv, halfTex, vec2<f32>(1.0) - halfTex);
  } else {
    uv = fract(uv);
  }
  let texSample = textureSample(u_tex, u_samp, uv);

  var col = u.solidColor;
  if (kind == 1 || kind == 2 || kind == 3) {
    var t = 0.0;
    if (kind == 1) {
      t = bp.x * 0.5 + 0.5;
    } else if (kind == 2) {
      t = length(bp);
    } else {
      let fp = clamp(u.fillParams.z, -0.98, 0.98);
      let d = vec2<f32>(bp.x - fp, bp.y);
      let a = dot(d, d);
      if (a > 1e-7) {
        let b = 2.0 * fp * d.x;
        let c = fp * fp - 1.0;
        let disc = max(b * b - 4.0 * a * c, 0.0);
        let s = (-b + sqrt(disc)) / (2.0 * a);
        if (s > 1e-6) { t = 1.0 / s; } else { t = 1.0; }
      }
    }
    col = evalGrad(applySpread(t, spread));
  } else if (kind == 4) {
    if (u.texParams.w < 0.5) { discard; }
    col = texSample;
  }

  var c = clamp(col * u.cxMul + u.cxAdd, vec4<f32>(0.0), vec4<f32>(1.0));
  if (u.cmMeta.x > 0.5 && c.a > 1e-4) {
    c = clamp(vec4<f32>(
      dot(u.cmM0, c) + u.cmOff.r,
      dot(u.cmM1, c) + u.cmOff.g,
      dot(u.cmM2, c) + u.cmOff.b,
      dot(u.cmM3, c) + u.cmOff.a
    ), vec4<f32>(0.0), vec4<f32>(1.0));
  }
  return adjustBlendOutput(vec4<f32>(c.rgb * c.a, c.a), u.cmMeta.y);
}
`;

// 3. Post-Process / GPU Filter Shaders (1-texture and 2-texture layouts, top-left UV)
const SHADER_POST_1TEX = `
${WGSL_POST_UNI}
${WGSL_BLEND_ADJUST}

@group(0) @binding(0) var<uniform> u: PostUni;
@group(1) @binding(0) var u_tex: texture_2d<f32>;
@group(1) @binding(1) var u_samp: sampler;

struct PostOut {
  @builtin(position) pos: vec4<f32>,
  @location(0) uv: vec2<f32>,
};

@vertex
fn vs_post(@builtin(vertex_index) vid: u32) -> PostOut {
  var p: vec2<f32>;
  switch (vid) {
    case 0u: { p = vec2<f32>(-1.0, -1.0); }
    case 1u: { p = vec2<f32>( 3.0, -1.0); }
    default: { p = vec2<f32>(-1.0,  3.0); }
  }
  var out: PostOut;
  out.pos = vec4<f32>(p, 0.0, 1.0);
  // Top-left WebGPU UV: y=+1 -> v=0, y=-1 -> v=1
  out.uv = vec2<f32>(p.x * 0.5 + 0.5, 0.5 - p.y * 0.5);
  return out;
}

@vertex
fn vs_quad(@builtin(vertex_index) vid: u32) -> PostOut {
  // u.v1 = (x0_ndc, yTop_ndc, x1_ndc, yBot_ndc)
  var uv: vec2<f32>;
  switch (vid) {
    case 0u: { uv = vec2<f32>(0.0, 0.0); }
    case 1u: { uv = vec2<f32>(1.0, 0.0); }
    case 2u: { uv = vec2<f32>(1.0, 1.0); }
    case 3u: { uv = vec2<f32>(0.0, 0.0); }
    case 4u: { uv = vec2<f32>(1.0, 1.0); }
    default: { uv = vec2<f32>(0.0, 1.0); }
  }
  var out: PostOut;
  out.uv = uv;
  out.pos = vec4<f32>(
    mix(u.v1.x, u.v1.z, uv.x),
    mix(u.v1.y, u.v1.w, uv.y),
    0.0,
    1.0
  );
  return out;
}

@fragment
fn fs_blur(in: PostOut) -> @location(0) vec4<f32> {
  let dir = u.v0.xy;
  var acc = textureSampleLevel(u_tex, u_samp, in.uv, 0.0) * 0.2270270270;
  acc += textureSampleLevel(u_tex, u_samp, clamp(in.uv + dir * 1.0, vec2<f32>(0.0), vec2<f32>(1.0)), 0.0) * 0.1945945946;
  acc += textureSampleLevel(u_tex, u_samp, clamp(in.uv - dir * 1.0, vec2<f32>(0.0), vec2<f32>(1.0)), 0.0) * 0.1945945946;
  acc += textureSampleLevel(u_tex, u_samp, clamp(in.uv + dir * 2.0, vec2<f32>(0.0), vec2<f32>(1.0)), 0.0) * 0.1216216216;
  acc += textureSampleLevel(u_tex, u_samp, clamp(in.uv - dir * 2.0, vec2<f32>(0.0), vec2<f32>(1.0)), 0.0) * 0.1216216216;
  acc += textureSampleLevel(u_tex, u_samp, clamp(in.uv + dir * 3.0, vec2<f32>(0.0), vec2<f32>(1.0)), 0.0) * 0.0540540541;
  acc += textureSampleLevel(u_tex, u_samp, clamp(in.uv - dir * 3.0, vec2<f32>(0.0), vec2<f32>(1.0)), 0.0) * 0.0540540541;
  acc += textureSampleLevel(u_tex, u_samp, clamp(in.uv + dir * 4.0, vec2<f32>(0.0), vec2<f32>(1.0)), 0.0) * 0.0162162162;
  acc += textureSampleLevel(u_tex, u_samp, clamp(in.uv - dir * 4.0, vec2<f32>(0.0), vec2<f32>(1.0)), 0.0) * 0.0162162162;
  return acc;
}

@fragment
fn fs_color_matrix(in: PostOut) -> @location(0) vec4<f32> {
  // v0..v3 = m0..m3, v4 = off (already / 255)
  let p = textureSampleLevel(u_tex, u_samp, in.uv, 0.0);
  if (p.a <= 1e-4 && u.v4.a <= 1e-4) {
    return vec4<f32>(0.0);
  }
  var c = vec4<f32>(0.0);
  if (p.a > 1e-4) {
    c = vec4<f32>(p.rgb / p.a, p.a);
  }
  let r = clamp(vec4<f32>(
    dot(u.v0, c) + u.v4.r,
    dot(u.v1, c) + u.v4.g,
    dot(u.v2, c) + u.v4.b,
    dot(u.v3, c) + u.v4.a
  ), vec4<f32>(0.0), vec4<f32>(1.0));
  return vec4<f32>(r.rgb * r.a, r.a);
}

fn getConvWeight(idx: i32) -> f32 {
  let v = u.arr0[idx >> 2];
  switch (idx & 3) {
    case 0: { return v.x; }
    case 1: { return v.y; }
    case 2: { return v.z; }
    default: { return v.w; }
  }
}

fn sampleConvStraight(uv: vec2<f32>, vpUv: vec4<f32>, doClamp: bool, defCol: vec4<f32>) -> vec4<f32> {
  let oob = uv.x < vpUv.x || uv.x > vpUv.z || uv.y < vpUv.y || uv.y > vpUv.w;
  if (oob && !doClamp) {
    return defCol;
  }
  let suv = clamp(uv, vpUv.xy, vpUv.zw);
  let p = textureSampleLevel(u_tex, u_samp, suv, 0.0);
  if (p.a > 1e-4) {
    return vec4<f32>(p.rgb / p.a, p.a);
  }
  return vec4<f32>(0.0);
}

@fragment
fn fs_convolution(in: PostOut) -> @location(0) vec4<f32> {
  // v0 = (matX, matY, preserveAlpha, doClamp)
  // v1 = (invDiv, biasNorm, texelX, texelY)
  // v2 = (vpMinU, vpMinV, vpMaxU, vpMaxV)
  // v3 = defColor (straight RGBA 0..1)
  let matX = i32(u.v0.x + 0.5);
  let matY = i32(u.v0.y + 0.5);
  let preserveAlpha = u.v0.z > 0.5;
  let doClamp = u.v0.w > 0.5;

  let centerPremul = textureSampleLevel(u_tex, u_samp, in.uv, 0.0);
  if (preserveAlpha && centerPremul.a <= 1e-4) {
    return vec4<f32>(0.0);
  }

  let halfX = matX / 2;
  let halfY = matY / 2;
  var acc = vec4<f32>(0.0);
  for (var my = 0; my < 5; my = my + 1) {
    if (my >= matY) { break; }
    // Top-left UV: +my moves downward (+V)
    let dy = f32(my - halfY) * u.v1.w;
    let rowBase = my * matX;
    for (var mx = 0; mx < 5; mx = mx + 1) {
      if (mx >= matX) { break; }
      let w = getConvWeight(rowBase + mx);
      if (w != 0.0) {
        let dx = f32(mx - halfX) * u.v1.z;
        acc += sampleConvStraight(in.uv + vec2<f32>(dx, dy), u.v2, doClamp, u.v3) * w;
      }
    }
  }
  let res = clamp(acc * u.v1.x + vec4<f32>(u.v1.y), vec4<f32>(0.0), vec4<f32>(1.0));
  var outA = res.a;
  if (preserveAlpha) { outA = centerPremul.a; }
  return vec4<f32>(res.rgb * outA, outA);
}

@fragment
fn fs_composite(in: PostOut) -> @location(0) vec4<f32> {
  // v0.x = blendMode
  let p = textureSampleLevel(u_tex, u_samp, in.uv, 0.0);
  return adjustBlendOutput(p, u.v0.x);
}

@fragment
fn fs_present(in: PostOut) -> @location(0) vec4<f32> {
  let p = textureSampleLevel(u_tex, u_samp, in.uv, 0.0);
  // Output opaque premultiplied canvas frame cleanly
  return vec4<f32>(p.rgb, 1.0);
}
`;

// 4. Two-Texture GPU Filter Shaders (DropShadow/Glow/Bevel, DisplacementMap, GradientGlow/Bevel)
const SHADER_POST_2TEX = `
${WGSL_POST_UNI}

@group(0) @binding(0) var<uniform> u: PostUni;
@group(1) @binding(0) var u_src: texture_2d<f32>;
@group(1) @binding(1) var u_aux: texture_2d<f32>;
@group(1) @binding(2) var u_samp: sampler;

struct PostOut {
  @builtin(position) pos: vec4<f32>,
  @location(0) uv: vec2<f32>,
};

@vertex
fn vs_post(@builtin(vertex_index) vid: u32) -> PostOut {
  var p: vec2<f32>;
  switch (vid) {
    case 0u: { p = vec2<f32>(-1.0, -1.0); }
    case 1u: { p = vec2<f32>( 3.0, -1.0); }
    default: { p = vec2<f32>(-1.0,  3.0); }
  }
  var out: PostOut;
  out.pos = vec4<f32>(p, 0.0, 1.0);
  out.uv = vec2<f32>(p.x * 0.5 + 0.5, 0.5 - p.y * 0.5);
  return out;
}

fn sampleAuxAlpha(uv: vec2<f32>) -> f32 {
  if (uv.x < 0.0 || uv.x > 1.0 || uv.y < 0.0 || uv.y > 1.0) {
    return 0.0;
  }
  return textureSampleLevel(u_aux, u_samp, uv, 0.0).a;
}

@fragment
fn fs_glow_shadow(in: PostOut) -> @location(0) vec4<f32> {
  // v0 = color (straight RGBA 0..1)
  // v1 = (strength, offU, offV, kind)
  // v2 = (inner, knockout, compSrc, 0)
  let src = textureSampleLevel(u_src, u_samp, in.uv, 0.0);
  let strength = u.v1.x;
  // Top-left UV: positive Flash shadow offset (+dx, +dy) samples (-offU, -offV)
  let off = vec2<f32>(-u.v1.y, -u.v1.z);
  let kind = i32(u.v1.w + 0.5);
  let inner = u.v2.x > 0.5;
  let knockout = u.v2.y > 0.5;
  let compSrc = u.v2.z > 0.5;

  if (kind == 3) {
    let a1 = sampleAuxAlpha(in.uv + off);
    let a2 = sampleAuxAlpha(in.uv - off);
    let diff = clamp((a1 - a2) * strength, -1.0, 1.0);
    var fx: vec4<f32>;
    if (diff >= 0.0) {
      var ha = diff * u.v0.a;
      if (inner) { ha *= src.a; }
      fx = vec4<f32>(vec3<f32>(1.0) * ha, ha);
    } else {
      var sa = (-diff) * u.v0.a;
      if (inner) { sa *= src.a; }
      fx = vec4<f32>(u.v0.rgb * sa, sa);
    }
    if (knockout) {
      if (inner) { return fx; }
      return fx * (1.0 - src.a);
    }
    if (inner) { return fx + src * (1.0 - fx.a); }
    if (compSrc) { return src + fx * (1.0 - src.a); }
    return fx;
  }

  let blurA = sampleAuxAlpha(in.uv + off);
  if (inner) {
    let sa = clamp((1.0 - blurA) * strength, 0.0, 1.0) * u.v0.a * src.a;
    let fx = vec4<f32>(u.v0.rgb * sa, sa);
    if (knockout) { return fx; }
    return fx + src * (1.0 - sa);
  }
  let sa = clamp(blurA * strength, 0.0, 1.0) * u.v0.a;
  let fx = vec4<f32>(u.v0.rgb * sa, sa);
  if (knockout) { return fx * (1.0 - src.a); }
  if (compSrc) { return src + fx * (1.0 - src.a); }
  return fx;
}

fn extractChan(m: vec4<f32>, c: i32) -> f32 {
  if (c == 1) { return m.r; }
  if (c == 2) { return m.g; }
  if (c == 4) { return m.b; }
  if (c == 8) { return m.a; }
  return 0.5;
}

@fragment
fn fs_displacement(in: PostOut) -> @location(0) vec4<f32> {
  // v0 = stageRect (minX, minY, stageW, stageH)
  // v1 = vpUv (vpMinU, vpMinV, vpSizeU, vpSizeV)
  // v2 = mapRect (mapX, mapY, 1/mapW, 1/mapH)
  // v3 = dispScale (scaleU, scaleV, 0, 0)
  // v4 = dispCfg (compX, compY, mode, 0)
  // v5 = color (straight RGBA 0..1)
  let vpMin = u.v1.xy;
  let vpSize = max(u.v1.zw, vec2<f32>(1e-5));
  let vpMax = vpMin + vpSize;

  let rel = (in.uv - vpMin) / vpSize;
  let sx = u.v0.x + rel.x * u.v0.z;
  let sy = u.v0.y + rel.y * u.v0.w;

  let mapUv = vec2<f32>(
    (sx - u.v2.x) * u.v2.z,
    (sy - u.v2.y) * u.v2.w
  );
  if (mapUv.x < 0.0 || mapUv.x > 1.0 || mapUv.y < 0.0 || mapUv.y > 1.0) {
    return textureSampleLevel(u_src, u_samp, in.uv, 0.0);
  }
  let mapPix = textureSampleLevel(u_aux, u_samp, mapUv, 0.0);
  let dx = (extractChan(mapPix, i32(u.v4.x + 0.5)) - 0.5) * u.v3.x;
  let dy = (extractChan(mapPix, i32(u.v4.y + 0.5)) - 0.5) * u.v3.y;
  let dstUv = in.uv + vec2<f32>(dx, dy);

  let oob = dstUv.x < vpMin.x || dstUv.x > vpMax.x || dstUv.y < vpMin.y || dstUv.y > vpMax.y;
  let mode = i32(u.v4.z + 0.5);
  if (mode == 0) {
    let wrapped = vpMin + fract((dstUv - vpMin) / vpSize) * vpSize;
    return textureSampleLevel(u_src, u_samp, wrapped, 0.0);
  }
  if (mode == 1) {
    return textureSampleLevel(u_src, u_samp, clamp(dstUv, vpMin, vpMax), 0.0);
  }
  if (mode == 2) {
    if (oob) { return textureSampleLevel(u_src, u_samp, in.uv, 0.0); }
    return textureSampleLevel(u_src, u_samp, dstUv, 0.0);
  }
  if (oob) {
    return vec4<f32>(u.v5.rgb * u.v5.a, u.v5.a);
  }
  return textureSampleLevel(u_src, u_samp, dstUv, 0.0);
}

fn getFilterGradRatio(idx: i32) -> f32 {
  let v = u.arr1[idx >> 2];
  switch (idx & 3) {
    case 0: { return v.x; }
    case 1: { return v.y; }
    case 2: { return v.z; }
    default: { return v.w; }
  }
}

fn evalFilterGrad(t: f32) -> vec4<f32> {
  let cnt = i32(u.v2.w + 0.5);
  if (cnt <= 0) { return u.v0; }
  if (cnt == 1) { return u.arr0[0]; }
  if (t <= getFilterGradRatio(0)) { return u.arr0[0]; }
  for (var i = 1; i < 8; i = i + 1) {
    if (i >= cnt) { break; }
    let rCurr = getFilterGradRatio(i);
    if (t <= rCurr) {
      let rPrev = getFilterGradRatio(i - 1);
      let span = max(rCurr - rPrev, 1e-5);
      let f = clamp((t - rPrev) / span, 0.0, 1.0);
      return mix(u.arr0[i - 1], u.arr0[i], f);
    }
  }
  return u.arr0[min(cnt - 1, 7)];
}

@fragment
fn fs_gradient_filter(in: PostOut) -> @location(0) vec4<f32> {
  // v0 = fallbackColor, v1 = (strength, offU, offV, kind), v2 = (inner, knockout, compSrc, stopCount)
  // arr0[0..7] = gradColors, arr1[0..1] = gradRatios
  let src = textureSampleLevel(u_src, u_samp, in.uv, 0.0);
  let strength = u.v1.x;
  let off = vec2<f32>(-u.v1.y, -u.v1.z);
  let kind = i32(u.v1.w + 0.5);
  let inner = u.v2.x > 0.5;
  let knockout = u.v2.y > 0.5;
  let compSrc = u.v2.z > 0.5;

  if (kind == 8) {
    let a1 = sampleAuxAlpha(in.uv + off);
    let a2 = sampleAuxAlpha(in.uv - off);
    let presence = clamp(max(a1, a2) * strength, 0.0, 1.0);
    let diff = clamp((a1 - a2) * strength, -1.0, 1.0);
    let t = clamp(0.5 + 0.5 * diff, 0.0, 1.0);
    let g = evalFilterGrad(t);
    var fa = g.a * presence;
    if (inner) { fa *= src.a; }
    let fx = vec4<f32>(g.rgb * fa, fa);
    if (knockout) {
      if (inner) { return fx; }
      return fx * (1.0 - src.a);
    }
    if (inner) { return fx + src * (1.0 - fx.a); }
    if (compSrc) { return src + fx * (1.0 - src.a); }
    return fx;
  }

  let blurA = sampleAuxAlpha(in.uv + off);
  if (inner) {
    let t = clamp((1.0 - blurA) * strength, 0.0, 1.0);
    let g = evalFilterGrad(t);
    let fa = g.a * src.a;
    let fx = vec4<f32>(g.rgb * fa, fa);
    if (knockout) { return fx; }
    return fx + src * (1.0 - fa);
  }
  let t = clamp(blurA * strength, 0.0, 1.0);
  let g = evalFilterGrad(t);
  let fa = g.a * smoothstep(0.0, 1e-3, blurA);
  let fx = vec4<f32>(g.rgb * fa, fa);
  if (knockout) { return fx * (1.0 - src.a); }
  if (compSrc) { return src + fx * (1.0 - src.a); }
  return fx;
}
`;

const MAX_FILTER_DEPTH = 4;
const FILTER_CACHE_MAX_BYTES = 32 * 1024 * 1024;
const FILTER_CACHE_MAX_ENTRY_BYTES = 4 * 1024 * 1024;
const FILTER_CACHE_TTL_FRAMES = 90;
const SEEN_HASH_RING = 64;
const INITIAL_UNI_CAP = 4 * 1024 * 1024; // 4 MiB dynamic uniform ring (~16k draws/frame)

function alignUp(n, align) {
  return Math.ceil(n / align) * align;
}

function makeBlendState(mode) {
  const m = (mode <= 1 || mode > 14) ? 1 : mode;
  const alphaNormal = { operation: "add", srcFactor: "one", dstFactor: "one-minus-src-alpha" };
  switch (m) {
    case 1: // NORMAL
    case 2: // LAYER
      return { color: { operation: "add", srcFactor: "one", dstFactor: "one-minus-src-alpha" }, alpha: alphaNormal };
    case 3: // MULTIPLY
      return { color: { operation: "add", srcFactor: "dst", dstFactor: "one-minus-src-alpha" }, alpha: alphaNormal };
    case 4: // SCREEN
    case 14: // HARDLIGHT
      return { color: { operation: "add", srcFactor: "one", dstFactor: "one-minus-src" }, alpha: alphaNormal };
    case 5: // LIGHTEN
      return { color: { operation: "max", srcFactor: "one", dstFactor: "one" }, alpha: alphaNormal };
    case 6: // DARKEN
      return { color: { operation: "min", srcFactor: "one", dstFactor: "one" }, alpha: alphaNormal };
    case 7: // DIFFERENCE
      return { color: { operation: "add", srcFactor: "one-minus-dst", dstFactor: "one-minus-src" }, alpha: alphaNormal };
    case 8: // ADD
      return { color: { operation: "add", srcFactor: "one", dstFactor: "one" }, alpha: alphaNormal };
    case 9: // SUBTRACT
      return { color: { operation: "reverse-subtract", srcFactor: "one", dstFactor: "one" }, alpha: alphaNormal };
    case 10: // INVERT
      return { color: { operation: "add", srcFactor: "one-minus-dst", dstFactor: "one-minus-src-alpha" }, alpha: alphaNormal };
    case 11: // ALPHA
      return {
        color: { operation: "add", srcFactor: "zero", dstFactor: "src-alpha" },
        alpha: { operation: "add", srcFactor: "zero", dstFactor: "src-alpha" },
      };
    case 12: // ERASE
      return {
        color: { operation: "add", srcFactor: "zero", dstFactor: "one-minus-src-alpha" },
        alpha: { operation: "add", srcFactor: "zero", dstFactor: "one-minus-src-alpha" },
      };
    case 13: // OVERLAY
      return { color: { operation: "add", srcFactor: "dst", dstFactor: "one" }, alpha: alphaNormal };
    default:
      return { color: { operation: "add", srcFactor: "one", dstFactor: "one-minus-src-alpha" }, alpha: alphaNormal };
  }
}

function mapS3dCompare(cmp) {
  switch (cmp) {
    case 0: return "always";
    case 1: return "equal";
    case 2: return "greater";
    case 3: return "greater-equal";
    case 4: return "less";
    case 5: return "less-equal";
    case 6: return "never";
    case 7: return "not-equal";
    default: return "less";
  }
}

function mapS3dBlendColor(b) {
  switch (b) {
    case 0: return "one";
    case 1: return "zero";
    case 2: return "src-alpha";
    case 3: return "src";
    case 4: return "dst-alpha";
    case 5: return "dst";
    case 6: return "one-minus-src-alpha";
    case 7: return "one-minus-src";
    case 8: return "one-minus-dst-alpha";
    case 9: return "one-minus-dst";
    default: return "one";
  }
}

function mapS3dBlendAlpha(b) {
  switch (b) {
    case 0: return "one";
    case 1: return "zero";
    case 2: case 3: return "src-alpha";
    case 4: case 5: return "dst-alpha";
    case 6: case 7: return "one-minus-src-alpha";
    case 8: case 9: return "one-minus-dst-alpha";
    default: return "one";
  }
}

function mapS3dVertexFormat(fmt) {
  switch (fmt) {
    case 0: return "float32";
    case 1: return "float32x2";
    case 2: return "float32x3";
    case 3: return "float32x4";
    case 4: return "unorm8x4";
    default: return "float32x4";
  }
}

export class WebGPUFlashRenderer {
  static async create(canvas) {
    if (typeof navigator === "undefined" || !navigator.gpu) {
      throw new Error("WebGPU API unavailable in this browser");
    }
    const adapter = await navigator.gpu.requestAdapter({ powerPreference: "high-performance" });
    if (!adapter) {
      throw new Error("No suitable WebGPU adapter found");
    }
    const device = await adapter.requestDevice();
    const ctx = canvas.getContext("webgpu");
    if (!ctx) {
      device.destroy();
      throw new Error("Failed to acquire WebGPU canvas context");
    }
    const canvasFormat = navigator.gpu.getPreferredCanvasFormat();
    ctx.configure({
      device,
      format: canvasFormat,
      alphaMode: "opaque",
    });
    return new WebGPUFlashRenderer(canvas, device, ctx, canvasFormat);
  }

  constructor(canvas, device, ctx, canvasFormat) {
    this.backend = "webgpu";
    this.canvas = canvas;
    this.device = device;
    this.ctx = ctx;
    this.canvasFormat = canvasFormat;
    this.sampleCount = 4;

    this.uniAlign = Math.max(256, device.limits.minUniformBufferOffsetAlignment || 256);
    this.solidStride = alignUp(208, this.uniAlign);
    this.fullStride = alignUp(592, this.uniAlign);
    this.postStride = alignUp(288, this.uniAlign);
    this.s3dVcStride = alignUp(4096, this.uniAlign);
    this.s3dFcStride = alignUp(1024, this.uniAlign);
    this.textDec = new TextDecoder();

    // Dynamic uniform ring buffer
    this.uniCap = INITIAL_UNI_CAP;
    this.uniStaging = new Uint8Array(this.uniCap);
    this.uniF32 = new Float32Array(this.uniStaging.buffer);
    this.uniBuf = device.createBuffer({
      size: this.uniCap,
      usage: GPUBufferUsage.UNIFORM | GPUBufferUsage.COPY_DST,
    });
    this.uniOffset = 0;

    // Shaders
    this.modSolid = device.createShaderModule({ label: "cf_2d_solid", code: SHADER_2D_SOLID });
    this.modCoverFull = device.createShaderModule({ label: "cf_2d_cover_full", code: SHADER_2D_COVER_FULL });
    this.modPost1 = device.createShaderModule({ label: "cf_post_1tex", code: SHADER_POST_1TEX });
    this.modPost2 = device.createShaderModule({ label: "cf_post_2tex", code: SHADER_POST_2TEX });

    // Bind Group Layouts
    this.bglDynUni = device.createBindGroupLayout({
      entries: [{
        binding: 0,
        visibility: GPUShaderStage.VERTEX | GPUShaderStage.FRAGMENT,
        buffer: { type: "uniform", hasDynamicOffset: true },
      }],
    });
    this.bglTex1 = device.createBindGroupLayout({
      entries: [
        { binding: 0, visibility: GPUShaderStage.FRAGMENT, texture: { sampleType: "float" } },
        { binding: 1, visibility: GPUShaderStage.FRAGMENT, sampler: { type: "filtering" } },
      ],
    });
    this.bglTex2 = device.createBindGroupLayout({
      entries: [
        { binding: 0, visibility: GPUShaderStage.FRAGMENT, texture: { sampleType: "float" } },
        { binding: 1, visibility: GPUShaderStage.FRAGMENT, texture: { sampleType: "float" } },
        { binding: 2, visibility: GPUShaderStage.FRAGMENT, sampler: { type: "filtering" } },
      ],
    });

    this.bglS3dConsts = device.createBindGroupLayout({
      entries: [
        { binding: 0, visibility: GPUShaderStage.VERTEX, buffer: { type: "uniform", hasDynamicOffset: true, minBindingSize: 0 } },
        { binding: 1, visibility: GPUShaderStage.FRAGMENT, buffer: { type: "uniform", hasDynamicOffset: true, minBindingSize: 0 } },
      ],
    });

    this.plSolid = device.createPipelineLayout({ bindGroupLayouts: [this.bglDynUni] });
    this.plTex1 = device.createPipelineLayout({ bindGroupLayouts: [this.bglDynUni, this.bglTex1] });
    this.plTex2 = device.createPipelineLayout({ bindGroupLayouts: [this.bglDynUni, this.bglTex2] });
    this.plS3dNoTex = device.createPipelineLayout({ bindGroupLayouts: [this.bglS3dConsts] });

    // Samplers & 1x1 dummy texture
    this.linearClampSampler = device.createSampler({
      magFilter: "linear", minFilter: "linear",
      addressModeU: "clamp-to-edge", addressModeV: "clamp-to-edge",
    });
    this.linearRepeatSampler = device.createSampler({
      magFilter: "linear", minFilter: "linear",
      addressModeU: "repeat", addressModeV: "repeat",
    });
    this.nearestClampSampler = device.createSampler({
      magFilter: "nearest", minFilter: "nearest",
      addressModeU: "clamp-to-edge", addressModeV: "clamp-to-edge",
    });

    this.dummyTex = device.createTexture({
      size: [1, 1, 1],
      format: "rgba8unorm",
      usage: GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_DST,
    });
    device.queue.writeTexture(
      { texture: this.dummyTex },
      new Uint8Array([0, 0, 0, 0]),
      { bytesPerRow: 4 },
      { width: 1, height: 1 }
    );
    this.dummyTexView = this.dummyTex.createView();
    this.dummyTexBG = device.createBindGroup({
      layout: this.bglTex1,
      entries: [
        { binding: 0, resource: this.dummyTexView },
        { binding: 1, resource: this.linearClampSampler },
      ],
    });

    this.rebuildUniBindGroups();

    // Fixed + lazy-cached GPU pipelines
    this.pipelines = new Map();
    this.initCorePipelines();

    // 2D resources & static filter cache (2-hit admission avoids animated filter churn)
    this.shapes = new Map();
    this.textures = new Map();
    this.pendingJpegTids = new Set();
    this.resourceVer = 1;
    this.frameNo = 0;
    this.filterCache = new Map();
    this.filterCacheBytes = 0;
    this.filterSeenRing = new Array(SEEN_HASH_RING).fill(null);
    this.filterSeenCursor = 0;
    this.pendingDestroy = [];
    this.inExecute = false;
    this.deviceLost = false;

    device.lost.then((info) => {
      this.deviceLost = true;
      console.error("[CleverFlash WebGPU] GPU device lost:", info && info.message ? info.message : info);
    }).catch(() => {});
    if (typeof device.addEventListener === "function") {
      device.addEventListener("uncapturederror", (ev) => {
        console.error("[CleverFlash WebGPU] Uncaptured error:", ev && ev.error ? ev.error.message : ev);
      });
    }

    // Stage3D resources & pipeline caches
    this.s3dVbs = new Map();
    this.s3dIbs = new Map();
    this.s3dTextures = new Map();
    this.s3dPrograms = new Map();
    this.s3dPipelines = new Map();
    this.s3dSamplers = new Map();
    this.s3dPendingDestroy = [];
    this.s3dDummyCubeTex = null;
    this.s3dDummyCubeView = null;
    this.s3dDummy3dTex = null;
    this.s3dDummy3dView = null;
    this.s3dDummyVb = device.createBuffer({
      size: 16,
      usage: GPUBufferUsage.VERTEX | GPUBufferUsage.COPY_DST,
    });
    device.queue.writeBuffer(this.s3dDummyVb, 0, new Float32Array([0, 0, 0, 1]));

    // Main MSAA render target & filter pool
    this.fboW = 0;
    this.fboH = 0;
    this.msaaColorTex = null;
    this.msaaColorView = null;
    this.msaaResolveTex = null;
    this.msaaResolveView = null;
    this.msaaResolveBG = null;
    this.msaaDsTex = null;
    this.msaaDsView = null;

    this.filterPoolW = 0;
    this.filterPoolH = 0;
    this.filterMsaa = [];
    this.filterPp = [];
    this.pairBgCache = new Map();

    this.stageRect = { minX: 0, minY: 0, w: 800, h: 500 };
    this.vp = { x: 0, y: 0, w: 800, h: 500 };
    this.cxmScratch = new Float32Array(4);
    this.cxaScratch = new Float32Array(4);
  }

  rebuildUniBindGroups() {
    this.bgSolidUni = this.device.createBindGroup({
      layout: this.bglDynUni,
      entries: [{ binding: 0, resource: { buffer: this.uniBuf, offset: 0, size: 208 } }],
    });
    this.bgFullUni = this.device.createBindGroup({
      layout: this.bglDynUni,
      entries: [{ binding: 0, resource: { buffer: this.uniBuf, offset: 0, size: 592 } }],
    });
    this.bgPostUni = this.device.createBindGroup({
      layout: this.bglDynUni,
      entries: [{ binding: 0, resource: { buffer: this.uniBuf, offset: 0, size: 288 } }],
    });
    this.bgS3dConsts = this.device.createBindGroup({
      layout: this.bglS3dConsts,
      entries: [
        { binding: 0, resource: { buffer: this.uniBuf, offset: 0, size: 4096 } },
        { binding: 1, resource: { buffer: this.uniBuf, offset: 0, size: 1024 } },
      ],
    });
  }

  initCorePipelines() {
    const dev = this.device;
    const msaa = { count: this.sampleCount };
    const noDepth = { depthWriteEnabled: false, depthCompare: "always", format: "depth24plus-stencil8" };

    // 1. Loop-Blinn Stencil Invert (bit 0)
    const stInvert = { compare: "equal", failOp: "keep", depthFailOp: "keep", passOp: "invert" };
    this.pipeStencil = dev.createRenderPipeline({
      layout: this.plSolid,
      vertex: {
        module: this.modSolid,
        entryPoint: "vs_stencil",
        buffers: [{
          arrayStride: 16,
          attributes: [{ shaderLocation: 0, offset: 0, format: "float32x4" }],
        }],
      },
      fragment: {
        module: this.modSolid,
        entryPoint: "fs_stencil",
        targets: [{ format: "rgba8unorm", writeMask: 0 }],
      },
      primitive: { topology: "triangle-list", cullMode: "none" },
      depthStencil: {
        ...noDepth,
        stencilFront: stInvert,
        stencilBack: stInvert,
        stencilReadMask: 0xFE,
        stencilWriteMask: 0x01,
      },
      multisample: msaa,
    });

    // 2. Mask Push (atomic INCR on bit 0 match -> next clip level)
    const stMaskPush = { compare: "equal", failOp: "keep", depthFailOp: "keep", passOp: "increment-clamp" };
    this.pipeMaskPush = dev.createRenderPipeline({
      layout: this.plSolid,
      vertex: { module: this.modSolid, entryPoint: "vs_cover_solid" },
      fragment: {
        module: this.modSolid,
        entryPoint: "fs_noop",
        targets: [{ format: "rgba8unorm", writeMask: 0 }],
      },
      primitive: { topology: "triangle-list", cullMode: "none" },
      depthStencil: {
        ...noDepth,
        stencilFront: stMaskPush,
        stencilBack: stMaskPush,
        stencilReadMask: 0xFF,
        stencilWriteMask: 0xFF,
      },
      multisample: msaa,
    });

    // 3. Clip Pop (fullscreen stencil REPLACE where ref < stencil)
    const stClipPop = { compare: "less", failOp: "keep", depthFailOp: "keep", passOp: "replace" };
    this.pipeClipPop = dev.createRenderPipeline({
      layout: this.plSolid,
      vertex: { module: this.modSolid, entryPoint: "vs_full" },
      fragment: {
        module: this.modSolid,
        entryPoint: "fs_noop",
        targets: [{ format: "rgba8unorm", writeMask: 0 }],
      },
      primitive: { topology: "triangle-list", cullMode: "none" },
      depthStencil: {
        ...noDepth,
        stencilFront: stClipPop,
        stencilBack: stClipPop,
        stencilReadMask: 0xFF,
        stencilWriteMask: 0xFF,
      },
      multisample: msaa,
    });

    // 4. Mid-frame color clear (preserves stencil)
    const stKeepAll = { compare: "always", failOp: "keep", depthFailOp: "keep", passOp: "keep" };
    this.pipeClearColor = dev.createRenderPipeline({
      layout: this.plSolid,
      vertex: { module: this.modSolid, entryPoint: "vs_full" },
      fragment: {
        module: this.modSolid,
        entryPoint: "fs_clear_color",
        targets: [{ format: "rgba8unorm", writeMask: GPUColorWrite.ALL }],
      },
      primitive: { topology: "triangle-list", cullMode: "none" },
      depthStencil: {
        ...noDepth,
        stencilFront: stKeepAll,
        stencilBack: stKeepAll,
        stencilReadMask: 0x00,
        stencilWriteMask: 0x00,
      },
      multisample: msaa,
    });

    // 5. Offscreen non-MSAA filter post-process pipelines
    const mkPost = (layout, mod, fsEntry) => dev.createRenderPipeline({
      layout,
      vertex: { module: mod, entryPoint: "vs_post" },
      fragment: {
        module: mod,
        entryPoint: fsEntry,
        targets: [{ format: "rgba8unorm", writeMask: GPUColorWrite.ALL }],
      },
      primitive: { topology: "triangle-list", cullMode: "none" },
    });

    this.pipeBlur = mkPost(this.plTex1, this.modPost1, "fs_blur");
    this.pipeColorMatrix = mkPost(this.plTex1, this.modPost1, "fs_color_matrix");
    this.pipeConvolution = mkPost(this.plTex1, this.modPost1, "fs_convolution");
    this.pipeGlowShadow = mkPost(this.plTex2, this.modPost2, "fs_glow_shadow");
    this.pipeDisplacement = mkPost(this.plTex2, this.modPost2, "fs_displacement");
    this.pipeGradientFilter = mkPost(this.plTex2, this.modPost2, "fs_gradient_filter");

    // 6. Final present blit (msaaResolveTex rgba8unorm -> canvasFormat swapchain)
    this.pipePresent = dev.createRenderPipeline({
      layout: this.plTex1,
      vertex: { module: this.modPost1, entryPoint: "vs_post" },
      fragment: {
        module: this.modPost1,
        entryPoint: "fs_present",
        targets: [{ format: this.canvasFormat, writeMask: GPUColorWrite.ALL }],
      },
      primitive: { topology: "triangle-list", cullMode: "none" },
    });
  }

  getDrawPipeline(kind, blendMode, clipped = false) {
    const bm = (blendMode <= 1 || blendMode > 14) ? 1 : blendMode;
    const key = `${kind}_${bm}_${clipped ? 1 : 0}`;
    let pipe = this.pipelines.get(key);
    if (pipe) return pipe;

    const dev = this.device;
    const msaa = { count: this.sampleCount };
    const noDepth = { depthWriteEnabled: false, depthCompare: "always", format: "depth24plus-stencil8" };
    const blend = makeBlendState(bm);

    if (kind === "solidCover") {
      const st = { compare: "equal", failOp: "keep", depthFailOp: "keep", passOp: "zero" };
      pipe = dev.createRenderPipeline({
        layout: this.plSolid,
        vertex: { module: this.modSolid, entryPoint: "vs_cover_solid" },
        fragment: {
          module: this.modSolid,
          entryPoint: "fs_solid",
          targets: [{ format: "rgba8unorm", blend, writeMask: GPUColorWrite.ALL }],
        },
        primitive: { topology: "triangle-list", cullMode: "none" },
        depthStencil: { ...noDepth, stencilFront: st, stencilBack: st, stencilReadMask: 0xFF, stencilWriteMask: 0x01 },
        multisample: msaa,
      });
    } else if (kind === "fullCover") {
      const st = { compare: "equal", failOp: "keep", depthFailOp: "keep", passOp: "zero" };
      pipe = dev.createRenderPipeline({
        layout: this.plTex1,
        vertex: { module: this.modCoverFull, entryPoint: "vs_cover_full" },
        fragment: {
          module: this.modCoverFull,
          entryPoint: "fs_cover_full",
          targets: [{ format: "rgba8unorm", blend, writeMask: GPUColorWrite.ALL }],
        },
        primitive: { topology: "triangle-list", cullMode: "none" },
        depthStencil: { ...noDepth, stencilFront: st, stencilBack: st, stencilReadMask: 0xFF, stencilWriteMask: 0x01 },
        multisample: msaa,
      });
    } else if (kind === "stroke") {
      const st = { compare: "equal", failOp: "keep", depthFailOp: "keep", passOp: "keep" };
      pipe = dev.createRenderPipeline({
        layout: this.plSolid,
        vertex: {
          module: this.modSolid,
          entryPoint: "vs_stroke",
          buffers: [{
            arrayStride: 8,
            attributes: [{ shaderLocation: 0, offset: 0, format: "float32x2" }],
          }],
        },
        fragment: {
          module: this.modSolid,
          entryPoint: "fs_solid",
          targets: [{ format: "rgba8unorm", blend, writeMask: GPUColorWrite.ALL }],
        },
        primitive: { topology: "triangle-list", cullMode: "none" },
        depthStencil: { ...noDepth, stencilFront: st, stencilBack: st, stencilReadMask: 0xFE, stencilWriteMask: 0x00 },
        multisample: msaa,
      });
    } else if (kind === "composite" || kind === "compositeQuad") {
      const st = clipped
        ? { compare: "equal", failOp: "keep", depthFailOp: "keep", passOp: "keep" }
        : { compare: "always", failOp: "keep", depthFailOp: "keep", passOp: "keep" };
      pipe = dev.createRenderPipeline({
        layout: this.plTex1,
        vertex: { module: this.modPost1, entryPoint: kind === "compositeQuad" ? "vs_quad" : "vs_post" },
        fragment: {
          module: this.modPost1,
          entryPoint: "fs_composite",
          targets: [{ format: "rgba8unorm", blend, writeMask: GPUColorWrite.ALL }],
        },
        primitive: { topology: "triangle-list", cullMode: "none" },
        depthStencil: {
          ...noDepth,
          stencilFront: st,
          stencilBack: st,
          stencilReadMask: clipped ? 0xFE : 0x00,
          stencilWriteMask: 0x00,
        },
        multisample: msaa,
      });
    }

    if (pipe) this.pipelines.set(key, pipe);
    return pipe;
  }

  allocUni(byteSize, onFlush) {
    if (this.uniOffset + byteSize > this.uniCap) {
      if (onFlush) onFlush();
      this.uniOffset = 0;
    }
    const off = this.uniOffset;
    this.uniOffset += byteSize;
    return off;
  }

  clearFilterCache() {
    for (const entry of this.filterCache.values()) {
      if (entry.tex) entry.tex.destroy();
    }
    this.filterCache.clear();
    this.filterCacheBytes = 0;
  }

  destroyFilterPool() {
    this.clearFilterCache();
    this.pairBgCache.clear();
    for (const s of this.filterMsaa) {
      if (!s) continue;
      if (s.colorTex) s.colorTex.destroy();
      if (s.dsTex) s.dsTex.destroy();
    }
    this.filterMsaa = [];
    for (const pp of this.filterPp) {
      if (pp.tex) pp.tex.destroy();
    }
    this.filterPp = [];
    this.filterPoolW = 0;
    this.filterPoolH = 0;
  }

  ensureFbo(w, h) {
    if (this.fboW === w && this.fboH === h && this.msaaColorTex) return;
    if (this.msaaColorTex) this.msaaColorTex.destroy();
    if (this.msaaResolveTex) this.msaaResolveTex.destroy();
    if (this.msaaDsTex) this.msaaDsTex.destroy();
    this.destroyFilterPool();

    const dev = this.device;
    this.msaaColorTex = dev.createTexture({
      size: [w, h, 1],
      sampleCount: this.sampleCount,
      format: "rgba8unorm",
      usage: GPUTextureUsage.RENDER_ATTACHMENT,
    });
    this.msaaColorView = this.msaaColorTex.createView();

    this.msaaResolveTex = dev.createTexture({
      size: [w, h, 1],
      sampleCount: 1,
      format: "rgba8unorm",
      usage: GPUTextureUsage.RENDER_ATTACHMENT | GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_SRC,
    });
    this.msaaResolveView = this.msaaResolveTex.createView();
    this.msaaResolveBG = dev.createBindGroup({
      layout: this.bglTex1,
      entries: [
        { binding: 0, resource: this.msaaResolveView },
        { binding: 1, resource: this.nearestClampSampler },
      ],
    });

    this.msaaDsTex = dev.createTexture({
      size: [w, h, 1],
      sampleCount: this.sampleCount,
      format: "depth24plus-stencil8",
      usage: GPUTextureUsage.RENDER_ATTACHMENT,
    });
    this.msaaDsView = this.msaaDsTex.createView();

    this.fboW = w;
    this.fboH = h;
  }

  ensureFilterPool(w, h, slot = 0) {
    if (slot < 0 || slot >= MAX_FILTER_DEPTH) return false;
    if (this.filterPoolW !== w || this.filterPoolH !== h) {
      this.destroyFilterPool();
    }
    const dev = this.device;

    if (this.filterPp.length !== 3) {
      this.filterMsaa = new Array(MAX_FILTER_DEPTH).fill(null);
      for (let i = 0; i < 3; i++) {
        const tex = dev.createTexture({
          size: [w, h, 1],
          sampleCount: 1,
          format: "rgba8unorm",
          usage: GPUTextureUsage.RENDER_ATTACHMENT | GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_SRC,
        });
        const view = tex.createView();
        const bg = dev.createBindGroup({
          layout: this.bglTex1,
          entries: [
            { binding: 0, resource: view },
            { binding: 1, resource: this.linearClampSampler },
          ],
        });
        this.filterPp.push({ tex, view, bg });
      }
      this.filterPoolW = w;
      this.filterPoolH = h;
    }

    if (!this.filterMsaa[slot]) {
      const colorTex = dev.createTexture({
        size: [w, h, 1],
        sampleCount: this.sampleCount,
        format: "rgba8unorm",
        usage: GPUTextureUsage.RENDER_ATTACHMENT,
      });
      const dsTex = dev.createTexture({
        size: [w, h, 1],
        sampleCount: this.sampleCount,
        format: "depth24plus-stencil8",
        usage: GPUTextureUsage.RENDER_ATTACHMENT,
      });
      this.filterMsaa[slot] = {
        colorTex,
        colorView: colorTex.createView(),
        dsTex,
        dsView: dsTex.createView(),
      };
    }
    return true;
  }

  getPairBG(srcIdx, auxView, cacheTag) {
    let bg = this.pairBgCache.get(cacheTag);
    if (bg) return bg;
    bg = this.device.createBindGroup({
      layout: this.bglTex2,
      entries: [
        { binding: 0, resource: this.filterPp[srcIdx].view },
        { binding: 1, resource: auxView },
        { binding: 2, resource: this.linearClampSampler },
      ],
    });
    if (cacheTag.startsWith("pp_")) {
      this.pairBgCache.set(cacheTag, bg);
    }
    return bg;
  }

  clearResources() {
    for (const sh of this.shapes.values()) {
      if (sh.vb) sh.vb.destroy();
    }
    this.shapes.clear();
    for (const t of this.textures.values()) {
      if (t.tex) t.tex.destroy();
    }
    this.textures.clear();
    this.pendingJpegTids.clear();
    this.clearFilterCache();
    this.filterSeenRing.fill(null);
    this.pairBgCache.clear();
    this.clearStage3dResources();
    for (const res of this.pendingDestroy) {
      if (res && res.destroy) res.destroy();
    }
    this.pendingDestroy.length = 0;
  }

  clearStage3dResources() {
    for (const vb of this.s3dVbs.values()) { if (vb.buf) vb.buf.destroy(); }
    this.s3dVbs.clear();
    for (const ib of this.s3dIbs.values()) { if (ib.buf) ib.buf.destroy(); }
    this.s3dIbs.clear();
    for (const tx of this.s3dTextures.values()) { if (tx.tex) tx.tex.destroy(); }
    this.s3dTextures.clear();
    this.s3dPrograms.clear();
    this.s3dPipelines.clear();
    for (const res of this.s3dPendingDestroy) { if (res && res.destroy) res.destroy(); }
    this.s3dPendingDestroy.length = 0;
  }

  getS3dSampler(wrap, filter, mipmap) {
    const key = (wrap & 3) | ((filter & 7) << 2) | ((mipmap & 3) << 5);
    let s = this.s3dSamplers.get(key);
    if (s) return s;
    const addrU = (wrap === 1 || wrap === 3) ? "repeat" : "clamp-to-edge";
    const addrV = (wrap === 1 || wrap === 2) ? "repeat" : "clamp-to-edge";
    const flt = (filter === 0) ? "nearest" : "linear";
    const mip = (mipmap === 2) ? "linear" : "nearest";
    s = this.device.createSampler({
      magFilter: flt,
      minFilter: flt,
      mipmapFilter: mip,
      addressModeU: addrU,
      addressModeV: addrV,
      addressModeW: addrU,
    });
    this.s3dSamplers.set(key, s);
    return s;
  }

  getS3dDummyView(dim) {
    const dev = this.device;
    if (dim === 1) {
      if (!this.s3dDummyCubeTex) {
        this.s3dDummyCubeTex = dev.createTexture({
          size: [1, 1, 6],
          format: "rgba8unorm",
          usage: GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_DST,
        });
        this.s3dDummyCubeView = this.s3dDummyCubeTex.createView({ dimension: "cube" });
      }
      return this.s3dDummyCubeView;
    }
    if (dim === 2) {
      if (!this.s3dDummy3dTex) {
        this.s3dDummy3dTex = dev.createTexture({
          size: [1, 1, 1],
          dimension: "3d",
          format: "rgba8unorm",
          usage: GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_DST,
        });
        this.s3dDummy3dView = this.s3dDummy3dTex.createView({ dimension: "3d" });
      }
      return this.s3dDummy3dView;
    }
    return this.dummyTexView;
  }

  destroy() {
    this.clearResources();
    this.destroyFilterPool();
    if (this.msaaColorTex) this.msaaColorTex.destroy();
    if (this.msaaResolveTex) this.msaaResolveTex.destroy();
    if (this.msaaDsTex) this.msaaDsTex.destroy();
    if (this.dummyTex) this.dummyTex.destroy();
    if (this.s3dDummyVb) this.s3dDummyVb.destroy();
    if (this.s3dDummyCubeTex) this.s3dDummyCubeTex.destroy();
    if (this.s3dDummy3dTex) this.s3dDummy3dTex.destroy();
    if (this.uniBuf) this.uniBuf.destroy();
    this.device.destroy();
  }

  uploadRgbaTex(texId, w, h, rgba) {
    const dev = this.device;
    const prev = this.textures.get(texId);
    if (prev && prev.tex) {
      if (this.inExecute) this.pendingDestroy.push(prev.tex);
      else prev.tex.destroy();
    }

    const tex = dev.createTexture({
      size: [w, h, 1],
      format: "rgba8unorm",
      usage: GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_DST,
    });
    dev.queue.writeTexture(
      { texture: tex },
      rgba,
      { bytesPerRow: w * 4, rowsPerImage: h },
      { width: w, height: h }
    );
    const view = tex.createView();
    const bgRepeat = dev.createBindGroup({
      layout: this.bglTex1,
      entries: [
        { binding: 0, resource: view },
        { binding: 1, resource: this.linearRepeatSampler },
      ],
    });
    const bgClamp = dev.createBindGroup({
      layout: this.bglTex1,
      entries: [
        { binding: 0, resource: view },
        { binding: 1, resource: this.linearClampSampler },
      ],
    });
    this.textures.set(texId, { tex, view, bgRepeat, bgClamp, w, h, ver: ++this.resourceVer });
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
            const pMinY = vpY + (loY - minY) * sc;
            const pMaxY = vpY + (hiY - minY) * sc;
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
            p += 21;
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
            const px = bx > 0.25 ? Math.ceil(Math.max(bx * sc, 3.0)) * np : 0;
            const py = by > 0.25 ? Math.ceil(Math.max(by * sc, 3.0)) * np : 0;
            const dp = Math.ceil(Math.abs(dist * sc));
            outerPadX += px + dp + 4; outerPadY += py + dp + 4;
          } else {
            const np = Math.max(1, Math.min(3, passes | 0));
            const px = bx > 0.25 ? Math.ceil(Math.max(bx * sc, 3.0)) * np : 0;
            const py = by > 0.25 ? Math.ceil(Math.max(by * sc, 3.0)) * np : 0;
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

    const offscreen = !outerFullScreen && !hasStage3d && !hasUploadOrEvict && !hasMaskPush && !hasClipPop && (
      drawCount === 0 ||
      (gMinX <= gMaxX && gMinY <= gMaxY &&
       (gMaxX + outerPadX <= 0 || gMinX - outerPadX >= cw || gMaxY + outerPadY <= 0 || gMinY - outerPadY >= ch))
    );

    const cmAlphaUnchanged = outerSingleCm !== null &&
      Math.abs(outerSingleCm[15]) <= 1e-4 && Math.abs(outerSingleCm[16]) <= 1e-4 &&
      Math.abs(outerSingleCm[17]) <= 1e-4 && Math.abs(outerSingleCm[18] - 1.0) <= 1e-4 &&
      Math.abs(outerSingleCm[19]) <= 1e-4;
    const canDirectCm = !offscreen && outerFilterCount === 1 && outerSingleCm !== null &&
      Math.abs(outerSingleCm[19]) <= 1e-4 && (firstDrawAlphaSafe || cmAlphaUnchanged) &&
      drawCount === 1 && !hasNestedFilter && !hasUploadOrEvict && !hasStage3d && !hasMaskPush && !hasClipPop &&
      (blendOps === 0 || (blendOps === 1 && !hasBlendAfterDraw && !inFilterStack));

    let cacheKey = null;
    if (!offscreen && !canDirectCm && !hasUploadOrEvict && !hasStage3d && !hasMissingRes && drawCount > 0) {
      mixU32(cw); mixU32(ch); mixU32(vpX); mixU32(vpY); mixU32(vpW); mixU32(vpH);
      mixU32(activeBlend);
      mixU32((minX * 16) | 0); mixU32((minY * 16) | 0); mixU32((sc * 1024) | 0);
      let q = startPos;
      const end4 = endAfterFilterEnd - 3;
      while (q < end4) { mixU32(dv.getUint32(q, true)); q += 4; }
      while (q < endAfterFilterEnd) { mixU32(cmdBytes[q++]); }
      cacheKey = `${h1.toString(36)}_${h2.toString(36)}_${endAfterFilterEnd - startPos}`;
    }

    return { endFilterStart, endAfterFilterEnd, offscreen, canDirectCm, outerSingleCm, cacheKey, lastBlend };
  }

  storeFilterCacheEntry(enc, cacheKey, ppIdx, rect, compMode, parentClipLvl) {
    if (!cacheKey || !rect || rect.w <= 0 || rect.h <= 0) return;
    if (!this.filterSeenRing.includes(cacheKey)) {
      this.filterSeenRing[this.filterSeenCursor++ & (SEEN_HASH_RING - 1)] = cacheKey;
      return;
    }
    const byteSize = rect.w * rect.h * 4;
    if (byteSize > FILTER_CACHE_MAX_ENTRY_BYTES) return;
    const prev = this.filterCache.get(cacheKey);
    if (prev) {
      if (prev.tex) this.pendingDestroy.push(prev.tex);
      this.filterCacheBytes -= prev.bytes;
      this.filterCache.delete(cacheKey);
    }
    while (this.filterCacheBytes + byteSize > FILTER_CACHE_MAX_BYTES && this.filterCache.size > 0) {
      const oldestKey = this.filterCache.keys().next().value;
      const old = this.filterCache.get(oldestKey);
      if (old && old.tex) this.pendingDestroy.push(old.tex);
      if (old) this.filterCacheBytes -= old.bytes;
      this.filterCache.delete(oldestKey);
    }
    const dev = this.device;
    const tex = dev.createTexture({
      size: [rect.w, rect.h, 1],
      format: "rgba8unorm",
      usage: GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_DST,
    });
    enc.copyTextureToTexture(
      { texture: this.filterPp[ppIdx].tex, origin: { x: rect.x, y: rect.y, z: 0 } },
      { texture: tex, origin: { x: 0, y: 0, z: 0 } },
      { width: rect.w, height: rect.h, depthOrArrayLayers: 1 }
    );
    const bg = dev.createBindGroup({
      layout: this.bglTex1,
      entries: [
        { binding: 0, resource: tex.createView() },
        { binding: 1, resource: this.nearestClampSampler },
      ],
    });
    this.filterCache.set(cacheKey, {
      tex,
      bg,
      rect: { x: rect.x, y: rect.y, w: rect.w, h: rect.h },
      compMode,
      parentClipLvl,
      bytes: byteSize,
      lastFrame: this.frameNo,
    });
    this.filterCacheBytes += byteSize;
  }

  writeSolidUni(off, ma, mb, mc, md, mtx, mty, minX, minY, invW, invH, b0, b1, b2, b3, cxm, cxa, solid, cmMat, blendMode) {
    const f = this.uniF32;
    const i = off >>> 2;
    f[i + 0] = ma;  f[i + 1] = mc;  f[i + 2] = mtx; f[i + 3] = 0;
    f[i + 4] = mb;  f[i + 5] = md;  f[i + 6] = mty; f[i + 7] = 0;
    f[i + 8] = minX; f[i + 9] = minY; f[i + 10] = invW; f[i + 11] = invH;
    f[i + 12] = b0; f[i + 13] = b1; f[i + 14] = b2; f[i + 15] = b3;
    f[i + 16] = cxm[0]; f[i + 17] = cxm[1]; f[i + 18] = cxm[2]; f[i + 19] = cxm[3];
    f[i + 20] = cxa[0]; f[i + 21] = cxa[1]; f[i + 22] = cxa[2]; f[i + 23] = cxa[3];
    f[i + 24] = solid[0]; f[i + 25] = solid[1]; f[i + 26] = solid[2]; f[i + 27] = solid[3];
    f[i + 28] = cmMat ? 1 : 0; f[i + 29] = blendMode; f[i + 30] = 0; f[i + 31] = 0;
    if (cmMat) {
      f[i + 32] = cmMat[0];  f[i + 33] = cmMat[1];  f[i + 34] = cmMat[2];  f[i + 35] = cmMat[3];
      f[i + 36] = cmMat[5];  f[i + 37] = cmMat[6];  f[i + 38] = cmMat[7];  f[i + 39] = cmMat[8];
      f[i + 40] = cmMat[10]; f[i + 41] = cmMat[11]; f[i + 42] = cmMat[12]; f[i + 43] = cmMat[13];
      f[i + 44] = cmMat[15]; f[i + 45] = cmMat[16]; f[i + 46] = cmMat[17]; f[i + 47] = cmMat[18];
      f[i + 48] = cmMat[4] / 255; f[i + 49] = cmMat[9] / 255; f[i + 50] = cmMat[14] / 255; f[i + 51] = cmMat[19] / 255;
    }
  }

  writeFullCoverUni(off, ma, mb, mc, md, mtx, mty, minX, minY, invW, invH, fb, cxm, cxa, cmMat, blendMode, gt) {
    this.writeSolidUni(
      off, ma, mb, mc, md, mtx, mty, minX, minY, invW, invH,
      fb.bbox[0], fb.bbox[1], fb.bbox[2], fb.bbox[3],
      cxm, cxa, fb.solid, cmMat, blendMode
    );
    const f = this.uniF32;
    const i = off >>> 2;
    f[i + 52] = fb.invMat[0]; f[i + 53] = fb.invMat[2]; f[i + 54] = fb.invMat[4]; f[i + 55] = 0;
    f[i + 56] = fb.invMat[1]; f[i + 57] = fb.invMat[3]; f[i + 58] = fb.invMat[5]; f[i + 59] = 0;
    f[i + 60] = fb.fillKind; f[i + 61] = fb.spreadMode; f[i + 62] = fb.focal; f[i + 63] = fb.stopCnt;
    if (fb.fillKind === 4 && gt) {
      f[i + 64] = 1 / gt.w; f[i + 65] = 1 / gt.h; f[i + 66] = fb.bmpClip; f[i + 67] = 1;
    } else {
      f[i + 64] = 1; f[i + 65] = 1; f[i + 66] = fb.bmpClip; f[i + 67] = 0;
    }
    if (fb.gColors && fb.gRatios) {
      f.set(fb.gColors, i + 68);
      f.set(fb.gRatios, i + 132);
    }
  }

  execute(cmdBytes) {
    if (this.deviceLost || cmdBytes.byteLength < 24) return;
    this.inExecute = true;
    try {
      this._executeInner(cmdBytes);
    } finally {
      this.inExecute = false;
    }
  }

  _executeInner(cmdBytes) {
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

    const cw = Math.max(1, this.canvas.width), ch = Math.max(1, this.canvas.height);
    this.ensureFbo(cw, ch);
    this.frameNo++;

    const sx = cw / stageW, sy = ch / stageH;
    const sc = Math.min(sx, sy);
    const vpW = Math.max(1, Math.round(stageW * sc)), vpH = Math.max(1, Math.round(stageH * sc));
    const vpX = Math.floor((cw - vpW) * 0.5), vpY = Math.floor((ch - vpH) * 0.5);
    this.vp = { x: vpX, y: vpY, w: vpW, h: vpH };
    const invW = 1.0 / stageW, invH = 1.0 / stageH;

    const dev = this.device;
    this.uniOffset = 0;
    let enc = dev.createCommandEncoder();
    let pass = null;
    let mainInitialized = false;
    let mainClearColor = { r: 0.04, g: 0.05, b: 0.09, a: 1.0 };
    let curTargetKind = "main"; // "main" or filter slot index 0..3
    let curPassViewportFull = false;

    const filterStack = [];
    let filterOverflow = 0;
    let activeBlend = 0;
    let directCmMat = null;
    let directCmEnd = -1;

    const endActivePass = () => {
      if (pass) {
        pass.end();
        pass = null;
      }
    };

    const flushMidFrame = () => {
      endActivePass();
      if (this.uniOffset > 0) {
        dev.queue.writeBuffer(this.uniBuf, 0, this.uniStaging, 0, this.uniOffset);
        this.uniOffset = 0;
      }
      dev.queue.submit([enc.finish()]);
      enc = dev.createCommandEncoder();
    };

    const ensureActivePass = (fullViewport = false) => {
      if (pass) {
        if (curPassViewportFull !== fullViewport) {
          if (fullViewport) pass.setViewport(0, 0, cw, ch, 0, 1);
          else pass.setViewport(vpX, vpY, vpW, vpH, 0, 1);
          curPassViewportFull = fullViewport;
        }
        return pass;
      }
      if (curTargetKind === "main") {
        const first = !mainInitialized;
        mainInitialized = true;
        pass = enc.beginRenderPass({
          colorAttachments: [{
            view: this.msaaColorView,
            clearValue: mainClearColor,
            loadOp: first ? "clear" : "load",
            storeOp: "store",
          }],
          depthStencilAttachment: {
            view: this.msaaDsView,
            depthClearValue: 1.0,
            depthLoadOp: first ? "clear" : "load",
            depthStoreOp: "store",
            stencilClearValue: 0,
            stencilLoadOp: first ? "clear" : "load",
            stencilStoreOp: "store",
          },
        });
      } else {
        const frame = filterStack[filterStack.length - 1];
        const slotObj = this.filterMsaa[frame.slot];
        const first = !frame.passInited;
        frame.passInited = true;
        pass = enc.beginRenderPass({
          colorAttachments: [{
            view: slotObj.colorView,
            clearValue: { r: 0, g: 0, b: 0, a: 0 },
            loadOp: first ? "clear" : "load",
            storeOp: "store",
          }],
          depthStencilAttachment: {
            view: slotObj.dsView,
            depthClearValue: 1.0,
            depthLoadOp: first ? "clear" : "load",
            depthStoreOp: "store",
            stencilClearValue: frame.initStencilVal,
            stencilLoadOp: first ? "clear" : "load",
            stencilStoreOp: "store",
          },
        });
      }
      if (fullViewport) pass.setViewport(0, 0, cw, ch, 0, 1);
      else pass.setViewport(vpX, vpY, vpW, vpH, 0, 1);
      pass.setScissorRect(0, 0, cw, ch);
      curPassViewportFull = fullViewport;
      return pass;
    };

    const drawCachedFilter = (entry) => {
      const r = entry.rect;
      entry.lastFrame = this.frameNo;
      const off = this.allocUni(this.postStride, flushMidFrame);
      const f = this.uniF32;
      const i = off >>> 2;
      f[i + 0] = entry.compMode; f[i + 1] = 0; f[i + 2] = 0; f[i + 3] = 0;
      f[i + 4] = (r.x / cw) * 2.0 - 1.0;
      f[i + 5] = 1.0 - (r.y / ch) * 2.0;
      f[i + 6] = ((r.x + r.w) / cw) * 2.0 - 1.0;
      f[i + 7] = 1.0 - ((r.y + r.h) / ch) * 2.0;
      const rp = ensureActivePass(true);
      rp.setScissorRect(0, 0, cw, ch);
      const pipe = this.getDrawPipeline("compositeQuad", entry.compMode, entry.parentClipLvl > 0);
      rp.setPipeline(pipe);
      if (entry.parentClipLvl > 0) rp.setStencilReference(entry.parentClipLvl << 1);
      rp.setBindGroup(0, this.bgPostUni, [off]);
      rp.setBindGroup(1, entry.bg);
      rp.draw(6, 1, 0, 0);
    };

    const runPostPass = (dstPpIdx, pipe, uniOff, texBG, scRect) => {
      const rp = enc.beginRenderPass({
        colorAttachments: [{
          view: this.filterPp[dstPpIdx].view,
          clearValue: { r: 0, g: 0, b: 0, a: 0 },
          loadOp: scRect ? "load" : "clear",
          storeOp: "store",
        }],
      });
      rp.setViewport(0, 0, cw, ch, 0, 1);
      if (scRect) rp.setScissorRect(scRect.x, scRect.y, scRect.w, scRect.h);
      else rp.setScissorRect(0, 0, cw, ch);
      rp.setPipeline(pipe);
      rp.setBindGroup(0, this.bgPostUni, [uniOff]);
      rp.setBindGroup(1, texBG);
      rp.draw(3, 1, 0, 0);
      rp.end();
    };

    const runSeparableBlur = (srcIdx, tmpIdx, dstIdx, blurX, blurY, passes, scRect) => {
      const stepX = blurX > 0.25 ? Math.max((blurX * sc) / 6.0, 0.5) / cw : 0.0;
      const stepY = blurY > 0.25 ? Math.max((blurY * sc) / 6.0, 0.5) / ch : 0.0;
      const nPasses = Math.max(1, Math.min(3, passes | 0));
      let inIdx = srcIdx;
      for (let p = 0; p < nPasses; p++) {
        const offH = this.allocUni(this.postStride, flushMidFrame);
        const fh = this.uniF32;
        const ih = offH >>> 2;
        fh[ih + 0] = stepX; fh[ih + 1] = 0; fh[ih + 2] = 0; fh[ih + 3] = 0;
        runPostPass(tmpIdx, this.pipeBlur, offH, this.filterPp[inIdx].bg, scRect);

        const offV = this.allocUni(this.postStride, flushMidFrame);
        const fv = this.uniF32;
        const iv = offV >>> 2;
        fv[iv + 0] = 0; fv[iv + 1] = stepY; fv[iv + 2] = 0; fv[iv + 3] = 0;
        runPostPass(dstIdx, this.pipeBlur, offV, this.filterPp[tmpIdx].bg, scRect);
        inIdx = dstIdx;
      }
    };

    const applyFilterChainAndComposite = (frame, filters) => {
      endActivePass();
      if (!frame.drawnYet || frame.minX > frame.maxX || frame.minY > frame.maxY) {
        curTargetKind = frame.prevTargetKind;
        return null;
      }

      let fullScreen = false;
      let padX = 2, padY = 2, haloX = 2, haloY = 2;
      for (const flt of filters) {
        if (flt.kind === 6) { fullScreen = true; break; }
        if (flt.kind === 4 && flt.matrix && Math.abs(flt.matrix[19]) > 0.5) { fullScreen = true; break; }
        if (flt.kind === 5) {
          const cp = Math.ceil(3 * Math.max(1.0, sc));
          padX += cp; padY += cp; haloX += cp; haloY += cp;
        } else if (flt.kind === 0 || flt.kind === 1 || flt.kind === 2 || flt.kind === 3 || flt.kind === 7 || flt.kind === 8) {
          const np = Math.max(1, Math.min(3, flt.passes | 0));
          const bx = flt.blurX > 0.25 ? Math.ceil(Math.max(flt.blurX * sc, 3.0)) * np : 0;
          const by = flt.blurY > 0.25 ? Math.ceil(Math.max(flt.blurY * sc, 3.0)) * np : 0;
          const dist = (flt.kind === 1) ? 0 : Math.ceil(Math.abs(flt.distance * sc));
          padX += bx + dist + 2; padY += by + dist + 2;
          haloX += bx + dist + 4; haloY += by + dist + 4;
        }
      }

      let compRect = null;
      let workRect = null;
      if (!fullScreen) {
        const cx0 = Math.max(0, Math.floor(frame.minX) - padX);
        const cy0 = Math.max(0, Math.floor(frame.minY) - padY);
        const cx1 = Math.min(cw, Math.ceil(frame.maxX) + padX);
        const cy1 = Math.min(ch, Math.ceil(frame.maxY) + padY);
        if (cx1 <= cx0 || cy1 <= cy0) {
          curTargetKind = frame.prevTargetKind;
          return null;
        }
        compRect = { x: cx0, y: cy0, w: cx1 - cx0, h: cy1 - cy0 };
        const wx0 = Math.max(0, cx0 - haloX);
        const wy0 = Math.max(0, cy0 - haloY);
        const wx1 = Math.min(cw, cx1 + haloX);
        const wy1 = Math.min(ch, cy1 + haloY);
        workRect = { x: wx0, y: wy0, w: wx1 - wx0, h: wy1 - wy0 };
      }

      // 1. Hardware MSAA resolve from filterMsaa[slot] -> filterPp[0]
      const slotObj = this.filterMsaa[frame.slot];
      const resPass = enc.beginRenderPass({
        colorAttachments: [{
          view: slotObj.colorView,
          resolveTarget: this.filterPp[0].view,
          loadOp: "load",
          storeOp: "discard",
        }],
      });
      resPass.end();

      // Clear pp[1] and pp[2] cleanly only if needed? No — workRect covers blur taps,
      // and clearing pp[1]/pp[2] inside pass loadOp when !workRect or halo is clean:
      // Ensure clean transparent halo around workRect in pp[1]/pp[2] via clear on first use.
      if (workRect) {
        for (const idx of [1, 2]) {
          const cp = enc.beginRenderPass({
            colorAttachments: [{
              view: this.filterPp[idx].view,
              clearValue: { r: 0, g: 0, b: 0, a: 0 },
              loadOp: "clear",
              storeOp: "store",
            }],
          });
          cp.end();
        }
      }

      let cur = 0;
      const otherTwo = (c) => (c === 0 ? [1, 2] : (c === 1 ? [0, 2] : [0, 1]));

      // 2. Execute each filter in sequence
      for (const flt of filters) {
        const [tmpA, tmpB] = otherTwo(cur);
        if (flt.kind === 1) {
          runSeparableBlur(cur, tmpA, cur, flt.blurX, flt.blurY, flt.passes, workRect);
        } else if (flt.kind === 0 || flt.kind === 2 || flt.kind === 3) {
          runSeparableBlur(cur, tmpA, tmpB, flt.blurX, flt.blurY, flt.passes, workRect);
          const distPx = flt.distance * sc;
          const offU = (Math.cos(flt.angleRad) * distPx) / cw;
          const offV = (Math.sin(flt.angleRad) * distPx) / ch;
          const off = this.allocUni(this.postStride, flushMidFrame);
          const f = this.uniF32;
          const i = off >>> 2;
          f[i + 0] = flt.r / 255; f[i + 1] = flt.g / 255; f[i + 2] = flt.b / 255; f[i + 3] = flt.a / 255;
          f[i + 4] = flt.strength; f[i + 5] = offU; f[i + 6] = offV; f[i + 7] = flt.kind;
          f[i + 8] = (flt.flags & 1) ? 1 : 0; f[i + 9] = (flt.flags & 2) ? 1 : 0; f[i + 10] = (flt.flags & 4) ? 1 : 0; f[i + 11] = 0;
          const pairBG = this.getPairBG(cur, this.filterPp[tmpB].view, `pp_${cur}_${tmpB}`);
          runPostPass(tmpA, this.pipeGlowShadow, off, pairBG, workRect);
          cur = tmpA;
        } else if (flt.kind === 4 && flt.matrix && flt.matrix.length === 20) {
          const m = flt.matrix;
          const off = this.allocUni(this.postStride, flushMidFrame);
          const f = this.uniF32;
          const i = off >>> 2;
          f[i + 0] = m[0];  f[i + 1] = m[1];  f[i + 2] = m[2];  f[i + 3] = m[3];
          f[i + 4] = m[5];  f[i + 5] = m[6];  f[i + 6] = m[7];  f[i + 7] = m[8];
          f[i + 8] = m[10]; f[i + 9] = m[11]; f[i + 10] = m[12]; f[i + 11] = m[13];
          f[i + 12] = m[15]; f[i + 13] = m[16]; f[i + 14] = m[17]; f[i + 15] = m[18];
          f[i + 16] = m[4] / 255; f[i + 17] = m[9] / 255; f[i + 18] = m[14] / 255; f[i + 19] = m[19] / 255;
          runPostPass(tmpA, this.pipeColorMatrix, off, this.filterPp[cur].bg, workRect);
          cur = tmpA;
        } else if (flt.kind === 5 && flt.convKernel) {
          const mx = Math.max(1, Math.min(5, flt.convMatX | 0));
          const my = Math.max(1, Math.min(5, flt.convMatY | 0));
          let effDiv = flt.convDivisor;
          if (!Number.isFinite(effDiv) || effDiv === 0) {
            let wSum = 0;
            for (let ki = 0; ki < mx * my; ki++) wSum += flt.convKernel[ki];
            effDiv = Math.abs(wSum) < 1e-6 ? 1.0 : wSum;
          }
          const invDiv = 1.0 / effDiv;
          const biasNorm = Number.isFinite(flt.convBias) ? (flt.convBias / 255.0) : 0.0;
          const stepPx = Math.max(1.0, sc);
          const off = this.allocUni(this.postStride, flushMidFrame);
          const f = this.uniF32;
          const i = off >>> 2;
          f[i + 0] = mx; f[i + 1] = my; f[i + 2] = (flt.flags & 1) ? 1 : 0; f[i + 3] = (flt.flags & 2) ? 1 : 0;
          f[i + 4] = invDiv; f[i + 5] = biasNorm; f[i + 6] = stepPx / cw; f[i + 7] = stepPx / ch;
          f[i + 8] = vpX / cw; f[i + 9] = vpY / ch; f[i + 10] = (vpX + vpW) / cw; f[i + 11] = (vpY + vpH) / ch;
          f[i + 12] = flt.r / 255; f[i + 13] = flt.g / 255; f[i + 14] = flt.b / 255; f[i + 15] = flt.a / 255;
          f.set(flt.convKernel, i + 32); // arr0 starts at offset 128B = 32 floats
          runPostPass(tmpA, this.pipeConvolution, off, this.filterPp[cur].bg, workRect);
          cur = tmpA;
        } else if (flt.kind === 6) {
          const mapTex = flt.dispTexId ? this.textures.get(flt.dispTexId) : null;
          if (mapTex && mapTex.w > 0 && mapTex.h > 0) {
            const off = this.allocUni(this.postStride, flushMidFrame);
            const f = this.uniF32;
            const i = off >>> 2;
            f[i + 0] = minX; f[i + 1] = minY; f[i + 2] = stageW; f[i + 3] = stageH;
            f[i + 4] = vpX / cw; f[i + 5] = vpY / ch; f[i + 6] = vpW / cw; f[i + 7] = vpH / ch;
            f[i + 8] = flt.dispMapX; f[i + 9] = flt.dispMapY; f[i + 10] = 1.0 / mapTex.w; f[i + 11] = 1.0 / mapTex.h;
            f[i + 12] = (flt.dispScaleX * sc) / cw; f[i + 13] = (flt.dispScaleY * sc) / ch; f[i + 14] = 0; f[i + 15] = 0;
            f[i + 16] = flt.dispCompX; f[i + 17] = flt.dispCompY; f[i + 18] = flt.dispMode; f[i + 19] = 0;
            f[i + 20] = flt.r / 255; f[i + 21] = flt.g / 255; f[i + 22] = flt.b / 255; f[i + 23] = flt.a / 255;
            const pairBG = this.getPairBG(cur, mapTex.view, `disp_${cur}_${flt.dispTexId}_${mapTex.ver}`);
            runPostPass(tmpA, this.pipeDisplacement, off, pairBG, workRect);
            cur = tmpA;
          }
        } else if (flt.kind === 7 || flt.kind === 8) {
          runSeparableBlur(cur, tmpA, tmpB, flt.blurX, flt.blurY, flt.passes, workRect);
          const distPx = flt.distance * sc;
          const offU = (Math.cos(flt.angleRad) * distPx) / cw;
          const offV = (Math.sin(flt.angleRad) * distPx) / ch;
          const off = this.allocUni(this.postStride, flushMidFrame);
          const f = this.uniF32;
          const i = off >>> 2;
          f[i + 0] = flt.r / 255; f[i + 1] = flt.g / 255; f[i + 2] = flt.b / 255; f[i + 3] = flt.a / 255;
          f[i + 4] = flt.strength; f[i + 5] = offU; f[i + 6] = offV; f[i + 7] = flt.kind;
          f[i + 8] = (flt.flags & 1) ? 1 : 0; f[i + 9] = (flt.flags & 2) ? 1 : 0;
          f[i + 10] = (flt.flags & 4) ? 1 : 0; f[i + 11] = flt.gradStopCount | 0;
          f.set(flt.gradColors, i + 32); // arr0: 32 floats
          f.set(flt.gradRatios, i + 64); // arr1: 8 floats
          const pairBG = this.getPairBG(cur, this.filterPp[tmpB].view, `pp_${cur}_${tmpB}`);
          runPostPass(tmpA, this.pipeGradientFilter, off, pairBG, workRect);
          cur = tmpA;
        }
      }

      const compMode = (frame.compositeBlend <= 1 || frame.compositeBlend > 14) ? 1 : frame.compositeBlend;
      if (frame.cacheKey && compRect && !fullScreen) {
        this.storeFilterCacheEntry(enc, frame.cacheKey, cur, compRect, compMode, frame.parentClipLvl);
      }

      // 3. Composite filtered result onto parent MSAA target
      curTargetKind = frame.prevTargetKind;
      const off = this.allocUni(this.postStride, flushMidFrame);
      const f = this.uniF32;
      const i = off >>> 2;
      f[i + 0] = compMode; f[i + 1] = 0; f[i + 2] = 0; f[i + 3] = 0;

      const rp = ensureActivePass(true);
      if (compRect) rp.setScissorRect(compRect.x, compRect.y, compRect.w, compRect.h);
      else rp.setScissorRect(0, 0, cw, ch);
      const pipe = this.getDrawPipeline("composite", compMode, frame.parentClipLvl > 0);
      rp.setPipeline(pipe);
      if (frame.parentClipLvl > 0) rp.setStencilReference(frame.parentClipLvl << 1);
      rp.setBindGroup(0, this.bgPostUni, [off]);
      rp.setBindGroup(1, this.filterPp[cur].bg);
      rp.draw(3, 1, 0, 0);
      rp.setScissorRect(0, 0, cw, ch);
      return compRect || { x: 0, y: 0, w: cw, h: ch };
    };

    while (pos < cmdBytes.byteLength) {
      const op = u8();
      if (op === 0xFF) break;

      if (op === 1) {
        // CMD_CLEAR
        const r = u8() / 255, g = u8() / 255, b = u8() / 255, a = u8() / 255;
        if (!mainInitialized && curTargetKind === "main") {
          mainClearColor = { r, g, b, a };
        } else {
          const off = this.allocUni(this.solidStride, flushMidFrame);
          const f = this.uniF32;
          const i = off >>> 2;
          f[i + 24] = r; f[i + 25] = g; f[i + 26] = b; f[i + 27] = a;
          const rp = ensureActivePass(true);
          rp.setPipeline(this.pipeClearColor);
          rp.setBindGroup(0, this.bgSolidUni, [off]);
          rp.draw(3, 1, 0, 0);
        }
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
        if (prev) {
          if (prev.tex) this.pendingDestroy.push(prev.tex);
          this.textures.delete(tid);
          this.resourceVer++;
        }
      } else if (op === 5) {
        // CMD_UPLOAD_SHAPE (pack all fills + strokes into 1 GPUBuffer per shape)
        const cid = u16(), flags = u8(), lcnt = u16();
        const prev = this.shapes.get(cid);
        if (prev && prev.vb) this.pendingDestroy.push(prev.vb);
        const layers = [];
        const chunks = [];
        let packedBytes = 0;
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
            const byteLen = triCnt * 48;
            let vbOff = 0, vbSize = 0;
            if (byteLen > 0) {
              vbOff = (packedBytes + 15) & ~15;
              vbSize = byteLen;
              chunks.push({ off: vbOff, src: cmdBytes.subarray(pos, pos + byteLen) });
              packedBytes = vbOff + byteLen;
              pos += byteLen;
            }
            fills.push({ fillKind, spreadMode, bmpClip, stopCnt, bmpId, solid, focal, invMat, bbox, gColors, gRatios, triCnt, vbOff, vbSize });
          }
          const scnt = u16();
          const strokes = [];
          for (let si = 0; si < scnt; si++) {
            const col = new Float32Array([u8() / 255, u8() / 255, u8() / 255, u8() / 255]);
            const triCnt = u32();
            const byteLen = triCnt * 24;
            let sMinX = Infinity, sMinY = Infinity, sMaxX = -Infinity, sMaxY = -Infinity;
            let vbOff = 0, vbSize = 0;
            if (byteLen > 0) {
              const startPos = pos;
              const vCnt = triCnt * 3;
              for (let k = 0; k < vCnt; k++) {
                const vx = f32(), vy = f32();
                if (vx < sMinX) sMinX = vx; if (vx > sMaxX) sMaxX = vx;
                if (vy < sMinY) sMinY = vy; if (vy > sMaxY) sMaxY = vy;
              }
              vbOff = (packedBytes + 15) & ~15;
              vbSize = byteLen;
              chunks.push({ off: vbOff, src: cmdBytes.subarray(startPos, startPos + byteLen) });
              packedBytes = vbOff + byteLen;
            }
            strokes.push({ col, triCnt, vbOff, vbSize, bbox: [sMinX, sMinY, sMaxX, sMaxY] });
          }
          layers.push({ fills, strokes });
        }
        let vb = null;
        if (packedBytes > 0) {
          const alignedSize = alignUp(packedBytes, 4);
          const packed = new Uint8Array(alignedSize);
          for (let ci = 0; ci < chunks.length; ci++) {
            packed.set(chunks[ci].src, chunks[ci].off);
          }
          vb = dev.createBuffer({
            size: alignedSize,
            usage: GPUBufferUsage.VERTEX | GPUBufferUsage.COPY_DST,
          });
          dev.queue.writeBuffer(vb, 0, packed);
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
        this.shapes.set(cid, { cid, flags, layers, vb, minX: shMinX, minY: shMinY, maxX: shMaxX, maxY: shMaxY, bmpIds, ver: ++this.resourceVer });
      } else if (op === 6) {
        // CMD_EVICT_SHAPE
        const cid = u16();
        const prev = this.shapes.get(cid);
        if (prev) {
          if (prev.vb) this.pendingDestroy.push(prev.vb);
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
            top.initStencilVal = clipLvl << 1;
            if (top.passInited) {
              // Rare: first draw with clipLvl > 0 after an earlier pass; reset via clear
              endActivePass();
              top.passInited = false;
            }
          } else {
            top.stencilInit = true;
          }
          if (top.blendChangedAfterDraw) {
            top.compositeBlend = top.savedParentBlend;
            top.capturedLeading = false;
          }
          drawBlend = top.innerBlend;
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
            const pMinY = vpY + (loY - minY) * sc;
            const pMaxY = vpY + (hiY - minY) * sc;
            if (pMinX < top.minX) top.minX = pMinX;
            if (pMaxX > top.maxX) top.maxX = pMaxX;
            if (pMinY < top.minY) top.minY = pMinY;
            if (pMaxY > top.maxY) top.maxY = pMaxY;
          }
        }

        if (!sh.vb) continue;
        const ref1 = clipLvl << 1;
        const ref2 = ref1 | 1;

        for (const ly of sh.layers) {
          for (const fb of ly.fills) {
            if (fb.triCnt === 0 || fb.vbSize === 0) continue;

            if (isMaskPush) {
              const off = this.allocUni(this.solidStride, flushMidFrame);
              this.writeSolidUni(
                off, ma, mb, mc, md, mtx, mty, minX, minY, invW, invH,
                fb.bbox[0], fb.bbox[1], fb.bbox[2], fb.bbox[3],
                cxm, cxa, fb.solid, null, 1
              );
              const rp = ensureActivePass(false);
              // Pass 1: Stencil invert bit 0
              rp.setPipeline(this.pipeStencil);
              rp.setStencilReference(ref1);
              rp.setBindGroup(0, this.bgSolidUni, [off]);
              rp.setVertexBuffer(0, sh.vb, fb.vbOff, fb.vbSize);
              rp.draw(fb.triCnt * 3, 1, 0, 0);
              // Pass 2: Atomic INCR clip level
              rp.setPipeline(this.pipeMaskPush);
              rp.setStencilReference(ref2);
              rp.setBindGroup(0, this.bgSolidUni, [off]);
              rp.draw(6, 1, 0, 0);
            } else if (fb.fillKind === 0) {
              // Fast solid fill path (1 x 256B uniform slot shared between Pass 1 & Pass 2!)
              const off = this.allocUni(this.solidStride, flushMidFrame);
              this.writeSolidUni(
                off, ma, mb, mc, md, mtx, mty, minX, minY, invW, invH,
                fb.bbox[0], fb.bbox[1], fb.bbox[2], fb.bbox[3],
                cxm, cxa, fb.solid, directCmMat, drawBlend
              );
              const rp = ensureActivePass(false);
              rp.setPipeline(this.pipeStencil);
              rp.setStencilReference(ref1);
              rp.setBindGroup(0, this.bgSolidUni, [off]);
              rp.setVertexBuffer(0, sh.vb, fb.vbOff, fb.vbSize);
              rp.draw(fb.triCnt * 3, 1, 0, 0);

              rp.setPipeline(this.getDrawPipeline("solidCover", drawBlend));
              rp.setStencilReference(ref2);
              rp.setBindGroup(0, this.bgSolidUni, [off]);
              rp.draw(6, 1, 0, 0);
            } else {
              // Full gradient / bitmap cover path
              const gt = (fb.fillKind === 4) ? this.textures.get(fb.bmpId) : null;
              const off = this.allocUni(this.fullStride, flushMidFrame);
              this.writeFullCoverUni(
                off, ma, mb, mc, md, mtx, mty, minX, minY, invW, invH,
                fb, cxm, cxa, directCmMat, drawBlend, gt
              );
              const rp = ensureActivePass(false);
              rp.setPipeline(this.pipeStencil);
              rp.setStencilReference(ref1);
              rp.setBindGroup(0, this.bgSolidUni, [off]);
              rp.setVertexBuffer(0, sh.vb, fb.vbOff, fb.vbSize);
              rp.draw(fb.triCnt * 3, 1, 0, 0);

              rp.setPipeline(this.getDrawPipeline("fullCover", drawBlend));
              rp.setStencilReference(ref2);
              rp.setBindGroup(0, this.bgFullUni, [off]);
              const texBG = gt ? (fb.bmpClip ? gt.bgClamp : gt.bgRepeat) : this.dummyTexBG;
              rp.setBindGroup(1, texBG);
              rp.draw(6, 1, 0, 0);
            }
          }

          if (!isMaskPush) {
            for (const sb of ly.strokes) {
              if (sb.triCnt === 0 || sb.vbSize === 0) continue;
              const off = this.allocUni(this.solidStride, flushMidFrame);
              this.writeSolidUni(
                off, ma, mb, mc, md, mtx, mty, minX, minY, invW, invH,
                0, 0, 0, 0, cxm, cxa, sb.col, directCmMat, drawBlend
              );
              const rp = ensureActivePass(false);
              rp.setPipeline(this.getDrawPipeline("stroke", drawBlend));
              rp.setStencilReference(ref1);
              rp.setBindGroup(0, this.bgSolidUni, [off]);
              rp.setVertexBuffer(0, sh.vb, sb.vbOff, sb.vbSize);
              rp.draw(sb.triCnt * 3, 1, 0, 0);
            }
          }
        }
      } else if (op === 8) {
        // CMD_CLIP_POP
        const targetLvl = u8();
        const off = this.allocUni(this.solidStride, flushMidFrame);
        const rp = ensureActivePass(false);
        rp.setPipeline(this.pipeClipPop);
        rp.setStencilReference(targetLvl << 1);
        rp.setBindGroup(0, this.bgSolidUni, [off]);
        rp.draw(3, 1, 0, 0);
      } else if (op === 9) {
        // CMD_SET_BLEND
        const blendMode = u8();
        activeBlend = blendMode;
        if (filterStack.length > 0) {
          const top = filterStack[filterStack.length - 1];
          if (!top.drawnYet && !top.capturedLeading) {
            top.compositeBlend = blendMode;
            top.capturedLeading = true;
          } else {
            top.innerBlend = blendMode;
            if (top.drawnYet) top.blendChangedAfterDraw = true;
          }
        }
      } else if (op === 10) {
        // CMD_FILTER_BEGIN
        u8(); // filterCount hint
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
              continue;
            }
            if (filterStack.length === 0 && scan.cacheKey) {
              const cached = this.filterCache.get(scan.cacheKey);
              if (cached) {
                this.filterCache.delete(scan.cacheKey);
                this.filterCache.set(scan.cacheKey, cached);
                drawCachedFilter(cached);
                activeBlend = scan.lastBlend;
                pos = scan.endAfterFilterEnd;
                continue;
              }
              cacheKey = scan.cacheKey;
            }
          }
        }
        if (filterStack.length < MAX_FILTER_DEPTH && this.ensureFilterPool(cw, ch, filterStack.length)) {
          endActivePass();
          let parentEffectiveBlend = activeBlend;
          if (filterStack.length > 0) {
            const ptop = filterStack[filterStack.length - 1];
            if (ptop.blendChangedAfterDraw) {
              ptop.compositeBlend = ptop.savedParentBlend;
              ptop.capturedLeading = false;
            }
            parentEffectiveBlend = ptop.innerBlend;
            ptop.drawnYet = true;
          }
          const slot = filterStack.length;
          filterStack.push({
            slot,
            prevTargetKind: curTargetKind,
            savedParentBlend: parentEffectiveBlend,
            compositeBlend: parentEffectiveBlend,
            innerBlend: 0,
            drawnYet: false,
            capturedLeading: false,
            blendChangedAfterDraw: false,
            stencilInit: false,
            parentClipLvl: 0,
            initStencilVal: 0,
            passInited: false,
            minX: Infinity,
            minY: Infinity,
            maxX: -Infinity,
            maxY: -Infinity,
            cacheKey,
          });
          curTargetKind = slot;
        } else {
          filterOverflow++;
        }
      } else if (op === 11) {
        // CMD_FILTER_END
        if (directCmMat && (pos - 1) === directCmEnd) {
          const cnt = u8();
          for (let fi = 0; fi < cnt; fi++) {
            const kind = u8();
            pos += 26;
            if (kind === 4) pos += 80;
            else if (kind === 5) { const mx = cmdBytes[pos], my = cmdBytes[pos + 1]; pos += 10 + mx * my * 4; }
            else if (kind === 6) pos += 21;
            else if (kind === 7 || kind === 8) { const scnt = cmdBytes[pos]; pos += 1 + scnt * 5; }
          }
          directCmMat = null;
          directCmEnd = -1;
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
            convKernel = new Float32Array(28); // 7 vec4s = 28 floats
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
            const scnt = u8();
            gradStopCount = Math.min(8, scnt);
            gradColors = new Float32Array(32);
            gradRatios = new Float32Array(8);
            for (let si = 0; si < scnt; si++) {
              const ratio = u8() / 255;
              const sr = u8() / 255, sg = u8() / 255, sb = u8() / 255, sa = u8() / 255;
              if (si < 8) {
                gradRatios[si] = ratio;
                gradColors[si * 4] = sr; gradColors[si * 4 + 1] = sg;
                gradColors[si * 4 + 2] = sb; gradColors[si * 4 + 3] = sa;
              }
            }
          }
          filters[fi] = {
            kind, r, g, b, a, blurX, blurY, strength, distance, angleRad, passes, flags,
            matrix, convMatX, convMatY, convDivisor, convBias, convKernel,
            dispTexId, dispCompX, dispCompY, dispScaleX, dispScaleY, dispMode, dispMapX, dispMapY,
            gradStopCount, gradColors, gradRatios,
          };
        }

        if (filterOverflow > 0) {
          filterOverflow--;
        } else if (filterStack.length > 0) {
          const frame = filterStack.pop();
          if (frame.blendChangedAfterDraw) {
            frame.compositeBlend = frame.savedParentBlend;
          }
          const outRect = applyFilterChainAndComposite(frame, filters);
          if (outRect && filterStack.length > 0) {
            const ptop = filterStack[filterStack.length - 1];
            ptop.drawnYet = true;
            if (outRect.x < ptop.minX) ptop.minX = outRect.x;
            if (outRect.y < ptop.minY) ptop.minY = outRect.y;
            if (outRect.x + outRect.w > ptop.maxX) ptop.maxX = outRect.x + outRect.w;
            if (outRect.y + outRect.h > ptop.maxY) ptop.maxY = outRect.y + outRect.h;
          }
          activeBlend = frame.savedParentBlend;
        }
      } else if (op === 12) {
        // CMD_STAGE3D_STREAM (CF3D v2 carrying AGAL->WGSL programs)
        const byteLen = u32();
        const s3dSlice = cmdBytes.subarray(pos, pos + byteLen);
        pos += byteLen;

        if (s3dSlice.byteLength >= 21) {
          const sdv = new DataView(s3dSlice.buffer, s3dSlice.byteOffset, s3dSlice.byteLength);
          let sp = 0;
          const shas = (n) => sp + n <= s3dSlice.byteLength;
          const su8 = () => (shas(1) ? sdv.getUint8(sp++) : 0);
          const su16 = () => { if (!shas(2)) { sp = s3dSlice.byteLength; return 0; } const v = sdv.getUint16(sp, true); sp += 2; return v; };
          const su32 = () => { if (!shas(4)) { sp = s3dSlice.byteLength; return 0; } const v = sdv.getUint32(sp, true); sp += 4; return v; };
          const si32 = () => { if (!shas(4)) { sp = s3dSlice.byteLength; return 0; } const v = sdv.getInt32(sp, true); sp += 4; return v; };
          const sf32 = () => { if (!shas(4)) { sp = s3dSlice.byteLength; return 0; } const v = sdv.getFloat32(sp, true); sp += 4; return v; };
          const sreadStr = () => {
            const slen = su32();
            if (!shas(slen)) { sp = s3dSlice.byteLength; return ""; }
            const str = this.textDec.decode(s3dSlice.subarray(sp, sp + slen));
            sp += slen;
            return str;
          };

          const sMagic = su32();
          const sVer = su16();
          su16(); // flags
          if (sMagic === 0x44334643 && (sVer === 1 || sVer === 2)) {
            const backBufW = Math.max(1, su32());
            const backBufH = Math.max(1, su32());
            su32(); // antiAlias
            const enableDepth = su8() !== 0;

            while (sp < s3dSlice.byteLength) {
              const sop = su8();
              if (sop === 0xFF) break;

              if (sop === 1) {
                // S3D_CMD_UPLOAD_VB
                const handle = su32();
                const numVerts = su32();
                const data32PerVert = su32();
                const floatLen = su32();
                const data = new Float32Array(Math.max(1, floatLen));
                for (let fi = 0; fi < floatLen; fi++) data[fi] = sf32();
                const byteSize = Math.max(4, data.byteLength);
                let entry = this.s3dVbs.get(handle);
                if (!entry || entry.byteSize < byteSize || entry.lastUsedFrame === this.frameNo) {
                  if (entry && entry.buf) this.s3dPendingDestroy.push(entry.buf);
                  const buf = dev.createBuffer({
                    size: byteSize,
                    usage: GPUBufferUsage.VERTEX | GPUBufferUsage.COPY_DST,
                  });
                  entry = { buf, numVerts, data32PerVert, byteSize, lastUsedFrame: 0 };
                  this.s3dVbs.set(handle, entry);
                } else {
                  entry.numVerts = numVerts;
                  entry.data32PerVert = data32PerVert;
                }
                dev.queue.writeBuffer(entry.buf, 0, data);
              } else if (sop === 2) {
                // S3D_CMD_UPLOAD_IB
                const handle = su32();
                const numIndices = su32();
                const paddedCount = Math.max(2, (numIndices + 1) & ~1);
                const data = new Uint16Array(paddedCount);
                for (let ii = 0; ii < numIndices; ii++) data[ii] = su16();
                const byteSize = data.byteLength;
                let entry = this.s3dIbs.get(handle);
                if (!entry || entry.byteSize < byteSize || entry.lastUsedFrame === this.frameNo) {
                  if (entry && entry.buf) this.s3dPendingDestroy.push(entry.buf);
                  const buf = dev.createBuffer({
                    size: byteSize,
                    usage: GPUBufferUsage.INDEX | GPUBufferUsage.COPY_DST,
                  });
                  entry = { buf, numIndices, byteSize, lastUsedFrame: 0 };
                  this.s3dIbs.set(handle, entry);
                } else {
                  entry.numIndices = numIndices;
                }
                dev.queue.writeBuffer(entry.buf, 0, data);
              } else if (sop === 3) {
                // S3D_CMD_UPLOAD_TEX
                const handle = su32();
                const tw = su32();
                const th = su32();
                const fmt = su8();
                const rawLen = su32();
                const raw = shas(rawLen) ? s3dSlice.subarray(sp, sp + rawLen) : new Uint8Array(0);
                sp += Math.min(rawLen, s3dSlice.byteLength - sp);
                if (tw > 0 && th > 0 && raw.byteLength >= tw * th * 4) {
                  let pixels = raw;
                  if (fmt === 0) {
                    // S3D_TEXFMT_BGRA -> RGBA8 swizzle
                    const swz = new Uint8Array(tw * th * 4);
                    for (let bi = 0; bi < tw * th * 4; bi += 4) {
                      swz[bi] = raw[bi + 2];
                      swz[bi + 1] = raw[bi + 1];
                      swz[bi + 2] = raw[bi];
                      swz[bi + 3] = raw[bi + 3];
                    }
                    pixels = swz;
                  }
                  const prev = this.s3dTextures.get(handle);
                  if (prev && prev.tex) this.s3dPendingDestroy.push(prev.tex);
                  const tex = dev.createTexture({
                    size: [tw, th, 1],
                    format: "rgba8unorm",
                    usage: GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_DST,
                  });
                  dev.queue.writeTexture(
                    { texture: tex },
                    pixels,
                    { bytesPerRow: tw * 4, rowsPerImage: th },
                    { width: tw, height: th }
                  );
                  this.s3dTextures.set(handle, {
                    tex,
                    view: tex.createView(),
                    w: tw,
                    h: th,
                    format: fmt,
                    ver: ++this.resourceVer,
                  });
                }
              } else if (sop === 4) {
                // S3D_CMD_UPLOAD_PROG (HLSL5 + GLSL ES3 + v2 WGSL payloads)
                const handle = su32();
                su32(); // vsVersion
                su32(); // fsVersion
                sreadStr(); // vsHlsl
                sreadStr(); // fsHlsl
                sreadStr(); // vsGlsl
                sreadStr(); // fsGlsl
                let vsWgsl = "";
                let fsWgsl = "";
                let usedAttrsMask = 0;
                let usedSamplersMask = 0;
                const samplers = [];
                if (sVer >= 2) {
                  vsWgsl = sreadStr();
                  fsWgsl = sreadStr();
                  usedAttrsMask = su32();
                  usedSamplersMask = su32();
                  const scnt = su8();
                  for (let si = 0; si < scnt; si++) {
                    samplers.push({
                      slot: su8(),
                      dim: su8(),
                      wrap: su8(),
                      filter: su8(),
                      mipmap: su8(),
                    });
                  }
                }
                if (vsWgsl && fsWgsl) {
                  const vsMod = dev.createShaderModule({ label: `cf_s3d_vs_${handle}`, code: vsWgsl });
                  const fsMod = dev.createShaderModule({ label: `cf_s3d_fs_${handle}`, code: fsWgsl });
                  if (vsMod.getCompilationInfo) {
                    vsMod.getCompilationInfo().then((info) => {
                      for (const m of info.messages) {
                        if (m.type === "error") console.warn(`[CleverFlash Stage3D WGSL VS #${handle}]`, m.message);
                      }
                    });
                  }
                  if (fsMod.getCompilationInfo) {
                    fsMod.getCompilationInfo().then((info) => {
                      for (const m of info.messages) {
                        if (m.type === "error") console.warn(`[CleverFlash Stage3D WGSL FS #${handle}]`, m.message);
                      }
                    });
                  }
                  let bglTex = null;
                  let pipeLayout = this.plS3dNoTex;
                  if (samplers.length > 0) {
                    const entries = [];
                    for (const smp of samplers) {
                      const viewDim = smp.dim === 1 ? "cube" : (smp.dim === 2 ? "3d" : "2d");
                      entries.push({
                        binding: smp.slot * 2,
                        visibility: GPUShaderStage.FRAGMENT,
                        texture: { sampleType: "float", viewDimension: viewDim },
                      });
                      entries.push({
                        binding: smp.slot * 2 + 1,
                        visibility: GPUShaderStage.FRAGMENT,
                        sampler: { type: "filtering" },
                      });
                    }
                    bglTex = dev.createBindGroupLayout({ entries });
                    pipeLayout = dev.createPipelineLayout({ bindGroupLayouts: [this.bglS3dConsts, bglTex] });
                  }
                  this.s3dPrograms.set(handle, {
                    vsMod,
                    fsMod,
                    usedAttrsMask,
                    usedSamplersMask,
                    samplers,
                    bglTex,
                    pipeLayout,
                    lastTexKey: "",
                    lastTexBg: null,
                    ver: ++this.resourceVer,
                  });
                } else {
                  this.s3dPrograms.set(handle, null);
                }
              } else if (sop === 5) {
                // S3D_CMD_CLEAR
                const cr = sf32(), cg = sf32(), cb = sf32(), ca = sf32();
                const cDepth = sf32();
                const cStencil = su32();
                const cMask = su8();

                endActivePass();
                const inFilter = curTargetKind !== "main";
                if (!inFilter) {
                  const first = !mainInitialized;
                  mainInitialized = true;
                  pass = enc.beginRenderPass({
                    colorAttachments: [{
                      view: this.msaaColorView,
                      clearValue: (cMask & 1) ? { r: cr, g: cg, b: cb, a: ca } : mainClearColor,
                      loadOp: ((cMask & 1) || first) ? "clear" : "load",
                      storeOp: "store",
                    }],
                    depthStencilAttachment: {
                      view: this.msaaDsView,
                      depthClearValue: (cMask & 2) ? cDepth : 1.0,
                      depthLoadOp: ((cMask & 2) || first) ? "clear" : "load",
                      depthStoreOp: "store",
                      stencilClearValue: (cMask & 4) ? (cStencil & 0xFF) : 0,
                      stencilLoadOp: ((cMask & 4) || first) ? "clear" : "load",
                      stencilStoreOp: "store",
                    },
                  });
                } else {
                  const frame = filterStack[filterStack.length - 1];
                  const slotObj = this.filterMsaa[frame.slot];
                  const first = !frame.passInited;
                  frame.passInited = true;
                  pass = enc.beginRenderPass({
                    colorAttachments: [{
                      view: slotObj.colorView,
                      clearValue: (cMask & 1) ? { r: cr, g: cg, b: cb, a: ca } : { r: 0, g: 0, b: 0, a: 0 },
                      loadOp: ((cMask & 1) || first) ? "clear" : "load",
                      storeOp: "store",
                    }],
                    depthStencilAttachment: {
                      view: slotObj.dsView,
                      depthClearValue: (cMask & 2) ? cDepth : 1.0,
                      depthLoadOp: ((cMask & 2) || first) ? "clear" : "load",
                      depthStoreOp: "store",
                      stencilClearValue: frame.initStencilVal,
                      stencilLoadOp: first ? "clear" : "load",
                      stencilStoreOp: "store",
                    },
                  });
                }
                pass.setViewport(vpX, vpY, vpW, vpH, 0, 1);
                pass.setScissorRect(0, 0, cw, ch);
                curPassViewportFull = false;
              } else if (sop === 6) {
                // S3D_CMD_DRAW — read entire record before any skip so cursor stays aligned
                const progHandle = su32();
                const ibHandle = su32();
                const firstIndex = su32();
                const numTriangles = su32();
                const depthCompare = su8();
                const depthMask = su8() !== 0;
                const cullMode = su8();
                const srcBlend = su8();
                const dstBlend = su8();
                const scissorEnabled = su8() !== 0;
                const scX = si32(), scY = si32(), scW = si32(), scH = si32();

                const attrCount = su8();
                const attrs = new Array(attrCount);
                for (let ai = 0; ai < attrCount; ai++) {
                  attrs[ai] = {
                    active: su8() !== 0,
                    vbHandle: su32(),
                    bufferOffset: su32(),
                    format: su8(),
                  };
                }

                const texCount = su8();
                const texSlots = new Array(texCount);
                for (let ti = 0; ti < texCount; ti++) texSlots[ti] = su32();

                const vcLen = su16();
                const vcData = new Float32Array(vcLen);
                for (let vi = 0; vi < vcLen; vi++) vcData[vi] = sf32();

                const fcLen = su16();
                const fcData = new Float32Array(fcLen);
                for (let fi = 0; fi < fcLen; fi++) fcData[fi] = sf32();

                const pr = this.s3dPrograms.get(progHandle);
                const ib = this.s3dIbs.get(ibHandle);
                if (!pr || !ib || numTriangles === 0 || cullMode === 3) continue;

                // Validate scissor rectangle bounds before drawing
                let gx0 = 0, gy0 = 0, gx1 = cw, gy1 = ch;
                if (scissorEnabled) {
                  if (scW <= 0 || scH <= 0) continue;
                  const sxS3d = vpW / backBufW;
                  const syS3d = vpH / backBufH;
                  gx0 = Math.max(0, Math.min(cw, vpX + Math.round(scX * sxS3d)));
                  gy0 = Math.max(0, Math.min(ch, vpY + Math.round(scY * syS3d)));
                  gx1 = Math.max(gx0, Math.min(cw, vpX + Math.round((scX + scW) * sxS3d)));
                  gy1 = Math.max(gy0, Math.min(ch, vpY + Math.round((scY + scH) * syS3d)));
                  if (gx1 <= gx0 || gy1 <= gy0) continue;
                }

                // Group shader-consumed vertex attributes by VB handle (max 8 slots)
                const vbGroups = [];
                const vbGroupMap = new Map();
                const dummyAttrs = [];
                const neededMask = pr.usedAttrsMask;
                for (let loc = 0; loc < 8; loc++) {
                  if ((neededMask & (1 << loc)) === 0) continue;
                  const ab = loc < attrCount ? attrs[loc] : null;
                  const vb = (ab && ab.active) ? this.s3dVbs.get(ab.vbHandle) : null;
                  if (vb && vb.data32PerVert > 0) {
                    const stride = vb.data32PerVert * 4;
                    const gKey = `${ab.vbHandle}_${stride}`;
                    let grp = vbGroupMap.get(gKey);
                    if (!grp) {
                      grp = { vb, stride, attrs: [] };
                      vbGroupMap.set(gKey, grp);
                      vbGroups.push(grp);
                    }
                    grp.attrs.push({
                      shaderLocation: loc,
                      offset: ab.bufferOffset * 4,
                      format: mapS3dVertexFormat(ab.format),
                      fmtCode: ab.format,
                    });
                  } else {
                    dummyAttrs.push({ shaderLocation: loc, offset: 0, format: "float32x4" });
                  }
                }

                const vbLayouts = [];
                const vbBindList = [];
                let layoutKey = "";
                for (let gi = 0; gi < vbGroups.length; gi++) {
                  const g = vbGroups[gi];
                  vbLayouts.push({
                    arrayStride: g.stride,
                    stepMode: "vertex",
                    attributes: g.attrs.map((a) => ({
                      shaderLocation: a.shaderLocation,
                      offset: a.offset,
                      format: a.format,
                    })),
                  });
                  vbBindList.push(g.vb.buf);
                  g.vb.lastUsedFrame = this.frameNo;
                  layoutKey += `|${g.stride}:`;
                  for (const a of g.attrs) layoutKey += `${a.shaderLocation}@${a.offset}/${a.fmtCode},`;
                }
                if (dummyAttrs.length > 0) {
                  vbLayouts.push({
                    arrayStride: 0,
                    stepMode: "instance",
                    attributes: dummyAttrs,
                  });
                  vbBindList.push(this.s3dDummyVb);
                  layoutKey += `|D:${dummyAttrs.map((a) => a.shaderLocation).join(",")}`;
                }

                const pKey = `${pr.ver}|${enableDepth ? 1 : 0}|${depthCompare}|${depthMask ? 1 : 0}|${cullMode}|${srcBlend}|${dstBlend}${layoutKey}`;
                let pipe = this.s3dPipelines.get(pKey);
                if (!pipe) {
                  const cullStr = cullMode === 1 ? "back" : (cullMode === 2 ? "front" : "none");
                  const stKeep = { compare: "always", failOp: "keep", depthFailOp: "keep", passOp: "keep" };
                  pipe = dev.createRenderPipeline({
                    layout: pr.pipeLayout,
                    vertex: {
                      module: pr.vsMod,
                      entryPoint: "vs_main",
                      buffers: vbLayouts,
                    },
                    fragment: {
                      module: pr.fsMod,
                      entryPoint: "fs_main",
                      targets: [{
                        format: "rgba8unorm",
                        blend: {
                          color: {
                            operation: "add",
                            srcFactor: mapS3dBlendColor(srcBlend),
                            dstFactor: mapS3dBlendColor(dstBlend),
                          },
                          alpha: {
                            operation: "add",
                            srcFactor: mapS3dBlendAlpha(srcBlend),
                            dstFactor: mapS3dBlendAlpha(dstBlend),
                          },
                        },
                      }],
                    },
                    primitive: {
                      topology: "triangle-list",
                      frontFace: "cw",
                      cullMode: cullStr,
                    },
                    depthStencil: {
                      format: "depth24plus-stencil8",
                      depthWriteEnabled: enableDepth && depthMask,
                      depthCompare: enableDepth ? mapS3dCompare(depthCompare) : "always",
                      stencilFront: stKeep,
                      stencilBack: stKeep,
                      stencilReadMask: 0,
                      stencilWriteMask: 0,
                    },
                    multisample: { count: this.sampleCount },
                  });
                  this.s3dPipelines.set(pKey, pipe);
                }

                // Allocate contiguous vc (4096B) + fc (1024B) uniform slice
                const baseOff = this.allocUni(this.s3dVcStride + this.s3dFcStride, flushMidFrame);
                const vcOff = baseOff;
                const fcOff = baseOff + this.s3dVcStride;
                const vcFIdx = vcOff >>> 2;
                const fcFIdx = fcOff >>> 2;
                this.uniF32.fill(0, vcFIdx, vcFIdx + 1024);
                const vcCopy = Math.min(vcLen, 1000);
                for (let vi = 0; vi < vcCopy; vi++) this.uniF32[vcFIdx + vi] = vcData[vi];
                this.uniF32.fill(0, fcFIdx, fcFIdx + 256);
                const fcCopy = Math.min(fcLen, 256);
                for (let fi = 0; fi < fcCopy; fi++) this.uniF32[fcFIdx + fi] = fcData[fi];

                let texBG = null;
                if (pr.bglTex) {
                  let tk = "";
                  for (const smp of pr.samplers) {
                    const th = smp.slot < texCount ? texSlots[smp.slot] : 0xFFFFFFFF;
                    const tx = (th !== 0xFFFFFFFF && smp.dim === 0) ? this.s3dTextures.get(th) : null;
                    tk += `${smp.slot}:${tx ? tx.ver : 0},`;
                  }
                  if (pr.lastTexBg && pr.lastTexKey === tk) {
                    texBG = pr.lastTexBg;
                  } else {
                    const entries = [];
                    for (const smp of pr.samplers) {
                      const th = smp.slot < texCount ? texSlots[smp.slot] : 0xFFFFFFFF;
                      const tx = (th !== 0xFFFFFFFF && smp.dim === 0) ? this.s3dTextures.get(th) : null;
                      entries.push({
                        binding: smp.slot * 2,
                        resource: tx ? tx.view : this.getS3dDummyView(smp.dim),
                      });
                      entries.push({
                        binding: smp.slot * 2 + 1,
                        resource: this.getS3dSampler(smp.wrap, smp.filter, smp.mipmap),
                      });
                    }
                    texBG = dev.createBindGroup({ layout: pr.bglTex, entries });
                    pr.lastTexKey = tk;
                    pr.lastTexBg = texBG;
                  }
                }

                const rp = ensureActivePass(false);
                rp.setScissorRect(gx0, gy0, gx1 - gx0, gy1 - gy0);
                rp.setPipeline(pipe);
                rp.setBindGroup(0, this.bgS3dConsts, [vcOff, fcOff]);
                if (texBG) rp.setBindGroup(1, texBG);
                for (let bi = 0; bi < vbBindList.length; bi++) {
                  rp.setVertexBuffer(bi, vbBindList[bi]);
                }
                ib.lastUsedFrame = this.frameNo;
                rp.setIndexBuffer(ib.buf, "uint16");
                rp.drawIndexed(numTriangles * 3, 1, firstIndex, 0, 0);
              } else {
                break;
              }
            }

            if (pass) {
              pass.setScissorRect(0, 0, cw, ch);
            }
          }
        }
      } else {
        break;
      }
    }

    // Ensure main target was initialized & resolved to msaaResolveTex
    if (!mainInitialized) {
      ensureActivePass(true);
    }
    endActivePass();

    // Resolve main 4x MSAA -> msaaResolveTex
    const resolvePass = enc.beginRenderPass({
      colorAttachments: [{
        view: this.msaaColorView,
        resolveTarget: this.msaaResolveView,
        loadOp: "load",
        storeOp: "discard",
      }],
    });
    resolvePass.end();

    // Present msaaResolveTex -> canvas swapchain texture
    const presentOff = this.allocUni(this.postStride, flushMidFrame);
    let swapTex = null;
    try {
      swapTex = this.ctx.getCurrentTexture();
    } catch {
      swapTex = null;
    }
    if (swapTex && swapTex.width > 0 && swapTex.height > 0) {
      const swapView = swapTex.createView();
      const presentPass = enc.beginRenderPass({
        colorAttachments: [{
          view: swapView,
          loadOp: "clear",
          clearValue: { r: 0.04, g: 0.05, b: 0.09, a: 1.0 },
          storeOp: "store",
        }],
      });
      presentPass.setViewport(0, 0, swapTex.width, swapTex.height, 0, 1);
      presentPass.setPipeline(this.pipePresent);
      presentPass.setBindGroup(0, this.bgPostUni, [presentOff]);
      presentPass.setBindGroup(1, this.msaaResolveBG);
      presentPass.draw(3, 1, 0, 0);
      presentPass.end();
    }

    // Upload dynamic uniform buffer ONCE for the entire frame and submit!
    if (this.uniOffset > 0) {
      dev.queue.writeBuffer(this.uniBuf, 0, this.uniStaging, 0, this.uniOffset);
    }
    dev.queue.submit([enc.finish()]);

    if (this.pendingDestroy.length > 0) {
      for (const res of this.pendingDestroy) {
        if (res && res.destroy) res.destroy();
      }
      this.pendingDestroy.length = 0;
    }
    if (this.s3dPendingDestroy.length > 0) {
      for (const res of this.s3dPendingDestroy) {
        if (res && res.destroy) res.destroy();
      }
      this.s3dPendingDestroy.length = 0;
    }

    // Periodically expire stale filter cache entries unused for > FILTER_CACHE_TTL_FRAMES
    if ((this.frameNo & 31) === 0 && this.filterCache.size > 0) {
      const cutoff = this.frameNo - FILTER_CACHE_TTL_FRAMES;
      for (const [k, entry] of this.filterCache) {
        if (entry.lastFrame < cutoff) {
          if (entry.tex) entry.tex.destroy();
          this.filterCacheBytes -= entry.bytes;
          this.filterCache.delete(k);
        }
      }
    }
  }
}

/**
 * Create a Flash GPU renderer on `canvas`, preferring WebGPU when supported
 * and automatically falling back to WebGL2 without binding a stale context.
 */
export async function createFlashRenderer(canvas, WebGL2Ctor, preferred = "auto") {
  const mode = String(preferred || "auto").toLowerCase();
  if (mode !== "webgl2" && typeof navigator !== "undefined" && navigator.gpu) {
    try {
      return await WebGPUFlashRenderer.create(canvas);
    } catch (err) {
      if (mode === "webgpu") {
        console.warn("[CleverFlash] Requested WebGPU unavailable, falling back to WebGL2:", err);
      }
    }
  }
  return new WebGL2Ctor(canvas);
}
