// gx — resolution-independent UI drawing on top of raylib.
//
// raylib's shape functions tessellate into polygons and rely on MSAA or
// supersampling for their edges; rounded outlines and fills use different corner
// maths, and fonts are one atlas stretched to every size. gx replaces that with:
//
//   * shapes evaluated per pixel as signed distance fields, so every edge gets
//     exact one-pixel coverage anti-aliasing at any scale, a pill and the knob
//     inside it are the same curve, and a border is the fill's own outline;
//   * rectangles and axis-aligned strokes snapped to device pixels, so straight
//     edges are sharp instead of smeared across two rows;
//   * text rasterized with stb_truetype at the exact pixel size it is shown at:
//     true fractional advances, kerning, sub-pixel glyph positions, and fallback
//     fonts for scripts the UI face lacks (raylib's fonts truncate every advance
//     to a whole pixel and stretch one atlas to all sizes).
//
// Coordinates are logical units; the current rlgl transform (a uniform scale
// plus a translation, e.g. rlScalef(ui_scale)) maps them to device pixels.
// Single header: #define GX_IMPLEMENTATION in exactly one .c file.
#ifndef GX_H
#define GX_H

#include "raylib.h"

enum { GX_REGULAR = 0, GX_SEMIBOLD = 1, GX_FACES = 2 };

void    gx_init(void);                                    // after InitWindow
void    gx_shutdown(void);                                // before CloseWindow
void    gx_font_face(int face, const char **candidates, int n);   // first existing file wins
void    gx_set_scale(float s);                            // UI scale used to pick font pixel sizes
float   gx_scale(void);

void    gx_rect(Rectangle r, Color c);                    // pixel-snapped solid rectangle
void    gx_grad_v(Rectangle r, Color top, Color bottom);  // pixel-snapped vertical gradient
void    gx_rrect(Rectangle r, float radius, Color fill);
void    gx_rrect_line(Rectangle r, float radius, float thick, Color c);   // stroke inside the edge
void    gx_rrect_box(Rectangle r, float radius, Color fill, float thick, Color border);
void    gx_rrect_tex(Texture2D t, Rectangle src, Rectangle dst, float radius, Color tint);
void    gx_shadow(Rectangle r, float radius, float blur, float dx, float dy, Color c);
void    gx_circle(float cx, float cy, float r, Color c);
void    gx_arc(float cx, float cy, float r_in, float r_out, float deg0, float deg1, Color c);
void    gx_line(Vector2 a, Vector2 b, float thick, Color c);         // butt caps
void    gx_line_round(Vector2 a, Vector2 b, float thick, Color c);   // round caps
void    gx_tri(Vector2 a, Vector2 b, Vector2 c, float corner, Color col);

void    gx_text(int face, const char *s, Vector2 pos, float size, float spacing, Color c);
Vector2 gx_measure(int face, const char *s, float size, float spacing);

void    gx_scissor(Rectangle r);                          // logical rect, honours the transform
void    gx_scissor_end(void);

#endif // GX_H

#ifdef GX_IMPLEMENTATION
#ifndef GX_IMPLEMENTATION_ONCE
#define GX_IMPLEMENTATION_ONCE

#include "rlgl.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define STBTT_STATIC
#define STB_TRUETYPE_IMPLEMENTATION
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#endif
#include "stb_truetype.h"
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

static const char *GX__FS =
"#version 330\n"
"in vec2 fragTexCoord; in vec4 fragColor;\n"
"uniform sampler2D texture0; uniform vec4 colDiffuse;\n"
"uniform vec4 u_uv; uniform vec2 u_size; uniform int u_kind;\n"
"uniform vec4 u_a; uniform vec4 u_b; uniform vec4 u_fill; uniform vec4 u_line;\n"
"out vec4 finalColor;\n"
"float sdRoundBox(vec2 p, vec2 h, float r){ vec2 q = abs(p) - h + r;"
" return length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - r; }\n"
"float sdSeg(vec2 p, vec2 a, vec2 b){ vec2 pa = p - a, ba = b - a;"
" float h = clamp(dot(pa, ba) / dot(ba, ba), 0.0, 1.0); return length(pa - ba * h); }\n"
"float sdOBox(vec2 p, vec2 a, vec2 b, float th){ float l = length(b - a); vec2 d = (b - a) / l;"
" vec2 q = p - (a + b) * 0.5; q = vec2(d.x * q.x + d.y * q.y, -d.y * q.x + d.x * q.y);"
" q = abs(q) - vec2(l, th) * 0.5; return length(max(q, 0.0)) + min(max(q.x, q.y), 0.0); }\n"
"float sdTri(vec2 p, vec2 p0, vec2 p1, vec2 p2){\n"
" vec2 e0 = p1 - p0, e1 = p2 - p1, e2 = p0 - p2; vec2 v0 = p - p0, v1 = p - p1, v2 = p - p2;\n"
" vec2 q0 = v0 - e0 * clamp(dot(v0, e0) / dot(e0, e0), 0.0, 1.0);\n"
" vec2 q1 = v1 - e1 * clamp(dot(v1, e1) / dot(e1, e1), 0.0, 1.0);\n"
" vec2 q2 = v2 - e2 * clamp(dot(v2, e2) / dot(e2, e2), 0.0, 1.0);\n"
" float s = sign(e0.x * e2.y - e0.y * e2.x);\n"
" vec2 d = min(min(vec2(dot(q0, q0), s * (v0.x * e0.y - v0.y * e0.x)),\n"
"                  vec2(dot(q1, q1), s * (v1.x * e1.y - v1.y * e1.x))),\n"
"                  vec2(dot(q2, q2), s * (v2.x * e2.y - v2.y * e2.x)));\n"
" return -sqrt(d.x) * sign(d.y); }\n"
"float cov(float d){ return clamp(0.5 - d, 0.0, 1.0); }\n"
"void main(){\n"
" vec2 uvn = (fragTexCoord - u_uv.xy) / (u_uv.zw - u_uv.xy);\n"
" vec2 p = (uvn - 0.5) * u_size;\n"                    // device px from the quad centre, y down
" float d;\n"
" if (u_kind == 0 || u_kind == 3) d = sdRoundBox(p, u_a.xy, u_a.z);\n"
" else if (u_kind == 1) {\n"                           // ring segment: r_in, r_out, mid angle, half aperture
"   float l = length(p); d = max(l - u_a.y, u_a.x - l);\n"
"   if (u_a.w < 3.14) { float c = cos(u_a.z), s = sin(u_a.z);\n"
"     vec2 q = vec2(p.x * c + p.y * s, -p.x * s + p.y * c);\n"
"     d = max(d, abs(q.y) * cos(u_a.w) - q.x * sin(u_a.w)); }\n"
" }\n"
" else if (u_kind == 2) d = sdTri(p, u_a.xy, u_a.zw, u_b.xy) - u_b.z;\n"
" else d = (u_b.y > 0.5) ? sdSeg(p, u_a.xy, u_a.zw) - u_b.x : sdOBox(p, u_a.xy, u_a.zw, u_b.x * 2.0);\n"
" if (u_kind == 3) {\n"                                // soft shadow: wide falloff instead of 1px coverage
"   float a = 1.0 - smoothstep(-u_a.w, u_a.w, d);\n"
"   finalColor = vec4(u_fill.rgb, u_fill.a * a * a); return; }\n"
" float co = cov(d);\n"
" float t = (u_kind == 0) ? u_a.w : 0.0;\n"
" float ci = (t > 0.0) ? cov(d + t) : co;\n"           // inside of the border ring
" vec4 f = u_fill * texture(texture0, fragTexCoord);\n"
" float af = f.a * ci, al = u_line.a * (co - ci);\n"
" float a = af + al;\n"
" vec3 rgb = (a > 0.0) ? (f.rgb * af + u_line.rgb * al) / a : f.rgb;\n"
" finalColor = vec4(rgb, a);\n"
"}\n";

// ---- text state ----
// Font files: one per face, then the fallbacks (loaded on the first missing glyph).
typedef struct { const char *path; unsigned char *data; stbtt_fontinfo info; int state; float unit; int ascent; } Gx__File;
#define GX__MAXFB 6
#define GX__NFILES (GX_FACES + GX__MAXFB)
// codepoint -> (file, glyph, advance) per face
typedef struct { int cp; short face, file; int glyph, adv; } Gx__Cm;
#define GX__CMN 4096
// rasterized glyph at one pixel size and sub-pixel offset
typedef struct { int glyph; short file, px, sub; short x, y, w, h, ox, oy; } Gx__Gl;   // px 0 = empty
#define GX__GLN 8192
#define GX__AW 2048
#define GX__AH 2048

static struct {
    Shader sh; bool ok;
    int l_uv, l_size, l_kind, l_a, l_b, l_fill, l_line;
    Texture2D white;
    float scale;
    Gx__File files[GX__NFILES];
    Gx__Cm *cm; int ncm;
    Gx__Gl *gl; int ngl; unsigned gen;
    Texture2D atlas; int ax, ay, arow;
    unsigned char lut[256];
} GX;

#ifdef _WIN32
static const char *GX__FALLBACK[] = { "C:/Windows/Fonts/seguisym.ttf", "C:/Windows/Fonts/msyh.ttc",
                                      "C:/Windows/Fonts/malgun.ttf", "C:/Windows/Fonts/YuGothM.ttc" };
#elif defined(__APPLE__)
static const char *GX__FALLBACK[] = { "/System/Library/Fonts/Supplemental/Arial Unicode.ttf",
                                      "/System/Library/Fonts/PingFang.ttc", "/System/Library/Fonts/Apple Symbols.ttf" };
#else
static const char *GX__FALLBACK[] = { "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
                                      "/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc",
                                      "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf" };
#endif

static void gx__text_reset(void) {
    for (int i = 0; i < GX__CMN; i++) GX.cm[i].cp = -1;
    memset(GX.gl, 0, sizeof(Gx__Gl) * GX__GLN);
    GX.ncm = GX.ngl = 0;
    GX.ax = GX.ay = GX.arow = 0;
    GX.gen++;
}

void gx_init(void) {
    memset(&GX, 0, sizeof GX);
    GX.scale = 1.0f;
    GX.sh = LoadShaderFromMemory(NULL, GX__FS);
    GX.ok = GX.sh.id != 0 && GX.sh.id != rlGetShaderIdDefault();
    GX.l_uv = GetShaderLocation(GX.sh, "u_uv");     GX.l_size = GetShaderLocation(GX.sh, "u_size");
    GX.l_kind = GetShaderLocation(GX.sh, "u_kind"); GX.l_a = GetShaderLocation(GX.sh, "u_a");
    GX.l_b = GetShaderLocation(GX.sh, "u_b");       GX.l_fill = GetShaderLocation(GX.sh, "u_fill");
    GX.l_line = GetShaderLocation(GX.sh, "u_line");
    Image im = GenImageColor(2, 2, WHITE);
    GX.white = LoadTextureFromImage(im);
    UnloadImage(im);
    Image at = { calloc((size_t)GX__AW * GX__AH, 2), GX__AW, GX__AH, 1, PIXELFORMAT_UNCOMPRESSED_GRAY_ALPHA };
    GX.atlas = LoadTextureFromImage(at);
    SetTextureFilter(GX.atlas, TEXTURE_FILTER_BILINEAR);
    UnloadImage(at);
    GX.cm = (Gx__Cm *)malloc(sizeof(Gx__Cm) * GX__CMN);
    GX.gl = (Gx__Gl *)malloc(sizeof(Gx__Gl) * GX__GLN);
    gx__text_reset();
    for (unsigned i = 0; i < sizeof GX__FALLBACK / sizeof GX__FALLBACK[0] && i < GX__MAXFB; i++)
        GX.files[GX_FACES + i].path = GX__FALLBACK[i];
    // Coverage -> alpha. Blending happens in gamma space, where light-on-dark
    // text comes out thinner than its coverage; a mild lift restores the weight.
    for (int i = 0; i < 256; i++) GX.lut[i] = (unsigned char)(255.0f * powf(i / 255.0f, 0.80f) + 0.5f);
}

void gx_shutdown(void) {
    for (int f = 0; f < GX__NFILES; f++) if (GX.files[f].data) UnloadFileData(GX.files[f].data);
    free(GX.cm); free(GX.gl);
    UnloadTexture(GX.atlas);
    UnloadTexture(GX.white);
    if (GX.ok) UnloadShader(GX.sh);
    memset(&GX, 0, sizeof GX);
}

static bool gx__file(int f) {                    // load on first use
    Gx__File *F = &GX.files[f];
    if (F->state) return F->state > 0;
    F->state = -1;
    if (!F->path || !FileExists(F->path)) return false;
    int len = 0;
    F->data = LoadFileData(F->path, &len);
    if (!F->data) return false;
    int off = stbtt_GetFontOffsetForIndex(F->data, 0);
    if (off < 0 || !stbtt_InitFont(&F->info, F->data, off)) { UnloadFileData(F->data); F->data = NULL; return false; }
    int asc, desc, gap;
    stbtt_GetFontVMetrics(&F->info, &asc, &desc, &gap);
    F->unit = 1.0f / (float)(asc - desc);        // x pixel height = scale (stbtt_ScaleForPixelHeight)
    F->ascent = asc;
    F->state = 1;
    return true;
}

void gx_font_face(int face, const char **cands, int n) {
    if (face < 0 || face >= GX_FACES || GX.files[face].state > 0) return;
    for (int i = 0; i < n; i++) {
        GX.files[face].path = cands[i]; GX.files[face].state = 0;
        if (gx__file(face)) return;
    }
}

void  gx_set_scale(float s) { GX.scale = (s > 0.1f) ? s : 1.0f; }
float gx_scale(void) { return GX.scale; }

// ---- transform: logical <-> device pixels ----
typedef struct { float k, tx, ty; } Gx__Xf;
static Gx__Xf gx__xf(void) {
    Matrix m = rlGetMatrixTransform();
    Gx__Xf x = { m.m0, m.m12, m.m13 };
    if (x.k <= 0.0f) x.k = 1.0f;
    return x;
}

static void gx__col(int loc, Color c) {
    float v[4] = { c.r / 255.0f, c.g / 255.0f, c.b / 255.0f, c.a / 255.0f };
    SetShaderValue(GX.sh, loc, v, SHADER_UNIFORM_VEC4);
}

// Draw one shader quad covering the device-pixel box [x0,x1]x[y0,y1].
static void gx__emit(Gx__Xf x, int kind, float x0, float y0, float x1, float y1,
                     const float a[4], const float b[4], Color fill, Color line,
                     unsigned tex, const float uv[4]) {
    static const float uv01[4] = { 0, 0, 1, 1 }, zero[4] = { 0, 0, 0, 0 };
    if (!uv) uv = uv01;
    if (!b) b = zero;
    float size[2] = { x1 - x0, y1 - y0 };
    if (size[0] <= 0 || size[1] <= 0) return;
    BeginShaderMode(GX.sh);
    SetShaderValue(GX.sh, GX.l_uv, uv, SHADER_UNIFORM_VEC4);
    SetShaderValue(GX.sh, GX.l_size, size, SHADER_UNIFORM_VEC2);
    SetShaderValue(GX.sh, GX.l_kind, &kind, SHADER_UNIFORM_INT);
    SetShaderValue(GX.sh, GX.l_a, a, SHADER_UNIFORM_VEC4);
    SetShaderValue(GX.sh, GX.l_b, b, SHADER_UNIFORM_VEC4);
    gx__col(GX.l_fill, fill);
    gx__col(GX.l_line, line);
    float lx0 = (x0 - x.tx) / x.k, ly0 = (y0 - x.ty) / x.k, lx1 = (x1 - x.tx) / x.k, ly1 = (y1 - x.ty) / x.k;
    rlSetTexture(tex ? tex : GX.white.id);
    rlBegin(RL_QUADS);
        rlColor4ub(255, 255, 255, 255);
        rlNormal3f(0.0f, 0.0f, 1.0f);
        rlTexCoord2f(uv[0], uv[1]); rlVertex2f(lx0, ly0);
        rlTexCoord2f(uv[0], uv[3]); rlVertex2f(lx0, ly1);
        rlTexCoord2f(uv[2], uv[3]); rlVertex2f(lx1, ly1);
        rlTexCoord2f(uv[2], uv[1]); rlVertex2f(lx1, ly0);
    rlEnd();
    rlSetTexture(0);
    EndShaderMode();
}

// Device-pixel box of a logical rect, edges on whole pixels (never thinner than 1px).
static bool gx__snap(Gx__Xf x, Rectangle r, float *x0, float *y0, float *x1, float *y1) {
    if (r.width <= 0 || r.height <= 0) return false;
    *x0 = roundf(r.x * x.k + x.tx);              *y0 = roundf(r.y * x.k + x.ty);
    *x1 = roundf((r.x + r.width) * x.k + x.tx);  *y1 = roundf((r.y + r.height) * x.k + x.ty);
    if (*x1 <= *x0) *x1 = *x0 + 1;
    if (*y1 <= *y0) *y1 = *y0 + 1;
    return true;
}
static float gx__stroke(Gx__Xf x, float thick) {
    float t = roundf(thick * x.k);
    return t < 1.0f ? 1.0f : t;
}

void gx_rect(Rectangle r, Color c) {
    Gx__Xf x = gx__xf(); float x0, y0, x1, y1;
    if (c.a == 0 || !gx__snap(x, r, &x0, &y0, &x1, &y1)) return;
    DrawRectangleRec((Rectangle){ (x0 - x.tx) / x.k, (y0 - x.ty) / x.k, (x1 - x0) / x.k, (y1 - y0) / x.k }, c);
}

void gx_grad_v(Rectangle r, Color top, Color bot) {
    Gx__Xf x = gx__xf(); float x0, y0, x1, y1;
    if (!gx__snap(x, r, &x0, &y0, &x1, &y1)) return;
    float lx0 = (x0 - x.tx) / x.k, ly0 = (y0 - x.ty) / x.k, lx1 = (x1 - x.tx) / x.k, ly1 = (y1 - x.ty) / x.k;
    rlSetTexture(GX.white.id);
    rlBegin(RL_QUADS);
        rlNormal3f(0.0f, 0.0f, 1.0f);
        rlColor4ub(top.r, top.g, top.b, top.a); rlTexCoord2f(0, 0); rlVertex2f(lx0, ly0);
        rlColor4ub(bot.r, bot.g, bot.b, bot.a); rlTexCoord2f(0, 1); rlVertex2f(lx0, ly1);
        rlColor4ub(bot.r, bot.g, bot.b, bot.a); rlTexCoord2f(1, 1); rlVertex2f(lx1, ly1);
        rlColor4ub(top.r, top.g, top.b, top.a); rlTexCoord2f(1, 0); rlVertex2f(lx1, ly0);
    rlEnd();
    rlSetTexture(0);
}

static void gx__rrect(Rectangle r, float radius, Color fill, float thick, Color line, bool have_line,
                      Texture2D *tex, Rectangle src) {
    Gx__Xf x = gx__xf(); float x0, y0, x1, y1;
    if (!gx__snap(x, r, &x0, &y0, &x1, &y1)) return;
    float hw = (x1 - x0) * 0.5f, hh = (y1 - y0) * 0.5f;
    float rad = radius * x.k, lim = hw < hh ? hw : hh;
    if (rad > lim) rad = lim;
    if (rad < 0) rad = 0;
    float a[4] = { hw, hh, rad, have_line ? gx__stroke(x, thick) : 0.0f };
    if (!have_line) line = (Color){ 0, 0, 0, 0 };
    if (tex) {
        // texture coordinates follow the 1px AA margin so the image is not rescaled by it
        float w = (float)tex->width, h = (float)tex->height;
        float ux = src.width / (x1 - x0), uy = src.height / (y1 - y0);
        float uv[4] = { (src.x - ux) / w, (src.y - uy) / h, (src.x + src.width + ux) / w, (src.y + src.height + uy) / h };
        gx__emit(x, 0, x0 - 1, y0 - 1, x1 + 1, y1 + 1, a, NULL, fill, line, tex->id, uv);
    } else {
        gx__emit(x, 0, x0 - 1, y0 - 1, x1 + 1, y1 + 1, a, NULL, fill, line, 0, NULL);
    }
}

void gx_rrect(Rectangle r, float radius, Color fill) {
    if (fill.a) gx__rrect(r, radius, fill, 0, fill, false, NULL, (Rectangle){ 0 });
}
void gx_rrect_line(Rectangle r, float radius, float thick, Color c) {
    if (c.a) gx__rrect(r, radius, (Color){ c.r, c.g, c.b, 0 }, thick, c, true, NULL, (Rectangle){ 0 });
}
void gx_rrect_box(Rectangle r, float radius, Color fill, float thick, Color border) {
    gx__rrect(r, radius, fill, thick, border, true, NULL, (Rectangle){ 0 });
}
void gx_rrect_tex(Texture2D t, Rectangle src, Rectangle dst, float radius, Color tint) {
    if (t.id) gx__rrect(dst, radius, tint, 0, tint, false, &t, src);
}

void gx_shadow(Rectangle r, float radius, float blur, float dx, float dy, Color c) {
    Gx__Xf x = gx__xf();
    if (c.a == 0 || r.width <= 0 || r.height <= 0) return;
    float x0 = (r.x + dx) * x.k + x.tx, y0 = (r.y + dy) * x.k + x.ty;
    float x1 = x0 + r.width * x.k, y1 = y0 + r.height * x.k;
    float b = blur * x.k; if (b < 1) b = 1;
    float hw = (x1 - x0) * 0.5f, hh = (y1 - y0) * 0.5f, rad = radius * x.k, lim = hw < hh ? hw : hh;
    if (rad > lim) rad = lim;
    float a[4] = { hw, hh, rad, b };
    gx__emit(x, 3, x0 - b - 1, y0 - b - 1, x1 + b + 1, y1 + b + 1, a, NULL, c, c, 0, NULL);
}

void gx_circle(float cx, float cy, float r, Color c) {
    Gx__Xf x = gx__xf();
    if (c.a == 0 || r <= 0) return;
    float dx = cx * x.k + x.tx, dy = cy * x.k + x.ty, dr = r * x.k;
    float e = ceilf(dr) + 1;
    // an even box around the centre keeps the SDF origin exactly on (dx, dy)
    float a[4] = { dr, dr, dr, 0 };
    gx__emit(x, 0, dx - e, dy - e, dx + e, dy + e, a, NULL, c, (Color){ 0, 0, 0, 0 }, 0, NULL);
}

void gx_arc(float cx, float cy, float r_in, float r_out, float deg0, float deg1, Color c) {
    Gx__Xf x = gx__xf();
    if (c.a == 0 || r_out <= 0) return;
    float dx = cx * x.k + x.tx, dy = cy * x.k + x.ty;
    float ro = r_out * x.k, ri = r_in * x.k;
    if (ri <= 0) ri = -4.0f;                     // solid centre: no inner edge to anti-alias
    float e = ceilf(ro) + 1;
    float span = fabsf(deg1 - deg0);
    float mid = (deg0 + deg1) * 0.5f * DEG2RAD;
    float ap = (span >= 359.9f) ? 4.0f : span * 0.5f * DEG2RAD;
    float a[4] = { ri, ro, mid, ap };
    gx__emit(x, 1, dx - e, dy - e, dx + e, dy + e, a, NULL, c, (Color){ 0, 0, 0, 0 }, 0, NULL);
}

static void gx__line(Vector2 p, Vector2 q, float thick, Color c, bool round) {
    Gx__Xf x = gx__xf();
    if (c.a == 0 || thick <= 0) return;
    if (p.x == q.x || p.y == q.y) {              // axis-aligned: a snapped (rounded) rectangle
        float t = gx__stroke(x, thick) / x.k;    // logical thickness of a whole-pixel stroke
        float cap = round ? t * 0.5f : 0.0f;
        Rectangle r;
        if (p.y == q.y) {
            float lo = p.x < q.x ? p.x : q.x, hi = p.x < q.x ? q.x : p.x;
            float dy = roundf((p.y - t * 0.5f) * x.k + x.ty);
            r = (Rectangle){ lo - cap, (dy - x.ty) / x.k, hi - lo + 2 * cap, t };
        } else {
            float lo = p.y < q.y ? p.y : q.y, hi = p.y < q.y ? q.y : p.y;
            float dx = roundf((p.x - t * 0.5f) * x.k + x.tx);
            r = (Rectangle){ (dx - x.tx) / x.k, lo - cap, t, hi - lo + 2 * cap };
        }
        if (r.width <= 0 || r.height <= 0) return;
        if (round) gx_rrect(r, t * 0.5f, c); else gx_rect(r, c);
        return;
    }
    float ax = p.x * x.k + x.tx, ay = p.y * x.k + x.ty, bx = q.x * x.k + x.tx, by = q.y * x.k + x.ty;
    float ht = thick * x.k * 0.5f, e = ht + 2;
    float x0 = floorf((ax < bx ? ax : bx) - e), x1 = ceilf((ax > bx ? ax : bx) + e);
    float y0 = floorf((ay < by ? ay : by) - e), y1 = ceilf((ay > by ? ay : by) + e);
    float mx = (x0 + x1) * 0.5f, my = (y0 + y1) * 0.5f;
    float a[4] = { ax - mx, ay - my, bx - mx, by - my }, b[4] = { ht, round ? 1.0f : 0.0f, 0, 0 };
    gx__emit(x, 4, x0, y0, x1, y1, a, b, c, (Color){ 0, 0, 0, 0 }, 0, NULL);
}
void gx_line(Vector2 a, Vector2 b, float thick, Color c)       { gx__line(a, b, thick, c, false); }
void gx_line_round(Vector2 a, Vector2 b, float thick, Color c) { gx__line(a, b, thick, c, true); }

void gx_tri(Vector2 p0, Vector2 p1, Vector2 p2, float corner, Color col) {
    Gx__Xf x = gx__xf();
    if (col.a == 0) return;
    Vector2 v[3] = { { p0.x * x.k + x.tx, p0.y * x.k + x.ty }, { p1.x * x.k + x.tx, p1.y * x.k + x.ty },
                     { p2.x * x.k + x.tx, p2.y * x.k + x.ty } };
    float rc = corner * x.k;
    if (rc > 0) {
        // Shrink toward the incentre by the corner radius; the SDF grows it back,
        // so the rounded triangle keeps the outline of the sharp one.
        float la = hypotf(v[1].x - v[2].x, v[1].y - v[2].y), lb = hypotf(v[0].x - v[2].x, v[0].y - v[2].y),
              lc = hypotf(v[0].x - v[1].x, v[0].y - v[1].y), per = la + lb + lc;
        float area = fabsf((v[1].x - v[0].x) * (v[2].y - v[0].y) - (v[2].x - v[0].x) * (v[1].y - v[0].y)) * 0.5f;
        float inr = (per > 0) ? 2 * area / per : 0;
        if (inr > 0.01f) {
            if (rc > inr * 0.9f) rc = inr * 0.9f;
            float ix = (la * v[0].x + lb * v[1].x + lc * v[2].x) / per, iy = (la * v[0].y + lb * v[1].y + lc * v[2].y) / per;
            float f = (inr - rc) / inr;
            for (int i = 0; i < 3; i++) { v[i].x = ix + (v[i].x - ix) * f; v[i].y = iy + (v[i].y - iy) * f; }
        } else rc = 0;
    }
    float x0 = v[0].x, x1 = v[0].x, y0 = v[0].y, y1 = v[0].y;
    for (int i = 1; i < 3; i++) {
        if (v[i].x < x0) x0 = v[i].x;
        if (v[i].x > x1) x1 = v[i].x;
        if (v[i].y < y0) y0 = v[i].y;
        if (v[i].y > y1) y1 = v[i].y;
    }
    x0 = floorf(x0 - rc - 2); y0 = floorf(y0 - rc - 2); x1 = ceilf(x1 + rc + 2); y1 = ceilf(y1 + rc + 2);
    float mx = (x0 + x1) * 0.5f, my = (y0 + y1) * 0.5f;
    float a[4] = { v[0].x - mx, v[0].y - my, v[1].x - mx, v[1].y - my }, b[4] = { v[2].x - mx, v[2].y - my, rc, 0 };
    gx__emit(x, 2, x0, y0, x1, y1, a, b, col, (Color){ 0, 0, 0, 0 }, 0, NULL);
}

// ---- text ----
static Gx__Cm *gx__cmap(int face, int cp) {
    unsigned h = ((unsigned)cp * 2654435761u ^ (unsigned)face * 40503u) & (GX__CMN - 1);
    for (;; h = (h + 1) & (GX__CMN - 1)) {
        Gx__Cm *e = &GX.cm[h];
        if (e->cp == cp && e->face == face) return e;
        if (e->cp < 0) break;
    }
    if (GX.ncm > GX__CMN * 3 / 4) {              // table full: start over (glyph bitmaps stay valid)
        for (int i = 0; i < GX__CMN; i++) GX.cm[i].cp = -1;
        GX.ncm = 0;
        h = ((unsigned)cp * 2654435761u ^ (unsigned)face * 40503u) & (GX__CMN - 1);
    }
    Gx__Cm *e = &GX.cm[h];
    e->cp = cp; e->face = (short)face; e->file = (short)face;
    e->glyph = stbtt_FindGlyphIndex(&GX.files[face].info, cp);
    if (!e->glyph && cp > 0x20) {
        for (int f = GX_FACES; f < GX__NFILES; f++) {
            if (!gx__file(f)) continue;
            int g = stbtt_FindGlyphIndex(&GX.files[f].info, cp);
            if (g) { e->file = (short)f; e->glyph = g; break; }
        }
    }
    int lsb;
    stbtt_GetGlyphHMetrics(&GX.files[e->file].info, e->glyph, &e->adv, &lsb);
    GX.ncm++;
    return e;
}

static Gx__Gl *gx__glyph(int file, int glyph, int px, int sub, int nsub) {
    unsigned h = ((unsigned)glyph * 2654435761u ^ (unsigned)px * 97u ^ (unsigned)sub * 8191u ^ (unsigned)file * 131071u) & (GX__GLN - 1);
    for (;; h = (h + 1) & (GX__GLN - 1)) {
        Gx__Gl *e = &GX.gl[h];
        if (!e->px) break;
        if (e->glyph == glyph && e->file == file && e->px == px && e->sub == sub) return e;
    }
    const stbtt_fontinfo *info = &GX.files[file].info;
    float sc = (float)px * GX.files[file].unit, shift = (float)sub / (float)nsub;
    int x0, y0, x1, y1;
    stbtt_GetGlyphBitmapBoxSubpixel(info, glyph, sc, sc, shift, 0, &x0, &y0, &x1, &y1);
    int w = x1 - x0, hgt = y1 - y0;
    if (w < 0) w = 0;
    if (hgt < 0) hgt = 0;
    int cw = w + 2, ch = hgt + 2;                // a clear 1px frame around every glyph
    if (w > 0 && hgt > 0) {
        if (GX.ax + cw > GX__AW) { GX.ax = 0; GX.ay += GX.arow; GX.arow = 0; }
        if (GX.ay + ch > GX__AH || GX.ngl > GX__GLN * 3 / 4 || cw > GX__AW) {
            rlDrawRenderBatchActive();            // queued glyphs still point at the old layout
            gx__text_reset();
            return NULL;                          // caller starts the string over
        }
    }
    Gx__Gl *e = &GX.gl[h];
    e->glyph = glyph; e->file = (short)file; e->px = (short)px; e->sub = (short)sub;
    e->w = (short)w; e->h = (short)hgt; e->ox = (short)x0; e->oy = (short)y0; e->x = e->y = 0;
    GX.ngl++;
    if (w > 0 && hgt > 0) {
        unsigned char *cov = (unsigned char *)calloc((size_t)w * hgt, 1);
        unsigned char *cell = (unsigned char *)calloc((size_t)cw * ch, 2);
        stbtt_MakeGlyphBitmapSubpixel(info, cov, w, hgt, w, sc, sc, shift, 0, glyph);
        for (int y = 0; y < hgt; y++)
            for (int x = 0; x < w; x++) {
                unsigned char *o = cell + ((size_t)(y + 1) * cw + (x + 1)) * 2;
                o[0] = 255; o[1] = GX.lut[cov[(size_t)y * w + x]];
            }
        for (size_t i = 0; i < (size_t)cw * ch; i++) cell[i * 2] = 255;
        UpdateTextureRec(GX.atlas, (Rectangle){ (float)GX.ax, (float)GX.ay, (float)cw, (float)ch }, cell);
        e->x = (short)(GX.ax + 1); e->y = (short)(GX.ay + 1);
        GX.ax += cw;
        if (ch > GX.arow) GX.arow = ch;
        free(cov); free(cell);
    }
    return e;
}

static int gx__nsub(int px) { return px <= 26 ? 3 : px <= 40 ? 2 : 1; }

// Walk a string: per glyph its cmap entry and pen position (device px, before
// rounding). Returns the advance of the whole run. `emit` may be NULL (measure).
typedef struct { short x, y, w, h; float dx, dy; } Gx__Quad;
static float gx__run(int face, const char *s, int px, float sp, Gx__Quad *q, int cap, int *nq, float pen0, float base, bool *again) {
    float pen = pen0;
    int prev_g = 0, prev_f = -1, count = 0, nsub = gx__nsub(px);
    if (nq) *nq = 0;
    for (int i = 0; s[i];) {
        int n = 0, cp = GetCodepointNext(s + i, &n);
        i += n;
        if (cp == '\n' || cp == '\r') continue;
        if (cp == '\t') cp = ' ';
        Gx__Cm *cm = gx__cmap(face, cp);
        float sc = (float)px * GX.files[cm->file].unit;
        if (count) pen += sp;
        if (prev_f == cm->file && prev_g && cm->glyph)
            pen += sc * (float)stbtt_GetGlyphKernAdvance(&GX.files[cm->file].info, prev_g, cm->glyph);
        if (q && *nq < cap) {
            int qi = (int)floorf(pen * nsub + 0.5f);
            int xi = (int)floorf((float)qi / (float)nsub);
            int sub = qi - xi * nsub;
            Gx__Gl *g = gx__glyph(cm->file, cm->glyph, px, sub, nsub);
            if (!g) { *again = true; return 0; }
            if (g->w > 0) q[(*nq)++] = (Gx__Quad){ g->x, g->y, g->w, g->h, (float)(xi + g->ox), base + (float)g->oy };
        }
        pen += sc * (float)cm->adv;
        prev_g = cm->glyph; prev_f = cm->file; count++;
    }
    return pen - pen0;
}

void gx_text(int face, const char *s, Vector2 pos, float size, float spacing, Color c) {
    if (!s || !*s || c.a == 0) return;
    if (face < 0 || face >= GX_FACES) face = 0;
    Gx__Xf x = gx__xf();
    if (GX.files[face].state <= 0) {             // no UI font on this system: raylib's built-in
        DrawTextEx(GetFontDefault(), s, pos, size, spacing + 1, c);
        return;
    }
    int px = (int)(size * x.k + 0.5f);
    if (px < 5) px = 5;
    if (px > 300) px = 300;
    float sc = (float)px * GX.files[face].unit;
    float pen0 = roundf(pos.x * x.k + x.tx);
    float base = roundf(pos.y * x.k + x.ty) + (float)(int)((float)GX.files[face].ascent * sc);
    enum { CAP = 384 };
    Gx__Quad q[CAP]; int nq = 0;
    for (int attempt = 0; attempt < 2; attempt++) {
        bool again = false;
        gx__run(face, s, px, spacing * x.k, q, CAP, &nq, pen0, base, &again);
        if (!again) break;
        nq = 0;
    }
    if (!nq) return;
    rlSetTexture(GX.atlas.id);
    rlBegin(RL_QUADS);
        rlColor4ub(c.r, c.g, c.b, c.a);
        rlNormal3f(0.0f, 0.0f, 1.0f);
        for (int i = 0; i < nq; i++) {
            float u0 = q[i].x / (float)GX__AW, v0 = q[i].y / (float)GX__AH;
            float u1 = (q[i].x + q[i].w) / (float)GX__AW, v1 = (q[i].y + q[i].h) / (float)GX__AH;
            float lx0 = (q[i].dx - x.tx) / x.k, ly0 = (q[i].dy - x.ty) / x.k;
            float lx1 = (q[i].dx + q[i].w - x.tx) / x.k, ly1 = (q[i].dy + q[i].h - x.ty) / x.k;
            rlTexCoord2f(u0, v0); rlVertex2f(lx0, ly0);
            rlTexCoord2f(u0, v1); rlVertex2f(lx0, ly1);
            rlTexCoord2f(u1, v1); rlVertex2f(lx1, ly1);
            rlTexCoord2f(u1, v0); rlVertex2f(lx1, ly0);
        }
    rlEnd();
    rlSetTexture(0);
}

Vector2 gx_measure(int face, const char *s, float size, float spacing) {
    Vector2 out = { 0, size };
    if (!s || !*s) return out;
    if (face < 0 || face >= GX_FACES) face = 0;
    if (GX.files[face].state <= 0) return MeasureTextEx(GetFontDefault(), s, size, spacing + 1);
    float k = GX.scale;
    int px = (int)(size * k + 0.5f);
    if (px < 5) px = 5;
    if (px > 300) px = 300;
    out.x = gx__run(face, s, px, spacing * k, NULL, 0, NULL, 0, 0, NULL) / k;
    return out;
}

void gx_scissor(Rectangle r) {
    Gx__Xf x = gx__xf();
    int x0 = (int)floorf(r.x * x.k + x.tx), y0 = (int)floorf(r.y * x.k + x.ty);
    int x1 = (int)ceilf((r.x + r.width) * x.k + x.tx), y1 = (int)ceilf((r.y + r.height) * x.k + x.ty);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    BeginScissorMode(x0, y0, x1 > x0 ? x1 - x0 : 0, y1 > y0 ? y1 - y0 : 0);
}
void gx_scissor_end(void) { EndScissorMode(); }

#endif // GX_IMPLEMENTATION_ONCE
#endif // GX_IMPLEMENTATION
