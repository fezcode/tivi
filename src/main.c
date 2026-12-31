// tivi — a resizable, native video player in the visual style of Timp.
// raylib for the window/UI/GPU/audio, FFmpeg (player.c) for all-codec decode,
// libass (subs.c) for subtitles. Borderless + resizable, letterboxed video,
// auto-hiding controls, video adjustments, and VLC-style track/subtitle/playlist
// handling.
#include "raylib.h"
#include "icon.h"
#include "rlgl.h"

#include "player.h"
#include "subs.h"
#include "yuvtex.h"
#include "audio_out.h"
#include "playlist.h"
#include "osvideo.h"
#include "viconfig.h"
#include "mediakeys.h"
#include "singleinst.h"
#include "menubar.h"
#include "watch.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define TIVI_VERSION "0.6.4"

// All UI drawing goes through gx: shapes are anti-aliased analytically and text is
// rasterized at its on-screen pixel size, so the UI renders straight to the
// backbuffer at native resolution (and scales with the monitor's DPI).
#define GX_IMPLEMENTATION
#include "gx.h"

// ---------- palette (Timp-style color themes, selectable in Settings) ----------
static Color BG0, BG1, TXT, MUT, TRK, ACCENT;

typedef struct { const char *name; Color bg0, bg1, txt, mut, trk, accent; } Theme;
static const Theme THEMES[] = {
    { "Mist",   { 40,44,52,255 }, { 29,32,39,255 }, { 236,239,244,255 }, { 150,159,173,255 }, { 66,72,84,255 }, { 122,178,255,255 } },
    { "Ocean",  { 13,16,20,255 }, { 5,7,9,255 }, { 211,224,236,255 }, { 117,136,152,255 }, { 42,52,62,255 }, {  96,160,210,255 } },
    { "Forest", { 13,18,14,255 }, { 5,8,6,255 }, { 215,232,216,255 }, { 122,146,124,255 }, { 44,58,46,255 }, { 110,185,125,255 } },
    { "Rose",   { 20,14,15,255 }, { 9,5,6,255 }, { 238,215,218,255 }, { 156,122,127,255 }, { 64,44,47,255 }, { 214,110,120,255 } },
    { "Slate",  { 16,16,18,255 }, { 6,6,8,255 }, { 224,224,228,255 }, { 134,134,142,255 }, { 52,52,58,255 }, { 168,170,182,255 } },
    { "Gold",   { 18,16,13,255 }, { 8,7,5,255 }, { 236,227,207,255 }, { 150,139,114,255 }, { 60,54,42,255 }, { 201,164, 90,255 } },
};
#define NTHEMES ((int)(sizeof(THEMES) / sizeof(THEMES[0])))
static int g_theme = 0;

// "Adaptive" pseudo-theme (index NTHEMES): the palette drifts toward tints derived
// from the average color of the playing video. Targets are recomputed from a sparse
// pixel grid ~2×/s (negligible cost) and the live palette eases toward them.
static Color g_ad_bg0, g_ad_bg1, g_ad_txt, g_ad_mut, g_ad_trk, g_ad_acc;
static bool  g_ad_have = false;
static double g_ad_last = 0;
static float clampf(float v, float lo, float hi);   // defined below

static Color clerp(Color a, Color b, float t) {
    return (Color){ (unsigned char)(a.r + (b.r - a.r) * t), (unsigned char)(a.g + (b.g - a.g) * t),
                    (unsigned char)(a.b + (b.b - a.b) * t), 255 };
}

static void apply_theme(int idx) {
    if (idx < 0 || idx > NTHEMES) idx = 0;
    g_theme = idx;
    const Theme *t = &THEMES[(idx < NTHEMES) ? idx : 0];   // adaptive seeds from the default
    BG0 = t->bg0; BG1 = t->bg1; TXT = t->txt; MUT = t->mut; TRK = t->trk; ACCENT = t->accent;
    g_ad_have = false;
}

// Derive the adaptive palette targets from the frame's average color.
static void adaptive_targets(float r, float g, float b) {
    Vector3 hsv = ColorToHSV((Color){ (unsigned char)(r * 255), (unsigned char)(g * 255), (unsigned char)(b * 255), 255 });
    float h = hsv.x, s = clampf(hsv.y * 1.5f, 0.30f, 0.72f);
    g_ad_acc = ColorFromHSV(h, s, 0.78f);
    g_ad_bg0 = ColorFromHSV(h, 0.24f, 0.20f);    // lifted well off black: tinted, never a cave
    g_ad_bg1 = ColorFromHSV(h, 0.26f, 0.145f);
    g_ad_trk = ColorFromHSV(h, 0.22f, 0.33f);
    g_ad_mut = ColorFromHSV(h, 0.14f, 0.64f);
    g_ad_txt = ColorFromHSV(h, 0.06f, 0.93f);
    g_ad_have = true;
}

// The app identity stays consistent when the interface theme changes.
static void set_app_icon(void) {
    // Match the executable icon at title-bar, taskbar and Alt-Tab sizes.
    {
        static const int sizes[] = { 16, 24, 32, 48, 64 };
        Image icons[sizeof(sizes) / sizeof(sizes[0])];
        const int count = (int)(sizeof(sizes) / sizeof(sizes[0]));
        for (int i = 0; i < count; i++) {
            icons[i] = (Image){ MemAlloc(sizes[i] * sizes[i] * 4), sizes[i], sizes[i],
                                1, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8 };
            icon_render_rgba(icons[i].data, sizes[i]);
        }
        SetWindowIcons(icons, count);
        for (int i = 0; i < count; i++) UnloadImage(icons[i]);
    }
}

// ---------- fonts ----------
static const int fBig = GX_SEMIBOLD, fUI = GX_REGULAR, fSmall = GX_REGULAR;

// Platform UI fonts — Segoe UI on Windows; SF Pro for text on macOS (the
// variable SFNS.ttf loads at its Regular default, so the semibold weight falls
// back to Arial Bold, the closest glyf-outline weight stb_truetype can read);
// DejaVu on Linux. First existing candidate wins.
#ifdef _WIN32
static const char *UI_SEMIBOLD[] = { "C:/Windows/Fonts/seguisb.ttf" };
static const char *UI_REGULAR[]  = { "C:/Windows/Fonts/segoeui.ttf" };
#elif defined(__APPLE__)
static const char *UI_SEMIBOLD[] = { "/System/Library/Fonts/Supplemental/Arial Bold.ttf",
                                     "/System/Library/Fonts/Supplemental/Tahoma Bold.ttf",
                                     "/System/Library/Fonts/Supplemental/Trebuchet MS Bold.ttf" };
static const char *UI_REGULAR[]  = { "/System/Library/Fonts/SFNS.ttf",
                                     "/System/Library/Fonts/Supplemental/Arial.ttf",
                                     "/System/Library/Fonts/Supplemental/Tahoma.ttf" };
#else
static const char *UI_SEMIBOLD[] = { "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
                                     "/usr/share/fonts/TTF/DejaVuSans-Bold.ttf" };
static const char *UI_REGULAR[]  = { "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
                                     "/usr/share/fonts/TTF/DejaVuSans.ttf" };
#endif

// ---------- helpers ----------
static float approach(float c, float t, float dt) { return c + (t - c) * (1.0f - expf(-dt * 14.0f)); }
static Color alpha(Color c, unsigned char a) { c.a = a; return c; }
static Color afade(Color c, float f) { c.a = (unsigned char)(c.a * (f < 0 ? 0 : f > 1 ? 1 : f)); return c; }
static float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

// Rounded rect by raylib-style roundness (0..1 of the shorter side), and its 1px outline.
static void rr(Rectangle r, float roundness, Color c) {
    gx_rrect(r, roundness * fminf(r.width, r.height) * 0.5f, c);
}
// Text centred in a box, both ways (Segoe's caps sit a touch above the em centre).
static void text_center(int f, const char *t, Rectangle box, float size, float sp, Color c) {
    Vector2 m = gx_measure(f, t, size, sp);
    gx_text(f, t, (Vector2){ box.x + (box.width - m.x) / 2, box.y + (box.height - size) / 2 - size * 0.06f }, size, sp, c);
}

static void fmt_time(double s, char *buf, int cap) {
    if (s < 0 || s != s) s = 0;
    int t = (int)s, h = t / 3600, m = (t % 3600) / 60, sec = t % 60;
    if (h > 0) snprintf(buf, cap, "%d:%02d:%02d", h, m, sec);
    else       snprintf(buf, cap, "%d:%02d", m, sec);
}

// ---------- scrollable panel viewport ----------
// A panel taller than the window has to scroll, or its last rows are simply
// unreachable. The pattern: clamp the offset against the height measured last
// frame, clip drawing to the viewport, draw shifted by the offset, then measure
// and report the content height back. The playlist keeps its own row-based
// scrolling; everything else goes through here.
typedef struct { Rectangle view; float top; bool inview; } PanelView;

static PanelView panel_scroll_begin(Rectangle panel, float py, Vector2 mp, float *scroll, float content_h) {
    PanelView v;
    v.top  = py - 6;
    v.view = (Rectangle){ panel.x, v.top, panel.width, panel.y + panel.height - 10 - v.top };
    float maxScroll = content_h - v.view.height; if (maxScroll < 0) maxScroll = 0;
    if (*scroll > maxScroll) *scroll = maxScroll;
    if (*scroll < 0) *scroll = 0;
    v.inview = CheckCollisionPointRec(mp, v.view);
    gx_scissor(v.view);
    return v;
}

// Scrolled content fades into the panel at whichever edge has more beyond it,
// instead of being sliced off mid-glyph; plus the scrollbar thumb.
static void scroll_chrome(Rectangle view, Rectangle panel, float scroll, float content_h) {
    if (content_h <= view.height) return;                 // nothing hidden
    float maxScroll = content_h - view.height;
    Color solid = alpha(BG0, 248), clear = alpha(BG0, 0);
    if (scroll > 0.5f)
        gx_grad_v((Rectangle){ panel.x + 1, view.y, panel.width - 2, 16 }, solid, clear);
    if (scroll < maxScroll - 0.5f)
        gx_grad_v((Rectangle){ panel.x + 1, view.y + view.height - 16, panel.width - 2, 16 }, clear, solid);
    float th = fmaxf(view.height * view.height / content_h, 24);
    float ty = view.y + (view.height - th) * (scroll / maxScroll);
    gx_rrect((Rectangle){ panel.x + panel.width - 6, ty, 3, th }, 1.5f, alpha(ACCENT, 140));
}

static void panel_scroll_end(PanelView v, Rectangle panel, float scroll, float content_h) {
    gx_scissor_end();
    scroll_chrome(v.view, panel, scroll, content_h);
}

// "Label            [<]  value  [>]" — the right-aligned stepper used by the
// subtitle settings. Returns -1 / +1 on a click this frame, else 0; the caller
// owns the step so it can pick its own increment.
static void draw_fit(int f, const char *txt, Vector2 pos, float size, float sp, Color c, float maxw);

// "-" "+" "<" ">" drawn as strokes, so they sit dead centre in the button
// (font glyphs carry their own side bearings and baseline).
static void stepper_glyph(Rectangle b, const char *g, Color c) {
    float cx = b.x + b.width / 2, cy = b.y + b.height / 2, k = 4.5f, t = 1.8f;
    switch (g[0]) {
        case '-': gx_line_round((Vector2){ cx - k, cy }, (Vector2){ cx + k, cy }, t, c); break;
        case '+': gx_line_round((Vector2){ cx - k, cy }, (Vector2){ cx + k, cy }, t, c);
                  gx_line_round((Vector2){ cx, cy - k }, (Vector2){ cx, cy + k }, t, c); break;
        case '<': gx_line_round((Vector2){ cx + 2, cy - k }, (Vector2){ cx - 2.5f, cy }, t, c);
                  gx_line_round((Vector2){ cx - 2.5f, cy }, (Vector2){ cx + 2, cy + k }, t, c); break;
        default:  gx_line_round((Vector2){ cx - 2, cy - k }, (Vector2){ cx + 2.5f, cy }, t, c);
                  gx_line_round((Vector2){ cx + 2.5f, cy }, (Vector2){ cx - 2, cy + k }, t, c); break;
    }
}

static int stepper_row(const char *label, const char *value, const char *dec, const char *inc,
                       Rectangle panel, float px, float yy, Vector2 mp, bool active) {
    gx_text(fSmall, label, (Vector2){ px, yy + 4 }, 20, 0.3f, TXT);
    float bw = 168, bx = panel.x + panel.width - 22 - bw;
    Rectangle lb = { bx, yy, 28, 28 }, rb = { bx + bw - 28, yy, 28, 28 };
    bool hl = active && CheckCollisionPointRec(mp, lb), hr = active && CheckCollisionPointRec(mp, rb);
    gx_rrect(lb, 7, hl ? alpha(WHITE, 30) : TRK);
    gx_rrect(rb, 7, hr ? alpha(WHITE, 30) : TRK);
    stepper_glyph(lb, dec, hl ? TXT : alpha(TXT, 215));
    stepper_glyph(rb, inc, hr ? TXT : alpha(TXT, 215));
    // the value is centred between the buttons, and shortened if it cannot fit
    float room = bw - 56 - 12;
    float vw = fminf(gx_measure(fSmall, value, 16, 0.2f).x, room);
    draw_fit(fSmall, value, (Vector2){ bx + 28 + (bw - 56 - vw) / 2, yy + 5 }, 16, 0.2f, ACCENT, room);
    if (IsMouseButtonPressed(MOUSE_BUTTON_LEFT)) { if (hl) return -1; if (hr) return 1; }
    return 0;
}

static void draw_fit(int f, const char *txt, Vector2 pos, float size, float sp, Color c, float maxw) {
    char buf[1024]; snprintf(buf, sizeof(buf), "%s", txt);
    if (gx_measure(f, buf, size, sp).x <= maxw) { gx_text(f, buf, pos, size, sp, c); return; }
    for (int n = (int)strlen(buf); n > 1; n--) {
        buf[n - 1] = 0; char tmp[1032]; snprintf(tmp, sizeof(tmp), "%s…", buf);
        if (gx_measure(f, tmp, size, sp).x <= maxw) { gx_text(f, tmp, pos, size, sp, c); return; }
    }
    gx_text(f, buf, pos, size, sp, c);
}

// ---------- vector icons (distance-field shapes: crisp at any size or DPI) ----------
static float IT = 2.0f;   // icon stroke thickness (logical px)
static void ic_play(float cx, float cy, float r, Color c) {
    gx_tri((Vector2){ cx - r * 0.7f, cy - r }, (Vector2){ cx - r * 0.7f, cy + r }, (Vector2){ cx + r, cy }, r * 0.14f, c);
}
static void ic_pause(float cx, float cy, float r, Color c) {
    float w = r * 0.46f;
    gx_rrect((Rectangle){ cx - r * 0.62f, cy - r, w, 2 * r }, w * 0.3f, c);
    gx_rrect((Rectangle){ cx + r * 0.16f, cy - r, w, 2 * r }, w * 0.3f, c);
}
static void ic_prev(float cx, float cy, float r, Color c) {
    gx_rrect((Rectangle){ cx - r, cy - r, r * 0.28f, 2 * r }, r * 0.1f, c);
    gx_tri((Vector2){ cx + r, cy - r }, (Vector2){ cx - r * 0.35f, cy }, (Vector2){ cx + r, cy + r }, r * 0.12f, c);
}
static void ic_next(float cx, float cy, float r, Color c) {
    gx_rrect((Rectangle){ cx + r - r * 0.28f, cy - r, r * 0.28f, 2 * r }, r * 0.1f, c);
    gx_tri((Vector2){ cx - r, cy - r }, (Vector2){ cx - r, cy + r }, (Vector2){ cx + r * 0.35f, cy }, r * 0.12f, c);
}
static void ic_gear(float cx, float cy, float r, Color c) {
    for (int k = 0; k < 8; k++) {
        float a = k * (PI / 4.0f) + PI / 8.0f;
        gx_line((Vector2){ cx + cosf(a) * r * 0.52f, cy + sinf(a) * r * 0.52f },
                (Vector2){ cx + cosf(a) * r * 1.05f, cy + sinf(a) * r * 1.05f }, r * 0.40f, c);
    }
    gx_arc(cx, cy, r * 0.34f, r * 0.78f, 0, 360, c);   // body + hollow hub
}
static void ic_list(float cx, float cy, float r, Color c) {   // playlist: bulleted lines
    for (int i = 0; i < 3; i++) {
        float yy = cy - r * 0.7f + i * r * 0.7f;
        gx_circle(cx - r * 0.86f, yy, r * 0.15f, c);
        gx_line_round((Vector2){ cx - r * 0.42f, yy }, (Vector2){ cx + r * 0.92f, yy }, IT, c);
    }
}
static void ic_cc(float cx, float cy, float r, Color c) {     // subtitles: framed text lines
    Rectangle b = { cx - r, cy - r * 0.72f, 2 * r, r * 1.44f };
    gx_rrect_line(b, 3.0f, IT, c);
    gx_line_round((Vector2){ b.x + r * 0.42f, cy - r * 0.16f }, (Vector2){ b.x + b.width - r * 0.42f, cy - r * 0.16f }, IT, c);
    gx_line_round((Vector2){ b.x + r * 0.42f, cy + r * 0.30f }, (Vector2){ b.x + b.width - r * 0.92f, cy + r * 0.30f }, IT, c);
}
static void ic_speaker(float cx, float cy, float r, Color c) {
    // body + one cone triangle that overlaps it (two abutting triangles would leave a seam)
    gx_rrect((Rectangle){ cx - r, cy - r * 0.34f, r * 0.62f, r * 0.68f }, r * 0.08f, c);
    gx_tri((Vector2){ cx - r * 0.86f, cy }, (Vector2){ cx + r * 0.18f, cy - r }, (Vector2){ cx + r * 0.18f, cy + r }, r * 0.08f, c);
}
static void ic_audio(float cx, float cy, float r, Color c) {  // speaker + sound waves
    ic_speaker(cx - r * 0.4f, cy, r * 0.86f, c);
    gx_arc(cx - r * 0.22f, cy, r * 0.95f, r * 0.95f + IT, -48, 48, c);
    gx_arc(cx - r * 0.22f, cy, r * 1.36f, r * 1.36f + IT, -48, 48, c);
}
static void ic_speaker_mute(float cx, float cy, float r, Color c) {
    ic_speaker(cx - r * 0.18f, cy, r * 0.86f, c);
    float wx = cx + r * 0.78f, k = r * 0.42f;
    gx_line_round((Vector2){ wx - k, cy - k }, (Vector2){ wx + k, cy + k }, IT, c);
    gx_line_round((Vector2){ wx + k, cy - k }, (Vector2){ wx - k, cy + k }, IT, c);
}
static void ic_notes(float cx, float cy, float r, Color c) {  // audio tracks: beamed eighth notes
    float x1 = cx - r * 0.52f, x2 = cx + r * 0.62f;
    float y1 = cy + r * 0.62f, y2 = cy + r * 0.42f;         // note heads (right one higher)
    float t1 = cy - r * 0.62f, t2 = cy - r * 0.82f;         // stem tops
    gx_circle(x1 - r * 0.14f, y1, r * 0.32f, c);
    gx_circle(x2 - r * 0.14f, y2, r * 0.32f, c);
    gx_line((Vector2){ x1 + r * 0.10f, y1 }, (Vector2){ x1 + r * 0.10f, t1 }, IT, c);
    gx_line((Vector2){ x2 + r * 0.10f, y2 }, (Vector2){ x2 + r * 0.10f, t2 }, IT, c);
    gx_line_round((Vector2){ x1 + r * 0.10f, t1 + r * 0.06f }, (Vector2){ x2 + r * 0.10f, t2 + r * 0.06f }, r * 0.30f, c);   // beam
}
static void ic_adjust(float cx, float cy, float r, Color c) {  // three sliders (knob per row)
    float kf[3] = { 0.66f, 0.34f, 0.74f };
    for (int i = 0; i < 3; i++) {
        float yy = cy - r * 0.72f + i * r * 0.72f;
        gx_line_round((Vector2){ cx - r * 0.92f, yy }, (Vector2){ cx + r * 0.92f, yy }, IT, alpha(c, 170));
        gx_circle(cx - r + 2 * r * kf[i], yy, r * 0.27f, c);
    }
}
static void ic_full(float cx, float cy, float r, Color c) {   // four corner brackets
    float k = r * 0.62f;
    for (int i = 0; i < 4; i++) {
        float sx = (i & 1) ? 1.0f : -1.0f, sy = (i & 2) ? 1.0f : -1.0f;
        Vector2 corner = { cx + sx * r, cy + sy * r };
        gx_line_round(corner, (Vector2){ corner.x - sx * k, corner.y }, IT, c);
        gx_line_round(corner, (Vector2){ corner.x, corner.y - sy * k }, IT, c);
    }
}
static void ic_cross(float cx, float cy, float k, float thick, Color c) {
    gx_line_round((Vector2){ cx - k, cy - k }, (Vector2){ cx + k, cy + k }, thick, c);
    gx_line_round((Vector2){ cx + k, cy - k }, (Vector2){ cx - k, cy + k }, thick, c);
}
// The on/off switch used throughout the panels (54x28, knob concentric with the ends).
static void draw_toggle(float x, float y, bool on) {
    gx_rrect((Rectangle){ x, y, 54, 28 }, 14, on ? ACCENT : TRK);
    gx_circle(on ? x + 40 : x + 14, y + 14, 10, on ? BG1 : alpha(TXT, 215));
}
// One slider gesture at a time: a press on a track captures it until release, so
// a drag keeps following the cursor off the track and never bleeds into the
// slider above or below it.
static int g_slider = 0;
static bool slider_drag(int id, Rectangle hit, Vector2 mp, bool active) {
    if (g_slider == 0 && active && IsMouseButtonPressed(MOUSE_BUTTON_LEFT) && CheckCollisionPointRec(mp, hit)) g_slider = id;
    return g_slider == id && IsMouseButtonDown(MOUSE_BUTTON_LEFT);
}
// Soft plate behind a hovered / active icon button.
static void plate(Rectangle r, float grow, Color c) {
    Rectangle p = { r.x - grow, r.y - grow, r.width + 2 * grow, r.height + 2 * grow };
    gx_rrect(p, fminf(p.width, p.height) * 0.3f, c);
}

// ---------- adjustment shader ----------
static const char *FS_ADJUST =
"#version 330\n"
"in vec2 fragTexCoord; in vec4 fragColor;\n"
"uniform sampler2D texture0; uniform vec4 colDiffuse;\n"
"uniform sampler2D u_texUV;\n"                       // chroma plane (planar path)
"uniform int u_convert;\n"                           // 1 = YUV->RGB, 0 = texture0 is RGB
"uniform vec3 u_c0; uniform vec3 u_c1; uniform vec3 u_c2; uniform vec3 u_yoff;\n"
"uniform float u_bright; uniform float u_contrast; uniform float u_sat; uniform float u_hue; uniform float u_gamma;\n"
"out vec4 finalColor;\n"
"vec3 rgb2hsv(vec3 c){vec4 K=vec4(0.,-1./3.,2./3.,-1.);"
" vec4 p=mix(vec4(c.bg,K.wz),vec4(c.gb,K.xy),step(c.b,c.g));"
" vec4 q=mix(vec4(p.xyw,c.r),vec4(c.r,p.yzx),step(p.x,c.r));"
" float d=q.x-min(q.w,q.y); float e=1.0e-10;"
" return vec3(abs(q.z+(q.w-q.y)/(6.*d+e)), d/(q.x+e), q.x);}\n"
"vec3 hsv2rgb(vec3 c){vec4 K=vec4(1.,2./3.,1./3.,3.);"
" vec3 p=abs(fract(c.xxx+K.xyz)*6.-K.www);"
" return c.z*mix(K.xxx,clamp(p-K.xxx,0.,1.),c.y);}\n"
"void main(){\n"
" vec3 c;\n"
" if (u_convert == 1) {\n"                            // GPU color conversion (NV12/P010)
"   float y = texture(texture0, fragTexCoord).r;\n"
"   vec2 uv = texture(u_texUV, fragTexCoord).rg;\n"
"   c = clamp(u_c0*y + u_c1*uv.x + u_c2*uv.y + u_yoff, 0.0, 1.0);\n"
" } else {\n"                                          // compat: texture0 already RGB
"   c = texture(texture0, fragTexCoord).rgb;\n"
" }\n"
" c = pow(max(c,0.0), vec3(1.0/max(u_gamma,0.01)));\n"
" vec3 hsv = rgb2hsv(c); hsv.x = fract(hsv.x + u_hue/360.0); c = hsv2rgb(hsv);\n"
" c = (c - 0.5) * u_contrast + 0.5;\n"
" c += u_bright;\n"
" float l = dot(c, vec3(0.299,0.587,0.114)); c = mix(vec3(l), c, u_sat);\n"
" finalColor = vec4(clamp(c,0.0,1.0),1.0) * colDiffuse * fragColor;\n"
"}\n";

// ---------- global state ----------
static Player  *P;
static Subs    *SUB;
static Playlist PL;
static ViConfig CFG;

static Texture2D vtex;  static bool vtex_valid; static int vtex_w, vtex_h;
static Texture2D stex;  static bool stex_valid; static int stex_w, stex_h;
static Shader    adjShader; static int locBright, locContrast, locSat, locHue, locGamma;
static int locConvert, locC0, locC1, locC2, locYoff, locTexUV;   // GPU YUV->RGB conversion
static YuvTex    g_yuv;         // Y/UV plane textures for the shader path
static YuvXfm    g_yuv_xfm;     // current YUV->RGB transform
static int       g_perf_vidupd; // perf probe: video texture updates this window

static float g_volume = 0.85f; static bool g_muted = false;
static int   g_repeat = 0;      // 0 off · 1 one · 2 all
static bool  g_aot = false;
static bool  g_letterbox_black = true;   // black letterbox bars vs the warm tint

// subtitle source
enum { SUB_NONE = 0, SUB_EMBEDDED, SUB_EXTERNAL };
static int      g_sub_source = SUB_NONE;
static unsigned g_sub_gen_seen = 0;
static bool     g_subs_on = true;
static char     g_ext_sub_name[256] = "";   // filename of the loaded external subtitle
// Per-file subtitle nudge, + = subtitles appear later. Belongs to the release,
// not the session, so it is remembered per file (watch.h).
static int      g_sub_delay_ms = 0;
#define SUB_DELAY_MAX 600000                // ±10 min — past that it is a different file

// Resume: only offer to pick a file back up when there is something to pick up,
// and never within the closing minute (that is the credits, not the film).
#define RESUME_MIN   30.0
#define RESUME_TAIL  60.0

static bool g_click_pause = true;   // single click on the video toggles play/pause

// panels
enum { PANEL_NONE = 0, PANEL_PLAYLIST, PANEL_AUDIO, PANEL_SUBS, PANEL_ADJUST, PANEL_SETTINGS };
static int g_panel = PANEL_NONE;

// playlist panel interaction (reorder / remove / scroll)
static int    g_pl_scroll = 0;
static float  g_set_scroll = 0;     // settings panel scroll (px)
static float  g_pnl_scroll = 0;     // subtitles / audio / adjustments scroll (px)
static int    g_q_press = -1, g_q_drag = -1, g_q_target = -1;
static float  g_q_press_y = 0;
static double g_q_press_t = 0;

// controls visibility + osd
static float g_ctrl = 1.0f;          // 0..1 alpha
static double g_last_activity = 0;
static char   g_osd[128]; static double g_osd_until = 0;
static char   g_note[192]; static double g_note_until = 0;   // top-right "added" toast
static bool   g_menu_open = false; static Vector2 g_menu_pos; // right-click context menu
static bool   g_shot = false;                                 // TIVI_SHOT dev hook (offscreen render, no side effects)
static bool   g_quit = false;                                 // menu "Exit" → leave main loop
static double g_center_flash = 0;    // play/pause flash timer
static bool   g_center_play = false;

// window / resize
static bool g_fullscreen = false;
static int  g_fs_x, g_fs_y, g_fs_w, g_fs_h;   // geometry to restore when leaving fullscreen
static bool g_maximized = false;
static bool g_fs_was_zoomed = false;   // natively maximized (snap / Win+Up) when fullscreen was entered
static int  g_restore_x, g_restore_y, g_restore_w, g_restore_h;
static bool g_resizing = false; static int g_resize_edge = 0;  // bitmask L1 R2 T4 B8
static float g_fixed_right, g_fixed_bottom;
static bool g_moving = false; static Vector2 g_move_grab;

static void osd(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt); vsnprintf(g_osd, sizeof(g_osd), fmt, ap); va_end(ap);
    g_osd_until = GetTime() + 1.6;
}
static void note(const char *fmt, ...) {   // top-right notification (file added, etc.)
    va_list ap; va_start(ap, fmt); vsnprintf(g_note, sizeof(g_note), fmt, ap); va_end(ap);
    g_note_until = GetTime() + 3.2;
}
static bool is_sub_ext(const char *path) {
    const char *e = GetFileExtension(path);   // includes the dot
    if (!e) return false;
    return !strcmp(e, ".srt") || !strcmp(e, ".ass") || !strcmp(e, ".ssa") ||
           !strcmp(e, ".vtt") || !strcmp(e, ".sub") || !strcmp(e, ".sbv");
}

// ---------- video / subtitle textures ----------
static void destroy_textures(void) {
    if (vtex_valid) { UnloadTexture(vtex); vtex_valid = false; }
    if (stex_valid) { UnloadTexture(stex); stex_valid = false; }
}
static void ensure_vtex(int w, int h) {
    if (vtex_valid && vtex_w == w && vtex_h == h) return;
    if (vtex_valid) UnloadTexture(vtex);
    Image im = GenImageColor(w, h, BLACK);
    vtex = LoadTextureFromImage(im); UnloadImage(im);
    SetTextureFilter(vtex, TEXTURE_FILTER_BILINEAR);
    vtex_valid = true; vtex_w = w; vtex_h = h;
}
static void ensure_stex(int w, int h) {
    if (stex_valid && stex_w == w && stex_h == h) return;
    if (stex_valid) UnloadTexture(stex);
    Image im = GenImageColor(w, h, BLANK);
    stex = LoadTextureFromImage(im); UnloadImage(im);
    SetTextureFilter(stex, TEXTURE_FILTER_BILINEAR);
    SetTextureWrap(stex, TEXTURE_WRAP_CLAMP);
    stex_valid = true; stex_w = w; stex_h = h;
}

// ---------- subtitle source management ----------
static void apply_subtitles_for_new_file(void) {
    g_sub_source = SUB_NONE;
    subs_clear(SUB);
    int cur = player_current_sub(P);
    if (g_subs_on && cur >= 0) {
        if (player_video_width(P) > 0) subs_set_size(SUB, player_video_width(P), player_video_height(P));
        g_sub_source = SUB_EMBEDDED;
        g_sub_gen_seen = player_sub_generation(P) - 1;   // force rebuild next frame
    } else {
        player_set_sub_track(P, -1);
    }
}

// Push the user's font styling (from CFG) into the subtitle renderer.
static void apply_sub_style(void) {
    SubStyle st = { CFG.sub_font, CFG.sub_font_scale, CFG.sub_color, CFG.sub_outline_color, CFG.sub_outline, CFG.sub_shadow };
    subs_set_style(SUB, &st);
}
// Is the current embedded subtitle track authored ASS/SSA (keep its styling) or
// plain text (apply the user font)?
static bool cur_sub_is_ass(void) {
    int cur = player_current_sub(P);
    if (cur < 0) return false;
    for (int i = 0; i < player_track_count(P); i++) {
        const TrackInfo *t = player_track(P, i);
        if (t->kind == TRACK_SUBTITLE && t->stream_index == cur)
            return strstr(t->codec, "ass") != NULL || strstr(t->codec, "ssa") != NULL;
    }
    return false;
}

static void load_external_subs_ex(const char *path, bool auto_found) {
    if (player_video_width(P) > 0) subs_set_size(SUB, player_video_width(P), player_video_height(P));
    if (!subs_load_file(SUB, path)) {
        // Never trade a working embedded track for a broken sidecar: leave the
        // selection alone and rebuild the track subs_load_file may have dropped.
        if (g_sub_source == SUB_EMBEDDED) g_sub_gen_seen = player_sub_generation(P) - 1;
        if (!auto_found) osd("Could not load subtitles");
        return;
    }
    player_set_sub_track(P, -1);
    g_sub_source = SUB_EXTERNAL; g_subs_on = true;
    const char *e = GetFileExtension(path);
    bool styled = e && (!strcmp(e, ".ass") || !strcmp(e, ".ssa"));
    subs_set_plaintext(SUB, !styled);
    snprintf(g_ext_sub_name, sizeof g_ext_sub_name, "%s", GetFileName(path));
    // A manual load answers a click, so it speaks in the OSD; a file we found by
    // ourselves is news, and shares the top-right lane with "Added N files".
    if (auto_found) note("Subtitles: %s", GetFileName(path));
    else            osd("Subtitles: %s", GetFileName(path));
}
static void load_external_subs(const char *path) { load_external_subs_ex(path, false); }

static void apply_adjustments_uniforms(void) {
    SetShaderValue(adjShader, locBright,   &CFG.brightness, SHADER_UNIFORM_FLOAT);
    SetShaderValue(adjShader, locContrast, &CFG.contrast,   SHADER_UNIFORM_FLOAT);
    SetShaderValue(adjShader, locSat,      &CFG.saturation, SHADER_UNIFORM_FLOAT);
    SetShaderValue(adjShader, locHue,      &CFG.hue,        SHADER_UNIFORM_FLOAT);
    SetShaderValue(adjShader, locGamma,    &CFG.gamma,      SHADER_UNIFORM_FLOAT);
}

// ---------- subtitle delay ----------
static void set_sub_delay(int ms) {
    g_sub_delay_ms = (ms >  SUB_DELAY_MAX) ?  SUB_DELAY_MAX :
                     (ms < -SUB_DELAY_MAX) ? -SUB_DELAY_MAX : ms;
    osd("Subtitle delay %s%d ms", g_sub_delay_ms > 0 ? "+" : "", g_sub_delay_ms);
}

// ---------- sidecar subtitles (movie.mkv → movie.srt / movie.en.srt) ----------
// A downloaded subtitle lands next to the video; tivi used to ignore it until
// it was dragged in. On open we scan the folder for files sharing the video's
// stem and take the best one: the preferred language first, then a plain
// `movie.srt`, then any other tag — forced/SDH variants last, since they are
// rarely what someone means by "the subtitles".
static int natcmp(const char *a, const char *b);   // defined with auto-queue below

// ISO 639-1 / 639-2 / English-name aliases for the languages the picker offers.
static const struct { const char *code, *alt3, *name; } SUB_LANGS[] = {
    { "en", "eng", "English" },    { "tr", "tur", "Turkish" }, { "de", "ger", "German" },
    { "fr", "fre", "French" },     { "es", "spa", "Spanish" },  { "it", "ita", "Italian" },
    { "pt", "por", "Portuguese" }, { "ru", "rus", "Russian" },  { "ja", "jpn", "Japanese" },
};
#define NSUBLANGS ((int)(sizeof(SUB_LANGS) / sizeof(SUB_LANGS[0])))

static bool ci_eq(const char *a, const char *b) {
    for (;; a++, b++) {
        int ca = tolower((unsigned char)*a), cb = tolower((unsigned char)*b);
        if (ca != cb) return false;
        if (!ca) return true;
    }
}
static bool ci_eq_len(const char *a, size_t n, const char *b) {   // a[0..n) vs all of b
    for (size_t i = 0; i < n; i++)
        if (!b[i] || tolower((unsigned char)a[i]) != tolower((unsigned char)b[i])) return false;
    return b[n] == 0;
}
static bool ci_find_n(const char *hay, size_t n, const char *needle) {
    size_t m = strlen(needle);
    for (size_t i = 0; m <= n && i + m <= n; i++) {
        size_t k = 0;
        while (k < m && tolower((unsigned char)hay[i + k]) == tolower((unsigned char)needle[k])) k++;
        if (k == m) return true;
    }
    return false;
}

// Does any dot-separated segment of the tag name this language? ("en", "eng",
// "English" all match "en", so "movie.English.forced.srt" is found.)
static bool tag_names_lang(const char *tag, size_t tlen, const char *lang) {
    if (!lang || !*lang) return false;
    const char *alt3 = NULL, *name = NULL;
    for (int i = 0; i < NSUBLANGS; i++)
        if (ci_eq(SUB_LANGS[i].code, lang)) { alt3 = SUB_LANGS[i].alt3; name = SUB_LANGS[i].name; break; }
    const char *s = tag, *end = tag + tlen;
    while (s < end) {
        const char *d = s; while (d < end && *d != '.') d++;
        size_t n = (size_t)(d - s);
        if (ci_eq_len(s, n, lang)) return true;
        if (alt3 && ci_eq_len(s, n, alt3)) return true;
        if (name && ci_eq_len(s, n, name)) return true;
        s = (d < end) ? d + 1 : end;
    }
    return false;
}

typedef struct {
    const char *stem; size_t stemlen;
    const char *lang;
    char best[1024], best_name[288];
    int  best_score;
} Sidecar;

static void sidecar_probe(const char *path, void *ud) {
    Sidecar *sc = (Sidecar *)ud;
    if (!is_sub_ext(path)) return;
    const char *name = GetFileName(path);
    for (size_t i = 0; i < sc->stemlen; i++)
        if (!name[i] || tolower((unsigned char)name[i]) != tolower((unsigned char)sc->stem[i])) return;
    if (name[sc->stemlen] != '.') return;
    const char *rest = name + sc->stemlen + 1;      // "srt" | "en.srt" | "en.forced.srt"
    const char *lastdot = NULL;
    for (const char *p = rest; *p; p++) if (*p == '.') lastdot = p;
    size_t tlen = lastdot ? (size_t)(lastdot - rest) : 0;   // the tag; 0 when there is none
    int score;
    if      (tlen && tag_names_lang(rest, tlen, sc->lang)) score = 0;   // the language asked for
    else if (!tlen)                                        score = 1;   // plain movie.srt
    else if (!sc->lang || !*sc->lang)                      score = 2;   // no preference, any tag
    else                                                   score = 3;   // some other language
    if (tlen && (ci_find_n(rest, tlen, "forced") || ci_find_n(rest, tlen, "sdh"))) score += 4;
    if (score > sc->best_score) return;
    if (score == sc->best_score && sc->best[0] && natcmp(name, sc->best_name) >= 0) return;
    snprintf(sc->best, sizeof sc->best, "%s", path);
    snprintf(sc->best_name, sizeof sc->best_name, "%s", name);
    sc->best_score = score;
}

static void autoload_sidecar_subs(const char *video) {
    if (!CFG.sub_auto || !g_subs_on || !video || !*video) return;
    char dir[1024]; snprintf(dir, sizeof dir, "%s", video);
    char *slash = NULL;
    for (char *p = dir; *p; p++) if (*p == '/' || *p == '\\') slash = p;
    if (!slash)            snprintf(dir, sizeof dir, ".");   // bare name → current directory
    else if (slash == dir) dir[1] = 0;                       // file at the filesystem root
    else                   *slash = 0;
    char stem[512]; snprintf(stem, sizeof stem, "%s", GetFileName(video));
    char *dot = NULL;
    for (char *p = stem; *p; p++) if (*p == '.') dot = p;
    if (dot) *dot = 0;
    if (!stem[0]) return;
    Sidecar sc = { 0 };
    sc.stem = stem; sc.stemlen = strlen(stem); sc.lang = CFG.sub_auto_lang; sc.best_score = 9999;
    os_scan_dir_files(dir, sidecar_probe, &sc);
    if (sc.best[0]) load_external_subs_ex(sc.best, true);
}

// ---------- open a file ----------
// Note where we are in the file that is still open, so reopening it later picks
// up here. A file watched to the end is forgotten instead — resuming at the
// credits is worse than starting over.
static void set_last_file(const char *path) {
    snprintf(CFG.last_file, sizeof CFG.last_file, "%s", (CFG.continue_last && path) ? path : "");
}

static void remember_current(void) {
    if (!player_is_open(P)) return;
    const char *path = player_path(P);
    if (!path || !*path) return;
    double pos = player_position(P), dur = player_duration(P);
    bool finished = player_eof(P) || (dur > 0 && pos >= dur - 10.0);
    WatchEntry e = { finished ? 0.0 : pos, dur, g_sub_delay_ms };
    if (e.position < 5.0 && e.sub_delay_ms == 0) watch_forget(path);
    else watch_put(path, &e);

    // What the next start continues with: this file, or once it is over (the
    // credits count) whatever is queued after it.
    bool over = finished || (dur > RESUME_TAIL * 5 && pos >= dur - RESUME_TAIL);
    int  nxt  = playlist_index(&PL) + 1;
    if (!over) set_last_file(path);
    else set_last_file(!playlist_shuffle(&PL) && nxt < playlist_count(&PL) ? PL.paths[nxt] : NULL);
}

typedef enum { RESUME_NO, RESUME_IF_ENABLED, RESUME_ALWAYS } ResumeMode;

static void load_file_ex(const char *path, ResumeMode resume) {
    if (!path) return;
    remember_current();                    // the outgoing file keeps its place
    if (!player_open(P, path)) { osd("Can't open: %s", player_error(P)); return; }
    if (player_has_video(P)) ensure_vtex(player_video_width(P), player_video_height(P));
    player_set_volume(P, g_muted ? 0.0f : g_volume);
    player_set_speed(P, 1.0);
    apply_subtitles_for_new_file();

    WatchEntry we;
    bool known = watch_get(path, &we);
    g_sub_delay_ms = known ? we.sub_delay_ms : 0;   // the nudge belongs to this file
    autoload_sidecar_subs(path);
    set_last_file(path);

    player_play(P);
    bool want = resume == RESUME_ALWAYS || (resume == RESUME_IF_ENABLED && CFG.resume_playback);
    if (want && known && we.position > RESUME_MIN) {
        double dur = player_duration(P);
        if (dur <= 0 || we.position < dur - RESUME_TAIL) {
            player_seek(P, we.position);
            char t[16]; fmt_time(we.position, t, sizeof t);
            osd("Resumed at %s", t);   // the top-right lane belongs to the queue toasts
        }
    }
    g_last_activity = GetTime();
}
static void load_file(const char *path) { load_file_ex(path, RESUME_IF_ENABLED); }

// Reopen the current file in place (used when a setting like hardware decoding
// only takes effect at decoder-open time), preserving position, speed and state.
static void reload_current(void) {
    if (!player_is_open(P)) return;
    char path[1024]; snprintf(path, sizeof path, "%s", player_path(P));
    double pos = player_position(P), spd = player_speed(P);
    bool was_playing = player_is_playing(P);
    load_file_ex(path, RESUME_NO);   // the seek below is the resume, to the live position
    player_set_speed(P, spd);
    if (pos > 0) player_seek(P, pos);
    if (!was_playing) player_pause(P);
}

// ---------- auto-queue: opening one episode queues the rest of its folder ----------
static bool is_media_ext(const char *path) {   // mirrors the Open dialog filter
    static const char *exts[] = {
        ".mp4", ".mkv", ".webm", ".avi", ".mov", ".m4v", ".wmv", ".flv", ".mpg", ".mpeg",
        ".ts", ".m2ts", ".mts", ".vob", ".ogv", ".3gp", ".divx",
        ".mp3", ".flac", ".wav", ".ogg", ".opus", ".m4a", ".aac", ".wma", ".ac3", NULL };
    const char *e = GetFileExtension(path);
    if (!e) return false;
    for (int i = 0; exts[i]; i++) {
        const char *a = e, *b = exts[i];
        while (*a && *b && tolower((unsigned char)*a) == (unsigned char)*b) { a++; b++; }
        if (!*a && !*b) return true;
    }
    return false;
}

// Natural order, case-insensitive: "E2" < "E10". Digit runs compare as numbers.
static int natcmp(const char *a, const char *b) {
    while (*a && *b) {
        if (isdigit((unsigned char)*a) && isdigit((unsigned char)*b)) {
            const char *pa = a; while (*pa == '0') pa++;
            const char *pb = b; while (*pb == '0') pb++;
            const char *ea = pa; while (isdigit((unsigned char)*ea)) ea++;
            const char *eb = pb; while (isdigit((unsigned char)*eb)) eb++;
            if (ea - pa != eb - pb) return (ea - pa < eb - pb) ? -1 : 1;
            for (; pa < ea; pa++, pb++) if (*pa != *pb) return (*pa < *pb) ? -1 : 1;
            a = ea; b = eb;
        } else {
            int ca = tolower((unsigned char)*a), cb = tolower((unsigned char)*b);
            if (ca != cb) return ca - cb;
            a++; b++;
        }
    }
    return (*a ? 1 : 0) - (*b ? 1 : 0);
}

typedef struct { char **v; int n, cap; } StrVec;
static void aq_collect(const char *path, void *ud) {
    StrVec *sv = (StrVec *)ud;
    if (!is_media_ext(path)) return;
    if (sv->n == sv->cap) { sv->cap = sv->cap ? sv->cap * 2 : 32; sv->v = (char **)realloc(sv->v, sv->cap * sizeof(char *)); }
    size_t len = strlen(path) + 1;
    char *d = (char *)malloc(len); memcpy(d, path, len);
    sv->v[sv->n++] = d;
}
static int aq_cmp(const void *x, const void *y) {
    return natcmp(GetFileName(*(const char *const *)x), GetFileName(*(const char *const *)y));
}

// Queue the media files that sort (naturally) after `opened` in its directory.
// Callers gate this to fresh single-file opens so a curated queue is never touched.
static void autoqueue_siblings(const char *opened) {
    if (!CFG.auto_queue || !opened) return;
    char dir[1024]; snprintf(dir, sizeof dir, "%s", opened);
    char *slash = NULL;
    for (char *p = dir; *p; p++) if (*p == '/' || *p == '\\') slash = p;
    if (!slash || slash == dir) return;
    *slash = 0;
    StrVec sv = { 0 };
    os_scan_dir_files(dir, aq_collect, &sv);
    qsort(sv.v, sv.n, sizeof(char *), aq_cmp);
    const char *oname = GetFileName(opened);
    int queued = 0;
    for (int i = 0; i < sv.n; i++) {
        if (natcmp(GetFileName(sv.v[i]), oname) > 0) { playlist_add(&PL, sv.v[i]); queued++; }
        free(sv.v[i]);
    }
    free(sv.v);
    if (queued > 0) note("Queued %d next from folder", queued);
}

static void add_cb(const char *path, void *ud) { (void)ud; playlist_add(&PL, path); }

static void open_dialog(void) {
    bool was = player_is_open(P);
    int before = playlist_count(&PL);
    os_open_media_files(add_cb, NULL);
    int added = playlist_count(&PL) - before;
    if (added == 1)      note("Added  %s", GetFileName(PL.paths[playlist_count(&PL) - 1]));
    else if (added > 1)  note("Added %d files to playlist", added);
    if (!was && added > 0) load_file(playlist_current(&PL));
    if (!was && added == 1 && playlist_count(&PL) == 1 && player_is_open(P)) autoqueue_siblings(playlist_current(&PL));
}

static void play_index(int i) { playlist_set_index(&PL, i); load_file(playlist_current(&PL)); }
static void next_track(void) { if (playlist_has_next(&PL)) load_file(playlist_next(&PL)); }
static void prev_track(void) {
    if (player_position(P) > 3.0) { player_seek(P, 0); return; }
    if (playlist_has_prev(&PL)) load_file(playlist_prev(&PL)); else player_seek(P, 0);
}

static void set_volume(float v) { g_volume = clampf(v, 0, 2); g_muted = false; player_set_volume(P, g_volume); osd("Volume %d%%", (int)(g_volume * 100 + 0.5f)); }
static void toggle_mute(void)   { g_muted = !g_muted; player_set_volume(P, g_muted ? 0.0f : g_volume); osd(g_muted ? "Muted" : "Volume %d%%", (int)(g_volume * 100 + 0.5f)); }

static void snapshot(void) {
    uint8_t *rgba; int w, h;
    if (!player_snapshot_rgba(P, &rgba, &w, &h)) { osd("No frame to snapshot"); return; }
    Image im = { rgba, w, h, 1, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8 };
    char base[64]; snprintf(base, sizeof(base), "tivi_snapshot_%ld.png", (long)time(NULL));
    char dir[520], name[600];
    if (os_desktop_dir(dir, sizeof dir)) snprintf(name, sizeof(name), "%s\\%s", dir, base);
    else snprintf(name, sizeof(name), "%s", base);
    if (ExportImage(im, name)) osd("Saved to Desktop  %s", base);
    else if (ExportImage(im, base)) osd("Saved %s", base);   // Desktop failed (exotic path) → cwd
    else osd("Snapshot failed");
}

// Manual borderless fullscreen: just resize the (already borderless) window to
// cover the monitor + make it topmost. We deliberately avoid raylib's
// ToggleBorderlessWindowed(), which uses glfwSetWindowMonitor() — that switches
// the window into a GLFW "fullscreen" monitor mode (so NVIDIA/Windows treat it
// like a game and pop the overlay) and restores window decorations on exit
// (bringing back the native title bar).
static void toggle_fullscreen(void) {
    void *hwnd = GetWindowHandle();
    if (!g_fullscreen) {
        // A natively maximized (zoomed) window ignores our move/resize and keeps
        // insetting its client area by the hidden frame, so fullscreen never
        // took. Restore it first; it is re-maximized when fullscreen ends.
        g_fs_was_zoomed = os_is_zoomed(hwnd);
        if (g_fs_was_zoomed) os_native_maximize_toggle(hwnd);
        Vector2 wp = GetWindowPosition();
        g_fs_x = (int)wp.x; g_fs_y = (int)wp.y; g_fs_w = GetScreenWidth(); g_fs_h = GetScreenHeight();
        int m = GetCurrentMonitor();
        Vector2 mp = GetMonitorPosition(m);
        os_round_window(hwnd, false);
        os_snap_set_enabled(false);   // no caption-drag / edge-resize while fullscreen
        SetWindowState(FLAG_WINDOW_TOPMOST);                 // cover the taskbar
        if (!os_fullscreen_enter(hwnd)) {
            SetWindowPosition((int)mp.x, (int)mp.y);
            SetWindowSize(GetMonitorWidth(m), GetMonitorHeight(m));
        }
        g_fullscreen = true;
    } else {
        if (!g_aot) ClearWindowState(FLAG_WINDOW_TOPMOST);
        if (!os_fullscreen_leave(hwnd)) { SetWindowSize(g_fs_w, g_fs_h); SetWindowPosition(g_fs_x, g_fs_y); }
        os_snap_set_enabled(true);
        if (g_fs_was_zoomed && !os_is_zoomed(hwnd)) os_native_maximize_toggle(hwnd);
        g_fs_was_zoomed = false;
        os_round_window(hwnd, !g_maximized && !os_is_zoomed(hwnd));   // was maximized before fullscreen
        g_fullscreen = false;
    }
}

static void toggle_maximize(void) {
    void *hwnd = GetWindowHandle();
    // In fullscreen the window is an oversized TOPMOST cover with snap disabled;
    // maximizing on top of that corrupts both state machines (the "restore" rect
    // becomes the fullscreen rect and resize dies). Treat maximize as "leave
    // fullscreen" instead.
    if (g_fullscreen) { toggle_fullscreen(); return; }
    if (os_snap_active()) { os_native_maximize_toggle(hwnd); return; }   // snap-aware
    if (!g_maximized) {
        Vector2 wp = GetWindowPosition();
        g_restore_x = (int)wp.x; g_restore_y = (int)wp.y; g_restore_w = GetScreenWidth(); g_restore_h = GetScreenHeight();
        int x, y, w, h;
        if (os_work_area(hwnd, &x, &y, &w, &h)) { SetWindowPosition(x, y); SetWindowSize(w, h); }
        g_maximized = true; os_round_window(hwnd, false);
    } else {
        SetWindowSize(g_restore_w, g_restore_h); SetWindowPosition(g_restore_x, g_restore_y);
        g_maximized = false; os_round_window(hwnd, true);
    }
}

// ---------- Hisashi menubar (hoswl) ----------
// tivi has no menu bar of its own; Hisashi's menubar gets one from menubar.c.
// Item ids are defined there. Runs from the main loop (menubar_frame), so every
// action below is the same code the keyboard / panels run.
static void menu_click(const char *id) {
    bool open = player_is_open(P);
    int n;
    g_menu_open = false;
    #define IS(s) (strcmp(id, s) == 0)
    if      (IS("file.open"))       open_dialog();
    else if (IS("file.subs") || IS("sub.load")) {
        if (open) { char sp[1024]; if (os_open_subtitle_file(sp, sizeof sp)) load_external_subs(sp); }
    }
    else if (IS("file.snapshot"))   { if (open) snapshot(); }
    else if (IS("file.quit"))       g_quit = true;
    else if (IS("pb.toggle"))       { if (open) { player_toggle(P); g_center_flash = GetTime(); g_center_play = player_is_playing(P); } }
    else if (IS("pb.stop"))         { if (open) { player_pause(P); player_seek(P, 0); } }
    else if (IS("pb.prev"))         { if (open) prev_track(); }
    else if (IS("pb.next"))         next_track();
    else if (IS("pb.back10"))       { if (open) { player_seek_relative(P, -10); osd("« -10s"); } }
    else if (IS("pb.fwd10"))        { if (open) { player_seek_relative(P, 10);  osd("» +10s"); } }
    else if (sscanf(id, "speed.%d", &n) == 1) {
        static const double pv[6] = { 0.5, 0.75, 1.0, 1.25, 1.5, 2.0 };
        if (n >= 0 && n < 6) { player_set_speed(P, pv[n]); osd("Speed %.2fx", player_speed(P)); }
    }
    else if (IS("speed.pitch"))     { CFG.pitch_correct = !CFG.pitch_correct; player_set_pitch_correct(P, CFG.pitch_correct);
                                      osd(CFG.pitch_correct ? "Keep pitch on" : "Keep pitch off"); }
    else if (sscanf(id, "repeat.%d", &n) == 1) {
        if (n >= 0 && n < 3) { g_repeat = n; playlist_set_loop(&PL, g_repeat == 2);
                               osd(g_repeat == 0 ? "Repeat off" : g_repeat == 1 ? "Repeat one" : "Repeat all"); }
    }
    else if (IS("pb.shuffle"))      playlist_set_shuffle(&PL, !playlist_shuffle(&PL));
    else if (IS("audio.up"))        set_volume(g_volume + 0.05f);
    else if (IS("audio.down"))      set_volume(g_volume - 0.05f);
    else if (IS("audio.mute"))      toggle_mute();
    else if (sscanf(id, "audio.track.%d", &n) == 1) {
        if (open && n != player_current_audio(P)) { player_set_audio_track(P, n); osd("Audio track changed"); }
    }
    else if (IS("sub.off"))         { g_subs_on = false; g_sub_source = SUB_NONE; subs_clear(SUB); player_set_sub_track(P, -1); osd("Subtitles off"); }
    else if (sscanf(id, "sub.track.%d", &n) == 1) {
        if (open) { g_subs_on = true; g_sub_source = SUB_EMBEDDED; g_sub_gen_seen = player_sub_generation(P) - 1;
                    player_set_sub_track(P, n); osd("Subtitle track changed"); }
    }
    else if (IS("sub.delay.dec"))   set_sub_delay(g_sub_delay_ms - 50);
    else if (IS("sub.delay.inc"))   set_sub_delay(g_sub_delay_ms + 50);
    else if (IS("sub.delay.reset")) set_sub_delay(0);
    else if (IS("video.fullscreen")) toggle_fullscreen();
    else if (IS("video.aot"))       { g_aot = !g_aot; if (g_aot) SetWindowState(FLAG_WINDOW_TOPMOST); else ClearWindowState(FLAG_WINDOW_TOPMOST);
                                      osd(g_aot ? "Always on top" : "Always on top off"); }
    else if (IS("video.hw"))        { CFG.hw_decode = !CFG.hw_decode; player_set_hw_decode(P, CFG.hw_decode); reload_current();
                                      osd("Hardware decoding %s", CFG.hw_decode ? "On" : "Off"); }
    else if (IS("video.gpu"))       { CFG.gpu_convert = !CFG.gpu_convert; player_set_gpu_convert(P, CFG.gpu_convert);
                                      osd("GPU color conversion %s", CFG.gpu_convert ? "On" : "Off"); }
    else if (IS("video.reset"))     { CFG.brightness = 0; CFG.contrast = 1; CFG.saturation = 1; CFG.hue = 0; CFG.gamma = 1; osd("Adjustments reset"); }
    else if (IS("video.adjust"))    g_panel = (g_panel == PANEL_ADJUST) ? PANEL_NONE : PANEL_ADJUST;
    else if (IS("video.playlist"))  g_panel = (g_panel == PANEL_PLAYLIST) ? PANEL_NONE : PANEL_PLAYLIST;
    else if (IS("video.settings") || IS("help.about")) g_panel = (g_panel == PANEL_SETTINGS) ? PANEL_NONE : PANEL_SETTINGS;
    #undef IS
}

// ---------- CLI ----------
static void print_help(void) {
    printf(
"tivi %s — a small, native video player (Timp-styled, FFmpeg-powered)\n\n"
"Usage: tivi [options] [files...]\n\n"
"Options:\n"
"  -h, --help       Show this help and exit\n"
"  -v, --version    Show version and exit\n"
"  --probe FILE     Decode-test a file and print stream info (diagnostic)\n\n"
"Playback keys:\n"
"  Space            Play / pause                 F / dbl-click  Fullscreen\n"
"  Left / Right     Seek -5s / +5s               J / L          Seek -10s / +10s\n"
"  Up / Down        Volume up / down             M              Mute\n"
"  N / B            Next / previous in playlist   S              Snapshot (PNG)\n"
"  C                Cycle subtitle track          X              Cycle audio track\n"
"  , / .            Subtitles earlier / later    /              Reset subtitle delay\n"
"                   (hold Shift for 500 ms steps)\n"
"  [ / ] or - / +   Slower / faster   \\           Reset speed\n"
"  Right-click      Context menu\n"
"  Q  Playlist   A  Adjustments   G  Settings     T  Always on top   Esc  Back\n\n"
"Drag & drop files onto the window to enqueue them. Media keys are supported.\n"
"Files resume where you left off, and a matching subtitle file next to the video\n"
"(movie.srt, movie.en.srt) loads by itself — both toggle off in Settings.\n",
        TIVI_VERSION);
}
#ifdef _WIN32
// Declared by hand (windows.h clashes with raylib names); lives in shell32.
__declspec(dllimport) long __stdcall SetCurrentProcessExplicitAppUserModelID(const wchar_t *app_id);
#endif

// ---------- main ----------
// UI scale: logical units -> device pixels. Windows reports the monitor's DPI
// scale while the window itself is sized in pixels, so the UI follows it. On
// macOS the OS scales a point-sized framebuffer for us (TIVI_UI_SCALE overrides).
static float ui_scale(void) {
    static float forced = -1;
    if (forced < 0) { const char *e = getenv("TIVI_UI_SCALE"); forced = e ? (float)atof(e) : 0; }
    if (forced >= 0.5f) return forced > 4 ? 4 : forced;
#ifdef _WIN32
    float d = GetWindowScaleDPI().x;
    return d < 1 ? 1 : d > 4 ? 4 : d;
#else
    return 1.0f;
#endif
}

int main(int argc, char **argv) {
#ifdef _WIN32
    // Stable shell identity. forge.toml stamps the same id on the installed
    // shortcuts (app_id); that is how the shell maps it back to "tivi" for the
    // taskbar and the media overlay (smtc.c) — the two must stay identical.
    SetCurrentProcessExplicitAppUserModelID(L"Fezcode.tivi");
#endif
    int argn = 0;
    char **args = os_args_utf8(argc, argv, &argn);

    // CLI modes (attach to the parent console so output is visible)
    for (int i = 1; i < argn; i++) {
        if (!strcmp(args[i], "-h") || !strcmp(args[i], "--help"))    { os_console_attach(); print_help(); return 0; }
        if (!strcmp(args[i], "-v") || !strcmp(args[i], "--version")) { os_console_attach(); printf("tivi v%s\n", TIVI_VERSION); return 0; }
        if (!strcmp(args[i], "--probe")) {
            // write to a file so it is verifiable regardless of subsystem
            freopen("tivi_probe.txt", "w", stdout); freopen("tivi_probe.txt", "a", stderr);
            int rc = (i + 1 < argn) ? player_probe(args[i + 1]) : (fprintf(stderr, "--probe needs a FILE\n"), 1);
            fflush(stdout); return rc;
        }
    }

    // Dev hook: TIVI_SHOT renders the UI offscreen into a PNG and exits. It runs
    // hidden, muted, beside a running tivi, and leaves no trace in the config.
    g_shot = getenv("TIVI_SHOT") != NULL;

    // single instance: forward files to a running tivi and bow out
    if (!g_shot && !singleinst_acquire()) {
        bool sent = false;
        for (int i = 1; i < argn; i++) if (args[i][0] != '-' && singleinst_send_file(args[i])) sent = true;
        if (!sent) singleinst_send_focus();
        return 0;
    }
    if (!g_shot) singleinst_listen_start();
    os_open_files_handler_install();   // Finder "Open With" → the same queue

    viconfig_load(&CFG);
    watch_load();
    menubar_init(TIVI_VERSION);
    menubar_set_enabled(CFG.hisashi_menubar && !g_shot);
    g_volume = CFG.volume; g_aot = CFG.always_on_top; g_subs_on = CFG.subtitles_enabled; g_letterbox_black = CFG.letterbox_black;
    g_click_pause = CFG.click_pause;
    apply_theme(CFG.theme < 0 ? NTHEMES : CFG.theme);   // stored -1 = Adaptive, so adding themes never renumbers it
    if (g_shot && getenv("TIVI_SHOT_THEME")) apply_theme(atoi(getenv("TIVI_SHOT_THEME")));

    playlist_init(&PL);
    SetConfigFlags(FLAG_WINDOW_RESIZABLE | FLAG_WINDOW_UNDECORATED | FLAG_VSYNC_HINT
                   | (g_shot ? FLAG_WINDOW_HIDDEN : 0));
    SetTraceLogLevel(LOG_WARNING);
    int initW = (CFG.has_win && CFG.win_w > 200) ? CFG.win_w : 1024;
    int initH = (CFG.has_win && CFG.win_h > 150) ? CFG.win_h : 600;
    if (g_shot && getenv("TIVI_SHOT_SIZE")) sscanf(getenv("TIVI_SHOT_SIZE"), "%dx%d", &initW, &initH);
    InitWindow(initW, initH, "tivi");
    float S = ui_scale();                              // tracked per frame; it changes with the monitor
    if (!CFG.has_win && !g_shot && S != 1.0f) SetWindowSize((int)(initW * S), (int)(initH * S));
    SetWindowMinSize((int)(480 * S), (int)(320 * S));
    SetTargetFPS(60);
    SetExitKey(0);
    InitAudioDevice();
    audio_out_init();

    void *hwnd = GetWindowHandle();
    os_round_window(hwnd, true);   // NOTE: do NOT DwmExtendFrameIntoClientArea here —
                                   // it re-introduces the native caption on a borderless window.
    // Aero snap: the top bar acts as a native caption (drag-to-edge snap, Win+Arrow,
    // snap layouts) and the 6px edges as native resize borders. The reserved zones
    // mirror the UI layout: 84px = "+" button area, 154px = pin/min/max/close.
    os_enable_snap(hwnd, (int)(84 * S), (int)(154 * S), (int)(48 * S), (int)(6 * S));
    if (CFG.has_win) SetWindowPosition(CFG.win_x, CFG.win_y);
    if (g_aot) SetWindowState(FLAG_WINDOW_TOPMOST);

    set_app_icon();

    gx_init();
    gx_font_face(GX_SEMIBOLD, UI_SEMIBOLD, (int)(sizeof(UI_SEMIBOLD) / sizeof(UI_SEMIBOLD[0])));
    gx_font_face(GX_REGULAR,  UI_REGULAR,  (int)(sizeof(UI_REGULAR) / sizeof(UI_REGULAR[0])));
    gx_set_scale(S);

    adjShader = LoadShaderFromMemory(NULL, FS_ADJUST);
    locBright = GetShaderLocation(adjShader, "u_bright");
    locContrast = GetShaderLocation(adjShader, "u_contrast");
    locSat = GetShaderLocation(adjShader, "u_sat");
    locHue = GetShaderLocation(adjShader, "u_hue");
    locGamma = GetShaderLocation(adjShader, "u_gamma");
    locConvert = GetShaderLocation(adjShader, "u_convert");
    locC0 = GetShaderLocation(adjShader, "u_c0");
    locC1 = GetShaderLocation(adjShader, "u_c1");
    locC2 = GetShaderLocation(adjShader, "u_c2");
    locYoff = GetShaderLocation(adjShader, "u_yoff");
    locTexUV = GetShaderLocation(adjShader, "u_texUV");

    P = player_create();
    player_set_hw_decode(P, CFG.hw_decode);
    player_set_gpu_convert(P, CFG.gpu_convert);
    player_set_pitch_correct(P, CFG.pitch_correct);
    SUB = subs_create();
    apply_sub_style();

    mediakeys_start(GetWindowHandle());

    // queue files from argv (a subtitle file is attached to the first video)
    const char *argSub = NULL;
    for (int i = 1; i < argn; i++) if (args[i][0] != '-') { if (is_sub_ext(args[i])) argSub = args[i]; else playlist_add(&PL, args[i]); }
    if (playlist_count(&PL) > 0) load_file(playlist_current(&PL));
    else if (CFG.continue_last && CFG.last_file[0] && !g_shot) {   // started bare: carry on with the last file
        playlist_add(&PL, CFG.last_file);
        load_file_ex(playlist_current(&PL), RESUME_ALWAYS);
        if (!player_is_open(P)) playlist_clear(&PL);   // moved, deleted or on an unplugged drive
    }
    if (argSub && player_is_open(P)) load_external_subs(argSub);
    if (playlist_count(&PL) == 1 && player_is_open(P)) autoqueue_siblings(playlist_current(&PL));

    g_last_activity = GetTime();
    Vector2 lastMouse = GetMousePosition();
    double last_click_t = -1; int shot_frame = -1, frame = 0;
    if (getenv("TIVI_SHOT")) {                        // dev hook: screenshot the UI
        int sf = atoi(getenv("TIVI_SHOT"));           // TIVI_SHOT=<frame> picks the moment; else ~2s in
        shot_frame = (sf > 1) ? sf : 120;
        if (getenv("TIVI_SHOT_PLAYLIST"))    g_panel = PANEL_PLAYLIST;       // panel choice for the shot
        else if (getenv("TIVI_SHOT_SUBS"))   g_panel = PANEL_SUBS;
        else if (getenv("TIVI_SHOT_AUDIO"))  g_panel = PANEL_AUDIO;
        else if (getenv("TIVI_SHOT_ADJUST")) g_panel = PANEL_ADJUST;
        else if (!getenv("TIVI_SHOT_PLAIN")) g_panel = PANEL_SETTINGS;       // PLAIN=1 → playback view, no panel
        if (getenv("TIVI_SHOT_SCROLL")) g_set_scroll = g_pnl_scroll = (float)atoi(getenv("TIVI_SHOT_SCROLL")); }

    RenderTexture2D shot_rt = { 0 };                  // TIVI_SHOT draws here instead of the (hidden) window

    while (!WindowShouldClose() && !g_quit) {
        double dt = GetFrameTime();
        double now = GetTime();
        {   // follow the monitor's DPI scale (window dragged to another display)
            float ns = ui_scale();
            if (ns != S) {
                S = ns;
                SetWindowMinSize((int)(480 * S), (int)(320 * S));
                os_snap_zones((int)(84 * S), (int)(154 * S), (int)(48 * S), (int)(6 * S));
            }
            gx_set_scale(S);
        }
        // Everything below is laid out in logical units; S maps them to pixels.
        if (!IsMouseButtonDown(MOUSE_BUTTON_LEFT)) g_slider = 0;
        // a playlist press that was never released over the panel must not linger
        if (g_panel != PANEL_PLAYLIST || (!IsMouseButtonDown(MOUSE_BUTTON_LEFT) && !IsMouseButtonReleased(MOUSE_BUTTON_LEFT)))
            g_q_press = g_q_drag = g_q_target = -1;
        float W = GetScreenWidth() / S, H = GetScreenHeight() / S;
        Vector2 mp = GetMousePosition(); mp.x /= S; mp.y /= S;
        bool open = player_is_open(P);
        bool playing = open && player_is_playing(P);


        // adaptive theme: ease the live palette toward the sampled targets
        if (g_theme == NTHEMES && g_ad_have) {
            float k = 1.0f - expf(-(float)dt * 2.2f);
            BG0 = clerp(BG0, g_ad_bg0, k); BG1 = clerp(BG1, g_ad_bg1, k);
            TXT = clerp(TXT, g_ad_txt, k); MUT = clerp(MUT, g_ad_mut, k);
            TRK = clerp(TRK, g_ad_trk, k); ACCENT = clerp(ACCENT, g_ad_acc, k);
        }

        player_update(P, dt);
        if (g_shot) player_set_volume(P, 0);

        // ---- publish to the OS "now playing" session (media flyout / Now Playing) ----
        {
            static char np_title[512] = "";   // never a real title → first frame publishes
            const char *t = open ? player_title(P) : "";
            if (!t) t = "";
            if (strcmp(t, np_title) != 0) {
                snprintf(np_title, sizeof np_title, "%s", t);
                mediakeys_now_playing(*t ? t : NULL);
            }
            bool pl = open && player_is_playing(P);
            mediakeys_set_state(!open ? MK_STOPPED : (pl ? MK_PLAYING : MK_PAUSED));
            mediakeys_set_timeline(open ? player_position(P) : 0, open ? player_duration(P) : 0);
        }

        // ---- keep the screen awake while playing (video: display; audio: system) ----
        {
            static int awake = 0;
            int want = playing ? (player_has_video(P) ? 2 : 1) : 0;
            if (want != awake) { os_keep_awake(want); awake = want; }
        }

        // ---- auto-advance ----
        if (open && player_eof(P)) {
            if (g_repeat == 1) player_seek(P, 0), player_play(P);
            else if (playlist_has_next(&PL)) next_track();
            else player_pause(P);
        }

        // ---- media keys ----
        switch (mediakeys_poll()) {
            case MK_PLAYPAUSE: if (open) player_toggle(P); break;
            case MK_PLAY:      if (open) player_play(P); break;
            case MK_PAUSE:     if (open) player_pause(P); break;
            case MK_STOP:      if (open) { player_pause(P); player_seek(P, 0); } break;
            case MK_PREV:      prev_track(); break;
            case MK_NEXT:      next_track(); break;
            default: break;
        }

        // ---- Hisashi menubar: publish the current state, run any clicks ----
        { MenubarState ms = { 0 };
          ms.open = open; ms.playing = playing;
          ms.has_next = playlist_has_next(&PL); ms.has_prev = playlist_has_prev(&PL);
          ms.muted = g_muted; ms.repeat = g_repeat; ms.shuffle = playlist_shuffle(&PL);
          ms.speed_idx = -1;
          { static const double pv[6] = { 0.5, 0.75, 1.0, 1.25, 1.5, 2.0 };
            double sp = player_speed(P);
            for (int k = 0; k < 6; k++) if (fabs(sp - pv[k]) < 0.011) ms.speed_idx = k; }
          ms.pitch_correct = CFG.pitch_correct;
          ms.subs_on = g_subs_on && g_sub_source == SUB_EMBEDDED;
          ms.sub_delay_ms = g_sub_delay_ms;
          ms.cur_audio = open ? player_current_audio(P) : -1;
          ms.cur_sub = open ? player_current_sub(P) : -1;
          int nt = open ? player_track_count(P) : 0;
          for (int i = 0; i < nt && ms.ntracks < MENUBAR_MAX_TRACKS; i++) {
              const TrackInfo *t = player_track(P, i);
              if (!t) break;
              MenubarTrack *mt = &ms.tracks[ms.ntracks++];
              mt->kind = t->kind; mt->stream_index = t->stream_index;
              snprintf(mt->title, sizeof mt->title, "%s", t->title);
          }
          ms.fullscreen = g_fullscreen; ms.aot = g_aot; ms.hw_decode = CFG.hw_decode; ms.gpu_convert = CFG.gpu_convert;
          ms.panel = g_panel;
          menubar_frame(&ms, menu_click); }

        // ---- forwarded files from a 2nd launch ----
        { char fwd[4096]; int firstNew = -1, fwdAdded = 0;
          while (!g_shot && singleinst_poll_file(fwd, sizeof fwd)) { playlist_add(&PL, fwd); if (firstNew < 0) firstNew = playlist_count(&PL) - 1; fwdAdded++; }
          if (firstNew >= 0) play_index(firstNew);
          if (fwdAdded == 1)      note("Added  %s", GetFileName(PL.paths[playlist_count(&PL) - 1]));
          else if (fwdAdded > 1)  note("Added %d files", fwdAdded);
          if (fwdAdded == 1 && playlist_count(&PL) == 1 && player_is_open(P)) autoqueue_siblings(playlist_current(&PL));
          if (!g_shot && singleinst_poll_focus()) os_focus_window(hwnd); }

        // ---- drag & drop ----
        if (IsFileDropped()) {
            FilePathList d = LoadDroppedFiles();
            bool was = open; int before = playlist_count(&PL);
            char subpath[1024] = "";
            for (unsigned i = 0; i < d.count; i++) {
                if (is_sub_ext(d.paths[i])) snprintf(subpath, sizeof subpath, "%s", d.paths[i]);  // load after video
                else playlist_add(&PL, d.paths[i]);
            }
            int added = playlist_count(&PL) - before;
            UnloadDroppedFiles(d);
            if (!was && added > 0) load_file(playlist_current(&PL));
            if (subpath[0] && player_is_open(P)) load_external_subs(subpath);
            if (added == 1)      note("Added  %s", GetFileName(PL.paths[playlist_count(&PL) - 1]));
            else if (added > 1)  note("Added %d files to playlist", added);
            if (!was && added == 1 && playlist_count(&PL) == 1 && player_is_open(P)) autoqueue_siblings(playlist_current(&PL));
            g_last_activity = now;
        }

        // ---- layout ----
        float TBH = 48, CBH = 130;
        #define PXSNAP(v) (roundf((v) * S) / S)            /* keep anchors on whole device pixels */
        Rectangle ctrlbar = { 0, PXSNAP(H - CBH), W, CBH };
        float pad = (W < 620) ? 14 : 24;
        Rectangle seekR = { pad, ctrlbar.y + 30, W - 2 * pad, 6 };
        float ty = ctrlbar.y + 90;
        // The bar holds three groups — volume, transport, panel buttons. A fixed
        // layout overlaps itself in a narrow window, so it tightens in steps:
        // closer buttons, a shorter volume slider, then no slider at all.
        float BS = 36, pitch = 52, volW = 140, reach = 96;   // reach: play centre -> outer edge of prev/next
        for (int step = 0; step < 6; step++) {
            float left = pad + 36 + (volW > 0 ? 12 + volW : 0), right = BS + 5 * pitch;
            if (left + 18 + 2 * reach + 18 + right + pad <= W) break;
            switch (step) {
                case 0: pitch = 46; break;
                case 1: volW = 96; break;
                case 2: pitch = 42; reach = 82; break;
                case 3: volW = 60; break;
                case 4: volW = 0; break;
                default: pitch = 38; reach = 74; break;
            }
        }
        bool hasVol = volW > 0;
        Rectangle muteR = { pad + 4, ty - 16, 32, 32 };
        Rectangle volR  = { pad + 48, ty - 3, volW, 7 };
        Rectangle volHit = { volR.x - 4, volR.y - 10, hasVol ? volR.width + 8 : 0, 24 };
        // right-side buttons
        float bx = PXSNAP(W - pad - BS);
        Rectangle fullR = { bx, ty - BS / 2, BS, BS };   bx -= pitch;
        Rectangle setR  = { bx, ty - BS / 2, BS, BS };   bx -= pitch;
        Rectangle plR   = { bx, ty - BS / 2, BS, BS };   bx -= pitch;
        Rectangle adjR  = { bx, ty - BS / 2, BS, BS };   bx -= pitch;
        Rectangle audR  = { bx, ty - BS / 2, BS, BS };   bx -= pitch;
        Rectangle ccR   = { bx, ty - BS / 2, BS, BS };
        // transport: centred in the window while it fits between its neighbours
        float midx = W / 2;
        { float lo = (hasVol ? volR.x + volR.width : muteR.x + muteR.width) + 14 + reach, hi = ccR.x - 14 - reach;
          if (midx > hi) midx = hi;
          if (midx < lo) midx = lo;
          midx = PXSNAP(midx); }
        Rectangle playR = { midx - 27, ty - 27, 54, 54 };
        Rectangle prevR = { midx - reach, ty - 20, 40, 40 };
        Rectangle nextR = { midx + reach - 40, ty - 20, 40, 40 };
        // top bar buttons
        Rectangle openR  = { pad, 12, 28, 26 };
        float wbx = PXSNAP(W - 38);
        Rectangle closeR = { wbx, 12, 26, 26 };
        Rectangle maxR   = { wbx - 36, 12, 26, 26 };
        Rectangle minR   = { wbx - 72, 12, 26, 26 };
        Rectangle aotR   = { wbx - 108, 12, 26, 26 };

        // ---- activity / controls visibility ----
        bool moved = (fabsf(mp.x - lastMouse.x) + fabsf(mp.y - lastMouse.y)) > 1.5f;
        if (moved || GetMouseWheelMove() != 0 || GetKeyPressed() != 0 || IsMouseButtonPressed(MOUSE_BUTTON_LEFT)) g_last_activity = now;
        lastMouse = mp;
        bool force_show = !playing || g_panel != PANEL_NONE || !open || !player_has_video(P);
        bool show = force_show || CFG.pin_controls || g_menu_open || (now - g_last_activity) < 2.6;
        g_ctrl = approach(g_ctrl, show ? 1.0f : 0.0f, (float)dt);
        bool ctl = g_ctrl > 0.35f;                  // controls accept input
        if (player_has_video(P) && playing && g_ctrl < 0.05f) HideCursor(); else ShowCursor();

        // ---- window resize (borderless edges) ----
        // With aero snap active the OS handles edge-resize + caption-drag natively
        // (the hit-tested regions never deliver clicks here), so skip the fallback.
        if (!os_snap_active() && !g_maximized && !g_fullscreen && !g_resizing && !g_moving) {
            const float G = 6;
            int edge = 0;
            if (mp.x <= G) edge |= 1;
            if (mp.x >= W - G) edge |= 2;
            if (mp.y <= G) edge |= 4;
            if (mp.y >= H - G) edge |= 8;
            if (edge) {
                int cur = MOUSE_CURSOR_DEFAULT;
                if ((edge & 5) == 5 || (edge & 10) == 10) cur = MOUSE_CURSOR_RESIZE_NWSE;
                else if ((edge & 6) == 6 || (edge & 9) == 9) cur = MOUSE_CURSOR_RESIZE_NESW;
                else if (edge & 3) cur = MOUSE_CURSOR_RESIZE_EW;
                else cur = MOUSE_CURSOR_RESIZE_NS;
                SetMouseCursor(cur);
                if (IsMouseButtonPressed(MOUSE_BUTTON_LEFT) && !g_menu_open) {
                    g_resizing = true; g_resize_edge = edge;
                    Vector2 wp = GetWindowPosition();
                    g_fixed_right = wp.x + W; g_fixed_bottom = wp.y + H;
                }
            } else SetMouseCursor(MOUSE_CURSOR_DEFAULT);
        }
        if (g_resizing) {
            if (IsMouseButtonDown(MOUSE_BUTTON_LEFT)) {
                Vector2 wp = GetWindowPosition();
                float gx = wp.x + mp.x, gy = wp.y + mp.y;
                int nx = (int)wp.x, ny = (int)wp.y, nw = W, nh = H;
                if (g_resize_edge & 2) nw = (int)(mp.x);
                if (g_resize_edge & 8) nh = (int)(mp.y);
                if (g_resize_edge & 1) { nx = (int)gx; nw = (int)(g_fixed_right - gx); }
                if (g_resize_edge & 4) { ny = (int)gy; nh = (int)(g_fixed_bottom - gy); }
                if (nw < 480) { if (g_resize_edge & 1) nx -= (480 - nw); nw = 480; }
                if (nh < 320) { if (g_resize_edge & 4) ny -= (320 - nh); nh = 320; }
                SetWindowSize(nw, nh);
                if (g_resize_edge & 5) SetWindowPosition(nx, ny);
            } else { g_resizing = false; SetMouseCursor(MOUSE_CURSOR_DEFAULT); }
        }

        // ---- window move (drag empty top bar; fallback when no native snap) ----
        if (!os_snap_active() && !g_resizing && !g_maximized && !g_fullscreen && !g_menu_open && IsMouseButtonPressed(MOUSE_BUTTON_LEFT)
            && mp.y < TBH && mp.x > openR.x + 60 && mp.x < aotR.x - 8) { g_moving = true; g_move_grab = mp; }
        if (g_moving) {
            if (IsMouseButtonDown(MOUSE_BUTTON_LEFT)) { Vector2 wp = GetWindowPosition(); SetWindowPosition((int)(wp.x + mp.x - g_move_grab.x), (int)(wp.y + mp.y - g_move_grab.y)); }
            else g_moving = false;
        }

        // ---- right-click context menu ----
        if (IsMouseButtonPressed(MOUSE_BUTTON_RIGHT)) { g_menu_open = true; g_menu_pos = mp; g_last_activity = now; }
        { static int shot_menu = -1;   // dev hook: force the menu open for a screenshot
          if (shot_menu < 0) shot_menu = getenv("TIVI_SHOT_MENU") ? 1 : 0;
          if (shot_menu && shot_frame > 0) { g_menu_open = true; g_menu_pos = (Vector2){ W * 0.36f, H * 0.34f }; } }
        if (g_shot && getenv("TIVI_SHOT_TOAST")) {   // dev hook: keep both toasts up for the screenshot
            snprintf(g_osd, sizeof g_osd, "Volume 85%%"); g_osd_until = now + 1;
            snprintf(g_note, sizeof g_note, "Added  A long file name that has to be shortened to fit - S01E01 - 1080p.mkv"); g_note_until = now + 1;
        }
        // layout (shared by input below and drawing later this frame)
        const char *menuLbl[8]; bool menuDot[8]; int menuN = 0;
        Rectangle menuR = { 0 };
        float menuRowH = 36, menuPad = 8;
        if (g_menu_open) {
            menuLbl[menuN] = (open && playing) ? "Pause" : "Play"; menuDot[menuN++] = false;
            menuLbl[menuN] = "Open files\xE2\x80\xA6";             menuDot[menuN++] = false;
            menuLbl[menuN] = "Snapshot";                           menuDot[menuN++] = false;
            menuLbl[menuN] = g_fullscreen ? "Exit fullscreen" : "Fullscreen"; menuDot[menuN++] = g_fullscreen;
            menuLbl[menuN] = "Always on top";                      menuDot[menuN++] = g_aot;
            menuLbl[menuN] = "Playlist";                           menuDot[menuN++] = (g_panel == PANEL_PLAYLIST);
            menuLbl[menuN] = "Settings";                           menuDot[menuN++] = (g_panel == PANEL_SETTINGS);
            menuLbl[menuN] = "Exit tivi";                          menuDot[menuN++] = false;
            float mw = 0;
            for (int i = 0; i < menuN; i++) { float w2 = gx_measure(fSmall, menuLbl[i], 19, 0.3f).x; if (w2 > mw) mw = w2; }
            mw += 64;
            float mh = menuN * menuRowH + menuPad * 2;
            menuR = (Rectangle){ fminf(g_menu_pos.x, W - mw - 8), fminf(g_menu_pos.y, H - mh - 8), mw, mh };
            if (menuR.x < 8) menuR.x = 8;
            if (menuR.y < 8) menuR.y = 8;
        }
        bool menuAte = false;   // a click that operated (or closed) the menu eats the event
        if (g_menu_open && IsMouseButtonPressed(MOUSE_BUTTON_LEFT)) {
            menuAte = true; g_menu_open = false;
            if (CheckCollisionPointRec(mp, menuR)) {
                int mi = (int)((mp.y - menuR.y - menuPad) / menuRowH);
                if (mi >= 0 && mi < menuN) switch (mi) {
                    case 0: if (open) { player_toggle(P); g_center_flash = now; g_center_play = player_is_playing(P); } break;
                    case 1: open_dialog(); break;
                    case 2: snapshot(); break;
                    case 3: toggle_fullscreen(); break;
                    case 4: g_aot = !g_aot; if (g_aot) SetWindowState(FLAG_WINDOW_TOPMOST); else ClearWindowState(FLAG_WINDOW_TOPMOST); osd(g_aot ? "Always on top" : "Always on top off"); break;
                    case 5: g_panel = (g_panel == PANEL_PLAYLIST) ? PANEL_NONE : PANEL_PLAYLIST; break;
                    case 6: g_panel = (g_panel == PANEL_SETTINGS) ? PANEL_NONE : PANEL_SETTINGS; break;
                    case 7: g_quit = true; break;
                }
            }
        }

        // ---- click handling (controls) ----
        bool consumed = menuAte;
        if (IsMouseButtonPressed(MOUSE_BUTTON_LEFT) && !consumed && !g_resizing && !g_moving) {
            // top bar
            if (CheckCollisionPointRec(mp, closeR)) break;
            else if (CheckCollisionPointRec(mp, minR)) { MinimizeWindow(); consumed = true; }
            else if (CheckCollisionPointRec(mp, maxR)) { toggle_maximize(); consumed = true; }
            else if (CheckCollisionPointRec(mp, aotR)) { g_aot = !g_aot; if (g_aot) SetWindowState(FLAG_WINDOW_TOPMOST); else ClearWindowState(FLAG_WINDOW_TOPMOST); osd(g_aot ? "Always on top" : "Always on top off"); consumed = true; }
            else if (CheckCollisionPointRec(mp, openR)) { open_dialog(); consumed = true; }
            else if (ctl) {
                if (CheckCollisionPointRec(mp, playR)) { if (open) player_toggle(P); consumed = true; }
                else if (CheckCollisionPointRec(mp, prevR)) { prev_track(); consumed = true; }
                else if (CheckCollisionPointRec(mp, nextR)) { next_track(); consumed = true; }
                else if (CheckCollisionPointRec(mp, muteR)) { toggle_mute(); consumed = true; }
                else if (CheckCollisionPointRec(mp, ccR))  { g_panel = (g_panel == PANEL_SUBS) ? PANEL_NONE : PANEL_SUBS; consumed = true; }
                else if (CheckCollisionPointRec(mp, audR)) { g_panel = (g_panel == PANEL_AUDIO) ? PANEL_NONE : PANEL_AUDIO; consumed = true; }
                else if (CheckCollisionPointRec(mp, adjR)) { g_panel = (g_panel == PANEL_ADJUST) ? PANEL_NONE : PANEL_ADJUST; consumed = true; }
                else if (CheckCollisionPointRec(mp, plR))  { g_panel = (g_panel == PANEL_PLAYLIST) ? PANEL_NONE : PANEL_PLAYLIST; consumed = true; }
                else if (CheckCollisionPointRec(mp, setR)) { g_panel = (g_panel == PANEL_SETTINGS) ? PANEL_NONE : PANEL_SETTINGS; consumed = true; }
                else if (CheckCollisionPointRec(mp, fullR)) { toggle_fullscreen(); consumed = true; }
                else if (open && CheckCollisionPointRec(mp, (Rectangle){ seekR.x - 4, seekR.y - 10, seekR.width + 8, 24 })) {
                    double dur = player_duration(P);
                    if (dur > 0) { double t = (mp.x - seekR.x) / seekR.width; player_seek(P, clampf((float)t, 0, 1) * dur); }
                    consumed = true;
                }
                else if (CheckCollisionPointRec(mp, volHit)) {
                    set_volume(2.0f * (mp.x - volR.x) / volR.width); consumed = true;   // slider spans 0..200%
                }
            }
        }

        // seek bar live drag. Re-seek only when the target actually moves — a
        // per-frame re-seek at one spot replays the same instant in a loop. While
        // the drag is moving, scrub silently (paused) and resume on release.
        static bool seek_drag = false, vol_drag = false;
        static bool seek_resume = false;        // was playing when the drag began
        static double seek_last = -1;
        if (IsMouseButtonPressed(MOUSE_BUTTON_LEFT) && !menuAte && ctl && open && CheckCollisionPointRec(mp, (Rectangle){ seekR.x - 4, seekR.y - 10, seekR.width + 8, 24 })) {
            seek_drag = true; seek_resume = player_is_playing(P);
            double dur = player_duration(P);
            seek_last = (dur > 0) ? clampf((mp.x - seekR.x) / seekR.width, 0, 1) * dur : -1;
        }
        if (IsMouseButtonPressed(MOUSE_BUTTON_LEFT) && !menuAte && ctl && CheckCollisionPointRec(mp, volHit)) vol_drag = true;
        if (!hasVol) vol_drag = false;
        if (seek_drag) {
            if (IsMouseButtonDown(MOUSE_BUTTON_LEFT)) {
                double dur = player_duration(P);
                double t = (dur > 0) ? clampf((mp.x - seekR.x) / seekR.width, 0, 1) * dur : -1;
                if (t >= 0 && t != seek_last) {
                    if (player_is_playing(P)) player_pause(P);
                    player_seek(P, t); seek_last = t;
                }
            } else {
                seek_drag = false;
                if (seek_resume && !player_is_playing(P)) player_play(P);
            }
        }
        if (vol_drag) { if (IsMouseButtonDown(MOUSE_BUTTON_LEFT)) g_volume = 2.0f * clampf((mp.x - volR.x) / volR.width, 0, 1), g_muted = false, player_set_volume(P, g_volume); else vol_drag = false; }

        // A freshly opened panel starts at the top; the previous panel's scroll
        // offset means nothing here.
        { static int last_panel = -1;                     // -1 = first frame, nothing to reset
          if (last_panel < 0) last_panel = g_panel;
          else if (g_panel != last_panel) { last_panel = g_panel; g_pnl_scroll = 0; } }

        // panel interactions (handled in draw section via helper) — compute panel rect
        Rectangle panelR = { 0 };
        if (g_panel != PANEL_NONE) {
            float pw = (W < 860) ? fminf(W - 24, 430) : 430;
            panelR = (Rectangle){ PXSNAP(W - pw - 12), TBH + 10, pw, PXSNAP(H - TBH - CBH - 24) };
        }

        // ---- click on video → play/pause; double-click → fullscreen ----
        if (IsMouseButtonPressed(MOUSE_BUTTON_LEFT) && !consumed && !g_resizing && !g_moving && !seek_drag && !vol_drag
            && mp.y > TBH && mp.y < H - (ctl ? CBH : 0)
            && !(g_panel != PANEL_NONE && CheckCollisionPointRec(mp, panelR))) {
            if (now - last_click_t < 0.32) { toggle_fullscreen(); last_click_t = -1; }
            else { last_click_t = now; if (open && g_click_pause) { player_toggle(P); g_center_flash = now; g_center_play = player_is_playing(P); } }
        }

        // Wheel scrolls whichever panel is under the cursor, and changes the
        // volume everywhere else. Every panel scrolls: the wheel falling through
        // to the volume over a track list was how its last tracks stayed hidden.
        float wheel = GetMouseWheelMove();
        if (wheel != 0) {
            bool over_panel = g_panel != PANEL_NONE && CheckCollisionPointRec(mp, panelR);
            if      (!over_panel)                set_volume(g_volume + wheel * 0.05f);
            else if (g_panel == PANEL_PLAYLIST)  g_pl_scroll  -= (int)wheel;
            else if (g_panel == PANEL_SETTINGS)  g_set_scroll -= wheel * 36;
            else                                 g_pnl_scroll -= wheel * 36;
        }

        // ---- keyboard ----
        if (IsKeyPressed(KEY_SPACE) && open) { player_toggle(P); g_center_flash = now; g_center_play = player_is_playing(P); }
        if (open && IsKeyPressed(KEY_RIGHT)) { player_seek_relative(P, 5);  osd("» +5s"); }
        if (open && IsKeyPressed(KEY_LEFT))  { player_seek_relative(P, -5); osd("« -5s"); }
        if (open && IsKeyPressed(KEY_L))     { player_seek_relative(P, 10);  osd("» +10s"); }
        if (open && IsKeyPressed(KEY_J))     { player_seek_relative(P, -10); osd("« -10s"); }
        if (IsKeyPressed(KEY_UP))   set_volume(g_volume + 0.05f);
        if (IsKeyPressed(KEY_DOWN)) set_volume(g_volume - 0.05f);
        if (IsKeyPressed(KEY_M)) toggle_mute();
        if (IsKeyPressed(KEY_F)) toggle_fullscreen();
        if (IsKeyPressed(KEY_N)) next_track();
        if (IsKeyPressed(KEY_B)) prev_track();
        if (IsKeyPressed(KEY_S)) snapshot();
        if (IsKeyPressed(KEY_T)) { g_aot = !g_aot; if (g_aot) SetWindowState(FLAG_WINDOW_TOPMOST); else ClearWindowState(FLAG_WINDOW_TOPMOST); osd(g_aot ? "Always on top" : "Always on top off"); }
        if (IsKeyPressed(KEY_Q)) g_panel = (g_panel == PANEL_PLAYLIST) ? PANEL_NONE : PANEL_PLAYLIST;
        if (IsKeyPressed(KEY_A)) g_panel = (g_panel == PANEL_ADJUST) ? PANEL_NONE : PANEL_ADJUST;
        if (IsKeyPressed(KEY_G)) g_panel = (g_panel == PANEL_SETTINGS) ? PANEL_NONE : PANEL_SETTINGS;
        if (IsKeyPressed(KEY_LEFT_BRACKET)  || IsKeyPressed(KEY_MINUS) || IsKeyPressed(KEY_KP_SUBTRACT)) { player_set_speed(P, player_speed(P) - 0.1); osd("Speed %.2fx", player_speed(P)); }
        if (IsKeyPressed(KEY_RIGHT_BRACKET) || IsKeyPressed(KEY_EQUAL) || IsKeyPressed(KEY_KP_ADD))      { player_set_speed(P, player_speed(P) + 0.1); osd("Speed %.2fx", player_speed(P)); }
        if (IsKeyPressed(KEY_BACKSLASH))     { player_set_speed(P, 1.0); osd("Speed 1.00x"); }
        {   // subtitle delay: , / . nudge by 50 ms (500 ms with Shift), / resets
            int step = (IsKeyDown(KEY_LEFT_SHIFT) || IsKeyDown(KEY_RIGHT_SHIFT)) ? 500 : 50;
            if (IsKeyPressed(KEY_COMMA))  set_sub_delay(g_sub_delay_ms - step);
            if (IsKeyPressed(KEY_PERIOD)) set_sub_delay(g_sub_delay_ms + step);
            if (IsKeyPressed(KEY_SLASH))  set_sub_delay(0);
        }
        if (IsKeyPressed(KEY_R)) { g_repeat = (g_repeat + 1) % 3; playlist_set_loop(&PL, g_repeat == 2); osd(g_repeat==0?"Repeat off":g_repeat==1?"Repeat one":"Repeat all"); }
        if (IsKeyPressed(KEY_C)) {  // cycle subtitle track
            int n = player_track_count(P), cur = player_current_sub(P), found = -1, first = -1;
            for (int i = 0; i < n; i++) { const TrackInfo *t = player_track(P, i); if (t->kind != TRACK_SUBTITLE) continue; if (first < 0) first = t->stream_index; if (t->stream_index == cur) { /* next */ for (int j = i + 1; j < n; j++) { if (player_track(P, j)->kind == TRACK_SUBTITLE) { found = player_track(P, j)->stream_index; break; } } break; } }
            if (cur < 0) { if (first >= 0) { g_subs_on = true; g_sub_source = SUB_EMBEDDED; g_sub_gen_seen = player_sub_generation(P) - 1; player_set_sub_track(P, first); osd("Subtitles on"); } else osd("No subtitles"); }
            else if (found >= 0) { g_sub_source = SUB_EMBEDDED; g_sub_gen_seen = player_sub_generation(P) - 1; player_set_sub_track(P, found); osd("Subtitle track changed"); }
            else { g_subs_on = false; g_sub_source = SUB_NONE; subs_clear(SUB); player_set_sub_track(P, -1); osd("Subtitles off"); }
        }
        if (IsKeyPressed(KEY_X)) {  // cycle audio track
            int n = player_track_count(P), cur = player_current_audio(P), found = -1, first = -1;
            for (int i = 0; i < n; i++) { const TrackInfo *t = player_track(P, i); if (t->kind != TRACK_AUDIO) continue; if (first < 0) first = t->stream_index; if (t->stream_index == cur) { for (int j = i + 1; j < n; j++) { if (player_track(P, j)->kind == TRACK_AUDIO) { found = player_track(P, j)->stream_index; break; } } break; } }
            int pick = (found >= 0) ? found : first;
            if (pick >= 0 && pick != cur) { player_set_audio_track(P, pick); osd("Audio track changed"); }
        }
        if (IsKeyPressed(KEY_O)) open_dialog();
        if (IsKeyPressed(KEY_ESCAPE)) { if (g_menu_open) g_menu_open = false; else if (g_panel != PANEL_NONE) g_panel = PANEL_NONE; else if (g_fullscreen) toggle_fullscreen(); }

        // ---- subtitle pipeline ----
        if (open && g_sub_source == SUB_EMBEDDED) {
            unsigned gen = player_sub_generation(P);
            if (gen != g_sub_gen_seen) {
                g_sub_gen_seen = gen;
                if (!player_sub_is_bitmap(P) && player_current_sub(P) >= 0) {
                    int hs; const uint8_t *hd = player_sub_header(P, &hs);
                    subs_set_size(SUB, player_video_width(P), player_video_height(P));
                    subs_begin_embedded(SUB, hd, hs);
                    subs_set_plaintext(SUB, !cur_sub_is_ass());
                    // demux the whole track in the background — once it swaps in,
                    // seeking can never land on a missing line
                    subs_preload_start(SUB, player_path(P), player_current_sub(P));
                } else subs_clear(SUB);
            }
            if (!player_sub_is_bitmap(P)) {
                subs_preload_update(SUB);
                long long s, d; char *a;
                while (player_pop_sub_text(P, &s, &d, &a)) {
                    if (!subs_is_preloaded(SUB)) subs_feed(SUB, a, s, d);  // live feed until preload lands
                    free(a);
                }
            }
        }

        // ====== DRAW (native resolution; gx anti-aliases every shape and glyph) ======
        if (g_shot) {
            if (shot_rt.texture.width != GetScreenWidth() || shot_rt.texture.height != GetScreenHeight()) {
                if (shot_rt.id) UnloadRenderTexture(shot_rt);
                shot_rt = LoadRenderTexture(GetScreenWidth(), GetScreenHeight());
            }
            BeginTextureMode(shot_rt);
        } else BeginDrawing();
        ClearBackground((open && player_has_video(P) && g_letterbox_black) ? BLACK : BG1);
        rlPushMatrix();
        rlScalef(S, S, 1.0f);

        // video rect (letterboxed)
        Rectangle vr = { 0, 0, 0, 0 };
        if (open && player_has_video(P)) {
            TiviFrame frm; bool changed;
            bool planar = false;
            if (player_frame(P, &frm, &changed)) {
                if (changed) g_perf_vidupd++;
                // adaptive theme: average a sparse grid (~200 samples, 2×/s — negligible)
                if (g_theme == NTHEMES && now - g_ad_last > 0.5 && frm.w > 32 && frm.h > 32) {
                    g_ad_last = now;
                    int sx = frm.w / 16, sy = frm.h / 12;
                    float ar = 0, ag = 0, ab = 0; int n = 0;
                    if (frm.fmt == TIVI_PIX_RGBA) {
                        for (int yy = sy / 2; yy < frm.h; yy += sy) {
                            const uint8_t *row = frm.plane[0] + (size_t)yy * frm.stride[0];
                            for (int xx = sx / 2; xx < frm.w; xx += sx) { const uint8_t *p = row + (size_t)xx * 4; ar += p[0]; ag += p[1]; ab += p[2]; n++; }
                        }
                        if (n) adaptive_targets(ar / n / 255.0f, ag / n / 255.0f, ab / n / 255.0f);
                    } else {
                        float ay = 0, au = 0, av = 0;
                        bool p10 = (frm.fmt == TIVI_PIX_P010);
                        for (int yy = sy / 2; yy < frm.h; yy += sy) {
                            const uint8_t *yrow = frm.plane[0] + (size_t)yy * frm.stride[0];
                            const uint8_t *crow = frm.plane[1] + (size_t)(yy / 2) * frm.stride[1];
                            for (int xx = sx / 2; xx < frm.w; xx += sx) {
                                if (p10) { ay += ((const uint16_t *)yrow)[xx] / 65535.0f;
                                           au += ((const uint16_t *)crow)[(xx / 2) * 2] / 65535.0f;
                                           av += ((const uint16_t *)crow)[(xx / 2) * 2 + 1] / 65535.0f; }
                                else     { ay += yrow[xx] / 255.0f;
                                           au += crow[(xx / 2) * 2] / 255.0f;
                                           av += crow[(xx / 2) * 2 + 1] / 255.0f; }
                                n++;
                            }
                        }
                        if (n) {   // same affine transform the shader uses
                            YuvXfm x = yuvtex_transform(&frm);
                            float y = ay / n, u = au / n, v = av / n;
                            adaptive_targets(clampf(x.c0.x * y + x.c1.x * u + x.c2.x * v + x.off.x, 0, 1),
                                             clampf(x.c0.y * y + x.c1.y * u + x.c2.y * v + x.off.y, 0, 1),
                                             clampf(x.c0.z * y + x.c1.z * u + x.c2.z * v + x.off.z, 0, 1));
                        }
                    }
                }
                if (frm.fmt == TIVI_PIX_RGBA) {
                    ensure_vtex(frm.w, frm.h);
                    if (changed) UpdateTexture(vtex, frm.plane[0]);
                } else {
                    // GPU color-conversion path: (re)upload the Y/UV planes on a new
                    // frame or geometry change, and refresh the conversion transform.
                    if (changed || !g_yuv.valid || g_yuv.w != frm.w || g_yuv.h != frm.h || g_yuv.fmt != frm.fmt) {
                        if (yuvtex_update(&g_yuv, &frm)) g_yuv_xfm = yuvtex_transform(&frm);
                    }
                    planar = g_yuv.valid;
                }
            }
            float vw = (float)player_video_width(P), vh = (float)player_video_height(P);
            // letterbox in device pixels, so the picture's edges land on whole pixels
            float fbw = (float)GetScreenWidth(), fbh = (float)GetScreenHeight();
            float scale = fminf(fbw / vw, fbh / vh);
            float dw = roundf(vw * scale), dh = roundf(vh * scale);
            vr = (Rectangle){ roundf((fbw - dw) / 2) / S, roundf((fbh - dh) / 2) / S, dw / S, dh / S };
            if (planar) {
                apply_adjustments_uniforms();
                int conv = 1;
                SetShaderValue(adjShader, locConvert, &conv, SHADER_UNIFORM_INT);
                SetShaderValue(adjShader, locC0, &g_yuv_xfm.c0, SHADER_UNIFORM_VEC3);
                SetShaderValue(adjShader, locC1, &g_yuv_xfm.c1, SHADER_UNIFORM_VEC3);
                SetShaderValue(adjShader, locC2, &g_yuv_xfm.c2, SHADER_UNIFORM_VEC3);
                SetShaderValue(adjShader, locYoff, &g_yuv_xfm.off, SHADER_UNIFORM_VEC3);
                BeginShaderMode(adjShader);
                // Must be inside Begin/EndShaderMode: the sampler registers in the
                // render batch's texture slots, and any batch flush (e.g. the shader
                // switch in BeginShaderMode) resets them — binding before the switch
                // leaves the UV unit empty and the picture green.
                SetShaderValueTexture(adjShader, locTexUV, g_yuv.uv);
                DrawTexturePro(g_yuv.y, (Rectangle){ 0, 0, (float)g_yuv.w, (float)g_yuv.h }, vr, (Vector2){ 0, 0 }, 0, WHITE);
                EndShaderMode();
            } else if (vtex_valid) {
                apply_adjustments_uniforms();
                int conv = 0;
                SetShaderValue(adjShader, locConvert, &conv, SHADER_UNIFORM_INT);
                BeginShaderMode(adjShader);
                DrawTexturePro(vtex, (Rectangle){ 0, 0, (float)vtex_w, (float)vtex_h }, vr, (Vector2){ 0, 0 }, 0, WHITE);
                EndShaderMode();
            }
            // subtitles over the video rect. When the control bar is up, the overlay
            // slides up so subs clear the buttons (VLC-style). It moves as a whole:
            // squeezing it into a shorter rect would squash the glyphs.
            if (g_subs_on) {
                Rectangle svr = vr;
                {
                    static float lift = 0;
                    float overlap = (vr.y + vr.height) - (H - CBH), want = 0;
                    if (ctl && overlap > 0) want = fminf(overlap + 14, vr.height * 0.5f);
                    lift = approach(lift, want, (float)dt);
                    svr.y -= roundf(lift * S) / S;
                }
                if (g_sub_source == SUB_EMBEDDED && player_sub_is_bitmap(P)) {
                    // Centre the subtitle canvas on the picture, covering it: equal
                    // sizes map 1:1, a cropped encode gets its missing bars back.
                    // Lines may land in the letterbox, but never off the window or
                    // under the control bar.
                    static float floor_y = 0;
                    float want_floor = ctl ? H - CBH - 14 : H - 12;
                    floor_y = (floor_y > 0) ? approach(floor_y, want_floor, (float)dt) : want_floor;
                    SubImage si;
                    if (player_active_sub_bitmap(P, &si)) {
                        float k = fmaxf(vw / si.canvas_w, vh / si.canvas_h);   // canvas px → video px
                        float kx = k * vr.width / vw, ky = k * vr.height / vh; // canvas px → screen
                        Rectangle d = { vr.x + vr.width  / 2 + (si.x - si.canvas_w / 2.0f) * kx,
                                        vr.y + vr.height / 2 + (si.y - si.canvas_h / 2.0f) * ky,
                                        si.w * kx, si.h * ky };
                        d.y = fmaxf(0, fminf(d.y, floor_y - d.height));
                        d.x = fmaxf(0, fminf(d.x, W - d.width));
                        ensure_stex(si.w, si.h); UpdateTexture(stex, si.rgba);
                        DrawTexturePro(stex, (Rectangle){ 0, 0, (float)si.w, (float)si.h }, d, (Vector2){ 0, 0 }, 0, WHITE);
                    }
                } else if (g_sub_source != SUB_NONE) {
                    // Render the libass overlay at the on-screen video size (not the
                    // video's native size) so glyphs rasterize at display resolution —
                    // crisp AA like VLC instead of a stretched low-res bitmap.
                    subs_set_size(SUB, (int)(vr.width * S + 0.5f), (int)(vr.height * S + 0.5f));
                    uint8_t *sr; int sw, sh; bool sch;
                    // A positive delay shows subtitles later, i.e. renders the line
                    // that belongs to an earlier moment in the file.
                    long long snow = (long long)(player_position(P) * 1000.0) - g_sub_delay_ms;
                    if (subs_render(SUB, snow, &sr, &sw, &sh, &sch)) {
                        ensure_stex(sw, sh); if (sch) UpdateTexture(stex, sr);
                        DrawTexturePro(stex, (Rectangle){ 0, 0, (float)sw, (float)sh }, svr, (Vector2){ 0, 0 }, 0, WHITE);
                    }
                }
            }
        } else {
            // placeholder
            gx_grad_v((Rectangle){ 0, 0, W, H }, BG0, BG1);
            { float bx0 = PXSNAP(W / 2.0f - 56), by0 = PXSNAP(H / 2.0f - 96);
              gx_rrect((Rectangle){ bx0, by0, 112, 112 }, 26, ACCENT);
              ic_play(bx0 + 59, by0 + 56, 26, BG1); }
            const char *t1 = (open && !player_has_video(P)) ? player_title(P)
                           : (open ? "Loading…" : "Drop a video to begin");
            Vector2 m1 = gx_measure(fBig, t1, 48, 0.3f);
            draw_fit(fBig, t1, (Vector2){ (W - fminf(m1.x, W - 80)) / 2, H / 2.0f + 48 }, 48, 0.3f, TXT, W - 80);
            const char *t2 = (open && !player_has_video(P)) ? "Audio — no video stream" : "or press O / the + button to open files";
            Vector2 m2 = gx_measure(fSmall, t2, 21, 0.3f);
            gx_text(fSmall, t2, (Vector2){ (W - m2.x) / 2, H / 2.0f + 112 }, 21, 0.3f, MUT);
        }

        // center play/pause flash
        if (now - g_center_flash < 0.5) {
            float k = 1.0f - (float)((now - g_center_flash) / 0.5);
            Color cc = alpha(BG1, (unsigned char)(150 * k));
            gx_circle(W / 2.0f, H / 2.0f, 52, cc);
            if (g_center_play) ic_play(W / 2.0f + 4, H / 2.0f, 22, afade(TXT, k)); else ic_pause(W / 2.0f, H / 2.0f, 20, afade(TXT, k));
        }

        // ---- top bar overlay ----
        float ca = g_ctrl;
        if (ca > 0.01f) {
            gx_grad_v((Rectangle){ 0, 0, W, TBH + 30 }, afade(BG1, 0.80f * ca), afade(BG1, 0.0f));
            // wordmark + filename (the name gets whatever room the window buttons leave)
            gx_text(fUI, "tivi", (Vector2){ openR.x + 40, 11 }, 26, 2.0f, afade(ACCENT, ca));
            float titleW = aotR.x - 18 - (openR.x + 112);
            if (open && titleW > 48) draw_fit(fSmall, player_title(P), (Vector2){ openR.x + 112, 15 }, 20, 0.2f, afade(MUT, ca), titleW);
            // open +
            bool hOpen = CheckCollisionPointRec(mp, openR);
            Color co = afade(hOpen ? TXT : MUT, ca);
            float ox = openR.x + 13, oy = openR.y + 13;
            gx_arc(ox, oy, 9.5f, 11.5f, 0, 360, co);
            gx_line_round((Vector2){ ox, oy - 5 }, (Vector2){ ox, oy + 5 }, IT, co);
            gx_line_round((Vector2){ ox - 5, oy }, (Vector2){ ox + 5, oy }, IT, co);
            // window buttons: a soft plate under the cursor, red for close
            Rectangle wb[4] = { aotR, minR, maxR, closeR };
            for (int i = 0; i < 4; i++)
                if (CheckCollisionPointRec(mp, wb[i]))
                    plate(wb[i], 3, afade(i == 3 ? (Color){ 214, 72, 58, 235 } : alpha(WHITE, 26), ca));
            // always-on-top pin
            Color ca1 = afade(g_aot ? ACCENT : (CheckCollisionPointRec(mp, aotR) ? TXT : MUT), ca);
            float ax = aotR.x + 13, ay = aotR.y + 13;
            gx_line_round((Vector2){ ax - 6, ay + 5 }, (Vector2){ ax + 6, ay + 5 }, IT, ca1);
            gx_line((Vector2){ ax, ay - 4 }, (Vector2){ ax, ay + 5 }, IT, ca1);
            gx_circle(ax, ay - 4, 3.4f, ca1);
            // minimize / maximize-or-restore / close — hairline glyphs like native captions
            const float WT = 1.2f;
            Color cm = afade(CheckCollisionPointRec(mp, minR) ? TXT : MUT, ca);
            gx_line((Vector2){ minR.x + 7, minR.y + 13 }, (Vector2){ minR.x + 19, minR.y + 13 }, WT, cm);
            Color cx = afade(CheckCollisionPointRec(mp, maxR) ? TXT : MUT, ca);
            if (g_maximized || g_fullscreen || os_is_zoomed(hwnd)) {   // restore: a window in front of another
                gx_rrect_line((Rectangle){ maxR.x + 7, maxR.y + 10, 9, 9 }, 1.5f, WT, cx);
                gx_line((Vector2){ maxR.x + 10, maxR.y + 7.5f }, (Vector2){ maxR.x + 19, maxR.y + 7.5f }, WT, cx);
                gx_line((Vector2){ maxR.x + 18.5f, maxR.y + 7 }, (Vector2){ maxR.x + 18.5f, maxR.y + 16 }, WT, cx);
            } else gx_rrect_line((Rectangle){ maxR.x + 7, maxR.y + 7, 12, 12 }, 1.5f, WT, cx);
            bool hClose = CheckCollisionPointRec(mp, closeR);
            ic_cross(closeR.x + 13, closeR.y + 13, 5.5f, 1.4f, afade(hClose ? WHITE : MUT, ca));
        }

        // ---- bottom control bar overlay ----
        if (ca > 0.01f) {
            gx_grad_v((Rectangle){ 0, ctrlbar.y - 24, W, H - ctrlbar.y + 24 }, afade(BG1, 0.0f), afade(BG1, 0.86f * ca));
            // seek bar
            double dur = player_duration(P), pos = player_position(P);
            float t = (dur > 0) ? (float)(pos / dur) : 0; t = clampf(t, 0, 1);
            Rectangle seekHit = { seekR.x - 4, seekR.y - 12, seekR.width + 8, 28 };
            bool seekHover = ctl && CheckCollisionPointRec(mp, seekHit);
            static float seekGrow = 0;                      // knob eases out under the cursor
            seekGrow = approach(seekGrow, (seekHover || seek_drag) ? 1.0f : 0.0f, (float)dt);
            gx_rrect(seekR, 3, afade(TRK, ca));
            gx_rrect((Rectangle){ seekR.x, seekR.y, seekR.width * t, seekR.height }, 3, afade(ACCENT, ca));
            gx_circle(seekR.x + seekR.width * t, seekR.y + 3, 6 + 3 * seekGrow, afade(TXT, ca));
            if ((seekHover || seek_drag) && dur > 0) {      // the time under the cursor
                float ht = clampf((mp.x - seekR.x) / seekR.width, 0, 1);
                char hb[24]; fmt_time(ht * dur, hb, sizeof hb);
                Vector2 hm = gx_measure(fSmall, hb, 16, 0.2f);
                Rectangle tip = { seekR.x + seekR.width * ht - hm.x / 2 - 9, seekR.y - 36, hm.x + 18, 26 };
                tip.x = clampf(tip.x, 6, W - 6 - tip.width);
                gx_rrect(tip, 8, afade(alpha(BG1, 235), ca));
                text_center(fSmall, hb, tip, 16, 0.2f, afade(TXT, ca));
            }
            char tl[24], tr[24]; fmt_time(pos, tl, sizeof tl); fmt_time(dur, tr, sizeof tr);
            char tb[52]; snprintf(tb, sizeof tb, "%s / %s", tl, tr);
            gx_text(fSmall, tb, (Vector2){ pad, seekR.y + 11 }, 19, 0.3f, afade(MUT, ca));
            if (player_speed(P) != 1.0) {
                char sp[16]; snprintf(sp, sizeof sp, "%.2fx", player_speed(P));
                Vector2 mw = gx_measure(fSmall, sp, 19, 0.3f);
                gx_text(fSmall, sp, (Vector2){ W - pad - mw.x, seekR.y + 11 }, 19, 0.3f, afade(ACCENT, ca));
            }

            // transport
            bool hPlay = ctl && CheckCollisionPointRec(mp, playR);
            static float playGrow = 0;
            playGrow = approach(playGrow, hPlay ? 1.0f : 0.0f, (float)dt);
            gx_circle(midx, ty, 27 + 1.5f * playGrow, afade(clerp(ACCENT, WHITE, 0.14f * playGrow), ca));
            if (playing) ic_pause(midx, ty, 11, afade(BG1, ca)); else ic_play(midx + 1.5f, ty, 12.5f, afade(BG1, ca));
            ic_prev(prevR.x + 20, prevR.y + 20, 11, afade(CheckCollisionPointRec(mp, prevR) ? TXT : alpha(TXT, 200), ca));
            {   // next: dimmed at the end of the queue (unless repeat-all / shuffle wraps), with a hover hint
                bool canNext = playlist_has_next(&PL);
                bool nh = CheckCollisionPointRec(mp, nextR);
                ic_next(nextR.x + 20, nextR.y + 20, 11, afade(!canNext ? alpha(TXT, 70) : nh ? TXT : alpha(TXT, 200), ca));
                static double nextHoverT = -1;
                if (nh && !canNext) { if (nextHoverT < 0) nextHoverT = now; } else nextHoverT = -1;
                if (nextHoverT >= 0 && now - nextHoverT > 0.35) {
                    const char *tip = playlist_count(&PL) > 1 ? "Last in playlist  ·  R for repeat all" : "Nothing queued next";
                    Vector2 tw = gx_measure(fSmall, tip, 16, 0.2f);
                    Rectangle tr2 = { nextR.x + 20 - tw.x / 2 - 12, nextR.y - 40, tw.x + 24, 28 };
                    tr2.x = clampf(tr2.x, 8, W - 8 - tr2.width);
                    gx_rrect(tr2, 8, afade(alpha(BG1, 240), ca));
                    text_center(fSmall, tip, tr2, 16, 0.2f, afade(TXT, ca));
                }
            }
            // volume
            float vfrac = clampf((g_muted ? 0 : g_volume) / 2.0f, 0, 1);   // slider spans 0..200%
            bool hMute = ctl && CheckCollisionPointRec(mp, muteR);
            if (g_muted) ic_speaker_mute(muteR.x + 16, muteR.y + 16, 11, afade(hMute ? TXT : MUT, ca));
            else         ic_audio(muteR.x + 16, muteR.y + 16, 11, afade(hMute ? TXT : MUT, ca));
            if (hasVol) {
                float half = volR.width * 0.5f;
                gx_rrect(volR, 3.5f, afade(TRK, ca));
                gx_rrect((Rectangle){ volR.x, volR.y, volR.width * fminf(vfrac, 0.5f), volR.height }, 3.5f, afade(clerp(MUT, TXT, 0.45f), ca));
                if (vfrac > 0.5f) {   // boosted range past 100% runs hot (square where it meets the normal range)
                    float bw2 = volR.width * (vfrac - 0.5f);
                    gx_rect((Rectangle){ volR.x + half, volR.y, fminf(bw2, 3.5f), volR.height }, afade((Color){ 226, 138, 88, 255 }, ca));
                    gx_rrect((Rectangle){ volR.x + half, volR.y, bw2, volR.height }, 3.5f, afade((Color){ 226, 138, 88, 255 }, ca));
                }
                gx_rect((Rectangle){ volR.x + half - 1, volR.y - 3, 2, 13 }, afade(alpha(MUT, 150), ca));   // 100% notch
                gx_circle(volR.x + volR.width * vfrac, volR.y + 3.5f, vol_drag ? 8 : 7, afade(TXT, ca));
            }
            // right buttons: plate when hovered or when their panel is open
            struct { Rectangle r; bool on; } rb[6] = {
                { ccR, g_panel == PANEL_SUBS }, { audR, g_panel == PANEL_AUDIO }, { adjR, g_panel == PANEL_ADJUST },
                { plR, g_panel == PANEL_PLAYLIST }, { setR, g_panel == PANEL_SETTINGS }, { fullR, false } };
            bool rh[6];
            for (int i = 0; i < 6; i++) {
                rh[i] = ctl && CheckCollisionPointRec(mp, rb[i].r);
                if (rb[i].on)    plate(rb[i].r, 1, afade(alpha(ACCENT, 34), ca));
                else if (rh[i])  plate(rb[i].r, 1, afade(alpha(WHITE, 20), ca));
            }
            bool subsOn = g_subs_on && g_sub_source != SUB_NONE;
            ic_cc(ccR.x + 18, ccR.y + 18, 12, afade((subsOn || rb[0].on) ? ACCENT : (rh[0] ? TXT : MUT), ca));
            ic_notes(audR.x + 18, audR.y + 18, 12, afade(rb[1].on ? ACCENT : (rh[1] ? TXT : MUT), ca));
            ic_adjust(adjR.x + 18, adjR.y + 18, 12, afade(rb[2].on ? ACCENT : (rh[2] ? TXT : MUT), ca));
            ic_list(plR.x + 18, plR.y + 18, 12, afade(rb[3].on ? ACCENT : (rh[3] ? TXT : MUT), ca));
            ic_gear(setR.x + 18, setR.y + 18, 11, afade(rb[4].on ? ACCENT : (rh[4] ? TXT : MUT), ca));
            ic_full(fullR.x + 18, fullR.y + 18, 9.5f, afade(rh[5] ? TXT : MUT, ca));
        }

        // ---- panel ----
        if (g_panel != PANEL_NONE) {
            gx_shadow(panelR, 12, 22, 0, 6, alpha(BLACK, 110));
            gx_rrect_box(panelR, 12, alpha(BG0, 248), 1, alpha(WHITE, 22));
            float px = panelR.x + 18, py = panelR.y + 16, iw = panelR.width - 36;
            const char *titles[] = { "", "PLAYLIST", "AUDIO TRACKS", "SUBTITLES", "ADJUSTMENTS", "SETTINGS" };
            gx_text(fSmall, titles[g_panel], (Vector2){ px, py }, 17, 3.0f, ACCENT);
            py += 42;
            float rowH = 48;

            if (g_panel == PANEL_PLAYLIST) {
                int n = playlist_count(&PL), cur = playlist_index(&PL);
                if (n == 0) gx_text(fSmall, "Queue is empty — drop files in", (Vector2){ px, py + 8 }, 20, 0.2f, MUT);
                float listTop = py;
                int maxRows = (int)((panelR.y + panelR.height - 12 - listTop) / rowH);
                if (maxRows < 1) maxRows = 1;
                int maxScroll = n - maxRows; if (maxScroll < 0) maxScroll = 0;
                if (g_pl_scroll > maxScroll) g_pl_scroll = maxScroll;
                if (g_pl_scroll < 0) g_pl_scroll = 0;
                // the number column is as wide as the largest index on screen needs
                char widest[16]; snprintf(widest, sizeof widest, "%d", g_pl_scroll + maxRows < n ? g_pl_scroll + maxRows : n);
                float numW = fmaxf(34, gx_measure(fSmall, widest, 18, 0.5f).x + 16);
                for (int r = 0; r < maxRows; r++) {
                    int i = g_pl_scroll + r;
                    if (i >= n) break;
                    float ry = listTop + r * rowH;
                    Rectangle row = { px - 6, ry, iw + 12, rowH - 4 };
                    bool hov = CheckCollisionPointRec(mp, row);
                    bool isDrag = (i == g_q_drag);
                    if (i == cur)     rr(row, 0.4f, alpha(ACCENT, 34));
                    else if (isDrag)  rr(row, 0.4f, alpha(WHITE, 28));
                    else if (hov)     rr(row, 0.4f, alpha(WHITE, 12));
                    char num[16]; snprintf(num, sizeof num, "%d", i + 1);
                    gx_text(fSmall, num, (Vector2){ px, ry + 14 }, 18, 0.5f, i == cur ? ACCENT : alpha(MUT, 150));
                    const char *bn = GetFileName(PL.paths[i]);
                    // the name keeps clear of the grip and the remove button while they show
                    draw_fit(fSmall, bn, (Vector2){ px + numW, ry + 13 }, 20, 0.2f, i == cur ? TXT : alpha(TXT, 205),
                             iw - numW - ((hov || isDrag) ? 58 : 6));
                    // grip dots + remove × on hover
                    Rectangle xR = { px + iw - 26, ry + (rowH - 4) / 2 - 12, 24, 24 };
                    if (hov || isDrag) {
                        for (int a = 0; a < 2; a++) for (int b = 0; b < 3; b++)
                            gx_circle(px + iw - 44 + a * 5, ry + (rowH - 4) / 2 - 6 + b * 6, 1.5f, alpha(MUT, 150));
                        bool xh = CheckCollisionPointRec(mp, xR);
                        Color xc = xh ? (Color){ 235, 110, 90, 255 } : alpha(TXT, 200);
                        if (xh) gx_rrect(xR, 7, alpha(WHITE, 18));
                        ic_cross(xR.x + 12, xR.y + 12, 5, 1.8f, xc);
                    }
                    if (hov && IsMouseButtonPressed(MOUSE_BUTTON_LEFT)) {
                        if (CheckCollisionPointRec(mp, xR)) {
                            bool removedCur = playlist_remove(&PL, i);
                            if (removedCur) { const char *p2 = playlist_current(&PL);
                                              if (p2) load_file(p2); else { remember_current(); player_close(P); } }
                        } else { g_q_press = i; g_q_press_y = mp.y; g_q_press_t = now; }
                        consumed = true;
                    }
                }
                // drag-to-reorder
                if (g_q_press >= 0 && g_q_drag < 0 && fabsf(mp.y - g_q_press_y) > 6) g_q_drag = g_q_press;
                if (g_q_drag >= 0) {
                    int t = g_pl_scroll + (int)((mp.y - listTop) / rowH);
                    if (t < 0) t = 0;
                    if (t >= n) t = n - 1;
                    g_q_target = t;
                    if (t >= g_pl_scroll && t < g_pl_scroll + maxRows) {
                        float ly = listTop + (t - g_pl_scroll) * rowH;
                        rr((Rectangle){ px - 6, ly - 2, iw + 12, 3 }, 1, ACCENT);
                    }
                }
                if (IsMouseButtonReleased(MOUSE_BUTTON_LEFT)) {
                    if (g_q_drag >= 0 && g_q_target >= 0 && g_q_target != g_q_drag) playlist_move(&PL, g_q_drag, g_q_target);
                    else if (g_q_press >= 0 && g_q_drag < 0 && (now - g_q_press_t) < 0.4) play_index(g_q_press);
                    g_q_press = g_q_drag = g_q_target = -1;
                }
                // scrollbar
                if (n > maxRows) {
                    float th = maxRows * rowH;
                    gx_rrect((Rectangle){ panelR.x + panelR.width - 6, listTop + th * g_pl_scroll / n, 3, fmaxf(th * maxRows / n, 24) }, 1.5f, alpha(ACCENT, 140));
                }
            } else if (g_panel == PANEL_AUDIO || g_panel == PANEL_SUBS) {
                int kind = (g_panel == PANEL_AUDIO) ? TRACK_AUDIO : TRACK_SUBTITLE;
                // A release with a dozen subtitle tracks overflows the panel; scroll it.
                static float trk_content_h = 4000;   // measured last frame (see panel_scroll_begin)
                PanelView pv = panel_scroll_begin(panelR, py, mp, &g_pnl_scroll, trk_content_h);
                py = pv.top + 6 - g_pnl_scroll;
                if (g_panel == PANEL_SUBS) {
                    bool offsel = (!g_subs_on || g_sub_source == SUB_NONE);
                    Rectangle row = { px - 6, py, iw + 12, rowH - 4 };
                    bool hov = pv.inview && CheckCollisionPointRec(mp, row);
                    if (offsel) rr(row, 0.4f, alpha(ACCENT, 34)); else if (hov) rr(row, 0.4f, alpha(WHITE, 12));
                    gx_text(fSmall, "Disable subtitles", (Vector2){ px, py + 13 }, 20, 0.2f, offsel ? ACCENT : TXT);
                    if (hov && IsMouseButtonPressed(MOUSE_BUTTON_LEFT)) { g_subs_on = false; g_sub_source = SUB_NONE; subs_clear(SUB); player_set_sub_track(P, -1); consumed = true; }
                    py += rowH;
                    Rectangle row2 = { px - 6, py, iw + 12, rowH - 4 };
                    bool hov2 = pv.inview && CheckCollisionPointRec(mp, row2);
                    if (hov2) rr(row2, 0.4f, alpha(WHITE, 12));
                    gx_text(fSmall, "Load subtitle file…", (Vector2){ px, py + 13 }, 20, 0.2f, TXT);
                    if (hov2 && IsMouseButtonPressed(MOUSE_BUTTON_LEFT)) { char sp[1024]; if (os_open_subtitle_file(sp, sizeof sp)) load_external_subs(sp); consumed = true; }
                    py += rowH;
                    // active external subtitle (if any)
                    if (g_sub_source == SUB_EXTERNAL) {
                        bool xsel = g_subs_on;
                        Rectangle row3 = { px - 6, py, iw + 12, rowH - 4 };
                        bool hov3 = pv.inview && CheckCollisionPointRec(mp, row3);
                        if (xsel) rr(row3, 0.4f, alpha(ACCENT, 34)); else if (hov3) rr(row3, 0.4f, alpha(WHITE, 12));
                        char lab[300]; snprintf(lab, sizeof lab, "External:  %s", g_ext_sub_name);
                        draw_fit(fSmall, lab, (Vector2){ px, py + 13 }, 20, 0.2f, xsel ? ACCENT : alpha(TXT, 220), iw);
                        if (hov3 && IsMouseButtonPressed(MOUSE_BUTTON_LEFT)) { g_subs_on = true; consumed = true; }
                        py += rowH;
                    }
                    // delay nudge, right where someone notices the subs are off
                    {
                        char dv[24]; snprintf(dv, sizeof dv, "%s%d ms", g_sub_delay_ms > 0 ? "+" : "", g_sub_delay_ms);
                        int dstep = stepper_row("Delay", dv, "-", "+", panelR, px, py + 4, mp, pv.inview);
                        if (dstep) { set_sub_delay(g_sub_delay_ms + dstep * 50); consumed = true; }
                        py += 38;
                        gx_text(fSmall, "Keys  ,  and  .   ·   /  resets", (Vector2){ px, py }, 15, 0.2f, alpha(MUT, 170));
                        py += 24;
                    }
                    py += 6;
                }
                int n = player_track_count(P);
                int cur = (kind == TRACK_AUDIO) ? player_current_audio(P) : player_current_sub(P);
                bool any = false;
                for (int i = 0; i < n; i++) {        // the scissor clips; no row is skipped
                    const TrackInfo *tr = player_track(P, i);
                    if (tr->kind != kind) continue;
                    any = true;
                    Rectangle row = { px - 6, py, iw + 12, rowH - 4 };
                    bool hov = pv.inview && CheckCollisionPointRec(mp, row);
                    bool sel = (tr->stream_index == cur) && (kind == TRACK_AUDIO || (g_subs_on && g_sub_source == SUB_EMBEDDED));
                    if (sel) rr(row, 0.4f, alpha(ACCENT, 34)); else if (hov) rr(row, 0.4f, alpha(WHITE, 12));
                    draw_fit(fSmall, tr->title, (Vector2){ px, py + 13 }, 20, 0.2f, sel ? ACCENT : alpha(TXT, 220), iw);
                    if (hov && IsMouseButtonPressed(MOUSE_BUTTON_LEFT)) {
                        if (kind == TRACK_AUDIO) { player_set_audio_track(P, tr->stream_index); }
                        else { g_subs_on = true; g_sub_source = SUB_EMBEDDED; g_sub_gen_seen = player_sub_generation(P) - 1; player_set_sub_track(P, tr->stream_index); }
                        consumed = true;
                    }
                    py += rowH;
                }
                if (!any) { gx_text(fSmall, kind == TRACK_AUDIO ? "No audio tracks" : "No embedded subtitles", (Vector2){ px, py + 8 }, 20, 0.2f, MUT); py += 34; }
                trk_content_h = (py + g_pnl_scroll) - pv.top;
                panel_scroll_end(pv, panelR, g_pnl_scroll, trk_content_h);
            } else if (g_panel == PANEL_ADJUST) {
                struct { const char *name; float *v; float lo, hi, def; } sl[] = {
                    { "Brightness", &CFG.brightness, -1, 1, 0 },
                    { "Contrast",   &CFG.contrast,    0, 2, 1 },
                    { "Saturation", &CFG.saturation,  0, 2, 1 },
                    { "Hue",        &CFG.hue,      -180, 180, 0 },
                    { "Gamma",      &CFG.gamma,     0.2f, 3, 1 },
                };
                // Five sliders plus Reset overflow a short window — scroll it too.
                static float adj_content_h = 4000;   // measured last frame
                PanelView pv = panel_scroll_begin(panelR, py, mp, &g_pnl_scroll, adj_content_h);
                py = pv.top + 6 - g_pnl_scroll;
                for (int i = 0; i < 5; i++) {
                    float yy = py + i * 60;
                    gx_text(fSmall, sl[i].name, (Vector2){ px, yy }, 19, 0.3f, TXT);
                    char val[16]; snprintf(val, sizeof val, "%.2f", *sl[i].v);
                    Vector2 mw = gx_measure(fSmall, val, 19, 0.3f);
                    gx_text(fSmall, val, (Vector2){ panelR.x + panelR.width - 18 - mw.x, yy }, 19, 0.3f, MUT);
                    Rectangle tr = { px, yy + 28, iw, 6 };
                    rr(tr, 1, TRK);
                    float frac = (*sl[i].v - sl[i].lo) / (sl[i].hi - sl[i].lo);
                    rr((Rectangle){ tr.x, tr.y, tr.width * frac, tr.height }, 1, ACCENT);
                    float hx = tr.x + tr.width * frac;
                    gx_circle(hx, tr.y + 3, 8, TXT);
                    Rectangle hit = { tr.x - 4, tr.y - 11, tr.width + 8, 28 };
                    if (slider_drag(10 + i, hit, mp, pv.inview)) { *sl[i].v = sl[i].lo + clampf((mp.x - tr.x) / tr.width, 0, 1) * (sl[i].hi - sl[i].lo); consumed = true; }
                }
                float ry = py + 5 * 60 + 8;
                Rectangle resetR = { px, ry, 104, 34 };
                bool rh = pv.inview && CheckCollisionPointRec(mp, resetR);
                gx_rrect_box(resetR, 8, rh ? alpha(ACCENT, 26) : BLANK, 1, rh ? ACCENT : alpha(MUT, 150));
                text_center(fSmall, "Reset", resetR, 17, 0.3f, rh ? ACCENT : MUT);
                if (rh && IsMouseButtonPressed(MOUSE_BUTTON_LEFT)) { CFG.brightness = 0; CFG.contrast = 1; CFG.saturation = 1; CFG.hue = 0; CFG.gamma = 1; consumed = true; }
                adj_content_h = (ry + 34 + g_pnl_scroll) - pv.top;
                panel_scroll_end(pv, panelR, g_pnl_scroll, adj_content_h);
            } else if (g_panel == PANEL_SETTINGS) {
                // Scrollable: small windows can't fit all settings + about.
                float viewTop = py - 6;
                float viewH = panelR.y + panelR.height - 10 - viewTop;
                Rectangle viewR = { panelR.x, viewTop, panelR.width, viewH };
                bool inview = CheckCollisionPointRec(mp, viewR);
                // Measured last frame. The seed is deliberately larger than any
                // real panel: on frame 1 it only feeds the clamp below, and a low
                // guess there pins TIVI_SHOT_SCROLL to the top of the panel.
                static float set_content_h = 4000;
                float maxScroll = set_content_h - viewH; if (maxScroll < 0) maxScroll = 0;
                if (g_set_scroll > maxScroll) g_set_scroll = maxScroll;
                if (g_set_scroll < 0) g_set_scroll = 0;
                gx_scissor(viewR);
                float yy = viewTop + 6 - g_set_scroll;

                // toggles
                const char *labels[8] = { "Always on top", "Black letterbox", "Shuffle", "Click video to pause",
                                          "Auto-queue folder", "Resume playback", "Continue last file", "Pin controls" };
                bool st[8] = { g_aot, g_letterbox_black, playlist_shuffle(&PL), g_click_pause,
                               CFG.auto_queue, CFG.resume_playback, CFG.continue_last, CFG.pin_controls };
                for (int i = 0; i < 8; i++) {
                    Rectangle row = { px - 6, yy - 6, iw + 12, 46 };
                    bool hov = inview && CheckCollisionPointRec(mp, row);
                    if (hov) rr(row, 0.3f, alpha(WHITE, 10));
                    gx_text(fSmall, labels[i], (Vector2){ px, yy + 6 }, 20, 0.3f, TXT);
                    float tx = panelR.x + panelR.width - 76;
                    draw_toggle(tx, yy, st[i]);
                    if (hov && IsMouseButtonPressed(MOUSE_BUTTON_LEFT)) {
                        if (i == 0) { g_aot = !g_aot; if (g_aot) SetWindowState(FLAG_WINDOW_TOPMOST); else ClearWindowState(FLAG_WINDOW_TOPMOST); }
                        else if (i == 1) g_letterbox_black = !g_letterbox_black;
                        else if (i == 2) playlist_set_shuffle(&PL, !playlist_shuffle(&PL));
                        else if (i == 3) g_click_pause = !g_click_pause;
                        else if (i == 4) { CFG.auto_queue = !CFG.auto_queue; osd("Auto-queue folder %s", CFG.auto_queue ? "on" : "off"); }
                        else if (i == 5) { CFG.resume_playback = !CFG.resume_playback;
                                           osd(CFG.resume_playback ? "Resume where you left off" : "Always start from the beginning"); }
                        else if (i == 6) { CFG.continue_last = !CFG.continue_last;
                                           set_last_file(player_is_open(P) ? player_path(P) : NULL);
                                           osd(CFG.continue_last ? "Starts with the last file" : "Starts empty"); }
                        else { CFG.pin_controls = !CFG.pin_controls; osd(CFG.pin_controls ? "Controls pinned" : "Controls auto-hide"); }
                        consumed = true;
                    }
                    yy += 50;
                }

                // repeat — segmented Off / One / All
                gx_text(fSmall, "Repeat", (Vector2){ px, yy + 6 }, 20, 0.3f, TXT);
                {
                    const char *rm[3] = { "Off", "One", "All" };
                    float segW = 46, segH = 28;
                    float tx = panelR.x + panelR.width - 22 - (segW * 3 + 8);
                    for (int k = 0; k < 3; k++) {
                        Rectangle seg = { tx + k * (segW + 4), yy, segW, segH };
                        bool selSeg = (g_repeat == k);
                        bool hs = inview && CheckCollisionPointRec(mp, seg);
                        gx_rrect(seg, 7, TRK);
                        if (selSeg)   gx_rrect_box(seg, 7, alpha(ACCENT, 60), 1, alpha(ACCENT, 200));
                        else if (hs)  gx_rrect(seg, 7, alpha(WHITE, 16));
                        text_center(fSmall, rm[k], seg, 16, 0.3f, selSeg ? TXT : MUT);
                        if (hs && IsMouseButtonPressed(MOUSE_BUTTON_LEFT)) { g_repeat = k; playlist_set_loop(&PL, g_repeat == 2); consumed = true; }
                    }
                    yy += 50;
                }

                // theme swatches
                gx_text(fSmall, "Theme", (Vector2){ px, yy + 6 }, 20, 0.3f, TXT);
                {
                    float sw = 28, gap = 10;
                    float tx = panelR.x + panelR.width - 22 - (NTHEMES + 1) * (sw + gap) + gap;
                    for (int k = 0; k <= NTHEMES; k++) {
                        Rectangle cell = { tx + k * (sw + gap), yy + 1, sw, sw };
                        bool hs = inview && CheckCollisionPointRec(mp, cell);
                        Vector2 cc = { cell.x + sw / 2, cell.y + sw / 2 };
                        if (k < NTHEMES) {
                            gx_rrect(cell, 7, THEMES[k].bg0);
                            gx_circle(cc.x, cc.y, 8, THEMES[k].accent);
                        } else {   // Adaptive: two-tone dot — palette follows the video
                            gx_rrect(cell, 7, (Color){ 36, 38, 44, 255 });
                            gx_arc(cc.x, cc.y, 0, 8, 90, 270, (Color){ 201, 130, 74, 255 });
                            gx_arc(cc.x, cc.y, 0, 8, 270, 450, (Color){ 92, 148, 210, 255 });
                        }
                        if (k == g_theme)  gx_rrect_line(cell, 7, 2, TXT);
                        else if (hs)       gx_rrect_line(cell, 7, 1, alpha(TXT, 130));
                        else               gx_rrect_line(cell, 7, 1, alpha(WHITE, 28));
                        if (hs && IsMouseButtonPressed(MOUSE_BUTTON_LEFT)) { apply_theme(k); osd("Theme: %s", k < NTHEMES ? THEMES[k].name : "Adaptive"); consumed = true; }
                    }
                    yy += 56;
                }

                gx_line((Vector2){ px, yy }, (Vector2){ px + iw, yy }, 1, alpha(WHITE, 16));
                yy += 16;

                // playback speed — slider (0.25–2.00x, 0.05 steps, snaps to 1.00) + presets
                gx_text(fSmall, "Playback speed", (Vector2){ px, yy }, 19, 0.3f, TXT);
                {
                    char spv[16]; snprintf(spv, sizeof spv, "%.2fx", player_speed(P));
                    Vector2 vm = gx_measure(fSmall, spv, 19, 0.3f);
                    gx_text(fSmall, spv, (Vector2){ panelR.x + panelR.width - 18 - vm.x, yy }, 19, 0.3f, ACCENT);
                    const float SLO = 0.25f, SHI = 2.0f;
                    Rectangle str = { px, yy + 30, iw, 6 };
                    float sfrac = clampf(((float)player_speed(P) - SLO) / (SHI - SLO), 0, 1);
                    rr(str, 1, TRK);
                    float n1 = str.x + str.width * ((1.0f - SLO) / (SHI - SLO));
                    gx_rect((Rectangle){ n1 - 1, str.y - 3, 2, 12 }, alpha(MUT, 120));   // 1.00x notch
                    rr((Rectangle){ str.x, str.y, str.width * sfrac, str.height }, 1, ACCENT);
                    gx_circle(str.x + str.width * sfrac, str.y + 3, 8, TXT);
                    Rectangle hit = { str.x - 4, str.y - 11, str.width + 8, 28 };
                    if (slider_drag(20, hit, mp, inview)) {
                        float v = SLO + clampf((mp.x - str.x) / str.width, 0, 1) * (SHI - SLO);
                        v = roundf(v * 20.0f) / 20.0f;
                        if (fabsf(v - 1.0f) < 0.03f) v = 1.0f;
                        player_set_speed(P, v);
                        consumed = true;
                    }
                    yy += 52;
                    const float pv[6] = { 0.5f, 0.75f, 1.0f, 1.25f, 1.5f, 2.0f };
                    const char *pn[6] = { "0.5x", "0.75x", "1x", "1.25x", "1.5x", "2x" };
                    float chW = (iw - 5 * 8) / 6.0f;
                    for (int k = 0; k < 6; k++) {
                        Rectangle chip = { px + k * (chW + 8), yy, chW, 30 };
                        bool selc = fabs(player_speed(P) - pv[k]) < 0.011;
                        bool hc = inview && CheckCollisionPointRec(mp, chip);
                        gx_rrect(chip, 7, TRK);
                        if (selc)     gx_rrect_box(chip, 7, alpha(ACCENT, 60), 1, alpha(ACCENT, 200));
                        else if (hc)  gx_rrect(chip, 7, alpha(WHITE, 16));
                        text_center(fSmall, pn[k], chip, 16, 0.2f, selc ? TXT : MUT);
                        if (hc && IsMouseButtonPressed(MOUSE_BUTTON_LEFT)) { player_set_speed(P, pv[k]); osd("Speed %.2fx", player_speed(P)); consumed = true; }
                    }
                    yy += 48;
                }

                // pitch-preserving speed (atempo time-stretch vs plain resample)
                {
                    Rectangle row = { px - 6, yy - 6, iw + 12, 46 };
                    bool hov = inview && CheckCollisionPointRec(mp, row);
                    if (hov) rr(row, 0.3f, alpha(WHITE, 10));
                    gx_text(fSmall, "Keep pitch (time-stretch)", (Vector2){ px, yy + 6 }, 20, 0.3f, TXT);
                    float tx = panelR.x + panelR.width - 76;
                    draw_toggle(tx, yy, CFG.pitch_correct);
                    if (hov && IsMouseButtonPressed(MOUSE_BUTTON_LEFT)) {
                        CFG.pitch_correct = !CFG.pitch_correct;
                        player_set_pitch_correct(P, CFG.pitch_correct);
                        osd(CFG.pitch_correct ? "Speed keeps pitch" : "Speed shifts pitch");
                        consumed = true;
                    }
                    yy += 50;
                }

                // ---- Performance (GPU acceleration) ----
                gx_line((Vector2){ px, yy }, (Vector2){ px + iw, yy }, 1, alpha(WHITE, 16)); yy += 14;
                gx_text(fSmall, "PERFORMANCE", (Vector2){ px, yy }, 15, 3.0f, alpha(ACCENT, 200)); yy += 26;
                {
                    const char *pl[2] = { "Hardware decoding", "GPU color conversion" };
                    bool pvv[2] = { CFG.hw_decode, CFG.gpu_convert };
                    for (int i = 0; i < 2; i++) {
                        Rectangle row = { px - 6, yy - 6, iw + 12, 46 };
                        bool hov = inview && CheckCollisionPointRec(mp, row);
                        if (hov) rr(row, 0.3f, alpha(WHITE, 10));
                        gx_text(fSmall, pl[i], (Vector2){ px, yy + 6 }, 20, 0.3f, TXT);
                        float tx = panelR.x + panelR.width - 76;
                        draw_toggle(tx, yy, pvv[i]);
                        if (hov && IsMouseButtonPressed(MOUSE_BUTTON_LEFT)) {
                            if (i == 0) { CFG.hw_decode = !CFG.hw_decode; player_set_hw_decode(P, CFG.hw_decode);
                                          reload_current(); osd("Hardware decoding %s", CFG.hw_decode ? "On" : "Off"); }
                            else        { CFG.gpu_convert = !CFG.gpu_convert; player_set_gpu_convert(P, CFG.gpu_convert);
                                          osd("GPU color conversion %s", CFG.gpu_convert ? "On" : "Off"); }
                            consumed = true;
                        }
                        yy += 50;
                    }
                    char stat[112];
                    if (open && player_has_video(P))
                        snprintf(stat, sizeof stat, "Active:  %s  ·  %s", player_decode_desc(P), player_convert_desc(P));
                    else snprintf(stat, sizeof stat, "Active:  (no video loaded)");
                    draw_fit(fSmall, stat, (Vector2){ px, yy }, 16, 0.2f, alpha(MUT, 200), iw); yy += 30;
                }

                // ---- Hisashi (menus in Hisashi's menubar via hoswl) ----
                gx_line((Vector2){ px, yy }, (Vector2){ px + iw, yy }, 1, alpha(WHITE, 16)); yy += 14;
                gx_text(fSmall, "HISASHI", (Vector2){ px, yy }, 15, 3.0f, alpha(ACCENT, 200)); yy += 26;
                {
                    Rectangle row = { px - 6, yy - 6, iw + 12, 46 };
                    bool hov = inview && CheckCollisionPointRec(mp, row);
                    if (hov) rr(row, 0.3f, alpha(WHITE, 10));
                    gx_text(fSmall, "Hisashi menubar", (Vector2){ px, yy + 6 }, 20, 0.3f, TXT);
                    float tx = panelR.x + panelR.width - 76;
                    bool on = CFG.hisashi_menubar;
                    draw_toggle(tx, yy, on);
                    if (hov && IsMouseButtonPressed(MOUSE_BUTTON_LEFT)) {
                        CFG.hisashi_menubar = !CFG.hisashi_menubar; menubar_set_enabled(CFG.hisashi_menubar);
                        osd("Hisashi menubar %s", CFG.hisashi_menubar ? "on" : "off");
                        consumed = true;
                    }
                    yy += 50;
                    const char *status = !CFG.hisashi_menubar ? "off" : menubar_connected() ? "connected" : "waiting for Hisashi";
                    char stat[96]; snprintf(stat, sizeof stat, "Menus in Hisashi's bar  \xc2\xb7  %s", status);
                    draw_fit(fSmall, stat, (Vector2){ px, yy }, 16, 0.2f, alpha(MUT, 200), iw); yy += 30;
                }

                // ---- Subtitles (font styling for plain-text subs) ----
                gx_line((Vector2){ px, yy }, (Vector2){ px + iw, yy }, 1, alpha(WHITE, 16)); yy += 14;
                gx_text(fSmall, "SUBTITLES", (Vector2){ px, yy }, 15, 3.0f, alpha(ACCENT, 200)); yy += 26;
                {
                    // delay — the control most often reached for, so it leads the
                    // section. Remembered per file, so a badly synced release stays
                    // fixed the next time it is opened.
                    char dv[24]; snprintf(dv, sizeof dv, "%s%d ms", g_sub_delay_ms > 0 ? "+" : "", g_sub_delay_ms);
                    int dstep = stepper_row("Delay", dv, "-", "+", panelR, px, yy, mp, inview);
                    if (dstep) { set_sub_delay(g_sub_delay_ms + dstep * 50); consumed = true; }
                    yy += 34;
                    gx_text(fSmall, "Keys  ,  and  .   ·   Shift for 500 ms   ·   /  resets", (Vector2){ px, yy }, 15, 0.2f, alpha(MUT, 170));
                    yy += 28;

                    // sidecar auto-load — movie.mkv picks up movie.srt / movie.en.srt
                    {
                        Rectangle row = { px - 6, yy - 6, iw + 12, 46 };
                        bool hov = inview && CheckCollisionPointRec(mp, row);
                        if (hov) rr(row, 0.3f, alpha(WHITE, 10));
                        gx_text(fSmall, "Auto-load subtitle file", (Vector2){ px, yy + 6 }, 20, 0.3f, TXT);
                        float tx = panelR.x + panelR.width - 76;
                        draw_toggle(tx, yy, CFG.sub_auto);
                        if (hov && IsMouseButtonPressed(MOUSE_BUTTON_LEFT)) {
                            CFG.sub_auto = !CFG.sub_auto;
                            osd("Auto-load subtitle file %s", CFG.sub_auto ? "on" : "off");
                            consumed = true;
                        }
                        yy += 50;
                    }

                    // preferred language for that pick: "Any" plus the common tags
                    {
                        int li = 0;   // 0 = no preference, otherwise SUB_LANGS index + 1
                        for (int k = 0; k < NSUBLANGS; k++)
                            if (ci_eq(SUB_LANGS[k].code, CFG.sub_auto_lang)) { li = k + 1; break; }
                        const char *lv = (li == 0) ? "Any language" : SUB_LANGS[li - 1].name;
                        int st2 = stepper_row("Preferred language", lv, "<", ">", panelR, px, yy, mp, inview);
                        if (st2) {
                            li = (li + st2 + NSUBLANGS + 1) % (NSUBLANGS + 1);
                            if (li == 0) CFG.sub_auto_lang[0] = 0;
                            else snprintf(CFG.sub_auto_lang, sizeof CFG.sub_auto_lang, "%s", SUB_LANGS[li - 1].code);
                            consumed = true;
                        }
                        yy += 44;
                    }

                    // font family stepper: < Name > — names must resolve through the
                    // platform's libass font provider (DirectWrite / CoreText)
#ifdef __APPLE__
                    static const char *FONTS[] = { "sans-serif", "Helvetica Neue", "Arial", "Verdana", "Tahoma",
                                                   "Avenir Next", "Georgia", "Times New Roman", "Menlo", "Comic Sans MS" };
#else
                    static const char *FONTS[] = { "sans-serif", "Segoe UI", "Arial", "Verdana", "Tahoma",
                                                   "Calibri", "Georgia", "Times New Roman", "Consolas", "Comic Sans MS" };
#endif
                    const int NF = (int)(sizeof(FONTS) / sizeof(FONTS[0]));
                    int ci = 0; for (int k = 0; k < NF; k++) if (!strcmp(FONTS[k], CFG.sub_font)) { ci = k; break; }
                    int fstep = stepper_row("Font", FONTS[ci], "<", ">", panelR, px, yy, mp, inview);
                    if (fstep) {
                        ci = (ci + fstep + NF) % NF;
                        snprintf(CFG.sub_font, sizeof CFG.sub_font, "%s", FONTS[ci]);
                        apply_sub_style(); consumed = true;
                    }
                    yy += 44;

                    // size scale slider
                    gx_text(fSmall, "Size", (Vector2){ px, yy }, 19, 0.3f, TXT);
                    char sv[12]; snprintf(sv, sizeof sv, "%.2fx", CFG.sub_font_scale);
                    Vector2 svm = gx_measure(fSmall, sv, 19, 0.3f);
                    gx_text(fSmall, sv, (Vector2){ panelR.x + panelR.width - 18 - svm.x, yy }, 19, 0.3f, ACCENT);
                    {
                        const float LO = 0.25f, HI = 2.5f;
                        Rectangle str = { px, yy + 30, iw, 6 };
                        float fr = clampf((CFG.sub_font_scale - LO) / (HI - LO), 0, 1);
                        rr(str, 1, TRK);
                        rr((Rectangle){ str.x, str.y, str.width * fr, str.height }, 1, ACCENT);
                        gx_circle(str.x + str.width * fr, str.y + 3, 8, TXT);
                        Rectangle hit = { str.x - 4, str.y - 11, str.width + 8, 28 };
                        if (slider_drag(21, hit, mp, inview)) {
                            float nv = LO + clampf((mp.x - str.x) / str.width, 0, 1) * (HI - LO);
                            nv = roundf(nv * 20.0f) / 20.0f; if (fabsf(nv - 1.0f) < 0.03f) nv = 1.0f;
                            CFG.sub_font_scale = nv; apply_sub_style(); consumed = true;
                        }
                    }
                    yy += 50;

                    // colour swatch rows: text fill + outline
                    static const unsigned PAL[7] = { 0xFFFFFF, 0xFFEB3B, 0x00E5FF, 0x76FF03, 0xFF5252, 0xFF9800, 0x000000 };
                    for (int rowk = 0; rowk < 2; rowk++) {
                        unsigned cur = rowk ? CFG.sub_outline_color : CFG.sub_color;
                        gx_text(fSmall, rowk ? "Outline color" : "Text color", (Vector2){ px, yy + 6 }, 20, 0.3f, TXT);
                        float sw = 24, gap = 8; int NP = 7;
                        float tx = panelR.x + panelR.width - 22 - NP * (sw + gap) + gap;
                        for (int k = 0; k < NP; k++) {
                            Rectangle cell = { tx + k * (sw + gap), yy, sw, sw };
                            bool hs = inview && CheckCollisionPointRec(mp, cell);
                            Color cc = { (unsigned char)(PAL[k] >> 16), (unsigned char)(PAL[k] >> 8), (unsigned char)PAL[k], 255 };
                            gx_rrect_box(cell, 6, cc, 1, alpha(WHITE, hs ? 150 : 46));
                            if (cur == PAL[k])   // the pick wears a ring outside the swatch, readable on any colour
                                gx_rrect_line((Rectangle){ cell.x - 3, cell.y - 3, sw + 6, sw + 6 }, 9, 2, ACCENT);
                            if (hs && IsMouseButtonPressed(MOUSE_BUTTON_LEFT)) {
                                if (rowk) CFG.sub_outline_color = PAL[k]; else CFG.sub_color = PAL[k];
                                apply_sub_style(); consumed = true;
                            }
                        }
                        yy += 40;
                    }

                    // outline width + shadow depth sliders (0–4 px)
                    for (int slk = 0; slk < 2; slk++) {
                        float *pval = slk ? &CFG.sub_shadow : &CFG.sub_outline;
                        gx_text(fSmall, slk ? "Shadow" : "Outline", (Vector2){ px, yy }, 19, 0.3f, TXT);
                        char vv[12]; snprintf(vv, sizeof vv, "%.1f px", *pval);
                        Vector2 vm = gx_measure(fSmall, vv, 19, 0.3f);
                        gx_text(fSmall, vv, (Vector2){ panelR.x + panelR.width - 18 - vm.x, yy }, 19, 0.3f, ACCENT);
                        const float LO = 0.0f, HI = 4.0f;
                        Rectangle str = { px, yy + 30, iw, 6 };
                        float fr = clampf((*pval - LO) / (HI - LO), 0, 1);
                        rr(str, 1, TRK);
                        rr((Rectangle){ str.x, str.y, str.width * fr, str.height }, 1, ACCENT);
                        gx_circle(str.x + str.width * fr, str.y + 3, 8, TXT);
                        Rectangle hit = { str.x - 4, str.y - 11, str.width + 8, 28 };
                        if (slider_drag(22 + slk, hit, mp, inview)) {
                            float nv = LO + clampf((mp.x - str.x) / str.width, 0, 1) * (HI - LO);
                            *pval = roundf(nv * 10.0f) / 10.0f; apply_sub_style(); consumed = true;
                        }
                        yy += 50;
                    }
                }

                // about
                gx_line((Vector2){ px, yy }, (Vector2){ px + iw, yy }, 1, alpha(WHITE, 16));
                yy += 14;
                gx_text(fSmall, "ABOUT", (Vector2){ px, yy }, 15, 3.0f, alpha(ACCENT, 200));
                yy += 26;
                gx_text(fUI, "tivi", (Vector2){ px, yy }, 24, 1.5f, ACCENT);
                gx_text(fSmall, "v" TIVI_VERSION, (Vector2){ px + 54, yy + 5 }, 17, 0.3f, TXT);
                yy += 32;
                gx_text(fSmall, "A resizable, FFmpeg-powered video player.", (Vector2){ px, yy }, 17, 0.2f, MUT); yy += 24;
                gx_text(fSmall, "FFmpeg · libass · raylib  —  public domain", (Vector2){ px, yy }, 17, 0.2f, MUT); yy += 30;
                gx_text(fSmall, "Space play · J/L seek · F fullscreen · S snapshot", (Vector2){ px, yy }, 15, 0.2f, alpha(MUT, 170)); yy += 22;
                gx_text(fSmall, "C subtitles · X audio · Q playlist · [ ] \\ speed", (Vector2){ px, yy }, 15, 0.2f, alpha(MUT, 170)); yy += 22;
                gx_text(fSmall, ", . subtitle delay · / reset delay · R repeat", (Vector2){ px, yy }, 15, 0.2f, alpha(MUT, 170)); yy += 24;

                gx_scissor_end();
                set_content_h = (yy + g_set_scroll) - viewTop;
                scroll_chrome(viewR, panelR, g_set_scroll, set_content_h);
            }
        }

        // ---- right-click context menu (topmost) ----
        if (g_menu_open && menuN > 0) {
            gx_shadow(menuR, 10, 18, 0, 6, alpha(BLACK, 130));
            gx_rrect_box(menuR, 10, alpha(BG0, 252), 1, alpha(WHITE, 28));
            for (int i = 0; i < menuN; i++) {
                Rectangle row = { menuR.x + 5, menuR.y + menuPad + i * menuRowH, menuR.width - 10, menuRowH };
                bool hov = CheckCollisionPointRec(mp, row);
                if (hov) gx_rrect(row, 7, alpha(ACCENT, 46));
                gx_text(fSmall, menuLbl[i], (Vector2){ menuR.x + 20, row.y + (menuRowH - 19) / 2 - 1 }, 19, 0.3f, hov ? TXT : alpha(TXT, 225));
                if (menuDot[i]) gx_circle(menuR.x + menuR.width - 18, row.y + menuRowH / 2, 3.5f, ACCENT);
            }
        }

        // ---- top-right notification (file added, etc.) ----
        float noteLeft = W, noteBottom = 0;
        if (now < g_note_until) {
            float k = clampf((float)((g_note_until - now) / 0.5), 0, 1);
            float right = (g_panel != PANEL_NONE && panelR.x > 260) ? panelR.x : W;
            float room = right - 32 - 40;                      // a long file name shortens to fit
            float tw = fminf(gx_measure(fSmall, g_note, 19, 0.2f).x, room);
            Rectangle box = { PXSNAP(right - tw - 40 - 16), TBH + 16, tw + 40, 48 };
            gx_shadow(box, 12, 14, 0, 4, afade(BLACK, 0.35f * k));
            gx_rrect_box(box, 12, afade(BG0, 0.96f * k), 1, afade(ACCENT, 0.45f * k));
            gx_rrect((Rectangle){ box.x + 9, box.y + 12, 4, box.height - 24 }, 2, afade(ACCENT, k));   // accent tick
            draw_fit(fSmall, g_note, (Vector2){ box.x + 22, box.y + 13 }, 19, 0.2f, afade(TXT, k), room);
            noteLeft = box.x; noteBottom = box.y + box.height;
        }

        // ---- OSD toast ----
        // Top-centre: the bottom of the picture belongs to the subtitles. It drops
        // below the notification when the two would overlap.
        if (now < g_osd_until) {
            float k = clampf((float)((g_osd_until - now) / 0.4), 0, 1);
            float room = W - 64;                               // a long message shortens, never overflows
            float tw = fminf(gx_measure(fUI, g_osd, 24, 0.3f).x, room);
            Rectangle box = { PXSNAP((W - tw) / 2 - 20), TBH + 16, tw + 40, 46 };
            if (box.x + box.width + 10 > noteLeft) box.y = noteBottom + 10;
            gx_rrect(box, 12, afade(BG1, 0.78f * k));
            draw_fit(fUI, g_osd, (Vector2){ box.x + 20, box.y + 9 }, 24, 0.3f, afade(TXT, k), room);
        }

        rlPopMatrix();
        if (g_shot) {
            EndTextureMode();
            if (frame == shot_frame) {
                Image si = LoadImageFromTexture(shot_rt.texture);
                ImageFlipVertical(&si);
                ImageFormat(&si, PIXELFORMAT_UNCOMPRESSED_R8G8B8);   // the target's alpha is blend residue, not coverage
                ExportImage(si, getenv("TIVI_SHOT_OUT") ? getenv("TIVI_SHOT_OUT") : "tivi_shot.png");
                UnloadImage(si);
            }
            BeginDrawing(); ClearBackground(BLACK); EndDrawing();   // keeps the frame clock and event pump going
        } else EndDrawing();

        // ---- autosave settings ----
        // Persist on change (checked every 2 s), not only at exit — a kill, crash or
        // power cut used to lose the whole session's settings (e.g. subtitle size).
        // Window geometry stays exit-only; mid-session moves shouldn't thrash the file.
        {
            static double last_check = 0; static ViConfig snap; static bool snap_ok = false;
            if (!g_shot && now - last_check > 2.0) {
                last_check = now;
                ViConfig cur = CFG;
                cur.volume = g_volume; cur.always_on_top = g_aot; cur.subtitles_enabled = g_subs_on;
                cur.letterbox_black = g_letterbox_black; cur.click_pause = g_click_pause; cur.theme = (g_theme == NTHEMES) ? -1 : g_theme;
                if (!snap_ok || memcmp(&cur, &snap, sizeof cur) != 0) { viconfig_save(&cur); snap = cur; snap_ok = true; }
            }
        }

        // ---- per-file playback memory ----
        // Same reasoning as the settings autosave: note the position as we go, so
        // a kill or a power cut still leaves the episode resumable. The store is
        // only written when something actually moved.
        {
            static double last_watch = 0;
            if (!g_shot && now - last_watch > 5.0) { last_watch = now; remember_current(); watch_save(); }
        }

        frame++;
        if (shot_frame > 0) g_last_activity = GetTime();   // keep controls visible for the shot
        if (shot_frame > 0 && frame == shot_frame + 3) break;
        // dev hook: scripted relative seeks (+5, +5, -5) to test seek precision headlessly
        {
            static int seektest = -1; if (seektest < 0) seektest = getenv("TIVI_SEEKTEST") ? 1 : 0;
            if (seektest && open && (frame == 240 || frame == 480)) player_seek_relative(P, 5);
            if (seektest && open && frame == 720)                   player_seek_relative(P, -5);
            // dev hook: TIVI_SPEEDTEST=<x> sets playback speed at frame 120 (headless A/V pace check)
            static double sptest = -2; if (sptest < -1) { const char *e = getenv("TIVI_SPEEDTEST"); sptest = e ? atof(e) : 0; }
            if (sptest > 0 && open && frame == 120) player_set_speed(P, sptest);
        }

        // ---- perf probe (TIVI_PERF=1): UI fps + video update rate, every ~2 s ----
        {
            static int perf = -1; if (perf < 0) perf = getenv("TIVI_PERF") ? 1 : 0;
            if (perf) {
                static double w0 = 0, worst = 0, lastpos = 0, maxstep = 0; static int n = 0, stalls = 0, lurches = 0;
                double t = GetTime(), ft = t - now;
                if (w0 == 0) w0 = t;
                if (ft > worst) worst = ft;
                double pos = open ? player_position(P) : 0;
                double dstep = pos - lastpos; lastpos = pos;
                if (playing && dstep >= 0) {
                    if (dstep < 0.0005) stalls++;
                    else if (dstep > 0.030) lurches++;
                    if (dstep > maxstep) maxstep = dstep;
                }
                n++;
                if (t - w0 >= 2.0) {
                    unsigned acb, amax; audio_out_perf(&acb, &amax);
                    printf("[perf] ui: %.1f fps (worst %.0f ms)  video: %.1f fps  clock: %d stalls %d lurches (max %.0f ms)  audio-cb: %u/win max %u fr  win %dx%d\n",
                           n / (t - w0), worst * 1000.0, g_perf_vidupd / (t - w0),
                           stalls, lurches, maxstep * 1000.0, acb, amax, GetScreenWidth(), GetScreenHeight());
                    fflush(stdout);
                    w0 = t; n = 0; worst = 0; g_perf_vidupd = 0; stalls = lurches = 0; maxstep = 0;
                }
            }
        }
    }
    if (shot_rt.id) UnloadRenderTexture(shot_rt);

    // ---- persist + cleanup ----
    CFG.volume = g_volume; CFG.always_on_top = g_aot; CFG.subtitles_enabled = g_subs_on; CFG.letterbox_black = g_letterbox_black;
    CFG.click_pause = g_click_pause; CFG.theme = (g_theme == NTHEMES) ? -1 : g_theme;
    if (g_fullscreen) { CFG.win_x = g_fs_x; CFG.win_y = g_fs_y; CFG.win_w = g_fs_w; CFG.win_h = g_fs_h; CFG.has_win = true; }   // pre-fullscreen geometry, not the monitor cover
    else if (!g_maximized && !os_is_zoomed(GetWindowHandle())) { Vector2 wp = GetWindowPosition(); CFG.win_x = (int)wp.x; CFG.win_y = (int)wp.y; CFG.win_w = GetScreenWidth(); CFG.win_h = GetScreenHeight(); CFG.has_win = true; }
    if (!g_shot) { remember_current(); viconfig_save(&CFG); watch_save(); }   // last position before the player goes away
    mediakeys_shutdown();   // drop the OS media session before the window goes
    menubar_shutdown();   // "bye" to Hisashi before the (slow) FFmpeg teardown

    // TIVI_PERF: shutdown stage markers — the exit path has been seen hanging
    // (zombie process, decode threads spinning); this pinpoints the stage.
    int pf = getenv("TIVI_PERF") != NULL;
#define XSTAGE(name) do { if (pf) { printf("[perf] exit: " name "\n"); fflush(stdout); } } while (0)
    XSTAGE("player_destroy");   player_destroy(P);
    XSTAGE("subs_destroy");     subs_destroy(SUB);
    XSTAGE("textures");         destroy_textures();
    XSTAGE("yuvtex");           yuvtex_destroy(&g_yuv);
    XSTAGE("shader");           UnloadShader(adjShader); gx_shutdown();
    XSTAGE("audio_shutdown");   audio_out_shutdown();
    XSTAGE("close_audio");      CloseAudioDevice();
    XSTAGE("close_window");     CloseWindow();
    XSTAGE("playlist");         playlist_free(&PL);
    XSTAGE("watch");            watch_free();
    XSTAGE("done");
#undef XSTAGE
    return 0;
}
