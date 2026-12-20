/*
 * ui_runtime.cpp — AIML ui namespace runtime (44.3)
 *
 * Immediate-Mode UI: Grid-Layout + 2D Batch-Renderer + stb_truetype Font-Rendering.
 * Renders directly via OpenGL 3.3 Core Profile.
 *
 * Dependencies (all already in exodus.json / libstb-dev):
 *   stb_truetype  — font atlas baking
 *   GL / GLEW     — rendering
 *   input_runtime — mouse/key polling
 *   engine_runtime — window size + DPI
 */

#ifdef __EMSCRIPTEN__
#  include <GLES3/gl3.h>
#  include <GLES2/gl2ext.h>
#else
#  include <GL/glew.h>
#  include <GL/gl.h>
#endif

#define STB_TRUETYPE_IMPLEMENTATION
#include <array>
#include "float_types.h"
#include "rt_libc.h"  // C library access goes through aiml::rt
#include <stb/stb_truetype.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>

#include <string>
#include <vector>
#include <unordered_map>
#include "../../logger.h"
#include <algorithm>

#include "ui_runtime.h"
#include "input_runtime.h"
#include "engine_runtime.h"
#include "checked_alloc.h"

/* ── AimlUIStyle C struct ─────────────────────────────────────────────────────
 * LLVM struct {i32×5, f32×6, f32(padding_x), i8*, f32×3, f32(_pad2)} — 17 fields, 72 bytes.
 * Field order matches GEP indices in builtin_registry.cpp.
 * ─────────────────────────────────────────────────────────────────────────── */
struct AimlUIStyle {
    int32_t color;          /* 0  — foreground (text/icons)   RGBA i32 */
    int32_t bg_color;       /* 1  — background                        */
    int32_t hover_color;    /* 2  — hover background                  */
    int32_t active_color;   /* 3  — active/click background           */
    int32_t border_color;   /* 4  — border                            */
    float32_t   font_size;      /* 5  — logical pixels                    */
    float32_t   border_width;   /* 6  — logical pixels                    */
    float32_t   corner_radius;  /* 7  — logical pixels                    */
    float32_t   padding_h;      /* 8  — horizontal padding (logical px)   */
    float32_t   padding_v;      /* 9  — vertical padding   (logical px)   */
    float32_t   opacity;        /* 10 — 0.0=invisible, 1.0=opaque         */
    float32_t   padding_x;      /* 11 — was _pad; horiz outside margin as fraction of cell width */
    void*   font;           /* 12 — AimlUIFont* (i8*)                 */
    float32_t   padding_y;      /* 13 — vert outside margin as fraction of cell height */
    float32_t   size_w;         /* 14 — absolute widget width in logical px; -1.0 = fill */
    float32_t   size_h;         /* 15 — absolute widget height in logical px; -1.0 = auto */
    float32_t   _pad2;          /* 16 — alignment reserve                 */
};
#if INTPTR_MAX == INT64_MAX
static_assert(sizeof(AimlUIStyle) == 72, "AimlUIStyle must be 72 bytes (x86_64)");
#else
static_assert(sizeof(AimlUIStyle) == 68, "AimlUIStyle must be 68 bytes (wasm32: ptr = 4)");
#endif
static_assert(offsetof(AimlUIStyle, font) == 48, "font must be at offset 48");

/* ── Internal structs ────────────────────────────────────────────────────── */

namespace {
struct AimlUIFont {
    stbtt_fontinfo info;
    unsigned char* ttf_data;   /* malloc'd copy */
    int32_t     ttf_size;          /* byte length of ttf_data */
    GLuint  atlas_tex;
    std::array<stbtt_bakedchar, 224> cdata; /* codepoints 32..255 (ASCII + Latin-1 Supplement) */
    float32_t   line_height;
    float32_t   ascent_px;  /* pixels from top-of-line-box to baseline */
    float32_t   scale;
    int32_t atlas_w;
    int32_t atlas_h;
    float32_t   baked_size_px;     /* size passed to stbtt_BakeFontBitmap */
};

struct UiVertex {
    float32_t x;
    float32_t y;        /* screen position */
    float32_t u;
    float32_t v;        /* UV 0..1 (or atlas coords for text) */
    float32_t qw;
    float32_t qh;      /* quad size in px — 0 = skip SDF (text mode) */
    float32_t    radius;      /* corner radius in px */
    float32_t    border_w;    /* border width in px */
    uint32_t rgba;        /* fill  color (ABGR byte order for GL) */
    uint32_t border_rgba; /* border color */
};

struct UiDrawCmd {
    GLuint tex;
    int32_t    offset;
    int32_t    count;
    int32_t    image_mode; /* 1 = full RGBA sample (images), 0 = .r only (font/solid) */
    std::array<int32_t, 4> scissor; /* x, y, w, h in physical pixels (y=0 at BOTTOM for GL); all 0 = disabled */
};

/* Raw buffer layout: {i32 size, i32 capacity, i32 read_idx, i32 write_idx, u8* data} */
struct AimlGLRawBuf {
    int32_t  size;
    int32_t  capacity;
    int32_t  read_idx;
    int32_t  write_idx;
    uint8_t* data;
};

/* AimlGLTexture layout (from gl_runtime.cpp) */
struct AimlGLTexture {
    GLuint id;
    int32_t width;
    int32_t height;
    int32_t    channels;
};

/* ── Widget style presets ─────────────────────────────────────────────────── *
 * Each carries a full AimlUIStyle snapshot + widget-specific texture slots.
 * Created via ui.XXX_style_new() — captures current style stack top.
 * Pass as last arg to widget functions; null = use global style unchanged.
 * ─────────────────────────────────────────────────────────────────────────── */
struct AimlUISliderStyle {
    AimlUIStyle base;
    GLuint thumb_tex; int32_t thumb_w; int32_t thumb_h;
    GLuint track_tex; int32_t track_w; int32_t track_h;
};
struct AimlUIButtonStyle {
    AimlUIStyle base;
    GLuint bg_tex;     int32_t bg_w; int32_t bg_h;
    GLuint hover_tex;  int32_t hover_w; int32_t hover_h;
    GLuint active_tex; int32_t active_w; int32_t active_h;
};
struct AimlUILabelStyle {
    AimlUIStyle base;  /* font is in base.font; all appearance via base */
};
struct AimlUIProgressStyle {
    AimlUIStyle base;
    GLuint fill_tex; int32_t fill_w; int32_t fill_h;
    GLuint bg_tex;   int32_t bg_w; int32_t bg_h;
};
struct AimlUIPanelStyle {
    AimlUIStyle base;
    GLuint bg_tex; int32_t bg_w; int32_t bg_h;
};

struct UiGridState {
    float32_t x;
    float32_t y;
    float32_t w;
    float32_t h;
    std::array<float32_t, 64> col_offsets;
    std::array<float32_t, 64> row_offsets;
    std::array<float32_t, 64> col_sizes;
    std::array<float32_t, 64> row_sizes;
    int32_t   num_cols;
    int32_t   num_rows;
    float32_t gap_h;
    float32_t gap_v;
};

struct ScrollState {
    float32_t offset_x  = 0;
    float32_t offset_y  = 0;   /* current scroll position (pixels) */
    float32_t content_w = 0;
    float32_t content_h = 0;   /* measured content size from previous frame */
    bool axis_x    = false;
    bool axis_y = false;
};

struct UiCellState {
    float32_t x;
    float32_t y;
    float32_t w;
    float32_t h;
    float32_t cursor_y;
    float32_t prev_item_h;
    bool  same_line;
    std::array<char, 16> align_h;
    std::array<char, 16> align_v;
    /* Scroll support */
    uint32_t scroll_id   = 0;    /* non-zero if scrollable */
    bool     scroll_x    = false;
    bool     scroll_y    = false;
    float32_t    orig_y      = 0;    /* unscrolled cell y (for scissor rect) */
    float32_t    orig_x      = 0;
    float32_t    orig_w      = 0;    /* unscrolled cell w (before scrollbar) */
    float32_t    orig_h      = 0;
};

struct WidgetState {
    bool hovered;
    bool active;
    bool focused;
};

struct AimlUIState {
    /* Renderer */
    GLuint vao;
    GLuint vbo;
    GLuint prog;
    GLuint white_tex;
    GLint u_proj;
    GLint u_tex;
    GLint u_image_mode;

    /* Window */
    int32_t win_w;
    int32_t win_h;
    float32_t dpi;

    /* Draw list */
    std::vector<UiVertex>  verts;
    std::vector<UiDrawCmd> cmds;

    /* Layout stack */
    std::vector<UiGridState> grid_stack;
    std::vector<UiCellState> cell_stack;

    /* Style stack */
    std::vector<AimlUIStyle> style_stack;
    AimlUIFont* default_font;

    /* Pending gap for next begin_grid */
    float32_t next_gap_h;
    float32_t next_gap_v;

    /* Pending alignment for next begin_cell */
    std::array<char, 16> next_align_h;
    std::array<char, 16> next_align_v;

    /* Widget state */
    std::unordered_map<uint32_t, WidgetState> widget_states;
    uint32_t hot;
    uint32_t active_w;
    uint32_t focused;

    /* Input snapshot */
    float32_t mouse_x;
    float32_t mouse_y;
    bool  mouse_pressed;
    bool  mouse_released;
    bool  mouse_down;

    /* Text input buffers */
    std::unordered_map<uint32_t, std::string> text_bufs;

    /* Scroll state — persistent across frames, keyed by cell hash */
    std::unordered_map<uint32_t, ScrollState> scroll_states;
    /* Pending scroll axis for next begin_cell ("", "x", "y", "xy") */
    std::array<char, 4> pending_scroll = {0};

    /* Deferred spinbox popup — drawn last in ui_end() so it overlays all widgets */
    struct PendingPopup {
        bool   active  = false;
        float32_t bx;
        float32_t by;
        float32_t bw;
        float32_t row_h;
        int32_t n_opts;
        int32_t current;
        std::vector<std::string> opts;
        AimlUIStyle style;
        AimlUIFont* font;
        float32_t  scroll_offset = 0;   /* popup scroll offset (pixels) */
        int32_t    max_visible   = 12;  /* max visible rows before scrolling */
    } pending_popup;

    /* Input shield of an open spinbox popup: the rect it covered in the PREVIOUS
     * frame. Widgets under it are not hot and the wheel over it is not theirs —
     * an overlay that only draws on top would otherwise let clicks fall through. */
    bool  shield_on = false;      /* shield valid this frame */
    bool  shield_next = false;    /* a popup drew this frame → shield the next one */
    uint32_t shield_owner = 0;    /* the spinbox the shield belongs to */
    float32_t shield_x = 0;
    float32_t shield_y = 0;
    float32_t shield_w = 0;
    float32_t shield_h = 0;

    bool initialized;

    /* Notebook / tab widget state — persistent across frames */
    struct NotebookState {
        int32_t                      active_tab = 0;
        int32_t                      tab_count  = 0;   /* tabs registered THIS frame */
        std::vector<std::string> labels;            /* labels from PREVIOUS frame */
        std::vector<std::string> cur_labels;        /* labels being collected this frame */
        bool                     remove_clicked = false; /* "−" button clicked this frame */
    };
    std::unordered_map<uint32_t, NotebookState> notebook_states;
    uint32_t cur_notebook_id = 0;  /* ID of currently open notebook (0 = none) */
};

static AimlUIState* g_ui = nullptr;

static constexpr float32_t SCROLLBAR_W = 10.0F;  /* scrollbar width in logical px */

/* ── Helpers ─────────────────────────────────────────────────────────────── */

static uint32_t fnv1a(const char* s) {
    uint32_t h = 0x811c9dc5U;
    while (*s != 0) { h ^= static_cast<uint8_t>(*s); ++s; h *= 0x01000193U; }
    return h;
}

static uint32_t rgba_to_gl(int32_t rgba) {
    /* Input: 0xRRGGBBAA, output: same (little-endian RGBA bytes) */
    const uint32_t bits = static_cast<uint32_t>(rgba);
    const uint8_t r = static_cast<uint8_t>((bits >> 24) & 0xFFU);
    const uint8_t g = static_cast<uint8_t>((bits >> 16) & 0xFFU);
    const uint8_t b = static_cast<uint8_t>((bits >>  8) & 0xFFU);
    const uint8_t a = static_cast<uint8_t>(bits & 0xFFU);
    return (static_cast<uint32_t>(a) << 24) | (static_cast<uint32_t>(b) << 16) | (static_cast<uint32_t>(g) << 8) | r;
}
}  // namespace

static AimlUIStyle default_style() {
    AimlUIStyle s{};
    s.color        = static_cast<int32_t>(0xEEEEEEFFU);   /* light gray text */
    s.bg_color     = static_cast<int32_t>(0x2A2A3EFF);   /* dark blue-gray background */
    s.hover_color  = static_cast<int32_t>(0x3D3D6AFF);   /* brighter on hover */
    s.active_color = static_cast<int32_t>(0x5566CCFF);   /* blue on click */
    s.border_color = static_cast<int32_t>(0x6666AAFF);   /* visible border */
    s.font_size    = 16.0F;
    s.border_width = 1.0F;
    s.corner_radius= 3.0F;
    s.padding_h    = 8.0F;
    s.padding_v    = 4.0F;
    s.opacity      = 1.0F;
    s.padding_x    = 0.0F;
    s.font         = nullptr;
    s.padding_y    = 0.0F;
    s.size_w       = -1.0F;
    s.size_h       = -1.0F;
    s._pad2        = 0.0F;
    return s;
}

static AimlUIStyle& cur_style() {
    return g_ui->style_stack.back();
}

/* ── Batch renderer ──────────────────────────────────────────────────────── */

namespace {
static void ensure_cmd(GLuint tex, int32_t image_mode) {
    if (g_ui->cmds.empty()
        || g_ui->cmds.back().tex != tex
        || g_ui->cmds.back().image_mode != image_mode) {
        UiDrawCmd c;
        c.tex        = tex;
        c.offset     = static_cast<int>(g_ui->verts.size());
        c.count      = 0;
        c.image_mode = image_mode;
        c.scissor[0] = 0; c.scissor[1] = 0; c.scissor[2] = 0; c.scissor[3] = 0;
        g_ui->cmds.push_back(c);
    }
}

/* use_sdf=false  → qw=0,qh=0  (text glyphs: no SDF clipping)
 * use_sdf=true   → qw=w,qh=h  (widgets: SDF rounded-rect) */
static void push_quad(float32_t x, float32_t y, float32_t w, float32_t h,
                      float32_t u0, float32_t v0, float32_t u1, float32_t v1,
                      uint32_t rgba, GLuint tex, int32_t image_mode = 0,
                      float32_t radius = 0.0F, float32_t border_w = 0.0F,
                      uint32_t border_rgba = 0, bool use_sdf = true)
{
    ensure_cmd(tex, image_mode);
    const float32_t qw = use_sdf ? w : 0.0F;
    const float32_t qh = use_sdf ? h : 0.0F;
    UiVertex tl = {x,   y,   u0, v0, qw, qh, radius, border_w, rgba, border_rgba};
    UiVertex tr = {x+w, y,   u1, v0, qw, qh, radius, border_w, rgba, border_rgba};
    UiVertex bl = {x,   y+h, u0, v1, qw, qh, radius, border_w, rgba, border_rgba};
    UiVertex br = {x+w, y+h, u1, v1, qw, qh, radius, border_w, rgba, border_rgba};
    g_ui->verts.push_back(tl); g_ui->verts.push_back(tr); g_ui->verts.push_back(bl);
    g_ui->verts.push_back(tr); g_ui->verts.push_back(br); g_ui->verts.push_back(bl);
    g_ui->cmds.back().count += 6;
}

/* Free-form quad from four explicit corners (p0=tl, p1=tr, p2=bl, p3=br).
 * push_quad builds its corners from x/y/w/h and so can only be axis-aligned;
 * a line segment at an angle needs the corners given. Never SDF: the rounding
 * fields describe a rect, which this is not. */
static void push_quad_pts(float32_t x0, float32_t y0, float32_t x1, float32_t y1,
                          float32_t x2, float32_t y2, float32_t x3, float32_t y3,
                          uint32_t rgba, GLuint tex, int32_t image_mode)
{
    ensure_cmd(tex, image_mode);
    UiVertex tl = {x0, y0, 0, 0, 0, 0, 0, 0, rgba, 0};
    UiVertex tr = {x1, y1, 1, 0, 0, 0, 0, 0, rgba, 0};
    UiVertex bl = {x2, y2, 0, 1, 0, 0, 0, 0, rgba, 0};
    UiVertex br = {x3, y3, 1, 1, 0, 0, 0, 0, rgba, 0};
    g_ui->verts.push_back(tl); g_ui->verts.push_back(tr); g_ui->verts.push_back(bl);
    g_ui->verts.push_back(tr); g_ui->verts.push_back(br); g_ui->verts.push_back(bl);
    g_ui->cmds.back().count += 6;
}

/* Decode one UTF-8 codepoint of up to 3 bytes (0 for anything longer or broken).
 * Both callers loop over the SAME atlas layout (32..255 baked); of the code
 * points beyond it only the bullet is drawn (push_bullet). */
static uint32_t ui_decode_utf8_char(const char*& p) {
    const unsigned char b0 = static_cast<unsigned char>(*p++);
    if (b0 < 0x80) { return b0; }
    if ((b0 & 0xE0) == 0xC0) {
        const unsigned char b1 = static_cast<unsigned char>(*p);
        if ((b1 & 0xC0) != 0x80) { return 0; }
        ++p;
        return (static_cast<uint32_t>((b0 & 0x1F)) << 6) | (b1 & 0x3F);
    }
    if ((b0 & 0xF0) == 0xE0) {
        uint32_t cp = static_cast<uint32_t>(b0 & 0x0F);
        for (int32_t i = 0; i < 2; ++i) {
            if (*p == 0) { return 0; }
            cp = (cp << 6) | (static_cast<unsigned char>(*p) & 0x3FU);
            ++p;
        }
        return cp;
    }
    else if ((b0 & 0xF8) == 0xF0) { if (*p != 0) { ++p; } if (*p != 0) { ++p; } if (*p != 0) { ++p; } } else {
        // No other case.
    }
    return 0;
}

/* The bullet of ui.password_input (U+2022) lies outside the baked range, so it
 * is drawn as a filled circle instead of a glyph (F44-3-20). */
static const uint32_t UI_BULLET = 0x2022U;

static float32_t bullet_advance(const AimlUIFont* font) { return font->baked_size_px * 0.5F; }

static void push_bullet(const AimlUIFont* font, float32_t x, float32_t baseline, uint32_t rgba) {
    const float32_t d = font->baked_size_px * 0.36F;
    const float32_t left = x + (bullet_advance(font) - d) * 0.5F;
    const float32_t top = baseline - font->baked_size_px * 0.28F - d * 0.5F;
    push_quad(left, top, d, d, 0, 0, 1, 1, rgba, g_ui->white_tex, 1, d * 0.5F);
}

static void push_text(AimlUIFont* font, const char* text,
                      float32_t cx, float32_t cy, float32_t max_w, uint32_t rgba)
{
    if (font == nullptr || text == nullptr) { return; }
    float32_t x = cx;
    const float32_t y = cy + font->ascent_px;  /* cy = top of line box; shift to baseline */
    const float32_t limit = cx + max_w;
    while (*text != 0) {
        const uint32_t cp = ui_decode_utf8_char(text);
        if (cp >= 32 && cp < 256) {             // other code points have no glyph
            stbtt_bakedchar* const bc = &font->cdata[cp - 32];
            const float32_t x0 = x + bc->xoff;
            const float32_t y0 = y + bc->yoff;
            const float32_t x1 = x0 + (bc->x1 - bc->x0);
            const float32_t y1 = y0 + (bc->y1 - bc->y0);
            if (x1 > limit) { break; } /* soft clip */
            const float32_t u0 = static_cast<float>(bc->x0) / static_cast<float>(font->atlas_w);
            const float32_t v0 = static_cast<float>(bc->y0) / static_cast<float>(font->atlas_h);
            const float32_t u1 = static_cast<float>(bc->x1) / static_cast<float>(font->atlas_w);
            const float32_t v1 = static_cast<float>(bc->y1) / static_cast<float>(font->atlas_h);
            push_quad(x0, y0, x1-x0, y1-y0, u0, v0, u1, v1, rgba, font->atlas_tex,
                      0, 0.0F, 0.0F, 0, false);  /* use_sdf=false: no SDF for text glyphs */
            x += bc->xadvance;
        } else if (cp == UI_BULLET) {
            if (x + bullet_advance(font) > limit) { break; }
            push_bullet(font, x, y, rgba);
            x += bullet_advance(font);
        } else {
            // No glyph baked: skipped.
        }
    }
}

static float32_t text_width(const AimlUIFont* font, const char* text) {
    float32_t ret_val = 0;
    if (font != nullptr && text != nullptr) {
        float32_t w = 0;
        while (*text != 0) {
            const uint32_t cp = ui_decode_utf8_char(text);
            if (cp >= 32 && cp < 256) { w += font->cdata[cp - 32].xadvance; }
            else if (cp == UI_BULLET) { w += bullet_advance(font); }
            else {
                // No glyph baked: skipped.
            }
        }
        ret_val = w;
    }
    return ret_val;
}

/* ── Widget placement within current cell ────────────────────────────────── */

static UiCellState& cur_cell() {
    return g_ui->cell_stack.back();
}

static float32_t cur_dpi() { return g_ui->dpi > 0.1F ? g_ui->dpi : 1.0F; }

/* logical pixels → physical pixels */
static float32_t lp(float32_t x) { return x * cur_dpi(); }

/* Get item start position within cell, advance cursor */
static void cell_advance(float32_t item_w, float32_t item_h, float32_t* out_x, float32_t* out_y) {
    UiCellState& cell = cur_cell();
    float32_t x{};
    float32_t y{};
    if (cell.same_line) {
        /* Place to the right of previous item */
        x = cell.x + cell.cursor_y;  /* cursor_y used as x when same_line */
        y = cell.y + cell.prev_item_h;
        cell.same_line = false;
    } else {
        /* Alignment */
        if (aiml::rt::str_compare(cell.align_h.data(), "center") == 0)      { x = cell.x + (cell.w - item_w) * 0.5F; }
        else if (aiml::rt::str_compare(cell.align_h.data(), "right") == 0)  { x = cell.x + cell.w - item_w; }
        else                                           { x = cell.x; }
        if (aiml::rt::str_compare(cell.align_v.data(), "middle") == 0)      { y = cell.y + (cell.h - item_h) * 0.5F; }
        else if (aiml::rt::str_compare(cell.align_v.data(), "bottom") == 0) { y = cell.y + cell.h - item_h; }
        else                                           { y = cell.y + cell.cursor_y; }
        cell.cursor_y += item_h + lp(2.0F);
    }
    cell.prev_item_h = item_h;
    if (out_x != nullptr) { *out_x = x; }
    if (out_y != nullptr) { *out_y = y; }
}

/* ── Scissor helper ──────────────────────────────────────────────────────── */

/* Push a new draw cmd that inherits tex/image_mode from the previous one but
 * sets a new scissor rect.  scissor[2]==0 means "disable scissor". */
using UiScissor = std::array<int32_t, 4>;   /* x, y, w, h like UiDrawCmd::scissor */

static void push_scissor_cmd(const UiScissor& scissor) {
    if (!g_ui->cmds.empty()) {
        UiDrawCmd c = g_ui->cmds.back();
        c.offset = static_cast<int>(g_ui->verts.size());
        c.count  = 0;
        c.scissor = scissor;
        g_ui->cmds.push_back(c);
    }
}

/* ── Widget layout helper ────────────────────────────────────────────────── */

/* Returned by apply_widget_layout */
struct WidgetRect { float32_t x; float32_t y; float32_t w; float32_t h; };

/* Compute widget x/y/w/h honouring padding_x/y and size_w/h from cur_style().
 * cell_x/y/w = base cell position and width.
 * cell_h_avail = available height (pass 0 when unknown, skips padding_y on height).
 * auto_h       = content-driven height (used when size_h == -1).
 * out_scissor is set to the padded cell rect in physical pixels (GL y=0 at bottom)
 * if clipping is needed, or all-zeros if no clipping required.
 * Returns the final widget rect {x, y, w, h}. */
static WidgetRect apply_widget_layout(float32_t cell_x, float32_t cell_y,
                                       float32_t cell_w, float32_t cell_h_avail,
                                       float32_t auto_h,
                                       UiScissor& out_scissor) {
    const AimlUIStyle& st = cur_style();
    const float32_t dpi = cur_dpi();

    /* Padded available area */
    const float32_t px = st.padding_x;
    const float32_t py = st.padding_y;
    const float32_t avail_x = cell_x + cell_w * px;
    const float32_t avail_w = cell_w * (1.0F - 2.0F * px);
    const float32_t avail_y = cell_y + (cell_h_avail > 0 ? cell_h_avail * py : 0.0F);
    const float32_t avail_h = (cell_h_avail > 0) ? cell_h_avail * (1.0F - 2.0F * py) : auto_h;

    /* Widget size */
    const float32_t ww = (st.size_w > 0.0F) ? st.size_w * dpi : avail_w;
    const float32_t wh = (st.size_h > 0.0F) ? st.size_h * dpi : auto_h;

    /* Center widget within padded area */
    const float32_t wx = avail_x + (avail_w - fminf(ww, avail_w)) * 0.5F;
    const float32_t wy = avail_y;

    /* Scissor: needed only when widget exceeds available area */
    const bool needs_scissor = (ww > avail_w + 0.5F || wh > avail_h + 0.5F);
    if (needs_scissor) {
        const int32_t win_h = g_ui->win_h;
        const int32_t sx = static_cast<int>((avail_x));
        const int32_t sy = static_cast<int>((avail_y));
        const int32_t sw = static_cast<int>((avail_w + 0.5F));
        const int32_t sh = static_cast<int>((avail_h + 0.5F));
        out_scissor[0] = sx;
        out_scissor[1] = win_h - (sy + sh);   /* flip Y for GL */
        out_scissor[2] = sw;
        out_scissor[3] = sh;
    } else {
        out_scissor[0] = 0; out_scissor[1] = 0; out_scissor[2] = 0; out_scissor[3] = 0;
    }

    return {wx, wy, ww, wh};
}

/* ── Hit testing ─────────────────────────────────────────────────────────── */

static bool point_in_rect(float32_t px, float32_t py, float32_t rx, float32_t ry, float32_t rw, float32_t rh) {
    return px >= rx && px < rx+rw && py >= ry && py < ry+rh;
}

static bool shielded(float32_t mx, float32_t my) {
    return g_ui->shield_on && point_in_rect(mx, my, g_ui->shield_x, g_ui->shield_y,
                                            g_ui->shield_w, g_ui->shield_h);
}

static bool widget_hot(uint32_t /*id*/, float32_t x, float32_t y, float32_t w, float32_t h) {
    bool ret_val = false;
    if (!shielded(g_ui->mouse_x, g_ui->mouse_y)) {
        ret_val = point_in_rect(g_ui->mouse_x, g_ui->mouse_y, x, y, w, h);
    }
    return ret_val;
}

/* ── Layout computation ───────────────────────────────────────────────────── */

/* Compute cell sizes from a buffer<f32>.
 * fixed_fraction < 1.0; flexible == 1.0 shares the remainder equally. */
static void compute_sizes(const AimlGLRawBuf* buf, float32_t total, float32_t gap,
                          int32_t* n_out, float32_t* offsets, float32_t* sizes) {
    if (buf == nullptr || buf->data == nullptr || buf->size <= 0) {
        *n_out = 1;
        offsets[0] = 0; sizes[0] = total;
        return;
    }
    int32_t n = buf->size / static_cast<int>(sizeof(float));
    if (n > 63) { n = 63; }
    float32_t* const vals = reinterpret_cast<float*>(buf->data);

    /* Count flexible slots */
    float32_t fixed_sum = 0;
    int32_t   flex_count = 0;
    for (int32_t i = 0; i < n; i++) {
        if (vals[i] < 1.0F - 1e-4F) { fixed_sum += vals[i]; }
        else                          { flex_count++; }
    }
    const float32_t gap_total = gap * static_cast<float>((n - 1));
    const float32_t avail     = total - gap_total;
    const float32_t fixed_px  = fixed_sum * avail;
    const float32_t flex_px   = (flex_count > 0) ? (avail - fixed_px) / static_cast<float>(flex_count) : 0;

    float32_t offset = 0;
    for (int32_t i = 0; i < n; i++) {
        const float32_t sz = (vals[i] < 1.0F - 1e-4F) ? vals[i] * avail : flex_px;
        offsets[i] = offset;
        sizes[i]   = sz;
        offset += sz + gap;
    }
    *n_out = n;
}
}  // namespace

/* ── Shader ──────────────────────────────────────────────────────────────── */

/* GLSL version directive differs on WebGL2 (= GLSL ES 3.00). */
#ifdef __EMSCRIPTEN__
#  define AIML_GLSL_VERSION "#version 300 es\nprecision highp float;\n"
#else
#  define AIML_GLSL_VERSION "#version 330 core\n"
#endif

namespace {


static GLuint compile_shader(GLenum type, const char* src) {
    const GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok{}; glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (ok == 0) {
        std::array<char, 512> buf{}; glGetShaderInfoLog(s, 512, nullptr, buf.data());
        aiml::rt::err_print("[ui] shader error: %s\n", buf.data());
    }
    return s;
}

/* ── Font loading ─────────────────────────────────────────────────────────── */

static AimlUIFont* bake_font(const unsigned char* ttf_data, int32_t ttf_size, float32_t size_px) {
    AimlUIFont* const f = new AimlUIFont();
    f->ttf_data      = static_cast<unsigned char*>(aiml_xmalloc(ttf_size));
    f->ttf_size      = ttf_size;
    f->baked_size_px = size_px;
    aiml::rt::mem_copy(f->ttf_data, ttf_data, ttf_size);
    // Not a usable TrueType font: the metrics below would read garbage (callers handle nullptr).
    AimlUIFont* ret_val{};
    if (stbtt_InitFont(&f->info, f->ttf_data, stbtt_GetFontOffsetForIndex(f->ttf_data, 0)) == 0) {
        aiml::rt::err_print("[ui] bake_font: not a usable TrueType font\n");
        aiml::rt::mem_release(f->ttf_data);
        delete f;
        ret_val = nullptr;
    } else {

        /* Bake at requested size into atlas */
        f->atlas_w = 512; f->atlas_h = 512;
        unsigned char* bitmap = static_cast<unsigned char*>(aiml_xcalloc(f->atlas_w * f->atlas_h, 1));
        while (true) {
            const int32_t r = stbtt_BakeFontBitmap(f->ttf_data, 0, size_px,
                                         bitmap, f->atlas_w, f->atlas_h,
                                         32, 224, f->cdata.data());
            if (r > 0 || f->atlas_h >= 2048) { break; }
            f->atlas_h *= 2;
            bitmap = static_cast<unsigned char*>(aiml_xrealloc(bitmap, f->atlas_w * f->atlas_h));
            aiml::rt::mem_fill(bitmap, 0, f->atlas_w * f->atlas_h);
        }

        glGenTextures(1, &f->atlas_tex);
        glBindTexture(GL_TEXTURE_2D, f->atlas_tex);
        /* WebGL2 requires a sized internalformat (GL_R8) here; desktop GL accepts
         * either GL_RED or GL_R8 — GL_R8 is the safe choice for both. */
        glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, f->atlas_w, f->atlas_h,
                     0, GL_RED, GL_UNSIGNED_BYTE, bitmap);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glBindTexture(GL_TEXTURE_2D, 0);
        aiml::rt::mem_release(bitmap);

        f->scale = stbtt_ScaleForPixelHeight(&f->info, size_px);

        int32_t ascent{};
        int32_t descent{};
        int32_t line_gap{};
        stbtt_GetFontVMetrics(&f->info, &ascent, &descent, &line_gap);
        f->line_height = static_cast<float>((ascent - descent + line_gap)) * f->scale;
        f->ascent_px   = static_cast<float>(ascent) * f->scale;  /* baseline offset from top of line box */

        ret_val = f;
    }
    return ret_val;
}
}  // namespace

/* ── Public API ──────────────────────────────────────────────────────────── */

extern "C" {

void aiml_ui_init(void) {
    static const char* VERT_SRC = AIML_GLSL_VERSION R"(
layout(location=0) in vec2 a_pos;
layout(location=1) in vec2 a_uv;
layout(location=2) in vec2 a_quad;    /* qw, qh */
layout(location=3) in vec2 a_style;   /* radius, border_w */
layout(location=4) in vec4 a_color;
layout(location=5) in vec4 a_bcolor;
uniform mat4 u_proj;
out vec2 v_uv;
out vec2 v_quad;
out vec2 v_style;
out vec4 v_color;
out vec4 v_bcolor;
void main(){
    gl_Position = u_proj * vec4(a_pos, 0.0, 1.0);
    v_uv    = a_uv;
    v_quad  = a_quad;
    v_style = a_style;
    v_color = a_color;
    v_bcolor = a_bcolor;
}
)";
    static const char* FRAG_SRC = AIML_GLSL_VERSION R"(
in vec2 v_uv;
in vec2 v_quad;    /* qw, qh; 0 = skip SDF (text mode) */
in vec2 v_style;   /* radius, border_w */
in vec4 v_color;
in vec4 v_bcolor;
uniform sampler2D u_tex;
uniform int       u_image_mode;
out vec4 out_color;

float sdf_rrect(vec2 p, vec2 half_size, float r) {
    vec2 q = abs(p) - half_size + r;
    return length(max(q, vec2(0.0))) + min(max(q.x, q.y), 0.0) - r;
}

void main(){
    /* Texture sampling */
    vec4 tex_col;
    if (u_image_mode == 1)
        tex_col = texture(u_tex, v_uv);
    else
        tex_col = vec4(1.0, 1.0, 1.0, texture(u_tex, v_uv).r);
    vec4 col = v_color * tex_col;

    /* SDF rounded-rect clipping (skipped for text when qw == 0) */
    if (v_quad.x > 0.5) {
        vec2  hs   = v_quad * 0.5;          /* half-size of widget quad */
        vec2  p    = v_uv * v_quad - hs;
        float r    = min(v_style.x, min(hs.x, hs.y));
        float bw   = v_style.y;
        float aa   = max(fwidth(p.x), fwidth(p.y));

        /* Outer shape */
        float d_out = sdf_rrect(p, hs, r);
        float outer = 1.0 - smoothstep(-aa, aa, d_out);

        /* Border: blend border color inside the outer ring */
        vec4 final_col = col;
        if (bw > 0.5) {
            float d_in    = sdf_rrect(p, hs - vec2(bw), max(r - bw, 0.0));
            float in_mask = 1.0 - smoothstep(-aa, aa, d_in);
            final_col = mix(col, v_bcolor, in_mask);
        }
        final_col.a *= outer;
        out_color = final_col;
    } else {
        out_color = col;
    }
}
)";
    if (!(g_ui != nullptr && g_ui->initialized)) {
        if (g_ui == nullptr) { g_ui = new AimlUIState(); }

        /* Compile UI shader */
        const GLuint vs = compile_shader(GL_VERTEX_SHADER,   VERT_SRC);
        const GLuint fs = compile_shader(GL_FRAGMENT_SHADER, FRAG_SRC);
        g_ui->prog = glCreateProgram();
        glAttachShader(g_ui->prog, vs);
        glAttachShader(g_ui->prog, fs);
        glLinkProgram(g_ui->prog);
        glDeleteShader(vs); glDeleteShader(fs);

        g_ui->u_proj       = glGetUniformLocation(g_ui->prog, "u_proj");
        g_ui->u_tex        = glGetUniformLocation(g_ui->prog, "u_tex");
        g_ui->u_image_mode = glGetUniformLocation(g_ui->prog, "u_image_mode");

        /* VAO / VBO */
        glGenVertexArrays(1, &g_ui->vao);
        glGenBuffers(1, &g_ui->vbo);
        glBindVertexArray(g_ui->vao);
        glBindBuffer(GL_ARRAY_BUFFER, g_ui->vbo);
        for (int32_t i = 0; i < 6; i++) glEnableVertexAttribArray(i);
        /* 0: pos (vec2 float) */
        glVertexAttribPointer(0, 2, GL_FLOAT,         GL_FALSE, sizeof(UiVertex), reinterpret_cast<void*>(offsetof(UiVertex, x)));
        /* 1: uv  (vec2 float) */
        glVertexAttribPointer(1, 2, GL_FLOAT,         GL_FALSE, sizeof(UiVertex), reinterpret_cast<void*>(offsetof(UiVertex, u)));
        /* 2: quad size (vec2 float: qw, qh) */
        glVertexAttribPointer(2, 2, GL_FLOAT,         GL_FALSE, sizeof(UiVertex), reinterpret_cast<void*>(offsetof(UiVertex, qw)));
        /* 3: style (vec2 float: radius, border_w) */
        glVertexAttribPointer(3, 2, GL_FLOAT,         GL_FALSE, sizeof(UiVertex), reinterpret_cast<void*>(offsetof(UiVertex, radius)));
        /* 4: fill color (4×u8 normalized → vec4) */
        glVertexAttribPointer(4, 4, GL_UNSIGNED_BYTE, GL_TRUE,  sizeof(UiVertex), reinterpret_cast<void*>(offsetof(UiVertex, rgba)));
        /* 5: border color (4×u8 normalized → vec4) */
        glVertexAttribPointer(5, 4, GL_UNSIGNED_BYTE, GL_TRUE,  sizeof(UiVertex), reinterpret_cast<void*>(offsetof(UiVertex, border_rgba)));
        glBindBuffer(GL_ARRAY_BUFFER, 0);
        glBindVertexArray(0);

        /* 1×1 white texture (solid color quads) */
        uint32_t white = 0xFFFFFFFFU;
        glGenTextures(1, &g_ui->white_tex);
        glBindTexture(GL_TEXTURE_2D, g_ui->white_tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, &white);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glBindTexture(GL_TEXTURE_2D, 0);

        /* Default style */
        g_ui->style_stack.push_back(default_style());
        g_ui->next_gap_h = 4.0F;
        g_ui->next_gap_v = 4.0F;
        aiml::rt::mem_copy(g_ui->next_align_h.data(), "left", sizeof("left"));
        aiml::rt::mem_copy(g_ui->next_align_v.data(), "top", sizeof("top"));
        g_ui->hot = 0; g_ui->active_w = 0; g_ui->focused = 0;
        g_ui->default_font = nullptr;
        g_ui->initialized  = true;
    }
}

/* Forward declarations needed by aiml_ui_end overlay rendering */
static void draw_filled_rect(float32_t x, float32_t y, float32_t w, float32_t h, int32_t color);
static void draw_widget_rect(float32_t x, float32_t y, float32_t w, float32_t h,
                              int32_t fill, int32_t border_col,
                              float32_t border_w, float32_t radius);
static void draw_label_in_rect(const char* text, float32_t x, float32_t y, float32_t w, float32_t h,
                                int32_t color);

void aiml_ui_begin(void* win) {
    if (g_ui == nullptr) { aiml_ui_init(); }

    /* Read window size */
    g_ui->win_w = aiml_engine_window_size_x(win);
    g_ui->win_h = aiml_engine_window_size_y(win);
    g_ui->dpi   = aiml_engine_dpi();

    /* Snapshot input state */
    g_ui->mouse_x         = aiml_input_mouse_pos_x();
    g_ui->mouse_y         = aiml_input_mouse_pos_y();
    g_ui->mouse_pressed   = aiml_input_mouse_pressed(0)  != 0;
    g_ui->mouse_released  = aiml_input_mouse_released(0) != 0;
    g_ui->mouse_down      = aiml_input_mouse_button(0)   != 0;

    /* Reset draw list */
    g_ui->verts.clear();
    g_ui->cmds.clear();
    g_ui->grid_stack.clear();
    g_ui->cell_stack.clear();

    /* Reset hot and deferred popup; the popup drawn last frame shields this one */
    g_ui->hot = 0;
    g_ui->shield_on   = g_ui->shield_next;
    g_ui->shield_next = false;
    if (!g_ui->shield_on) { g_ui->shield_owner = 0; }
    g_ui->pending_popup.active = false;
    g_ui->pending_popup.opts.clear();

    /* Consume text events for focused widget */
    if (g_ui->focused != 0) {
        while (aiml_input_has_event() != 0) {
            void* const ev = aiml_input_next_event();
            const char* const type = aiml_input_event_type(ev);
            if (type == nullptr) {
                // An event without a type carries nothing for the widget.
            } else if (aiml::rt::str_compare(type, "text") == 0) {
                const char* const ch = aiml_input_event_char_(ev);
                if (ch != nullptr) { g_ui->text_bufs[g_ui->focused] += ch; }
            } else if (aiml::rt::str_compare(type, "key_down") == 0) {
                const char* const key = aiml_input_event_key(ev);
                if (key != nullptr && aiml::rt::str_compare(key, "Backspace") == 0) {
                    auto it = g_ui->text_bufs.find(g_ui->focused);
                    if (it != g_ui->text_bufs.end() && !it->second.empty()) {
                        it->second.pop_back();
                    }
                }
            } else {
                // No other case.
            }
        }
    }
}

void aiml_ui_end(void) {
    if (g_ui != nullptr && g_ui->initialized) {

        /* Draw deferred spinbox popup overlay — appended last so it renders on top */
        if (g_ui->pending_popup.active) {
            auto& pp = g_ui->pending_popup;
            g_ui->style_stack.push_back(pp.style);
            const int32_t   vis_count = (pp.n_opts > pp.max_visible) ? pp.max_visible : pp.n_opts;
            const float32_t popup_h   = pp.row_h * static_cast<float>(vis_count);
            /* Flip upward if popup would exceed window bottom */
            float32_t popup_y   = pp.by + pp.row_h;
            if (popup_y + popup_h > static_cast<float>(g_ui->win_h)) {
                popup_y = pp.by - popup_h;
                if (popup_y < 0) { popup_y = 0; }
            }
            const bool  needs_sb  = (pp.n_opts > pp.max_visible);
            const float32_t sb_w      = needs_sb ? lp(SCROLLBAR_W) : 0.0F;
            const float32_t content_w = pp.bw - sb_w;

            /* Background — no corner radius so all rows sit on the bg */
            draw_widget_rect(pp.bx, popup_y, pp.bw, popup_h,
                             pp.style.bg_color, pp.style.border_color,
                             lp(pp.style.border_width), 0.0F);

            /* Enable scissor to clip rows */
            const int32_t win_h = g_ui->win_h;
            UiScissor sc{};
            sc[0] = static_cast<int>((pp.bx));
            sc[1] = win_h - static_cast<int>((popup_y + popup_h));
            sc[2] = static_cast<int>((content_w + 0.5F));
            sc[3] = static_cast<int>((popup_h + 0.5F));
            push_scissor_cmd(sc);

            /* Draw exactly vis_count rows, offset by scroll */
            const int32_t first_vis = static_cast<int>((pp.scroll_offset / pp.row_h));
            const float32_t row_offset = pp.scroll_offset - static_cast<float>(first_vis) * pp.row_h;
            for (int32_t vi = 0; vi < vis_count; vi++) {
                const int32_t i = first_vis + vi;
                if (i >= pp.n_opts) { break; }
                const float32_t ry = popup_y + static_cast<float>(vi) * pp.row_h - row_offset;
                const bool  row_hot = point_in_rect(g_ui->mouse_x, g_ui->mouse_y,
                                              pp.bx, ry, content_w, pp.row_h);
                const int32_t row_bg = (i == pp.current && !row_hot) ? pp.style.active_color
                               : row_hot                       ? pp.style.hover_color
                                                               : static_cast<int32_t>(0x00000000);
                if (row_bg != 0) { draw_filled_rect(pp.bx, ry, content_w, pp.row_h, row_bg); }
                draw_label_in_rect(pp.opts[i].c_str(),
                                   pp.bx + lp(4.0F), ry, content_w - lp(8.0F), pp.row_h,
                                   pp.style.color);
            }

            /* Disable scissor */
            const UiScissor no_sc{};
            push_scissor_cmd(no_sc);

            /* Draw scrollbar for popup */
            if (needs_sb) {
                const float32_t total_content_h = pp.row_h * static_cast<float>(pp.n_opts);
                const float32_t max_scroll = fmaxf(0.0F, total_content_h - popup_h);
                const float32_t sb_x = pp.bx + pp.bw - sb_w;

                draw_filled_rect(sb_x, popup_y, sb_w, popup_h, static_cast<int32_t>(0x1A1A2EFF));

                const float32_t visible_frac = fminf(1.0F, popup_h / total_content_h);
                const float32_t thumb_h = fmaxf(lp(20.0F), popup_h * visible_frac);
                const float32_t scroll_frac = (max_scroll > 0.0F) ? pp.scroll_offset / max_scroll : 0.0F;
                const float32_t thumb_y = popup_y + scroll_frac * (popup_h - thumb_h);

                const bool sb_hot = point_in_rect(g_ui->mouse_x, g_ui->mouse_y,
                                            sb_x, popup_y, sb_w, popup_h);
                const int32_t thumb_color = sb_hot ? static_cast<int32_t>(0x5555AAFF) : static_cast<int32_t>(0x444488FF);
                draw_widget_rect(sb_x + lp(2.0F), thumb_y, sb_w - lp(4.0F), thumb_h,
                                 thumb_color, 0, 0.0F, lp(4.0F));
            }

            g_ui->style_stack.pop_back();
        }

        if (!g_ui->verts.empty()) {

            /* Upload vertices */
            glBindBuffer(GL_ARRAY_BUFFER, g_ui->vbo);
            glBufferData(GL_ARRAY_BUFFER,
                         static_cast<GLsizeiptr>((g_ui->verts.size() * sizeof(UiVertex))),
                         g_ui->verts.data(), GL_STREAM_DRAW);
            glBindBuffer(GL_ARRAY_BUFFER, 0);

            /* Ensure viewport covers the full framebuffer (handles window resize) */
            glViewport(0, 0, g_ui->win_w, g_ui->win_h);

            /* Ortho projection: y increases downward */
            const float32_t W = static_cast<float>(g_ui->win_w);
            const float32_t H = static_cast<float>(g_ui->win_h);
            float32_t proj[16] = {
                2.0F/W, 0,       0, 0,
                0,     -2.0F/H,  0, 0,
                0,      0,      -1, 0,
               -1.0F,   1.0F,    0, 1
            };

            /* GL state for 2D UI */
            GLboolean prev_depth{}; glGetBooleanv(GL_DEPTH_TEST, &prev_depth);
            glDisable(GL_DEPTH_TEST);
            glEnable(GL_BLEND);
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

            glUseProgram(g_ui->prog);
            glUniformMatrix4fv(g_ui->u_proj, 1, GL_FALSE, proj);
            glUniform1i(g_ui->u_tex, 0);

            glBindVertexArray(g_ui->vao);
            glActiveTexture(GL_TEXTURE0);

            for (auto& cmd : g_ui->cmds) {
                if (cmd.count == 0) { continue; }
                if (cmd.scissor[2] > 0 && cmd.scissor[3] > 0) {
                    glEnable(GL_SCISSOR_TEST);
                    glScissor(cmd.scissor[0], cmd.scissor[1], cmd.scissor[2], cmd.scissor[3]);
                } else {
                    glDisable(GL_SCISSOR_TEST);
                }
                glBindTexture(GL_TEXTURE_2D, cmd.tex);
                glUniform1i(g_ui->u_image_mode, cmd.image_mode);
                glDrawArrays(GL_TRIANGLES, cmd.offset, cmd.count);
            }
            glDisable(GL_SCISSOR_TEST);

            glBindVertexArray(0);
            glBindTexture(GL_TEXTURE_2D, 0);
            glUseProgram(0);
            glDisable(GL_BLEND);
            if (prev_depth) { glEnable(GL_DEPTH_TEST); }

            /* Active widget cleared if mouse released */
            if (g_ui->mouse_released) { g_ui->active_w = 0; }
        }
    }
}

/* ── Forward declarations for draw helpers used in begin_cell ────────────── */
static void draw_filled_rect(float32_t x, float32_t y, float32_t w, float32_t h, int32_t color);
static void draw_border(float32_t x, float32_t y, float32_t w, float32_t h, int32_t color, float32_t bw);
static void draw_widget_rect(float32_t x, float32_t y, float32_t w, float32_t h,
                              int32_t fill, int32_t border_col,
                              float32_t border_w, float32_t radius);

/* ── Scroll ───────────────────────────────────────────────────────────────── */

void aiml_ui_set_scroll(const char* axis) {
    if (g_ui == nullptr) { aiml_ui_init(); }
    if (axis != nullptr) {
        aiml::rt::str_copy_n(g_ui->pending_scroll.data(), axis, 3);
        g_ui->pending_scroll[3] = '\0';
    } else {
        g_ui->pending_scroll[0] = '\0';
    }
}

/* ── Grid ─────────────────────────────────────────────────────────────────── */

void aiml_ui_begin_grid(void* cols_buf, void* rows_buf) {
    if (g_ui == nullptr) { aiml_ui_init(); }

    UiGridState gs{};
    /* Root rect or current cell rect */
    if (!g_ui->cell_stack.empty()) {
        UiCellState& cell = g_ui->cell_stack.back();
        gs.x = cell.x; gs.y = cell.y; gs.w = cell.w; gs.h = cell.h;
    } else {
        gs.x = 0; gs.y = 0;
        gs.w = static_cast<float>(g_ui->win_w); gs.h = static_cast<float>(g_ui->win_h);
    }
    gs.gap_h = lp(g_ui->next_gap_h);
    gs.gap_v = lp(g_ui->next_gap_v);

    compute_sizes(static_cast<AimlGLRawBuf*>(cols_buf), gs.w, gs.gap_h,
                  &gs.num_cols, gs.col_offsets.data(), gs.col_sizes.data());
    compute_sizes(static_cast<AimlGLRawBuf*>(rows_buf), gs.h, gs.gap_v,
                  &gs.num_rows, gs.row_offsets.data(), gs.row_sizes.data());

    /* Offset by grid origin */
    for (int32_t i = 0; i < gs.num_cols; i++) { gs.col_offsets[i] += gs.x; }
    for (int32_t i = 0; i < gs.num_rows; i++) { gs.row_offsets[i] += gs.y; }

    g_ui->grid_stack.push_back(gs);
}

void aiml_ui_end_grid(void) {
    if (g_ui != nullptr && !g_ui->grid_stack.empty()) {
        g_ui->grid_stack.pop_back();
    }
}

void aiml_ui_set_gap(float32_t h, float32_t v) {
    if (g_ui == nullptr) { aiml_ui_init(); }
    g_ui->next_gap_h = h;
    g_ui->next_gap_v = v;
}

void aiml_ui_begin_cell(int32_t col, int32_t row, int32_t colspan, int32_t rowspan) {
    if (g_ui != nullptr && !g_ui->grid_stack.empty()) {
        UiGridState& gs = g_ui->grid_stack.back();

        const int32_t c0 = col;
        int32_t c1 = col + colspan - 1;
        const int32_t r0 = row;
        int32_t r1 = row + rowspan - 1;
        if (c1 >= gs.num_cols) { c1 = gs.num_cols - 1; }
        if (r1 >= gs.num_rows) { r1 = gs.num_rows - 1; }

        const float32_t x = gs.col_offsets[c0];
        const float32_t y = gs.row_offsets[r0];
        const float32_t w = gs.col_offsets[c1] + gs.col_sizes[c1] - x;
        const float32_t h = gs.row_offsets[r1] + gs.row_sizes[r1] - y;

        UiCellState cs{};
        cs.x = x; cs.y = y; cs.w = w; cs.h = h;
        cs.cursor_y   = lp(6.0F);  /* initial top padding within cell */
        cs.prev_item_h= 0;
        cs.same_line  = false;
        aiml::rt::str_copy_n(cs.align_h.data(), g_ui->next_align_h.data(), 15);
        aiml::rt::str_copy_n(cs.align_v.data(), g_ui->next_align_v.data(), 15);

        /* Scroll setup — consume pending_scroll */
        cs.scroll_id = 0;
        cs.scroll_x = false; cs.scroll_y = false;
        cs.orig_x = x; cs.orig_y = y;
        cs.orig_w = w; cs.orig_h = h;

        if (g_ui->pending_scroll[0] != '\0') {
            /* Generate a stable ID from grid depth + col/row */
            uint32_t sid = static_cast<uint32_t>((g_ui->grid_stack.size() * 1000 + row * 64 + col));
            sid = sid * 2654435761U;  /* Knuth multiplicative hash */
            cs.scroll_id = sid;
            cs.scroll_x = (aiml::rt::str_find_char(g_ui->pending_scroll.data(), 'x') != nullptr);
            cs.scroll_y = (aiml::rt::str_find_char(g_ui->pending_scroll.data(), 'y') != nullptr);
            g_ui->pending_scroll[0] = '\0';

            /* Lookup or create scroll state */
            ScrollState& ss = g_ui->scroll_states[sid];
            ss.axis_x = cs.scroll_x;
            ss.axis_y = cs.scroll_y;

            /* Reserve space for scrollbar */
            if (cs.scroll_y) { cs.w -= lp(SCROLLBAR_W); }
            if (cs.scroll_x) { cs.h -= lp(SCROLLBAR_W); }

            /* Apply scroll offset — shift content */
            cs.y -= ss.offset_y;
            cs.x -= ss.offset_x;
        }

        /* Reset alignment for next cell */
        aiml::rt::mem_copy(g_ui->next_align_h.data(), "left", sizeof("left"));
        aiml::rt::mem_copy(g_ui->next_align_v.data(), "top", sizeof("top"));

        g_ui->cell_stack.push_back(cs);

        /* Cell background + border — read from the current style so callers can
         * push a transparent style to opt out. Skip rendering entirely when both
         * bg and border have alpha 0 (avoids painting a default dark rect over a
         * decorative panel texture). */
        {
            const int32_t bg    = cur_style().bg_color;
            const int32_t bord  = cur_style().border_color;
            const uint32_t a_bg = static_cast<uint32_t>(bg)   & 0xFFU;
            const uint32_t a_br = static_cast<uint32_t>(bord) & 0xFFU;
            if (a_bg != 0 || a_br != 0) {
                draw_widget_rect(cs.orig_x, cs.orig_y, cs.orig_w, cs.orig_h,
                                 bg, bord, lp(cur_style().border_width), 0.0F);
            }
        }

        /* If scrollable, enable scissor to clip content to cell bounds */
        if (cs.scroll_id != 0) {
            const int32_t win_h = g_ui->win_h;
            const float32_t sx = cs.orig_x;
            const float32_t sy = cs.orig_y;
            const float32_t sw = cs.scroll_y ? cs.w : cs.orig_w;   /* exclude scrollbar track area */
            const float32_t sh = cs.scroll_x ? cs.h : cs.orig_h;
            UiScissor sc{};
            sc[0] = static_cast<int>((sx));
            sc[1] = win_h - static_cast<int>((sy + sh));   /* flip Y for GL */
            sc[2] = static_cast<int>((sw + 0.5F));
            sc[3] = static_cast<int>((sh + 0.5F));
            push_scissor_cmd(sc);
        }
    }
}

void aiml_ui_end_cell(void) {
    if (g_ui != nullptr && !g_ui->cell_stack.empty()) {
        UiCellState& cs = g_ui->cell_stack.back();

        if (cs.scroll_id != 0) {
            ScrollState& ss = g_ui->scroll_states[cs.scroll_id];

            /* Measure content size from this frame */
            /* cursor_y is relative to cs.y (which is scrolled), so actual content height = cursor_y */
            const float32_t content_h = cs.cursor_y;
            const float32_t viewport_h = cs.orig_h - (cs.scroll_x ? lp(SCROLLBAR_W) : 0.0F);
            const float32_t content_w = cs.w;  /* TODO: track max x for horizontal scroll */
            const float32_t viewport_w = cs.orig_w - (cs.scroll_y ? lp(SCROLLBAR_W) : 0.0F);

            ss.content_h = content_h;
            ss.content_w = content_w;

            /* Clamp scroll offset */
            const float32_t max_scroll_y = fmaxf(0.0F, content_h - viewport_h);
            const float32_t max_scroll_x = fmaxf(0.0F, content_w - viewport_w);
            if (ss.offset_y > max_scroll_y) { ss.offset_y = max_scroll_y; }
            if (ss.offset_y < 0) { ss.offset_y = 0; }
            if (ss.offset_x > max_scroll_x) { ss.offset_x = max_scroll_x; }
            if (ss.offset_x < 0) { ss.offset_x = 0; }

            /* Mouse wheel — if cursor inside original cell bounds */
            const bool mouse_in = point_in_rect(g_ui->mouse_x, g_ui->mouse_y,
                                           cs.orig_x, cs.orig_y, cs.orig_w, cs.orig_h)
                            && !shielded(g_ui->mouse_x, g_ui->mouse_y);
            if (mouse_in) {
                const float32_t scroll_delta_y = aiml_input_mouse_scroll_y();
                if (scroll_delta_y != 0.0F && cs.scroll_y) {
                    ss.offset_y -= scroll_delta_y * lp(40.0F);   /* 40 logical px per tick */
                    ss.offset_y = fmaxf(0.0F, fminf(ss.offset_y, max_scroll_y));
                }
                const float32_t scroll_delta_x = aiml_input_mouse_scroll_x();
                if (scroll_delta_x != 0.0F && cs.scroll_x) {
                    ss.offset_x -= scroll_delta_x * lp(40.0F);
                    ss.offset_x = fmaxf(0.0F, fminf(ss.offset_x, max_scroll_x));
                }
            }

            /* Disable scissor before drawing scrollbar */
            const UiScissor no_scissor{};
            push_scissor_cmd(no_scissor);

            /* Draw vertical scrollbar */
            if (cs.scroll_y && max_scroll_y > 0.0F) {
                const float32_t sb_w = lp(SCROLLBAR_W);
                const float32_t sb_x = cs.orig_x + cs.orig_w - sb_w;
                const float32_t sb_y = cs.orig_y;
                const float32_t sb_h = viewport_h;

                /* Track */
                draw_filled_rect(sb_x, sb_y, sb_w, sb_h, static_cast<int32_t>(0x1A1A2EFF));

                /* Thumb */
                const float32_t visible_frac = fminf(1.0F, viewport_h / content_h);
                const float32_t thumb_h = fmaxf(lp(20.0F), sb_h * visible_frac);
                const float32_t scroll_frac = (max_scroll_y > 0.0F) ? ss.offset_y / max_scroll_y : 0.0F;
                const float32_t thumb_y = sb_y + scroll_frac * (sb_h - thumb_h);

                /* Scrollbar drag */
                const uint32_t sb_id = cs.scroll_id + 1;
                const bool sb_hot = point_in_rect(g_ui->mouse_x, g_ui->mouse_y, sb_x, sb_y, sb_w, sb_h);
                if (sb_hot && g_ui->mouse_pressed) { g_ui->active_w = sb_id; }
                if (g_ui->active_w == sb_id && g_ui->mouse_down) {
                    float32_t rel = (g_ui->mouse_y - sb_y - thumb_h * 0.5F) / (sb_h - thumb_h);
                    rel = fmaxf(0.0F, fminf(1.0F, rel));
                    ss.offset_y = rel * max_scroll_y;
                }

                const int32_t thumb_color = (g_ui->active_w == sb_id) ? static_cast<int32_t>(0x7777CCFF)
                                    : sb_hot                     ? static_cast<int32_t>(0x5555AAFF)
                                                                  : static_cast<int32_t>(0x444488FF);
                draw_widget_rect(sb_x + lp(2.0F), thumb_y, sb_w - lp(4.0F), thumb_h,
                                 thumb_color, 0, 0.0F, lp(4.0F));
            }

            /* Draw horizontal scrollbar */
            if (cs.scroll_x && max_scroll_x > 0.0F) {
                const float32_t sb_h = lp(SCROLLBAR_W);
                const float32_t sb_x = cs.orig_x;
                const float32_t sb_y = cs.orig_y + cs.orig_h - sb_h;
                const float32_t sb_w = viewport_w;

                draw_filled_rect(sb_x, sb_y, sb_w, sb_h, static_cast<int32_t>(0x1A1A2EFF));

                const float32_t visible_frac = fminf(1.0F, viewport_w / content_w);
                const float32_t thumb_w = fmaxf(lp(20.0F), sb_w * visible_frac);
                const float32_t scroll_frac = (max_scroll_x > 0.0F) ? ss.offset_x / max_scroll_x : 0.0F;
                const float32_t thumb_x = sb_x + scroll_frac * (sb_w - thumb_w);

                const uint32_t sb_id_h = cs.scroll_id + 2;
                const bool sb_hot = point_in_rect(g_ui->mouse_x, g_ui->mouse_y, sb_x, sb_y, sb_w, sb_h);
                if (sb_hot && g_ui->mouse_pressed) { g_ui->active_w = sb_id_h; }
                if (g_ui->active_w == sb_id_h && g_ui->mouse_down) {
                    float32_t rel = (g_ui->mouse_x - sb_x - thumb_w * 0.5F) / (sb_w - thumb_w);
                    rel = fmaxf(0.0F, fminf(1.0F, rel));
                    ss.offset_x = rel * max_scroll_x;
                }

                const int32_t thumb_color = (g_ui->active_w == sb_id_h) ? static_cast<int32_t>(0x7777CCFF)
                                    : sb_hot                       ? static_cast<int32_t>(0x5555AAFF)
                                                                    : static_cast<int32_t>(0x444488FF);
                draw_widget_rect(thumb_x, sb_y + lp(2.0F), thumb_w, sb_h - lp(4.0F),
                                 thumb_color, 0, 0.0F, lp(4.0F));
            }
        }

        g_ui->cell_stack.pop_back();
    }
}

int32_t aiml_ui_grid_cell_rect(int32_t col, int32_t row, int32_t colspan, int32_t rowspan,
                                float32_t* out_x, float32_t* out_y, float32_t* out_w, float32_t* out_h) {
    if (g_ui == nullptr || g_ui->grid_stack.empty()) { return -1; }
    UiGridState& gs = g_ui->grid_stack.back();
    const int32_t c0 = col;
    int32_t c1 = col + colspan - 1;
    const int32_t r0 = row;
    int32_t r1 = row + rowspan - 1;
    if (c1 >= gs.num_cols) { c1 = gs.num_cols - 1; }
    if (r1 >= gs.num_rows) { r1 = gs.num_rows - 1; }
    if (out_x != nullptr) { *out_x = gs.col_offsets[c0]; }
    if (out_y != nullptr) { *out_y = gs.row_offsets[r0]; }
    if (out_w != nullptr) { *out_w = gs.col_offsets[c1] + gs.col_sizes[c1] - gs.col_offsets[c0]; }
    if (out_h != nullptr) { *out_h = gs.row_offsets[r1] + gs.row_sizes[r1] - gs.row_offsets[r0]; }
    return 0;
}

void aiml_ui_set_align(const char* h, const char* v) {
    if (g_ui == nullptr) { aiml_ui_init(); }
    if (h != nullptr) { aiml::rt::str_copy_n(g_ui->next_align_h.data(), h, 15); }
    if (v != nullptr) { aiml::rt::str_copy_n(g_ui->next_align_v.data(), v, 15); }
}

/* ── Internal widget rendering helpers ───────────────────────────────────── */

static AimlUIFont* active_font() {
    AimlUIStyle& s = cur_style();
    AimlUIFont* ret_val{};
    if (s.font != nullptr) {
        ret_val = static_cast<AimlUIFont*>(s.font);
    } else {
        ret_val = g_ui->default_font;
    }
    return ret_val;
}

static uint32_t style_rgba(int32_t c, float32_t opacity) {
    const uint32_t r = rgba_to_gl(c);
    /* Apply opacity to alpha byte */
    const uint8_t a = static_cast<uint8_t>((((r >> 24) & 0xFF) * opacity));
    return (r & 0x00FFFFFF) | (static_cast<uint32_t>(a) << 24);
}

/* Flat solid fill — radius=0, no border, no SDF corner clipping */
static void draw_filled_rect(float32_t x, float32_t y, float32_t w, float32_t h, int32_t color) {
    if (!(w <= 0) && !(h <= 0)) {
        const uint32_t rgba = style_rgba(color, cur_style().opacity);
        push_quad(x, y, w, h, 0, 0, 1, 1, rgba, g_ui->white_tex, 1);
    }
}

/* Fallback rectangular border (4 quads) — used for non-rounded elements */
static void draw_border(float32_t x, float32_t y, float32_t w, float32_t h,
                        int32_t color, float32_t bw) {
    if (bw <= 0) { return; }
    draw_filled_rect(x,       y,       w,  bw, color);
    draw_filled_rect(x,       y+h-bw,  w,  bw, color);
    draw_filled_rect(x,       y,       bw, h,  color);
    draw_filled_rect(x+w-bw,  y,       bw, h,  color);
}

/* SDF rounded rect: fill + border in one draw call */
static void draw_widget_rect(float32_t x, float32_t y, float32_t w, float32_t h,
                              int32_t fill, int32_t border_col,
                              float32_t border_w, float32_t radius) {
    if (w <= 0 || h <= 0) { return; }
    const float32_t    op  = cur_style().opacity;
    const uint32_t fg  = style_rgba(fill,       op);
    const uint32_t bg  = style_rgba(border_col, op);
    push_quad(x, y, w, h, 0, 0, 1, 1, fg, g_ui->white_tex, 1,
              radius, border_w, bg, true);
}

/* Query GL texture dimensions from GL state (AimlGLTexture only stores id) */
static void style_set_tex(GLuint* tex, int32_t* w, int32_t* h, void* gl_tex) {
    if (gl_tex == nullptr) { *tex = 0; *w = 0; *h = 0; return; }
    const GLuint id = (static_cast<AimlGLTexture*>(gl_tex))->id;
    *tex = id;
#ifdef __EMSCRIPTEN__
    /* WebGL2 has no glGetTexLevelParameter — texture size queries aren't
     * supported. AimlGLTexture stores the size at upload time; future work
     * is to plumb (w, h) through this setter. For now, leave 0 sentinels. */
    *w = 0; *h = 0;
#else
    GLint tw = 1;
    GLint th = 1;
    glBindTexture(GL_TEXTURE_2D, id);
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH,  &tw);
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &th);
    glBindTexture(GL_TEXTURE_2D, 0);
    *w = static_cast<int>(tw); *h = static_cast<int>(th);
#endif
}

static void draw_label_in_rect(const char* text, float32_t x, float32_t y, float32_t w, float32_t h,
                                int32_t color) {
    AimlUIFont* const f = active_font();
    if (f == nullptr) { return; }
    /* Vertically and horizontally center text within rect */
    const float32_t ty = y + (h - f->line_height) * 0.5F;
    const float32_t tw = text_width(f, text);
    float32_t tx = x + (w - tw) * 0.5F;
    if (tx < x + lp(4.0F)) { tx = x + lp(4.0F); }  /* minimum left indent */
    const uint32_t rgba = style_rgba(color, cur_style().opacity);
    push_text(f, text, tx, ty, w - lp(4.0F), rgba);
}

/* ── Text widgets ─────────────────────────────────────────────────────────── */

/* ── Text metrics (spec/44_3 §4.1) ───────────────────────────────────────── */

/* Deliberately does NOT lazily aiml_ui_init(): measuring must not create GL
 * state, and a caller before ui.init gets the documented 0.0. */
float32_t aiml_ui_measure_text(const char* text, void* preset) {
    float32_t ret_val = 0.0F;
    if (g_ui != nullptr && text != nullptr) {
        AimlUILabelStyle* const st = static_cast<AimlUILabelStyle*>(preset);
        if (st != nullptr) { g_ui->style_stack.push_back(st->base); }
        AimlUIFont* const f = active_font();
        const float32_t w = f != nullptr ? text_width(f, text) : 0.0F;
        if (st != nullptr) { g_ui->style_stack.pop_back(); }
        ret_val = w;
    }
    return ret_val;
}

float32_t aiml_ui_text_height(void* preset) {
    float32_t ret_val = 0.0F;
    if (g_ui != nullptr) {
        AimlUILabelStyle* const st = static_cast<AimlUILabelStyle*>(preset);
        if (st != nullptr) { g_ui->style_stack.push_back(st->base); }
        AimlUIFont* const f = active_font();
        const float32_t h = f != nullptr ? f->line_height : 0.0F;
        if (st != nullptr) { g_ui->style_stack.pop_back(); }
        ret_val = h;
    }
    return ret_val;
}

/* ── Free drawing (spec/44_3 §4.6) ───────────────────────────────────────── */

/* Clip free drawing to the current cell's padded rect.  Unlike
 * apply_widget_layout this clips UNCONDITIONALLY: a drawing surface is expected
 * to overflow its cell — that is precisely why it is being clipped. */
static bool cell_clip_scissor(UiScissor& out) {
    bool ret_val = false;
    if (g_ui != nullptr && !g_ui->cell_stack.empty()) {
        const AimlUIStyle& st = cur_style();
        UiCellState& cell = cur_cell();
        const float32_t ax = cell.x + cell.w * st.padding_x;
        const float32_t aw = cell.w * (1.0F - 2.0F * st.padding_x);
        const float32_t ay = cell.y + cell.h * st.padding_y;
        const float32_t ah = cell.h * (1.0F - 2.0F * st.padding_y);
        if (!(aw <= 0.5F) && !(ah <= 0.5F)) {
            out[0] = static_cast<int>(ax);
            out[1] = g_ui->win_h - static_cast<int>((ay + ah + 0.5F));   /* flip Y for GL */
            out[2] = static_cast<int>((aw + 0.5F));
            out[3] = static_cast<int>((ah + 0.5F));
            ret_val = out[2] > 0 && out[3] > 0;
        }
    }
    return ret_val;
}

/* One segment as a quad across the line's normal.  A zero-length segment draws
 * nothing rather than a dot: it carries no direction, so it has no quad. */
static void draw_segment(float32_t x0, float32_t y0, float32_t x1, float32_t y1,
                         float32_t half, uint32_t rgba) {
    const float32_t dx = x1 - x0;
    const float32_t dy = y1 - y0;
    const float32_t len = sqrtf(dx * dx + dy * dy);
    if (len < 1e-4F) { return; }
    const float32_t nx = -dy / len * half;
    const float32_t ny =  dx / len * half;
    push_quad_pts(x0 + nx, y0 + ny, x1 + nx, y1 + ny,
                  x0 - nx, y0 - ny, x1 - nx, y1 - ny,
                  rgba, g_ui->white_tex, 1);
}

void aiml_ui_draw_line(float32_t x0, float32_t y0, float32_t x1, float32_t y1,
                       float32_t width, int32_t color) {
    if (g_ui == nullptr || width <= 0.0F) { return; }
    const uint32_t rgba = style_rgba(color, cur_style().opacity);
    /* push_scissor_cmd clones the last cmd, so there must be one. */
    ensure_cmd(g_ui->white_tex, 1);
    UiScissor sc{};
    const bool clip = cell_clip_scissor(sc);
    if (clip) { push_scissor_cmd(sc); }
    draw_segment(x0, y0, x1, y1, lp(width) * 0.5F, rgba);
    if (clip) { const UiScissor clear{}; push_scissor_cmd(clear); }
}

void aiml_ui_draw_polyline(void* pts_buf, float32_t width, int32_t color) {
    if (g_ui == nullptr || width <= 0.0F || pts_buf == nullptr) { return; }
    AimlGLRawBuf* const b = static_cast<AimlGLRawBuf*>(pts_buf);
    /* size is BYTES, as compute_sizes reads it -- not a count of floats. */
    const int32_t floats = b->size / static_cast<int>(sizeof(float));
    if (b->data == nullptr || floats < 4) { return; }    /* fewer than two points: nothing */
    const int32_t pt_count = floats / 2;             /* a trailing odd float is ignored */
    const float32_t* const p = reinterpret_cast<const float*>(b->data);
    const uint32_t rgba = style_rgba(color, cur_style().opacity);
    const float32_t half = lp(width) * 0.5F;
    ensure_cmd(g_ui->white_tex, 1);
    UiScissor sc{};
    const bool clip = cell_clip_scissor(sc);
    if (clip) { push_scissor_cmd(sc); }
    for (int32_t i = 0; i + 1 < pt_count; ++i) {
        draw_segment(p[2*i], p[2*i+1], p[2*i+2], p[2*i+3], half, rgba);
    }
    if (clip) { const UiScissor clear{}; push_scissor_cmd(clear); }
}

/* spec/44_3 §4.6.  ui.rect fills the cell it sits in; this fills the rect it is given.
 * w/h are window pixels and are NOT dpi-scaled: a line's width describes a stroke and
 * scales with the screen, a rect's size describes geometry and must not. */
void aiml_ui_draw_rect(float32_t x, float32_t y, float32_t w, float32_t h, int32_t color) {
    if (g_ui != nullptr && !(w <= 0.0F) && !(h <= 0.0F)) {
        const uint32_t rgba = style_rgba(color, cur_style().opacity);
        ensure_cmd(g_ui->white_tex, 1);
        UiScissor sc{};
        const bool clip = cell_clip_scissor(sc);
        if (clip) { push_scissor_cmd(sc); }
        push_quad(x, y, w, h, 0, 0, 1, 1, rgba, g_ui->white_tex, 1, 0.0F, 0.0F, 0, false);
        if (clip) { const UiScissor clear{}; push_scissor_cmd(clear); }
    }
}

/* spec/44_3 §4.6.  The canvas counterpart of ui.image_sized: that one fills the cell
 * it sits in, this one draws into the rect it is given.  No SDF — a picture is not a
 * rounded rect, and the rounding fields would cut its corners. */
void aiml_ui_draw_image(float32_t x, float32_t y, float32_t w, float32_t h, void* tex) {
    if (g_ui != nullptr && tex != nullptr && !(w <= 0.0F) && !(h <= 0.0F)) {
        AimlGLTexture* const t = static_cast<AimlGLTexture*>(tex);
        ensure_cmd(t->id, 1);
        UiScissor sc{};
        const bool clip = cell_clip_scissor(sc);
        if (clip) { push_scissor_cmd(sc); }
        push_quad(x, y, w, h, 0, 0, 1, 1, 0xFFFFFFFFU, t->id, 1, 0.0F, 0.0F, 0, false);
        if (clip) { const UiScissor clear{}; push_scissor_cmd(clear); }
    }
}

/* spec/44_3 §4.6.  The canvas counterpart of ui.label: a label lays itself out in a
 * cell, this one draws where it is told.  push_text already takes absolute
 * coordinates and the top of the line box, so this is the same text pipeline, not a
 * second one. */
void aiml_ui_draw_text(float32_t x, float32_t y, const char* text, int32_t color, void* preset) {
    if (g_ui != nullptr && text != nullptr) {
        AimlUILabelStyle* const st = static_cast<AimlUILabelStyle*>(preset);
        if (st != nullptr) { g_ui->style_stack.push_back(st->base); }
        AimlUIFont* const f = active_font();
        if (f != nullptr) {
            const uint32_t rgba = style_rgba(color, cur_style().opacity);
            ensure_cmd(f->atlas_tex, 0);
            UiScissor sc{};
            const bool clip = cell_clip_scissor(sc);
            if (clip) { push_scissor_cmd(sc); }
            /* No width limit: clipping is the cell's job (§4.6), and a soft per-glyph
             * limit here would silently shorten a label that the caller sized itself. */
            push_text(f, text, x, y, 1.0e9F, rgba);
            if (clip) { const UiScissor clear{}; push_scissor_cmd(clear); }
        }
        if (st != nullptr) { g_ui->style_stack.pop_back(); }
    }
}

void aiml_ui_label(const char* text, void* preset) {
    if (text != nullptr && !g_ui->cell_stack.empty()) {
        AimlUILabelStyle* const st = static_cast<AimlUILabelStyle*>(preset);
        if (st != nullptr) { g_ui->style_stack.push_back(st->base); }
        AimlUIFont* const f = active_font();
        const float32_t fh = f != nullptr ? f->line_height : lp(cur_style().font_size);
        const float32_t fw = f != nullptr ? text_width(f, text) : 100.0F;
        UiCellState& cell = cur_cell();

        UiScissor scissor{};
        WidgetRect wr = apply_widget_layout(cell.x, cell.y + cell.cursor_y,
                                             cell.w, 0, fh, scissor);
        float32_t ix{};
        float32_t iy{};
        cell_advance(fw, fh, &ix, &iy);

        const uint32_t rgba = style_rgba(cur_style().color, cur_style().opacity);
        const float32_t pad = lp(4.0F);

        if (scissor[2] > 0) { push_scissor_cmd(scissor); }
        push_text(f, text, wr.x + pad, wr.y, wr.w - pad, rgba);
        if (scissor[2] > 0) {
            const UiScissor clear{};
            push_scissor_cmd(clear);
        }

        if (st != nullptr) { g_ui->style_stack.pop_back(); }
    }
}

void aiml_ui_label_colored(const char* text, int32_t color, void* preset) {
    if (text != nullptr && !g_ui->cell_stack.empty()) {
        AimlUILabelStyle* const st = static_cast<AimlUILabelStyle*>(preset);
        if (st != nullptr) { g_ui->style_stack.push_back(st->base); }
        AimlUIFont* const f = active_font();
        const float32_t fh = f != nullptr ? f->line_height : lp(cur_style().font_size);
        const float32_t fw = f != nullptr ? text_width(f, text) : 100.0F;
        UiCellState& cell = cur_cell();

        UiScissor scissor{};
        WidgetRect wr = apply_widget_layout(cell.x, cell.y + cell.cursor_y,
                                             cell.w, 0, fh, scissor);
        float32_t ix{};
        float32_t iy{};
        cell_advance(fw, fh, &ix, &iy);

        const uint32_t rgba = style_rgba(color, cur_style().opacity);
        const float32_t pad = lp(4.0F);

        if (scissor[2] > 0) { push_scissor_cmd(scissor); }
        push_text(f, text, wr.x + pad, wr.y, wr.w - pad, rgba);
        if (scissor[2] > 0) {
            const UiScissor clear{};
            push_scissor_cmd(clear);
        }

        if (st != nullptr) { g_ui->style_stack.pop_back(); }
    }
}

/* One "•" (U+2022) per UTF-8 character of `text` (spec/44_3 F44-3-21).  The
 * result lives until the next call on this thread. */
const char* aiml_ui_password_mask(const char* text) {
    static thread_local std::string out;
    out.clear();
    if (text != nullptr) {
        for (const unsigned char* p = reinterpret_cast<const unsigned char*>(text); *p != 0; ++p) {
            if ((*p & 0xC0) != 0x80) { out += "\xE2\x80\xA2"; }
        }
    }
    return out.c_str();
}

static const char* text_input_impl(const char* id, const char* buf, void* preset, bool masked);

const char* aiml_ui_text_input(const char* id, const char* buf, void* preset) {
    return text_input_impl(id, buf, preset, false);
}

/* ui.password_input — text_input that draws bullets (F44-3-20). */
const char* aiml_ui_password_input(const char* id, const char* buf, void* preset) {
    return text_input_impl(id, buf, preset, true);
}

static const char* text_input_impl(const char* id, const char* buf, void* preset, bool masked) {
    const char* ret_val{};
    if (id == nullptr || g_ui->cell_stack.empty()) {
        ret_val = buf != nullptr ? buf : "";
    } else {
        AimlUILabelStyle* const st = static_cast<AimlUILabelStyle*>(preset);
        if (st != nullptr) { g_ui->style_stack.push_back(st->base); }
        const uint32_t wid = fnv1a(id);
        /* Init buffer if not tracked */
        auto it = g_ui->text_bufs.find(wid);
        if (it == g_ui->text_bufs.end()) {
            g_ui->text_bufs[wid] = buf != nullptr ? buf : "";
            it = g_ui->text_bufs.find(wid);
        }
        UiCellState& cell = cur_cell();
        const float32_t auto_h = lp(cur_style().font_size + cur_style().padding_v * 2);

        UiScissor scissor{};
        WidgetRect wr = apply_widget_layout(cell.x, cell.y + cell.cursor_y,
                                             cell.w, 0, auto_h, scissor);
        const float32_t x = wr.x;
        const float32_t y = wr.y;
        const float32_t w = wr.w;
        const float32_t h = wr.h;
        cell_advance(cell.w, h, nullptr, nullptr);

        const bool hot = widget_hot(wid, x, y, w, h);
        if (hot) { g_ui->hot = wid; }
        if (hot && g_ui->mouse_pressed) { g_ui->focused = wid; }

        if (scissor[2] > 0) { push_scissor_cmd(scissor); }

        const int32_t bg = (g_ui->focused == wid) ? cur_style().active_color : cur_style().bg_color;
        draw_filled_rect(x, y, w, h, bg);
        draw_border(x, y, w, h, cur_style().border_color, lp(cur_style().border_width));
        draw_label_in_rect(masked ? aiml_ui_password_mask(it->second.c_str()) : it->second.c_str(),
                           x, y, w, h, cur_style().color);

        if (scissor[2] > 0) { const UiScissor clear{}; push_scissor_cmd(clear); }

        if (st != nullptr) { g_ui->style_stack.pop_back(); }
        ret_val = it->second.c_str();
    }
    return ret_val;
}

const char* aiml_ui_text_area(const char* id, const char* buf, void* preset) {
    /* Simple single-line implementation for now */
    return aiml_ui_text_input(id, buf, preset);
}

/* ── Interactive widgets ──────────────────────────────────────────────────── */

/* Strip "##id_suffix" from label for display (like Dear ImGui convention).
 * Returns pointer into a static buffer — valid until next call. */
static const char* display_label(const char* label) {
    static char buf[256];
    const char* const sep = aiml::rt::str_find(label, "##");
    if (sep == nullptr) { return label; }
    int32_t n = static_cast<int>((sep - label));
    if (n >= static_cast<int>(sizeof(buf))) { n = static_cast<int>(sizeof(buf)) - 1; }
    aiml::rt::mem_copy(buf, label, n);
    buf[n] = '\0';
    return buf;
}

int32_t aiml_ui_button(const char* label, void* preset) {
    if (label == nullptr || g_ui->cell_stack.empty()) { return 0; }
    AimlUIButtonStyle* const st = static_cast<AimlUIButtonStyle*>(preset);
    if (st != nullptr) { g_ui->style_stack.push_back(st->base); }
    const uint32_t wid = fnv1a(label);       /* hash uses FULL label (with ##id) */
    const char* const disp = display_label(label); /* display strips ##id */
    AimlUIFont* const f = active_font();
    const float32_t fh = f != nullptr ? f->line_height : lp(cur_style().font_size);
    const float32_t ph = lp(cur_style().padding_v);
    const float32_t auto_h = fh + ph * 2;
    UiCellState& cell = cur_cell();

    UiScissor scissor{};
    WidgetRect wr = apply_widget_layout(cell.x, cell.y + cell.cursor_y,
                                         cell.w, 0, auto_h, scissor);
    const float32_t bw = wr.w;
    const float32_t bh = wr.h;
    const float32_t ix = wr.x;
    const float32_t iy = wr.y;

    /* cursor advances by full cell width so layout is predictable */
    cell_advance(cell.w, bh, nullptr, nullptr);

    const bool hot = widget_hot(wid, ix, iy, bw, bh);
    if (hot) { g_ui->hot = wid; }
    if (hot && g_ui->mouse_pressed) { g_ui->active_w = wid; }

    const bool is_active = (g_ui->active_w == wid && hot);
    const bool is_hover  = hot && !is_active;

    if (scissor[2] > 0) { push_scissor_cmd(scissor); }

    if (st != nullptr) {
        GLuint use_tex = 0;
        if (is_active && st->active_tex != 0U) { use_tex = st->active_tex; }
        else if (is_hover && st->hover_tex != 0U) { use_tex = st->hover_tex; }
        else if (st->bg_tex != 0) { use_tex = st->bg_tex; } else {
            // No other case.
        }
        if (use_tex != 0) {
            push_quad(ix, iy, bw, bh, 0, 0, 1, 1, 0xFFFFFFFFU, use_tex, 1, 0.0F, 0.0F, 0, false);
        } else {
            int32_t bg{};
            if (is_active)    { bg = cur_style().active_color; }
            else if (is_hover) { bg = cur_style().hover_color; }
            else               { bg = cur_style().bg_color; }
            draw_widget_rect(ix, iy, bw, bh, bg, cur_style().border_color,
                             lp(cur_style().border_width), lp(cur_style().corner_radius));
        }
    } else {
        int32_t bg{};
        if (is_active)    { bg = cur_style().active_color; }
        else if (is_hover) { bg = cur_style().hover_color; }
        else               { bg = cur_style().bg_color; }
        draw_widget_rect(ix, iy, bw, bh, bg, cur_style().border_color,
                         lp(cur_style().border_width), lp(cur_style().corner_radius));
    }
    draw_label_in_rect(disp, ix, iy, bw, bh, cur_style().color);

    if (scissor[2] > 0) {
        const UiScissor clear{};
        push_scissor_cmd(clear);
    }

    if (st != nullptr) { g_ui->style_stack.pop_back(); }
    return (hot && g_ui->mouse_released) ? 1 : 0;
}

int32_t aiml_ui_button_icon(const char* label, void* tex) {
    /* For now, just render as regular button */
    return aiml_ui_button(label, nullptr);
}

int32_t aiml_ui_checkbox(const char* id, int32_t value, void* preset) {
    int32_t ret_val = value;
    if (id != nullptr && !g_ui->cell_stack.empty()) {
        AimlUIButtonStyle* const st = static_cast<AimlUIButtonStyle*>(preset);
        if (st != nullptr) { g_ui->style_stack.push_back(st->base); }
        const uint32_t wid = fnv1a(id);
        const float32_t sz = lp(cur_style().font_size);
        float32_t ix{};
        float32_t iy{};
        cell_advance(sz * 3, sz, &ix, &iy);

        const bool hot = widget_hot(wid, ix, iy, sz * 3, sz);
        if (hot) { g_ui->hot = wid; }
        int32_t new_val = value;
        if (hot && g_ui->mouse_released) { new_val = value != 0 ? 0 : 1; }

        if (st != nullptr) {
            const GLuint use_tex = (new_val != 0 && st->active_tex != 0) ? st->active_tex :
                             (new_val == 0 && st->bg_tex != 0) ? st->bg_tex : 0;
            if (use_tex != 0) {
                push_quad(ix, iy, sz, sz, 0, 0, 1, 1, 0xFFFFFFFFU, use_tex, 1, 0.0F, 0.0F, 0, false);
            } else {
                const int32_t bg = hot ? cur_style().hover_color : cur_style().bg_color;
                draw_filled_rect(ix, iy, sz, sz, bg);
                draw_border(ix, iy, sz, sz, cur_style().border_color, lp(1.0F));
                if (new_val != 0) {
                    const float32_t m = sz * 0.2F;
                    draw_filled_rect(ix+m, iy+m, sz-m*2, sz-m*2, cur_style().color);
                }
            }
        } else {
            const int32_t bg = hot ? cur_style().hover_color : cur_style().bg_color;
            draw_filled_rect(ix, iy, sz, sz, bg);
            draw_border(ix, iy, sz, sz, cur_style().border_color, lp(1.0F));
            if (new_val != 0) {
                const float32_t m = sz * 0.2F;
                draw_filled_rect(ix+m, iy+m, sz-m*2, sz-m*2, cur_style().color);
            }
        }

        AimlUIFont* const f = active_font();
        const uint32_t rgba = style_rgba(cur_style().color, cur_style().opacity);
        push_text(f, id, ix + sz + lp(4.0F), iy, cur_cell().w, rgba);
        if (st != nullptr) { g_ui->style_stack.pop_back(); }
        ret_val = new_val;
    }
    return ret_val;
}

int32_t aiml_ui_toggle(const char* id, int32_t value, void* preset) {
    return aiml_ui_checkbox(id, value, preset);
}

int32_t aiml_ui_radio(const char* id, int32_t option, int32_t current, void* preset) {
    int32_t ret_val = current;
    if (id != nullptr && !g_ui->cell_stack.empty()) {
        AimlUIButtonStyle* const st = static_cast<AimlUIButtonStyle*>(preset);
        if (st != nullptr) { g_ui->style_stack.push_back(st->base); }
        char wid_str[64]{}; aiml::rt::text_write(wid_str, 64, "%s_%d", id, option);
        const uint32_t wid = fnv1a(wid_str);
        const float32_t sz = lp(cur_style().font_size);
        float32_t ix{};
        float32_t iy{};
        cell_advance(sz * 4, sz, &ix, &iy);

        const bool hot = widget_hot(wid, ix, iy, sz * 4, sz);
        if (hot) { g_ui->hot = wid; }
        if (hot && g_ui->mouse_released) { current = option; }

        const int32_t bg = hot ? cur_style().hover_color : cur_style().bg_color;
        draw_filled_rect(ix, iy, sz, sz, bg);
        draw_border(ix, iy, sz, sz, cur_style().border_color, lp(1.0F));
        if (current == option) {
            const float32_t m = sz * 0.25F;
            draw_filled_rect(ix+m, iy+m, sz-m*2, sz-m*2, cur_style().color);
        }
        AimlUIFont* const f = active_font();
        const uint32_t rgba = style_rgba(cur_style().color, cur_style().opacity);
        push_text(f, id, ix + sz + lp(4.0F), iy, cur_cell().w, rgba);
        if (st != nullptr) { g_ui->style_stack.pop_back(); }
        ret_val = current;
    }
    return ret_val;
}

int32_t aiml_ui_spinbox(const char* id, void* opts_list, int32_t current, void* preset) {
    int32_t ret_val{};
    if (id == nullptr || g_ui->cell_stack.empty()) {
        ret_val = current;
    } else {
        AimlUIButtonStyle* const st = static_cast<AimlUIButtonStyle*>(preset);
        if (st != nullptr) { g_ui->style_stack.push_back(st->base); }

        const uint32_t wid = fnv1a(id);

        /* Read from list<string> — layout: {i32 size, i32 capacity, char** data} */
        struct StrListRaw { int32_t size; int32_t capacity; char** data; };
        StrListRaw* const sl = static_cast<StrListRaw*>(opts_list);
        std::vector<std::string> opts;
        if (sl != nullptr && sl->data != nullptr) {
            for (int32_t i = 0; i < sl->size; i++) {
                opts.emplace_back(sl->data[i] != nullptr ? sl->data[i] : "");
            }
        }
        const int32_t n_opts = static_cast<int>(opts.size());
        if (current < 0) { current = 0; }
        if (n_opts > 0 && current >= n_opts) { current = n_opts - 1; }
        const char* const cur_label = n_opts > 0 ? opts[current].c_str() : "";

        /* Layout — same height as button */
        UiCellState& cell = cur_cell();
        AimlUIFont* const f  = active_font();
        const float32_t fh  = f != nullptr ? f->line_height : lp(cur_style().font_size);
        const float32_t ph  = lp(cur_style().padding_v);
        const float32_t auto_h = fh + ph * 2;
        UiScissor scissor{};
        WidgetRect wr = apply_widget_layout(cell.x, cell.y + cell.cursor_y,
                                             cell.w, 0, auto_h, scissor);
        const float32_t bx = wr.x;
        const float32_t by = wr.y;
        const float32_t bw = wr.w;
        const float32_t bh = wr.h;
        cell_advance(cell.w, bh, nullptr, nullptr);

        bool open = (g_ui->focused == wid);
        /* The header lies outside its own popup, so its own shield must not hide it. */
        const bool hot  = (g_ui->shield_owner == wid)
                    ? point_in_rect(g_ui->mouse_x, g_ui->mouse_y, bx, by, bw, bh)
                    : widget_hot(wid, bx, by, bw, bh);
        if (hot) { g_ui->hot = wid; }

        /* Toggle open/closed on header click */
        if (hot && g_ui->mouse_released) {
            LOG_DEBUG(std::string("[SPINBOX] id=") + id + " hot+released -> toggle open=" + std::to_string(open) + "->" + std::to_string(!open));
            g_ui->focused = open ? 0 : wid;
            open = !open;
        }

        /* Draw header */
        if (scissor[2] > 0) { push_scissor_cmd(scissor); }
        const int32_t bg = hot ? cur_style().hover_color
                         : (open ? cur_style().active_color : cur_style().bg_color);
        draw_widget_rect(bx, by, bw, bh, bg, cur_style().border_color,
                         lp(cur_style().border_width), lp(cur_style().corner_radius));
        draw_label_in_rect(cur_label, bx + lp(4.0F), by, bw - lp(24.0F), bh, cur_style().color);
        /* Arrow "v" at right edge */
        const uint32_t fg_rgba = style_rgba(cur_style().color, cur_style().opacity);
        if (f != nullptr) { push_text(f, "v", bx + bw - lp(16.0F),
                         by + (bh - f->line_height) * 0.5F, lp(20.0F), fg_rgba); }
        if (scissor[2] > 0) { const UiScissor cl{}; push_scissor_cmd(cl); }

        /* Handle popup hit-testing + defer drawing to ui_end() (renders on top of all widgets) */
        if (open && n_opts > 0) {
            const float32_t row_h     = bh;
            /* Limit visible rows so popup fits in window */
            int32_t   max_vis   = 12;
            int32_t   win_rows  = static_cast<int>((static_cast<float>(g_ui->win_h) / row_h)) - 1;
            if (win_rows < 3) { win_rows = 3; }
            if (max_vis > win_rows) { max_vis = win_rows; }
            const int32_t   vis_count = (n_opts > max_vis) ? max_vis : n_opts;
            const float32_t popup_h   = row_h * static_cast<float>(vis_count);
            /* Flip upward if popup would exceed window bottom */
            float32_t popup_y   = by + bh;
            if (popup_y + popup_h > static_cast<float>(g_ui->win_h)) {
                popup_y = by - popup_h;
                if (popup_y < 0) { popup_y = 0; }
            }
            const bool  needs_sb  = (n_opts > max_vis);
            const float32_t sb_w      = needs_sb ? lp(SCROLLBAR_W) : 0.0F;

            /* Get or init scroll offset for this popup */
            float32_t& pp_scroll = g_ui->scroll_states[wid + 0x80000000U].offset_y;

            /* Clamp scroll */
            const float32_t max_scroll = fmaxf(0.0F, row_h * static_cast<float>(n_opts) - popup_h);
            if (pp_scroll > max_scroll) { pp_scroll = max_scroll; }
            if (pp_scroll < 0) { pp_scroll = 0; }

            /* Mouse wheel on popup */
            const bool over_popup = point_in_rect(g_ui->mouse_x, g_ui->mouse_y, bx, popup_y, bw, popup_h);
            if (over_popup) {
                const float32_t sd = aiml_input_mouse_scroll_y();
                if (sd != 0.0F) {
                    pp_scroll -= sd * row_h;
                    pp_scroll = fmaxf(0.0F, fminf(pp_scroll, max_scroll));
                }
            }

            /* Hit-testing: only against visible rows */
            const bool over_hdr = point_in_rect(g_ui->mouse_x, g_ui->mouse_y, bx, by, bw, bh);
            if (g_ui->mouse_pressed && !over_hdr && !over_popup) {
                g_ui->focused = 0;
                open = false;
            }
            /* Determine which rows are visible */
            const int32_t first_vis = static_cast<int>((pp_scroll / row_h));
            const float32_t row_offset = pp_scroll - static_cast<float>(first_vis) * row_h;
            for (int32_t vi = 0; vi < vis_count && open; vi++) {
                const int32_t i = first_vis + vi;
                if (i >= n_opts) { break; }
                const float32_t ry = popup_y + static_cast<float>(vi) * row_h - row_offset;
                const bool row_hot = point_in_rect(g_ui->mouse_x, g_ui->mouse_y, bx, ry, bw - sb_w, row_h);
                if (row_hot && g_ui->mouse_released) {
                    LOG_DEBUG(std::string("[SPINBOX] id=") + id + " selected item " + std::to_string(i) + " (" + opts[i] + ")");
                    current = i;
                    g_ui->focused = 0;
                    open = false;
                }
            }

            /* Scrollbar drag on popup */
            if (needs_sb && open) {
                const uint32_t sb_id = wid + 0x80000001U;
                const float32_t sb_x = bx + bw - sb_w;
                const bool sb_hot = point_in_rect(g_ui->mouse_x, g_ui->mouse_y, sb_x, popup_y, sb_w, popup_h);
                if (sb_hot && g_ui->mouse_pressed) { g_ui->active_w = sb_id; }
                if (g_ui->active_w == sb_id && g_ui->mouse_down) {
                    const float32_t visible_frac = fminf(1.0F, static_cast<float>(vis_count) / static_cast<float>(n_opts));
                    const float32_t thumb_h = fmaxf(lp(20.0F), popup_h * visible_frac);
                    float32_t rel = (g_ui->mouse_y - popup_y - thumb_h * 0.5F) / (popup_h - thumb_h);
                    rel = fmaxf(0.0F, fminf(1.0F, rel));
                    pp_scroll = rel * max_scroll;
                }
            }

            /* Store for deferred rendering in ui_end() — and shield that rect next frame */
            if (open) {
                g_ui->shield_next = true;
                g_ui->shield_owner = wid;
                g_ui->shield_x = bx; g_ui->shield_y = popup_y;
                g_ui->shield_w = bw; g_ui->shield_h = popup_h;
                auto& pp    = g_ui->pending_popup;
                pp.active   = true;
                pp.bx       = bx; pp.by = by; pp.bw = bw; pp.row_h = row_h;
                pp.n_opts   = n_opts; pp.current = current;
                pp.opts     = opts;
                pp.style    = cur_style();
                pp.font     = active_font();
                pp.scroll_offset = pp_scroll;
                pp.max_visible   = max_vis;
            }
        }

        if (st != nullptr) { g_ui->style_stack.pop_back(); }
        ret_val = current;
    }
    return ret_val;
}

/* ── Value widgets ────────────────────────────────────────────────────────── */

float32_t aiml_ui_slider(const char* id, float32_t value, float32_t mn, float32_t mx, void* preset) {
    float32_t ret_val = value;
    if (id != nullptr && !g_ui->cell_stack.empty()) {
        AimlUISliderStyle* const st = static_cast<AimlUISliderStyle*>(preset);
        if (st != nullptr) { g_ui->style_stack.push_back(st->base); }
        const uint32_t wid = fnv1a(id);
        UiCellState& cell = cur_cell();
        const float32_t auto_h = lp(cur_style().font_size + cur_style().padding_v * 2);

        UiScissor scissor{};
        WidgetRect wr = apply_widget_layout(cell.x, cell.y + cell.cursor_y,
                                             cell.w, auto_h, auto_h, scissor);
        const float32_t x = wr.x;
        const float32_t y = wr.y;
        const float32_t w = wr.w;
        const float32_t h = wr.h;
        cell_advance(cell.w, h, nullptr, nullptr);

        if (scissor[2] > 0) { push_scissor_cmd(scissor); }

        const bool hot = widget_hot(wid, x, y, w, h);
        if (hot) { g_ui->hot = wid; }
        if (hot && g_ui->mouse_pressed)  { g_ui->active_w = wid; }

        if (g_ui->active_w == wid && g_ui->mouse_down) {
            const float32_t t = (g_ui->mouse_x - x) / w;
            value = mn + t * (mx - mn);
            if (value < mn) { value = mn; }
            if (value > mx) { value = mx; }
        }

        /* Track — textured or pill-shaped SDF */
        const GLuint track_tex = (st != nullptr) ? st->track_tex : 0;
        const int32_t    track_tw  = (st != nullptr) ? st->track_w   : 0;
        const int32_t    track_th  = (st != nullptr) ? st->track_h   : 0;
        float32_t track_h{};
        float32_t track_y{};
        if (track_tex != 0 && track_th > 0) {
            const float32_t aspect = static_cast<float>(track_tw) / static_cast<float>(track_th);
            track_h = h * 0.55F;
            const float32_t tw = track_h * aspect;
            (void)tw;
            track_y = y + (h - track_h) * 0.5F;
            push_quad(x, track_y, w, track_h, 0, 0, 1, 1,
                      0xFFFFFFFFU, track_tex, 1,
                      0.0F, 0.0F, 0, false);
        } else {
            track_h = h * 0.2F;
            const float32_t track_r = track_h * 0.5F;
            track_y = y + h * 0.4F;
            draw_widget_rect(x, track_y, w, track_h,
                             cur_style().border_color, static_cast<int32_t>(0x00000000), 0.0F, track_r);
        }
        /* Thumb — textured sprite or rounded rect */
        const GLuint thumb_tex = st != nullptr ? st->thumb_tex : 0;
        const int32_t    thumb_tw  = st != nullptr ? st->thumb_w   : 0;
        const int32_t    thumb_th  = st != nullptr ? st->thumb_h   : 0;
        const float32_t fval = (mx > mn) ? (value - mn) / (mx - mn) : 0.0F;
        const float32_t thumb_h = h * 0.85F;
        const float32_t thumb_w = (thumb_tex != 0 && thumb_th > 0)
                        ? thumb_h * (static_cast<float>(thumb_tw) / static_cast<float>(thumb_th))
                        : h * 0.7F;
        const float32_t tx = x + fval * (w - thumb_w);
        const float32_t ty = y + (h - thumb_h) * 0.5F;
        if (thumb_tex != 0) {
            const uint32_t tint = (hot || g_ui->active_w == wid) ? 0xFFFFFFFFU : 0xCCCCCCFFU;
            push_quad(tx, ty, thumb_w, thumb_h, 0, 0, 1, 1,
                      tint, thumb_tex, 1,
                      0.0F, 0.0F, 0, false);
        } else {
            const int32_t thumb_col = (hot || g_ui->active_w == wid)
                                ? cur_style().hover_color : cur_style().active_color;
            draw_widget_rect(tx, ty, thumb_w, thumb_h,
                             thumb_col, cur_style().border_color,
                             lp(cur_style().border_width), lp(cur_style().corner_radius));
        }
        if (scissor[2] > 0) {
            const UiScissor clear{};
            push_scissor_cmd(clear);
        }
        if (st != nullptr) { g_ui->style_stack.pop_back(); }
        ret_val = value;
    }
    return ret_val;
}

int32_t aiml_ui_slider_int(const char* id, int32_t value, int32_t mn, int32_t mx, void* preset) {
    return static_cast<int32_t>(aiml_ui_slider(id, static_cast<float>(value), static_cast<float>(mn), static_cast<float>(mx), preset));
}

int32_t aiml_ui_cell_hovered(void) {
    int32_t ret_val = 0;
    if (g_ui != nullptr && !g_ui->cell_stack.empty()) {
        const UiCellState& cell = cur_cell();
        const bool hot = g_ui->mouse_x >= cell.x && g_ui->mouse_x <= (cell.x + cell.w) &&
                         g_ui->mouse_y >= cell.y && g_ui->mouse_y <= (cell.y + cell.h);
        ret_val = hot ? 1 : 0;
    }
    return ret_val;
}

float32_t aiml_ui_drag_f32(const char* id, float32_t value, float32_t speed, void* preset) {
    float32_t ret_val{};
    if (id == nullptr || g_ui->cell_stack.empty()) {
        ret_val = value;
    } else {
        AimlUISliderStyle* const st = static_cast<AimlUISliderStyle*>(preset);
        if (st != nullptr) { g_ui->style_stack.push_back(st->base); }
        const uint32_t wid = fnv1a(id);
        UiCellState& cell = cur_cell();
        const float32_t auto_h = lp(cur_style().font_size + cur_style().padding_v * 2);

        UiScissor scissor{};
        WidgetRect wr = apply_widget_layout(cell.x, cell.y + cell.cursor_y,
                                             cell.w, auto_h, auto_h, scissor);
        const float32_t x = wr.x;
        const float32_t y = wr.y;
        const float32_t w = wr.w;
        const float32_t h = wr.h;
        cell_advance(cell.w, h, nullptr, nullptr);

        const bool hot = widget_hot(wid, x, y, w, h);
        if (hot) { g_ui->hot = wid; }
        if (hot && g_ui->mouse_pressed) { g_ui->active_w = wid; }
        if (g_ui->active_w == wid && g_ui->mouse_down) {
            const float32_t dx = aiml_input_mouse_delta_x();
            value += dx * speed;
        }

        if (scissor[2] > 0) { push_scissor_cmd(scissor); }
        const int32_t bg = (g_ui->active_w == wid) ? cur_style().active_color : cur_style().bg_color;
        draw_filled_rect(x, y, w, h, bg);
        char buf[64]{}; aiml::rt::text_write(buf, 64, "%.3f", value);
        draw_label_in_rect(buf, x, y, w, h, cur_style().color);
        if (scissor[2] > 0) {
            const UiScissor clear{};
            push_scissor_cmd(clear);
        }
        if (st != nullptr) { g_ui->style_stack.pop_back(); }
        ret_val = value;
    }
    return ret_val;
}

/* ── Visualization ────────────────────────────────────────────────────────── */

void aiml_ui_progress_bar(float32_t value, void* preset) {
    aiml_ui_progress_bar_colored(value, static_cast<int32_t>(0x44BB44FF), static_cast<int32_t>(0x223322FF), preset);
}

void aiml_ui_progress_bar_colored(float32_t value, int32_t fg, int32_t bg, void* preset) {
    if (!g_ui->cell_stack.empty()) {
        AimlUIProgressStyle* const st = static_cast<AimlUIProgressStyle*>(preset);
        if (st != nullptr) { g_ui->style_stack.push_back(st->base); }
        UiCellState& cell = cur_cell();
        const float32_t auto_h = lp(cur_style().font_size);

        UiScissor scissor{};
        WidgetRect wr = apply_widget_layout(cell.x, cell.y + cell.cursor_y,
                                             cell.w, 0, auto_h, scissor);
        const float32_t pad = lp(4.0F);
        const float32_t x = wr.x + pad;
        const float32_t y = wr.y;
        const float32_t w = wr.w - pad * 2.0F;
        const float32_t h = wr.h;
        cell_advance(cell.w, h, nullptr, nullptr);

        if (value < 0) { value = 0; } if (value > 1) { value = 1; }
        const float32_t bar_r = h * 0.5F;  /* pill-shaped background */

        if (scissor[2] > 0) { push_scissor_cmd(scissor); }

        /* Background */
        if (st != nullptr && st->bg_tex != 0) {
            push_quad(x, y, w, h, 0, 0, 1, 1, 0xFFFFFFFFU, st->bg_tex, 1, 0.0F, 0.0F, 0, false);
        } else {
            draw_widget_rect(x, y, w, h, bg, cur_style().border_color,
                             lp(cur_style().border_width), bar_r);
        }
        /* Fill */
        if (value > 0.0F) {
            if (st != nullptr && st->fill_tex != 0) {
                push_quad(x, y, w * value, h, 0, 0, value, 1, 0xFFFFFFFFU, st->fill_tex, 1, 0.0F, 0.0F, 0, false);
            } else {
                draw_filled_rect(x, y, w * value, h, fg);
            }
        }

        if (scissor[2] > 0) {
            const UiScissor clear{};
            push_scissor_cmd(clear);
        }
        if (st != nullptr) { g_ui->style_stack.pop_back(); }
    }
}

void aiml_ui_image(void* tex) {
    if (tex != nullptr && !g_ui->cell_stack.empty()) {
        AimlGLTexture* const t = static_cast<AimlGLTexture*>(tex);
        UiCellState& cell = cur_cell();
        /* Aspect-ratio preserve */
        const float32_t cw = cell.w;
        const float32_t ch = cell.h - cell.cursor_y;
        const float32_t aspect = (t->height > 0) ? static_cast<float>(t->width) / static_cast<float>(t->height) : 1.0F;
        float32_t iw{};
        float32_t ih{};
        if (cw / ch > aspect) { ih = ch; iw = ih * aspect; }
        else                  { iw = cw; ih = iw / aspect; }
        const float32_t ix = cell.x + (cw - iw) * 0.5F;
        const float32_t iy = cell.y + cell.cursor_y;
        cell_advance(iw, ih, nullptr, nullptr);
        push_quad(ix, iy, iw, ih, 0, 0, 1, 1, 0xFFFFFFFFU, t->id, 1);
    }
}

void aiml_ui_image_sized(void* tex, float32_t w, float32_t h) {
    if (tex != nullptr && !g_ui->cell_stack.empty()) {
        AimlGLTexture* const t = static_cast<AimlGLTexture*>(tex);
        const float32_t pw = lp(w);
        const float32_t ph = lp(h);
        float32_t ix{};
        float32_t iy{};
        cell_advance(pw, ph, &ix, &iy);
        push_quad(ix, iy, pw, ph, 0, 0, 1, 1, 0xFFFFFFFFU, t->id, 1);
    }
}

void aiml_ui_rect(int32_t color) {
    if (!g_ui->cell_stack.empty()) {
        UiCellState& cell = cur_cell();
        const float32_t h = cell.h - cell.cursor_y;
        draw_filled_rect(cell.x, cell.y + cell.cursor_y, cell.w, h, color);
        cell.cursor_y += h;
    }
}

void aiml_ui_rect_rounded(int32_t color, float32_t radius, void* preset) {
    if (!g_ui->cell_stack.empty()) {
        AimlUIPanelStyle* const st = static_cast<AimlUIPanelStyle*>(preset);
        if (st != nullptr) { g_ui->style_stack.push_back(st->base); }
        UiCellState& cell = cur_cell();
        const float32_t cell_h_avail = cell.h - cell.cursor_y;

        UiScissor scissor{};
        WidgetRect wr = apply_widget_layout(cell.x, cell.y + cell.cursor_y,
                                             cell.w, cell_h_avail, cell_h_avail, scissor);
        const float32_t r = lp(radius);

        if (scissor[2] > 0) { push_scissor_cmd(scissor); }

        if (st != nullptr && st->bg_tex != 0) {
            push_quad(wr.x, wr.y, wr.w, wr.h,
                      0, 0, 1, 1, 0xFFFFFFFFU, st->bg_tex, 1, 0.0F, 0.0F, 0, false);
        } else {
            draw_widget_rect(wr.x, wr.y, wr.w, wr.h,
                             color, cur_style().border_color,
                             lp(cur_style().border_width), r);
        }

        if (scissor[2] > 0) {
            const UiScissor clear{};
            push_scissor_cmd(clear);
        }

        cell.cursor_y += cell_h_avail;
        if (st != nullptr) { g_ui->style_stack.pop_back(); }
    }
}

void aiml_ui_separator(void) {
    if (!g_ui->cell_stack.empty()) {
        UiCellState& cell = cur_cell();
        const float32_t h = lp(1.0F);
        /* Use border_color if opaque enough, else fall back to a visible default */
        int32_t col = cur_style().border_color;
        if ((col & 0xFF) < 32) { col = static_cast<int32_t>(0x6666AAFF); }
        draw_filled_rect(cell.x, cell.y + cell.cursor_y, cell.w, h, col);
        cell.cursor_y += h + lp(4.0F);
    }
}

void aiml_ui_spacer(float32_t size) {
    if (!g_ui->cell_stack.empty()) {
        cur_cell().cursor_y += lp(size);
    }
}

void aiml_ui_same_line(void) {
    if (!g_ui->cell_stack.empty()) {
        UiCellState& cell = cur_cell();
        /* Save current x-cursor for next widget */
        cell.same_line  = true;
        /* Reuse cursor_y as x-offset for same-line placement */
        cell.cursor_y  -= (cell.prev_item_h + lp(2.0F)); /* undo last advance */
        /* Use cursor_y as right-edge x of previous item (approximate) */
    }
}

void aiml_ui_newline(void) {
    if (!g_ui->cell_stack.empty()) {
        cur_cell().cursor_y += cur_style().font_size * cur_dpi();
    }
}

/* ── Style preset factories ───────────────────────────────────────────────── */

static AimlUIStyle capture_style() {
    return g_ui != nullptr ? cur_style() : AimlUIStyle{};
}

void* aiml_ui_slider_style_new()   { auto* const s = new AimlUISliderStyle{};   s->base = capture_style(); return s; }
void* aiml_ui_button_style_new()   { auto* const s = new AimlUIButtonStyle{};   s->base = capture_style(); return s; }
void* aiml_ui_label_style_new()    { auto* const s = new AimlUILabelStyle{};    s->base = capture_style(); return s; }
void* aiml_ui_progress_style_new() { auto* const s = new AimlUIProgressStyle{}; s->base = capture_style(); return s; }
void* aiml_ui_panel_style_new()    { auto* const s = new AimlUIPanelStyle{};    s->base = capture_style(); return s; }

/* ── Slider style setters ─────────────────────────────────────────────────── */
void aiml_ui_slider_style_set_thumb(void* s, void* t)          { style_set_tex(&(static_cast<AimlUISliderStyle*>(s))->thumb_tex, &(static_cast<AimlUISliderStyle*>(s))->thumb_w, &(static_cast<AimlUISliderStyle*>(s))->thumb_h, t); }
void aiml_ui_slider_style_set_track(void* s, void* t)          { style_set_tex(&(static_cast<AimlUISliderStyle*>(s))->track_tex, &(static_cast<AimlUISliderStyle*>(s))->track_w, &(static_cast<AimlUISliderStyle*>(s))->track_h, t); }
void aiml_ui_slider_style_set_color(void* s, int32_t c)        { (static_cast<AimlUISliderStyle*>(s))->base.color = c; }
void aiml_ui_slider_style_set_bg_color(void* s, int32_t c)     { (static_cast<AimlUISliderStyle*>(s))->base.bg_color = c; }
void aiml_ui_slider_style_set_hover_color(void* s, int32_t c)  { (static_cast<AimlUISliderStyle*>(s))->base.hover_color = c; }
void aiml_ui_slider_style_set_active_color(void* s, int32_t c) { (static_cast<AimlUISliderStyle*>(s))->base.active_color = c; }
void aiml_ui_slider_style_set_border_color(void* s, int32_t c) { (static_cast<AimlUISliderStyle*>(s))->base.border_color = c; }
void aiml_ui_slider_style_set_corner_radius(void* s, float32_t r)  { (static_cast<AimlUISliderStyle*>(s))->base.corner_radius = r; }
void aiml_ui_slider_style_set_border_width(void* s, float32_t w)   { (static_cast<AimlUISliderStyle*>(s))->base.border_width = w; }
void aiml_ui_slider_style_set_font(void* s, void* f)           { (static_cast<AimlUISliderStyle*>(s))->base.font = f; }
void aiml_ui_slider_style_set_padding_x(void* s, float32_t v)      { (static_cast<AimlUISliderStyle*>(s))->base.padding_x = v; }
void aiml_ui_slider_style_set_padding_y(void* s, float32_t v)      { (static_cast<AimlUISliderStyle*>(s))->base.padding_y = v; }
void aiml_ui_slider_style_set_size_w(void* s, float32_t v)         { (static_cast<AimlUISliderStyle*>(s))->base.size_w = v; }
void aiml_ui_slider_style_set_size_h(void* s, float32_t v)         { (static_cast<AimlUISliderStyle*>(s))->base.size_h = v; }

/* ── Button style setters ─────────────────────────────────────────────────── */
void aiml_ui_button_style_set_bg(void* s, void* t)             { style_set_tex(&(static_cast<AimlUIButtonStyle*>(s))->bg_tex, &(static_cast<AimlUIButtonStyle*>(s))->bg_w, &(static_cast<AimlUIButtonStyle*>(s))->bg_h, t); }
void aiml_ui_button_style_set_hover(void* s, void* t)          { style_set_tex(&(static_cast<AimlUIButtonStyle*>(s))->hover_tex, &(static_cast<AimlUIButtonStyle*>(s))->hover_w, &(static_cast<AimlUIButtonStyle*>(s))->hover_h, t); }
void aiml_ui_button_style_set_active(void* s, void* t)         { style_set_tex(&(static_cast<AimlUIButtonStyle*>(s))->active_tex, &(static_cast<AimlUIButtonStyle*>(s))->active_w, &(static_cast<AimlUIButtonStyle*>(s))->active_h, t); }
void aiml_ui_button_style_set_color(void* s, int32_t c)        { (static_cast<AimlUIButtonStyle*>(s))->base.color = c; }
void aiml_ui_button_style_set_bg_color(void* s, int32_t c)     { (static_cast<AimlUIButtonStyle*>(s))->base.bg_color = c; }
void aiml_ui_button_style_set_hover_color(void* s, int32_t c)  { (static_cast<AimlUIButtonStyle*>(s))->base.hover_color = c; }
void aiml_ui_button_style_set_active_color(void* s, int32_t c) { (static_cast<AimlUIButtonStyle*>(s))->base.active_color = c; }
void aiml_ui_button_style_set_border_color(void* s, int32_t c) { (static_cast<AimlUIButtonStyle*>(s))->base.border_color = c; }
void aiml_ui_button_style_set_corner_radius(void* s, float32_t r)  { (static_cast<AimlUIButtonStyle*>(s))->base.corner_radius = r; }
void aiml_ui_button_style_set_border_width(void* s, float32_t w)   { (static_cast<AimlUIButtonStyle*>(s))->base.border_width = w; }
void aiml_ui_button_style_set_font(void* s, void* f)           { (static_cast<AimlUIButtonStyle*>(s))->base.font = f; }
void aiml_ui_button_style_set_padding_x(void* s, float32_t v)      { (static_cast<AimlUIButtonStyle*>(s))->base.padding_x = v; }
void aiml_ui_button_style_set_padding_y(void* s, float32_t v)      { (static_cast<AimlUIButtonStyle*>(s))->base.padding_y = v; }
void aiml_ui_button_style_set_size_w(void* s, float32_t v)         { (static_cast<AimlUIButtonStyle*>(s))->base.size_w = v; }
void aiml_ui_button_style_set_size_h(void* s, float32_t v)         { (static_cast<AimlUIButtonStyle*>(s))->base.size_h = v; }

/* ── Label style setters ──────────────────────────────────────────────────── */
void aiml_ui_label_style_set_color(void* s, int32_t c)        { (static_cast<AimlUILabelStyle*>(s))->base.color = c; }
void aiml_ui_label_style_set_bg_color(void* s, int32_t c)     { (static_cast<AimlUILabelStyle*>(s))->base.bg_color = c; }
void aiml_ui_label_style_set_hover_color(void* s, int32_t c)  { (static_cast<AimlUILabelStyle*>(s))->base.hover_color = c; }
void aiml_ui_label_style_set_active_color(void* s, int32_t c) { (static_cast<AimlUILabelStyle*>(s))->base.active_color = c; }
void aiml_ui_label_style_set_border_color(void* s, int32_t c) { (static_cast<AimlUILabelStyle*>(s))->base.border_color = c; }
void aiml_ui_label_style_set_corner_radius(void* s, float32_t r)  { (static_cast<AimlUILabelStyle*>(s))->base.corner_radius = r; }
void aiml_ui_label_style_set_border_width(void* s, float32_t w)   { (static_cast<AimlUILabelStyle*>(s))->base.border_width = w; }
void aiml_ui_label_style_set_font(void* s, void* f)           { (static_cast<AimlUILabelStyle*>(s))->base.font = f; }
void aiml_ui_label_style_set_padding_x(void* s, float32_t v)      { (static_cast<AimlUILabelStyle*>(s))->base.padding_x = v; }
void aiml_ui_label_style_set_padding_y(void* s, float32_t v)      { (static_cast<AimlUILabelStyle*>(s))->base.padding_y = v; }
void aiml_ui_label_style_set_size_w(void* s, float32_t v)         { (static_cast<AimlUILabelStyle*>(s))->base.size_w = v; }
void aiml_ui_label_style_set_size_h(void* s, float32_t v)         { (static_cast<AimlUILabelStyle*>(s))->base.size_h = v; }

/* ── Progress style setters ───────────────────────────────────────────────── */
void aiml_ui_progress_style_set_fill(void* s, void* t)          { style_set_tex(&(static_cast<AimlUIProgressStyle*>(s))->fill_tex, &(static_cast<AimlUIProgressStyle*>(s))->fill_w, &(static_cast<AimlUIProgressStyle*>(s))->fill_h, t); }
void aiml_ui_progress_style_set_bg_tex(void* s, void* t)        { style_set_tex(&(static_cast<AimlUIProgressStyle*>(s))->bg_tex, &(static_cast<AimlUIProgressStyle*>(s))->bg_w, &(static_cast<AimlUIProgressStyle*>(s))->bg_h, t); }
void aiml_ui_progress_style_set_color(void* s, int32_t c)       { (static_cast<AimlUIProgressStyle*>(s))->base.color = c; }
void aiml_ui_progress_style_set_bg_color(void* s, int32_t c)    { (static_cast<AimlUIProgressStyle*>(s))->base.bg_color = c; }
void aiml_ui_progress_style_set_hover_color(void* s, int32_t c) { (static_cast<AimlUIProgressStyle*>(s))->base.hover_color = c; }
void aiml_ui_progress_style_set_active_color(void* s, int32_t c){ (static_cast<AimlUIProgressStyle*>(s))->base.active_color = c; }
void aiml_ui_progress_style_set_border_color(void* s, int32_t c){ (static_cast<AimlUIProgressStyle*>(s))->base.border_color = c; }
void aiml_ui_progress_style_set_corner_radius(void* s, float32_t r) { (static_cast<AimlUIProgressStyle*>(s))->base.corner_radius = r; }
void aiml_ui_progress_style_set_border_width(void* s, float32_t w)  { (static_cast<AimlUIProgressStyle*>(s))->base.border_width = w; }
void aiml_ui_progress_style_set_font(void* s, void* f)          { (static_cast<AimlUIProgressStyle*>(s))->base.font = f; }
void aiml_ui_progress_style_set_padding_x(void* s, float32_t v)     { (static_cast<AimlUIProgressStyle*>(s))->base.padding_x = v; }
void aiml_ui_progress_style_set_padding_y(void* s, float32_t v)     { (static_cast<AimlUIProgressStyle*>(s))->base.padding_y = v; }
void aiml_ui_progress_style_set_size_w(void* s, float32_t v)        { (static_cast<AimlUIProgressStyle*>(s))->base.size_w = v; }
void aiml_ui_progress_style_set_size_h(void* s, float32_t v)        { (static_cast<AimlUIProgressStyle*>(s))->base.size_h = v; }

/* ── Panel style setters ──────────────────────────────────────────────────── */
void aiml_ui_panel_style_set_bg_tex(void* s, void* t)          { style_set_tex(&(static_cast<AimlUIPanelStyle*>(s))->bg_tex, &(static_cast<AimlUIPanelStyle*>(s))->bg_w, &(static_cast<AimlUIPanelStyle*>(s))->bg_h, t); }
void aiml_ui_panel_style_set_color(void* s, int32_t c)         { (static_cast<AimlUIPanelStyle*>(s))->base.color = c; }
void aiml_ui_panel_style_set_bg_color(void* s, int32_t c)      { (static_cast<AimlUIPanelStyle*>(s))->base.bg_color = c; }
void aiml_ui_panel_style_set_hover_color(void* s, int32_t c)   { (static_cast<AimlUIPanelStyle*>(s))->base.hover_color = c; }
void aiml_ui_panel_style_set_active_color(void* s, int32_t c)  { (static_cast<AimlUIPanelStyle*>(s))->base.active_color = c; }
void aiml_ui_panel_style_set_border_color(void* s, int32_t c)  { (static_cast<AimlUIPanelStyle*>(s))->base.border_color = c; }
void aiml_ui_panel_style_set_corner_radius(void* s, float32_t r)   { (static_cast<AimlUIPanelStyle*>(s))->base.corner_radius = r; }
void aiml_ui_panel_style_set_border_width(void* s, float32_t w)    { (static_cast<AimlUIPanelStyle*>(s))->base.border_width = w; }
void aiml_ui_panel_style_set_font(void* s, void* f)            { (static_cast<AimlUIPanelStyle*>(s))->base.font = f; }
void aiml_ui_panel_style_set_padding_x(void* s, float32_t v)       { (static_cast<AimlUIPanelStyle*>(s))->base.padding_x = v; }
void aiml_ui_panel_style_set_padding_y(void* s, float32_t v)       { (static_cast<AimlUIPanelStyle*>(s))->base.padding_y = v; }
void aiml_ui_panel_style_set_size_w(void* s, float32_t v)          { (static_cast<AimlUIPanelStyle*>(s))->base.size_w = v; }
void aiml_ui_panel_style_set_size_h(void* s, float32_t v)          { (static_cast<AimlUIPanelStyle*>(s))->base.size_h = v; }

/* ── Style ────────────────────────────────────────────────────────────────── */

void aiml_ui_push_style(void* style_ptr) {
    if (style_ptr != nullptr) {
        if (g_ui == nullptr) { aiml_ui_init(); }
        AimlUIStyle* const s = static_cast<AimlUIStyle*>(style_ptr);
        g_ui->style_stack.push_back(*s);
    }
}

void aiml_ui_pop_style(void) {
    if (g_ui != nullptr) {
        if (g_ui->style_stack.size() > 1) { g_ui->style_stack.pop_back(); }
    }
}

void aiml_ui_set_default_style(void* style_ptr) {
    if (style_ptr != nullptr && g_ui != nullptr) {
        g_ui->style_stack[0] = *static_cast<AimlUIStyle*>(style_ptr);
    }
}

void aiml_ui_copy_current_style(void* out) {
    if (out != nullptr) {
        if (g_ui == nullptr) { aiml_ui_init(); }
        *static_cast<AimlUIStyle*>(out) = g_ui->style_stack.back();
    }
}

/* ── Font ─────────────────────────────────────────────────────────────────── */

void* aiml_ui_load_font(void* path_ptr, float32_t size) {
    if (path_ptr == nullptr) { return nullptr; }
    const char* const path = static_cast<const char*>(path_ptr);
    FILE* const f = aiml::rt::file_open(path, "rb");
    if (f == nullptr) { aiml::rt::err_print("[ui] load_font: cannot open %s\n", path); return nullptr; }
    const intptr_t len = (aiml::rt::file_seek(f, 0, SEEK_END) == 0) ? aiml::rt::file_tell(f) : -1;
    bool rewound = len > 0 && len <= INT32_MAX;
    if (rewound) { rewound = aiml::rt::file_seek(f, 0, SEEK_SET) == 0; }
    if (!rewound) {
        static_cast<void>(aiml::rt::file_close(f)); aiml::rt::err_print("[ui] load_font: cannot read %s\n", path); return nullptr;
    }
    const int32_t sz = static_cast<int32_t>(len);
    unsigned char* const data = static_cast<unsigned char*>(aiml::rt::mem_alloc(static_cast<size_t>(sz)));
    if (data == nullptr) { static_cast<void>(aiml::rt::file_close(f)); return nullptr; }
    const size_t got = aiml::rt::file_read(data, 1, static_cast<size_t>(sz), f); static_cast<void>(aiml::rt::file_close(f));
    if (got != static_cast<size_t>(sz)) {
        aiml::rt::mem_release(data); aiml::rt::err_print("[ui] load_font: cannot read %s\n", path); return nullptr;
    }
    AimlUIFont* const font = bake_font(data, sz, size * cur_dpi());
    aiml::rt::mem_release(data);
    return font;
}

void* aiml_ui_load_font_default(float32_t size) {
    /* Try common system TTF paths */
    const char* candidates[] = {
        "/usr/share/fonts/truetype/liberation/LiberationMono-Regular.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf",
        "/usr/share/fonts/truetype/ubuntu/UbuntuMono-R.ttf",
        "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
        "/System/Library/Fonts/Monaco.ttf",
        "C:/Windows/Fonts/consola.ttf",
        nullptr
    };
    void* ret_val{};
    bool ret_found = false;
    for (int32_t i = 0; candidates[i] != nullptr; i++) {
        FILE* const f = aiml::rt::file_open(candidates[i], "rb");
        if (f == nullptr) { continue; }
        const intptr_t len = (aiml::rt::file_seek(f, 0, SEEK_END) == 0) ? aiml::rt::file_tell(f) : -1;
        bool rewound = len > 0 && len <= INT32_MAX;
        if (rewound) { rewound = aiml::rt::file_seek(f, 0, SEEK_SET) == 0; }
        if (!rewound) { static_cast<void>(aiml::rt::file_close(f)); continue; }
        const int32_t sz = static_cast<int32_t>(len);
        unsigned char* const data = static_cast<unsigned char*>(aiml_xmalloc(static_cast<size_t>(sz)));
        const size_t got = aiml::rt::file_read(data, 1, static_cast<size_t>(sz), f); static_cast<void>(aiml::rt::file_close(f));
        if (got != static_cast<size_t>(sz)) { aiml::rt::mem_release(data); continue; }
        AimlUIFont* const font = bake_font(data, sz, size);
        aiml::rt::mem_release(data);
        if (font != nullptr) { ret_val = font; ret_found = true; break; }
    }
    if (!ret_found) {
        aiml::rt::err_print("[ui] load_font_default: no system font found\n");
        ret_val = nullptr;
    }
    return ret_val;
}

/* Bake a new font at a different size from an existing font's TTF data. */
void* aiml_ui_bake_font_for_size(void* base_font, float32_t size_px) {
    void* ret_val = nullptr;
    if (base_font != nullptr && !(size_px <= 0.0F)) {
        AimlUIFont* const base = static_cast<AimlUIFont*>(base_font);
        if (!(base->ttf_data == nullptr) && !(base->ttf_size <= 0)) {
            ret_val = bake_font(base->ttf_data, base->ttf_size, size_px);
        }
    }
    return ret_val;
}

/* Free a font previously created by bake_font / aiml_ui_bake_font_for_size. */
void aiml_ui_free_font(void* font) {
    if (font != nullptr) {
        AimlUIFont* const f = static_cast<AimlUIFont*>(font);
        if (f->ttf_data != nullptr) { aiml::rt::mem_release(f->ttf_data); f->ttf_data = nullptr; }
        if (f->atlas_tex != 0) { glDeleteTextures(1, &f->atlas_tex); f->atlas_tex = 0; }
        delete f;
    }
}

void aiml_ui_set_default_font(void* font) {
    if (g_ui == nullptr) { aiml_ui_init(); }
    g_ui->default_font = static_cast<AimlUIFont*>(font);
    /* Also update style stack default */
    if (!g_ui->style_stack.empty()) { g_ui->style_stack[0].font = font; }
}

/* ── Notebook / Tab widget ────────────────────────────────────────────────── */

int32_t aiml_ui_begin_notebook(const char* id) {
    int32_t ret_val = 0;
    if (id != nullptr && g_ui != nullptr && !g_ui->cell_stack.empty()) {

        const uint32_t nid = fnv1a(id);
        auto& nb = g_ui->notebook_states[nid];
        g_ui->cur_notebook_id = nid;
        nb.tab_count  = 0;
        nb.cur_labels.clear();
        nb.remove_clicked = false;

        /* Render tab bar from PREVIOUS frame's labels */
        if (!nb.labels.empty()) {
            AimlUIFont* const f = active_font();
            const float32_t fh = f != nullptr ? f->line_height : lp(cur_style().font_size);
            const float32_t ph = lp(cur_style().padding_v);
            const float32_t tab_h = fh + ph * 2;
            const float32_t px = lp(cur_style().padding_h);
            UiCellState& cell = cur_cell();
            float32_t cx = cell.x;
            const float32_t cy = cell.y + cell.cursor_y;

            for (int32_t i = 0; i < static_cast<int>(nb.labels.size()); i++) {
                const float32_t tw = f != nullptr ? text_width(f, nb.labels[i].c_str()) : 60.0F;
                const float32_t tab_w = tw + px * 2;
                const bool is_active = (i == nb.active_tab);
                const uint32_t tid = fnv1a(nb.labels[i].c_str()) ^ nid;
                const bool hot = widget_hot(tid, cx, cy, tab_w, tab_h);
                if (hot && g_ui->mouse_released) { nb.active_tab = i; }

                int32_t bg{};
                if (is_active)  { bg = cur_style().active_color; }
                else if (hot)   { bg = cur_style().hover_color; }
                else            { bg = cur_style().bg_color; }
                draw_widget_rect(cx, cy, tab_w, tab_h, bg,
                                 cur_style().border_color,
                                 lp(cur_style().border_width),
                                 lp(cur_style().corner_radius));
                draw_label_in_rect(nb.labels[i].c_str(), cx, cy, tab_w, tab_h,
                                   cur_style().color);
                cx += tab_w + lp(2.0F);
            }

            /* "−" remove button at the end of the tab bar (same height as tabs) */
            {
                const float32_t minus_w = tab_h;  /* square button */
                const uint32_t rm_wid = nid ^ 0xDEAD;
                const bool rm_hot = widget_hot(rm_wid, cx, cy, minus_w, tab_h);
                if (rm_hot) { g_ui->hot = rm_wid; }
                if (rm_hot && g_ui->mouse_pressed) { g_ui->active_w = rm_wid; }
                const bool rm_active = (g_ui->active_w == rm_wid && rm_hot);
                const bool rm_hover  = rm_hot && !rm_active;
                int32_t rm_bg{};
                if (rm_active)     { rm_bg = static_cast<int32_t>(0xCC3333FFU); }
                else if (rm_hover) { rm_bg = static_cast<int32_t>(0x993333FFU); }
                else               { rm_bg = cur_style().bg_color; }
                draw_widget_rect(cx, cy, minus_w, tab_h, rm_bg,
                                 cur_style().border_color,
                                 lp(cur_style().border_width),
                                 lp(cur_style().corner_radius));
                draw_label_in_rect("-", cx, cy, minus_w, tab_h, cur_style().color);
                if (rm_hot && g_ui->mouse_released) { nb.remove_clicked = true; }
            }

            cell.cursor_y += tab_h + lp(2.0F);
        }

        /* Clamp active tab to valid range */
        if (nb.active_tab >= static_cast<int>(nb.labels.size()) && !nb.labels.empty()) {
            nb.active_tab = static_cast<int>(nb.labels.size()) - 1;
        }
        if (nb.active_tab < 0) { nb.active_tab = 0; }

        ret_val = nb.active_tab;
    }
    return ret_val;
}

int32_t aiml_ui_notebook_tab(const char* label) {
    int32_t ret_val = 0;
    if (label != nullptr && g_ui != nullptr && !(g_ui->cur_notebook_id == 0)) {
        auto it = g_ui->notebook_states.find(g_ui->cur_notebook_id);
        if (!(it == g_ui->notebook_states.end())) {
            auto& nb = it->second;
            const int32_t idx = nb.tab_count++;
            nb.cur_labels.push_back(label);
            ret_val = (idx == nb.active_tab) ? 1 : 0;
        }
    }
    return ret_val;
}

void aiml_ui_end_notebook(void) {
    if (g_ui != nullptr && !(g_ui->cur_notebook_id == 0)) {
        auto it = g_ui->notebook_states.find(g_ui->cur_notebook_id);
        if (it != g_ui->notebook_states.end()) {
            it->second.labels = std::move(it->second.cur_labels);
        }
        g_ui->cur_notebook_id = 0;
    }
}

int32_t aiml_ui_notebook_remove_clicked(const char* id) {
    int32_t ret_val = 0;
    if (id != nullptr && g_ui != nullptr) {
        const uint32_t nid = fnv1a(id);
        auto it = g_ui->notebook_states.find(nid);
        if (!(it == g_ui->notebook_states.end())) {
            ret_val = it->second.remove_clicked ? 1 : 0;
        }
    }
    return ret_val;
}

} /* extern "C" */
