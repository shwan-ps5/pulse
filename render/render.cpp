// GL renderer: notes/sabers/field (solid + line progs), text (baked atlas), menu panels, neon background (fullscreen shader or
// real 3D rings), bloom post-process, head-locked hint. API in render.h; one entry point per frame: draw(vp, scene, bg).
// CS: scene space (m, y up, -z away from player). vp = projection*view, supplied by caller per eye (VR) or once (flat view).
// state: file-scope `gfx` (programs/VAOs/buffers), `post` (bloom targets), palette ids. T: GL thread only.
// draw order inside draw() (!): background (no depth) -> stage floor (drawStage: deck, mirrored actors, deck depth) -> rings (3D mode) ->
//   lasers -> field lines -> panel -> actors (notes far-to-near, shards, sabers: additive glow, depth-write off, THEN core,
//   then trails and cut flashes) -> HUD. anything opaque drawn after the saber glow overwrites it,
//   because glow does not write depth: keep opaque UI BEFORE sabers (this was a real bug: menu hid saber glow).
// !: the console GL does not clip at the eye plane: a big triangle with a vertex behind the camera vanishes. keep large flat things
//   tiled (drawPanel uses 0.3 m tiles). no gl_ClipDistance/CPU clip here.
// !: bloom (postBegin/postEnd, RGBA16F + 5-level dual filter) is only used by the flat TV view; the headset path draws straight
//   to the eye framebuffer (cost). shader consts: threshold .85, shoulder tone-map .8.
// reflection: no stencil (the eye framebuffer has none). mirrored things are drawn with vp * scale(1,-1,1) and each fragment is dropped
//   unless its sight line crosses the deck (kMirror in the shaders). eyeDist()/eyeOf() work on the mirrored vp unchanged.
// ref: flow in game/main.cpp drawFlat/drawEyes; colours via kPalettes (accessibility palettes + hand swap).
#include "render.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "fontatlas.h"
#include "gl.h"

namespace render {

namespace {

// shaders: kVs/kFs solid lit mesh with distance fog; kLine* coloured lines; kText*/kArtFs textured quads (atlas alpha / RGB art);
// kBg* fullscreen background from view direction (no geometry); kPost/kDown/kUp/kComp bloom chain + tone map.
// kMirror: reflectance of the deck for the fragment whose UNMIRRORED scene position is w; mir = eye xyz + deck half width (0 = not a
// mirrored pass, returns 1). discards what is under the floor or seen past the deck's edge.
#define MIRROR_GLSL R"(
in vec3 w;
uniform vec4 mir;
float mirror() {
  if (mir.w <= 0.0) return 1.0;
  if (w.y < 0.0) discard;
  float h = mir.y + w.y;
  float x = mix(mir.x, w.x, mir.y / h);
  if (abs(x) > mir.w) discard;
  float c = h / length(vec3(w.x - mir.x, h, w.z - mir.z));
  return mix(0.32, 0.85, pow(1.0 - c, 3.0)) * exp(-0.18 * w.y);
}
)"
const char *kVs = R"(#version 460 core
layout(location = 0) in vec3 pos;
layout(location = 1) in vec3 nrm;
uniform mat4 vp, model;
out vec3 n, w;
void main() { n = mat3(model) * nrm; vec4 p = model * vec4(pos, 1.0); w = p.xyz; gl_Position = vp * p; })";
const char *kFs = "#version 460 core" MIRROR_GLSL R"(
in vec3 n;
uniform vec3 color;
uniform float lit, fog;
uniform vec3 fogColor;
out vec4 o;
void main() {
  float l = mix(1.0, 0.4 + 0.6 * max(dot(normalize(n), normalize(vec3(0.3, 0.6, 0.7))), 0.0), lit);
  o = vec4(mix(color * l, fogColor, fog) * mirror(), 1.0);
})";
// blocks: glossy plastic lit from above, a rim and a soft sky reflection. q = position in the unit block: anything deeper than the plates
// (max |q| < .45) is a recess and goes dark; `lamp` = where the glowing marker is in the block, which lights the body round it.
const char *kBlockVs = R"(#version 460 core
layout(location = 0) in vec3 pos;
layout(location = 1) in vec3 nrm;
uniform mat4 vp, model;
uniform int mode;
uniform vec4 cut;
uniform vec3 capU, capV;
out vec3 n, w, q;
void main() {
  bool cap = mode == 3;  // the unit quad laid into the cut plane
  q = cap ? cut.xyz * cut.w + capU * pos.x + capV * pos.y : pos;
  n = mat3(model) * (cap ? -cut.xyz : nrm);
  vec4 p = model * vec4(q, 1.0);
  w = p.xyz;
  gl_Position = vp * p;
})";
const char *kBlockFs = "#version 460 core" MIRROR_GLSL R"(
in vec3 n, q;
uniform vec3 color, fogColor, eye, lamp, light;
uniform float fog;
uniform int mode;  // 0 block; 1 saber metal: q in metres, no recesses, lit in the colour `light` near `lamp`; 2 blade: `color` core, `light` edges;
                   // 3 the inside of a sliced block: the cut plane, kept where it is within the solid `shape`
// a sliced block (drawSlice): only dot(q, cut.xyz) > cut.w is kept (cut = 0: whole). heat 1 -> 0 as the edge cools, ember = its colour;
// burn 0..1 eats the piece away.
uniform vec4 cut;
uniform float heat, burn;
uniform vec3 ember;
uniform int shape;
out vec4 o;
vec3 glowing(float t) { return ember * t * 1.7 + vec3(1.0, 0.85, 0.5) * 0.9 * t * t * t * t * t; }
float hash(vec3 p) { p = fract(p * 0.3183 + 0.1); p *= 17.0; return fract(p.x * p.y * p.z * (p.x + p.y + p.z)); }
float noise(vec3 p) {
  vec3 i = floor(p), f = fract(p);
  f = f * f * (3.0 - 2.0 * f);
  vec2 e = vec2(0.0, 1.0);
  return mix(mix(mix(hash(i), hash(i + e.yxx), f.x), mix(hash(i + e.xyx), hash(i + e.yyx), f.x), f.y),
             mix(mix(hash(i + e.xxy), hash(i + e.yxy), f.x), mix(hash(i + e.xyy), hash(i + e.yyy), f.x), f.y), f.z);
}
float roundBox(vec3 a, float h, float r) { vec3 d = a - (h - r); return length(max(d, 0.0)) + min(max(d.x, max(d.y, d.z)), 0.0) - r; }
// signed distance (about) to the block models of makeBlocks: keep the numbers in step with it.
float solidAt(vec3 p) {
  vec3 a = abs(p);
  if (shape == 0) return roundBox(a, 0.5, 0.11);
  float r = roundBox(a, 0.4, 0.04);
  for (int i = 0; i < 3; i++) {
    vec3 b = i == 0 ? a.xyz : i == 1 ? a.yzx : a.zxy;
    float s;
    if (shape == 1) s = min(length(b.xy - vec2(0.5, 0.0)), length(b.xy - vec2(0.0, 0.5))) - 0.32;
    else {
      s = max(max(dot(b.xy - vec2(0.045, 0.14), vec2(-0.909, 0.417)), dot(b.xy - vec2(0.14, 0.045), vec2(0.417, -0.909))), (0.185 - b.x - b.y) * 0.707);
      s = min(s, max((b.x + b.y - 0.075) * 0.707, b.z - 0.48));
    }
    r = min(r, max(max(s, max(b.x, b.y) - 0.5), max(0.36 - b.z, b.z - 0.5)));
  }
  return r;
}
void main() {
  float fromCut = dot(q, cut.xyz) - cut.w, fire = 0.0;
  if (mode != 3 && fromCut < 0.0) discard;
  if (burn > 0.0) {
    // from the cut outward, in fine grains
    float grain = 0.45 * noise(q * 13.0) + 0.2 * noise(q * 31.0) + 0.35 * min(fromCut * 1.6, 1.0);
    if (grain < burn) discard;
    fire = 0.8 * (1.0 - smoothstep(0.0, 0.07, grain - burn));
  }
  vec3 N = normalize(n), V = normalize(eye - w), H = normalize(V + normalize(vec3(0.25, 0.8, 0.55)));
  if (mode == 3) {
    float d = solidAt(q);
    if (d > 0.0) discard;
    // hottest at the skin, where the blade went in; streaks along the inside
    float t = heat * (0.42 + 0.75 * exp(d * 26.0) + 0.10 * sin(q.x * 40.0 + 5.0 * sin(q.y * 9.0 + q.z * 14.0)));
    vec3 c = color * (0.16 + 0.22 * max(dot(N, normalize(vec3(0.25, 0.8, 0.55))), 0.0)) + glowing(t + fire);
    o = vec4(c * mirror(), 1.0);
    return;
  }
  if (mode == 2) {
    o = vec4(mix(light, color, smoothstep(0.15, 0.85, abs(dot(N, V)))) * mirror(), 1.0);
    return;
  }
  vec3 a = abs(q);
  float open = mix(0.16, 1.0, smoothstep(0.405, 0.455, max(a.x, max(a.y, a.z))));
  if (mode == 1) open = 1.0;
  float dif = 0.34 + 0.5 * max(dot(N, normalize(vec3(0.25, 0.8, 0.55))), 0.0) + 0.22 * max(N.z, 0.0);
  float rim = pow(1.0 - max(dot(N, V), 0.0), 3.0);
  float sky = smoothstep(-0.1, 0.9, reflect(-V, N).y);
  vec3 c = color * dif * open;
  c += (color * 0.7 + 0.12) * (0.55 * rim + 0.22 * sky) * open + vec3(0.55) * pow(max(dot(N, H), 0.0), 48.0) * open;
  c += mode == 1 ? light * exp(-16.0 * length(q - lamp)) : (color * 0.8 + 0.08) * exp(-7.0 * length(q - lamp));
  if (heat > 0.0) c += glowing(heat * exp(-fromCut * 20.0));
  if (fire > 0.0) c += glowing(fire);
  o = vec4(mix(c, fogColor, fog) * mirror(), 1.0);
})";
// the light round a blade: a closed hull (cylinder) is drawn only to cover the pixels; the brightness comes from how near the sight line passes
// to the blade a..b, so it fades smoothly at every angle, end-on too. the hull's front and back each give half (additive): no culling needed,
// and what stands inside the glow is half lit. reach = where it ends (the hull must contain that), size = width, peak = brightness at the core.
const char *kHaloFs = "#version 460 core" MIRROR_GLSL R"(
in vec3 n;
uniform vec3 eye, a, b, color;
uniform float reach, size, peak;
out vec4 o;
void main() {
  vec3 d = normalize(w - eye), v = b - a, e = eye - a;
  float dv = dot(d, v), de = dot(d, e), s = clamp((dot(v, e) - dv * de) / max(dot(v, v) - dv * dv, 1e-6), 0.0, 1.0);
  float r = length(e + d * max(s * dv - de, 0.0) - v * s), x = min(r / reach, 1.0), k = r / size;
  float g = (1.0 - x * x) * (1.0 - x * x) / (1.0 / peak + k * k / 2.4);
  float grain = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715)))) - 0.5;  // breaks up 8-bit steps in the dim part
  o = vec4(max(color * 0.5 * g * mirror() + grain * step(x, 0.999) / 255.0, 0.0), 1.0);
})";
const char *kLineVs = R"(#version 460 core
layout(location = 0) in vec3 pos;
layout(location = 1) in vec3 col;
uniform mat4 vp;
out vec3 c, w;
void main() { c = col; w = pos; gl_Position = vp * vec4(pos, 1.0); })";
const char *kLineFs = "#version 460 core" MIRROR_GLSL R"(
in vec3 c;
out vec4 o;
void main() { o = vec4(c * mirror(), 1.0); })";

const char *kTextVs = R"(#version 460 core
layout(location = 0) in vec3 pos;
layout(location = 1) in vec2 uv;
layout(location = 2) in vec3 col;
uniform mat4 vp;
out vec2 t;
out vec3 c;
void main() { t = uv; c = col; gl_Position = vp * vec4(pos, 1.0); })";
const char *kTextFs = R"(#version 460 core
in vec2 t;
in vec3 c;
uniform sampler2D atlas;
out vec4 o;
void main() { o = vec4(c, texture(atlas, t).r); })";

const char *kBgVs = R"(#version 460 core
uniform mat4 vp;
out vec3 dir, wp;
void main() {
  wp = vec3(0.0);
  vec2 ndc = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2) * 2.0 - 1.0;
  mat4 inv = inverse(vp);
  vec4 a = inv * vec4(ndc, -1.0, 1.0), b = inv * vec4(ndc, 1.0, 1.0);
  dir = b.xyz / b.w - a.xyz / a.w;
  gl_Position = vec4(ndc, 1.0, 1.0);
})";
// The catwalk's deck: the same fragment shader looked up along the reflected sight line (deck = 1), so the floor mirrors the sky.
const char *kDeckVs = R"(#version 460 core
layout(location = 0) in vec3 pos;
uniform mat4 vp;
uniform vec3 eye;
out vec3 dir, wp;
void main() { wp = pos; dir = vec3(pos.x - eye.x, eye.y - pos.y, pos.z - eye.z); gl_Position = vp * vec4(pos, 1.0); })";
// Neon rings of polygons rushing at the viewer, and (as the song builds, on the harder levels) a kaleidoscoped Julia
// set drawn as glowing filaments. Everything scales with E, the song's energy arc: quiet, building, quiet again.
const char *kBgFs = R"(#version 460 core
in vec3 dir, wp;
out vec4 o;
uniform float deck, halfW, phase, mono;
uniform float ringK, over, strips;  // Options EFFECTS (fxLow, fxOver): rings and spokes, saturation past 8, the deck's edge lights
uniform float t, E, bass, mid, high, beat, hue, fracW, quality, geo;
uniform int sides, layers;
uniform vec4 ringAt[12];  // per ring: turn, radius, line strength. the same for every pixel, so worked out once in skyUniforms (12 of them per pixel cost 13 ms of a frame)
uniform vec3 ringCol[12];
vec3 pal(float h) { return pow(0.5 + 0.5 * cos(6.2831853 * (h + vec3(0.0, 0.33, 0.67))), vec3(1.6)); }
vec2 rot(vec2 p, float a) { float c = cos(a), s = sin(a); return vec2(c * p.x - s * p.y, s * p.x + c * p.y); }
void main() {
  vec3 d = normalize(dir);
  // brushed metal: the mirror image wavers a little, more across than along
  if (deck > 0.5) d.xy += vec2(0.003 * sin(wp.z * 6.0 + 2.0 * sin(wp.x * 3.0)), 0.0015 * sin(wp.z * 17.0));
  vec2 p = d.xy / max(-d.z, 0.3);
  vec3 col = vec3(0.008, 0.01, 0.022) + pal(hue) * 0.03 * (0.4 + E);
  if (layers > 0) {
    // a polygon's distance: the angle within one side. turning the ring only shifts the angle, so one atan serves them all
    float turns = (atan(p.x, p.y) + 3.14159265) * float(sides) / 6.2831853, side = 6.2831853 / float(sides), len = length(p);
    for (int i = 0; i < layers; i++) {
      float u = turns - ringAt[i].x;
      col += ringCol[i] * (ringAt[i].z / (abs(cos((u - floor(u + 0.5)) * side) * len - ringAt[i].y) + 0.004));
    }
  }
  float spokes = smoothstep(0.35, 0.8, E) * geo * ringK;
  if (spokes > 0.0) {
    float a = atan(p.y, p.x), r = length(p);
    float s = abs(sin(a * float(sides) * 0.5 + t * 0.15));
    col += pal(hue + 0.5) * (0.0035 / (s * r + 0.012)) * exp(-r * 0.9) * spokes * (0.5 + mid);
  }
  if (fracW > 0.0) {
    vec2 q = rot(p, t * 0.04);
    float a = atan(q.y, q.x), r = length(q), k = 6.2831853 / float(sides + 2);
    a = abs(mod(a, k) - k * 0.5);
    q = r * vec2(cos(a), sin(a));
    vec2 z = q * (1.1 + 1.0 * (1.0 - E));
    float ang = t * 0.06 + bass * 0.25;
    vec2 c = 0.7885 * vec2(cos(ang), sin(ang));
    float trap = 1e9, it = 0.0;
    int n = quality > 1.5 ? 48 : 22;
    for (int i = 0; i < 48; i++) {
      if (i >= n) break;
      z = vec2(z.x * z.x - z.y * z.y, 2.0 * z.x * z.y) + c;
      trap = min(trap, abs(length(z) - 0.75 - 0.15 * sin(t * 0.5)));
      if (dot(z, z) > 16.0) break;
      it += 1.0;
    }
    float g = 0.012 / (trap + 0.012);
    col += pal(hue + it * 0.035 + 0.3 * high) * g * fracW * (0.1 + 0.5 * E + 0.3 * beat * bass);
  }
  col *= 1.0 - 0.3 * clamp(length(p) * 0.35, 0.0, 1.0);
  if (over > 0.0) {
    // richer and brighter, but the peaks are held down by scaling all three channels together: left alone they clip to white and hide the blocks
    col = max(mix(vec3(dot(col, vec3(0.3, 0.59, 0.11))), col, 1.0 + 0.6 * over), 0.0) * (1.0 + 0.4 * over);
    float m = max(col.r, max(col.g, col.b)), top = mix(2.0, 0.95, over);
    if (m > 0.5) col *= (0.5 + (top - 0.5) * (1.0 - exp(-(m - 0.5) / (top - 0.5)))) / m;
  }
  if (deck > 0.5) {
    // reflectance as in kMirror; then a light strip along each edge with a pulse that runs to the player once a beat
    col = vec3(0.010, 0.012, 0.018) + col * mix(0.32, 0.85, pow(1.0 - clamp(d.y, 0.0, 1.0), 3.0));
    float e = halfW - abs(wp.x), aa = fwidth(e) + 1e-4, far = exp(wp.z * 0.03);
    float strip = smoothstep(0.015 - aa, 0.015 + aa, e) * (1.0 - smoothstep(0.055 - aa, 0.055 + aa, e));
    float run = pow(0.5 + 0.5 * cos(6.2831853 * (wp.z / 9.0 - phase)), 6.0);
    vec3 neon = mix(pal(hue + 0.1), vec3(0.6), mono);
    col += neon * (strip * (0.55 + 1.3 * run) + 0.10 * exp(-max(e, 0.0) * 9.0) * (0.5 + run)) * (0.25 + 0.75 * far) * strips;
  }
  o = vec4(col, 1.0);
})";
const char *kPostVs = R"(#version 460 core
out vec2 uv;
void main() {
  uv = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);
  gl_Position = vec4(uv * 2.0 - 1.0, 0.0, 1.0);
})";
// Dual-filter downsample; the first pass keeps only what is brighter than the threshold.
const char *kDownFs = R"(#version 460 core
in vec2 uv;
out vec4 o;
uniform sampler2D src;
uniform vec2 texel;
uniform float threshold;
vec3 bright(vec3 c) {
  float m = max(c.r, max(c.g, c.b));
  float w = clamp((m - threshold) / max(m, 1e-4), 0.0, 1.0);
  return c * w;
}
vec3 tap(vec2 p) { vec3 c = texture(src, p).rgb; return threshold > 0.0 ? bright(c) : c; }
void main() {
  vec3 c = tap(uv) * 4.0;
  c += tap(uv + texel * vec2(-1, -1)) + tap(uv + texel * vec2(1, -1)) + tap(uv + texel * vec2(-1, 1)) + tap(uv + texel * vec2(1, 1));
  o = vec4(c / 8.0, 1.0);
})";
const char *kUpFs = R"(#version 460 core
in vec2 uv;
out vec4 o;
uniform sampler2D src;
uniform vec2 texel;
void main() {
  vec3 c = texture(src, uv + texel * vec2(-1, 0)).rgb + texture(src, uv + texel * vec2(1, 0)).rgb + texture(src, uv + texel * vec2(0, -1)).rgb + texture(src, uv + texel * vec2(0, 1)).rgb;
  c += 2.0 * (texture(src, uv + texel * vec2(-0.5, -0.5)).rgb + texture(src, uv + texel * vec2(0.5, -0.5)).rgb + texture(src, uv + texel * vec2(-0.5, 0.5)).rgb + texture(src, uv + texel * vec2(0.5, 0.5)).rgb);
  o = vec4(c / 12.0, 1.0);
})";
const char *kCompFs = R"(#version 460 core
in vec2 uv;
out vec4 o;
uniform sampler2D scene, bloom;
uniform float strength;
vec3 shoulder(vec3 x) { return mix(x, 0.8 + 0.2 * tanh((x - 0.8) / 0.2), step(0.8, x)); }
float luma(vec3 c) { return dot(c, vec3(0.3, 0.59, 0.11)); }
// tone map, with FXAA in the same pass: neighbours are compared and averaged AFTER the shoulder, or a bright blade would still have hard steps
void main() {
  vec3 glow = texture(bloom, uv).rgb * strength;
  vec2 px = 1.0 / vec2(textureSize(scene, 0));
  #define AT(d) shoulder(texture(scene, uv + (d) * px).rgb + glow)
  vec3 m = AT(vec2(0.0));
  float a = luma(AT(vec2(-1, -1))), b = luma(AT(vec2(1, -1))), c = luma(AT(vec2(-1, 1))), d = luma(AT(vec2(1, 1))), l = luma(m);
  float lo = min(l, min(min(a, b), min(c, d))), hi = max(l, max(max(a, b), max(c, d)));
  if (hi - lo > max(0.04, hi * 0.125)) {
    vec2 dir = vec2(c + d - a - b, a + c - b - d);  // along the edge
    dir = clamp(dir / (min(abs(dir.x), abs(dir.y)) + max((a + b + c + d) * 0.03125, 0.0078)), -4.0, 4.0);  // longer runs smear small text
    vec3 near = 0.5 * (AT(dir * -0.1667) + AT(dir * 0.1667)), wide = 0.5 * near + 0.25 * (AT(dir * -0.5) + AT(dir * 0.5));
    float w = luma(wide);
    m = w < lo || w > hi ? near : wide;
  }
  o = vec4(m, 1.0);
})";

const char *kArtFs = R"(#version 460 core
in vec2 t;
in vec3 c;
uniform sampler2D atlas;
out vec4 o;
void main() { o = vec4(texture(atlas, t).rgb * c, 1.0); })";

// compile one shader; compile errors go to stderr only (no abort): a bad shader renders black, check the console log.
unsigned compile(unsigned type, const char *src) {
  const unsigned s = glCreateShader(type);
  glShaderSource(s, 1, &src, nullptr);
  glCompileShader(s);
  int ok = 0;
  glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
  if (!ok) {
    char log[512];
    glGetShaderInfoLog(s, sizeof log, nullptr, log);
    std::fprintf(stderr, "shader: %s\n", log);
  }
  return s;
}
// link vs+fs into a program. shaders are not deleted (process lifetime).
unsigned program(const char *vs, const char *fs) {
  const unsigned p = glCreateProgram();
  glAttachShader(p, compile(GL_VERTEX_SHADER, vs));
  glAttachShader(p, compile(GL_FRAGMENT_SHADER, fs));
  glLinkProgram(p);
  return p;
}

// all GL objects the renderer owns, created once by initGfx(); uniform locations cached for the solid/line/text programs.
struct Gfx {
  unsigned solid, block, halo, line, cubeVao, lineVao, lineVbo, triVao, cylVao, textProg, artProg, textVao, textVbo, atlas, artTex, bgProg, deckProg, downProg, upProg, compProg, emptyVao, fxVao, fxVbo;
  int vp, model, color, lit, fog, fogColor, lineVp, textVp, mir, lineMir;
  int bVp, bModel, bColor, bFog, bFogColor, bEye, bLamp, bMir, bLight, bMode, bCut, bHeat, bBurn, bEmber, bShape, bCapU, bCapV;
  int hVp, hModel, hEye, hA, hB, hColor, hReach, hSize, hPeak, hMir;
} gfx;

// block models (makeBlocks): body and the glowing arrow per model, dot and line shared. the arrows point up (+y) in the unit block.
struct Mesh {
  unsigned vao = 0;
  int verts = 0;
};
constexpr int kModels = 3;
struct BlockMeshes {
  Mesh body[kModels], arrow[kModels], dot, bar;
  Mesh far[kModels];        // bodies with fewer triangles: distant blocks and reflections (kFarBlock)
  Mesh whole[kModels], cap;  // bodies with their back side, for slices that tumble; the quad for the cut face
} blocks;

// saber models (makeSabers), after CLASSIC which is plain cylinders. metal, spark (glowing parts of the hilt): metres, z from the hand toward
// the tip. blade: z 0..1, stretched from `start` to the tip. glowFrom, shell, peak: where the glow round it begins (z), its size, its brightness at the core.
struct SaberMesh {
  Mesh metal, spark, blade;
  float start, glowFrom, shell, peak;
};
constexpr int kSaberModels = 3;
SaberMesh saberMeshes[kSaberModels];

constexpr size_t kTextBytes = 1 << 20, kFxBytes = 2 << 20;

// vertex layout shared by meshes: location 0 pos(vec3), 1 normal/colour(vec3), stride 24 bytes, one buffer.
void attribs(unsigned vao, unsigned vbo) {
  glVertexArrayVertexBuffer(vao, 0, vbo, 0, 24);
  for (int a = 0; a < 2; a++) {
    glEnableVertexArrayAttrib(vao, a);
    glVertexArrayAttribFormat(vao, a, 3, GL_FLOAT, GL_FALSE, a * 12);
    glVertexArrayAttribBinding(vao, a, 0);
  }
}

using Pt = std::pair<float, float>;

// smoothstep of x clamped to 0..1.
float smoothUnit(float x) {
  x = std::clamp(x, 0.0f, 1.0f);
  return x * x * (3 - 2 * x);
}

// triangle soup (pos, normal) for the block models, in the unit block (-0.5..0.5). normals are given, winding is irrelevant (no culling).
struct Builder {
  std::vector<float> v;
  float face[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};  // where local x, y, z go
  // aims local +z at side f of the cube: 0 front (+z), 1 right, 2 left, 3 top, 4 bottom, 5 back. blocks in flight leave the back out (5 sides): nobody sees it.
  void aim(int f) {
    static const float z[6][3] = {{0, 0, 1}, {1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, -1}}, x[6][3] = {{1, 0, 0}, {0, 0, -1}, {0, 0, 1}, {1, 0, 0}, {1, 0, 0}, {-1, 0, 0}};
    for (int k = 0; k < 3; k++) face[0][k] = x[f][k], face[2][k] = z[f][k];
    for (int k = 0; k < 3; k++) face[1][k] = z[f][(k + 1) % 3] * x[f][(k + 2) % 3] - z[f][(k + 2) % 3] * x[f][(k + 1) % 3];
  }
  void vert(const float p[3], const float n[3]) {
    for (const float *a : {p, n})
      for (int k = 0; k < 3; k++) v.push_back(a[0] * face[0][k] + a[1] * face[1][k] + a[2] * face[2][k]);
  }
  void quad(const float p[4][3], const float n[4][3]) {
    for (int i : {0, 1, 2, 0, 2, 3}) vert(p[i], n[i]);
  }
  // a cube of half side h with edges rounded to radius r.
  void roundCube(float h, float r, int sides, int seg = 3) {
    std::vector<float> g;  // grid steps along a side: the rounded ends in equal angles, one flat span between
    for (int i = seg; i >= 0; i--) g.push_back(-(h - r) - r * std::tan(0.7853982f * i / seg));
    for (int i = 0; i <= seg; i++) g.push_back(h - r + r * std::tan(0.7853982f * i / seg));
    for (int f = 0; f < sides; f++) {
      aim(f);
      for (size_t i = 0; i + 1 < g.size(); i++)
        for (size_t j = 0; j + 1 < g.size(); j++) {
          const float c[4][2] = {{g[i], g[j]}, {g[i + 1], g[j]}, {g[i + 1], g[j + 1]}, {g[i], g[j + 1]}};
          float p[4][3], n[4][3];
          for (int k = 0; k < 4; k++) {
            const float in[3] = {std::clamp(c[k][0], r - h, h - r), std::clamp(c[k][1], r - h, h - r), h - r}, d[3] = {c[k][0] - in[0], c[k][1] - in[1], r};
            const float l = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
            for (int a = 0; a < 3; a++) n[k][a] = d[a] / l, p[k][a] = in[a] + r * n[k][a];
          }
          quad(p, n);
        }
    }
    aim(0);
  }
  // a CONVEX outline raised from z0 to z1 with its top edge bevelled by b. shallow corners (arcs) are smooth shaded, sharp ones stay sharp.
  void plate(std::vector<Pt> o, float z0, float z1, float b) {
    const int n = (int)o.size();
    float area = 0;
    for (int i = 0; i < n; i++) area += o[i].first * o[(i + 1) % n].second - o[(i + 1) % n].first * o[i].second;
    if (area < 0) std::reverse(o.begin(), o.end());
    std::vector<Pt> e(n), in(n);  // outward normal of the edge i -> i+1; the inset corner
    for (int i = 0; i < n; i++) {
      const float dx = o[(i + 1) % n].first - o[i].first, dy = o[(i + 1) % n].second - o[i].second, l = std::sqrt(dx * dx + dy * dy);
      e[i] = {dy / l, -dx / l};
    }
    for (int i = 0; i < n; i++) {
      const Pt &a = e[(i + n - 1) % n], &c = e[i];
      const float k = b / (1 + a.first * c.first + a.second * c.second);
      in[i] = {o[i].first - (a.first + c.first) * k, o[i].second - (a.second + c.second) * k};
    }
    auto normal = [&](int corner, int edge) {
      const Pt &a = e[(corner + n - 1) % n], &c = e[corner];
      if (a.first * c.first + a.second * c.second < 0.8f) return e[edge];
      const float x = a.first + c.first, y = a.second + c.second, l = std::sqrt(x * x + y * y);
      return Pt{x / l, y / l};
    };
    const float up[3] = {0, 0, 1};
    for (int i = 0; i < n; i++) {
      const int j = (i + 1) % n;
      if (i && j) {
        const float t[3][3] = {{in[0].first, in[0].second, z1}, {in[i].first, in[i].second, z1}, {in[j].first, in[j].second, z1}};
        for (const auto &p : t) vert(p, up);
      }
      const Pt a = normal(i, i), c = normal(j, i);
      const float s = 0.7071f, bev[4][3] = {{a.first * s, a.second * s, s}, {c.first * s, c.second * s, s}, {c.first * s, c.second * s, s}, {a.first * s, a.second * s, s}};
      const float wall[4][3] = {{a.first, a.second, 0}, {c.first, c.second, 0}, {c.first, c.second, 0}, {a.first, a.second, 0}};
      const float pb[4][3] = {{o[i].first, o[i].second, z1 - b}, {o[j].first, o[j].second, z1 - b}, {in[j].first, in[j].second, z1}, {in[i].first, in[i].second, z1}};
      const float pw[4][3] = {{o[i].first, o[i].second, z0}, {o[j].first, o[j].second, z0}, {o[j].first, o[j].second, z1 - b}, {o[i].first, o[i].second, z1 - b}};
      quad(pb, bev), quad(pw, wall);
    }
  }
  // turns an outline of (z, radius) round the z axis. sides 4 = square, many = round. smooth: rounded shading round the axis.
  void lathe(const std::vector<Pt> &o, int sides, bool smooth) {
    for (size_t i = 0; i + 1 < o.size(); i++) {
      const float dz = o[i + 1].first - o[i].first, dr = o[i + 1].second - o[i].second, l = std::sqrt(dz * dz + dr * dr);
      if (l < 1e-7f) continue;
      for (int k = 0; k < sides; k++) {
        const float a0 = 6.2831853f * (k + 0.5f) / sides, a1 = 6.2831853f * (k + 1.5f) / sides, am = (a0 + a1) / 2;
        const float n0 = smooth ? a0 : am, n1 = smooth ? a1 : am, nr = dz / l, nz = -dr / l;
        const float p[4][3] = {{o[i].second * std::cos(a0), o[i].second * std::sin(a0), o[i].first}, {o[i].second * std::cos(a1), o[i].second * std::sin(a1), o[i].first},
                               {o[i + 1].second * std::cos(a1), o[i + 1].second * std::sin(a1), o[i + 1].first}, {o[i + 1].second * std::cos(a0), o[i + 1].second * std::sin(a0), o[i + 1].first}};
        const float n[4][3] = {{nr * std::cos(n0), nr * std::sin(n0), nz}, {nr * std::cos(n1), nr * std::sin(n1), nz}, {nr * std::cos(n1), nr * std::sin(n1), nz}, {nr * std::cos(n0), nr * std::sin(n0), nz}};
        quad(p, n);
      }
    }
  }
  // a round tube along a path, radius per point; the cross-section frame is carried along so it never twists.
  void tube(const std::vector<game::Vec3> &path, const std::vector<float> &radius, int sides) {
    const int n = (int)path.size();
    float u[3] = {0, 0, 0};
    std::vector<float> ring((size_t)n * sides * 6);
    for (int i = 0; i < n; i++) {
      const game::Vec3 &a = path[std::max(0, i - 1)], &b = path[std::min(n - 1, i + 1)];
      float t[3] = {b.x - a.x, b.y - a.y, b.z - a.z};
      const float l = std::sqrt(t[0] * t[0] + t[1] * t[1] + t[2] * t[2]);
      for (float &x : t) x /= l;
      if (!i) u[std::fabs(t[0]) < 0.7f ? 0 : 1] = 1;
      const float d = u[0] * t[0] + u[1] * t[1] + u[2] * t[2];
      for (int k = 0; k < 3; k++) u[k] -= d * t[k];
      const float ul = std::sqrt(u[0] * u[0] + u[1] * u[1] + u[2] * u[2]);
      for (float &x : u) x /= ul;
      const float w[3] = {t[1] * u[2] - t[2] * u[1], t[2] * u[0] - t[0] * u[2], t[0] * u[1] - t[1] * u[0]}, at[3] = {path[i].x, path[i].y, path[i].z};
      for (int k = 0; k < sides; k++) {
        const float c = std::cos(6.2831853f * k / sides), q = std::sin(6.2831853f * k / sides);
        float *o = &ring[(size_t)(i * sides + k) * 6];
        for (int x = 0; x < 3; x++) o[3 + x] = u[x] * c + w[x] * q, o[x] = at[x] + radius[i] * o[3 + x];
      }
    }
    for (int i = 0; i + 1 < n; i++)
      for (int k = 0; k < sides; k++)
        for (const auto &c : {std::pair<int, int>{i, k}, {i, k + 1}, {i + 1, k + 1}, {i, k}, {i + 1, k + 1}, {i + 1, k}}) {
          const float *o = &ring[(size_t)(c.first * sides + c.second % sides) * 6];
          vert(o, o + 3);
        }
  }
  Mesh mesh() {
    Mesh m;
    m.verts = (int)v.size() / 6;
    unsigned vbo;
    glCreateBuffers(1, &vbo);
    glNamedBufferStorage(vbo, v.size() * 4, v.data(), 0);
    glCreateVertexArrays(1, &m.vao);
    attribs(m.vao, vbo);
    v.clear();
    return m;
  }
};

// the block models: 0 CLASSIC rounded cube, 1 DISCS half discs along every edge over a sunken core, 2 FACETS bevelled corner plates with
// V channels between. every side looks the same after a quarter turn, so a block may be rolled to its cut direction.
void makeBlocks() {
  Builder b;
  auto turned = [](std::vector<Pt> o, int quarter) {
    for (Pt &p : o)
      for (int i = 0; i < quarter; i++) p = {-p.second, p.first};
    return o;
  };
  auto half = [](int n) {
    std::vector<Pt> o;
    for (int i = 0; i <= n; i++) o.push_back({0.32f * std::cos(3.14159265f * i / n), 0.5f - 0.32f * std::sin(3.14159265f * i / n)});
    return o;
  };
  // ! solidAt() in kBlockFs describes the same solids, to fill in a cut: change both
  auto body = [&](int model, int sides, bool rough = false) {
    if (model == 0) b.roundCube(0.5f, 0.11f, sides, rough ? 2 : 3);
    else b.roundCube(0.4f, 0.04f, sides, rough ? 1 : 3);
    for (int f = 0; model && f < sides; f++) {
      b.aim(f);
      for (int k = 0; k < 4; k++) {
        if (model == 1) b.plate(turned(half(rough ? 6 : 12), k), 0.36f, 0.5f, 0.018f);
        else b.plate(turned({{0.5f, 0.5f}, {0.21f, 0.5f}, {0.045f, 0.14f}, {0.14f, 0.045f}, {0.5f, 0.21f}}, k), 0.36f, 0.5f, 0.035f);
      }
      if (model == 2) b.plate({{0.075f, 0}, {0, 0.075f}, {-0.075f, 0}, {0, -0.075f}}, 0.36f, 0.48f, 0.02f);
    }
    b.aim(0);
    return b.mesh();
  };
  for (int m = 0; m < kModels; m++) blocks.body[m] = body(m, 5), blocks.whole[m] = body(m, 6), blocks.far[m] = body(m, 5, true);
  const float corner[4][3] = {{-1, -1, 0}, {1, -1, 0}, {1, 1, 0}, {-1, 1, 0}}, ahead[4][3] = {{0, 0, 1}, {0, 0, 1}, {0, 0, 1}, {0, 0, 1}};
  b.quad(corner, ahead);
  blocks.cap = b.mesh();

  b.plate({{-0.39f, -0.38f}, {0.39f, -0.38f}, {0.39f, -0.33f}, {0.05f, -0.13f}, {-0.05f, -0.13f}, {-0.39f, -0.33f}}, 0.49f, 0.515f, 0.01f);
  blocks.arrow[0] = b.mesh();

  // the half discs stand in front of this and cut it to its curved shape
  b.plate({{-0.30f, -0.48f}, {0.30f, -0.48f}, {0.43f, -0.34f}, {0, 0.05f}, {-0.43f, -0.34f}}, 0.39f, 0.45f, 0.01f);  // no white in the far corners: they read as dots
  blocks.arrow[1] = b.mesh();

  for (float side : {-1.0f, 1.0f}) {
    // a slanted pill from (.32,-.38) to (.15,-.09): the pair leans together toward the cut
    const float ax = 0.32f, ay = -0.38f, dx = -0.506f, dy = 0.863f, len = 0.336f, r = 0.078f, c = 0.04f;
    std::vector<Pt> o;
    for (const auto &q : {Pt{0, r - c}, Pt{c, r}, Pt{len - c, r}, Pt{len, r - c}, Pt{len, c - r}, Pt{len - c, -r}, Pt{c, -r}, Pt{0, c - r}})
      o.push_back({side * (ax + dx * q.first - dy * q.second), ay + dy * q.first + dx * q.second});
    b.plate(o, 0.48f, 0.515f, 0.01f);
  }
  blocks.arrow[2] = b.mesh();

  std::vector<Pt> disc;
  for (int i = 0; i < 24; i++) disc.push_back({0.16f * std::cos(6.2831853f * i / 24), 0.16f * std::sin(6.2831853f * i / 24)});
  b.plate(disc, 0.39f, 0.515f, 0.01f);
  blocks.dot = b.mesh();
  b.plate({{-0.03f, -0.4f}, {0.03f, -0.4f}, {0.06f, -0.37f}, {0.06f, 0.37f}, {0.03f, 0.4f}, {-0.03f, 0.4f}, {-0.06f, 0.37f}, {-0.06f, -0.37f}}, 0.39f, 0.515f, 0.01f);
  blocks.bar = b.mesh();
}

// the saber models: 0 SPIRE needle blade out of a stepped cone, square guard, ribbed grip; 1 HELIX four braided strands that open into a cage
// round a glowing orb, triskele pommel; 2 HEX wide blade, the hilt breaking up into honeycomb tiles at both ends.
void makeSabers() {
  Builder b;
  const float pi2 = 6.2831853f;
  auto ball = [](float z, float r) {
    std::vector<Pt> o;
    for (int i = 0; i <= 10; i++) o.push_back({z - r * std::cos(0.31415927f * i), r * std::sin(0.31415927f * i)});
    return o;
  };
  {
    SaberMesh &m = saberMeshes[0];
    m.start = 0.38f, m.glowFrom = 0.17f, m.shell = 0.75f, m.peak = 2.4f;
    std::vector<Pt> grip = {{-0.062f, 0.0f}, {-0.062f, 0.026f}, {-0.05f, 0.031f}, {-0.044f, 0.024f}};
    for (int i = 0; i < 9; i++) {  // ribs, each flaring toward the guard; the grip widens a little on the way
      const float z = -0.04f + i * 0.016f, r = 0.019f + 0.0009f * i;
      grip.push_back({z, r}), grip.push_back({z + 0.013f, r + 0.0045f}), grip.push_back({z + 0.0135f, r});
    }
    grip.push_back({0.108f, 0.027f}), grip.push_back({0.112f, 0.0f});
    b.lathe(grip, 8, false);
    b.lathe({{0.110f, 0.045f}, {0.110f, 0.078f}, {0.116f, 0.084f}, {0.124f, 0.078f}, {0.124f, 0.045f}, {0.110f, 0.045f}}, 4, false);
    for (int k = 0; k < 4; k++) {  // spokes that carry the guard
      const float a = pi2 * (k + 0.5f) / 4;
      b.tube({{0.015f * std::cos(a), 0.015f * std::sin(a), 0.108f}, {0.075f * std::cos(a), 0.075f * std::sin(a), 0.117f}}, {0.006f, 0.006f}, 4);
    }
    m.metal = b.mesh();
    b.lathe({{-0.0635f, 0.0f}, {-0.0635f, 0.013f}, {-0.061f, 0.013f}}, 12, false);
    b.lathe({{0.125f, 0.058f}, {0.1265f, 0.062f}, {0.125f, 0.068f}}, 4, false);
    std::vector<Pt> cone;
    for (int i = 0; i < 16; i++) {  // steps that shrink fast at first, then run out into the blade
      const float u = i / 16.0f, v = (i + 1) / 16.0f, r = 0.008f + 0.034f * std::pow(1 - u, 2.6f);
      const float z0 = 0.128f + 0.252f * std::pow(u, 1.35f), z1 = 0.128f + 0.252f * std::pow(v, 1.35f);
      cone.push_back({z0, r}), cone.push_back({z0 + (z1 - z0) * 0.8f, r * 0.86f}), cone.push_back({z1, r * 0.8f});
    }
    b.lathe(cone, 8, false);
    m.spark = b.mesh();
    b.lathe({{0, 0.0075f}, {0.97f, 0.0065f}, {1, 0}}, 12, true);
    m.blade = b.mesh();
  }
  {
    SaberMesh &m = saberMeshes[1];
    m.start = 0.30f, m.glowFrom = 0.25f, m.shell = 1.25f, m.peak = 0.6f;  // dim at the core, so the strands stay apart
    // one strand: angle runs on from the cage into the braid, so the two meshes meet
    constexpr int kStrands = 4;
    const float cage0 = 0.115f, braidR = 0.021f, cageTurn = 0.55f;
    for (int k = 0; k < kStrands; k++) {
      std::vector<game::Vec3> path;
      std::vector<float> rad;
      for (int i = 0; i <= 24; i++) {
        const float u = i / 24.0f, sw = std::sin(3.14159265f * std::pow(u, 0.8f)), sn = sw * sw, r = 0.016f + (braidR - 0.016f) * u + 0.040f * sn, a = pi2 * ((float)k / kStrands + cageTurn * (u - 1));
        path.push_back({r * std::cos(a), r * std::sin(a), cage0 + (m.start - cage0) * u});
        rad.push_back(0.0115f - 0.0035f * u);
      }
      b.tube(path, rad, 8);
    }
    b.lathe({{-0.022f, 0.012f}, {-0.01f, 0.0145f}, {0.06f, 0.0155f}, {0.10f, 0.020f}, {0.122f, 0.029f}, {0.130f, 0.026f}, {0.124f, 0.0f}}, 16, true);
    std::vector<game::Vec3> ring;
    for (int i = 0; i <= 28; i++) ring.push_back({0.030f * std::sin(pi2 * i / 28), 0, -0.050f + 0.030f * std::cos(pi2 * i / 28)});
    b.tube(ring, std::vector<float>(ring.size(), 0.0085f), 8);
    m.metal = b.mesh();
    b.lathe(ball(0.195f, 0.019f), 16, true);
    for (int k = 0; k < 3; k++) {  // three spirals that meet in the middle of the pommel
      const float at = pi2 * k / 3, cx = 0.0118f * std::sin(at), cz = -0.050f + 0.0118f * std::cos(at);
      std::vector<game::Vec3> spiral;
      for (int i = 0; i <= 30; i++) {
        const float u = i / 30.0f, r = 0.0012f + 0.0098f * u, a = at + 3.14159265f - pi2 * 1.75f * (1 - u);
        spiral.push_back({cx + r * std::sin(a), 0, cz + r * std::cos(a)});
      }
      b.tube(spiral, std::vector<float>(spiral.size(), 0.0017f), 5);
    }
    m.spark = b.mesh();
    for (int k = 0; k < kStrands; k++) {
      std::vector<game::Vec3> path;
      std::vector<float> rad;
      for (int i = 0; i <= 72; i++) {
        const float u = i / 72.0f, close = 1 - 0.75f * smoothUnit((u - 0.88f) / 0.12f), a = pi2 * ((float)k / kStrands + 3.0f * u);
        path.push_back({braidR * close * std::cos(a), braidR * close * std::sin(a), u});
        rad.push_back((0.0082f) * (0.35f + 0.65f * close));
      }
      b.tube(path, rad, 7);
    }
    m.blade = b.mesh();
  }
  {
    SaberMesh &m = saberMeshes[2];
    m.start = 0.165f, m.glowFrom = 0.135f, m.shell = 1.4f, m.peak = 2.0f;
    uint32_t seed = 77;
    auto rnd = [&] { seed ^= seed << 13, seed ^= seed >> 17, seed ^= seed << 5; return (seed & 0xffff) / 65535.0f; };
    // one six-sided tile lying on the hilt's surface at angle a, height z, radius r, `size` across the corners
    auto tile = [&](float a, float z, float r, float size) {
      std::vector<Pt> o;
      for (int i = 0; i < 6; i++) o.push_back({size * std::cos(pi2 * (i + 0.5f) / 6), size * std::sin(pi2 * (i + 0.5f) / 6)});
      Builder t;
      t.plate(o, r - 0.004f, r + 0.001f, 0.0012f);
      const float c = std::cos(a), q = std::sin(a);  // local x round the hilt, y along it, z outward
      for (size_t i = 0; i < t.v.size(); i += 6) {
        const float *v = &t.v[i];
        const float p[3] = {-q * v[0] + c * v[2], c * v[0] + q * v[2], z + v[1]}, n[3] = {-q * v[3] + c * v[5], c * v[3] + q * v[5], v[4]};
        b.vert(p, n);
      }
    };
    constexpr int kRound = 12;
    const float rowStep = 0.0128f;
    b.lathe({{0.022f, 0.0f}, {0.022f, 0.0265f}, {0.150f, 0.0275f}, {0.156f, 0.024f}}, 24, true);
    for (int row = 0; row < 8; row++)  // whole under the hand, thinner and looser toward the end
      for (int k = 0; k < kRound; k++) {
        const float loose = row / 7.0f;
        if (rnd() < loose * loose * 0.75f) continue;
        tile(pi2 * (k + 0.5f * (row & 1)) / kRound + 0.12f * loose * (rnd() - 0.5f), 0.016f - row * rowStep - 0.004f * loose * rnd(), 0.0265f + 0.004f * loose * (rnd() - 0.4f), 0.0070f * (1 - 0.25f * loose));
      }
    m.metal = b.mesh();
    b.lathe({{-0.075f, 0.0f}, {-0.06f, 0.008f}, {0.0f, 0.0195f}, {0.022f, 0.021f}}, 12, true);  // the light between the tiles
    for (int row = 0; row < 5; row++)
      for (int k = 0; k < kRound; k++) {
        if (rnd() < 0.12f + 0.16f * row) continue;
        tile(pi2 * (k + 0.5f * (row & 1)) / kRound, 0.158f + row * rowStep, 0.0285f + 0.005f * rnd(), 0.0068f * (1 - 0.08f * row));
      }
    m.spark = b.mesh();
    b.lathe({{0, 0.0235f}, {0.965f, 0.0225f}, {0.99f, 0.015f}, {1, 0}}, 20, true);
    m.blade = b.mesh();
  }
}

// builds programs, unit cube/cylinder/triangle meshes, text and line buffers, the font atlas texture, empty VAO for
// fullscreen triangles. false never today (errors are logged). call after a GL context exists.
bool initGfx() {
  gfx.solid = program(kVs, kFs);
  gfx.line = program(kLineVs, kLineFs);
  gfx.vp = glGetUniformLocation(gfx.solid, "vp"), gfx.model = glGetUniformLocation(gfx.solid, "model");
  gfx.color = glGetUniformLocation(gfx.solid, "color"), gfx.lit = glGetUniformLocation(gfx.solid, "lit");
  gfx.fog = glGetUniformLocation(gfx.solid, "fog"), gfx.fogColor = glGetUniformLocation(gfx.solid, "fogColor");
  gfx.lineVp = glGetUniformLocation(gfx.line, "vp");
  gfx.mir = glGetUniformLocation(gfx.solid, "mir"), gfx.lineMir = glGetUniformLocation(gfx.line, "mir");
  gfx.block = program(kBlockVs, kBlockFs);
  gfx.halo = program(kVs, kHaloFs);
  auto of = [](const char *n) { return glGetUniformLocation(gfx.halo, n); };
  gfx.hVp = of("vp"), gfx.hModel = of("model"), gfx.hEye = of("eye"), gfx.hA = of("a"), gfx.hB = of("b"), gfx.hColor = of("color"), gfx.hReach = of("reach"),
  gfx.hSize = of("size"), gfx.hPeak = of("peak"), gfx.hMir = of("mir");
  auto at = [](const char *n) { return glGetUniformLocation(gfx.block, n); };
  gfx.bVp = at("vp"), gfx.bModel = at("model"), gfx.bColor = at("color"), gfx.bFog = at("fog"), gfx.bFogColor = at("fogColor"), gfx.bEye = at("eye"), gfx.bLamp = at("lamp"), gfx.bMir = at("mir"), gfx.bLight = at("light"), gfx.bMode = at("mode"), gfx.bCut = at("cut"), gfx.bHeat = at("heat"),
  gfx.bBurn = at("burn"), gfx.bEmber = at("ember"), gfx.bShape = at("shape"), gfx.bCapU = at("capU"), gfx.bCapV = at("capV");
  makeBlocks();
  makeSabers();
  gfx.textProg = program(kTextVs, kTextFs);
  gfx.textVp = glGetUniformLocation(gfx.textProg, "vp");
  gfx.artProg = program(kTextVs, kArtFs);
  gfx.bgProg = program(kBgVs, kBgFs);
  gfx.deckProg = program(kDeckVs, kBgFs);
  gfx.downProg = program(kPostVs, kDownFs);
  gfx.upProg = program(kPostVs, kUpFs);
  gfx.compProg = program(kPostVs, kCompFs);
  glCreateVertexArrays(1, &gfx.emptyVao);
  glCreateTextures(GL_TEXTURE_2D, 1, &gfx.artTex);
  glTextureStorage2D(gfx.artTex, 1, GL_RGB8, 256, 256);
  glTextureParameteri(gfx.artTex, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTextureParameteri(gfx.artTex, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glCreateTextures(GL_TEXTURE_2D, 1, &gfx.atlas);
  glTextureStorage2D(gfx.atlas, 1, GL_R8, fontatlas::kW, fontatlas::kH);
  glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
  glTextureSubImage2D(gfx.atlas, 0, 0, 0, fontatlas::kW, fontatlas::kH, GL_RED, GL_UNSIGNED_BYTE, fontatlas::kPixels);
  glTextureParameteri(gfx.atlas, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTextureParameteri(gfx.atlas, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTextureParameteri(gfx.atlas, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTextureParameteri(gfx.atlas, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glCreateBuffers(1, &gfx.textVbo);
  glNamedBufferStorage(gfx.textVbo, kTextBytes, nullptr, GL_DYNAMIC_STORAGE_BIT);
  glCreateVertexArrays(1, &gfx.textVao);
  glVertexArrayVertexBuffer(gfx.textVao, 0, gfx.textVbo, 0, 32);
  for (int a = 0; a < 3; a++) {
    glEnableVertexArrayAttrib(gfx.textVao, a);
    glVertexArrayAttribBinding(gfx.textVao, a, 0);
  }
  glVertexArrayAttribFormat(gfx.textVao, 0, 3, GL_FLOAT, GL_FALSE, 0);
  glVertexArrayAttribFormat(gfx.textVao, 1, 2, GL_FLOAT, GL_FALSE, 12);
  glVertexArrayAttribFormat(gfx.textVao, 2, 3, GL_FLOAT, GL_FALSE, 20);
  std::vector<float> v;
  const float n[6][3] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
  for (int f = 0; f < 6; f++) {
    const float *a = n[f];
    const float u[3] = {a[1], a[2], a[0]}, w[3] = {a[1] * u[2] - a[2] * u[1], a[2] * u[0] - a[0] * u[2], a[0] * u[1] - a[1] * u[0]};
    const int q[6][2] = {{-1, -1}, {1, -1}, {1, 1}, {-1, -1}, {1, 1}, {-1, 1}};
    for (auto &c : q) {
      for (int k = 0; k < 3; k++) v.push_back(0.5f * a[k] + 0.5f * c[0] * u[k] + 0.5f * c[1] * w[k]);
      for (int k = 0; k < 3; k++) v.push_back(a[k]);
    }
  }
  unsigned vbo;
  glCreateBuffers(1, &vbo);
  glNamedBufferStorage(vbo, v.size() * 4, v.data(), 0);
  glCreateVertexArrays(1, &gfx.cubeVao);
  attribs(gfx.cubeVao, vbo);
  // A cylinder along z, 1 across and 1 long, with flat ends: the saber blade.
  {
    constexpr int kSides = 20;
    std::vector<float> cv;
    auto vert = [&](float x, float y, float z, float nx, float ny, float nz) {
      for (float f : {x, y, z, nx, ny, nz}) cv.push_back(f);
    };
    for (int i = 0; i < kSides; i++) {
      const float a0 = 6.2831853f * i / kSides, a1 = 6.2831853f * (i + 1) / kSides;
      const float x0 = std::cos(a0), y0 = std::sin(a0), x1 = std::cos(a1), y1 = std::sin(a1);
      vert(x0 * 0.5f, y0 * 0.5f, -0.5f, x0, y0, 0), vert(x1 * 0.5f, y1 * 0.5f, -0.5f, x1, y1, 0), vert(x1 * 0.5f, y1 * 0.5f, 0.5f, x1, y1, 0);
      vert(x0 * 0.5f, y0 * 0.5f, -0.5f, x0, y0, 0), vert(x1 * 0.5f, y1 * 0.5f, 0.5f, x1, y1, 0), vert(x0 * 0.5f, y0 * 0.5f, 0.5f, x0, y0, 0);
      for (float zc : {-0.5f, 0.5f}) {
        const float nz = zc < 0 ? -1.0f : 1.0f;
        vert(0, 0, zc, 0, 0, nz), vert(x0 * 0.5f, y0 * 0.5f, zc, 0, 0, nz), vert(x1 * 0.5f, y1 * 0.5f, zc, 0, 0, nz);
      }
    }
    unsigned cvbo;
    glCreateBuffers(1, &cvbo);
    glNamedBufferStorage(cvbo, cv.size() * 4, cv.data(), 0);
    glCreateVertexArrays(1, &gfx.cylVao);
    attribs(gfx.cylVao, cvbo);
  }
  // The arrow: a chevron pointing up (+y) in the z = 0 plane, facing +z.
  std::vector<float> tri;
  for (int side = -1; side <= 1; side += 2) {
    const float p[4][2] = {{0, 0.5f}, {side * 0.5f, 0.0f}, {side * 0.5f, -0.25f}, {0, 0.25f}};
    for (int k : {0, 1, 2, 0, 2, 3})
      for (float f : {p[k][0], p[k][1] - 0.125f, 0.0f, 0.0f, 0.0f, 1.0f}) tri.push_back(f);
  }
  unsigned tvbo;
  glCreateBuffers(1, &tvbo);
  glNamedBufferStorage(tvbo, tri.size() * 4, tri.data(), 0);
  glCreateVertexArrays(1, &gfx.triVao);
  attribs(gfx.triVao, tvbo);
  glCreateBuffers(1, &gfx.lineVbo);
  glNamedBufferStorage(gfx.lineVbo, 4 << 20, nullptr, GL_DYNAMIC_STORAGE_BIT);
  glCreateVertexArrays(1, &gfx.lineVao);
  attribs(gfx.lineVao, gfx.lineVbo);
  glCreateBuffers(1, &gfx.fxVbo);
  glNamedBufferStorage(gfx.fxVbo, kFxBytes, nullptr, GL_DYNAMIC_STORAGE_BIT);
  glCreateVertexArrays(1, &gfx.fxVao);
  attribs(gfx.fxVao, gfx.fxVbo);
  return true;
}

// non-uniform scale matrix.
Mat4 scale(float x, float y, float z) {
  Mat4 s;
  s.m[0] = x, s.m[5] = y, s.m[10] = z;
  return s;
}
// rotation about +z by a radians (counter-clockwise seen from +z looking at -z).
Mat4 rotZ(float a) {
  Mat4 r;
  r.m[0] = std::cos(a), r.m[1] = std::sin(a), r.m[4] = -std::sin(a), r.m[5] = std::cos(a);
  return r;
}

// draw a mesh: colour c, lit 0..1 = how much directional shading, fog 0..1 = mix toward fogColor (distance cue for notes).
void solid(const Mat4 &vp, const Mat4 &model, unsigned vao, int verts, const float c[3], float lit, float fog, const float fogColor[3]) {
  glUseProgram(gfx.solid);
  glUniformMatrix4fv(gfx.vp, 1, GL_FALSE, vp.m);
  glUniformMatrix4fv(gfx.model, 1, GL_FALSE, model.m);
  glUniform3fv(gfx.color, 1, c);
  glUniform1f(gfx.lit, lit);
  glUniform1f(gfx.fog, fog);
  glUniform3fv(gfx.fogColor, 1, fogColor);
  glBindVertexArray(vao);
  glDrawArrays(GL_TRIANGLES, 0, verts);
}

// Cut direction to the arrow's angle (counter-clockwise from up).
// dir code 0-7 -> radians for the arrow marker texture (0 up, ccw positive). other codes -> 0.
float arrowAngle(int dir) {
  static const float deg[8] = {0, 180, 90, -90, 45, -45, 135, -135};
  return dir >= 0 && dir < 8 ? deg[dir] * 3.14159265f / 180 : 0;
}


// batch of coloured line segments (6 floats per vertex: pos, colour); flushed with one draw.
struct Lines {
  std::vector<float> v;
  void add(float ax, float ay, float az, float bx, float by, float bz, const float c[3]) {
    const float p[12] = {ax, ay, az, c[0], c[1], c[2], bx, by, bz, c[0], c[1], c[2]};
    v.insert(v.end(), p, p + 12);
  }
};

// one colour scheme. note/glow/core per HAND (index = hand(c) so 'swap hands' is a lookup). frame[]: white frame behind a block
// (high-contrast black block); mono: greys only. add schemes by appending to kPalettes (UI cycles paletteCount()).
struct Palette {
  const char *name;
  float note[2][3];   // block colour per hand
  float glow[2][3];   // saber glow
  float core[2][3];   // saber core
  float coreW[2];     // saber core width
  bool frame[2];      // a white frame behind the block, to tell a black block from the background
  bool mono;          // greys only: the background loses its tint
};

const Palette kPalettes[] = {
    {"DEFAULT", {{0.95f, 0.15f, 0.2f}, {0.2f, 0.45f, 1.0f}}, {{1.0f, 0.2f, 0.3f}, {0.3f, 0.6f, 1.0f}}, {{1.0f, 0.6f, 0.65f}, {0.65f, 0.8f, 1.0f}}, {0.026f, 0.026f}, {false, false}, false},
    {"COLOUR BLIND", {{1.0f, 0.6f, 0.0f}, {0.15f, 0.45f, 1.0f}}, {{1.0f, 0.6f, 0.0f}, {0.2f, 0.5f, 1.0f}}, {{1.0f, 0.85f, 0.5f}, {0.6f, 0.78f, 1.0f}}, {0.026f, 0.026f}, {false, false}, false},
    {"TRITAN", {{1.0f, 0.25f, 0.4f}, {0.0f, 0.85f, 0.7f}}, {{1.0f, 0.25f, 0.4f}, {0.0f, 0.9f, 0.75f}}, {{1.0f, 0.7f, 0.75f}, {0.6f, 1.0f, 0.95f}}, {0.026f, 0.026f}, {false, false}, false},
    {"HIGH CONTRAST", {{1.0f, 1.0f, 1.0f}, {0.0f, 0.0f, 0.0f}}, {{1.0f, 1.0f, 1.0f}, {0.9f, 0.9f, 0.9f}}, {{1.0f, 1.0f, 1.0f}, {0.0f, 0.0f, 0.0f}}, {0.026f, 0.05f}, {false, true}, true},
};
constexpr int kPaletteCount = sizeof kPalettes / sizeof kPalettes[0];
int paletteId = 0;
bool paletteSwap = false;

// current palette.
const Palette &pal() { return kPalettes[paletteId]; }
// colour index c (0 left/red) -> palette slot, honouring the swap-hands option.
int hand(int c) { return paletteSwap ? 1 - c : c; }
const float *noteColour(int c) { return pal().note[hand(c)]; }
// pick a dark marker on light blocks and a white one on dark blocks (luminance .3R+.59G+.11B > .55).
bool darkMarker(const float *c) { return 0.3f * c[0] + 0.59f * c[1] + 0.11f * c[2] > 0.55f; }

// How far in front of the eye plane a point is (metres): clip-space w of the perspective projection, so it follows the head's TURN as well as
// its position. ! GL does not clip at the eye plane on the console: a triangle or line with any corner behind it vanishes whole, so anything
// big near the head (long ring edges, lane and beat lines, a block or shard passing the head) is cut into short pieces and dropped when one
// is nearer than a margin. ref: the menu plate (tiled for the same reason).
float eyeDist(const Mat4 &vp, float x, float y, float z) { return vp.m[3] * x + vp.m[7] * y + vp.m[11] * z + vp.m[15]; }

// the eye's position, from vp alone: the point where clip x, y and w are all 0 (Cramer on those three rows). for a mirrored vp it is the
// mirrored eye, which is what billboards in that pass must face.
game::Vec3 eyeOf(const Mat4 &vp) {
  float a[3][4];
  const int rows[3] = {0, 1, 3};
  for (int i = 0; i < 3; i++)
    for (int k = 0; k < 4; k++) a[i][k] = vp.m[k * 4 + rows[i]];
  auto det = [&](int p, int q, int r) {
    return a[0][p] * (a[1][q] * a[2][r] - a[1][r] * a[2][q]) - a[0][q] * (a[1][p] * a[2][r] - a[1][r] * a[2][p]) + a[0][r] * (a[1][p] * a[2][q] - a[1][q] * a[2][p]);
  };
  const float d = det(0, 1, 2);
  return {-det(3, 1, 2) / d, -det(0, 3, 2) / d, -det(0, 1, 3) / d};
}

int blockModel = 0;  // Options BLOCKS: 0..2 a model, 3 mixed (modelFor)

// draws a block body, a shard or part of a saber with the glossy shader (mode, light: see kBlockFs). lamp: marker position in the unit block, far away for none.
void glossy(const Mat4 &vp, const Mat4 &model, const Mesh &m, const float c[3], float fog, const float fogColor[3], const float lamp[3], int mode = 0,
            const float *light = nullptr) {
  const game::Vec3 eye = eyeOf(vp);
  glUseProgram(gfx.block);
  glUniformMatrix4fv(gfx.bVp, 1, GL_FALSE, vp.m);
  glUniformMatrix4fv(gfx.bModel, 1, GL_FALSE, model.m);
  glUniform3fv(gfx.bColor, 1, c);
  glUniform1f(gfx.bFog, fog);
  glUniform3fv(gfx.bFogColor, 1, fogColor);
  glUniform3f(gfx.bEye, eye.x, eye.y, eye.z);
  glUniform3fv(gfx.bLamp, 1, lamp);
  glUniform1i(gfx.bMode, mode);
  if (light) glUniform3fv(gfx.bLight, 1, light);
  glBindVertexArray(m.vao);
  glDrawArrays(GL_TRIANGLES, 0, m.verts);
}

// how far a block is rolled for its cut code (noteCube, drawSlice), radians.
float blockRoll(int dir) {
  static const float barDeg[4] = {0, 90, -45, 45};
  return dir >= 9 ? barDeg[dir - 9] * 3.14159265f / 180 : arrowAngle(dir);
}

// One block centred where `base` puts it, its marker toward the player. The whole block is rolled to its cut direction (the arrow is part of
// the shape), so a diagonal one stands on its corner; the hit box does not turn. hdr: the marker burns past white, for the bloom.
void noteCube(const Mat4 &vp, const Mat4 &base, float size, int color, int dir, int model, bool hdr, float fog, const float bg[3], bool rough = false) {
  const float *body = noteColour(color), white[3] = {1, 1, 1};
  const bool dark = darkMarker(body);
  float mark[3];
  for (int k = 0; k < 3; k++) mark[k] = dark ? 0.02f : hdr ? 1.3f + 0.9f * body[k] : 1.0f;
  const Mat4 roll = base * rotZ(blockRoll(dir));
  if (pal().frame[hand(color)]) solid(vp, roll * translation(0, 0, -0.1f * size) * scale(size * 1.2f, size * 1.2f, size * 0.9f), gfx.cubeVao, 36, white, 0.0f, fog, bg);
  const Mat4 m = roll * scale(size, size, size);
  const float lamp[3] = {0, dir < 8 ? -0.33f : 0.0f, dark ? 99.0f : 0.5f};
  glossy(vp, m, (rough ? blocks.far : blocks.body)[model], body, fog, bg, lamp);
  const Mesh &sign = dir >= 9 ? blocks.bar : dir == 8 ? blocks.dot : blocks.arrow[model];
  solid(vp, m, sign.vao, sign.verts, mark, 0.0f, fog, bg);
}

int saberModel = 0;  // Options SABERS: 0 CLASSIC, then saberMeshes

// a saber: its glow (kHaloFs, additive, no depth write), then the blade and hilt over it. c = hand. plain: no glow.
// inv: the drawn blade ends exactly at p.tip whatever the model, since that is what cuts.
void drawSaber(const Mat4 &vp, const game::SaberPose &p, int c, bool plain, bool hdr, const float bg[3]) {
  const game::Vec3 &b = p.base, &t = p.tip;
  const float dx = t.x - b.x, dy = t.y - b.y, dz = t.z - b.z, len = std::sqrt(dx * dx + dy * dy + dz * dz);
  if (len < 1e-4f) return;
  // z axis along the blade, y toward the controller's top. unknown (bot, mouse): the way it would face if tilted up from pointing ahead,
  // which turns smoothly through vertical.
  const float fz[3] = {dx / len, dy / len, dz / len};
  float fx[3], fl = 0;
  const float ups[3][3] = {{p.up.x, p.up.y, p.up.z}, {0, -fz[2], fz[1]}, {0, 1, 0}};
  for (const auto &up : ups) {
    fx[0] = up[1] * fz[2] - up[2] * fz[1], fx[1] = up[2] * fz[0] - up[0] * fz[2], fx[2] = up[0] * fz[1] - up[1] * fz[0];
    fl = std::sqrt(fx[0] * fx[0] + fx[1] * fx[1] + fx[2] * fx[2]);
    if (fl > 0.05f) break;
  }
  for (float &v : fx) v /= fl;
  const float fy[3] = {fz[1] * fx[2] - fz[2] * fx[1], fz[2] * fx[0] - fz[0] * fx[2], fz[0] * fx[1] - fz[1] * fx[0]};
  Mat4 r;
  for (int k = 0; k < 3; k++) r.m[k] = fx[k], r.m[4 + k] = fy[k], r.m[8 + k] = fz[k];
  const Mat4 hand0 = translation(b.x, b.y, b.z) * r;
  const int kCylVerts = 20 * 12, h = hand(c);
  const SaberMesh *m = saberModel ? &saberMeshes[saberModel - 1] : nullptr;
  const float *glowColour = pal().glow[h];
  if (!plain) {
    // the bloom spreads the light once more on the flat view: less of it there
    const float from = m ? m->glowFrom : 0.02f, size = 0.018f * (m ? m->shell : 1.0f), reach = 0.13f * (m ? m->shell : 1.0f), k = hdr ? 0.65f : 1.0f;
    const game::Vec3 eye = eyeOf(vp);
    const Mat4 hull = hand0 * translation(0, 0, (from + len) / 2) * scale(reach * 2.04f, reach * 2.04f, len - from + reach * 2);  // 2.04: its flat sides must clear `reach`
    glUseProgram(gfx.halo);
    glUniformMatrix4fv(gfx.hVp, 1, GL_FALSE, vp.m);
    glUniformMatrix4fv(gfx.hModel, 1, GL_FALSE, hull.m);
    glUniform3f(gfx.hEye, eye.x, eye.y, eye.z);
    glUniform3f(gfx.hA, b.x + fz[0] * from, b.y + fz[1] * from, b.z + fz[2] * from);
    glUniform3f(gfx.hB, t.x, t.y, t.z);
    glUniform3f(gfx.hColor, glowColour[0] * k, glowColour[1] * k, glowColour[2] * k);
    glUniform1f(gfx.hReach, reach), glUniform1f(gfx.hSize, size), glUniform1f(gfx.hPeak, m ? m->peak : 2.4f);
    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE);
    glDepthMask(GL_FALSE);
    glBindVertexArray(gfx.cylVao);
    glDrawArrays(GL_TRIANGLES, 0, kCylVerts);
    glDepthMask(GL_TRUE);
    glDisable(GL_BLEND);
  }
  const float *core = pal().core[h];
  if (!m) {
    const float grey[3] = {0.5f, 0.5f, 0.55f}, boost = hdr ? 2.2f : 1.0f, hot[3] = {core[0] * boost, core[1] * boost, core[2] * boost};
    solid(vp, hand0 * translation(0, 0, len / 2) * scale(pal().coreW[h], pal().coreW[h], len), gfx.cylVao, kCylVerts, hot, 0.0f, 0.0f, bg);
    solid(vp, hand0 * translation(0, 0, 0.08f) * scale(0.04f, 0.04f, 0.16f), gfx.cylVao, kCylVerts, grey, 1.0f, 0.0f, bg);
    return;
  }
  // less boost than the classic: the strands and steps have to stay apart under the bloom
  const float boost = hdr ? 1.1f : 1.0f, metal[3] = {0.13f, 0.13f, 0.15f}, lamp[3] = {0, 0, m->start - 0.04f};
  float hot[3], edge[3];
  for (int k = 0; k < 3; k++) hot[k] = (pal().mono ? core[k] : 0.35f + 0.65f * core[k]) * boost, edge[k] = glowColour[k] * 0.75f;
  glossy(vp, hand0, m->metal, metal, 0.0f, bg, lamp, 1, glowColour);
  glossy(vp, hand0, m->spark, hot, 0.0f, bg, lamp, 2, edge);
  glossy(vp, hand0 * translation(0, 0, m->start) * scale(1, 1, len - m->start), m->blade, hot, 0.0f, bg, lamp, 2, edge);
}

constexpr float kSliceLife = 0.5f;  // s. short, and burning away from 0.2 s on: the halves must not hide the next blocks

// HOT SLICE: the block of cut `f` as two solid halves, parted along the plane the blade swept (Fx::normal, Fx::offset), flying off to either
// side of it while the cut cools; at the end they burn away. grey and cold for a bad cut (f.color 2).
void drawSlice(const Mat4 &vp, const Fx &f, float age, int model, float size, float maxZ, bool hdr, const float bg[3]) {
  if (age < 0 || age > kSliceLife) return;
  const float grey[3] = {0.42f, 0.42f, 0.45f}, u = age / kSliceLife, roll = blockRoll(f.mark), cr = std::cos(roll), sr = std::sin(roll);
  const bool good = f.color < 2;
  const float *colour = good ? noteColour(f.color) : grey;
  const float dl = std::max(1e-4f, std::sqrt(f.dir.x * f.dir.x + f.dir.y * f.dir.y + f.dir.z * f.dir.z)), d[3] = {f.dir.x / dl, f.dir.y / dl, f.dir.z / dl};
  const float n[3] = {f.normal.x, f.normal.y, f.normal.z};
  const float local[3] = {cr * n[0] + sr * n[1], -sr * n[0] + cr * n[1], n[2]};  // the plane as the rolled block sees it
  // two directions in the plane, for the quad that closes the cut
  const float ref[3] = {std::fabs(local[2]) < 0.8f ? 0.0f : 1.0f, 0, std::fabs(local[2]) < 0.8f ? 1.0f : 0.0f};
  float cu[3] = {local[1] * ref[2] - local[2] * ref[1], local[2] * ref[0] - local[0] * ref[2], local[0] * ref[1] - local[1] * ref[0]};
  const float cl = std::sqrt(cu[0] * cu[0] + cu[1] * cu[1] + cu[2] * cu[2]) / 0.9f;
  for (float &x : cu) x /= cl;
  const float cv[3] = {local[1] * cu[2] - local[2] * cu[1], local[2] * cu[0] - local[0] * cu[2], local[0] * cu[1] - local[1] * cu[0]};
  const float cool = good ? std::pow(1 - u, 1.3f) * (hdr ? 0.78f : 1.0f) : 0.0f, k = hdr ? 1.1f : 1.0f;  // the bloom adds its own heat
  const float ember[3] = {(pal().mono ? 0.7f : 1.0f) * k, (pal().mono ? 0.7f : 0.30f) * k, (pal().mono ? 0.7f : 0.05f) * k};
  const bool dark = darkMarker(colour);
  float mark[3];
  for (int i = 0; i < 3; i++) mark[i] = dark ? 0.02f : good ? 0.35f + 0.65f * (1 - u) : 0.6f;
  const float lamp[3] = {99, 99, 99};
  glUseProgram(gfx.block);
  glUniform1f(gfx.bHeat, cool), glUniform1f(gfx.bBurn, std::max(0.0f, (u - 0.4f) / 0.6f));
  glUniform3fv(gfx.bEmber, 1, ember), glUniform1i(gfx.bShape, model), glUniform3fv(gfx.bCapU, 1, cu), glUniform3fv(gfx.bCapV, 1, cv);
  for (float side : {-1.0f, 1.0f}) {
    // about the middle of its half: parts at once, then drifts with the swing and falls, away from the player: out of the way of the next blocks
    const float part = 0.02f + 2.0f * age, in = side * 0.25f * size;
    const float at[3] = {f.pos.x + n[0] * (in + side * part) + d[0] * 1.1f * age, f.pos.y + n[1] * (in + side * part) + d[1] * 1.1f * age - 3.2f * age * age,
                         f.pos.z + n[2] * in + std::min(0.0f, n[2] * side * part) - 1.2f * age};
    if (at[2] + size > maxZ || eyeDist(vp, at[0], at[1], at[2]) < 1.3f * size + 0.15f) continue;  // as for blocks
    // the cut faces open toward the player: turn about the swing
    const float a = side * 2.6f * age, axis = std::sin(a / 2), q[4] = {d[0] * axis, d[1] * axis, d[2] * axis, std::cos(a / 2)};
    const Mat4 m = translation(at[0], at[1], at[2]) * rotation(q) * translation(-n[0] * in, -n[1] * in, -n[2] * in) * rotZ(roll) * scale(size, size, size);
    glUseProgram(gfx.block);
    glUniform4f(gfx.bCut, local[0] * side, local[1] * side, local[2] * side, f.offset / size * side);
    glossy(vp, m, blocks.whole[model], colour, 0.0f, bg, lamp);
    const Mesh &sign = f.mark >= 9 ? blocks.bar : f.mark == 8 ? blocks.dot : blocks.arrow[model];
    glossy(vp, m, sign, mark, 0.0f, bg, lamp, 2, mark);
    glossy(vp, m, blocks.cap, colour, 0.0f, bg, lamp, 3);
  }
  glUniform4f(gfx.bCut, 0, 0, 0, 0);  // the program is shared with whole blocks and sabers
  glUniform1f(gfx.bHeat, 0), glUniform1f(gfx.bBurn, 0);
}

// the model a note wears: the chosen one, or with MIXED one per part of the song (intro, verse, chorus...).
int modelFor(const Scene &s, double t) {
  if (blockModel < kModels) return blockModel;
  if (!s.song) return 0;
  const auto &bars = s.song->bars;
  const auto it = std::upper_bound(bars.begin(), bars.end(), t, [](double v, const auto &b) { return v < b.start; });
  return it == bars.begin() ? 0 : (int)(it - 1)->section % kModels;
}

// coloured triangles (pos, colour) for lasers, trails, flashes: additive, depth tested, no depth write. black = invisible, so soft edges
// are just vertices of colour 0. quads with a corner near the eye plane are dropped (see eyeDist): keep pieces short near the player.
struct Glow {
  const Mat4 &vp;
  game::Vec3 eye;
  std::vector<float> v;
  explicit Glow(const Mat4 &m) : vp(m), eye(eyeOf(m)) {}
  // corners in order round the quad, a colour each
  void quad(const game::Vec3 p[4], const float c[4][3]) {
    for (int i = 0; i < 4; i++)
      if (eyeDist(vp, p[i].x, p[i].y, p[i].z) < 0.15f) return;
    for (int i : {0, 1, 2, 0, 2, 3}) {
      const float f[6] = {p[i].x, p[i].y, p[i].z, c[i][0], c[i][1], c[i][2]};
      v.insert(v.end(), f, f + 6);
    }
  }
  // a streak from a to b facing the eye, `ra`/`rb` = half width at the ends (m), brightest along the middle. ka, kb scale the colour.
  void beam(const game::Vec3 &a, const game::Vec3 &b, float ra, float rb, const float c[3], float ka, float kb) {
    const float d[3] = {b.x - a.x, b.y - a.y, b.z - a.z}, e[3] = {eye.x - a.x, eye.y - a.y, eye.z - a.z};
    float n[3] = {d[1] * e[2] - d[2] * e[1], d[2] * e[0] - d[0] * e[2], d[0] * e[1] - d[1] * e[0]};
    const float l = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
    if (l < 1e-6f) return;
    for (float &x : n) x /= l;
    for (float side : {-1.0f, 1.0f}) {
      const game::Vec3 p[4] = {a, b, {b.x + n[0] * rb * side, b.y + n[1] * rb * side, b.z + n[2] * rb * side}, {a.x + n[0] * ra * side, a.y + n[1] * ra * side, a.z + n[2] * ra * side}};
      const float q[4][3] = {{c[0] * ka, c[1] * ka, c[2] * ka}, {c[0] * kb, c[1] * kb, c[2] * kb}, {0, 0, 0}, {0, 0, 0}};
      quad(p, q);
    }
  }
  void flush() {
    if (v.empty()) return;
    const size_t verts = std::min(v.size() / 6, kFxBytes / 24) / 3 * 3;
    glNamedBufferSubData(gfx.fxVbo, 0, verts * 24, v.data());
    glUseProgram(gfx.line);
    glUniformMatrix4fv(gfx.lineVp, 1, GL_FALSE, vp.m);
    glBindVertexArray(gfx.fxVao);
    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE);
    glDepthMask(GL_FALSE);
    glDrawArrays(GL_TRIANGLES, 0, (int)verts);
    glDepthMask(GL_TRUE);
    glDisable(GL_BLEND);
    v.clear();
  }
};

// one note in flight: position from (lane,row,time-now)*speed, grows in over its first 0.25 s, fogs with distance, culled
// beyond the horizon, past hitZ+0.12 s, and when any of it would pass s.maxZ (so nothing flies through the headset at the eye plane).
// mirrored: for the deck's reflection, which fades with distance: always the rough model, and none for the farthest blocks.
constexpr float kFarBlock = 14, kMirrorReach = 40;  // m
void noteBox(const mapper::Note &n, const game::Config &cfg, const Scene &s, const Mat4 &vp, const float bg[3], bool mirrored) {
  const double dt = n.time - s.now;
  const double horizon = (80.0 + cfg.hitZ) / s.speed;
  if (dt > horizon || dt < -0.12) return;
  const float x = (n.lane - 1.5f) * cfg.laneW, y = cfg.row0 + n.row * cfg.rowH, z = cfg.hitZ - (float)dt * s.speed;
  float grow = (float)std::min(1.0, (horizon - dt) / 0.25), size = cfg.noteSize * (0.3f + 0.7f * grow);
  if (z + 0.5f * size > s.maxZ || eyeDist(vp, x, y, z) < 0.9f * size + 0.15f) return;  // the whole block must stay in front of the eye plane (see eyeDist)
  if (mirrored && z < -kMirrorReach) return;
  float fog = std::min(1.0f, (float)(dt / horizon)) * 0.85f;
  noteCube(vp, translation(x, y, z), size, n.color, n.dir, modelFor(s, n.time), s.hdr, fog, bg, mirrored || z < -kFarBlock);
}

// Text is textured quads from the baked atlas. `em` is the height of the font's em square in metres.
// vertices (x y z u v r g b = 8 floats) of text quads, drawn by flushText in one call.
struct TextBatch {
  std::vector<float> v;
};

// Plain ASCII, plus Cyrillic folded into bytes 0x80..0xC1 (А..я, then Ё and ё) that follow ASCII in the atlas.
int glyphIndex(unsigned char c) {
  if (c >= fontatlas::kFirst && c < 127) return c - fontatlas::kFirst;
  if (c >= 0x80 && c <= 0xC1 && 95 + (c - 0x80) < fontatlas::kCount) return 95 + (c - 0x80);
  return '?' - fontatlas::kFirst;
}

// Other non-ASCII UTF-8 sequences become one '?'.
std::string plain(const std::string &s) {
  std::string out;
  for (size_t i = 0; i < s.size(); i++) {
    const unsigned char c = s[i];
    if (c < 0x80) out += (char)c;
    else if (c == 0xD0 && i + 1 < s.size()) {
      const unsigned char d = s[++i];
      out += d == 0x81 ? (char)0xC0 : d >= 0x90 && d <= 0xBF ? (char)(0x80 + d - 0x90) : '?';
    } else if (c == 0xD1 && i + 1 < s.size()) {
      const unsigned char d = s[++i];
      out += d == 0x91 ? (char)0xC1 : d >= 0x80 && d <= 0x8F ? (char)(0x80 + 48 + d - 0x80) : '?';
    } else if (c >= 0xC0) out += '?';
  }
  return out;
}

// width in metres of `str` at em-square height `em` (sum of baked advances). em = size*8 for Row sizes.
float textWidth(const std::string &str, float em) {
  float w = 0;
  for (unsigned char c : plain(str)) w += fontatlas::kAdvance[glyphIndex(c)];
  return w * em / fontatlas::kEm;
}

// appends centred text at (cx,cy,z); baseline sits 0.36 em below cy. glyphs via plain()/glyphIndex (ASCII + Cyrillic).
void addText(TextBatch &b, const std::string &str, float cx, float cy, float z, float em, const float colour[3]) {
  const float k = em / fontatlas::kEm;
  float x = cx - textWidth(str, em) / 2;
  const float baseline = cy - 0.36f * em;
  for (unsigned char c : plain(str)) {
    const int g = glyphIndex(c);
    const float x0 = x - fontatlas::kPad * k, x1 = x0 + fontatlas::kCellW * k;
    const float y1 = baseline + fontatlas::kBase * k, y0 = y1 - fontatlas::kCellH * k;
    const float u0 = (float)(g % fontatlas::kCols * fontatlas::kCellW) / fontatlas::kW, u1 = u0 + (float)fontatlas::kCellW / fontatlas::kW;
    const float v0 = (float)(g / fontatlas::kCols * fontatlas::kCellH) / fontatlas::kH, v1 = v0 + (float)fontatlas::kCellH / fontatlas::kH;
    const float q[6][5] = {{x0, y0, z, u0, v1}, {x1, y0, z, u1, v1}, {x1, y1, z, u1, v0}, {x0, y0, z, u0, v1}, {x1, y1, z, u1, v0}, {x0, y1, z, u0, v0}};
    for (const auto &p : q) {
      b.v.insert(b.v.end(), p, p + 5);
      b.v.insert(b.v.end(), colour, colour + 3);
    }
    x += fontatlas::kAdvance[g] * k;
  }
}

bool haveArt = false;

// The cover picture as a square of side `side` centred at (cx, cy).
void drawArt(const Mat4 &vp, float cx, float cy, float z, float side, const float bg[3]) {
  if (!haveArt) {
    const float dark[3] = {0.09f, 0.1f, 0.17f};
    solid(vp, translation(cx, cy, z) * scale(side, side, 0.004f), gfx.cubeVao, 36, dark, 0.0f, 0.0f, bg);
    return;
  }
  const float x0 = cx - side / 2, x1 = cx + side / 2, y0 = cy - side / 2, y1 = cy + side / 2, w[3] = {1, 1, 1};
  const float q[6][5] = {{x0, y0, z, 0, 1}, {x1, y0, z, 1, 1}, {x1, y1, z, 1, 0}, {x0, y0, z, 0, 1}, {x1, y1, z, 1, 0}, {x0, y1, z, 0, 0}};
  float v[6 * 8];
  for (int i = 0; i < 6; i++) {
    std::memcpy(v + i * 8, q[i], 20);
    std::memcpy(v + i * 8 + 5, w, 12);
  }
  glNamedBufferSubData(gfx.textVbo, 0, sizeof v, v);
  glUseProgram(gfx.artProg);
  glUniformMatrix4fv(glGetUniformLocation(gfx.artProg, "vp"), 1, GL_FALSE, vp.m);
  glBindTextureUnit(0, gfx.artTex);
  glBindVertexArray(gfx.textVao);
  glDrawArrays(GL_TRIANGLES, 0, 6);
}

// uploads and draws the batch with alpha blending, depth test on, depth write off; clears the batch.
void flushText(const Mat4 &vp, TextBatch &b) {
  if (b.v.empty()) return;
  const size_t bytes = std::min(b.v.size() * 4, kTextBytes);
  glNamedBufferSubData(gfx.textVbo, 0, bytes, b.v.data());
  glUseProgram(gfx.textProg);
  glUniformMatrix4fv(gfx.textVp, 1, GL_FALSE, vp.m);
  glBindTextureUnit(0, gfx.atlas);
  glBindVertexArray(gfx.textVao);
  glEnable(GL_BLEND);
  glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
  glDepthMask(GL_FALSE);
  glDrawArrays(GL_TRIANGLES, 0, (int)(bytes / 32));
  glDepthMask(GL_TRUE);
  glDisable(GL_BLEND);
  b.v.clear();
}

}  // namespace

namespace {

// Rows wider than the headset's comfortable view shrink to fit.
constexpr float kMaxTextWidth = 2.4f;

// scale (<=1) that keeps a row within kMaxTextWidth (2.4 m): wide rows shrink instead of overflowing the headset's view.
float fitScale(const Row &r) {
  const float w = textWidth(r.text, r.size * 8);
  return w > kMaxTextWidth ? kMaxTextWidth / w : 1.0f;
}

}  // namespace

// panel extent in metres from its rows: height .3 + sum(size*12), width max(1.2, widest row*fit + .4), +1 when a preview is shown.
// also used by main.cpp to place the flat-view camera.
void panelSize(const Panel &pn, float &width, float &height) {
  height = 0.3f, width = 1.2f;
  for (const Row &r : pn.rows) {
    height += r.size * 12;
    width = std::max(width, textWidth(r.text, r.size * 8) * fitScale(r) + 0.4f);
  }
  if (pn.preview) width += 1.0f;
}

namespace {

// menu panel 1.6 m ahead of the origin at y=1.5: tiled backing plate, optional preview cubes, art rows, text rows. rows are
// {text,size,style}: style 0 gold title, 1 pale, 2 white (selected), 3 grey, 4 green, 5 red.
void drawPanel(const Mat4 &vp, const Panel &pn, double clock, bool plain, bool hdr, const float bg[3]) {
  static const float colour[6][3] = {{1.0f, 0.8f, 0.2f}, {0.75f, 0.8f, 0.92f}, {1, 1, 1}, {0.5f, 0.54f, 0.68f}, {0.3f, 0.95f, 0.5f}, {1.0f, 0.4f, 0.4f}};
  const float z = -1.6f, cy = 1.5f, back[3] = {0.04f, 0.05f, 0.09f};
  float height, width;
  panelSize(pn, width, height);
  // Tiles, not one big slab: the console's GL does not clip at the eye plane, so a triangle that reaches behind the
  // eye when the head is turned makes the whole slab vanish in that eye.
  const int tx = std::max(1, (int)std::ceil(width / 0.3f)), ty = std::max(1, (int)std::ceil(height / 0.3f));
  for (int i = 0; i < tx; i++)
    for (int j = 0; j < ty; j++) {
      const float w = width / tx, h = height / ty;
      solid(vp, translation(-width / 2 + (i + 0.5f) * w, cy - height / 2 + (j + 0.5f) * h, z - 0.03f) * scale(w, h, 0.02f), gfx.cubeVao, 36, back, 0.0f, 0.0f, bg);
    }
  if (pn.preview) {
    const float px = width / 2 - 0.4f;
    const int m = blockModel < kModels ? blockModel : (int)clock % kModels;  // MIXED: show each in turn
    noteCube(vp, translation(-px, cy + 0.85f, z), 0.4f, 0, 1, m, hdr, 0.0f, bg);
    noteCube(vp, translation(px, cy + 0.85f, z), 0.4f, 1, 3, m, hdr, 0.0f, bg);
  }
  TextBatch tb;
  float y = cy + height / 2 - 0.15f;
  for (const Row &r : pn.rows) {
    const float step = r.size * 12;
    if (r.art) drawArt(vp, 0, y - step / 2, z - 0.005f, step * 0.94f, bg);
    else addText(tb, r.text, 0, y - step / 2, z, r.size * 8 * fitScale(r), colour[std::clamp(r.style, 0, 5)]);
    y -= step;
  }
  flushText(vp, tb);
  if (pn.preview)  // the chosen sabers under the blocks, turning slowly. last: their glow writes no depth
    for (int c = 0; c < 2; c++) {
      const float x = (c ? 1 : -1) * (width / 2 - 0.4f), a = (float)std::fmod(clock * 0.6, 6.2831853);
      drawSaber(vp, {{x, cy - 1.1f, z + 0.1f}, {x, cy + 0.35f, z + 0.1f}, {std::sin(a), 0, std::cos(a)}}, c, plain, hdr, bg);
    }
}

}  // namespace

namespace {

float lastBloom = 0.5f;

// smoothstep(a,b,x) clamped.
float smooth01(float a, float b, float x) {
  const float t = std::clamp((x - a) / (b - a), 0.0f, 1.0f);
  return t * t * (3 - 2 * t);
}

// What the music is doing now, for the background. E is the energy arc of the whole song: a quiet start that
// builds to a peak a little over a third of the way in, holds, and eases off over the last stretch.
struct Mood {
  float E = 0.4f, bass = 0.5f, mid = 0.4f, high = 0.4f, beat = 0, hue = 0.58f, time = 0;
  float phase = 0;  // 0..1 through the current beat
  int sides = 5, beatNo = 0;
};

// background drivers at s.now: E energy arc (quiet start, builds to ~38% of the song, plateau, eases off after 84%) scaled by
// bar intensity; bass/mid/high and beat pulse interpolated from the per-beat cues; hue by section; ring sides 3 + section%4.
// no session (menus): a gentle idle cycle from s.clock.
Mood moodAt(const Scene &s) {
  Mood m;
  if (!(s.session && s.song) || s.song->duration <= 0) {
    m.time = (float)s.clock;
    m.beat = std::exp(-5.0f * (float)std::fmod(s.clock * 1.7, 1.0));
    m.hue = 0.58f + (float)s.clock * 0.01f;
    m.phase = (float)std::fmod(s.clock * 1.7, 1.0), m.beatNo = (int)(s.clock * 1.7);
    return m;
  }
  const mapper::Song &song = *s.song;
  m.time = (float)s.now;
  const float p = (float)std::clamp(s.now / song.duration, 0.0, 1.0);
  const float arc = (0.18f + 0.82f * smooth01(0.0f, 0.38f, p)) * (1.0f - 0.82f * smooth01(0.84f, 1.0f, p));
  float intensity = 0.7f;
  int section = 1;
  for (const auto &b : song.bars)
    if (s.now >= b.start && s.now < b.end) {
      intensity = b.intensity, section = (int)b.section;
      break;
    }
  m.E = arc * (0.6f + 0.4f * intensity);
  static const float hues[6] = {0.6f, 0.55f, 0.12f, 0.0f, 0.42f, 0.78f};
  m.hue = hues[std::clamp(section, 0, 5)] + (float)s.now * 0.004f;
  m.sides = 3 + section % 4;
  const auto &beats = song.beats;
  const auto it = std::upper_bound(beats.begin(), beats.end(), s.now);
  if (it != beats.begin() && it != beats.end() && song.cues.size() == beats.size()) {
    const size_t i = (size_t)(it - beats.begin()) - 1;
    const float phase = (float)((s.now - beats[i]) / (beats[i + 1] - beats[i]));
    const auto &c = song.cues[i], &q = song.cues[i ? i - 1 : 0];
    const float k = smooth01(0.0f, 0.3f, phase);
    m.bass = q.bass + (c.bass - q.bass) * k, m.mid = q.mid + (c.mid - q.mid) * k, m.high = q.high + (c.high - q.high) * k;
    m.beat = std::exp(-5.0f * phase);
    m.phase = phase, m.beatNo = (int)i;
  }
  return m;
}

int fxLevel = 8;  // Options EFFECTS, 0..10
// how the light show scales. fxLow: 0 at level 0 (none of it) to 1 at 8, the look everything was tuned at; fxOver: 0 up to 8, 1 at 10.
// inv: level 8 changes nothing. past 8 is more light, colour and beams, never faster flashing (photosensitivity).
float fxLow() { return std::min(1.0f, fxLevel / 8.0f); }
float fxOver() { return std::max(0, fxLevel - 8) / 2.0f; }
float fxGain(float atZero, float atTen) { return atZero + (1 - atZero) * fxLow() + (atTen - 1) * fxOver(); }

// how crowded the next second or so is, 0..1, set by draw(). levels 9-10 give back most of their extra light then, so the blocks stay easy to
// read. inv: only brightness follows it, never a count (beams and sparks would pop), and it moves slowly (no flashing).
float crowd = 0;
float fxOverLit() { return fxOver() * (1 - 0.7f * crowd); }
float crowdAt(const Scene &s) {
  if (!s.session) return 0;
  const auto &notes = s.session->notes();
  float sum = 0;
  for (auto it = std::lower_bound(notes.begin(), notes.end(), s.now - 0.4, [](const mapper::Note &n, double v) { return n.time < v; }); it != notes.end() && it->time < s.now + 1.6; ++it) {
    const float dt = (float)(it->time - s.now);
    sum += smooth01(-0.4f, 0.2f, dt) * (1 - smooth01(0.8f, 1.6f, dt));
  }
  return smooth01(3, 8, sum);
}

// selects `prog` (bgProg or deckProg: they share kBgFs) and sets the uniforms of the sky.
void skyUniforms(unsigned prog, const Mat4 &vp, const Scene &s, const Mood &m, float fractal) {
  glUseProgram(prog);
  glUniformMatrix4fv(glGetUniformLocation(prog, "vp"), 1, GL_FALSE, vp.m);
  auto f = [&](const char *n, float v) { glUniform1f(glGetUniformLocation(prog, n), v); };
  f("t", m.time), f("E", m.E), f("bass", m.bass), f("mid", m.mid), f("high", m.high), f("beat", m.beat), f("hue", m.hue), f("fracW", fractal),
      f("quality", (float)s.bg), f("geo", s.bg && !s.bg3d && fxLevel ? 1.0f : 0.0f), f("ringK", fxLow()), f("over", fxOverLit());
  glUniform1i(glGetUniformLocation(prog, "sides"), m.sides);
  // FLAT's rings, flying out of the middle
  const int layers = s.bg && !s.bg3d && fxLevel ? std::min(12, 3 + (int)(m.E * 9.0f)) : 0;
  glUniform1i(glGetUniformLocation(prog, "layers"), layers);
  if (!layers) return;
  float at[12][4] = {}, col[12][3] = {};
  auto step01 = [](float a, float b, float x) { x = std::clamp((x - a) / (b - a), 0.0f, 1.0f); return x * x * (3 - 2 * x); };
  for (int i = 0; i < layers; i++) {
    const float x = m.time * (0.05f + 0.16f * m.E) + (float)i / layers, k = x - std::floor(x), rad = 0.03f * std::exp(k * 5) * (1 + 0.1f * m.beat * m.bass);
    const float turn = k * 1.1f + m.time * 0.12f * (0.4f + m.E) + i * 0.55f;
    at[i][0] = std::fmod(turn * m.sides / 6.2831853f, 1.0f), at[i][1] = rad, at[i][2] = 0.005f + 0.012f * rad;
    const float gain = step01(0, 0.18f, k) * (1 - step01(0.78f, 1, k)) * (0.2f + 0.7f * m.E + 0.4f * m.beat * m.bass) * fxLow();
    for (int c = 0; c < 3; c++) col[i][c] = std::pow(0.5f + 0.5f * std::cos(6.2831853f * (m.hue + 0.06f * i + 0.15f * k + (c == 1 ? 0.33f : c == 2 ? 0.67f : 0))), 1.6f) * gain;
  }
  glUniform4fv(glGetUniformLocation(prog, "ringAt"), layers, at[0]);
  glUniform3fv(glGetUniformLocation(prog, "ringCol"), layers, col[0]);
}

// how strongly the fractal shows: rises with energy and level.
float fractalWeight(const Scene &s, const Mood &m) {
  return (s.session ? (0.6f + 0.15f * s.diff) * smooth01(0.2f, 0.55f, m.E) : 0.45f) * fxGain(0, 1.4f);
}

// fullscreen background pass for the current view (reads the inverse of vp for ray directions). fractal weight rises with
// energy and with level (0.6 + 0.15*diff); s.bg>1 = 48 iterations (flat view) else 22; geo=0 when real 3D rings are drawn.
// also sets lastBloom (bloom strength for postEnd).
void drawBackground(const Mat4 &vp, const Scene &s) {
  const Mood m = moodAt(s);
  const float fractal = fractalWeight(s, m);
  lastBloom = (0.4f + 0.3f * m.E + 0.25f * m.beat * m.bass) * fxGain(0.5f, 0.9f);  // past 8 the colour does the work: more bloom only whitens
  // at the far plane: fills only what nothing has covered yet
  glDepthFunc(GL_LEQUAL);
  glDepthMask(GL_FALSE);
  skyUniforms(gfx.bgProg, vp, s, m, fractal);
  glUniform1f(glGetUniformLocation(gfx.bgProg, "deck"), 0);
  glBindVertexArray(gfx.emptyVao);
  glDrawArrays(GL_TRIANGLES, 0, 3);
  glDepthMask(GL_TRUE);
  glDepthFunc(GL_LESS);
}

// The same neon rings as real geometry: polygon outlines in the scene that fly toward the player, around the
// play area, so in the headset they pass by with proper depth.
void drawRings(const Mat4 &vp, const Scene &s, bool glow = true) {
  if (!fxLevel) return;
  const Mood m = moodAt(s);
  const int layers = 3 + (int)(m.E * 9.0f);
  const float speed = 5.0f + 15.0f * m.E, span = 73.0f, zMax = std::min(1.0f, s.maxZ - 1.2f);  // gone 1.5 m before the head: nothing big passes the face
  struct Edge {
    Mat4 model;
    float colour[3];
  };
  std::vector<Edge> edges;
  for (int i = 0; i < layers; i++) {
    const float f = (float)std::fmod(m.time * speed / span + (float)i / layers + 10.0, 1.0);
    const float z = -70.0f + span * f;
    if (z > zMax) continue;
    const float fade = smooth01(0.0f, 0.12f, f) * (1.0f - smooth01(zMax - 9.0f, zMax, z));  // dark by zMax: looking sideways, one that stopped while lit was seen to pop
    const float k = fxGain(0, 1.4f) * fade * (0.35f + 0.65f * m.E + 0.35f * m.beat * m.bass);
    const float h = m.hue + 0.06f * i + 0.15f * f;
    float c[3];
    for (int a = 0; a < 3; a++) c[a] = std::pow(0.5f + 0.5f * std::cos(6.2831853f * (h + a * 0.33f)), 1.6f) * k;
    const float r = 5.0f * (1.0f + 0.08f * m.beat * m.bass), spin = -(m.time * 0.12f * (0.4f + m.E) + i * 0.55f + f * 1.1f);
    for (int e = 0; e < m.sides; e++) {
      const float a0 = spin + 6.2831853f * e / m.sides, a1 = spin + 6.2831853f * (e + 1) / m.sides;
      const float x0 = r * std::sin(a0), y0 = 1.4f + r * std::cos(a0), x1 = r * std::sin(a1), y1 = 1.4f + r * std::cos(a1);
      const float len = std::sqrt((x1 - x0) * (x1 - x0) + (y1 - y0) * (y1 - y0)), ang = std::atan2(y1 - y0, x1 - x0);
      // An edge that is clearly in front goes in whole; one that nears the eye plane (a ring passing the head, or the head turned
      // toward its far side) is cut into 0.4 m pieces and the pieces too close to that plane are dropped.
      if (eyeDist(vp, x0, y0, z) > 0.8f && eyeDist(vp, x1, y1, z) > 0.8f) {
        edges.push_back({translation((x0 + x1) / 2, (y0 + y1) / 2, z) * rotZ(ang) * scale(len + 0.08f, 1, 1), {c[0], c[1], c[2]}});
        continue;
      }
      const int pieces = std::max(1, (int)std::ceil(len / 0.4f));
      for (int k = 0; k < pieces; k++) {
        const float u = (k + 0.5f) / pieces, px = x0 + (x1 - x0) * u, py = y0 + (y1 - y0) * u;
        if (eyeDist(vp, px, py, z) < 0.5f) continue;
        edges.push_back({translation(px, py, z) * rotZ(ang) * scale(len / pieces + 0.08f, 1, 1), {c[0], c[1], c[2]}});
      }
    }
  }
  // ! one draw for them all. an edge at a time (two draws each, some hundreds a frame) cost 20 ms on the PS5, whose driver is slow per draw,
  // and nothing on a PC (measured by the self-test, 2026-12-24).
  std::vector<float> v;
  v.reserve(edges.size() * 36 * 6 * 2);
  auto boxes = [&](float thick, float bright) {
    static const int face[6][4] = {{0, 1, 3, 2}, {5, 4, 6, 7}, {4, 0, 2, 6}, {1, 5, 7, 3}, {2, 3, 7, 6}, {4, 5, 1, 0}};  // corner bits: x, y, z
    for (const Edge &e : edges) {
      const float *q = e.model.m;
      float p[8][3];
      for (int i = 0; i < 8; i++)
        for (int k = 0; k < 3; k++) p[i][k] = q[12 + k] + q[k] * (i & 1 ? 0.5f : -0.5f) + thick * (q[4 + k] * (i & 2 ? 0.5f : -0.5f) + q[8 + k] * (i & 4 ? 0.5f : -0.5f));
      for (const auto &f : face)
        for (int i : {0, 1, 2, 0, 2, 3}) v.insert(v.end(), {p[f[i]][0], p[f[i]][1], p[f[i]][2], e.colour[0] * bright, e.colour[1] * bright, e.colour[2] * bright});
    }
  };
  edges.resize(std::min(edges.size(), kFxBytes / (36 * 24 * 2)));
  if (edges.empty()) return;
  boxes(0.05f, 1);
  if (glow) boxes(0.2f, 0.3f);
  const int each = (int)edges.size() * 36;
  glNamedBufferSubData(gfx.fxVbo, 0, v.size() * 4, v.data());
  glUseProgram(gfx.line);
  glUniformMatrix4fv(gfx.lineVp, 1, GL_FALSE, vp.m);
  glBindVertexArray(gfx.fxVao);
  glEnable(GL_DEPTH_TEST);
  glDrawArrays(GL_TRIANGLES, 0, each);
  if (!glow) return;
  glEnable(GL_BLEND);
  glBlendFunc(GL_ONE, GL_ONE);
  glDepthMask(GL_FALSE);
  glDrawArrays(GL_TRIANGLES, each, each);
  glDepthMask(GL_TRUE);
  glDisable(GL_BLEND);
}

// Stage lasers: a symmetric fan of beams out of the vanishing point, past the player's sides and overhead. Alternate beams fire on
// alternate beats (a bright front runs outward), so any one beam pulses at half the beat rate: no strobing. inv: ends stay > 4 m from the
// head, and the caller draws them before the notes, which therefore always cover them. EFFECTS sets how many: 1 a side at level 1, 6 at 8;
// past that a second fan sweeps the other way through the first (3 a side at 9, 6 at 10).
void drawLasers(const Mat4 &vp, const Scene &s) {
  const Mood m = moodAt(s);
  Glow g(vp);
  constexpr int kPieces = 28;
  if (!fxLevel) return;
  const int first = (int)std::ceil(6 * fxLow()), second = (int)(6 * fxOver());
  const game::Vec3 from = {0, 1.5f, -70};
  const float power = (0.55f + 0.45f * m.E) * (s.hdr ? 2.4f : 1.9f) * (fxGain(0.35f, 1) + 0.3f * fxOverLit()), wide = 1 + 0.4f * fxOverLit(), deep = 1.6f + 0.8f * fxOver();
  for (int b = 0; b < first + second; b++) {
    const bool cross = b >= first;
    const int i = cross ? b - first : b;
    // radians from straight up
    const float a = cross ? 0.42f + 2.4f / second * i - 0.34f * std::sin(m.time * 0.7f + i * 0.5f) : 0.22f + 2.4f / first * i + 0.16f * std::sin(m.time * 0.45f + i * 0.9f);
    const bool on = (i + m.beatNo) % 2 == 0;
    const float level = on ? 0.35f + 0.65f * m.beat : 0.35f * (1 - smooth01(0.0f, 0.6f, m.phase)) + 0.10f;
    float c[3];
    for (int k = 0; k < 3; k++) c[k] = pal().mono ? 0.6f : std::pow(0.5f + 0.5f * std::cos(6.2831853f * (m.hue + (cross ? 0.75f : 0.35f) + 0.05f * i + k * 0.33f)), deep);
    for (float side : {-1.0f, 1.0f}) {
      const game::Vec3 to = {side * 9.0f * std::sin(a), 1.5f + 7.0f * std::cos(a), -1};
      // pieces shrink toward the player: about equal on screen, and short near the eye plane
      auto along = [](int k) { const float u = 1 - (float)k / kPieces; return 1 - u * u * u; };
      auto at = [&](float u) { return game::Vec3{from.x + (to.x - from.x) * u, from.y + (to.y - from.y) * u, from.z + (to.z - from.z) * u}; };
      auto bright = [&](float u) {
        const float front = on ? (u - m.phase * 1.3f) * 5 : 9;
        return power * (cross ? 1 - 0.6f * crowd : 1) * level * smooth01(0.0f, 0.25f, u) * (1 - smooth01(0.80f, 0.98f, u)) * (0.45f + 0.9f * std::exp(-front * front));
      };
      for (int k = 0; k < kPieces; k++) {
        const float u0 = along(k), u1 = along(k + 1);
        const game::Vec3 p = at(u0), q = at(u1);
        // never thinner than about a pixel, however far
        const float r0 = std::max(0.028f, 0.0026f * (g.eye.z - p.z)), r1 = std::max(0.028f, 0.0026f * (g.eye.z - q.z));
        g.beam(p, q, r0 * 5 * wide, r1 * 5 * wide, c, 0.22f * bright(u0), 0.22f * bright(u1));
        g.beam(p, q, r0 * wide, r1 * wide, c, bright(u0), bright(u1));
      }
    }
  }
  g.flush();
}

// The light a blade leaves behind: a ribbon through its last kTrailLife seconds, brightest at the blade and the tip, only while it moves
// fast (a resting saber leaves none). Samples are a frame apart, so a Catmull-Rom curve through them rounds the corners off.
void addTrail(Glow &g, const std::vector<TrailPoint> &tr, double now, const float colour[3], float power) {
  auto lerp3 = [](const game::Vec3 &a, const game::Vec3 &b, float k) { return game::Vec3{a.x + (b.x - a.x) * k, a.y + (b.y - a.y) * k, a.z + (b.z - a.z) * k}; };
  auto dist = [](const game::Vec3 &a, const game::Vec3 &b) { return std::sqrt((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y) + (a.z - b.z) * (a.z - b.z)); };
  auto cr = [](float a, float b, float c, float d, float u) { return b + 0.5f * u * (c - a + u * (2 * a - 5 * b + 4 * c - d + u * (3 * (b - c) + d - a))); };
  auto curve = [&](const game::Vec3 &a, const game::Vec3 &b, const game::Vec3 &c, const game::Vec3 &d, float u) {
    return game::Vec3{cr(a.x, b.x, c.x, d.x, u), cr(a.y, b.y, c.y, d.y, u), cr(a.z, b.z, c.z, d.z, u)};
  };
  const int n = (int)tr.size();
  auto speed = [&](int i) {
    const int a = std::max(0, i - 1), b = std::min(n - 1, i + 1);
    return tr[b].t > tr[a].t ? dist(tr[a].tip, tr[b].tip) / (float)(tr[b].t - tr[a].t) : 0.0f;
  };
  auto strength = [&](double t, float v) {
    const float left = std::clamp(1 - (float)((now - t) / kTrailLife), 0.0f, 1.0f);
    return power * left * left * smooth01(1.5f, 7.0f, v);
  };
  for (int i = 0; i + 1 < n; i++) {
    const TrailPoint &p0 = tr[std::max(0, i - 1)], &p1 = tr[i], &p2 = tr[i + 1], &p3 = tr[std::min(n - 1, i + 2)];
    if (now - p2.t > kTrailLife || dist(p1.tip, p2.tip) > 1.5f) continue;  // a jump: tracking came back, or the bot took over
    const float v1 = speed(i), v2 = speed(i + 1);
    constexpr int kSub = 4;
    for (int k = 0; k < kSub; k++) {
      const float u0 = (float)k / kSub, u1 = (float)(k + 1) / kSub;
      const game::Vec3 b0 = curve(p0.base, p1.base, p2.base, p3.base, u0), b1 = curve(p0.base, p1.base, p2.base, p3.base, u1);
      const game::Vec3 t0 = curve(p0.tip, p1.tip, p2.tip, p3.tip, u0), t1 = curve(p0.tip, p1.tip, p2.tip, p3.tip, u1);
      const float k0 = strength(p1.t + (p2.t - p1.t) * u0, v1 + (v2 - v1) * u0), k1 = strength(p1.t + (p2.t - p1.t) * u1, v1 + (v2 - v1) * u1);
      if (k0 + k1 < 0.004f) continue;
      static const float across[4][2] = {{0.2f, 0.0f}, {0.7f, 0.22f}, {0.94f, 0.6f}, {1.0f, 1.0f}};  // along the blade, brightness
      for (int j = 0; j < 3; j++) {
        const game::Vec3 p[4] = {lerp3(b0, t0, across[j][0]), lerp3(b1, t1, across[j][0]), lerp3(b1, t1, across[j + 1][0]), lerp3(b0, t0, across[j + 1][0])};
        const float w[4] = {k0 * across[j][1], k1 * across[j][1], k1 * across[j + 1][1], k0 * across[j + 1][1]};
        float c[4][3];
        for (int q = 0; q < 4; q++)
          for (int a = 0; a < 3; a++) c[q][a] = colour[a] * w[q];
        g.quad(p, c);
      }
    }
  }
}

// A good cut: a slash of light along the swing, a burst of sparks all round and a jet of them the way the blade went. amount scales how many. Fx::dir is that way (0 = unknown: no slash).
void addCutFlash(Glow &g, const Fx &f, float age, const float colour[3], float power, float amount) {
  const float dl = std::sqrt(f.dir.x * f.dir.x + f.dir.y * f.dir.y);
  if (dl < 1e-3f) return;
  const float dx = f.dir.x / dl, dy = f.dir.y / dl, z = f.pos.z;
  if (age < 0.2f) {
    const float u = age / 0.2f, reach = 0.35f + 0.9f * (1 - (1 - u) * (1 - u)), k = power * (1 - u) * (1 - u), r = 0.05f * (1 - u) + 0.008f;
    const float hot[3] = {0.5f + 0.5f * colour[0], 0.5f + 0.5f * colour[1], 0.5f + 0.5f * colour[2]};
    for (float side : {-1.0f, 1.0f}) {
      const game::Vec3 end = {f.pos.x + dx * reach * side, f.pos.y + dy * reach * side, z};
      g.beam(f.pos, end, r * 3.5f, 0, colour, 0.5f * k, 0);
      g.beam(f.pos, end, r, 0, hot, 1.4f * k, 0);
    }
  }
  if (amount <= 0) return;  // SPARKS off: the slash alone
  // Sparks, white-hot and cooling to the saber's colour. every number comes from `h`, so a spark keeps its path from frame to frame: draw the
  // same count of numbers for each one, always.
  uint32_t h = ((uint32_t)(int64_t)(f.t * 1000) * 2654435761u ^ (uint32_t)f.color) | 1;
  auto rnd = [&] { h ^= h << 13, h ^= h >> 17, h ^= h << 5; return (h & 0xffff) / 65535.0f; };
  float nx = f.normal.x, ny = f.normal.y;
  const float nl = std::sqrt(nx * nx + ny * ny);
  if (nl > 0.1f) nx /= nl, ny /= nl;
  else nx = -dy, ny = dx;
  const float many = amount * fxGain(0.25f, 1.6f);
  // one spark at `from`, velocity v, slowed by the air and pulled down; its tail reaches `tail` seconds back along the path
  auto spark = [&](const game::Vec3 &from, const float v[3], float life, float tail, float drag, float width, float bright) {
    if (age >= life) return;
    auto at = [&](float t) {
      const float go = (1 - std::exp(-drag * t)) / drag;
      return game::Vec3{from.x + v[0] * go, from.y + v[1] * go - 2.2f * t * t, from.z + v[2] * go};
    };
    const float u = age / life, k = power * bright * (1 - u * u * u), white = 1 - u * u;
    const game::Vec3 head = at(age), end = at(std::max(0.0f, age - tail));
    const float r = std::max(width, 0.0011f * eyeDist(g.vp, head.x, head.y, head.z));  // never thinner than about a pixel
    float c[3];
    for (int i = 0; i < 3; i++) c[i] = colour[i] + ((pal().mono ? 0.9f : 1.0f) - colour[i]) * white * 0.85f;
    if (width < 0.004f) return g.beam(head, end, r, r * 0.4f, c, k, 0.2f * k);
    // the big ones come to a point at both ends, with a tinted glow round them
    const game::Vec3 mid = at(std::max(0.0f, age - tail * 0.3f));
    for (const bool core : {true, false}) {
      const float *q = core ? c : colour, w = core ? r : r * 4, b = core ? k : 0.35f * k;
      g.beam(head, mid, w * 0.15f, w, q, b, b), g.beam(mid, end, w, w * 0.2f, q, b, 0.15f * b);
    }
  };
  // the burst: long streaks all round the block
  const int burst = (int)(30 * many), jet = (int)(110 * many);
  for (int i = 0; i < burst; i++) {
    const float a = 6.2831853f * (i + rnd()) / burst, speed = 3.5f + 5.5f * rnd(), ca = std::cos(a), sa = std::sin(a), start = 0.06f + 0.1f * rnd(), away = 0.4f - 2.6f * rnd();
    const float way[2] = {dx * ca + nx * sa, dy * ca + ny * sa}, v[3] = {way[0] * speed, way[1] * speed, away};  // z: mostly away from the player's face
    spark({f.pos.x + way[0] * start, f.pos.y + way[1] * start, z}, v, 0.22f + 0.14f * rnd(), 0.055f, 5.0f, 0.0065f, 1.6f);
  }
  // the jet: a dense spray out of the cut, the way the blade went
  for (int i = 0; i < jet; i++) {
    const float q = rnd() + rnd() - 1, spread = 0.42f * q, speed = 3.0f + 9.0f * rnd(), ca = std::cos(spread), sa = std::sin(spread), back = 0.18f * (rnd() - 0.5f), away = 0.5f - 2.5f * rnd();
    const float v[3] = {(dx * ca + nx * sa) * speed, (dy * ca + ny * sa) * speed, away};
    spark({f.pos.x + dx * back, f.pos.y + dy * back, z + 0.3f * (rnd() - 0.5f)}, v, 0.22f + 0.22f * rnd(), 0.045f, 4.0f, 0.0032f, 1.3f);
  }
}

// The window-sized floating-point target the scene is drawn into, and the chain of smaller ones the glow is blurred in.
struct Post {
  unsigned fbo = 0, scene = 0, depth = 0, mip[5] = {}, mipFbo[5] = {};
  int w = 0, h = 0;
} post;

// RGBA16F colour target + framebuffer, linear filtered, clamped. returns the texture.
unsigned makeTarget(int w, int h, unsigned &fbo) {
  unsigned tex;
  glCreateTextures(GL_TEXTURE_2D, 1, &tex);
  glTextureStorage2D(tex, 1, GL_RGBA16F, w, h);
  glTextureParameteri(tex, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTextureParameteri(tex, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTextureParameteri(tex, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTextureParameteri(tex, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glCreateFramebuffers(1, &fbo);
  glNamedFramebufferTexture(fbo, GL_COLOR_ATTACHMENT0, tex, 0);
  return tex;
}

// deletes all bloom targets (on resize).
void freePost() {
  if (!post.fbo) return;
  glDeleteFramebuffers(1, &post.fbo);
  glDeleteTextures(1, &post.scene);
  glDeleteRenderbuffers(1, &post.depth);
  for (int i = 0; i < 5; i++) glDeleteFramebuffers(1, &post.mipFbo[i]), glDeleteTextures(1, &post.mip[i]);
  post = Post();
}

}  // namespace

// binds the HDR scene target (recreated if the size changed) for drawing; pair with postEnd().
bool postBegin(int w, int h) {
  if (post.w != w || post.h != h) {
    freePost();
    post.w = w, post.h = h;
    post.scene = makeTarget(w, h, post.fbo);
    glCreateRenderbuffers(1, &post.depth);
    glNamedRenderbufferStorage(post.depth, GL_DEPTH_COMPONENT32F, w, h);
    glNamedFramebufferRenderbuffer(post.fbo, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, post.depth);
    for (int i = 0; i < 5; i++) post.mip[i] = makeTarget(std::max(1, w >> (i + 1)), std::max(1, h >> (i + 1)), post.mipFbo[i]);
  }
  glBindFramebuffer(GL_FRAMEBUFFER, post.fbo);
  glViewport(0, 0, w, h);
  return true;
}

// bloom: bright-pass+downsample chain (5 levels), upsample-add back up, then composite scene + bloom*lastBloom with a shoulder
// tone map to the default framebuffer. no-op if postBegin was never called.
void postEnd() {
  if (!post.fbo) return;
  glDisable(GL_DEPTH_TEST);
  glBindVertexArray(gfx.emptyVao);
  auto size = [&](int i, int &w, int &h) { w = std::max(1, post.w >> (i + 1)), h = std::max(1, post.h >> (i + 1)); };
  glUseProgram(gfx.downProg);
  glUniform1i(glGetUniformLocation(gfx.downProg, "src"), 0);
  for (int i = 0; i < 5; i++) {
    int w, h, sw = post.w, sh = post.h;
    size(i, w, h);
    if (i) size(i - 1, sw, sh);
    glBindFramebuffer(GL_FRAMEBUFFER, post.mipFbo[i]);
    glViewport(0, 0, w, h);
    glBindTextureUnit(0, i ? post.mip[i - 1] : post.scene);
    glUniform2f(glGetUniformLocation(gfx.downProg, "texel"), 1.0f / sw, 1.0f / sh);
    glUniform1f(glGetUniformLocation(gfx.downProg, "threshold"), i ? 0.0f : 0.85f);
    glDrawArrays(GL_TRIANGLES, 0, 3);
  }
  glUseProgram(gfx.upProg);
  glUniform1i(glGetUniformLocation(gfx.upProg, "src"), 0);
  glEnable(GL_BLEND);
  glBlendFunc(GL_ONE, GL_ONE);
  for (int i = 4; i >= 1; i--) {
    int w, h, sw, sh;
    size(i - 1, w, h);
    size(i, sw, sh);
    glBindFramebuffer(GL_FRAMEBUFFER, post.mipFbo[i - 1]);
    glViewport(0, 0, w, h);
    glBindTextureUnit(0, post.mip[i]);
    glUniform2f(glGetUniformLocation(gfx.upProg, "texel"), 1.0f / sw, 1.0f / sh);
    glDrawArrays(GL_TRIANGLES, 0, 3);
  }
  glDisable(GL_BLEND);
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  glViewport(0, 0, post.w, post.h);
  glUseProgram(gfx.compProg);
  glUniform1i(glGetUniformLocation(gfx.compProg, "scene"), 0);
  glUniform1i(glGetUniformLocation(gfx.compProg, "bloom"), 1);
  glUniform1f(glGetUniformLocation(gfx.compProg, "strength"), lastBloom);
  glBindTextureUnit(0, post.scene);
  glBindTextureUnit(1, post.mip[0]);
  glDrawArrays(GL_TRIANGLES, 0, 3);
  glEnable(GL_DEPTH_TEST);
}

bool init() { return initGfx(); }

// head-locked message: a plate 1.1 m ahead of pose (p,q) (scene space, from the headset midpoint) and 0.34 m below the eye
// line, two text lines, no depth test (always on top). used for 'PRESS R3 TO CENTRE THE MENU' before the first recentre.
void hint(const Mat4 &vp, const float p[3], const float q[4], const char *line1, const char *line2) {
  const Mat4 m = translation(p[0], p[1], p[2]) * rotation(q) * translation(0, -0.34f, -1.1f);
  const float back[3] = {0.04f, 0.05f, 0.09f}, gold[3] = {1.0f, 0.8f, 0.2f}, white[3] = {0.9f, 0.92f, 1.0f}, none[3] = {0, 0, 0};
  glDisable(GL_DEPTH_TEST);
  solid(vp, m * translation(0, 0, -0.01f) * scale(1.05f, 0.24f, 0.004f), gfx.cubeVao, 36, back, 0.0f, 0.0f, none);
  TextBatch tb;
  addText(tb, line1, 0, 0.045f, 0, 0.06f, gold);
  addText(tb, line2, 0, -0.045f, 0, 0.034f, white);
  flushText(vp * m, tb);
  glEnable(GL_DEPTH_TEST);
}

// song cover as kArtSize^2 RGB; null clears (a dark placeholder is drawn). haveArt tracks which.
void setArt(const uint8_t *rgb) {
  haveArt = rgb != nullptr;
  if (!rgb) return;
  glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
  glTextureSubImage2D(gfx.artTex, 0, 0, 0, 256, 256, GL_RGB, GL_UNSIGNED_BYTE, rgb);
}

// selects the colour scheme and hand swap used by every later draw.
void setPalette(int id, bool swap) {
  paletteId = std::clamp(id, 0, kPaletteCount - 1);
  paletteSwap = swap;
}
void setEffects(int level) { fxLevel = std::clamp(level, 0, 10); }
void setBlocks(int model) { blockModel = std::clamp(model, 0, kModels); }
void setSabers(int model) { saberModel = std::clamp(model, 0, kSaberModels); }
int sabersCount() { return kSaberModels + 1; }
const char *sabersName(int model) {
  static const char *names[kSaberModels + 1] = {"CLASSIC", "SPIRE", "HELIX", "HEX"};
  return names[std::clamp(model, 0, kSaberModels)];
}
int blocksCount() { return kModels + 1; }
const char *blocksName(int model) {
  static const char *names[kModels + 1] = {"CLASSIC", "DISCS", "FACETS", "MIXED"};
  return names[std::clamp(model, 0, kModels)];
}
int paletteCount() { return kPaletteCount; }
const char *paletteName(int id) { return kPalettes[std::clamp(id, 0, kPaletteCount - 1)].name; }

// clear/fog colour: near-black, tinted by the current section and bar intensity (greys in the mono palette) so fog and clears match.
void background(const Scene &s, float bg[3]) {
  const float tints[6][3] = {{0.10f, 0.14f, 0.28f}, {0.12f, 0.12f, 0.16f}, {0.35f, 0.25f, 0.04f}, {0.45f, 0.08f, 0.08f}, {0.05f, 0.30f, 0.22f}, {0.2f, 0.12f, 0.3f}};
  bg[0] = 0.03f, bg[1] = 0.03f, bg[2] = 0.05f;
  if (!s.song) return;
  for (const auto &b : s.song->bars)
    if (s.now >= b.start && s.now < b.end) {
      const float k = 0.08f + 0.22f * b.intensity;
      for (int i = 0; i < 3; i++) bg[i] = pal().mono ? 0.12f * k : tints[(int)b.section][i] * k;
      break;
    }
}

namespace {

// everything that moves in front of the player: notes, shards, sabers, trails, cut flashes. drawn once as is and, with a stage, once
// mirrored (vp flipped in y); so nothing here may assume which way is up on screen, and every colour must go through solid() or Glow.
// the mirrored pass leaves out what a cut throws off (halves, shards, sparks): too quick to miss in a reflection, and the dearest moment of a frame.
void drawActors(const Mat4 &vp, const Scene &s, const game::Config &cfg, const float bg[3], bool mirrored = false) {
  // Notes still to be cut, far ones first so near ones draw over them.
  static const std::vector<mapper::Note> none;
  const std::vector<mapper::Note> &notes = s.session ? s.session->notes() : s.song ? s.song->maps[s.diff].notes : none;
  const auto first = std::lower_bound(notes.begin(), notes.end(), s.now - 0.2, [](const mapper::Note &n, double v) { return n.time < v; });
  std::vector<const mapper::Note *> visible;
  for (auto it = first; it != notes.end() && it->time - s.now < 80.0 / s.speed; ++it)
    if (!s.session || s.session->state(it - notes.begin()) == game::NoteState::Pending) visible.push_back(&*it);
  for (auto it = visible.rbegin(); it != visible.rend(); ++it) noteBox(**it, cfg, s, vp, bg, mirrored);

  // Cut notes: two hot halves, or (SIMPLE, or nothing known of the cut) shards drifting a little toward the player and shrinking.
  static const float corner[8][3] = {{1, 1, 1}, {-1, 1, 1}, {1, -1, 1}, {-1, -1, 1}, {1, 1, -1}, {-1, 1, -1}, {1, -1, -1}, {-1, -1, -1}};
  const float grey3[3] = {0.5f, 0.5f, 0.5f}, dimGrey[3] = {0.45f, 0.45f, 0.45f};
  const float *shardColour[3] = {noteColour(0), noteColour(1), grey3};
  if (pal().mono) shardColour[hand(1)] = dimGrey;
  if (s.effects && !mirrored)
    for (const Fx &f : *s.effects) {
      const float age = (float)(s.now - f.t);
      if (s.hotCuts && f.normal.x * f.normal.x + f.normal.y * f.normal.y + f.normal.z * f.normal.z > 0.5f) {
        drawSlice(vp, f, age, modelFor(s, f.noteTime), cfg.noteSize, s.maxZ, s.hdr, bg);
        continue;
      }
      if (age < 0 || age > 0.45f) continue;
      const float size = 0.14f * (1 - age / 0.45f);
      for (const auto &c : corner) {
        const float z = f.pos.z + c[2] * age * 0.8f + age * 1.2f;
        const float sx = f.pos.x + c[0] * age * 1.4f, sy = f.pos.y + c[1] * age * 1.4f - age * age * 2;
        if (z + size > s.maxZ || eyeDist(vp, sx, sy, z) < 1.8f * size + 0.15f) continue;  // as for blocks: a shard poking behind the eye plane would vanish
        const float noLamp[3] = {99, 99, 99};
        glossy(vp, translation(sx, sy, z) * rotZ((c[0] + 0.6f * c[1]) * age * 7) * scale(size, size, size), blocks.body[0], shardColour[f.color], 0.0f, bg, noLamp);
      }
    }

  if (s.sabers)
    for (int c = 0; c < 2; c++) drawSaber(vp, s.sabers[c], c, s.plainSabers, s.hdr, bg);

  // Light left behind, last: additive over everything solid.
  Glow g(vp);
  const float power = (s.hdr ? 1.5f : 0.9f) * fxGain(0.5f, 1.3f);
  if (s.trails && s.sabers && !s.plainSabers)
    for (int c = 0; c < 2; c++) addTrail(g, s.trails[c], s.now, pal().glow[hand(c)], power);
  if (s.effects && !mirrored)
    for (const Fx &f : *s.effects) {
      const float age = (float)(s.now - f.t);
      if (age >= 0 && age < 0.45f && f.color < 2) addCutFlash(g, f, age, pal().glow[hand(f.color)], power, !s.sparks ? 0.0f : s.hotCuts ? 1.0f : 0.4f);  // SIMPLE cuts: fewer sparks too
    }
  g.flush();
}

// The catwalk: a glossy deck under the lanes that mirrors the sky, the blocks and the sabers.
// order: deck colour (no depth) -> actors mirrored in y = 0, clipped to the deck by kMirror -> deck depth, so that whatever is drawn next
// (rings reach below the floor) is hidden by it. inv: must come before anything else that writes depth.
void drawStage(const Mat4 &vp, const Scene &s, const game::Config &cfg, const float bg[3]) {
  const Mood m = moodAt(s);
  const game::Vec3 eye = eyeOf(vp);
  if (eye.y < 0.1f) return;  // head on the floor: no mirror to see
  const float halfW = 2 * cfg.laneW + 0.3f, y = -0.01f;
  // tiles, short near the player: see eyeDist
  std::vector<float> v;
  for (float z1 = 1.5f; z1 > -80;) {
    const float z0 = z1 - (z1 > -6 ? 0.5f : 4.0f);
    for (int i = 0; i < 4; i++) {
      const float x0 = halfW * (i * 0.5f - 1), x1 = x0 + halfW * 0.5f;
      const float q[4][2] = {{x0, z1}, {x1, z1}, {x1, z0}, {x0, z0}};
      bool near = false;
      for (const auto &p : q) near |= eyeDist(vp, p[0], y, p[1]) < 0.08f;
      if (near) continue;
      for (int k : {0, 1, 2, 0, 2, 3})
        for (float f : {q[k][0], y, q[k][1], 0.0f, 0.0f, 0.0f}) v.push_back(f);
    }
    z1 = z0;
  }
  if (v.empty()) return;
  const int verts = (int)v.size() / 6;
  glNamedBufferSubData(gfx.fxVbo, 0, v.size() * 4, v.data());
  // the headset leaves the fractal out of the reflection: a second evaluation per pixel is not worth its time there
  skyUniforms(gfx.deckProg, vp, s, m, s.bg > 1 ? fractalWeight(s, m) : 0.0f);
  auto f = [&](const char *n, float x) { glUniform1f(glGetUniformLocation(gfx.deckProg, n), x); };
  f("deck", 1), f("strips", fxGain(0.4f, 1.6f)), f("halfW", halfW), f("phase", m.phase), f("mono", pal().mono ? 1.0f : 0.0f);
  glUniform3f(glGetUniformLocation(gfx.deckProg, "eye"), eye.x, eye.y, eye.z);
  glBindVertexArray(gfx.fxVao);
  glDepthMask(GL_FALSE);
  glDrawArrays(GL_TRIANGLES, 0, verts);
  glDepthMask(GL_TRUE);

  const Mat4 flip = vp * scale(1, -1, 1);
  auto mirror = [&](float w) {
    glProgramUniform4f(gfx.solid, gfx.mir, eye.x, eye.y, eye.z, w);
    glProgramUniform4f(gfx.block, gfx.bMir, eye.x, eye.y, eye.z, w);
    glProgramUniform4f(gfx.halo, gfx.hMir, eye.x, eye.y, eye.z, w);
    glProgramUniform4f(gfx.line, gfx.lineMir, eye.x, eye.y, eye.z, w);
  };
  mirror(halfW - 0.07f);  // inside the light strips
  if (s.bg && s.bg3d) drawRings(flip, s, false);
  drawLasers(flip, s);
  drawActors(flip, s, cfg, bg, true);
  mirror(0);

  glNamedBufferSubData(gfx.fxVbo, 0, v.size() * 4, v.data());
  glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
  glUseProgram(gfx.line);
  glUniformMatrix4fv(gfx.lineVp, 1, GL_FALSE, vp.m);
  glBindVertexArray(gfx.fxVao);
  glDrawArrays(GL_TRIANGLES, 0, verts);
  glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
}

}  // namespace

// one view of the whole scene. caller clears and sets viewport/framebuffer. see file header for draw order and hazards.
void draw(const Mat4 &vp, const Scene &s, const float bg[3]) {
  const game::Config cfg = s.session ? s.session->config() : game::Config();
  crowd = crowdAt(s);
  glEnable(GL_DEPTH_TEST);
  const bool stage = s.stage && s.session && !s.panel;  // not behind menus: tall panels reach below the floor
  if (stage) drawStage(vp, s, cfg, bg);
  if (s.bg) drawBackground(vp, s);  // after the deck, and only round it: the fractal is the dearest thing in the frame
  if (s.bg && s.bg3d) drawRings(vp, s);
  if (stage || (s.stage && s.panel && s.panel->preview)) drawLasers(vp, s);  // behind the Options panel too, to see what EFFECTS does
  Lines lines;
  const float dim[3] = {0.18f, 0.2f, 0.28f}, bright[3] = {0.55f, 0.6f, 0.8f}, bar4[3] = {0.9f, 0.9f, 1.0f};
  const float kHitZ = cfg.hitZ, kLaneW = cfg.laneW;
  // line pieces: a line with an end behind the eye plane vanishes whole, so long and wide lines are cut up and the near pieces dropped
  auto addLine = [&](float ax, float az, float bx, float bz, const float col[3], float piece) {
    const float len = std::sqrt((bx - ax) * (bx - ax) + (bz - az) * (bz - az));
    const int n = std::max(1, (int)std::ceil(len / piece));
    for (int k = 0; k < n; k++) {
      const float u0 = (float)k / n, u1 = (float)(k + 1) / n;
      const float x0 = ax + (bx - ax) * u0, z0 = az + (bz - az) * u0, x1 = ax + (bx - ax) * u1, z1 = az + (bz - az) * u1;
      if (eyeDist(vp, x0, 0, z0) < 0.3f || eyeDist(vp, x1, 0, z1) < 0.3f) continue;
      lines.add(x0, 0, z0, x1, 0, z1, col);
    }
  };
  for (int i = 0; i <= 4; i++) addLine((i - 2) * kLaneW, kHitZ, (i - 2) * kLaneW, -80, dim, 4.0f);
  if (s.song)
    for (size_t i = 0; i < s.song->beats.size(); i++) {
      const double dt = s.song->beats[i] - s.now;
      if (dt < -0.1 || dt > 80.0 / s.speed) continue;
      const float z = kHitZ - (float)dt * s.speed, fade = 1 - (float)(dt * s.speed / 80);
      if (z > s.maxZ) continue;
      const bool down = (int)i % 4 == s.downbeatPhase;
      const float c[3] = {(down ? bar4[0] : dim[0]) * fade, (down ? bar4[1] : dim[1]) * fade, (down ? bar4[2] : dim[2]) * fade};
      addLine(-2 * kLaneW, z, 2 * kLaneW, z, c, 0.25f);
    }
  if (s.panel) lines.v.clear();
  glNamedBufferSubData(gfx.lineVbo, 0, std::min(lines.v.size() * 4, (size_t)(4 << 20)), lines.v.data());
  glUseProgram(gfx.line);
  glUniformMatrix4fv(gfx.lineVp, 1, GL_FALSE, vp.m);
  glBindVertexArray(gfx.lineVao);
  glDrawArrays(GL_LINES, 0, (int)lines.v.size() / 6);

  // Before the sabers: their glow does not write depth, so anything opaque drawn after it would cover it.
  if (s.panel) drawPanel(vp, *s.panel, s.clock, s.plainSabers, s.hdr, bg);

  drawActors(vp, s, cfg, bg);

  // A small HUD below the field: energy, the multiplier, and how far through the song.
  if (s.session) {
    const game::Stats &st = s.session->stats();
    const float cx = 0, y = 0.12f, z = -2.2f;
    const float green[3] = {0.2f, 0.9f, 0.4f}, red[3] = {0.9f, 0.2f, 0.2f}, back[3] = {0.12f, 0.12f, 0.16f}, gold[3] = {1.0f, 0.8f, 0.2f};
    solid(vp, translation(cx, y, z) * scale(2.0f, 0.05f, 0.02f), gfx.cubeVao, 36, back, 0.0f, 0.0f, bg);
    const float e = std::clamp(st.energy, 0.0f, 1.0f);
    solid(vp, translation(cx - 1.0f + e, y, z + 0.011f) * scale(2.0f * e, 0.05f, 0.02f), gfx.cubeVao, 36, e > 0.3f ? green : red, 0.0f, 0.0f, bg);
    const int pips = st.multiplier == 8 ? 4 : st.multiplier == 4 ? 3 : st.multiplier == 2 ? 2 : 1;
    for (int i = 0; i < pips; i++) solid(vp, translation(-0.15f + i * 0.1f, y + 0.12f, z) * scale(0.07f, 0.07f, 0.02f), gfx.cubeVao, 36, gold, 0.0f, 0.0f, bg);
    {
      TextBatch tb;
      char buf[48];
      const float white[3] = {1, 1, 1}, dimc[3] = {0.6f, 0.65f, 0.8f};
      std::snprintf(buf, sizeof buf, "%ld", st.score);
      addText(tb, buf, cx, y + 0.4f, z, 0.17f, white);
      if (st.combo > 1) {
        std::snprintf(buf, sizeof buf, "%dx COMBO", st.combo);
        addText(tb, buf, cx, y + 0.26f, z, 0.075f, dimc);
      }
      flushText(vp, tb);
    }
    if (s.song && s.song->duration > 0) {
      const float p = (float)std::clamp(s.now / s.song->duration, 0.0, 1.0);
      solid(vp, translation(-1.0f + p, y - 0.08f, z) * scale(2.0f * p, 0.015f, 0.02f), gfx.cubeVao, 36, bright, 0.0f, 0.0f, bg);
    }
  }
}

}  // namespace render
