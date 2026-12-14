/* quill.c -- single-file Quill: a Vulkan editor backed by mu_quill.
 * Assembled from the src modules; src/ stays as reference until this file
 * fully replaces it.
 */

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include <hb-ft.h>
#include <hb.h>
#include <limits.h>
#include <math.h>
#include <pty.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vterm.h>
#include <vterm_keycodes.h>
#include "stb/stb_image.h"
#include "stb/stb_image_write.h"
/* quill.h -- shared types for the Quill Vulkan editor.
 * Data layout first; no LSP, no completion. Tree-sitter is the only
 * language service. */
#ifndef QUILL_H
#define QUILL_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#if defined(__linux__)
#include <malloc.h>
#endif

#include "third_party/mu_lib/mu/mu_quill.h"
#include "third_party/mu_lib/mu/mu_vm_arena.h"
#include "third_party/mu_lib/mu/mu_small_vec.h"
#include "third_party/mu_lib/mu/mu_hash_table.h"
#include "third_party/mu_lib/mu/mu_frame_allocator.h"
#include "third_party/mu_lib/mu/mu_perf.h"
#include "third_party/mu_lib/mu/mu_sort.h"

#define QUILL_MAX_LINE      8192u
#define QUILL_MAX_VISIBLE   256u
#define QUILL_MAX_SPANS     8192u
/* Glyph ring capacity. Measured worst-case usage with the diag harness across
 * 1280x800 .. 3840x2160 on sample.c, src/main.c, src/document.c and
 * src/render_vk.c is 2530 glyphs at 3840x2160 (src/main.c); 1280x800 uses 364.
 * The previous 16384 was ~6.5x the worst observed frame. 8192 keeps a 2.4x
 * margin over the worst case while still covering a full 4K viewport plus the
 * picker overlay, and halves the glyph vertex ring (3.00 -> 1.50 MiB) and the
 * DrawList glyph array (768 -> 384 KiB). emit_glyph() already drops quads past
 * the cap rather than overrunning, so an underestimate degrades instead of
 * corrupting. */
#define QUILL_MAX_GLYPHS    8192u
#define QUILL_MAX_SOLIDS    4096u
#define QUILL_TAB_WIDTH     4u
#define QUILL_ATLAS_SMALL_SIZE 1024u
#define QUILL_ATLAS_SIZE    2048u
#define QUILL_FRAMES        1u
#define QUILL_MAX_CURSORS   256u
#define QUILL_MAX_REGISTERS 128u
#define QUILL_REG_CAP       4096u
#define QUILL_PICKER_RESULTS 1024u
#define QUILL_PICKER_FILES  20000u
#define QUILL_MAX_BUFFERS   64u
/* Reusable clipboard buffer. Copy/paste stages through this instead of
 * malloc/free on every operation, so yanking or pasting does not touch the
 * heap (and therefore has no allocator latency) for any reasonably-sized
 * selection. A single copy larger than this cap falls back to one malloc. */
#define QUILL_CLIPBOARD_CAP 262144u /* 256 KiB */
/* VFX quad budget and per-mode particle cap.
 *
 * These are coupled: the old pair (MAX_VFX 4096, VFX_POOL 512) could not
 * coexist, because 11 trail modes x 512 particles = 5632 particles can be
 * alive at once while the draw list holds only 4096 quads. With several modes
 * enabled at once the list saturated and emit_vfx() silently discarded the
 * remainder, which is why multi-mode VFX looked like it was "not working" --
 * whole modes vanished, whichever happened to be rendered last.
 *
 * 256 particles per mode still covers a fast cursor sweep (a sweep of N cells
 * spawns ~N * density particles, capped at 256 per update, and they decay), and
 * 11 x 256 = 2816 fits inside 4096 with room for the 6 highlight modes.
 * The static assert below keeps the two from drifting apart again. */
#define QUILL_MAX_VFX       4096u
#define QUILL_VFX_POOL      256u

/* Cursor VFX bits. Neovide's six modes plus Quill extras. Multiple bits may
 * be enabled at once, matching Neovide's mode-list behavior. */
#define VFX_NONE       0u
#define VFX_RAILGUN    (1u << 0)
#define VFX_TORPEDO    (1u << 1)
#define VFX_PIXIEDUST  (1u << 2)
#define VFX_SONICBOOM  (1u << 3)
#define VFX_RIPPLE     (1u << 4)
#define VFX_WIREFRAME  (1u << 5)
#define VFX_COMET      (1u << 6)
#define VFX_EMBER      (1u << 7)
#define VFX_AURORA     (1u << 8)
#define VFX_GLITCH     (1u << 9)
#define VFX_PULSE      (1u << 10)
#define VFX_SNOW       (1u << 11)
#define VFX_CONFETTI   (1u << 12)
#define VFX_SPARK      (1u << 13)
#define VFX_SMOKE      (1u << 14)
#define VFX_SHOCKWAVE  (1u << 15)
#define VFX_HALO       (1u << 16)

#define VFX_TRAIL_COUNT 11u
#define VFX_HL_COUNT    6u

/* Trail + highlight quads must fit the draw list, or modes get culled. */
#if (VFX_TRAIL_COUNT * QUILL_VFX_POOL + VFX_HL_COUNT) > QUILL_MAX_VFX
#error "VFX particle pool exceeds the quad budget: modes will be silently dropped"
#endif

typedef enum QMode
{
    QMODE_NORMAL = 0,
    QMODE_INSERT,
    QMODE_VISUAL,
    QMODE_VISUAL_LINE,
    QMODE_VISUAL_BLOCK
} QMode;

/* sRGB 0xRRGGBBAA; converted to linear before upload. */
/* Overlay layer buffers, defined in quill.h next to the other caps because
 * DrawList (frame.h) is what stores them. Keep in sync with QUILL_MAX_SOLIDS /
 * QUILL_MAX_GLYPHS: an overlay is never larger than a full frame. */
#define QUILL_MAX_OVERLAY_SOLIDS 1024u
#define QUILL_MAX_OVERLAY_GLYPHS 8192u

typedef struct QuillTheme
{
    uint32_t bg, fg, gutter_bg, gutter_fg, line_hl, selection, search, cursor;
    uint32_t status_bg, status_fg, accent;
    uint32_t syntax[16];
} QuillTheme;

enum
{
    QC_DEFAULT = 0, QC_KEYWORD, QC_FUNCTION, QC_STRING, QC_COMMENT,
    QC_NUMBER, QC_TYPE, QC_VARIABLE, QC_OPERATOR, QC_PUNCTUATION,
    QC_PROPERTY, QC_CONSTANT, QC_ATTRIBUTE, QC_LABEL, QC_ESCAPE, QC_ERROR
};

/* Active palette; loadable at runtime via theme.h (defaults to Noir). */
extern QuillTheme QUILL_THEME;

static inline float quill_srgb_to_linear(float c)
{
    /* Avoid a libm dependency: pow(x, 2.4) is x^2 * x^(2/5), computed by
     * Newton iterations for the fifth root. */
    float x, z, y;
    int i;
    if (c <= 0.0f) return 0.0f;
    if (c >= 1.0f) return 1.0f;
    if (c <= 0.04045f) return c / 12.92f;
    x = (c + 0.055f) / 1.055f;
    z = x * x;
    y = 1.0f - 0.5f * (1.0f - x);
    for (i = 0; i < 8; ++i)
    {
        float y2 = y * y;
        y = (4.0f * y + z / (y2 * y2)) / 5.0f;
    }
    return z * y;
}

static inline void quill_color_linear(uint32_t rgba, float out[4])
{
    out[0] = quill_srgb_to_linear((float)((rgba >> 24) & 255u) / 255.0f);
    out[1] = quill_srgb_to_linear((float)((rgba >> 16) & 255u) / 255.0f);
    out[2] = quill_srgb_to_linear((float)((rgba >> 8) & 255u) / 255.0f);
    out[3] = (float)(rgba & 255u) / 255.0f;
}

static inline float quill_fabsf(float x) { return x < 0.0f ? -x : x; }

static inline float quill_floorf(float x)
{
    long i = (long)x;
    if (x < 0.0f && (float)i != x) return (float)(i - 1);
    return (float)i;
}

static inline float quill_ceilf(float x)
{
    long i = (long)x;
    if (x > 0.0f && (float)i != x) return (float)(i + 1);
    return (float)i;
}

static inline float quill_roundf(float x)
{
    return x >= 0.0f ? quill_floorf(x + 0.5f) : quill_ceilf(x - 0.5f);
}

static inline float quill_sqrtf(float x)
{
    float reduced, y;
    int i;
    if (x <= 0.0f) return 0.0f;
    /* Range-reduce to [1,4) by factors of four, then Newton on sqrt. */
    reduced = x;
    y = x;
    while (y >= 4.0f) { y *= 0.25f; reduced *= 0.25f; }
    while (y < 1.0f) { y *= 4.0f; reduced *= 4.0f; }
    y = 0.5f * (1.0f + y);
    for (i = 0; i < 7; ++i) y = 0.5f * (y + reduced / y);
    while (x >= 4.0f) { y *= 2.0f; x *= 0.25f; }
    while (x < 1.0f) { y *= 0.5f; x *= 4.0f; }
    return y;
}

/* Return free heap pages to the OS after initialization-heavy phases. */
static inline void quill_trim_allocator(void)
{
#if defined(__linux__)
    mallopt(M_TRIM_THRESHOLD, 64 * 1024);
    mallopt(M_TOP_PAD, 0);
    (void)malloc_trim(0);
#endif
}

/* UTF-8 helpers: offsets are byte offsets. */
static inline uint32_t quill_utf8_next(const uint8_t* s, uint32_t len, uint32_t i)
{
    uint32_t n = 1u;
    if (i >= len) return len;
    if ((s[i] & 0xE0u) == 0xC0u) n = 2u;
    else if ((s[i] & 0xF0u) == 0xE0u) n = 3u;
    else if ((s[i] & 0xF8u) == 0xF0u) n = 4u;
    return i + n <= len ? i + n : len;
}

static inline uint32_t quill_utf8_prev(const uint8_t* s, uint32_t len, uint32_t i)
{
    if (i == 0u || i > len) return 0u;
    --i;
    while (i > 0u && (s[i] & 0xC0u) == 0x80u)
        --i;
    return i;
}

static inline float quill_cosf(float x)
{
    /* Small cosine approximation for cursor blink; avoid libm. */
    const float TWO_PI = 6.28318530718f;
    float x2;
    if (x > 3.14159265f) x -= TWO_PI;
    if (x < -3.14159265f) x += TWO_PI;
    if (x > 1.57079633f) return -quill_cosf(x - 3.14159265f);
    if (x < -1.57079633f) return -quill_cosf(x + 3.14159265f);
    x2 = x * x;
    return 1.0f + x2 * (-0.5f + x2 * (1.0f / 24.0f + x2 * (-1.0f / 720.0f + x2 * (1.0f / 40320.0f))));
}

static inline float quill_exp_neg(float x)
{
    float r, r2, p;
    if (x <= 0.0f) return 1.0f;
    if (x > 12.0f) return 0.0f;
    r = x / 16.0f;
    r2 = r * r;
    p = 1.0f - r + r2 * 0.5f - r2 * r * (1.0f / 6.0f) + r2 * r2 * (1.0f / 24.0f) - r2 * r2 * r * (1.0f / 120.0f);
    p *= p; p *= p; p *= p; p *= p;
    return p;
}

/* Critically damped spring step used by Neovide-style motion.
 * length_ms is the approximate settling time; 0 snaps. */
static inline void quill_spring_step(float* x, float* v, float target,
                                     float dt, float length_ms)
{
    float omega, e, delta, temp;
    if (length_ms <= 0.0f || dt <= 0.0f)
    {
        *x = target;
        *v = 0.0f;
        return;
    }
    if (dt > 0.05f) dt = 0.05f;
    omega = 6.28318530718f / (length_ms * 0.001f);
    e = quill_exp_neg(omega * dt);
    delta = *x - target;
    temp = (*v + omega * delta) * dt;
    *x = target + (delta + temp) * e;
    *v = (*v - omega * temp) * e;
}

#endif /* QUILL_H */
#ifndef QUILL_CONFIG_H
#define QUILL_CONFIG_H


typedef enum MotionStyle { MOTION_EASE = 0, MOTION_LINEAR, MOTION_INSTANT } MotionStyle;
typedef enum BackgroundFit { BG_FIT_COVER = 0, BG_FIT_CONTAIN, BG_FIT_STRETCH } BackgroundFit;

#define QUILL_BG_PATH 512u

typedef struct MotionConfig
{
    MotionStyle style;
    uint32_t    scroll_ms;
    uint32_t    cursor_ms;
    uint32_t    blink_ms;
    uint32_t    picker_ms;
    uint32_t    scroll_far_lines;
    float       trail_size;
    bool        smooth_blink;
    bool        animate_insert;
    /* Faint vertical rules at each indent stop. Pure chrome, drawn behind the
     * text, so it never changes glyph or cursor geometry. */
    bool        indent_guides;
    uint32_t    vfx_modes;
    float       vfx_opacity;
    float       vfx_lifetime;
    float       vfx_highlight_lifetime;
    float       vfx_density;
    float       vfx_speed;
    float       vfx_phase;
    float       vfx_curl;
    bool        reduced_motion;
    /* Dramatic camera: pins the cursor at a lead point of the viewport and
     * springs the view toward it instead of scrolling the minimum distance to
     * keep the cursor on screen. Off by default, and the only cost when off is
     * one predictable branch per frame -- no extra draw calls, primitives or
     * allocations. lead_x/lead_y are viewport fractions (0..0.5), dramatic_ms
     * is the spring length. */
    bool        dramatic;
    float       dramatic_lead_x;
    float       dramatic_lead_y;
    uint32_t    dramatic_ms;
    /* Appearance. Defaults are the zero-cost path: no image, opacity 1. */
    char        background_image[QUILL_BG_PATH];
    BackgroundFit background_fit;
    float       editor_opacity;
    /* Wallpaper readability: 0 keeps the image untouched (the default), 1 is
     * black. Vignette darkens the screen edges on top of that. */
    float       background_dim;
    float       background_vignette;
    /* Whole-window opacity: 1 keeps the window opaque (the default). Below 1
     * the compositor blends the editor with the desktop; requires a
     * compositor that advertises PRE_MULTIPLIED (Wayland does). */
    float       window_opacity;
    /* Theme: palette file; empty keeps the built-in Noir. */
    char        theme[QUILL_BG_PATH];
    /* Session: reopen last buffers + cursor/scroll on launch. */
    bool        session_restore;
    char        session_file[QUILL_BG_PATH];
    /* Auto-save buffer when leaving Insert mode (Esc, operator, etc). */
    bool        auto_save_on_mode_change;
    /* Auto-save buffer when switching to a different buffer. */
    bool        auto_save_on_buffer_switch;
} MotionConfig;

void config_defaults(MotionConfig* cfg);
void config_load_file(MotionConfig* cfg, const char* path);

/* Path used when the user did not pass --config: a ./mu.conf or ./quill.conf
 * in the current directory, else $XDG_CONFIG_HOME/mu/mu.conf, else
 * $XDG_CONFIG_HOME/mu/quill.conf (with ~/.config standing in for an unset
 * XDG_CONFIG_HOME). Returns "mu.conf" when none exists, so a missing default
 * stays quiet. */
const char* config_default_path(void);

/* Expand a leading ~, resolve a relative path against `base_dir`, and confirm
 * the file is readable. Returns false if it cannot be resolved. */
bool config_resolve_path(const char* in, const char* base_dir, char* out, size_t cap);

#endif
#ifndef QUILL_THEME_H
#define QUILL_THEME_H


/* The active palette. Starts as the built-in Noir; a theme file
 * can override any subset of keys. Reading it costs the same as the old
 * compile-time constant, so themes add no per-frame overhead. */
extern QuillTheme QUILL_THEME;

/* Restore the built-in palette. */
void theme_reset(void);

/* Load a palette file into QUILL_THEME. Keys that are absent keep the
 * built-in default. NULL/empty path just resets to the default. Returns
 * false only if a non-empty path could not be opened. */
bool theme_load_file(const char* path);

#endif
#ifndef QUILL_SYNTAX_H
#define QUILL_SYNTAX_H

#include <tree_sitter/api.h>

typedef struct HighlightSpan
{
    uint32_t start, end;
    uint8_t  color;
    uint8_t  pad[3];
} HighlightSpan;

typedef struct Syntax Syntax;

Syntax* syntax_create_for_path(const char* path);
void syntax_destroy(Syntax* s);
void syntax_reset(Syntax* s);
const char* syntax_name(const Syntax* s);
void syntax_edit(Syntax* s, uint32_t start_byte, uint32_t old_end_byte,
                 uint32_t new_end_byte, TSPoint start_point,
                 TSPoint old_end_point, TSPoint new_end_point);
bool syntax_parse(Syntax* s, mu_quill* q);
uint32_t syntax_highlight(Syntax* s, mu_quill* q, uint32_t start_byte,
                          uint32_t end_byte, HighlightSpan* out, uint32_t cap);


typedef struct QuillSymbol
{
    uint32_t line, offset;
    char     name[128];
    uint8_t  kind; /* 1 function, 2 type, 3 method, 4 variable, 5 module */
    uint8_t  pad[3];
} QuillSymbol;

uint32_t syntax_symbols(Syntax* s, mu_quill* q, QuillSymbol* out, uint32_t cap);

#endif
#ifndef QUILL_SYNTAX_QUERIES_H
#define QUILL_SYNTAX_QUERIES_H
extern const char quill_query_c[];
extern const char quill_query_json[];
extern const char quill_query_rust[];
extern const char quill_query_python[];
extern const char quill_query_javascript[];
#endif
#ifndef QUILL_DOCUMENT_H
#define QUILL_DOCUMENT_H

#include <tree_sitter/api.h>

typedef struct Syntax Syntax;

typedef struct UndoOp
{
    uint32_t off, old_len, new_len;
    uint32_t old_pay, new_pay;
    uint32_t anchor_before, cursor_before;
    uint32_t anchor_after, cursor_after;
    uint64_t time_ms;
    uint32_t group;
} UndoOp;

typedef struct Document
{
    mu_quill        q;
    mu_vm_arena     payload;
    mu_small_vec    undo;
    mu_small_vec    redo;
    UndoOp          undo_inline[64];
    UndoOp          redo_inline[64];
    uint32_t        anchor, cursor;
    uint32_t        prefer_col;
    /* Per-buffer view state, saved/restored on buffer switch and by session
     * restore. Zero-initialized by doc_init. */
    float           view_top;
    float           scroll_x;
    char            path[512];
    bool            dirty;
    uint64_t        version;
    Syntax*         syntax;
    uint32_t        active_group;
    uint32_t        group_counter;
} Document;

bool doc_init(Document* d, size_t reserve_bytes);
void doc_destroy(Document* d);
bool doc_load_file(Document* d, const char* path);
bool doc_save_file(Document* d, const char* path);
bool doc_set_text(Document* d, const char* text, uint32_t len);

uint32_t doc_sel_start(const Document* d);
uint32_t doc_sel_end(const Document* d);
void doc_set_cursor(Document* d, uint32_t off, bool extend);
void doc_select_all(Document* d);
void doc_move_line(Document* d, int delta, bool extend);
void doc_move_col(Document* d, int delta, bool extend);
void doc_move_word(Document* d, int delta, bool extend);
void doc_home(Document* d, bool extend);
void doc_end(Document* d, bool extend);

bool doc_replace(Document* d, uint32_t off, uint32_t len,
                 const char* text, uint32_t nlen, uint64_t now_ms);
bool doc_insert(Document* d, uint32_t off, const char* text, uint32_t nlen, uint64_t now_ms);
bool doc_erase(Document* d, uint32_t off, uint32_t len, uint64_t now_ms);
bool doc_undo(Document* d);
bool doc_redo(Document* d);
void doc_begin_group(Document* d);
void doc_end_group(Document* d);

TSPoint doc_point(Document* d, uint32_t off);
void doc_attach_syntax(Document* d, Syntax* s);

#endif
#ifndef QUILL_SEARCH_H
#define QUILL_SEARCH_H


typedef struct SearchRange { uint32_t start, end; } SearchRange;

void quill_word_range(Document* d, uint32_t off, uint32_t* start, uint32_t* end);
bool quill_find(Document* d, const char* query, uint32_t from, int dir,
                uint32_t* start, uint32_t* end);
uint32_t quill_find_all(Document* d, const char* query, uint32_t start, uint32_t end,
                        SearchRange* out, uint32_t cap);
bool quill_smartcase(const char* query);

#endif
#ifndef QUILL_SELECTION_SET_H
#define QUILL_SELECTION_SET_H


typedef struct SelCursor
{
    uint32_t anchor, head, prefer_col;
    float    anim_x, anim_y;
    uint64_t anim_start;
    bool     anim_valid;
} SelCursor;

typedef struct SelectionSet
{
    SelCursor c[QUILL_MAX_CURSORS];
    uint32_t  count;
    uint32_t  primary;
} SelectionSet;

void ss_init(SelectionSet* ss);
void ss_single(SelectionSet* ss, uint32_t off);
void ss_from_doc(SelectionSet* ss, const Document* d);
void ss_sync_doc(const SelectionSet* ss, Document* d);
void ss_normalize(SelectionSet* ss);
void ss_add(SelectionSet* ss, uint32_t anchor, uint32_t head);
void ss_remove_last(SelectionSet* ss);
void ss_collapse_primary(SelectionSet* ss);
SelCursor* ss_primary(SelectionSet* ss);
const SelCursor* ss_primary_const(const SelectionSet* ss);
uint32_t ss_min(const SelCursor* c);
uint32_t ss_max(const SelCursor* c);
void ss_word_at(SelectionSet* ss, Document* d, uint32_t off);
bool ss_add_next(SelectionSet* ss, Document* d);
bool ss_add_all(SelectionSet* ss, Document* d, uint32_t range_start, uint32_t range_end);
bool ss_replace_all(SelectionSet* ss, Document* d, const char* text, uint32_t len, uint64_t now);

#endif
#ifndef QUILL_FONT_H
#define QUILL_FONT_H


typedef struct ShapedGlyph
{
    uint32_t glyph;
    uint32_t cluster;   /* original byte offset in the line */
    float    x_offset;
    float    y_offset;
    float    x_advance;
    uint16_t face;
    uint16_t pad;
} ShapedGlyph;

typedef struct AtlasEntry
{
    uint64_t key;
    uint32_t x, y, w, h;
    int16_t  left, top;
    uint16_t pad;
} AtlasEntry;

typedef struct DirtyRect
{
    uint32_t x, y, w, h;
} DirtyRect;

typedef struct FontSystem FontSystem;

FontSystem* font_create(uint32_t size_px, uint32_t scale);
void font_destroy(FontSystem* fs);
void font_set_size(FontSystem* fs, uint32_t size_px, uint32_t scale);
uint32_t font_size(const FontSystem* fs);
float font_line_height(const FontSystem* fs);
float font_baseline(const FontSystem* fs);
float font_advance(const FontSystem* fs);

/* Returns cached shaped glyphs; cluster values are original byte offsets.
 * Tabs are expanded to spaces with tab_width; the cache key includes the
 * original bytes so edits invalidate naturally. */
uint32_t font_shape_line(FontSystem* fs, const uint8_t* text, uint32_t len,
                         uint32_t tab_width, const ShapedGlyph** out);
float font_line_x_for_byte(const ShapedGlyph* g, uint32_t n, uint32_t byte);

/* Atlas access for the renderer. */
const AtlasEntry* font_atlas_get(FontSystem* fs, uint16_t face, uint32_t glyph,
                                 uint32_t phase);
uint32_t font_atlas_width(const FontSystem* fs);
uint32_t font_atlas_height(const FontSystem* fs);
const uint8_t* font_atlas_pixels(const FontSystem* fs);
uint32_t font_atlas_dirty_count(const FontSystem* fs);
const DirtyRect* font_atlas_dirty(const FontSystem* fs);
void font_atlas_clear_dirty(FontSystem* fs);
uint32_t font_atlas_generation(const FontSystem* fs);

#endif
#ifndef QUILL_MODAL_H
#define QUILL_MODAL_H


struct GLFWwindow;

typedef enum QRequest
{
    QREQ_NONE = 0,
    QREQ_PICKER_FILES, QREQ_PICKER_BUFFERS, QREQ_PICKER_GREP, QREQ_PICKER_GREP_WORD,
    QREQ_PICKER_SYMBOLS, QREQ_PICKER_PROJECT_SYMBOLS, QREQ_PICKER_RECENT,
    QREQ_PICKER_COMMANDS, QREQ_PICKER_KEYMAPS, QREQ_PICKER_HELP,
    QREQ_SEARCH_FWD, QREQ_SEARCH_REV,
    QREQ_SAVE, QREQ_QUIT, QREQ_TOGGLE_LINE_NUMBERS,
    QREQ_ZOOM_IN, QREQ_ZOOM_OUT,
    QREQ_SCROLL_CENTER, QREQ_SCROLL_TOP, QREQ_SCROLL_BOTTOM, QREQ_CYCLE_VFX,
    QREQ_TERMINAL
} QRequest;

typedef struct DotChange
{
    char     keys[256];
    uint32_t len;
    bool     recording_insert;
    bool     replaying;
} DotChange;

typedef struct ModalState
{
    QMode    mode;
    uint32_t count;
    int      op;
    int      pending;
    int      reg;
    int      case_op;
    int      last_find_char, last_find_dir, last_find_till;
    /* Motion key that terminated the last operator, kept so '.' can record and
     * replay "operator+motion" instead of a bare operator. 0 = linewise (dd/cc). */
    int      op_motion_char;
    uint32_t op_motion_count;
    uint32_t block_anchor;
    char     search[256];
    int      search_dir;
    QRequest request;
    DotChange dot;
    char     reg_data[QUILL_MAX_REGISTERS][QUILL_REG_CAP];
    uint32_t reg_len[QUILL_MAX_REGISTERS];
    bool     reg_linewise[QUILL_MAX_REGISTERS];
    struct GLFWwindow* window;
    /* Auto-save buffer when leaving Insert mode (config: auto_save_on_mode_change). */
    bool     auto_save_on_mode_change;
} ModalState;

void modal_init(ModalState* m);
bool modal_key(ModalState* m, Document* d, SelectionSet* ss, int key, int mods, uint64_t now);
bool modal_char(ModalState* m, Document* d, SelectionSet* ss, unsigned int cp, uint64_t now);
bool modal_printable(ModalState* m, Document* d, SelectionSet* ss, unsigned int cp, uint64_t now);
bool modal_wants_char(const ModalState* m);
void modal_scroll(ModalState* m, Document* d, SelectionSet* ss, int lines, uint32_t visible_rows);
const char* modal_mode_name(const ModalState* m);
void modal_search_set(ModalState* m, const char* query, int dir);
bool modal_search_next(ModalState* m, Document* d, SelectionSet* ss, int dir);
void modal_enter_insert(ModalState* m, Document* d, SelectionSet* ss, int how, uint64_t now);
void modal_escape(ModalState* m, Document* d, SelectionSet* ss);

#endif
#ifndef QUILL_FRAME_H
#define QUILL_FRAME_H


typedef struct SolidQuad
{
    float x, y, w, h;
    float r, g, b, a;
    /* Corner radius in pixels. 0 keeps the quad pixel-exact (the original
     * behaviour, still used for text highlights and the cursor); > 0 turns on
     * the rounded-rect SDF with a one-pixel anti-aliased edge, used for
     * floating panels. */
    float radius;
} SolidQuad;

typedef struct VfxQuad
{
    float x, y, w, h;
    float r, g, b, a;
    float shape, stroke, soft, pad;
} VfxQuad;

typedef struct GlyphQuad
{
    float x, y, w, h;
    float u0, v0, u1, v1;
    float r, g, b, a;
} GlyphQuad;

typedef struct DrawList
{
    SolidQuad solids[QUILL_MAX_SOLIDS];
    uint32_t  nsolids;
    GlyphQuad glyphs[QUILL_MAX_GLYPHS];
    uint32_t  nglyphs;
    VfxQuad   vfx[QUILL_MAX_VFX];
    uint32_t  nvfx;
    uint32_t  overflow;

    /* Overlay layer (picker, search prompt). See frame_overlay_begin(). Stored
     * inline rather than malloc'd so there is no per-frame allocation. */
    SolidQuad ov_solids[QUILL_MAX_OVERLAY_SOLIDS];
    GlyphQuad ov_glyphs[QUILL_MAX_OVERLAY_GLYPHS];
    uint32_t  nov_solids;
    uint32_t  nov_glyphs;
    bool      in_overlay;
} DrawList;

typedef struct LineLayout
{
    uint32_t line;
    uint32_t offset;
    uint32_t len;
    uint32_t nglyphs;
    float    y;
    const ShapedGlyph* glyphs;
} LineLayout;

#define QUILL_CURSOR_TRAIL 8u

typedef struct CursorAnim
{
    float    x, y, w, h;
    float    vx, vy, vw, vh;
    uint64_t last_ms;
    bool     valid;
    /* Logical (line, col) target of the previous frame, used to tell a real
     * cursor move from the pixel change caused by smooth scrolling. */
    uint32_t target_line, target_col;
    bool     target_valid;
    float    trail_x[QUILL_CURSOR_TRAIL];
    float    trail_y[QUILL_CURSOR_TRAIL];
    float    trail_w[QUILL_CURSOR_TRAIL];
    float    trail_h[QUILL_CURSOR_TRAIL];
    uint64_t trail_t[QUILL_CURSOR_TRAIL];
    uint32_t trail_head, trail_count;
} CursorAnim;

typedef struct FrameParams
{
    uint32_t width, height;
    uint32_t top_line;
    float    scroll_x;
    float    scroll_y_offset;
    uint32_t tab_width;
    bool     line_numbers;
    const SelectionSet* selections;
    const ModalState*   modal;
    const char*         search_query;
    uint64_t            now_ms;
    /* High-resolution frame delta in seconds.  When zero (harnesses that only
     * set now_ms) the animation falls back to the millisecond clock. */
    float               dt;
    uint32_t            cursor_ms;
    const MotionConfig* motion;
    CursorAnim*         cursor_anim;
    struct VfxState*    vfx;
    float               blink_alpha;
    bool*               animating;
} FrameParams;

typedef struct FrameScratch
{
    HighlightSpan spans[QUILL_MAX_SPANS];
    uint8_t       color[QUILL_MAX_LINE];
    uint8_t       line[QUILL_MAX_LINE];
    char          status[512];
} FrameScratch;

void frame_build(Document* d, FontSystem* fs, const FrameParams* p,
                 DrawList* dl, FrameScratch* scratch,
                 LineLayout* layouts, uint32_t* nlayouts);
uint32_t frame_hit_test(const FrameParams* p, const LineLayout* layouts,
                        uint32_t nlayouts, float line_height, float gutter,
                        float x, float y, Document* d);


/* Overlay layering.
 *
 * The renderer draws the whole frame in three batches -- every solid quad,
 * then every glyph quad, then every VFX quad -- so a primitive appended to the
 * DrawList does NOT paint on top of primitives of a different kind that were
 * appended earlier. Anything drawn after frame_build() (the picker, the search
 * prompt) would otherwise have its panel painted *underneath* all editor
 * glyphs, which is what made the picker unreadable: editor text showed through
 * the panel because the panel was simply behind it.
 *
 * frame_overlay_begin() starts a new layer: the base layer is copied out and
 * the list is emptied, so the overlay's solids and glyphs are both emitted
 * after every base-layer primitive and therefore composite on top. The layer
 * is uploaded and drawn after the base batch. */
void frame_overlay_begin(DrawList* dl);
void frame_overlay_end(DrawList* dl);

void frame_rect(DrawList* dl, float x, float y, float w, float h, const float c[4]);
/* Rounded variant for floating surfaces (panels, prompts). radius is clamped
 * to half the smaller side; 0 is equivalent to frame_rect(). */
void frame_rect_rounded(DrawList* dl, float x, float y, float w, float h,
                        const float c[4], float radius);
void frame_text(FontSystem* fs, DrawList* dl, const char* text, uint32_t len,
                float x, float baseline_y, const float c[4], float clip_x1);

#endif
#ifndef QUILL_BUFFERS_H
#define QUILL_BUFFERS_H


typedef struct BufferManager
{
    Document* docs[QUILL_MAX_BUFFERS];
    uint32_t  count;
    uint32_t  current;
    char      recent[QUILL_MAX_BUFFERS][512];
    uint32_t  nrecent;
} BufferManager;

void bm_init(BufferManager* bm);
void bm_destroy(BufferManager* bm);
Document* bm_current(BufferManager* bm);
Document* bm_open(BufferManager* bm, const char* path);
bool bm_switch(BufferManager* bm, uint32_t idx);
bool bm_close(BufferManager* bm, uint32_t idx);
void bm_touch_recent(BufferManager* bm, const char* path);

#endif
#ifndef QUILL_RENDER_VK_H
#define QUILL_RENDER_VK_H

#include <vulkan/vulkan.h>
#include <GLFW/glfw3.h>

struct GLFWwindow;

typedef struct VkRenderCreateInfo
{
    struct GLFWwindow* window;   /* NULL for headless */
    uint32_t width, height;
    bool     headless;
    bool     validation;
    /* 1.0 (or 0 / unset) keeps the window opaque; < 1 asks the compositor to
     * blend the window with whatever is behind it. Requires
     * VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_KHR, which Wayland advertises. */
    float    window_opacity;
} VkRenderCreateInfo;

typedef struct VkRenderer VkRenderer;

VkRenderer* vk_render_create(const VkRenderCreateInfo* info);
void vk_render_destroy(VkRenderer* r);
/* Optional background image. NULL/empty/"none" disables and frees the
 * texture. Returns false if the image could not be loaded (renderer keeps
 * running without a background). */
bool vk_render_set_background(VkRenderer* r, const char* path, BackgroundFit fit);

/* Wallpaper readability controls: dim (0..1) darkens the image, vignette
 * (0..1) darkens its edges. Both default to 0 = untouched. Applies to the
 * next frame; no effect while no image is loaded. */
void vk_render_set_background_style(VkRenderer* r, float dim, float vignette);
/* Clamped whole-window opacity actually in use (0.2 .. 1.0, 1 = opaque). */
float vk_render_window_opacity(const VkRenderer* r);
bool vk_render_resize(VkRenderer* r, uint32_t width, uint32_t height);
bool vk_render_frame(VkRenderer* r, const DrawList* dl, FontSystem* fs);
bool vk_render_screenshot(VkRenderer* r, const char* path);
uint32_t vk_render_width(const VkRenderer* r);
uint32_t vk_render_height(const VkRenderer* r);
const char* vk_render_device_name(const VkRenderer* r);

#endif
#ifndef QUILL_PICKER_H
#define QUILL_PICKER_H

#include <pthread.h>

typedef enum PickerSource
{
    PSRC_FILES = 0, PSRC_BUFFERS, PSRC_GREP, PSRC_SYMBOLS, PSRC_PROJECT_SYMBOLS,
    PSRC_RECENT, PSRC_COMMANDS, PSRC_KEYMAPS, PSRC_HELP
} PickerSource;

typedef struct PickerItem
{
    char     label[256];
    char     path[512];
    uint32_t line;
    uint32_t offset;
    int32_t  score;
    uint8_t  kind;
    uint8_t  pad[3];
} PickerItem;

typedef struct Picker
{
    bool         open;
    bool         accepted;
    PickerSource source;
    char         query[256];
    uint32_t     query_len;
    uint32_t     selected;
    uint32_t     count;
    PickerItem   items[QUILL_PICKER_RESULTS];
    PickerItem   base[QUILL_PICKER_RESULTS];
    uint32_t     base_count;
    PickerItem   result;
    char         preview[4096];
    Document*    doc;
    char         root[512];

    pthread_mutex_t mu;
    pthread_cond_t  cv;
    pthread_t       thread;
    bool            thread_started;
    bool            thread_run;
    bool            job_pending;
    bool            job_done;
    uint32_t        generation;
    uint32_t        job_gen;
    PickerSource    job_source;
    char            job_query[256];
    PickerItem      job_items[QUILL_PICKER_RESULTS];
    uint32_t        job_count;
} Picker;

void picker_init(Picker* p, Document* doc, const char* root);
void picker_destroy(Picker* p);
void picker_set_doc(Picker* p, Document* doc);
void picker_open(Picker* p, PickerSource src);
void picker_open_query(Picker* p, PickerSource src, const char* query);
void picker_open_items(Picker* p, PickerSource src, const PickerItem* items, uint32_t n);
void picker_close(Picker* p);
void picker_poll(Picker* p);
bool picker_key(Picker* p, int key, int mods);
void picker_char(Picker* p, unsigned int cp);
const PickerItem* picker_selected(const Picker* p);
void picker_render(const Picker* p, FontSystem* fs, DrawList* dl, uint32_t width, uint32_t height,
                   float editor_opacity);
int picker_fuzzy_score(const char* query, const char* text);
int picker_hit_test(const Picker* p, uint32_t width, uint32_t height,
                    float font_line_height, float x, float y);

#endif
#ifndef QUILL_SESSION_H
#define QUILL_SESSION_H


/* Persist the open buffers (path + cursor/anchor + scroll) so the next launch
 * can restore them. Only named, on-disk buffers are saved; the current
 * buffer's live view must be flushed into its Document before calling. */
bool session_save(const char* path, const BufferManager* bm);

/* Reopen the saved buffers into bm and restore their cursor/anchor/scroll.
 * Sets bm->current to the saved active buffer. Missing files are skipped.
 * Returns the number of buffers restored (0 if no session). */
uint32_t session_load(const char* path, BufferManager* bm);

#endif
#ifndef QUILL_TERMINAL_H
#define QUILL_TERMINAL_H


/* Integrated terminal: a PTY-backed shell/command whose output is parsed by
 * the vendored libvterm into a cell grid and drawn with the editor's own
 * font/draw-list pipeline. No graphics protocols (kitty/sixel) — text only.
 *
 * Data layout: a flat row-major TermCell grid (AoS; every field is read per
 * cell during render) plus a fixed scrollback ring. All buffers are allocated
 * at create/resize time, never in the frame. */

typedef struct Terminal Terminal;

/* Spawn $SHELL (or a login shell) on a new PTY sized cols x rows. NULL on
 * failure. The child is reaped automatically when it exits. */
Terminal* terminal_create(uint32_t cols, uint32_t rows);
void      terminal_destroy(Terminal* t);

/* Resize the grid and tell the child (TIOCSWINSZ). Clears scrollback. */
void terminal_resize(Terminal* t, uint32_t cols, uint32_t rows);

/* Non-blocking: drain PTY output into libvterm, refresh the grid, reap the
 * child. Returns true if a redraw is needed. Call once per loop iteration
 * while a terminal is visible. */
bool terminal_poll(Terminal* t);

/* Input. terminal_send_char takes a layout-produced codepoint (char callback).
 * terminal_send_key takes a GLFW key code + GLFW modifier bits (key callback)
 * and encodes it via libvterm (arrows, Ctrl/Alt chords, function keys, ...). */
void terminal_send_char(Terminal* t, uint32_t codepoint);
void terminal_send_key(Terminal* t, int glfw_key, int glfw_mods);
/* Paste UTF-8 clipboard text, using bracketed paste when enabled by the
 * application running in the terminal. Newlines are encoded as Return. */
void terminal_paste(Terminal* t, const char* utf8, size_t len);

/* Mouse selection in viewport cell coordinates. The returned selection text
 * is UTF-8, allocated with MU_MALLOC; the caller owns and must MU_FREE it. */
void terminal_select_start(Terminal* t, uint32_t row, uint32_t col);
void terminal_select_extend(Terminal* t, uint32_t row, uint32_t col);
void terminal_select_clear(Terminal* t);
bool terminal_has_selection(const Terminal* t);
char* terminal_selection_text(const Terminal* t);

/* Scroll the viewport through the scrollback ring: positive = up (into
 * history), negative = down (toward live). Clamped to available history. */
void terminal_scroll(Terminal* t, int lines);
/* Handle mouse wheel or touchpad scroll event. Dispatches to mouse reporting or
 * arrow keys if the alternate screen is active; otherwise scrolls history. */
void terminal_scroll_wheel(Terminal* t, int lines);
bool terminal_is_altscreen(const Terminal* t);

/* Render the grid (or a scrollback window) into dl over the pixel rect. */
void terminal_render(Terminal* t, FontSystem* fs, DrawList* dl,
                     float x, float y, float w, float h);

bool        terminal_exited(const Terminal* t);
const char* terminal_title(const Terminal* t);
uint32_t    terminal_cols(const Terminal* t);
uint32_t    terminal_rows(const Terminal* t);
bool        terminal_scrolled(const Terminal* t);

/* Read a live-screen cell (codepoint / 0xRRGGBB fg). For tests & tooling. */
uint32_t    terminal_cell_cp(const Terminal* t, uint32_t row, uint32_t col);
uint32_t    terminal_cell_fg(const Terminal* t, uint32_t row, uint32_t col);
/* Codepoint at the current viewport position (honors the scroll offset). */
uint32_t    terminal_view_cp(const Terminal* t, uint32_t row, uint32_t col);

#endif
#ifndef QUILL_VFX_H
#define QUILL_VFX_H


/* Homogeneous particle pools: one pool per trail mode, so the hot update and
 * render loops never branch on a per-particle mode flag. Dead particles are
 * swap-removed; count is existence. */
typedef struct VfxPool
{
    float    x[QUILL_VFX_POOL], y[QUILL_VFX_POOL];
    float    vx[QUILL_VFX_POOL], vy[QUILL_VFX_POOL];
    float    rot[QUILL_VFX_POOL], life[QUILL_VFX_POOL];
    float    size[QUILL_VFX_POOL];
    float    cr[QUILL_VFX_POOL], cg[QUILL_VFX_POOL], cb[QUILL_VFX_POOL];
    uint32_t count;
    float    remainder;
    float    prev_x, prev_y;
    bool     prev_valid;
    uint64_t rng;
} VfxPool;

typedef struct VfxHighlight
{
    float cx, cy, t;
    bool  active;
} VfxHighlight;

typedef struct VfxState
{
    VfxPool      trail[VFX_TRAIL_COUNT]; /* railgun torpedo pixiedust comet ember aurora glitch snow confetti spark smoke */
    VfxHighlight hl[VFX_HL_COUNT];       /* sonicboom ripple wireframe pulse shockwave halo */
    float        dest_x, dest_y;
    bool         dest_valid;
    /* Set by the frame layer every frame: did the logical cursor/selection
     * target move?  Highlights restart on that, not on the pixel destination,
     * which also moves during smooth scrolling and would reset them forever. */
    bool         move_hint_valid;
    bool         cursor_moved;
} VfxState;

uint32_t vfx_parse_modes(const char* s);
const char* vfx_mode_name(uint32_t bit);
void vfx_init(VfxState* v);
void vfx_reset(VfxState* v);
void vfx_notify_cursor(VfxState* v, bool moved);
bool vfx_update(VfxState* v, const MotionConfig* cfg, float dt,
                float dest_x, float dest_y, float w, float h,
                bool immediate, const float base_lin[4]);
void vfx_render(const VfxState* v, const MotionConfig* cfg, DrawList* dl,
                float font_w, float font_h);
bool vfx_active(const VfxState* v);

#endif
#ifndef QUILL_PLATFORM_H
#define QUILL_PLATFORM_H


/* vulkan.h first: GLFW declares its Vulkan entry points (glfwCreateWindowSurface,
 * glfwGetPhysicalDevicePresentationSupport) only when VK_VERSION_1_0 is already
 * defined, i.e. when vulkan.h has been seen before glfw3.h. */
#include <vulkan/vulkan.h>
#include <GLFW/glfw3.h>
#include <mu/mu_input.h>

/* Thin platform layer over GLFW + mu_lib's mu_input.
 *
 * Quill owns the GLFW window lifecycle (creation, Vulkan surface, destroy,
 * terminate). The platform layer adopts that window and drives a mu_input
 * state so input can be queried platform-free (mu_input_key_down(Platform*,
 * MU_KEY_W) etc.) instead of scattering raw GLFW key/scancode checks through
 * the editor. GLFW callbacks still own immediate input (app_on_key, the char
 * callback for layout-aware text, ...); the platform layer is fed from those
 * callbacks via platform_push_key() and refreshed each frame by platform_poll().
 */
typedef struct Platform
{
    GLFWwindow   *window;
    MuInputState  state;
    MuInputMap    map;
    MuInputActions actions;
    uint8_t       pad_prev[MU_INPUT_MAX_PADS][MU_INPUT_PAD_BUTTONS];
    uint8_t       pad_of_jid[GLFW_JOYSTICK_LAST + 1];
    uint64_t      now_ns; /* single clock reading for this poll (P0-3) */
} Platform;

/* Adopt an already-created GLFWwindow. Quill remains the window owner. */
bool platform_init(Platform *p, GLFWwindow *window);
void platform_destroy(Platform *p);
GLFWwindow *platform_window(const Platform *p);
bool platform_should_close(const Platform *p);
void platform_request_close(Platform *p);

/* Pump OS events, refresh mouse/gamepad state, then begin+resolve the input
 * frame. Call once per main-loop iteration (after the frame's wait). */
void platform_poll(Platform *p);

/* Feed one GLFW key edge into the mu_input state. Called from the GLFW key
 * callback so mu_input keys stay current without platform owning callbacks. */
void platform_push_key(Platform *p, uint32_t scancode, bool down);

bool platform_key_down(const Platform *p, MuKey key);
bool platform_key_pressed(const Platform *p, MuKey key);
bool platform_key_released(const Platform *p, MuKey key);
bool platform_mouse_down(const Platform *p, MuMouseButton button);
bool platform_mouse_pressed(const Platform *p, MuMouseButton button);
bool platform_mouse_released(const Platform *p, MuMouseButton button);

/* Create a Vulkan surface on the adopted window. */
bool platform_create_surface(const Platform *p, VkInstance instance,
                             VkSurfaceKHR *out_surface);

#endif /* QUILL_PLATFORM_H */

#include <stdio.h>
#include <unistd.h>

void config_defaults(MotionConfig* cfg)
{
    cfg->style = MOTION_EASE;
    cfg->scroll_ms = 300u;
    cfg->cursor_ms = 150u;
    cfg->blink_ms = 530u;
    cfg->picker_ms = 120u;
    cfg->scroll_far_lines = 1u;
    cfg->trail_size = 1.0f;
    cfg->smooth_blink = true;
    cfg->animate_insert = true;
    cfg->indent_guides = true;
    cfg->vfx_modes = VFX_NONE;
    cfg->vfx_opacity = 200.0f;
    cfg->vfx_lifetime = 0.5f;
    cfg->vfx_highlight_lifetime = 0.2f;
    cfg->vfx_density = 0.7f;
    cfg->vfx_speed = 10.0f;
    cfg->vfx_phase = 1.5f;
    cfg->vfx_curl = 1.0f;
    cfg->reduced_motion = false;
    cfg->dramatic = false;
    cfg->dramatic_lead_x = 0.30f;
    cfg->dramatic_lead_y = 0.33f;
    cfg->dramatic_ms = 180u;
    cfg->background_image[0] = 0;
    cfg->background_fit = BG_FIT_COVER;
    cfg->editor_opacity = 1.0f;
    cfg->background_dim = 0.0f;
    cfg->background_vignette = 0.0f;
    cfg->window_opacity = 1.0f;
    cfg->theme[0] = 0;
    cfg->session_restore = true;
    snprintf(cfg->session_file, sizeof cfg->session_file, "%s", "~/.config/mu/session");
    cfg->auto_save_on_mode_change = true;
    cfg->auto_save_on_buffer_switch = true;
}

static uint32_t parse_u32(const char* s)
{
    uint32_t v = 0u;
    while (*s >= '0' && *s <= '9') v = v * 10u + (uint32_t)(*s++ - '0');
    return v;
}

/* Expand a leading ~ and resolve relative paths against the directory the
 * config file lives in, then verify the result exists.
 *
 * Every path in this file is handed straight to FreeType / stb_image, neither
 * of which knows what ~ means, so `background_image = ~/hm.png` used to fail
 * with "cannot load '~/hm.png'" even though the file was there. A path was
 * also previously interpreted relative to the *current working directory*,
 * which is whatever directory the editor happened to be launched from -- so the
 * same config worked from $HOME and failed from anywhere else. Both are fixed
 * here, once, for every path-valued key.
 *
 * Returns false (and leaves the buffer empty) when the path cannot be
 * resolved, so the caller can report it instead of silently doing nothing. */
bool config_resolve_path(const char* in, const char* base_dir,
                         char* out, size_t cap)
{
    char tmp[1024];
    if (!in || !in[0] || !out || cap == 0u) return false;

    if (in[0] == '~')
    {
        const char* home = getenv("HOME");
        if (!home || !home[0]) return false;
        if (in[1] == '/' || in[1] == 0)
            snprintf(tmp, sizeof tmp, "%s%s", home, in + 1);
        else
            return false; /* ~user is not supported; be explicit, not wrong */
    }
    else if (in[0] == '/')
        snprintf(tmp, sizeof tmp, "%.*s", (int)(sizeof tmp - 1u), in);
    else if (base_dir && base_dir[0])
        snprintf(tmp, sizeof tmp, "%.*s/%.*s",
                 (int)(sizeof tmp / 2u), base_dir,
                 (int)(sizeof tmp / 2u - 2u), in);
    else
        snprintf(tmp, sizeof tmp, "%.*s", (int)(sizeof tmp - 1u), in);

    if (access(tmp, R_OK) != 0) return false;
    snprintf(out, cap, "%.*s", (int)(cap - 1u), tmp);
    return true;
}

static float clamp01(float v)
{
    if (!(v > 0.0f)) return 0.0f;
    if (v > 1.0f) return 1.0f;
    return v;
}

const char* config_default_path(void)
{
    static char path[1024];
    char xdg_base[1024];
    const char* xdg = getenv("XDG_CONFIG_HOME");
    const char* home = getenv("HOME");

    /* A project-local config wins, as before. `mu.conf` is the installed
     * name; `quill.conf` is kept for existing checkouts. */
    if (access("mu.conf", R_OK) == 0)
        return "mu.conf";
    if (access("quill.conf", R_OK) == 0)
        return "quill.conf";

    xdg_base[0] = 0;
    if (xdg && xdg[0])
        snprintf(xdg_base, sizeof xdg_base, "%s", xdg);
    else if (home && home[0])
        snprintf(xdg_base, sizeof xdg_base, "%s/.config", home);

    if (xdg_base[0])
    {
        snprintf(path, sizeof path, "%s/mu/mu.conf", xdg_base);
        if (access(path, R_OK) == 0) return path;
        snprintf(path, sizeof path, "%s/mu/quill.conf", xdg_base);
        if (access(path, R_OK) == 0) return path;
        snprintf(path, sizeof path, "%s/quill/quill.conf", xdg_base);
        if (access(path, R_OK) == 0) return path;
        snprintf(path, sizeof path, "%s/quill/mu.conf", xdg_base);
        if (access(path, R_OK) == 0) return path;
    }

    /* Nothing found: use the installed default so config_load_file() does not
     * warn about a file the user never created. */
    return "mu.conf";
}

void config_load_file(MotionConfig* cfg, const char* path)
{
    FILE* f;
    char line[1024];
    char base_dir[1024];
    bool opacity_seen = false;
    config_defaults(cfg);
    if (!path) return;
    base_dir[0] = 0;
    {
        /* directory of the config file, for resolving relative paths */
        const char* slash = strrchr(path, '/');
        if (slash)
            snprintf(base_dir, sizeof base_dir, "%.*s", (int)(slash - path), path);
        else
            snprintf(base_dir, sizeof base_dir, ".");
    }
    f = fopen(path, "r");
    if (!f)
    {
        /* A missing config is normal: the default "quill.conf" usually is not
         * there. Only complain when the user explicitly named a file. */
        char dflt[1024];
        snprintf(dflt, sizeof dflt, "%s", path);
        if (strcmp(dflt, "mu.conf") != 0 && strcmp(dflt, "quill.conf") != 0)
            fprintf(stderr, "config: cannot open '%s' (using defaults)\n", path);
        return;
    }
    while (fgets(line, sizeof line, f))
    {
        char* eq = strchr(line, '=');
        char* k = line;
        char* v;
        if (!eq) continue;
        *eq = 0;
        v = eq + 1;
        while (*k == ' ' || *k == '\t') k++;
        {
            char* end = k + strlen(k);
            while (end > k && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\n' || end[-1] == '\r'))
                *--end = 0;
        }
        while (*v == ' ' || *v == '\t') v++;
        /* Strip an inline comment before the value is used.  The example config
         * documents every key as `key = value   # explanation`, and without
         * this the comment became part of the value: path lookups failed with
         * the whole trailing text in the filename, booleans stopped matching
         * "true", and VFX mode lists never matched a name.  A '#' only starts
         * a comment at the start of the value or after whitespace, so paths
         * that legitimately contain '#' still work. */
        {
            char* hash = v;
            while (*hash)
            {
                if (*hash == '#' && (hash == v || hash[-1] == ' ' || hash[-1] == '\t'))
                {
                    *hash = 0;
                    break;
                }
                hash++;
            }
        }
        {
            char* end = v + strlen(v);
            while (end > v && (end[-1] == '\n' || end[-1] == '\r' || end[-1] == ' ' || end[-1] == '\t'))
                *--end = 0;
        }
        if (strcmp(k, "style") == 0)
        {
            if (strcmp(v, "linear") == 0) cfg->style = MOTION_LINEAR;
            else if (strcmp(v, "instant") == 0) cfg->style = MOTION_INSTANT;
            else cfg->style = MOTION_EASE;
        }
        else if (strcmp(k, "scroll_ms") == 0) cfg->scroll_ms = parse_u32(v);
        else if (strcmp(k, "cursor_ms") == 0) cfg->cursor_ms = parse_u32(v);
        else if (strcmp(k, "blink_ms") == 0) cfg->blink_ms = parse_u32(v);
        else if (strcmp(k, "picker_ms") == 0) cfg->picker_ms = parse_u32(v);
        else if (strcmp(k, "scroll_far_lines") == 0) cfg->scroll_far_lines = parse_u32(v);
        else if (strcmp(k, "trail_size") == 0) cfg->trail_size = (float)strtod(v, NULL);
        else if (strcmp(k, "smooth_blink") == 0) cfg->smooth_blink = (strcmp(v, "true") == 0 || strcmp(v, "1") == 0);
        else if (strcmp(k, "animate_insert") == 0) cfg->animate_insert = (strcmp(v, "true") == 0 || strcmp(v, "1") == 0);
        else if (strcmp(k, "indent_guides") == 0) cfg->indent_guides = (strcmp(v, "true") == 0 || strcmp(v, "1") == 0);
        else if (strcmp(k, "cursor_vfx_mode") == 0 || strcmp(k, "vfx_mode") == 0) cfg->vfx_modes = vfx_parse_modes(v);
        else if (strcmp(k, "cursor_vfx_opacity") == 0 || strcmp(k, "vfx_opacity") == 0) cfg->vfx_opacity = (float)strtod(v, NULL);
        else if (strcmp(k, "cursor_vfx_particle_lifetime") == 0 || strcmp(k, "vfx_lifetime") == 0) cfg->vfx_lifetime = (float)strtod(v, NULL);
        else if (strcmp(k, "cursor_vfx_particle_highlight_lifetime") == 0 || strcmp(k, "vfx_highlight_lifetime") == 0) cfg->vfx_highlight_lifetime = (float)strtod(v, NULL);
        else if (strcmp(k, "cursor_vfx_particle_density") == 0 || strcmp(k, "vfx_density") == 0) cfg->vfx_density = (float)strtod(v, NULL);
        else if (strcmp(k, "cursor_vfx_particle_speed") == 0 || strcmp(k, "vfx_speed") == 0) cfg->vfx_speed = (float)strtod(v, NULL);
        else if (strcmp(k, "cursor_vfx_particle_phase") == 0 || strcmp(k, "vfx_phase") == 0) cfg->vfx_phase = (float)strtod(v, NULL);
        else if (strcmp(k, "cursor_vfx_particle_curl") == 0 || strcmp(k, "vfx_curl") == 0) cfg->vfx_curl = (float)strtod(v, NULL);
        else if (strcmp(k, "reduced_motion") == 0) cfg->reduced_motion = (strcmp(v, "true") == 0 || strcmp(v, "1") == 0);
        else if (strcmp(k, "dramatic") == 0) cfg->dramatic = (strcmp(v, "true") == 0 || strcmp(v, "1") == 0);
        else if (strcmp(k, "dramatic_lead_x") == 0) cfg->dramatic_lead_x = clamp01((float)strtod(v, NULL) * 2.0f) * 0.5f;
        else if (strcmp(k, "dramatic_lead_y") == 0) cfg->dramatic_lead_y = clamp01((float)strtod(v, NULL) * 2.0f) * 0.5f;
        else if (strcmp(k, "dramatic_ms") == 0) cfg->dramatic_ms = parse_u32(v);
        else if (strcmp(k, "background_image") == 0)
        {
            if (strcmp(v, "none") == 0 || v[0] == 0) cfg->background_image[0] = 0;
            else if (!config_resolve_path(v, base_dir, cfg->background_image,
                                          sizeof cfg->background_image))
            {
                cfg->background_image[0] = 0;
                fprintf(stderr, "config: background_image '%s' not found "
                                "(resolved relative to '%s'); ignoring\n", v, base_dir);
            }
        }
        else if (strcmp(k, "background_fit") == 0)
        {
            if (strcmp(v, "contain") == 0) cfg->background_fit = BG_FIT_CONTAIN;
            else if (strcmp(v, "stretch") == 0) cfg->background_fit = BG_FIT_STRETCH;
            else cfg->background_fit = BG_FIT_COVER;
        }
        else if (strcmp(k, "editor_opacity") == 0)
        {
            cfg->editor_opacity = clamp01((float)strtod(v, NULL));
            opacity_seen = true;
        }
        else if (strcmp(k, "background_dim") == 0)
            cfg->background_dim = clamp01((float)strtod(v, NULL));
        else if (strcmp(k, "background_vignette") == 0)
            cfg->background_vignette = clamp01((float)strtod(v, NULL));
        else if (strcmp(k, "window_opacity") == 0)
            cfg->window_opacity = clamp01((float)strtod(v, NULL));
        else if (strcmp(k, "theme") == 0)
        {
            if (strcmp(v, "none") == 0 || strcmp(v, "default") == 0 || v[0] == 0) cfg->theme[0] = 0;
            else if (!config_resolve_path(v, base_dir, cfg->theme, sizeof cfg->theme))
            {
                cfg->theme[0] = 0;
                fprintf(stderr, "config: theme '%s' not found "
                                "(resolved relative to '%s'); ignoring\n", v, base_dir);
            }
        }
        else if (strcmp(k, "session_restore") == 0) cfg->session_restore = (strcmp(v, "true") == 0 || strcmp(v, "1") == 0);
        else if (strcmp(k, "session_file") == 0) snprintf(cfg->session_file, sizeof cfg->session_file, "%s", v);
        else if (strcmp(k, "auto_save_on_mode_change") == 0) cfg->auto_save_on_mode_change = (strcmp(v, "true") == 0 || strcmp(v, "1") == 0);
        else if (strcmp(k, "auto_save_on_buffer_switch") == 0) cfg->auto_save_on_buffer_switch = (strcmp(v, "true") == 0 || strcmp(v, "1") == 0);
    }
    fclose(f);

    /* A background image at editor_opacity = 1.0 is invisible: the editor
     * background quad is drawn fully opaque over the texture. Loading it,
     * uploading it and then covering it is indistinguishable from the image not
     * loading at all, which is exactly the report this fixes. If the user asked
     * for a background but never set an opacity, reveal it the way
     * docs/APPEARANCE.md recommends. An explicit editor_opacity is respected
     * either way. */
    if (cfg->background_image[0] && !opacity_seen && cfg->editor_opacity >= 1.0f)
    {
        cfg->editor_opacity = 0.85f;
        fprintf(stderr, "config: background_image set with editor_opacity = 1.0 "
                        "(the image would be hidden); using 0.85. Set "
                        "editor_opacity explicitly to silence this.\n");
    }
}

/* Built-in Noir, a grayscale/red adaptation of vim-256noir
 * (https://github.com/andreasvc/vim-256noir). Written once as an initializer
 * macro so the active palette and the reset target cannot drift apart. */
#define QUILL_THEME_DEFAULT_INIT { \
    0x000000FFu, /* bg */ \
    0xBCBCBCFFu, /* fg */ \
    0x121212FFu, /* gutter_bg */ \
    0x585858FFu, /* gutter_fg */ \
    0x12121266u, /* line_hl */ \
    0x30303066u, /* selection */ \
    0xF9E2AF55u, /* search */ \
    0xEEEEEEFFu, /* cursor */ \
    0x000000FFu, /* status_bg */ \
    0x8A8A8AFFu, /* status_fg */ \
    0xEEEEEEFFu, /* accent */ \
    { \
        0xBCBCBCFFu, /* default */ \
        0xEEEEEEFFu, /* keyword */ \
        0xEEEEEEFFu, /* function */ \
        0x8A8A8AFFu, /* string */ \
        0x585858FFu, /* comment */ \
        0xFF0000FFu, /* number */ \
        0xEEEEEEFFu, /* type */ \
        0xBCBCBCFFu, /* variable */ \
        0xEEEEEEFFu, /* operator */ \
        0xBCBCBCFFu, /* punctuation */ \
        0xBCBCBCFFu, /* property */ \
        0xD0D0D0FFu, /* constant */ \
        0xEEEEEEFFu, /* attribute */ \
        0xEEEEEEFFu, /* label */ \
        0xFF0000FFu, /* escape */ \
        0xFF0000FFu, /* error */ \
    } \
}

static const QuillTheme THEME_DEFAULT = QUILL_THEME_DEFAULT_INIT;
QuillTheme QUILL_THEME = QUILL_THEME_DEFAULT_INIT;

void theme_reset(void)
{
    QUILL_THEME = THEME_DEFAULT;
}

/* Map a palette key to its uint32_t slot. Load-time only, so the linear
 * strcmp chain is fine and keeps the file format flat and obvious. */
static uint32_t* theme_slot(QuillTheme* t, const char* k)
{
    if (strcmp(k, "bg") == 0) return &t->bg;
    if (strcmp(k, "fg") == 0) return &t->fg;
    if (strcmp(k, "gutter_bg") == 0) return &t->gutter_bg;
    if (strcmp(k, "gutter_fg") == 0) return &t->gutter_fg;
    if (strcmp(k, "line_hl") == 0) return &t->line_hl;
    if (strcmp(k, "selection") == 0) return &t->selection;
    if (strcmp(k, "search") == 0) return &t->search;
    if (strcmp(k, "cursor") == 0) return &t->cursor;
    if (strcmp(k, "status_bg") == 0) return &t->status_bg;
    if (strcmp(k, "status_fg") == 0) return &t->status_fg;
    if (strcmp(k, "accent") == 0) return &t->accent;
    if (strcmp(k, "default") == 0) return &t->syntax[QC_DEFAULT];
    if (strcmp(k, "keyword") == 0) return &t->syntax[QC_KEYWORD];
    if (strcmp(k, "function") == 0) return &t->syntax[QC_FUNCTION];
    if (strcmp(k, "string") == 0) return &t->syntax[QC_STRING];
    if (strcmp(k, "comment") == 0) return &t->syntax[QC_COMMENT];
    if (strcmp(k, "number") == 0) return &t->syntax[QC_NUMBER];
    if (strcmp(k, "type") == 0) return &t->syntax[QC_TYPE];
    if (strcmp(k, "variable") == 0) return &t->syntax[QC_VARIABLE];
    if (strcmp(k, "operator") == 0) return &t->syntax[QC_OPERATOR];
    if (strcmp(k, "punctuation") == 0) return &t->syntax[QC_PUNCTUATION];
    if (strcmp(k, "property") == 0) return &t->syntax[QC_PROPERTY];
    if (strcmp(k, "constant") == 0) return &t->syntax[QC_CONSTANT];
    if (strcmp(k, "attribute") == 0) return &t->syntax[QC_ATTRIBUTE];
    if (strcmp(k, "label") == 0) return &t->syntax[QC_LABEL];
    if (strcmp(k, "escape") == 0) return &t->syntax[QC_ESCAPE];
    if (strcmp(k, "error") == 0) return &t->syntax[QC_ERROR];
    return NULL;
}

/* Parse #RGB / #RRGGBB / #RRGGBBAA (also 0x-prefixed or bare hex). Stored as
 * 0xRRGGBBAA; a 6-digit form gets full alpha, a 3-digit form is expanded. */
static bool parse_color(const char* v, uint32_t* out)
{
    uint32_t val = 0u;
    uint32_t digits = 0u;
    if (v[0] == '#') v++;
    else if (v[0] == '0' && (v[1] == 'x' || v[1] == 'X')) v += 2;
    for (; *v; ++v)
    {
        char c = *v;
        uint32_t d;
        if (c >= '0' && c <= '9') d = (uint32_t)(c - '0');
        else if (c >= 'a' && c <= 'f') d = (uint32_t)(c - 'a') + 10u;
        else if (c >= 'A' && c <= 'F') d = (uint32_t)(c - 'A') + 10u;
        else return false;
        val = (val << 4) | d;
        digits++;
        if (digits > 8u) return false;
    }
    if (digits == 3u)
    {
        uint32_t r = (val >> 8) & 0xFu, g = (val >> 4) & 0xFu, b = val & 0xFu;
        val = (r * 17u) << 16 | (g * 17u) << 8 | (b * 17u);
        digits = 6u;
    }
    if (digits == 6u) { *out = (val << 8) | 0xFFu; return true; }
    if (digits == 8u) { *out = val; return true; }
    return false;
}

bool theme_load_file(const char* path)
{
    FILE* f;
    char line[512];
    theme_reset();
    if (!path || !path[0]) return true;
    f = fopen(path, "r");
    if (!f) return false;
    while (fgets(line, sizeof line, f))
    {
        char* eq = strchr(line, '=');
        char* k = line;
        char* v;
        char* end;
        uint32_t* slot;
        uint32_t color;
        if (!eq) continue;
        *eq = 0;
        v = eq + 1;
        while (*k == ' ' || *k == '\t') k++;
        end = k + strlen(k);
        while (end > k && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\n' || end[-1] == '\r'))
            *--end = 0;
        while (*v == ' ' || *v == '\t') v++;
        /* A '#' starts an inline comment only after whitespace; the leading
         * '#' in #RRGGBB / #RRGGBBAA is part of the color itself. */
        for (end = v; *end; ++end)
        {
            if (*end == '#' && end > v && (end[-1] == ' ' || end[-1] == '\t'))
            {
                *end = 0;
                break;
            }
        }
        end = v + strlen(v);
        while (end > v && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\n' || end[-1] == '\r'))
            *--end = 0;
        if (k[0] == '#' || k[0] == 0) continue;
        slot = theme_slot(&QUILL_THEME, k);
        if (!slot) continue; /* unknown keys (e.g. "name") are ignored */
        if (parse_color(v, &color)) *slot = color;
    }
    fclose(f);
    return true;
}
/* Generated from third_party/<lang>/highlights.scm. Do not edit. */

const char quill_query_c[] =
"; C highlights for Quill. Avoids #match\? predicates (the vendored Tree-sitter\n"
"; C API does not evaluate them), so semantic captures are explicit.\n"
"\n"
"(identifier) @variable\n"
"\n"
"\"break\" @keyword\n"
"\"case\" @keyword\n"
"\"const\" @keyword\n"
"\"continue\" @keyword\n"
"\"default\" @keyword\n"
"\"do\" @keyword\n"
"\"else\" @keyword\n"
"\"enum\" @keyword\n"
"\"extern\" @keyword\n"
"\"for\" @keyword\n"
"\"if\" @keyword\n"
"\"inline\" @keyword\n"
"\"return\" @keyword\n"
"\"sizeof\" @keyword\n"
"\"static\" @keyword\n"
"\"struct\" @keyword\n"
"\"switch\" @keyword\n"
"\"typedef\" @keyword\n"
"\"union\" @keyword\n"
"\"volatile\" @keyword\n"
"\"while\" @keyword\n"
"\n"
"\"#define\" @keyword\n"
"\"#elif\" @keyword\n"
"\"#else\" @keyword\n"
"\"#endif\" @keyword\n"
"\"#if\" @keyword\n"
"\"#ifdef\" @keyword\n"
"\"#ifndef\" @keyword\n"
"\"#include\" @keyword\n"
"(preproc_directive) @keyword\n"
"\n"
"\"--\" @operator\n"
"\"-\" @operator\n"
"\"-=\" @operator\n"
"\"->\" @operator\n"
"\"=\" @operator\n"
"\"!=\" @operator\n"
"\"*\" @operator\n"
"\"&\" @operator\n"
"\"&&\" @operator\n"
"\"+\" @operator\n"
"\"++\" @operator\n"
"\"+=\" @operator\n"
"\"<\" @operator\n"
"\"==\" @operator\n"
"\">\" @operator\n"
"\"||\" @operator\n"
"\"/\" @operator\n"
"\"/=\" @operator\n"
"\"%\" @operator\n"
"\"%=\" @operator\n"
"\"<<\" @operator\n"
"\">>\" @operator\n"
"\"<<=\" @operator\n"
"\">>=\" @operator\n"
"\"^\" @operator\n"
"\"^=\" @operator\n"
"\"|\" @operator\n"
"\"|=\" @operator\n"
"\"~\" @operator\n"
"\"!\" @operator\n"
"\"\?\" @operator\n"
"\":\" @operator\n"
"\n"
"\".\" @delimiter\n"
"\",\" @delimiter\n"
"\";\" @delimiter\n"
"\"(\" @punctuation.bracket\n"
"\")\" @punctuation.bracket\n"
"\"[\" @punctuation.bracket\n"
"\"]\" @punctuation.bracket\n"
"\"{\" @punctuation.bracket\n"
"\"}\" @punctuation.bracket\n"
"\n"
"(string_literal) @string\n"
"(system_lib_string) @string\n"
"(char_literal) @string\n"
"(escape_sequence) @escape\n"
"\n"
"(null) @constant\n"
"(number_literal) @number\n"
"\n"
"(field_identifier) @property\n"
"(statement_identifier) @label\n"
"(type_identifier) @type\n"
"(primitive_type) @type\n"
"(sized_type_specifier) @type\n"
"\n"
"(call_expression\n"
"  function: (identifier) @function)\n"
"(call_expression\n"
"  function: (field_expression\n"
"    field: (field_identifier) @function))\n"
"(function_declarator\n"
"  declarator: (identifier) @function)\n"
"(function_declarator\n"
"  declarator: (pointer_declarator\n"
"    declarator: (identifier) @function))\n"
"(preproc_function_def\n"
"  name: (identifier) @function.special)\n"
"(preproc_def\n"
"  name: (identifier) @constant)\n"
"(enumerator\n"
"  name: (identifier) @constant)\n"
"\n"
"(comment) @comment\n"
;

const char quill_query_json[] =
"(pair\n"
"  key: (_) @string.special.key)\n"
"\n"
"(string) @string\n"
"\n"
"(number) @number\n"
"\n"
"[\n"
"  (null)\n"
"  (true)\n"
"  (false)\n"
"] @constant.builtin\n"
"\n"
"(escape_sequence) @escape\n"
"\n"
"(comment) @comment\n"
;

const char quill_query_rust[] =
"; Rust highlights for Quill. Predicate-free: the vendored Tree-sitter C API\n"
"; does not evaluate #match\?/#eq\?, so a predicate-gated pattern would capture\n"
"; EVERY identifier. Use explicit semantic captures instead; ALL_CAPS constants\n"
"; are handled by the highlighter's identifier heuristic.\n"
"\n"
"(type_identifier) @type\n"
"(primitive_type) @type.builtin\n"
"(field_identifier) @property\n"
"\n"
"; Base identifier capture (variables, bindings, references).\n"
"(identifier) @variable\n"
"\n"
"; Enum variants are constants.\n"
"(enum_variant name: (identifier) @constant)\n"
"\n"
"; Qualified names in struct patterns are types/constructors.\n"
"(struct_pattern\n"
"  type: (scoped_type_identifier\n"
"    name: (type_identifier) @type))\n"
"\n"
"; Function calls\n"
"\n"
"(call_expression\n"
"  function: (identifier) @function)\n"
"(call_expression\n"
"  function: (field_expression\n"
"    field: (field_identifier) @function.method))\n"
"(call_expression\n"
"  function: (scoped_identifier\n"
"    \"::\"\n"
"    name: (identifier) @function))\n"
"\n"
"(generic_function\n"
"  function: (identifier) @function)\n"
"(generic_function\n"
"  function: (scoped_identifier\n"
"    name: (identifier) @function))\n"
"(generic_function\n"
"  function: (field_expression\n"
"    field: (field_identifier) @function.method))\n"
"\n"
"(macro_invocation\n"
"  macro: (identifier) @function.macro\n"
"  \"!\" @function.macro)\n"
"\n"
"; Function definitions\n"
"\n"
"(function_item (identifier) @function)\n"
"(function_signature_item (identifier) @function)\n"
"\n"
"(line_comment) @comment\n"
"(block_comment) @comment\n"
"\n"
"(line_comment (doc_comment)) @comment.documentation\n"
"(block_comment (doc_comment)) @comment.documentation\n"
"\n"
"\"(\" @punctuation.bracket\n"
"\")\" @punctuation.bracket\n"
"\"[\" @punctuation.bracket\n"
"\"]\" @punctuation.bracket\n"
"\"{\" @punctuation.bracket\n"
"\"}\" @punctuation.bracket\n"
"\n"
"(type_arguments\n"
"  \"<\" @punctuation.bracket\n"
"  \">\" @punctuation.bracket)\n"
"(type_parameters\n"
"  \"<\" @punctuation.bracket\n"
"  \">\" @punctuation.bracket)\n"
"\n"
"\"::\" @punctuation.delimiter\n"
"\":\" @punctuation.delimiter\n"
"\".\" @punctuation.delimiter\n"
"\",\" @punctuation.delimiter\n"
"\";\" @punctuation.delimiter\n"
"\n"
"(parameter (identifier) @variable.parameter)\n"
"\n"
"(lifetime (identifier) @label)\n"
"\n"
"\"as\" @keyword\n"
"\"async\" @keyword\n"
"\"await\" @keyword\n"
"\"break\" @keyword\n"
"\"const\" @keyword\n"
"\"continue\" @keyword\n"
"\"default\" @keyword\n"
"\"dyn\" @keyword\n"
"\"else\" @keyword\n"
"\"enum\" @keyword\n"
"\"extern\" @keyword\n"
"\"fn\" @keyword\n"
"\"for\" @keyword\n"
"\"gen\" @keyword\n"
"\"if\" @keyword\n"
"\"impl\" @keyword\n"
"\"in\" @keyword\n"
"\"let\" @keyword\n"
"\"loop\" @keyword\n"
"\"macro_rules!\" @keyword\n"
"\"match\" @keyword\n"
"\"mod\" @keyword\n"
"\"move\" @keyword\n"
"\"pub\" @keyword\n"
"\"raw\" @keyword\n"
"\"ref\" @keyword\n"
"\"return\" @keyword\n"
"\"static\" @keyword\n"
"\"struct\" @keyword\n"
"\"trait\" @keyword\n"
"\"type\" @keyword\n"
"\"union\" @keyword\n"
"\"unsafe\" @keyword\n"
"\"use\" @keyword\n"
"\"where\" @keyword\n"
"\"while\" @keyword\n"
"\"yield\" @keyword\n"
"(crate) @keyword\n"
"(mutable_specifier) @keyword\n"
"(use_list (self) @keyword)\n"
"(scoped_use_list (self) @keyword)\n"
"(scoped_identifier (self) @keyword)\n"
"(super) @keyword\n"
"\n"
"(self) @variable.builtin\n"
"\n"
"(char_literal) @string\n"
"(string_literal) @string\n"
"(raw_string_literal) @string\n"
"\n"
"(boolean_literal) @constant.builtin\n"
"(integer_literal) @number\n"
"(float_literal) @number\n"
"\n"
"(escape_sequence) @escape\n"
"\n"
"(attribute_item) @attribute\n"
"(inner_attribute_item) @attribute\n"
"\n"
"\"*\" @operator\n"
"\"&\" @operator\n"
"\"'\" @operator\n"
;

const char quill_query_python[] =
"; Python highlights for Quill. Predicate-free: the vendored Tree-sitter C API\n"
"; does not evaluate #match\?, so predicate-gated identifier patterns would\n"
"; capture EVERY identifier. ALL_CAPS constants are handled by the highlighter's\n"
"; identifier heuristic; class names are captured explicitly.\n"
"\n"
"(identifier) @variable\n"
"\n"
"(class_definition name: (identifier) @type)\n"
"\n"
"; Function calls\n"
"\n"
"(decorator) @function\n"
"(decorator\n"
"  (identifier) @function)\n"
"\n"
"(call\n"
"  function: (attribute attribute: (identifier) @function.method))\n"
"(call\n"
"  function: (identifier) @function)\n"
"\n"
"; Function definitions\n"
"\n"
"(function_definition\n"
"  name: (identifier) @function)\n"
"\n"
"(attribute attribute: (identifier) @property)\n"
"(type (identifier) @type)\n"
"\n"
"; Literals\n"
"\n"
"[\n"
"  (none)\n"
"  (true)\n"
"  (false)\n"
"] @constant.builtin\n"
"\n"
"[\n"
"  (integer)\n"
"  (float)\n"
"] @number\n"
"\n"
"(comment) @comment\n"
"(string) @string\n"
"(escape_sequence) @escape\n"
"\n"
"(interpolation\n"
"  \"{\" @punctuation.special\n"
"  \"}\" @punctuation.special) @embedded\n"
"\n"
"[\n"
"  \"-\"\n"
"  \"-=\"\n"
"  \"!=\"\n"
"  \"*\"\n"
"  \"**\"\n"
"  \"**=\"\n"
"  \"*=\"\n"
"  \"/\"\n"
"  \"//\"\n"
"  \"//=\"\n"
"  \"/=\"\n"
"  \"&\"\n"
"  \"&=\"\n"
"  \"%\"\n"
"  \"%=\"\n"
"  \"^\"\n"
"  \"^=\"\n"
"  \"+\"\n"
"  \"->\"\n"
"  \"+=\"\n"
"  \"<\"\n"
"  \"<<\"\n"
"  \"<<=\"\n"
"  \"<=\"\n"
"  \"<>\"\n"
"  \"=\"\n"
"  \":=\"\n"
"  \"==\"\n"
"  \">\"\n"
"  \">=\"\n"
"  \">>\"\n"
"  \">>=\"\n"
"  \"|\"\n"
"  \"|=\"\n"
"  \"~\"\n"
"  \"@=\"\n"
"  \"and\"\n"
"  \"in\"\n"
"  \"is\"\n"
"  \"not\"\n"
"  \"or\"\n"
"  \"is not\"\n"
"  \"not in\"\n"
"] @operator\n"
"\n"
"[\n"
"  \"as\"\n"
"  \"assert\"\n"
"  \"async\"\n"
"  \"await\"\n"
"  \"break\"\n"
"  \"class\"\n"
"  \"continue\"\n"
"  \"def\"\n"
"  \"del\"\n"
"  \"elif\"\n"
"  \"else\"\n"
"  \"except\"\n"
"  \"exec\"\n"
"  \"finally\"\n"
"  \"for\"\n"
"  \"from\"\n"
"  \"global\"\n"
"  \"if\"\n"
"  \"import\"\n"
"  \"lambda\"\n"
"  \"nonlocal\"\n"
"  \"pass\"\n"
"  \"print\"\n"
"  \"raise\"\n"
"  \"return\"\n"
"  \"try\"\n"
"  \"while\"\n"
"  \"with\"\n"
"  \"yield\"\n"
"  \"match\"\n"
"  \"case\"\n"
"] @keyword\n"
;

const char quill_query_javascript[] =
"; JavaScript highlights for Quill. Predicate-free: the vendored Tree-sitter C\n"
"; API does not evaluate #match\?/#eq\?/#is-not\?, so predicate-gated identifier\n"
"; patterns would capture EVERY identifier (e.g. the #eq\? \"require\" pattern\n"
"; turned all identifiers into functions). ALL_CAPS constants are handled by the\n"
"; highlighter's identifier heuristic; classes/constructors are explicit.\n"
"\n"
"; Variables\n"
"(identifier) @variable\n"
"\n"
"; Properties\n"
"(property_identifier) @property\n"
"\n"
"; Classes / constructors\n"
"(class_declaration name: (identifier) @type)\n"
"(new_expression constructor: (identifier) @type)\n"
"\n"
"; Function and method definitions\n"
"\n"
"(function_expression\n"
"  name: (identifier) @function)\n"
"(function_declaration\n"
"  name: (identifier) @function)\n"
"(method_definition\n"
"  name: (property_identifier) @function.method)\n"
"\n"
"(pair\n"
"  key: (property_identifier) @function.method\n"
"  value: [(function_expression) (arrow_function)])\n"
"\n"
"(assignment_expression\n"
"  left: (member_expression\n"
"    property: (property_identifier) @function.method)\n"
"  right: [(function_expression) (arrow_function)])\n"
"\n"
"(variable_declarator\n"
"  name: (identifier) @function\n"
"  value: [(function_expression) (arrow_function)])\n"
"\n"
"(assignment_expression\n"
"  left: (identifier) @function\n"
"  right: [(function_expression) (arrow_function)])\n"
"\n"
"; Function and method calls\n"
"\n"
"(call_expression\n"
"  function: (identifier) @function)\n"
"\n"
"(call_expression\n"
"  function: (member_expression\n"
"    property: (property_identifier) @function.method))\n"
"\n"
"; Literals\n"
"\n"
"(this) @variable.builtin\n"
"(super) @variable.builtin\n"
"\n"
"[\n"
"  (true)\n"
"  (false)\n"
"  (null)\n"
"  (undefined)\n"
"] @constant.builtin\n"
"\n"
"(comment) @comment\n"
"\n"
"[\n"
"  (string)\n"
"  (template_string)\n"
"] @string\n"
"\n"
"(regex) @string.special\n"
"(number) @number\n"
"\n"
"; Tokens\n"
"\n"
"[\n"
"  \";\"\n"
"  (optional_chain)\n"
"  \".\"\n"
"  \",\"\n"
"] @punctuation.delimiter\n"
"\n"
"[\n"
"  \"-\"\n"
"  \"--\"\n"
"  \"-=\"\n"
"  \"+\"\n"
"  \"++\"\n"
"  \"+=\"\n"
"  \"*\"\n"
"  \"*=\"\n"
"  \"**\"\n"
"  \"**=\"\n"
"  \"/\"\n"
"  \"/=\"\n"
"  \"%\"\n"
"  \"%=\"\n"
"  \"<\"\n"
"  \"<=\"\n"
"  \"<<\"\n"
"  \"<<=\"\n"
"  \"=\"\n"
"  \"==\"\n"
"  \"===\"\n"
"  \"!\"\n"
"  \"!=\"\n"
"  \"!==\"\n"
"  \"=>\"\n"
"  \">\"\n"
"  \">=\"\n"
"  \">>\"\n"
"  \">>=\"\n"
"  \">>>\"\n"
"  \">>>=\"\n"
"  \"~\"\n"
"  \"^\"\n"
"  \"&\"\n"
"  \"|\"\n"
"  \"^=\"\n"
"  \"&=\"\n"
"  \"|=\"\n"
"  \"&&\"\n"
"  \"||\"\n"
"  \"\?\?\"\n"
"  \"&&=\"\n"
"  \"||=\"\n"
"  \"\?\?=\"\n"
"] @operator\n"
"\n"
"[\n"
"  \"(\"\n"
"  \")\"\n"
"  \"[\"\n"
"  \"]\"\n"
"  \"{\"\n"
"  \"}\"\n"
"]  @punctuation.bracket\n"
"\n"
"(template_substitution\n"
"  \"${\" @punctuation.special\n"
"  \"}\" @punctuation.special) @embedded\n"
"\n"
"[\n"
"  \"as\"\n"
"  \"async\"\n"
"  \"await\"\n"
"  \"break\"\n"
"  \"case\"\n"
"  \"catch\"\n"
"  \"class\"\n"
"  \"const\"\n"
"  \"continue\"\n"
"  \"debugger\"\n"
"  \"default\"\n"
"  \"delete\"\n"
"  \"do\"\n"
"  \"else\"\n"
"  \"export\"\n"
"  \"extends\"\n"
"  \"finally\"\n"
"  \"for\"\n"
"  \"from\"\n"
"  \"function\"\n"
"  \"get\"\n"
"  \"if\"\n"
"  \"import\"\n"
"  \"in\"\n"
"  \"instanceof\"\n"
"  \"let\"\n"
"  \"new\"\n"
"  \"of\"\n"
"  \"return\"\n"
"  \"set\"\n"
"  \"static\"\n"
"  \"switch\"\n"
"  \"target\"\n"
"  \"throw\"\n"
"  \"try\"\n"
"  \"typeof\"\n"
"  \"var\"\n"
"  \"void\"\n"
"  \"while\"\n"
"  \"with\"\n"
"  \"yield\"\n"
"] @keyword\n"
;

const TSLanguage* tree_sitter_c(void);
const TSLanguage* tree_sitter_json(void);
const TSLanguage* tree_sitter_rust(void);
const TSLanguage* tree_sitter_python(void);
const TSLanguage* tree_sitter_javascript(void);

typedef struct LangDef
{
    const char* ext;
    const char* name;
    const TSLanguage* (*lang)(void);
    const char* query;
} LangDef;

static const LangDef LANGS[] = {
    { "c",    "C",          tree_sitter_c,          quill_query_c },
    { "h",    "C",          tree_sitter_c,          quill_query_c },
    { "json", "JSON",       tree_sitter_json,       quill_query_json },
    { "rs",   "Rust",       tree_sitter_rust,       quill_query_rust },
    { "py",   "Python",     tree_sitter_python,     quill_query_python },
    { "js",   "JavaScript", tree_sitter_javascript, quill_query_javascript },
    { "jsx",  "JavaScript", tree_sitter_javascript, quill_query_javascript },
    { "mjs",  "JavaScript", tree_sitter_javascript, quill_query_javascript },
    { "cjs",  "JavaScript", tree_sitter_javascript, quill_query_javascript },
};

struct Syntax
{
    const LangDef* def;
    TSParser*      parser;
    TSTree*        tree;
    TSQuery*       query;
    TSQueryCursor* cursor;
    uint8_t        capture_color[256];
    uint8_t        cap_is_var[256];   /* capture is plain @variable (identifier) */
    uint32_t       keys[QUILL_MAX_SPANS];
    uint32_t       order[QUILL_MAX_SPANS];
    uint64_t       range_keys[QUILL_MAX_SPANS];
    uint16_t       pri[QUILL_MAX_SPANS];
    HighlightSpan  tmp[QUILL_MAX_SPANS];
    /* Result cache: idle blink/animation redraws re-query an unchanged view
     * every frame. Keyed by range + tree versions so edits, reparses, and
     * scrolling miss, but identical-view frames reuse the processed spans. */
    HighlightSpan  cache[QUILL_MAX_SPANS];
    uint32_t       cache_n, cache_start, cache_end;
    uint64_t       cache_edit, cache_parsed;
    bool           cache_valid;
    uint64_t       edit_version;
    uint64_t       parsed_version;
    bool           needs_parse;
};

/* ALL_CAPS identifier heuristic: C macros/enum constants used at a reference
 * site are plain (identifier) nodes to Tree-sitter (no semantic resolution),
 * so they would otherwise color as variables. The universal C convention is
 * that ALL_CAPS names are constants; reclassify them deterministically here
 * instead of relying on a query #match? predicate the vendored API ignores. */
static bool is_all_caps(const char* s, uint32_t len)
{
    uint32_t i;
    if (len == 0u || !(s[0] >= 'A' && s[0] <= 'Z')) return false;
    for (i = 1u; i < len; ++i)
    {
        char ch = s[i];
        if (!((ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '_'))
            return false;
    }
    return true;
}

static uint8_t color_for_capture(const char* name, uint32_t len)
{
    char buf[64];
    uint32_t n = len < sizeof buf - 1u ? len : (uint32_t)sizeof buf - 1u;
    memcpy(buf, name, n);
    buf[n] = 0;
    if (strstr(buf, "keyword")) return QC_KEYWORD;
    if (strstr(buf, "function") || strstr(buf, "method")) return QC_FUNCTION;
    if (strstr(buf, "string") || strstr(buf, "regex")) return QC_STRING;
    if (strstr(buf, "comment")) return QC_COMMENT;
    if (strstr(buf, "number") || strstr(buf, "float")) return QC_NUMBER;
    if (strstr(buf, "boolean")) return QC_CONSTANT;
    if (strstr(buf, "type") || strstr(buf, "class") || strstr(buf, "interface")) return QC_TYPE;
    if (strstr(buf, "constant") || strstr(buf, "null") || strstr(buf, "none")) return QC_CONSTANT;
    if (strstr(buf, "property") || strstr(buf, "field")) return QC_PROPERTY;
    if (strstr(buf, "attribute") || strstr(buf, "annotation")) return QC_ATTRIBUTE;
    if (strstr(buf, "operator")) return QC_OPERATOR;
    if (strstr(buf, "punctuation") || strstr(buf, "delimiter")) return QC_PUNCTUATION;
    if (strstr(buf, "label")) return QC_LABEL;
    if (strstr(buf, "escape")) return QC_ESCAPE;
    if (strstr(buf, "variable") || strstr(buf, "parameter")) return QC_VARIABLE;
    if (strstr(buf, "error")) return QC_ERROR;
    return QC_DEFAULT;
}

static const char* ts_read(void* payload, uint32_t byte_offset, TSPoint position,
                           uint32_t* bytes_read)
{
    mu_quill* q = (mu_quill*)payload;
    uint32_t n;
    const uint8_t* p;
    (void)position;
    p = mu_quill_span(q, byte_offset, &n);
    *bytes_read = n;
    return (const char*)p;
}

Syntax* syntax_create_for_path(const char* path)
{
    const char* dot;
    const char* ext;
    Syntax* s;
    uint32_t i, nc, qerr_off;
    TSQueryError qerr;

    if (!path) return NULL;
    dot = strrchr(path, '.');
    if (!dot) return NULL;
    ext = dot + 1;
    for (i = 0u; i < sizeof LANGS / sizeof LANGS[0]; ++i)
        if (strcmp(ext, LANGS[i].ext) == 0)
            break;
    if (i == sizeof LANGS / sizeof LANGS[0])
        return NULL;

    s = (Syntax*)MU_CALLOC(1u, sizeof *s);
    if (!s) return NULL;
    s->def = &LANGS[i];
    s->parser = ts_parser_new();
    s->cursor = ts_query_cursor_new();
    if (!s->parser || !s->cursor ||
        !ts_parser_set_language(s->parser, s->def->lang()))
    {
        syntax_destroy(s);
        return NULL;
    }
    s->query = ts_query_new(s->def->lang(), s->def->query,
                            (uint32_t)strlen(s->def->query), &qerr_off, &qerr);
    if (!s->query)
    {
        /* Highlighting is optional; parsing still works without a query. */
        s->query = NULL;
    }
    else
    {
        nc = ts_query_capture_count(s->query);
        if (nc > 256u) nc = 256u;
        for (i = 0u; i < nc; ++i)
        {
            uint32_t len;
            const char* name = ts_query_capture_name_for_id(s->query, i, &len);
            s->capture_color[i] = color_for_capture(name, len);
            s->cap_is_var[i] = (len == 8u && memcmp(name, "variable", 8u) == 0) ? 1u : 0u;
        }
    }
    s->needs_parse = true;
    return s;
}

void syntax_destroy(Syntax* s)
{
    if (!s) return;
    if (s->tree) ts_tree_delete(s->tree);
    if (s->query) ts_query_delete(s->query);
    if (s->cursor) ts_query_cursor_delete(s->cursor);
    if (s->parser) ts_parser_delete(s->parser);
    MU_FREE(s);
}

void syntax_reset(Syntax* s)
{
    if (!s) return;
    if (s->tree)
    {
        ts_tree_delete(s->tree);
        s->tree = NULL;
    }
    s->edit_version++;
    s->needs_parse = true;
}

const char* syntax_name(const Syntax* s)
{
    return s && s->def ? s->def->name : "Text";
}

void syntax_edit(Syntax* s, uint32_t start_byte, uint32_t old_end_byte,
                 uint32_t new_end_byte, TSPoint start_point,
                 TSPoint old_end_point, TSPoint new_end_point)
{
    TSInputEdit e;
    if (!s || !s->tree) return;
    e.start_byte = start_byte;
    e.old_end_byte = old_end_byte;
    e.new_end_byte = new_end_byte;
    e.start_point = start_point;
    e.old_end_point = old_end_point;
    e.new_end_point = new_end_point;
    ts_tree_edit(s->tree, &e);
    s->edit_version++;
    s->needs_parse = true;
}

bool syntax_parse(Syntax* s, mu_quill* q)
{
    TSInput input;
    TSTree* next;
    if (!s) return false;
    if (s->tree && !s->needs_parse) return true;
    input.payload = q;
    input.read = ts_read;
    input.encoding = TSInputEncodingUTF8;
    next = ts_parser_parse(s->parser, s->tree, input);
    if (!next)
        return false;
    if (s->tree)
        ts_tree_delete(s->tree);
    s->tree = next;
    s->parsed_version = s->edit_version;
    s->needs_parse = false;
    return true;
}

uint32_t syntax_highlight(Syntax* s, mu_quill* q, uint32_t start_byte,
                          uint32_t end_byte, HighlightSpan* out, uint32_t cap)
{
    TSQueryMatch m;
    TSNode root;
    uint32_t n = 0u, i, priority = 0u;

    if (!s || !s->tree || !s->query || cap == 0u)
        return 0u;
    if (s->cache_valid && s->cache_start == start_byte && s->cache_end == end_byte &&
        s->cache_edit == s->edit_version && s->cache_parsed == s->parsed_version)
    {
        uint32_t m = s->cache_n < cap ? s->cache_n : cap;
        memcpy(out, s->cache, (size_t)m * sizeof out[0]);
        return m;
    }
    /* Optimistic highlighting: do NOT blank while a reparse is pending.
     * syntax_edit() already called ts_tree_edit(), which shifts every node's
     * byte range into the new buffer coordinates, so querying the edit-adjusted
     * tree keeps existing tokens colored and correctly aligned during the
     * debounce window. Only the freshly edited span is briefly uncolored until
     * the incremental reparse lands. Blanking here (returning 0) was the cause
     * of the whole-region color flicker on every keystroke. */
    root = ts_tree_root_node(s->tree);
    ts_query_cursor_set_byte_range(s->cursor, start_byte, end_byte);
    ts_query_cursor_exec(s->cursor, s->query, root);
    while (ts_query_cursor_next_match(s->cursor, &m))
    {
        for (i = 0u; i < m.capture_count; ++i)
        {
            const TSQueryCapture* c = &m.captures[i];
            uint32_t a = ts_node_start_byte(c->node);
            uint32_t b = ts_node_end_byte(c->node);
            if (a < start_byte) a = start_byte;
            if (b > end_byte) b = end_byte;
            if (a >= b || n >= cap) continue;
            out[n].start = a;
            out[n].end = b;
            out[n].color = c->index < 256u ? s->capture_color[c->index] : QC_DEFAULT;
            if (c->index < 256u && s->cap_is_var[c->index])
            {
                uint32_t raw_a = ts_node_start_byte(c->node);
                uint32_t raw_b = ts_node_end_byte(c->node);
                uint32_t tlen = raw_b - raw_a;
                if (tlen >= 1u && tlen <= 64u && raw_a >= start_byte && raw_b <= end_byte)
                {
                    char tok[64];
                    mu_quill_text(q, raw_a, tlen, tok);
                    if (is_all_caps(tok, tlen)) out[n].color = QC_CONSTANT;
                }
            }
            {
                uint32_t len = b - a;
                uint32_t plen = len > 65535u ? 65535u : len;
                uint32_t pri = m.pattern_index;
                /* Longer spans first; for equal length, later query patterns
                 * win (pattern_index), not tree-walk order. This makes
                 * function/keyword captures stable against (identifier)
                 * @variable regardless of match enumeration order. */
                s->keys[n] = ((65535u - plen) << 16) | pri;
                s->pri[n] = (uint16_t)pri;
                s->range_keys[n] = ((uint64_t)a << 32) | b;
            }
            (void)priority;
            ++n;
        }
    }
    (void)q;
    if (n > 1u)
    {
        uint32_t w = 0u;
        /* First collapse exact duplicate ranges by highest query priority.
         * Sorting by range makes duplicates adjacent regardless of length. */
        for (i = 0u; i < n; ++i) s->order[i] = i;
        mu_sort_indices_u64(s->range_keys, s->order, n);
        memcpy(s->tmp, out, (size_t)n * sizeof out[0]);
        for (i = 0u; i < n; ++i)
        {
            uint32_t idx = s->order[i];
            if (w > 0u && out[w - 1u].start == s->tmp[idx].start && out[w - 1u].end == s->tmp[idx].end)
            {
                if (s->pri[idx] >= s->pri[s->order[i - 1u]])
                    out[w - 1u].color = s->tmp[idx].color;
            }
            else
            {
                out[w] = s->tmp[idx];
                s->keys[w] = s->keys[idx];
                s->pri[w] = s->pri[idx];
                ++w;
            }
        }
        n = w;
        /* Paint order: longer spans first, higher priority later within a
         * length so shorter/inner captures override outer ones. */
        for (i = 0u; i < n; ++i) s->order[i] = i;
        mu_sort_indices_u32(s->keys, s->order, n);
        for (i = 0u; i < n; ++i) s->tmp[i] = out[s->order[i]];
        memcpy(out, s->tmp, (size_t)n * sizeof out[0]);
    }
    s->cache_n = n;
    s->cache_start = start_byte;
    s->cache_end = end_byte;
    s->cache_edit = s->edit_version;
    s->cache_parsed = s->parsed_version;
    memcpy(s->cache, out, (size_t)n * sizeof out[0]);
    s->cache_valid = true;
    return n;
}

static bool symbol_type(const char* t, uint8_t* kind)
{
    if (strcmp(t, "function_definition") == 0 || strcmp(t, "function_item") == 0 ||
        strcmp(t, "function_declaration") == 0 || strcmp(t, "function_signature") == 0)
    { *kind = 1; return true; }
    if (strcmp(t, "method_definition") == 0 || strcmp(t, "method_declaration") == 0)
    { *kind = 3; return true; }
    if (strcmp(t, "class_definition") == 0 || strcmp(t, "class_declaration") == 0 ||
        strcmp(t, "class_specifier") == 0 || strcmp(t, "struct_specifier") == 0 ||
        strcmp(t, "struct_item") == 0 || strcmp(t, "enum_specifier") == 0 ||
        strcmp(t, "enum_item") == 0 || strcmp(t, "enum_declaration") == 0 ||
        strcmp(t, "type_item") == 0 || strcmp(t, "type_alias_declaration") == 0 ||
        strcmp(t, "trait_item") == 0 || strcmp(t, "interface_declaration") == 0)
    { *kind = 2; return true; }
    if (strcmp(t, "impl_item") == 0 || strcmp(t, "mod_item") == 0 ||
        strcmp(t, "module") == 0 || strcmp(t, "namespace_definition") == 0)
    { *kind = 5; return true; }
    if (strcmp(t, "const_item") == 0 || strcmp(t, "static_item") == 0 ||
        strcmp(t, "lexical_declaration") == 0 || strcmp(t, "variable_declaration") == 0)
    { *kind = 4; return true; }
    return false;
}

static TSNode find_name_node(TSNode node)
{
    TSNode n = ts_node_child_by_field_name(node, "name", 4u);
    uint32_t i, nc;
    if (!ts_node_is_null(n)) return n;
    n = ts_node_child_by_field_name(node, "declarator", 10u);
    if (!ts_node_is_null(n)) return find_name_node(n);
    nc = ts_node_named_child_count(node);
    for (i = 0u; i < nc; ++i)
    {
        TSNode c = ts_node_named_child(node, i);
        const char* t = ts_node_type(c);
        if (strcmp(t, "identifier") == 0 || strcmp(t, "field_identifier") == 0 ||
            strcmp(t, "type_identifier") == 0 || strcmp(t, "property_identifier") == 0)
            return c;
    }
    return node;
}

static void symbol_walk(TSNode node, mu_quill* q, QuillSymbol* out, uint32_t cap, uint32_t* n)
{
    uint32_t i, nc;
    uint8_t kind;
    const char* t = ts_node_type(node);
    if (*n < cap && symbol_type(t, &kind))
    {
        TSNode name = find_name_node(node);
        uint32_t a = ts_node_start_byte(name), b = ts_node_end_byte(name);
        uint32_t len = b - a;
        if (len > 0u && len < sizeof out[*n].name)
        {
            QuillSymbol* s = &out[*n];
            mu_quill_text(q, a, len, s->name);
            s->name[len] = 0;
            s->line = ts_node_start_point(node).row;
            s->offset = ts_node_start_byte(node);
            s->kind = kind;
            (*n)++;
        }
    }
    nc = ts_node_named_child_count(node);
    for (i = 0u; i < nc && *n < cap; ++i)
        symbol_walk(ts_node_named_child(node, i), q, out, cap, n);
}

uint32_t syntax_symbols(Syntax* s, mu_quill* q, QuillSymbol* out, uint32_t cap)
{
    uint32_t n = 0u;
    if (!s || !s->tree || !q || cap == 0u) return 0u;
    symbol_walk(ts_tree_root_node(s->tree), q, out, cap, &n);
    return n;
}

bool doc_init(Document* d, size_t reserve_bytes)
{
    memset(d, 0, sizeof *d);
    if (reserve_bytes == 0u)
        reserve_bytes = 64u << 20;
    if (!mu_quill_init(&d->q, reserve_bytes))
        return false;
    if (!mu_vm_arena_init(&d->payload, 64u << 20, 64u << 10))
    {
        mu_quill_destroy(&d->q);
        return false;
    }
    mu_small_vec_init_static(&d->undo, sizeof(UndoOp), 64u, d->undo_inline);
    mu_small_vec_init_static(&d->redo, sizeof(UndoOp), 64u, d->redo_inline);
    d->syntax = NULL;
    return true;
}

void doc_destroy(Document* d)
{
    if (!d) return;
    syntax_destroy(d->syntax);
    d->syntax = NULL;
    mu_small_vec_destroy(&d->undo);
    mu_small_vec_destroy(&d->redo);
    mu_vm_arena_destroy(&d->payload);
    mu_quill_destroy(&d->q);
}

void doc_attach_syntax(Document* d, Syntax* s)
{
    if (d->syntax && d->syntax != s)
        syntax_destroy(d->syntax);
    d->syntax = s;
}

bool doc_set_text(Document* d, const char* text, uint32_t len)
{
    if (d->q.text_len != 0u && !mu_quill_erase(&d->q, 0u, d->q.text_len))
        return false;
    if (!mu_quill_load(&d->q, text, len))
        return false;
    d->anchor = d->cursor = 0u;
    d->prefer_col = 0u;
    d->dirty = false;
    d->version++;
    mu_small_vec_clear(&d->undo);
    mu_small_vec_clear(&d->redo);
    mu_vm_arena_reset(&d->payload);
    if (d->syntax)
        syntax_reset(d->syntax);
    return true;
}

bool doc_load_file(Document* d, const char* path)
{
    FILE* f;
    long n;
    char* buf;
    bool ok;

    f = fopen(path, "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n < 0) { fclose(f); return false; }
    {
        size_t reserved = d->q.arena.region.base ? d->q.arena.region.reserved : d->q.fb_size;
        if ((size_t)n + (4u << 20) > reserved)
        {
            size_t new_reserve = (size_t)n + (64u << 20);
            mu_quill_destroy(&d->q);
            if (!mu_quill_init(&d->q, new_reserve))
            {
                fclose(f);
                return false;
            }
        }
    }
    buf = (char*)MU_MALLOC((size_t)n + 1u);
    if (!buf) { fclose(f); return false; }
    if (fread(buf, 1u, (size_t)n, f) != (size_t)n)
    {
        MU_FREE(buf);
        fclose(f);
        return false;
    }
    fclose(f);
    buf[n] = 0;
    ok = doc_set_text(d, buf, (uint32_t)n);
    MU_FREE(buf);
    if (ok)
    {
        snprintf(d->path, sizeof d->path, "%s", path);
        doc_attach_syntax(d, syntax_create_for_path(path));
        if (d->syntax)
            syntax_parse(d->syntax, &d->q);
    }
    return ok;
}

bool doc_save_file(Document* d, const char* path)
{
    FILE* f;
    uint32_t off = 0u;
    const char* p = (path && path[0]) ? path : d->path;
    if (!p || !p[0]) return false;
    f = fopen(p, "wb");
    if (!f) return false;
    while (off < d->q.text_len)
    {
        uint32_t n;
        const uint8_t* s = mu_quill_span(&d->q, off, &n);
        if (!s || n == 0u) { fclose(f); return false; }
        if (fwrite(s, 1u, n, f) != n) { fclose(f); return false; }
        off += n;
    }
    if (fclose(f) != 0) return false;
    if (path && path[0] && path != d->path)
        snprintf(d->path, sizeof d->path, "%s", path);
    d->dirty = false;
    return true;
}

uint32_t doc_sel_start(const Document* d)
{
    return d->anchor < d->cursor ? d->anchor : d->cursor;
}

uint32_t doc_sel_end(const Document* d)
{
    return d->anchor > d->cursor ? d->anchor : d->cursor;
}

void doc_set_cursor(Document* d, uint32_t off, bool extend)
{
    if (off > d->q.text_len) off = d->q.text_len;
    d->cursor = off;
    if (!extend) d->anchor = off;
    {
        mu_quill_cursor c = mu_quill_offset_to_cursor(&d->q, off);
        d->prefer_col = c.col;
    }
}

void doc_select_all(Document* d)
{
    d->anchor = 0u;
    d->cursor = d->q.text_len;
}

void doc_move_line(Document* d, int delta, bool extend)
{
    mu_quill_cursor c = mu_quill_offset_to_cursor(&d->q, d->cursor);
    uint32_t line = c.line;
    if (delta < 0)
        line = (uint32_t)(-delta) > line ? 0u : line - (uint32_t)(-delta);
    else
    {
        uint32_t n = d->q.nlines;
        line = (uint32_t)delta >= n - line ? n - 1u : line + (uint32_t)delta;
    }
    doc_set_cursor(d, mu_quill_cursor_to_offset(&d->q, line, d->prefer_col), extend);
}

void doc_move_col(Document* d, int delta, bool extend)
{
    mu_quill_cursor c = mu_quill_offset_to_cursor(&d->q, d->cursor);
    uint32_t lo = mu_quill_line_offset(&d->q, c.line);
    uint32_t hi = (c.line + 1u < d->q.nlines)
        ? mu_quill_line_offset(&d->q, c.line + 1u) - 1u
        : d->q.text_len;
    uint8_t buf[QUILL_MAX_LINE];
    uint32_t n, col, off;

    if (delta > 0 && d->cursor >= hi)
    {
        if (c.line + 1u < d->q.nlines)
            doc_set_cursor(d, hi + 1u, extend);
        return;
    }
    if (delta < 0 && d->cursor <= lo)
    {
        if (c.line > 0u)
            doc_set_cursor(d, lo - 1u, extend);
        return;
    }
    n = mu_quill_line_text(&d->q, c.line, (char*)buf, sizeof buf);
    col = d->cursor - lo;
    if (col > n) col = n;
    if (delta > 0)
        off = lo + quill_utf8_next(buf, n, col);
    else
        off = lo + quill_utf8_prev(buf, n, col);
    doc_set_cursor(d, off, extend);
}

static bool is_word(uint8_t c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_' || c >= 0x80u;
}

void doc_move_word(Document* d, int delta, bool extend)
{
    mu_quill_cursor c = mu_quill_offset_to_cursor(&d->q, d->cursor);
    uint32_t lo = mu_quill_line_offset(&d->q, c.line);
    uint32_t hi = (c.line + 1u < d->q.nlines)
        ? mu_quill_line_offset(&d->q, c.line + 1u) - 1u
        : d->q.text_len;
    uint8_t buf[QUILL_MAX_LINE];
    uint32_t n = mu_quill_line_text(&d->q, c.line, (char*)buf, sizeof buf);
    uint32_t col = d->cursor - lo;
    if (col > n) col = n;
    if (delta > 0)
    {
        while (col < n && is_word(buf[col])) col++;
        while (col < n && !is_word(buf[col])) col++;
        if (col == n && hi < d->q.text_len) col = n + 1u;
    }
    else
    {
        if (col > n) col = n;
        while (col > 0u && !is_word(buf[col - 1u])) col--;
        while (col > 0u && is_word(buf[col - 1u])) col--;
    }
    doc_set_cursor(d, lo + col, extend);
}

void doc_home(Document* d, bool extend)
{
    mu_quill_cursor c = mu_quill_offset_to_cursor(&d->q, d->cursor);
    doc_set_cursor(d, mu_quill_line_offset(&d->q, c.line), extend);
}

void doc_end(Document* d, bool extend)
{
    mu_quill_cursor c = mu_quill_offset_to_cursor(&d->q, d->cursor);
    uint32_t hi = (c.line + 1u < d->q.nlines)
        ? mu_quill_line_offset(&d->q, c.line + 1u) - 1u
        : d->q.text_len;
    doc_set_cursor(d, hi, extend);
}

TSPoint doc_point(Document* d, uint32_t off)
{
    mu_quill_cursor c = mu_quill_offset_to_cursor(&d->q, off);
    TSPoint p;
    p.row = c.line;
    p.column = c.col;
    return p;
}

static char* payload_reserve(Document* d, uint32_t len, uint32_t* off)
{
    char* p;
    *off = (uint32_t)mu_vm_arena_used(&d->payload);
    if (len == 0u) return NULL;
    p = (char*)mu_vm_arena_alloc(&d->payload, len, 1u);
    if (!p) *off = UINT32_MAX;
    return p;
}

static uint32_t payload_put(Document* d, const char* text, uint32_t len)
{
    uint32_t off;
    char* p = payload_reserve(d, len, &off);
    if (len == 0u) return 0u;
    if (!p) return UINT32_MAX;
    memcpy(p, text, len);
    return off;
}

static bool perform_edit(Document* d, uint32_t off, uint32_t del_len,
                         const char* ins, uint32_t ins_len, UndoOp* op)
{
    TSPoint sp, oep, nep;
    uint32_t old_pay = 0u, new_pay = 0u;
    uint32_t anchor_before = d->anchor, cursor_before = d->cursor;

    if (off > d->q.text_len) off = d->q.text_len;
    if (del_len > d->q.text_len - off) del_len = d->q.text_len - off;

    sp  = doc_point(d, off);
    oep = doc_point(d, off + del_len);

    if (del_len != 0u)
    {
        char* old_text = payload_reserve(d, del_len, &old_pay);
        if (!old_text) return false;
        if (mu_quill_text(&d->q, off, del_len, old_text) != del_len)
            return false;
    }
    if (ins_len != 0u)
    {
        new_pay = payload_put(d, ins, ins_len);
        if (new_pay == UINT32_MAX) return false;
    }

    if (del_len != 0u && !mu_quill_erase(&d->q, off, del_len))
        return false;
    if (ins_len != 0u && !mu_quill_insert(&d->q, off, ins, ins_len))
        return false;

    nep = doc_point(d, off + ins_len);
    if (d->syntax)
        syntax_edit(d->syntax, off, off + del_len, off + ins_len, sp, oep, nep);

    d->anchor = d->cursor = off + ins_len;
    d->prefer_col = nep.column;
    d->dirty = true;
    d->version++;

    if (op)
    {
        op->off = off;
        op->old_len = del_len;
        op->new_len = ins_len;
        op->old_pay = old_pay;
        op->new_pay = new_pay;
        op->anchor_before = anchor_before;
        op->cursor_before = cursor_before;
        op->anchor_after = d->anchor;
        op->cursor_after = d->cursor;
        op->time_ms = 0u;
        op->group = d->active_group ? d->active_group : ++d->group_counter;
    }
    return true;
}

bool doc_replace(Document* d, uint32_t off, uint32_t len,
                 const char* text, uint32_t nlen, uint64_t now)
{
    UndoOp op;
    UndoOp* top;
    uint32_t n;

    if (!perform_edit(d, off, len, text, nlen, &op))
        return false;
    op.time_ms = now;

    /* Coalesce adjacent single/double byte inserts into one undo step. */
    n = mu_small_vec_count(&d->undo);
    if (len == 0u && nlen <= 2u && n > 0u && d->active_group == 0u)
    {
        top = (UndoOp*)mu_small_vec_at(&d->undo, n - 1u);
        if (top->old_len == 0u && top->off + top->new_len == off &&
            now - top->time_ms < 800u)
        {
            const char* base = (const char*)mu_vm_arena_base(&d->payload);
            uint32_t combined_len = top->new_len + nlen;
            uint32_t pay;
            char* combined = payload_reserve(d, combined_len, &pay);
            if (combined)
            {
                memcpy(combined, base + top->new_pay, top->new_len);
                memcpy(combined + top->new_len, text, nlen);
                top->new_len = combined_len;
                top->new_pay = pay;
                top->anchor_after = op.anchor_after;
                top->cursor_after = op.cursor_after;
                top->time_ms = now;
                mu_small_vec_clear(&d->redo);
                return true;
            }
        }
    }
    mu_small_vec_push(&d->undo, &op);
    mu_small_vec_clear(&d->redo);
    return true;
}

bool doc_insert(Document* d, uint32_t off, const char* text, uint32_t nlen, uint64_t now)
{
    return doc_replace(d, off, 0u, text, nlen, now);
}

bool doc_erase(Document* d, uint32_t off, uint32_t len, uint64_t now)
{
    return doc_replace(d, off, len, NULL, 0u, now);
}

static bool apply_inverse(Document* d, const UndoOp* op, bool undo)
{
    const char* base = (const char*)mu_vm_arena_base(&d->payload);
    uint32_t del_len = undo ? op->new_len : op->old_len;
    uint32_t ins_len = undo ? op->old_len : op->new_len;
    const char* ins = undo ? base + op->old_pay : base + op->new_pay;
    uint32_t anchor = undo ? op->anchor_before : op->anchor_after;
    uint32_t cursor = undo ? op->cursor_before : op->cursor_after;

    if (!perform_edit(d, op->off, del_len, ins_len ? ins : NULL, ins_len, NULL))
        return false;
    d->anchor = anchor;
    d->cursor = cursor;
    {
        mu_quill_cursor c = mu_quill_offset_to_cursor(&d->q, cursor);
        d->prefer_col = c.col;
    }
    return true;
}

bool doc_undo(Document* d)
{
    uint32_t n = mu_small_vec_count(&d->undo);
    uint32_t group;
    UndoOp op;
    if (n == 0u) return false;
    memcpy(&op, mu_small_vec_at(&d->undo, n - 1u), sizeof op);
    group = op.group;
    while (mu_small_vec_count(&d->undo) != 0u)
    {
        n = mu_small_vec_count(&d->undo);
        memcpy(&op, mu_small_vec_at(&d->undo, n - 1u), sizeof op);
        if (op.group != group) break;
        mu_small_vec_pop(&d->undo, NULL);
        if (!apply_inverse(d, &op, true))
            return false;
        mu_small_vec_push(&d->redo, &op);
    }
    return true;
}

bool doc_redo(Document* d)
{
    uint32_t n = mu_small_vec_count(&d->redo);
    uint32_t group;
    UndoOp op;
    if (n == 0u) return false;
    memcpy(&op, mu_small_vec_at(&d->redo, n - 1u), sizeof op);
    group = op.group;
    while (mu_small_vec_count(&d->redo) != 0u)
    {
        n = mu_small_vec_count(&d->redo);
        memcpy(&op, mu_small_vec_at(&d->redo, n - 1u), sizeof op);
        if (op.group != group) break;
        mu_small_vec_pop(&d->redo, NULL);
        if (!apply_inverse(d, &op, false))
            return false;
        mu_small_vec_push(&d->undo, &op);
    }
    return true;
}

void doc_begin_group(Document* d)
{
    if (d->active_group == 0u)
        d->active_group = ++d->group_counter;
}

void doc_end_group(Document* d)
{
    d->active_group = 0u;
}
#include <ctype.h>

bool quill_smartcase(const char* query)
{
    const unsigned char* p = (const unsigned char*)query;
    for (; *p; ++p)
        if (isupper(*p)) return true;
    return false;
}

static bool match_at(const uint8_t* line, uint32_t len, uint32_t at,
                     const char* q, uint32_t ql, bool cs)
{
    uint32_t i;
    if (at + ql > len) return false;
    for (i = 0u; i < ql; ++i)
    {
        uint8_t a = line[at + i];
        uint8_t b = (uint8_t)q[i];
        if (!cs)
        {
            a = (uint8_t)tolower(a);
            b = (uint8_t)tolower(b);
        }
        if (a != b) return false;
    }
    return true;
}

void quill_word_range(Document* d, uint32_t off, uint32_t* start, uint32_t* end)
{
    mu_quill_cursor c = mu_quill_offset_to_cursor(&d->q, off);
    uint32_t lo = mu_quill_line_offset(&d->q, c.line);
    uint8_t buf[QUILL_MAX_LINE];
    uint32_t n = mu_quill_line_text(&d->q, c.line, (char*)buf, sizeof buf);
    uint32_t col = off - lo, a, b;
    if (col > n) col = n;
    a = b = col;
    if (n == 0u) { *start = *end = lo; return; }
    if (b < n && (isalnum(buf[b]) || buf[b] == '_' || buf[b] >= 0x80u))
    {
        while (a > 0u && (isalnum(buf[a - 1u]) || buf[a - 1u] == '_' || buf[a - 1u] >= 0x80u)) a--;
        while (b < n && (isalnum(buf[b]) || buf[b] == '_' || buf[b] >= 0x80u)) b++;
    }
    else if (b > 0u)
    {
        a = b - 1u;
    }
    *start = lo + a;
    *end = lo + b;
}

bool quill_find(Document* d, const char* query, uint32_t from, int dir,
                uint32_t* start, uint32_t* end)
{
    uint32_t ql = (uint32_t)strlen(query);
    bool cs;
    uint32_t line, nlines, first;
    uint8_t buf[QUILL_MAX_LINE];
    mu_quill_cursor c;

    if (ql == 0u || d->q.nlines == 0u) return false;
    cs = quill_smartcase(query);
    c = mu_quill_offset_to_cursor(&d->q, from);
    line = c.line;
    nlines = d->q.nlines;
    first = line;

    for (;;)
    {
        uint32_t lo = mu_quill_line_offset(&d->q, line);
        uint32_t n = mu_quill_line_text(&d->q, line, (char*)buf, sizeof buf);
        if (dir >= 0)
        {
            uint32_t col = (line == first) ? c.col : 0u;
            uint32_t i;
            if (col > n) col = n;
            for (i = col; i + ql <= n; ++i)
                if (match_at(buf, n, i, query, ql, cs))
                {
                    *start = lo + i;
                    *end = lo + i + ql;
                    return true;
                }
        }
        else
        {
            uint32_t col = (line == first) ? c.col : n;
            uint32_t i;
            if (col > n) col = n;
            if (col >= ql)
                for (i = col - ql + 1u; i > 0u; --i)
                    if (match_at(buf, n, i - 1u, query, ql, cs))
                    {
                        *start = lo + i - 1u;
                        *end = lo + i - 1u + ql;
                        return true;
                    }
            if (col >= ql && match_at(buf, n, 0u, query, ql, cs) && col > 0u)
            {
                /* handled by loop when i==1 */
            }
        }
        if (dir >= 0) line = (line + 1u) % nlines;
        else line = line == 0u ? nlines - 1u : line - 1u;
        if (line == first) break;
    }
    return false;
}

uint32_t quill_find_all(Document* d, const char* query, uint32_t start, uint32_t end,
                        SearchRange* out, uint32_t cap)
{
    uint32_t ql = (uint32_t)strlen(query);
    bool cs;
    mu_quill_view v;
    mu_quill_line l;
    uint8_t buf[QUILL_MAX_LINE];
    uint32_t nout = 0u, line;
    mu_quill_cursor c;

    if (ql == 0u || cap == 0u) return 0u;
    cs = quill_smartcase(query);
    c = mu_quill_offset_to_cursor(&d->q, start);
    line = c.line;
    if (!mu_quill_view_start(&d->q, line, &v)) return 0u;
    while (mu_quill_view_next_text(&d->q, &v, (char*)buf, sizeof buf, &l))
    {
        uint32_t n = l.len < QUILL_MAX_LINE ? l.len : QUILL_MAX_LINE;
        uint32_t i;
        if (l.offset >= end) break;
        for (i = 0u; i + ql <= n; ++i)
        {
            uint32_t a = l.offset + i, b = a + ql;
            if (a < start || b > end) continue;
            if (match_at(buf, n, i, query, ql, cs))
            {
                out[nout].start = a;
                out[nout].end = b;
                if (++nout >= cap) return nout;
                i += ql - 1u;
            }
        }
        ++line;
    }
    return nout;
}

void ss_init(SelectionSet* ss)
{
    memset(ss, 0, sizeof *ss);
    ss->count = 1u;
}

void ss_single(SelectionSet* ss, uint32_t off)
{
    memset(ss, 0, sizeof *ss);
    ss->count = 1u;
    ss->c[0].anchor = ss->c[0].head = off;
}

void ss_from_doc(SelectionSet* ss, const Document* d)
{
    ss_single(ss, d->cursor);
    ss->c[0].anchor = d->anchor;
}

void ss_sync_doc(const SelectionSet* ss, Document* d)
{
    const SelCursor* p = &ss->c[ss->primary < ss->count ? ss->primary : 0u];
    d->anchor = p->anchor;
    d->cursor = p->head;
    d->prefer_col = p->prefer_col;
}

uint32_t ss_min(const SelCursor* c) { return c->anchor < c->head ? c->anchor : c->head; }
uint32_t ss_max(const SelCursor* c) { return c->anchor > c->head ? c->anchor : c->head; }

void ss_normalize(SelectionSet* ss)
{
    uint32_t i, j, n;
    if (ss->count == 0u) { ss_single(ss, 0u); return; }
    for (i = 1u; i < ss->count; ++i)
    {
        SelCursor t = ss->c[i];
        j = i;
        while (j > 0u && ss_min(&ss->c[j - 1u]) > ss_min(&t))
        {
            ss->c[j] = ss->c[j - 1u];
            --j;
        }
        ss->c[j] = t;
    }
    n = 0u;
    for (i = 0u; i < ss->count; ++i)
    {
        if (n > 0u && ss_min(&ss->c[i]) <= ss_max(&ss->c[n - 1u]))
        {
            uint32_t a = ss_min(&ss->c[n - 1u]);
            uint32_t b = ss_max(&ss->c[n - 1u]);
            if (ss_min(&ss->c[i]) < a) a = ss_min(&ss->c[i]);
            if (ss_max(&ss->c[i]) > b) b = ss_max(&ss->c[i]);
            ss->c[n - 1u].anchor = a;
            ss->c[n - 1u].head = b;
        }
        else
        {
            ss->c[n++] = ss->c[i];
        }
    }
    ss->count = n;
    ss->primary = 0u;
}

void ss_add(SelectionSet* ss, uint32_t anchor, uint32_t head)
{
    if (ss->count >= QUILL_MAX_CURSORS) return;
    ss->c[ss->count].anchor = anchor;
    ss->c[ss->count].head = head;
    ss->c[ss->count].prefer_col = 0u;
    ss->c[ss->count].anim_valid = false;
    ss->count++;
    ss_normalize(ss);
}

void ss_remove_last(SelectionSet* ss)
{
    if (ss->count > 1u)
        ss->count--;
    ss->primary = 0u;
}

void ss_collapse_primary(SelectionSet* ss)
{
    SelCursor p = ss->c[ss->primary < ss->count ? ss->primary : 0u];
    ss_single(ss, p.head);
}

SelCursor* ss_primary(SelectionSet* ss)
{
    return &ss->c[ss->primary < ss->count ? ss->primary : 0u];
}

const SelCursor* ss_primary_const(const SelectionSet* ss)
{
    return &ss->c[ss->primary < ss->count ? ss->primary : 0u];
}

void ss_word_at(SelectionSet* ss, Document* d, uint32_t off)
{
    uint32_t a, b;
    quill_word_range(d, off, &a, &b);
    ss_single(ss, b);
    ss->c[0].anchor = a;
    ss_sync_doc(ss, d);
}

bool ss_add_next(SelectionSet* ss, Document* d)
{
    SelCursor* p = ss_primary(ss);
    uint32_t a = ss_min(p), b = ss_max(p);
    char query[256];
    uint32_t len = b - a, s, e;
    if (len == 0u)
    {
        ss_word_at(ss, d, p->head);
        return true;
    }
    if (len >= sizeof query) return false;
    mu_quill_text(&d->q, a, len, query);
    query[len] = 0;
    if (!quill_find(d, query, b, 1, &s, &e))
        if (!quill_find(d, query, 0u, 1, &s, &e))
            return false;
    if (s == a && e == b) return false;
    ss_add(ss, s, e);
    ss_sync_doc(ss, d);
    return true;
}

bool ss_add_all(SelectionSet* ss, Document* d, uint32_t range_start, uint32_t range_end)
{
    SelCursor* p = ss_primary(ss);
    uint32_t a = ss_min(p), b = ss_max(p);
    char query[256];
    uint32_t len = b - a;
    SearchRange ranges[QUILL_MAX_CURSORS];
    uint32_t n, i;
    if (range_end == 0u) range_end = d->q.text_len;
    if (len == 0u)
    {
        quill_word_range(d, p->head, &a, &b);
        len = b - a;
    }
    if (len == 0u || len >= sizeof query) return false;
    mu_quill_text(&d->q, a, len, query);
    query[len] = 0;
    n = quill_find_all(d, query, range_start, range_end, ranges, QUILL_MAX_CURSORS);
    if (n == 0u) return false;
    ss->count = 0u;
    for (i = 0u; i < n; ++i)
    {
        ss->c[ss->count].anchor = ranges[i].start;
        ss->c[ss->count].head = ranges[i].end;
        ss->c[ss->count].anim_valid = false;
        ss->count++;
    }
    ss->primary = 0u;
    ss_sync_doc(ss, d);
    return true;
}

bool ss_replace_all(SelectionSet* ss, Document* d, const char* text, uint32_t len, uint64_t now)
{
    uint32_t offs[QUILL_MAX_CURSORS], lens[QUILL_MAX_CURSORS];
    uint32_t i;
    int64_t delta = 0;
    if (ss->count == 0u) return false;
    ss_normalize(ss);
    for (i = 0u; i < ss->count; ++i)
    {
        offs[i] = ss_min(&ss->c[i]);
        lens[i] = ss_max(&ss->c[i]) - offs[i];
    }
    doc_begin_group(d);
    for (i = ss->count; i > 0u; --i)
    {
        uint32_t k = i - 1u;
        if (!doc_replace(d, offs[k], lens[k], text, len, now))
        {
            doc_end_group(d);
            return false;
        }
    }
    doc_end_group(d);
    for (i = 0u; i < ss->count; ++i)
    {
        uint32_t pos = (uint32_t)((int64_t)offs[i] + delta + (int64_t)len);
        ss->c[i].anchor = ss->c[i].head = pos;
        ss->c[i].anim_valid = false;
        delta += (int64_t)len - (int64_t)lens[i];
    }
    ss->primary = 0u;
    ss_sync_doc(ss, d);
    return true;
}

#include <ft2build.h>
#include FT_FREETYPE_H
#include <hb.h>
#include <hb-ft.h>
#include <math.h>
#include <dirent.h>
#include <sys/stat.h>
#include <strings.h>
#include <ctype.h>

#define FONT_MAX_FACES   8u
#define FONT_SHAPE_CAP   8192u
#define FONT_ATLAS_CAP   16384u
#define FONT_SUBPIXEL    4u
#define FONT_MAX_CANDIDATES 64u
/* Shaped-line cache budget. The shape arena reserves 64 MiB of address space,
 * but only what is touched becomes resident, and shape_reset() rewinds the
 * arena WITHOUT releasing pages -- so the resident high-water is set by this
 * budget, not by the 64 MiB reservation. The old 48 MiB budget let that
 * high-water reach ~4 MiB and never return it. 2 MiB keeps ~500 full-width
 * lines (2x the ~256-row viewport, so overlays and splits still hit) and
 * measured 11.2 -> 8.1 MiB peak RSS over 20k distinct lines with no
 * measurable frame-time cost (0.026 ms/frame, 600x256-row viewport). */
#define FONT_SHAPE_BYTES (2u << 20)

typedef struct FontFace
{
    FT_Face   ft;
    hb_font_t* hb;
    char      path[512];
} FontFace;

typedef struct ShapeEntry
{
    uint64_t key;
    uint32_t offset;
    uint32_t count;
    uint32_t text_offset; /* source bytes, compared on lookup */
    uint32_t len;         /* source bytes; validated on lookup */
    uint32_t tab_width;   /* tab expansion used for this shape */
} ShapeEntry;

struct FontSystem
{
    FT_Library    ft;
    FontFace      faces[FONT_MAX_FACES];
    uint32_t      nfaces;
    uint32_t      size_px;
    uint32_t      scale;
    float         line_height;
    float         baseline;
    float         advance;

    uint8_t*      atlas_pixels;
    uint32_t      atlas_size;
    AtlasEntry*   entries;
    uint32_t      nentries;
    uint32_t      entry_cap;
    mu_ht_u64_u32_t atlas_map;
    uint32_t        shelf_x, shelf_y, shelf_h;
    uint32_t        generation;
    DirtyRect       dirty[512];
    uint32_t        ndirty;

    mu_ht_u64_u32_t shape_map;
    ShapeEntry*   shapes;
    uint32_t      nshapes;
    mu_vm_arena   shape_arena;
    hb_buffer_t*  hb_buf;
};

static uint64_t hash_bytes(const uint8_t* s, uint32_t n, uint64_t seed)
{
    uint64_t h = 1469598103934665603ull ^ seed;
    uint32_t i;
    for (i = 0u; i < n; ++i)
    {
        h ^= s[i];
        h *= 1099511628211ull;
    }
    return h;
}

/* Font discovery without fontconfig.
 *
 * fontconfig used to resolve the FALLBACK face (and, via FcNameParse, was the
 * reason a user-specified family worked at all). It costs a process-wide config
 * load plus libexpat, libpng, libbz2 and libbrotlidec, and it was only ever
 * consulted for the secondary face -- the primary face was always a hardcoded
 * path. Dropping it removes that whole dependency chain and lets the same code
 * path report a useful error instead of failing to start.
 *
 * Search order, first hit wins:
 *   1. $QUILL_FONT             explicit file path, trusted as given
 *   2. $XDG_DATA_HOME/quill/fonts and ~/.local/share/quill/fonts  user faces
 *   3. the compiled-in list below (distro package locations)
 *   4. a scan of the usual system font directories
 *
 * The scan is deliberately shallow and only accepts .ttf, .otf and .ttc
 * files, which is a handful of readdir calls: no config parse, no cache. */
#define QUILL_FONT_DIRS_MAX 8

static const char* const SYS_FONT_DIRS[] = {
    "/usr/share/fonts",
    "/usr/local/share/fonts",
    "~/.local/share/fonts",
    "~/.fonts",
    "/usr/share/fonts/truetype",
    "/usr/share/fonts/opentype",
    "/System/Library/Fonts",
    "/Library/Fonts",
};

typedef struct FontPathList
{
    char   item[FONT_MAX_CANDIDATES][512];
    size_t n;
} FontPathList;

static void list_push(FontPathList* l, const char* path)
{
    size_t i;
    if (!path || !path[0] || l->n >= FONT_MAX_CANDIDATES) return;
    for (i = 0u; i < l->n; ++i)
        if (strcmp(l->item[i], path) == 0) return;
    snprintf(l->item[l->n], sizeof l->item[l->n], "%s", path);
    l->n++;
}

static bool has_font_ext(const char* name)
{
    size_t n;
    if (!name) return false;
    n = strlen(name);
    if (n < 4u) return false;
    return strcasecmp(name + n - 4u, ".ttf") == 0 ||
           strcasecmp(name + n - 4u, ".otf") == 0 ||
           strcasecmp(name + n - 4u, ".ttc") == 0;
}

static void expand_home(char* out, size_t cap, const char* path)
{
    const char* home;
    if (path[0] != '~') { snprintf(out, cap, "%.*s", (int)(cap - 1u), path); return; }
    home = getenv("HOME");
    if (!home) home = "";
    snprintf(out, cap, "%.*s%s", (int)(cap / 2u), home, path + 1);
}

/* Shallow recursive collect of font files under `dir` (depth-limited so a
 * pathological tree cannot stall startup). */
static void scan_dir(FontPathList* l, const char* dir, int depth)
{
    char real[512];
    DIR* d;
    struct dirent* e;
    if (depth <= 0) return;
    expand_home(real, sizeof real, dir);
    d = opendir(real);
    if (!d) return;
    while ((e = readdir(d)) != NULL)
    {
        char path[512];
        struct stat st;
        if (e->d_name[0] == '.') continue;
        snprintf(path, sizeof path, "%.*s/%.*s",
                 (int)(sizeof path / 2u), real,
                 (int)(sizeof path / 2u - 2u), e->d_name);
        if (stat(path, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) scan_dir(l, path, depth - 1);
        else if (S_ISREG(st.st_mode) && has_font_ext(e->d_name)) list_push(l, path);
    }
    closedir(d);
}

/* True if `name` (lowercased, no separators) appears in the basename. */
static bool name_matches(const char* path, const char* needle)
{
    const char* base = strrchr(path, '/');
    char low[512];
    size_t i;
    base = base ? base + 1 : path;
    snprintf(low, sizeof low, "%.*s", (int)(sizeof low - 1u), base);
    for (i = 0u; low[i]; ++i) low[i] = (char)tolower((unsigned char)low[i]);
    return strstr(low, needle) != NULL;
}

static void collect_candidates(FontPathList* l, bool monospace)
{
    static const char* const MONO_NEEDLES[] = {
        "fira code", "firacode", "jetbrainsmono", "jetbrains mono",
        "notosansmono", "noto sans mono", "dejavusansmono", "dejavu sans mono",
        "liberationmono", "sourcecodepro", "source code pro", "cascadia",
        "iosevka", "hack", "ubuntumono", "courier",
    };
    static const char* const MONO_FILES[] = {
        "/usr/share/fonts/truetype/fira-code/FiraCode-Regular.ttf",
        "/usr/share/fonts/TTF/FiraCode-Regular.ttf",
        "/usr/share/fonts/truetype/JetBrainsMono/JetBrainsMono-Regular.ttf",
        "/usr/share/fonts/TTF/JetBrainsMono-Regular.ttf",
        "/usr/share/fonts/truetype/noto/NotoSansMono-Regular.ttf",
        "/usr/share/fonts/TTF/NotoSansMono-Regular.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf",
        "/usr/share/fonts/TTF/DejaVuSansMono.ttf",
    };
    static const char* const FALLBACK_FILES[] = {
        "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf",
        "/usr/share/fonts/TTF/NotoSans-Regular.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/TTF/DejaVuSans.ttf",
    };
    size_t i;
    const char* env = getenv(monospace ? "QUILL_FONT_MONO" : "QUILL_FONT");
    if (env && env[0]) list_push(l, env);
    {
        const char* xdg = getenv("XDG_DATA_HOME");
        char dir[512];
        if (xdg && xdg[0]) { snprintf(dir, sizeof dir, "%s/quill/fonts", xdg); scan_dir(l, dir, 2); }
        scan_dir(l, "~/.local/share/quill/fonts", 2);
    }
    if (monospace)
        for (i = 0u; i < sizeof MONO_FILES / sizeof MONO_FILES[0]; ++i) list_push(l, MONO_FILES[i]);
    else
        for (i = 0u; i < sizeof FALLBACK_FILES / sizeof FALLBACK_FILES[0]; ++i) list_push(l, FALLBACK_FILES[i]);

    /* Only pay for the directory scan if the well-known paths were all absent
     * or unusable; the caller re-runs this lazily on failure. */
    for (i = 0u; i < sizeof SYS_FONT_DIRS / sizeof SYS_FONT_DIRS[0]; ++i)
        scan_dir(l, SYS_FONT_DIRS[i], 3);

    /* Prefer faces whose basename looks monospace; keep the rest as a last
     * resort because ft.c verifies FT_IS_FIXED_WIDTH before accepting one. */
    if (monospace && l->n > 1u)
    {
        char tmp[FONT_MAX_CANDIDATES][512];
        size_t nt = 0u, k;
        for (k = 0u; k < l->n; ++k)
            for (i = 0u; i < sizeof MONO_NEEDLES / sizeof MONO_NEEDLES[0]; ++i)
                if (name_matches(l->item[k], MONO_NEEDLES[i]))
                {
                    snprintf(tmp[nt], sizeof tmp[nt], "%s", l->item[k]);
                    nt++;
                    break;
                }
        for (k = 0u; k < l->n && nt < FONT_MAX_CANDIDATES; ++k)
        {
            size_t j; bool dup = false;
            for (j = 0u; j < nt; ++j) if (strcmp(tmp[j], l->item[k]) == 0) { dup = true; break; }
            if (!dup) { snprintf(tmp[nt], sizeof tmp[nt], "%s", l->item[k]); nt++; }
        }
        for (k = 0u; k < nt; ++k)
            snprintf(l->item[k], sizeof l->item[k], "%.*s",
                     (int)(sizeof l->item[k] - 1u), tmp[k]);
        l->n = nt;
    }
}

static bool load_face(FontSystem* fs, const char* path, bool fixed_width)
{
    FontFace* f;
    if (fs->nfaces >= FONT_MAX_FACES) return false;
    f = &fs->faces[fs->nfaces];
    if (FT_New_Face(fs->ft, path, 0, &f->ft) != 0)
        return false;
    /* Verify the actual face, not just fontconfig's ranking. A proportional
     * primary silently corrupts both editor and terminal cell alignment. */
    if (fixed_width && !FT_IS_FIXED_WIDTH(f->ft))
    {
        FT_Done_Face(f->ft);
        f->ft = NULL;
        return false;
    }
    snprintf(f->path, sizeof f->path, "%s", path);
    if (FT_Set_Pixel_Sizes(f->ft, 0, fs->size_px * fs->scale) != 0)
    {
        FT_Done_Face(f->ft);
        return false;
    }
    f->hb = hb_ft_font_create_referenced(f->ft);
    if (!f->hb)
    {
        FT_Done_Face(f->ft);
        return false;
    }
    hb_ft_font_set_load_flags(f->hb, FT_LOAD_TARGET_LIGHT);
    fs->nfaces++;
    return true;
}

static void recompute_metrics(FontSystem* fs)
{
    FT_Face f = fs->faces[0].ft;
    float ascent = (float)(f->size->metrics.ascender >> 6);
    float descent = (float)(-(f->size->metrics.descender >> 6));
    float height = (float)(f->size->metrics.height >> 6);
    FT_UInt gi = FT_Get_Char_Index(f, 'M');
    fs->baseline = ascent;
    fs->line_height = quill_ceilf(height > ascent + descent ? height : ascent + descent);
    fs->advance = 0.0f;
    if (gi && FT_Load_Glyph(f, gi, FT_LOAD_TARGET_LIGHT) == 0)
        fs->advance = (float)(f->glyph->advance.x >> 6);
    if (fs->advance <= 0.0f)
        fs->advance = (float)(fs->size_px * fs->scale) * 0.6f;
}

static void atlas_reset(FontSystem* fs)
{
    memset(fs->atlas_pixels, 0, (size_t)fs->atlas_size * fs->atlas_size);
    fs->nentries = 0u;
    fs->shelf_x = fs->shelf_y = fs->shelf_h = 0u;
    fs->generation++;
    mu_ht_u64_u32_clear(&fs->atlas_map);
    fs->ndirty = 1u;
    fs->dirty[0].x = 0u;
    fs->dirty[0].y = 0u;
    fs->dirty[0].w = fs->atlas_size;
    fs->dirty[0].h = fs->atlas_size;
}

static bool atlas_upgrade(FontSystem* fs)
{
    uint32_t old_size = fs->atlas_size;
    uint32_t new_size = old_size * 2u;
    uint32_t y;
    uint8_t* pixels;
    if (old_size == 0u || new_size > QUILL_ATLAS_SIZE) return false;
    if (new_size > QUILL_ATLAS_SIZE) new_size = QUILL_ATLAS_SIZE;
    pixels = (uint8_t*)MU_CALLOC((size_t)new_size * new_size, 1u);
    if (!pixels) return false;
    for (y = 0u; y < old_size; ++y)
        memcpy(pixels + (size_t)y * new_size,
               fs->atlas_pixels + (size_t)y * old_size, old_size);
    MU_FREE(fs->atlas_pixels);
    fs->atlas_pixels = pixels;
    fs->atlas_size = new_size;
    fs->generation++;
    fs->ndirty = 1u;
    fs->dirty[0].x = 0u;
    fs->dirty[0].y = 0u;
    fs->dirty[0].w = new_size;
    fs->dirty[0].h = new_size;
    return true;
}

static void atlas_init(FontSystem* fs)
{
    /* atlas_pixels comes from MU_CALLOC, so it is already zero.  Do not
     * touch all 1 MiB or mark it fully dirty: the first glyphs will add
     * small dirty rectangles and upload only what the frame samples.
     * If the small atlas fills, atlas_upgrade() grows it to 2048x2048,
     * mirroring the old pixels and preserving existing entries. */
    fs->atlas_size = QUILL_ATLAS_SMALL_SIZE;
    fs->nentries = 0u;
    fs->shelf_x = fs->shelf_y = fs->shelf_h = 0u;
    fs->generation = 1u;
    mu_ht_u64_u32_clear(&fs->atlas_map);
    fs->ndirty = 0u;
}

static void shape_reset(FontSystem* fs)
{
    mu_vm_arena_reset(&fs->shape_arena);
    mu_ht_u64_u32_clear(&fs->shape_map);
    fs->nshapes = 0u;
}

FontSystem* font_create(uint32_t size_px, uint32_t scale)
{
    FontSystem* fs;
    FontPathList* list;
    size_t ci;
    bool fallback_loaded = false;

    fs = (FontSystem*)MU_CALLOC(1u, sizeof *fs);
    if (!fs) return NULL;
    fs->size_px = size_px ? size_px : 16u;
    fs->scale = scale ? scale : 1u;
    if (FT_Init_FreeType(&fs->ft) != 0)
        goto fail;

    /* Candidate discovery is shared by both faces. Allocated once and freed
     * before returning so it never occupies a permanent slot. */
    list = (FontPathList*)MU_CALLOC(1u, sizeof *list);
    if (!list) goto fail;

    /* Primary face: the first candidate that actually loads and reports
     * FT_IS_FIXED_WIDTH. A proportional primary would corrupt editor and
     * terminal cell alignment, so it is rejected rather than used. */
    collect_candidates(list, true);
    for (ci = 0u; ci < list->n && fs->nfaces == 0u; ++ci)
    {
        FontFace* f = &fs->faces[0];
        if (FT_New_Face(fs->ft, list->item[ci], 0, &f->ft) != 0)
            continue;
        if (!FT_IS_FIXED_WIDTH(f->ft) ||
            FT_Set_Pixel_Sizes(f->ft, 0, fs->size_px * fs->scale) != 0)
        {
            FT_Done_Face(f->ft);
            f->ft = NULL;
            continue;
        }
        f->hb = hb_ft_font_create_referenced(f->ft);
        if (!f->hb)
        {
            FT_Done_Face(f->ft);
            f->ft = NULL;
            continue;
        }
        hb_ft_font_set_load_flags(f->hb, FT_LOAD_TARGET_LIGHT);
        snprintf(f->path, sizeof f->path, "%s", list->item[ci]);
        fs->nfaces = 1u;
    }
    if (fs->nfaces == 0u)
    {
        fprintf(stderr,
                "quill: no monospace font found. Install one (e.g. "
                "fonts-jetbrains-mono or fonts-firacode) or set QUILL_FONT_MONO "
                "to a .ttf path.\n");
        MU_FREE(list);
        goto fail;
    }

    /* Secondary face for glyphs the primary lacks. Optional: an editor with
     * only a monospace face still renders every ASCII codepoint. */
    list->n = 0u;
    collect_candidates(list, false);
    for (ci = 0u; ci < list->n; ++ci)
    {
        if (strcmp(list->item[ci], fs->faces[0].path) == 0) continue;
        if (load_face(fs, list->item[ci], false))
        {
            fallback_loaded = true;
            break;
        }
    }
    MU_FREE(list);
    (void)fallback_loaded; /* absence is fine: primary covers ASCII */

    fs->atlas_pixels = (uint8_t*)MU_CALLOC((size_t)QUILL_ATLAS_SMALL_SIZE * QUILL_ATLAS_SMALL_SIZE, 1u);
    fs->entry_cap = 1024u;
    fs->entries = (AtlasEntry*)MU_MALLOC((size_t)fs->entry_cap * sizeof *fs->entries);
    fs->shapes = (ShapeEntry*)MU_MALLOC((size_t)FONT_SHAPE_CAP * sizeof *fs->shapes);
    if (!fs->atlas_pixels || !fs->entries || !fs->shapes)
        goto fail;
    mu_ht_u64_u32_init(&fs->atlas_map);
    mu_ht_u64_u32_init(&fs->shape_map);
    if (!mu_ht_u64_u32_reserve(&fs->atlas_map, FONT_ATLAS_CAP)) goto fail;
    if (!mu_ht_u64_u32_reserve(&fs->shape_map, FONT_SHAPE_CAP)) goto fail;
    if (!mu_vm_arena_init(&fs->shape_arena, 64u << 20, 64u << 10)) goto fail;
    fs->hb_buf = hb_buffer_create();
    if (!fs->hb_buf) goto fail;
    recompute_metrics(fs);
    atlas_init(fs);
    quill_trim_allocator();
    return fs;

fail:
    font_destroy(fs);
    return NULL;
}

void font_destroy(FontSystem* fs)
{
    uint32_t i;
    if (!fs) return;
    for (i = 0u; i < fs->nfaces; ++i)
    {
        if (fs->faces[i].hb) hb_font_destroy(fs->faces[i].hb);
        if (fs->faces[i].ft) FT_Done_Face(fs->faces[i].ft);
    }
    mu_ht_u64_u32_destroy(&fs->atlas_map);
    mu_ht_u64_u32_destroy(&fs->shape_map);
    if (fs->hb_buf) hb_buffer_destroy(fs->hb_buf);
    mu_vm_arena_destroy(&fs->shape_arena);
    MU_FREE(fs->atlas_pixels);
    MU_FREE(fs->entries);
    MU_FREE(fs->shapes);
    if (fs->ft) FT_Done_FreeType(fs->ft);
    MU_FREE(fs);
}

void font_set_size(FontSystem* fs, uint32_t size_px, uint32_t scale)
{
    uint32_t i;
    if (!fs) return;
    size_px = size_px ? size_px : 16u;
    scale = scale ? scale : 1u;
    if (fs->size_px == size_px && fs->scale == scale) return;
    fs->size_px = size_px;
    fs->scale = scale;
    for (i = 0u; i < fs->nfaces; ++i)
    {
        FT_Set_Pixel_Sizes(fs->faces[i].ft, 0, size_px * scale);
        hb_ft_font_changed(fs->faces[i].hb);
    }
    recompute_metrics(fs);
    atlas_reset(fs);
    shape_reset(fs);
}

uint32_t font_size(const FontSystem* fs) { return fs->size_px * fs->scale; }
float font_line_height(const FontSystem* fs) { return fs->line_height; }
float font_baseline(const FontSystem* fs) { return fs->baseline; }
float font_advance(const FontSystem* fs) { return fs->advance; }
uint32_t font_atlas_width(const FontSystem* fs) { return fs ? fs->atlas_size : QUILL_ATLAS_SMALL_SIZE; }
uint32_t font_atlas_height(const FontSystem* fs) { return fs ? fs->atlas_size : QUILL_ATLAS_SMALL_SIZE; }
const uint8_t* font_atlas_pixels(const FontSystem* fs) { return fs->atlas_pixels; }
uint32_t font_atlas_dirty_count(const FontSystem* fs) { return fs->ndirty; }
const DirtyRect* font_atlas_dirty(const FontSystem* fs) { return fs->dirty; }
void font_atlas_clear_dirty(FontSystem* fs) { fs->ndirty = 0u; }
uint32_t font_atlas_generation(const FontSystem* fs) { return fs->generation; }

static uint64_t atlas_key(uint16_t face, uint32_t glyph, uint32_t size, uint32_t phase)
{
    return (uint64_t)face | ((uint64_t)glyph << 8) |
           ((uint64_t)size << 40) | ((uint64_t)phase << 56);
}

static bool atlas_pack(FontSystem* fs, uint32_t w, uint32_t h,
                       uint32_t* x, uint32_t* y)
{
    if (w > QUILL_ATLAS_SIZE || h > QUILL_ATLAS_SIZE)
        return false;
    if (fs->shelf_x + w > fs->atlas_size)
    {
        fs->shelf_y += fs->shelf_h;
        fs->shelf_x = 0u;
        fs->shelf_h = 0u;
    }
    if (fs->shelf_y + h > fs->atlas_size)
    {
        if (fs->atlas_size < QUILL_ATLAS_SIZE && atlas_upgrade(fs))
        {
            /* The upgraded atlas preserves old entries and shelves, so the
             * pending glyph can be packed immediately. */
        }
        else
        {
            atlas_reset(fs);
            if (h > fs->atlas_size) return false;
        }
    }
    *x = fs->shelf_x;
    *y = fs->shelf_y;
    fs->shelf_x += w;
    if (h > fs->shelf_h) fs->shelf_h = h;
    return true;
}

static void add_dirty(FontSystem* fs, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    if (fs->ndirty >= sizeof fs->dirty / sizeof fs->dirty[0])
    {
        /* Merge into a full upload rather than dropping updates. */
        fs->ndirty = 1u;
        fs->dirty[0].x = 0u;
        fs->dirty[0].y = 0u;
        fs->dirty[0].w = fs->atlas_size;
        fs->dirty[0].h = fs->atlas_size;
        return;
    }
    fs->dirty[fs->ndirty].x = x;
    fs->dirty[fs->ndirty].y = y;
    fs->dirty[fs->ndirty].w = w;
    fs->dirty[fs->ndirty].h = h;
    fs->ndirty++;
}

const AtlasEntry* font_atlas_get(FontSystem* fs, uint16_t face_id, uint32_t glyph,
                                 uint32_t phase)
{
    uint64_t key;
    uint32_t* idx;
    AtlasEntry* e;
    FontFace* f;
    FT_GlyphSlot slot;
    FT_Matrix ident = { 0x10000L, 0L, 0L, 0x10000L };
    FT_Vector delta;
    uint32_t w, h, ax, ay, row;
    const uint8_t* src;
    uint8_t* dst;
    uint8_t tmp[256 * 256];
    bool color = false;

    if (!fs || face_id >= fs->nfaces) return NULL;
    phase %= FONT_SUBPIXEL;
    key = atlas_key(face_id, glyph, font_size(fs), phase);
    idx = mu_ht_u64_u32_get(&fs->atlas_map, key);
    if (idx && *idx != 0u &&
        *idx <= fs->nentries && fs->entries[*idx - 1u].key == key)
        return &fs->entries[*idx - 1u];

    f = &fs->faces[face_id];
    delta.x = (FT_Pos)(phase * 16); /* quarter-pixel in 26.6 */
    delta.y = 0;
    FT_Set_Transform(f->ft, &ident, &delta);
    if (FT_Load_Glyph(f->ft, glyph, FT_LOAD_TARGET_LIGHT) != 0)
    {
        FT_Set_Transform(f->ft, &ident, NULL);
        return NULL;
    }
    if (FT_Render_Glyph(f->ft->glyph, FT_RENDER_MODE_NORMAL) != 0)
    {
        FT_Set_Transform(f->ft, &ident, NULL);
        return NULL;
    }
    FT_Set_Transform(f->ft, &ident, NULL);
    slot = f->ft->glyph;
    if (slot->bitmap.width == 0u || slot->bitmap.rows == 0u)
    {
        /* Space / zero-ink glyph: cache a 1x1 empty entry. */
        w = 1u; h = 1u;
        if (!atlas_pack(fs, w + 2u, h + 2u, &ax, &ay)) return NULL;
        if (fs->nentries >= fs->entry_cap)
        {
            uint32_t nc = fs->entry_cap * 2u;
            AtlasEntry* ne = (AtlasEntry*)MU_REALLOC(fs->entries, (size_t)nc * sizeof *ne);
            if (!ne) return NULL;
            fs->entries = ne;
            fs->entry_cap = nc;
        }
        e = &fs->entries[fs->nentries++];
        memset(e, 0, sizeof *e);
        e->key = key;
        e->x = ax + 1u; e->y = ay + 1u; e->w = w; e->h = h;
        e->left = 0; e->top = 0;
        mu_ht_u64_u32_put(&fs->atlas_map, key, fs->nentries);
        add_dirty(fs, ax, ay, w + 2u, h + 2u);
        return e;
    }

    src = slot->bitmap.buffer;
    if (slot->bitmap.pixel_mode == FT_PIXEL_MODE_BGRA)
    {
        color = true;
        if ((size_t)slot->bitmap.width * slot->bitmap.rows > sizeof tmp)
            return NULL;
        for (row = 0u; row < slot->bitmap.rows; ++row)
        {
            const uint8_t* p = src + (size_t)row * slot->bitmap.pitch;
            uint8_t* q = tmp + (size_t)row * slot->bitmap.width;
            uint32_t col;
            for (col = 0u; col < slot->bitmap.width; ++col)
            {
                uint32_t b = p[col * 4u + 0u], g = p[col * 4u + 1u],
                         r = p[col * 4u + 2u], a = p[col * 4u + 3u];
                uint32_t lum = (r * 54u + g * 183u + b * 19u) >> 8;
                q[col] = (uint8_t)(a > lum ? a : lum);
            }
        }
        src = tmp;
    }

    w = slot->bitmap.width;
    h = slot->bitmap.rows;
    if (!atlas_pack(fs, w + 2u, h + 2u, &ax, &ay))
        return NULL;
    if (fs->nentries >= fs->entry_cap)
    {
        uint32_t nc = fs->entry_cap * 2u;
        AtlasEntry* ne = (AtlasEntry*)MU_REALLOC(fs->entries, (size_t)nc * sizeof *ne);
        if (!ne) return NULL;
        fs->entries = ne;
        fs->entry_cap = nc;
    }
    e = &fs->entries[fs->nentries++];
    e->key = key;
    e->x = ax + 1u;
    e->y = ay + 1u;
    e->w = w;
    e->h = h;
    e->left = (int16_t)slot->bitmap_left;
    e->top = (int16_t)slot->bitmap_top;
    dst = fs->atlas_pixels + (size_t)(ay + 1u) * fs->atlas_size + (ax + 1u);
    for (row = 0u; row < h; ++row)
    {
        const uint8_t* p = src + (size_t)row * (color ? w : (uint32_t)slot->bitmap.pitch);
        memcpy(dst + (size_t)row * fs->atlas_size, p, w);
    }
    mu_ht_u64_u32_put(&fs->atlas_map, key, fs->nentries);
    add_dirty(fs, ax, ay, w + 2u, h + 2u);
    return e;
}

static uint32_t decode_utf8(const uint8_t* s, uint32_t len, uint32_t i, uint32_t* cp)
{
    uint32_t n = 1u;
    uint32_t c = s[i];
    if ((c & 0xE0u) == 0xC0u && i + 1u < len) { c &= 0x1Fu; n = 2u; }
    else if ((c & 0xF0u) == 0xE0u && i + 2u < len) { c &= 0x0Fu; n = 3u; }
    else if ((c & 0xF8u) == 0xF0u && i + 3u < len) { c &= 0x07u; n = 4u; }
    else { *cp = c; return 1u; }
    {
        uint32_t k;
        for (k = 1u; k < n; ++k)
        {
            if ((s[i + k] & 0xC0u) != 0x80u) { *cp = s[i]; return 1u; }
            c = (c << 6) | (s[i + k] & 0x3Fu);
        }
    }
    *cp = c;
    return n;
}

static uint16_t face_for_cp(FontSystem* fs, uint32_t cp)
{
    uint16_t i;
    for (i = 0u; i < fs->nfaces; ++i)
        if (FT_Get_Char_Index(fs->faces[i].ft, cp) != 0u)
            return i;
    return 0u;
}

uint32_t font_shape_line(FontSystem* fs, const uint8_t* text, uint32_t len,
                         uint32_t tab_width, const ShapedGlyph** out)
{
    uint8_t exp[QUILL_MAX_LINE * 2];
    uint32_t map[QUILL_MAX_LINE * 2];
    uint32_t n = 0u, i, col = 0u;
    uint64_t key;
    uint32_t* idx;
    ShapeEntry* se;
    ShapedGlyph* glyphs;
    uint32_t count, cap;
    hb_buffer_t* buf = fs->hb_buf;
    uint32_t pos;

    *out = NULL;
    if (!fs || len == 0u) return 0u;
    if (len > QUILL_MAX_LINE) len = QUILL_MAX_LINE;
    if (tab_width == 0u) tab_width = QUILL_TAB_WIDTH;

    key = hash_bytes(text, len, ((uint64_t)font_size(fs) << 32) |
                                 ((uint64_t)len << 16) | (uint64_t)tab_width);
    idx = mu_ht_u64_u32_get(&fs->shape_map, key);
    if (idx && *idx != 0u &&
        *idx <= fs->nshapes && fs->shapes[*idx - 1u].key == key &&
        fs->shapes[*idx - 1u].len == len &&
        fs->shapes[*idx - 1u].tab_width == tab_width &&
        memcmp((const uint8_t*)mu_vm_arena_base(&fs->shape_arena) +
                   fs->shapes[*idx - 1u].text_offset, text, len) == 0)
    {
        se = &fs->shapes[*idx - 1u];
        *out = (const ShapedGlyph*)((const uint8_t*)mu_vm_arena_base(&fs->shape_arena) + se->offset);
        return se->count;
    }

    /* Expand tabs; map each display byte back to its original byte. */
    for (i = 0u; i < len; ++i)
    {
        if (text[i] == '\t')
        {
            uint32_t stop = ((col / tab_width) + 1u) * tab_width;
            while (col < stop && n < QUILL_MAX_LINE * 2)
            {
                exp[n] = ' ';
                map[n] = i;
                n++; col++;
            }
        }
        else
        {
            if (n >= QUILL_MAX_LINE * 2) break;
            exp[n] = text[i];
            map[n] = i;
            n++;
            if ((text[i] & 0xC0u) != 0x80u) col++;
        }
    }
    if (n == 0u) return 0u;

    /* Upper bound: one glyph per display byte, plus slack for shaping, plus
     * the source bytes kept for collision-free lookup. */
    cap = n + 16u;
    if (fs->nshapes >= FONT_SHAPE_CAP ||
        mu_vm_arena_used(&fs->shape_arena) + (size_t)cap * sizeof(ShapedGlyph) +
            (size_t)len + 16u > FONT_SHAPE_BYTES)
        shape_reset(fs);

    glyphs = (ShapedGlyph*)mu_vm_arena_alloc(&fs->shape_arena,
                                             (size_t)cap * sizeof *glyphs, 16u);
    if (!glyphs) return 0u;
    count = 0u;
    pos = 0u;
    while (pos < n)
    {
        uint32_t cp, cn = decode_utf8(exp, n, pos, &cp);
        uint16_t face = face_for_cp(fs, cp);
        uint32_t run_start = pos, run_end = pos + cn;
        uint32_t j;
        /* Extend run while the same face covers the codepoints. */
        while (run_end < n)
        {
            uint32_t cp2, n2 = decode_utf8(exp, n, run_end, &cp2);
            if (face_for_cp(fs, cp2) != face) break;
            run_end += n2;
        }
        hb_buffer_reset(buf);
        hb_buffer_set_content_type(buf, HB_BUFFER_CONTENT_TYPE_UNICODE);
        hb_buffer_set_direction(buf, HB_DIRECTION_LTR);
        hb_buffer_add_utf8(buf, (const char*)exp + run_start, (int)(run_end - run_start),
                           0, (int)(run_end - run_start));
        hb_buffer_guess_segment_properties(buf);
        hb_shape(fs->faces[face].hb, buf, NULL, 0);
        {
            unsigned ng = hb_buffer_get_length(buf);
            const hb_glyph_info_t* info = hb_buffer_get_glyph_infos(buf, NULL);
            const hb_glyph_position_t* pp = hb_buffer_get_glyph_positions(buf, NULL);
            for (j = 0u; j < ng; ++j)
            {
                uint32_t cluster = run_start + info[j].cluster;
                ShapedGlyph* g;
                if (count >= cap) break;
                g = &glyphs[count++];
                g->glyph = info[j].codepoint;
                g->cluster = cluster < n ? map[cluster] : 0u;
                g->face = face;
                g->pad = 0u;
                g->x_offset = (float)pp[j].x_offset / 64.0f;
                g->y_offset = (float)pp[j].y_offset / 64.0f;
                g->x_advance = (float)pp[j].x_advance / 64.0f;
            }
        }
        pos = run_end;
    }

    /* Bake cumulative run offsets and snap the code grid to whole pixels.
     * Integer advances maximize atlas reuse (one subpixel phase) and keep
     * hinted stems crisp; fractional shaping is still used internally. */
    {
        float pen = 0.0f;
        uint32_t k;
        for (k = 0u; k < count; ++k)
        {
            float x = quill_roundf(pen + glyphs[k].x_offset);
            pen += glyphs[k].x_advance;
            glyphs[k].x_offset = x;
            glyphs[k].x_advance = quill_roundf(pen) - x;
            if (glyphs[k].x_advance < 0.0f)
                glyphs[k].x_advance = 0.0f;
        }
    }

    {
        uint8_t* base = (uint8_t*)mu_vm_arena_base(&fs->shape_arena);
        uint8_t* src_copy = (uint8_t*)mu_vm_arena_alloc(&fs->shape_arena, len, 1u);
        if (src_copy)
        {
            memcpy(src_copy, text, len);
            se = &fs->shapes[fs->nshapes++];
            se->key = key;
            se->offset = (uint32_t)((uint8_t*)glyphs - base);
            se->count = count;
            se->text_offset = (uint32_t)(src_copy - base);
            se->len = len;
            se->tab_width = tab_width;
            mu_ht_u64_u32_put(&fs->shape_map, key, fs->nshapes);
        }
    }
    *out = glyphs;
    return count;
}

float font_line_x_for_byte(const ShapedGlyph* g, uint32_t n, uint32_t byte)
{
    float pen = 0.0f;
    uint32_t i;
    for (i = 0u; i < n; ++i)
    {
        if (g[i].cluster >= byte)
            return pen;
        pen += g[i].x_advance;
    }
    return pen;
}
#include <GLFW/glfw3.h>
#include <ctype.h>

static uint32_t count_or(const ModalState* m, uint32_t def)
{
    return m->count ? m->count : def;
}

static uint32_t line_start(Document* d, uint32_t off)
{
    mu_quill_cursor c = mu_quill_offset_to_cursor(&d->q, off);
    return mu_quill_line_offset(&d->q, c.line);
}

static uint32_t line_end(Document* d, uint32_t off)
{
    mu_quill_cursor c = mu_quill_offset_to_cursor(&d->q, off);
    if (c.line + 1u < d->q.nlines)
        return mu_quill_line_offset(&d->q, c.line + 1u) - 1u;
    return d->q.text_len;
}

static uint32_t line_no(Document* d, uint32_t off)
{
    return mu_quill_offset_to_cursor(&d->q, off).line;
}

/* Arrow-key motions wrap at line boundaries, unlike the Vim-style h/l
 * motions. Right at the end of a line goes to the start of the next line;
 * in Normal mode it skips the newline-offset slot so a press on the last
 * character moves straight on, while Insert mode keeps its after-last-char
 * insertion point. Left at the start of a line goes to the end of the
 * previous one. Counts repeat the wrap, so a long press keeps walking. */
static uint32_t arrow_right(Document* d, uint32_t off, uint32_t count, bool allow_eol)
{
    uint32_t i;
    for (i = 0u; i < count; ++i)
    {
        mu_quill_cursor c = mu_quill_offset_to_cursor(&d->q, off);
        uint32_t hi = line_end(d, off);
        if (allow_eol ? off < hi : off + 1u < hi)
            off++;
        else if (c.line + 1u < d->q.nlines)
            off = mu_quill_line_offset(&d->q, c.line + 1u);
        else
        {
            if (off < hi) off = hi;
            break;
        }
    }
    return off;
}

static uint32_t arrow_left(Document* d, uint32_t off, uint32_t count)
{
    uint32_t i;
    for (i = 0u; i < count; ++i)
    {
        mu_quill_cursor c = mu_quill_offset_to_cursor(&d->q, off);
        uint32_t lo = mu_quill_line_offset(&d->q, c.line);
        if (off > lo)
            off--;
        else if (c.line > 0u)
            off = lo - 1u; /* the previous line's newline, i.e. its end */
        else
            break;
    }
    return off;
}

static void clamp_off(Document* d, uint32_t* off)
{
    if (*off > d->q.text_len) *off = d->q.text_len;
}

static bool is_word_ch(uint8_t c)
{
    return isalnum(c) || c == '_' || c >= 0x80u;
}

static uint32_t word_next(Document* d, uint32_t off, uint32_t count)
{
    uint32_t i;
    for (i = 0u; i < count; ++i)
    {
        mu_quill_cursor c = mu_quill_offset_to_cursor(&d->q, off);
        uint32_t lo = mu_quill_line_offset(&d->q, c.line);
        uint32_t hi = line_end(d, off);
        uint8_t buf[QUILL_MAX_LINE];
        uint32_t n = mu_quill_line_text(&d->q, c.line, (char*)buf, sizeof buf);
        uint32_t col = off - lo;
        if (col > n) col = n;
        if (col >= n)
        {
            off = hi < d->q.text_len ? hi + 1u : hi;
            continue;
        }
        if (is_word_ch(buf[col]))
            while (col < n && is_word_ch(buf[col])) col++;
        else if (!isspace(buf[col]))
            while (col < n && !is_word_ch(buf[col]) && !isspace(buf[col])) col++;
        while (col < n && isspace(buf[col])) col++;
        if (col >= n && hi < d->q.text_len) col = n + 1u;
        off = lo + col;
    }
    clamp_off(d, &off);
    return off;
}

static uint32_t word_prev(Document* d, uint32_t off, uint32_t count)
{
    uint32_t i;
    for (i = 0u; i < count; ++i)
    {
        mu_quill_cursor c = mu_quill_offset_to_cursor(&d->q, off);
        uint32_t lo = mu_quill_line_offset(&d->q, c.line);
        uint8_t buf[QUILL_MAX_LINE];
        uint32_t n = mu_quill_line_text(&d->q, c.line, (char*)buf, sizeof buf);
        uint32_t col = off - lo;
        if (col > n) col = n;
        if (col == 0u)
        {
            if (lo > 0u) off = lo - 1u;
            continue;
        }
        col--;
        while (col > 0u && isspace(buf[col])) col--;
        if (is_word_ch(buf[col]))
            while (col > 0u && is_word_ch(buf[col - 1u])) col--;
        else
            while (col > 0u && !is_word_ch(buf[col - 1u]) && !isspace(buf[col - 1u])) col--;
        off = lo + col;
    }
    clamp_off(d, &off);
    return off;
}

static uint32_t word_end(Document* d, uint32_t off, uint32_t count)
{
    uint32_t i;
    for (i = 0u; i < count; ++i)
    {
        mu_quill_cursor c = mu_quill_offset_to_cursor(&d->q, off);
        uint32_t lo = mu_quill_line_offset(&d->q, c.line);
        uint32_t hi = line_end(d, off);
        uint8_t buf[QUILL_MAX_LINE];
        uint32_t n = mu_quill_line_text(&d->q, c.line, (char*)buf, sizeof buf);
        uint32_t col = off - lo;
        if (col >= n)
        {
            off = hi < d->q.text_len ? hi + 1u : hi;
            continue;
        }
        col++;
        while (col < n && isspace(buf[col])) col++;
        if (col < n)
        {
            if (is_word_ch(buf[col]))
                while (col + 1u < n && is_word_ch(buf[col + 1u])) col++;
            else
                while (col + 1u < n && !is_word_ch(buf[col + 1u]) && !isspace(buf[col + 1u])) col++;
        }
        off = lo + col;
    }
    clamp_off(d, &off);
    return off;
}

static uint32_t find_char(Document* d, uint32_t off, int ch, int dir, int till, uint32_t count)
{
    mu_quill_cursor c = mu_quill_offset_to_cursor(&d->q, off);
    uint32_t lo = mu_quill_line_offset(&d->q, c.line);
    uint8_t buf[QUILL_MAX_LINE];
    uint32_t n = mu_quill_line_text(&d->q, c.line, (char*)buf, sizeof buf);
    uint32_t col = off - lo, i, found = 0u, pos = off;
    if (col > n) col = n;
    if (dir > 0)
    {
        for (i = col + 1u; i < n; ++i)
            if (buf[i] == (uint8_t)ch)
            {
                pos = lo + i;
                if (++found >= count) break;
            }
    }
    else
    {
        i = col;
        while (i > 0u)
        {
            --i;
            if (buf[i] == (uint8_t)ch)
            {
                pos = lo + i;
                if (++found >= count) break;
            }
        }
    }
    if (found == 0u) return off;
    if (till) pos = dir > 0 ? pos - 1u : pos + 1u;
    return pos;
}

static uint32_t match_bracket(Document* d, uint32_t off)
{
    uint8_t ch;
    int dir = 0, depth = 0;
    uint32_t i;
    if (off >= d->q.text_len) return off;
    mu_quill_text(&d->q, off, 1u, (char*)&ch);
    switch (ch)
    {
    case '(': dir = 1; break; case ')': dir = -1; break;
    case '[': dir = 1; break; case ']': dir = -1; break;
    case '{': dir = 1; break; case '}': dir = -1; break;
    default: return off;
    }
    for (i = off; i < d->q.text_len; )
    {
        uint8_t c;
        mu_quill_text(&d->q, i, 1u, (char*)&c);
        if (dir > 0)
        {
            if (c == ch) depth++;
            else if ((ch == '(' && c == ')') || (ch == '[' && c == ']') || (ch == '{' && c == '}')) depth--;
            if (depth == 0) return i;
            i++;
        }
        else
        {
            if (c == ch) depth++;
            else if ((ch == ')' && c == '(') || (ch == ']' && c == '[') || (ch == '}' && c == '{')) depth--;
            if (depth == 0) return i;
            if (i == 0u) break;
            i--;
        }
    }
    return off;
}

static uint32_t paragraph(Document* d, uint32_t off, int dir, uint32_t count)
{
    uint32_t line = line_no(d, off), i;
    for (i = 0u; i < count; ++i)
    {
        if (dir > 0)
        {
            while (line + 1u < d->q.nlines)
            {
                uint32_t lo = mu_quill_line_offset(&d->q, line);
                uint32_t hi = line_end(d, lo);
                if (hi == lo) break;
                line++;
            }
            while (line + 1u < d->q.nlines)
            {
                uint32_t lo = mu_quill_line_offset(&d->q, line + 1u);
                uint32_t hi = line_end(d, lo);
                if (hi != lo) break;
                line++;
            }
            if (line + 1u < d->q.nlines) line++;
        }
        else
        {
            while (line > 0u)
            {
                uint32_t lo = mu_quill_line_offset(&d->q, line - 1u);
                uint32_t hi = line_end(d, lo);
                if (hi == lo) break;
                line--;
            }
            while (line > 0u)
            {
                uint32_t lo = mu_quill_line_offset(&d->q, line - 1u);
                uint32_t hi = line_end(d, lo);
                if (hi != lo) break;
                line--;
            }
        }
    }
    return mu_quill_line_offset(&d->q, line);
}

static bool motion_target(Document* d, uint32_t off, int key, uint32_t count,
                          ModalState* m, uint32_t* target, bool* linewise, bool* inclusive)
{
    mu_quill_cursor c = mu_quill_offset_to_cursor(&d->q, off);
    uint32_t lo = mu_quill_line_offset(&d->q, c.line);
    uint32_t hi = line_end(d, off);
    /* line_end() points AT the newline.  Vim's '$' and 'l' stop on the last
     * character, so keep a separate value for anything cursor-like. */
    uint32_t last = hi > lo ? hi - 1u : lo;
    *linewise = false;
    *inclusive = false;
    *target = off;
    switch (key)
    {
    case 'h': *target = off - lo >= count ? off - count : lo; return true;
    case 'l': *target = last - off >= count ? off + count : last; return true;
    case 'j':
        *linewise = true;
        if (c.line + count < d->q.nlines)
            *target = mu_quill_cursor_to_offset(&d->q, c.line + count, c.col);
        else
            *target = d->q.text_len;
        return true;
    case 'k':
        *linewise = true;
        *target = mu_quill_cursor_to_offset(&d->q, c.line >= count ? c.line - count : 0u, c.col);
        return true;
    case '0': *target = lo; return true;
    case '^':
    {
        uint8_t buf[QUILL_MAX_LINE];
        uint32_t n = mu_quill_line_text(&d->q, c.line, (char*)buf, sizeof buf), i = 0u;
        while (i < n && isspace(buf[i])) i++;
        *target = lo + i;
        return true;
    }
    case '$': *target = last; *inclusive = true; return true;
    /* W/B/E are documented as the same word-class motion as w/b/e for now. */
    case 'w': case 'W': *target = word_next(d, off, count); return true;
    case 'b': case 'B': *target = word_prev(d, off, count); return true;
    case 'e': case 'E': *target = word_end(d, off, count); *inclusive = true; return true;
    case 'G': *target = d->q.text_len; *linewise = true; return true;
    case 'g': *target = 0u; *linewise = true; return true; /* gg */
    case '{': *target = paragraph(d, off, -1, count); return true;
    case '}': *target = paragraph(d, off, 1, count); return true;
    case '%': *target = match_bracket(d, off); *inclusive = true; return true;
    case 'f': case 'F': case 't': case 'T':
        if (m->last_find_char == 0) return false;
        *target = find_char(d, off, m->last_find_char,
                            (key == 'f' || key == 't') ? 1 : -1,
                            (key == 't' || key == 'T'), count);
        *inclusive = true;
        return true;
    case ';':
        if (m->last_find_char == 0) return false;
        *target = find_char(d, off, m->last_find_char, m->last_find_dir, m->last_find_till, count);
        *inclusive = true;
        return true;
    case ',':
        if (m->last_find_char == 0) return false;
        *target = find_char(d, off, m->last_find_char, -m->last_find_dir, m->last_find_till, count);
        *inclusive = true;
        return true;
    default: return false;
    }
}

static bool textobj_range(Document* d, uint32_t off, int obj, bool around,
                          uint32_t* start, uint32_t* end)
{
    uint32_t lo = line_start(d, off);
    uint8_t buf[QUILL_MAX_LINE];
    uint32_t n = mu_quill_line_text(&d->q, line_no(d, off), (char*)buf, sizeof buf);
    uint32_t col = off - lo, a, b;
    if (col > n) col = n;
    *start = off; *end = off;
    switch (obj)
    {
    case 'w': case 'W':
        quill_word_range(d, off, start, end);
        if (around)
        {
            uint32_t e = *end - lo;
            while (e < n && isspace(buf[e])) e++;
            *end = lo + e;
        }
        return true;
    case '"': case '\'': case '`':
    {
        /* Quote objects are strictly within one line.  vim's rule: find the
         * opening quote at or before the cursor and the closing one after it.
         * The previous version walked back to the quote but then used the
         * cursor's own column as the start, so di" on "hi there" produced "h"
         * instead of the empty string. */
        uint8_t q = (uint8_t)obj;
        uint32_t open = 0u, close = 0u;
        bool found = false;

        /* treat a quote under the cursor as the opening one, but fall back to
         * searching backwards when that quote has no partner after it */
        for (uint32_t from = col + 1u; from-- > 0u; )
        {
            uint32_t t;
            if (buf[from] != q) continue;
            for (t = from + 1u; t < n && buf[t] != q; ++t) { }
            if (t < n) { open = from; close = t; found = true; break; }
        }
        if (!found)
        {
            /* cursor is between quotes that are both before it: pair the last
             * quote before the cursor with the first one after it */
            uint32_t o = col, c;
            while (o > 0u && buf[o - 1u] != q) o--;
            if (!(o == 0u && buf[0] != q)) o = o > 0u ? o - 1u : 0u;
            else return false;
            for (c = o + 1u; c < n && buf[c] != q; ++c) { }
            if (c >= n) return false;
            open = o; close = c; found = true;
        }
        (void)found;

        *start = lo + open;
        *end = lo + close + 1u;
        if (!around) { (*start)++; (*end)--; }
        return true;
    }
    case '(': case ')': case 'b':
    case '[': case ']':
    case '{': case '}': case 'B':
    case '<': case '>':
    {
        uint32_t i, depth = 0;
        uint8_t open = obj, close = obj;
        if (obj == '(' || obj == ')') { open = '('; close = ')'; }
        else if (obj == '[' || obj == ']') { open = '['; close = ']'; }
        else if (obj == '{' || obj == '}' || obj == 'B') { open = '{'; close = '}'; }
        else if (obj == '<' || obj == '>') { open = '<'; close = '>'; }
        else { open = '('; close = ')'; }
        for (i = col; i > 0u; --i)
        {
            if (buf[i - 1u] == close) depth++;
            else if (buf[i - 1u] == open)
            {
                if (depth == 0u) break;
                depth--;
            }
        }
        if (i == 0u && buf[0] != open) return false;
        a = i > 0u ? i - 1u : 0u;
        depth = 0u;
        for (i = col; i < n; ++i)
        {
            if (buf[i] == open) depth++;
            else if (buf[i] == close)
            {
                if (depth == 0u) break;
                depth--;
            }
        }
        if (i >= n) return false;
        b = i;
        *start = lo + a;
        *end = lo + b + 1u;
        if (!around) { (*start)++; (*end)--; }
        return true;
    }
    case 'p':
        a = line_no(d, off);
        b = a;
        while (a > 0u)
        {
            uint32_t l = mu_quill_line_offset(&d->q, a - 1u);
            if (line_end(d, l) == l) break;
            a--;
        }
        while (b + 1u < d->q.nlines)
        {
            uint32_t l = mu_quill_line_offset(&d->q, b + 1u);
            if (line_end(d, l) == l) break;
            b++;
        }
        *start = mu_quill_line_offset(&d->q, a);
        *end = line_end(d, mu_quill_line_offset(&d->q, b));
        if (around && *end < d->q.text_len) (*end)++;
        return true;
    default: return false;
    }
}

static void reg_set(ModalState* m, int reg, const char* text, uint32_t len, bool linewise)
{
    uint32_t idx = (uint32_t)reg;
    /* The unnamed register mirrors the system clipboard so that yank/delete
     * (e.g. `yy`, `y` in Visual mode, `dd`, `x`) can be pasted into other
     * applications -- on Wayland as well as on X11. Registers '+' and '*'
     * also map to the system clipboard. */
    if ((reg == '"' || reg == '+' || reg == '*') && m->window && text)
        glfwSetClipboardString(m->window, text);
    if (idx >= QUILL_MAX_REGISTERS) return;
    if (len > QUILL_REG_CAP - 1u) len = QUILL_REG_CAP - 1u;
    memcpy(m->reg_data[idx], text, len);
    m->reg_data[idx][len] = 0;
    m->reg_len[idx] = len;
    m->reg_linewise[idx] = linewise;
    if (reg != '_' && reg != '"')
    {
        memcpy(m->reg_data['"'], m->reg_data[idx], len + 1u);
        m->reg_len['"'] = len;
        m->reg_linewise['"'] = linewise;
    }
}

static uint32_t reg_get(ModalState* m, int reg, char* out, uint32_t cap, bool* linewise)
{
    uint32_t idx = (uint32_t)reg, len;
    /* The unnamed register mirrors the system clipboard on yank/delete, so a
     * bare p/P must read the clipboard too. Otherwise text copied in another
     * application stays invisible to p until quill itself yanks something.
     * Registers '+' and '*' also read from the system clipboard. */
    if (reg == '+' || reg == '*' || reg == '"')
    {
        const char* s = m->window ? glfwGetClipboardString(m->window) : NULL;
        if (s && s[0])
        {
            uint32_t unnamed = (uint32_t)'"';
            len = (uint32_t)strlen(s);
            if (len > cap) len = cap;
            memcpy(out, s, len);
            if (linewise)
            {
                /* Keep a linewise paste when the clipboard still holds exactly
                 * what quill yanked/deleted (the matching or unnamed register mirrors it).
                 * Text put there by another application is pasted charwise. */
                *linewise = (reg == '"' || reg == '+' || reg == '*') &&
                            ((m->reg_linewise[idx] && m->reg_len[idx] == len && memcmp(m->reg_data[idx], out, len) == 0) ||
                             (m->reg_linewise[unnamed] && m->reg_len[unnamed] == len && memcmp(m->reg_data[unnamed], out, len) == 0));
            }
            return len;
        }
        /* Clipboard empty/unavailable (e.g. headless tests): fall through to
         * the local register so p still works. */
    }
    if (idx >= QUILL_MAX_REGISTERS) return 0u;
    len = m->reg_len[idx];
    if (len > cap) len = cap;
    memcpy(out, m->reg_data[idx], len);
    if (linewise) *linewise = m->reg_linewise[idx];
    return len;
}

static void dot_keys(ModalState* m, const char* keys)
{
    if (m->dot.replaying) return;
    snprintf(m->dot.keys, sizeof m->dot.keys, "%s", keys);
    m->dot.len = (uint32_t)strlen(m->dot.keys);
    m->dot.recording_insert = false;
}

static void dot_begin_insert(ModalState* m, const char* prefix)
{
    if (m->dot.replaying) return;
    snprintf(m->dot.keys, sizeof m->dot.keys, "%s", prefix);
    m->dot.len = (uint32_t)strlen(m->dot.keys);
    m->dot.recording_insert = true;
}

static void dot_append(ModalState* m, const char* s, uint32_t n)
{
    if (!m->dot.recording_insert || m->dot.replaying) return;
    if (m->dot.len + n >= sizeof m->dot.keys) return;
    memcpy(m->dot.keys + m->dot.len, s, n);
    m->dot.len += n;
    m->dot.keys[m->dot.len] = 0;
}

void modal_enter_insert(ModalState* m, Document* d, SelectionSet* ss, int how, uint64_t now)
{
    uint32_t i;
    char prefix[2] = { (char)how, 0 };
    (void)now;
    if (how == 'o' || how == 'O')
    {
        uint32_t offs[QUILL_MAX_CURSORS];
        doc_begin_group(d);
        for (i = 0u; i < ss->count; ++i)
        {
            uint32_t off = ss->c[i].head;
            uint32_t pos = how == 'o' ? line_end(d, off) : line_start(d, off);
            offs[i] = pos;
            doc_replace(d, pos, 0u, "\n", 1u, now);
        }
        doc_end_group(d);
        for (i = 0u; i < ss->count; ++i)
        {
            ss->c[i].anchor = ss->c[i].head = offs[i] + 1u;
            ss->c[i].anim_valid = false;
        }
        ss_sync_doc(ss, d);
    }
    else if (how == 'I')
    {
        for (i = 0u; i < ss->count; ++i)
        {
            uint32_t pos = line_start(d, ss->c[i].head);
            uint8_t buf[QUILL_MAX_LINE];
            uint32_t n = mu_quill_line_text(&d->q, line_no(d, pos), (char*)buf, sizeof buf), j = 0u;
            while (j < n && isspace(buf[j])) j++;
            ss->c[i].anchor = ss->c[i].head = pos + j;
        }
        ss_sync_doc(ss, d);
    }
    else if (how == 'A')
    {
        for (i = 0u; i < ss->count; ++i)
            ss->c[i].anchor = ss->c[i].head = line_end(d, ss->c[i].head);
        ss_sync_doc(ss, d);
    }
    else if (how == 'a')
    {
        for (i = 0u; i < ss->count; ++i)
            if (ss->c[i].head < line_end(d, ss->c[i].head))
                ss->c[i].head++, ss->c[i].anchor = ss->c[i].head;
        ss_sync_doc(ss, d);
    }
    m->mode = QMODE_INSERT;
    m->op = 0;
    m->pending = 0;
    m->count = 0u;
    dot_begin_insert(m, prefix);
}

void modal_escape(ModalState* m, Document* d, SelectionSet* ss)
{
    if (m->mode == QMODE_INSERT)
    {
        m->mode = QMODE_NORMAL;
        m->dot.recording_insert = false;
        ss_sync_doc(ss, d);
        /* Auto-save on returning to Normal mode when enabled (config default: true). */
        if (m->auto_save_on_mode_change && d && d->dirty && d->path[0])
            doc_save_file(d, NULL);
        return;
    }
    if (m->mode == QMODE_VISUAL || m->mode == QMODE_VISUAL_LINE || m->mode == QMODE_VISUAL_BLOCK)
    {
        uint32_t i;
        m->mode = QMODE_NORMAL;
        for (i = 0u; i < ss->count; ++i)
            ss->c[i].anchor = ss->c[i].head;
        ss_sync_doc(ss, d);
        if (m->auto_save_on_mode_change && d && d->dirty && d->path[0])
            doc_save_file(d, NULL);
        return;
    }
    if (ss->count > 1u)
        ss_collapse_primary(ss);
    m->op = 0;
    m->pending = 0;
    m->count = 0u;
    ss_sync_doc(ss, d);
    if (m->auto_save_on_mode_change && d && d->dirty && d->path[0])
        doc_save_file(d, NULL);
}

static void set_ranges(SelectionSet* ss, const uint32_t* starts, const uint32_t* ends, uint32_t n)
{
    uint32_t i;
    ss->count = n;
    for (i = 0u; i < n; ++i)
    {
        ss->c[i].anchor = starts[i];
        ss->c[i].head = ends[i];
        ss->c[i].anim_valid = false;
    }
    ss_normalize(ss);
}

static void yank_ranges(ModalState* m, Document* d, const uint32_t* starts,
                        const uint32_t* ends, uint32_t n, bool linewise)
{
    char out[QUILL_REG_CAP];
    uint32_t len = 0u, i;
    int reg = m->reg ? m->reg : '"';
    for (i = 0u; i < n; ++i)
    {
        uint32_t l = ends[i] - starts[i];
        if (len + l + 1u >= sizeof out) break;
        if (i > 0u) out[len++] = '\n';
        mu_quill_text(&d->q, starts[i], l, out + len);
        len += l;
    }
    if (linewise && len > 0u && out[len - 1u] != '\n' && len + 1u < sizeof out)
    {
        out[len++] = '\n';
    }
    out[len] = 0;
    reg_set(m, reg, out, len, linewise);
    if (reg != '0' && reg != '_')
        reg_set(m, '0', out, len, linewise);
    m->reg = 0;
}

static void delete_ranges(ModalState* m, Document* d, SelectionSet* ss,
                          uint32_t* starts, uint32_t* ends, uint32_t n,
                          bool linewise, bool change, uint64_t now)
{
    uint32_t i;
    yank_ranges(m, d, starts, ends, n, linewise);
    set_ranges(ss, starts, ends, n);
    ss_replace_all(ss, d, "", 0u, now);
    if (change)
        modal_enter_insert(m, d, ss, 'i', now);
    else
    {
        m->mode = QMODE_NORMAL;
        for (i = 0u; i < ss->count; ++i)
            ss->c[i].anchor = ss->c[i].head;
        ss_sync_doc(ss, d);
        if (m->auto_save_on_mode_change && d && d->dirty && d->path[0])
            doc_save_file(d, NULL);
    }
}

static void expand_linewise(Document* d, uint32_t* start, uint32_t* end)
{
    /* Grow [start,end) to cover whole lines.  The last line is derived from the
     * offset itself rather than from line_end()+1: line_end() points AT the
     * newline, and stepping past that offset lands in the NEXT line, which is
     * how '>>' ended up indenting one line too many. */
    uint32_t firstline = mu_quill_offset_to_cursor(&d->q, *start).line;
    uint32_t lastline  = mu_quill_offset_to_cursor(&d->q, *end).line;
    uint32_t le;
    *start = mu_quill_line_offset(&d->q, firstline);
    le = line_end(d, mu_quill_line_offset(&d->q, lastline));
    if (le < d->q.text_len) le++;      /* include the newline */
    *end = le;
}

static void case_ranges(Document* d, SelectionSet* ss, uint32_t* starts, uint32_t* ends,
                        uint32_t n, int op, uint64_t now)
{
    char buf[QUILL_REG_CAP];
    uint32_t i;
    doc_begin_group(d);
    for (i = n; i > 0u; --i)
    {
        uint32_t k = i - 1u, l = ends[k] - starts[k], j;
        if (l >= sizeof buf) continue;
        mu_quill_text(&d->q, starts[k], l, buf);
        for (j = 0u; j < l; ++j)
        {
            if (op == 'u') buf[j] = (char)tolower((unsigned char)buf[j]);
            else if (op == 'U') buf[j] = (char)toupper((unsigned char)buf[j]);
            else buf[j] = isupper((unsigned char)buf[j]) ? (char)tolower((unsigned char)buf[j]) : (char)toupper((unsigned char)buf[j]);
        }
        doc_replace(d, starts[k], l, buf, l, now);
    }
    doc_end_group(d);
    for (i = 0u; i < ss->count; ++i)
        ss->c[i].anchor = ss->c[i].head = starts[i];
    ss_sync_doc(ss, d);
}

static void indent_ranges(Document* d, SelectionSet* ss, uint32_t* starts, uint32_t* ends,
                          uint32_t n, bool outdent, uint64_t now)
{
    uint32_t lines[QUILL_MAX_LINE], nl = 0u, i, j;
    for (i = 0u; i < n; ++i)
    {
        /* ranges are half-open [start,end), so the last line covered is the one
         * holding byte end-1.  Using line_no(end) picks up the FOLLOWING line
         * whenever the range ends on a newline, which is exactly how '>>'
         * indented one line too many. */
        uint32_t a = line_no(d, starts[i]);
        uint32_t b = line_no(d, ends[i] > starts[i] ? ends[i] - 1u : ends[i]);
        for (j = a; j <= b; ++j)
        {
            uint32_t k, dup = 0u;
            for (k = 0u; k < nl; ++k) if (lines[k] == j) dup = 1u;
            if (!dup && nl < QUILL_MAX_LINE) lines[nl++] = j;
        }
    }
    doc_begin_group(d);
    for (i = nl; i > 0u; --i)
    {
        uint32_t lo = mu_quill_line_offset(&d->q, lines[i - 1u]);
        if (!outdent)
            doc_replace(d, lo, 0u, "    ", 4u, now);
        else
        {
            uint8_t buf[QUILL_MAX_LINE];
            uint32_t nch = mu_quill_line_text(&d->q, lines[i - 1u], (char*)buf, sizeof buf), k = 0u;
            while (k < nch && k < 4u && buf[k] == ' ') k++;
            if (k > 0u) doc_replace(d, lo, k, "", 0u, now);
        }
    }
    doc_end_group(d);
    ss_sync_doc(ss, d);
}

static const char* comment_prefix(Document* d)
{
    const char* name = syntax_name(d->syntax);
    if (strcmp(name, "Python") == 0) return "# ";
    if (strcmp(name, "JSON") == 0) return "";
    return "// ";
}

static void comment_ranges(Document* d, SelectionSet* ss, uint32_t* starts, uint32_t* ends,
                           uint32_t n, uint64_t now)
{
    const char* pre = comment_prefix(d);
    uint32_t plen = (uint32_t)strlen(pre), i, j;
    uint32_t lines[QUILL_MAX_LINE], nl = 0u;
    if (plen == 0u) return;
    for (i = 0u; i < n; ++i)
    {
        uint32_t a = line_no(d, starts[i]), b = line_no(d, ends[i]);
        for (j = a; j <= b; ++j)
        {
            uint32_t k, dup = 0u;
            for (k = 0u; k < nl; ++k) if (lines[k] == j) dup = 1u;
            if (!dup && nl < QUILL_MAX_LINE) lines[nl++] = j;
        }
    }
    doc_begin_group(d);
    for (i = nl; i > 0u; --i)
    {
        uint32_t lo = mu_quill_line_offset(&d->q, lines[i - 1u]);
        uint8_t buf[QUILL_MAX_LINE];
        uint32_t nch = mu_quill_line_text(&d->q, lines[i - 1u], (char*)buf, sizeof buf), k = 0u;
        while (k < nch && isspace(buf[k])) k++;
        if (k + plen <= nch && memcmp(buf + k, pre, plen) == 0)
            doc_replace(d, lo + k, plen, "", 0u, now);
        else
            doc_replace(d, lo + k, 0u, pre, plen, now);
    }
    doc_end_group(d);
    ss_sync_doc(ss, d);
}

static void execute_op(ModalState* m, Document* d, SelectionSet* ss,
                       uint32_t* starts, uint32_t* ends, uint32_t n,
                       bool linewise, uint64_t now)
{
    uint32_t i;
    int op = m->op;
    if (m->case_op) op = m->case_op;
    for (i = 0u; i < n; ++i)
        if (linewise) expand_linewise(d, &starts[i], &ends[i]);
    if (op == 'y')
    {
        yank_ranges(m, d, starts, ends, n, linewise);
        for (i = 0u; i < ss->count; ++i) ss->c[i].anchor = ss->c[i].head = starts[i];
        m->mode = QMODE_NORMAL;
        ss_sync_doc(ss, d);
        dot_keys(m, "y");
        if (m->auto_save_on_mode_change && d && d->dirty && d->path[0])
            doc_save_file(d, NULL);
    }
    else if (op == 'd' || op == 'c')
    {
        delete_ranges(m, d, ss, starts, ends, n, linewise, op == 'c', now);
        {
            /* '.' must replay the whole command. Recording a bare "d"/"c" only
             * re-arms the operator, and the next key then becomes its motion --
             * e.g. dd, '.', j silently deletes two lines. */
            char keys[16];
            size_t k = 0u;
            if (m->op_motion_count > 1u)
                k = (size_t)snprintf(keys, sizeof keys, "%u", m->op_motion_count);
            if (m->op_motion_char)
                snprintf(keys + k, sizeof keys - k, "%c%c", op == 'd' ? 'd' : 'c',
                         m->op_motion_char);
            else
                snprintf(keys + k, sizeof keys - k, "%c%c", op == 'd' ? 'd' : 'c',
                         op == 'd' ? 'd' : 'c');
            dot_keys(m, keys);
        }
    }
    else if (op == '>' || op == '<')
    {
        indent_ranges(d, ss, starts, ends, n, op == '<', now);
        m->mode = QMODE_NORMAL;
        dot_keys(m, op == '>' ? ">" : "<");
        if (m->auto_save_on_mode_change && d && d->dirty && d->path[0])
            doc_save_file(d, NULL);
    }
    else if (op == 'u' || op == 'U' || op == '~')
    {
        case_ranges(d, ss, starts, ends, n, op, now);
        m->mode = QMODE_NORMAL;
        if (m->auto_save_on_mode_change && d && d->dirty && d->path[0])
            doc_save_file(d, NULL);
    }
    else if (op == 'C')
    {
        comment_ranges(d, ss, starts, ends, n, now);
        m->mode = QMODE_NORMAL;
        dot_keys(m, "gc");
        if (m->auto_save_on_mode_change && d && d->dirty && d->path[0])
            doc_save_file(d, NULL);
    }
    m->op = 0;
    m->case_op = 0;
    m->pending = 0;
    m->count = 0u;
    m->op_motion_char = 0;
    m->op_motion_count = 0u;
}

static bool operator_motion(ModalState* m, Document* d, SelectionSet* ss,
                            int key, uint64_t now)
{
    m->op_motion_char = key;
    m->op_motion_count = count_or(m, 1u);
    uint32_t starts[QUILL_MAX_CURSORS], ends[QUILL_MAX_CURSORS];
    uint32_t i, n = ss->count, count = count_or(m, 1u);
    bool linewise = false, any_linewise = false;
    if (m->mode == QMODE_VISUAL || m->mode == QMODE_VISUAL_LINE || m->mode == QMODE_VISUAL_BLOCK)
    {
        for (i = 0u; i < n; ++i)
        {
            starts[i] = ss_min(&ss->c[i]);
            ends[i] = ss_max(&ss->c[i]);
            if (m->mode == QMODE_VISUAL && ends[i] < d->q.text_len) ends[i]++;
        }
        any_linewise = (m->mode == QMODE_VISUAL_LINE);
    }
    else
    {
        for (i = 0u; i < n; ++i)
        {
            uint32_t off = ss->c[i].head, target;
            bool inc = false;
            if (!motion_target(d, off, key, count, m, &target, &linewise, &inc))
                return false;
            if (inc && target < d->q.text_len) target++;
            starts[i] = off < target ? off : target;
            ends[i] = off > target ? off : target;
            if (linewise) any_linewise = true;
        }
    }
    execute_op(m, d, ss, starts, ends, n, any_linewise, now);
    return true;
}

static bool operator_textobj(ModalState* m, Document* d, SelectionSet* ss,
                             int obj, bool around, uint64_t now)
{
    uint32_t starts[QUILL_MAX_CURSORS], ends[QUILL_MAX_CURSORS];
    uint32_t i, n = ss->count;
    for (i = 0u; i < n; ++i)
        if (!textobj_range(d, ss->c[i].head, obj, around, &starts[i], &ends[i]))
            return false;
    execute_op(m, d, ss, starts, ends, n, false, now);
    return true;
}

static void visual_update(ModalState* m, Document* d, SelectionSet* ss)
{
    uint32_t i;
    if (m->mode == QMODE_VISUAL_LINE)
    {
        for (i = 0u; i < ss->count; ++i)
        {
            uint32_t a = line_start(d, ss->c[i].anchor);
            uint32_t b = line_end(d, ss->c[i].head);
            ss->c[i].anchor = a;
            ss->c[i].head = b;
        }
    }
    else if (m->mode == QMODE_VISUAL_BLOCK)
    {
        uint32_t al = line_no(d, m->block_anchor), hl = line_no(d, ss->c[0].head);
        uint32_t ac = m->block_anchor - line_start(d, m->block_anchor);
        uint32_t hc = ss->c[0].head - line_start(d, ss->c[0].head);
        uint32_t lo = al < hl ? al : hl, hi = al > hl ? al : hl;
        uint32_t c0 = ac < hc ? ac : hc, c1 = ac > hc ? ac : hc;
        uint32_t line, n = 0u;
        ss->count = 0u;
        for (line = lo; line <= hi && n < QUILL_MAX_CURSORS; ++line)
        {
            uint32_t ls = mu_quill_line_offset(&d->q, line);
            uint32_t le = line_end(d, ls);
            uint32_t a = ls + c0, b = ls + c1 + 1u;
            if (a > le) a = le;
            if (b > le) b = le;
            ss->c[n].anchor = a;
            ss->c[n].head = b;
            ss->c[n].anim_valid = false;
            n++;
        }
        ss->count = n ? n : 1u;
        ss->primary = 0u;
    }
    ss_sync_doc(ss, d);
}

static void simple_insert(ModalState* m, Document* d, SelectionSet* ss, int how, uint64_t now)
{
    if (how == 's' || how == 'S')
    {
        uint32_t starts[QUILL_MAX_CURSORS], ends[QUILL_MAX_CURSORS], i;
        for (i = 0u; i < ss->count; ++i)
        {
            starts[i] = ss->c[i].head;
            ends[i] = how == 's' ? starts[i] + 1u : line_end(d, starts[i]);
            if (ends[i] > d->q.text_len) ends[i] = d->q.text_len;
        }
        delete_ranges(m, d, ss, starts, ends, ss->count, how == 'S', true, now);
        return;
    }
    modal_enter_insert(m, d, ss, how, now);
}

static void put_register(ModalState* m, Document* d, SelectionSet* ss, bool before, uint64_t now)
{
    char stack_buf[4096];
    char* text = stack_buf;
    bool heap = false;
    bool linewise = false;
    int reg = m->reg ? m->reg : '"';
    uint32_t len = 0u;

    if ((reg == '+' || reg == '*' || reg == '"') && m->window)
    {
        const char* s = glfwGetClipboardString(m->window);
        if (s && s[0])
        {
            size_t slen = strlen(s);
            if (slen >= sizeof stack_buf)
            {
                text = (char*)MU_MALLOC(slen + 1u);
                if (text) heap = true;
                else text = stack_buf;
            }
            uint32_t cap = heap ? (uint32_t)slen : (uint32_t)(sizeof stack_buf - 1u);
            len = reg_get(m, reg, text, cap, &linewise);
        }
    }
    if (len == 0u)
        len = reg_get(m, reg, text, (uint32_t)(sizeof stack_buf - 1u), &linewise);

    uint32_t i, offs[QUILL_MAX_CURSORS];
    text[len] = 0;
    if (len == 0u)
    {
        if (heap) MU_FREE(text);
        return;
    }
    doc_begin_group(d);
    for (i = ss->count; i > 0u; --i)
    {
        uint32_t k = i - 1u, off = ss->c[k].head, pos;
        if (linewise)
        {
            pos = before ? line_start(d, off) : line_end(d, off);
            if (!before && pos < d->q.text_len) pos++;
            offs[k] = pos;
            doc_replace(d, pos, 0u, text, len, now);
            if (text[len - 1u] != '\n')
                doc_replace(d, pos + len, 0u, "\n", 1u, now);
        }
        else
        {
            pos = before ? off : off + 1u;
            if (pos > d->q.text_len) pos = d->q.text_len;
            offs[k] = pos;
            doc_replace(d, pos, 0u, text, len, now);
        }
    }
    doc_end_group(d);
    for (i = 0u; i < ss->count; ++i)
    {
        ss->c[i].anchor = ss->c[i].head = offs[i] + len;
        ss->c[i].anim_valid = false;
    }
    ss_sync_doc(ss, d);
    m->reg = 0;
    dot_keys(m, before ? "P" : "p");
    if (heap) MU_FREE(text);
}

static void replace_char(ModalState* m, Document* d, SelectionSet* ss, int ch, uint64_t now)
{
    uint32_t starts[QUILL_MAX_CURSORS], ends[QUILL_MAX_CURSORS], i;
    char text[2] = { (char)ch, 0 };
    for (i = 0u; i < ss->count; ++i)
    {
        starts[i] = ss_min(&ss->c[i]);
        ends[i] = ss_max(&ss->c[i]);
        if (starts[i] == ends[i])
        {
            ends[i] = starts[i] + 1u;
            if (ends[i] > d->q.text_len) ends[i] = d->q.text_len;
        }
    }
    set_ranges(ss, starts, ends, ss->count);
    ss_replace_all(ss, d, text, 1u, now);
    m->mode = QMODE_NORMAL;
    m->pending = 0;
    dot_keys(m, "r");
    if (m->auto_save_on_mode_change && d && d->dirty && d->path[0])
        doc_save_file(d, NULL);
}

static void join_lines(ModalState* m, Document* d, SelectionSet* ss, uint64_t now)
{
    uint32_t i;
    doc_begin_group(d);
    for (i = ss->count; i > 0u; --i)
    {
        uint32_t off = ss->c[i - 1u].head;
        uint32_t le = line_end(d, off);
        uint32_t ln = line_no(d, off);
        uint8_t buf[QUILL_MAX_LINE];
        uint32_t n, k = 0u;
        if (le >= d->q.text_len || ln + 1u >= d->q.nlines) continue;
        n = mu_quill_line_text(&d->q, ln + 1u, (char*)buf, sizeof buf);
        while (k < n && isspace(buf[k])) k++;
        doc_replace(d, le, 1u + k, " ", 1u, now);
    }
    doc_end_group(d);
    ss_sync_doc(ss, d);
    dot_keys(m, "J");
}

static void toggle_case_char(ModalState* m, Document* d, SelectionSet* ss, uint64_t now)
{
    uint32_t i;
    doc_begin_group(d);
    for (i = ss->count; i > 0u; --i)
    {
        uint32_t off = ss->c[i - 1u].head;
        uint8_t ch;
        if (off >= d->q.text_len) continue;
        mu_quill_text(&d->q, off, 1u, (char*)&ch);
        ch = isupper(ch) ? (uint8_t)tolower(ch) : (uint8_t)toupper(ch);
        doc_replace(d, off, 1u, (char*)&ch, 1u, now);
    }
    doc_end_group(d);
    ss_sync_doc(ss, d);
    dot_keys(m, "~");
}

void modal_scroll(ModalState* m, Document* d, SelectionSet* ss, int lines, uint32_t visible_rows)
{
    uint32_t i;
    (void)m;
    for (i = 0u; i < ss->count; ++i)
    {
        mu_quill_cursor c = mu_quill_offset_to_cursor(&d->q, ss->c[i].head);
        uint32_t line = c.line;
        if (lines > 0) line = line + (uint32_t)lines < d->q.nlines ? line + (uint32_t)lines : d->q.nlines - 1u;
        else
        {
            uint32_t n = (uint32_t)(-lines);
            line = n > line ? 0u : line - n;
        }
        ss->c[i].head = mu_quill_cursor_to_offset(&d->q, line, c.col);
        if (m->mode == QMODE_NORMAL) ss->c[i].anchor = ss->c[i].head;
        ss->c[i].anim_valid = false;
    }
    (void)visible_rows;
    ss_sync_doc(ss, d);
}

const char* modal_mode_name(const ModalState* m)
{
    switch (m->mode)
    {
    case QMODE_INSERT: return "INSERT";
    case QMODE_VISUAL: return "VISUAL";
    case QMODE_VISUAL_LINE: return "V-LINE";
    case QMODE_VISUAL_BLOCK: return "V-BLOCK";
    default: return "NORMAL";
    }
}

void modal_search_set(ModalState* m, const char* query, int dir)
{
    snprintf(m->search, sizeof m->search, "%s", query);
    m->search_dir = dir;
}

bool modal_search_next(ModalState* m, Document* d, SelectionSet* ss, int dir)
{
    uint32_t s, e;
    uint32_t from = ss_primary(ss)->head;
    if (m->search[0] == 0) return false;
    if (dir > 0 && from < d->q.text_len) from++;
    if (!quill_find(d, m->search, from, dir, &s, &e))
        if (!quill_find(d, m->search, dir > 0 ? 0u : d->q.text_len, dir, &s, &e))
            return false;
    ss_single(ss, s);
    ss_sync_doc(ss, d);
    return true;
}

static void search_word(ModalState* m, Document* d, SelectionSet* ss, int dir)
{
    uint32_t a, b;
    char query[256];
    uint32_t len;
    quill_word_range(d, ss_primary(ss)->head, &a, &b);
    len = b - a;
    if (len == 0u || len >= sizeof query) return;
    mu_quill_text(&d->q, a, len, query);
    query[len] = 0;
    modal_search_set(m, query, dir);
    modal_search_next(m, d, ss, dir);
}

static int key_ascii(int key, int mods)
{
    bool shift = (mods & GLFW_MOD_SHIFT) != 0;
    if (key >= GLFW_KEY_A && key <= GLFW_KEY_Z)
        return (shift ? 'A' : 'a') + (key - GLFW_KEY_A);
    if (key >= GLFW_KEY_0 && key <= GLFW_KEY_9)
    {
        if (!shift) return '0' + (key - GLFW_KEY_0);
        switch (key)
        {
        case GLFW_KEY_3: return '#';
        case GLFW_KEY_8: return '*';
        default: return 0;
        }
    }
    switch (key)
    {
    case GLFW_KEY_SPACE: return ' ';
    case GLFW_KEY_APOSTROPHE: return shift ? '"' : '\'';
    case GLFW_KEY_COMMA: return shift ? '<' : ',';
    case GLFW_KEY_MINUS: return shift ? '_' : '-';
    case GLFW_KEY_PERIOD: return shift ? '>' : '.';
    case GLFW_KEY_SLASH: return shift ? '?' : '/';
    case GLFW_KEY_SEMICOLON: return shift ? ':' : ';';
    case GLFW_KEY_EQUAL: return shift ? '+' : '=';
    case GLFW_KEY_LEFT_BRACKET: return shift ? '{' : '[';
    case GLFW_KEY_RIGHT_BRACKET: return shift ? '}' : ']';
    case GLFW_KEY_BACKSLASH: return shift ? '|' : '\\';
    case GLFW_KEY_GRAVE_ACCENT: return shift ? '~' : '`';
    default: return 0;
    }
}

bool modal_wants_char(const ModalState* m)
{
    return m->mode == QMODE_INSERT || m->pending == 'r' ||
           m->pending == 'f' || m->pending == 'F' || m->pending == 't' || m->pending == 'T' ||
           m->pending == '"';
}

bool modal_char(ModalState* m, Document* d, SelectionSet* ss, unsigned int cp, uint64_t now)
{
    char utf8[4];
    uint32_t n = 0u;
    if (cp < 0x80u) utf8[n++] = (char)cp;
    else if (cp < 0x800u) { utf8[n++] = (char)(0xC0u | (cp >> 6)); utf8[n++] = (char)(0x80u | (cp & 63)); }
    else if (cp < 0x10000u) { utf8[n++] = (char)(0xE0u | (cp >> 12)); utf8[n++] = (char)(0x80u | ((cp >> 6) & 63)); utf8[n++] = (char)(0x80u | (cp & 63)); }
    else { utf8[n++] = (char)(0xF0u | (cp >> 18)); utf8[n++] = (char)(0x80u | ((cp >> 12) & 63)); utf8[n++] = (char)(0x80u | ((cp >> 6) & 63)); utf8[n++] = (char)(0x80u | (cp & 63)); }

    if (m->pending == 'r') { replace_char(m, d, ss, (int)cp, now); return true; }
    if (m->pending == 'f' || m->pending == 'F' || m->pending == 't' || m->pending == 'T')
    {
        m->last_find_char = (int)cp;
        m->last_find_dir = (m->pending == 'f' || m->pending == 't') ? 1 : -1;
        m->last_find_till = (m->pending == 't' || m->pending == 'T');
        if (m->op)
        {
            operator_motion(m, d, ss, m->pending, now);
        }
        else
        {
            uint32_t heads[QUILL_MAX_CURSORS], i;
            for (i = 0u; i < ss->count; ++i)
                heads[i] = find_char(d, ss->c[i].head, m->last_find_char, m->last_find_dir, m->last_find_till, count_or(m, 1u));
            for (i = 0u; i < ss->count; ++i)
            {
                ss->c[i].head = heads[i];
                if (m->mode == QMODE_NORMAL) ss->c[i].anchor = heads[i];
            }
            ss_sync_doc(ss, d);
            m->pending = 0;
            m->count = 0u;
        }
        return true;
    }
    if (m->pending == '"')
    {
        m->reg = (int)cp;
        m->pending = 0;
        return true;
    }
    if (m->mode == QMODE_INSERT)
    {
        ss_replace_all(ss, d, utf8, n, now);
        dot_append(m, utf8, n);
        return true;
    }
    return false;
}

static void dot_repeat(ModalState* m, Document* d, SelectionSet* ss, uint64_t now)
{
    uint32_t i;
    if (m->dot.len == 0u) return;
    m->dot.replaying = true;
    if (m->dot.keys[0] == 'i' || m->dot.keys[0] == 'a' || m->dot.keys[0] == 'o' || m->dot.keys[0] == 'O' || m->dot.keys[0] == 'I' || m->dot.keys[0] == 'A')
    {
        modal_enter_insert(m, d, ss, m->dot.keys[0], now);
        if (m->dot.len > 1u)
            ss_replace_all(ss, d, m->dot.keys + 1u, m->dot.len - 1u, now);
        modal_escape(m, d, ss);
    }
    else
    {
        for (i = 0u; i < m->dot.len; ++i)
        {
            char ch = m->dot.keys[i];
            int key = 0;
            if (ch >= 'a' && ch <= 'z') key = GLFW_KEY_A + (ch - 'a');
            else if (ch >= 'A' && ch <= 'Z') key = GLFW_KEY_A + (ch - 'A');
            else if (ch == '.') key = GLFW_KEY_PERIOD;
            else if (ch == '~') key = GLFW_KEY_GRAVE_ACCENT;
            if (key) modal_key(m, d, ss, key, ch >= 'A' && ch <= 'Z' ? GLFW_MOD_SHIFT : 0, now);
        }
    }
    m->dot.replaying = false;
}

static bool modal_key_ch(ModalState* m, Document* d, SelectionSet* ss,
                         int ch, int key, int mods, uint64_t now)
{
    bool ctrl = (mods & GLFW_MOD_CONTROL) != 0;
    bool alt = (mods & GLFW_MOD_ALT) != 0;
    uint32_t i;

    m->request = QREQ_NONE;

    if (key == GLFW_KEY_ESCAPE || (ctrl && key == GLFW_KEY_LEFT_BRACKET))
    {
        modal_escape(m, d, ss);
        return true;
    }

    if (m->mode == QMODE_INSERT)
    {
        if (key == GLFW_KEY_LEFT || key == GLFW_KEY_RIGHT ||
            key == GLFW_KEY_UP || key == GLFW_KEY_DOWN ||
            key == GLFW_KEY_HOME || key == GLFW_KEY_END)
        {
            for (i = 0u; i < ss->count; ++i)
            {
                uint32_t off = ss->c[i].head;
                mu_quill_cursor c = mu_quill_offset_to_cursor(&d->q, off);
                if (key == GLFW_KEY_LEFT)
                    off = arrow_left(d, off, 1u);
                else if (key == GLFW_KEY_RIGHT)
                    off = arrow_right(d, off, 1u, true);
                else if (key == GLFW_KEY_UP)
                    off = mu_quill_cursor_to_offset(&d->q, c.line ? c.line - 1u : 0u, c.col);
                else if (key == GLFW_KEY_DOWN)
                    off = mu_quill_cursor_to_offset(&d->q, c.line + 1u < d->q.nlines ? c.line + 1u : c.line, c.col);
                else if (key == GLFW_KEY_HOME)
                    off = mu_quill_line_offset(&d->q, c.line);
                else
                    off = line_end(d, off);
                ss->c[i].anchor = ss->c[i].head = off;
                ss->c[i].anim_valid = false;
            }
            ss_sync_doc(ss, d);
            return true;
        }
        if (key == GLFW_KEY_BACKSPACE)
        {
            uint32_t starts[QUILL_MAX_CURSORS], ends[QUILL_MAX_CURSORS];
            for (i = 0u; i < ss->count; ++i)
            {
                uint32_t off = ss->c[i].head;
                starts[i] = off > 0u ? off - 1u : off;
                ends[i] = off;
            }
            set_ranges(ss, starts, ends, ss->count);
            ss_replace_all(ss, d, "", 0u, now);
            return true;
        }
        if (key == GLFW_KEY_DELETE)
        {
            uint32_t starts[QUILL_MAX_CURSORS], ends[QUILL_MAX_CURSORS];
            for (i = 0u; i < ss->count; ++i)
            {
                starts[i] = ss->c[i].head;
                ends[i] = starts[i] < d->q.text_len ? starts[i] + 1u : starts[i];
            }
            set_ranges(ss, starts, ends, ss->count);
            ss_replace_all(ss, d, "", 0u, now);
            return true;
        }
        if (key == GLFW_KEY_ENTER || key == GLFW_KEY_KP_ENTER)
        {
            ss_replace_all(ss, d, "\n", 1u, now);
            dot_append(m, "\n", 1u);
            return true;
        }
        if (key == GLFW_KEY_TAB)
        {
            ss_replace_all(ss, d, "    ", 4u, now);
            dot_append(m, "    ", 4u);
            return true;
        }
        if (ctrl && key == GLFW_KEY_W)
        {
            uint32_t starts[QUILL_MAX_CURSORS], ends[QUILL_MAX_CURSORS];
            for (i = 0u; i < ss->count; ++i)
            {
                ends[i] = ss->c[i].head;
                starts[i] = word_prev(d, ends[i], 1u);
            }
            set_ranges(ss, starts, ends, ss->count);
            ss_replace_all(ss, d, "", 0u, now);
            return true;
        }
        return false;
    }

    if (ctrl && key == GLFW_KEY_N && !alt)
    {
        ss_add_next(ss, d);
        return true;
    }
    if (ctrl && alt && key == GLFW_KEY_P)
    {
        ss_remove_last(ss);
        ss_sync_doc(ss, d);
        return true;
    }
    if (ctrl && key == GLFW_KEY_R)
    {
        doc_redo(d);
        ss_from_doc(ss, d);
        return true;
    }

    if (m->pending == 1)
    {
        m->pending = 0;
        if (ch == ' ') { m->request = QREQ_PICKER_RECENT; return true; } /* leader space -> recent (top five) */
        if (ch == 'f') { m->request = QREQ_PICKER_FILES; return true; }  /* leader f -> file picker */
        if (ch == 'b') { m->request = QREQ_PICKER_BUFFERS; return true; }/* leader b -> buffers picker */
        if (ch == 's') { m->pending = 's'; return true; }               /* leader s -> search submenu */
        if (ch == 'm') { m->pending = 3; return true; }
        if (ch == 'c') { m->request = QREQ_PICKER_COMMANDS; return true; }
        if (ch == 'k') { m->request = QREQ_PICKER_KEYMAPS; return true; }
        if (ch == 'h') { m->request = QREQ_PICKER_HELP; return true; }
        if (ch == 't') { m->request = QREQ_TERMINAL; return true; }
        if (ch == 'w') { m->request = QREQ_SAVE; return true; }
        if (ch == 'q') { m->request = QREQ_QUIT; return true; }
        return true;
    }
    if (m->pending == 's')
    {
        /* Leader s: workspace search. s w greps the word (or the visual
         * selection) under the cursor instead of opening an empty prompt. */
        m->pending = 0;
        if (ch == 'w') m->request = QREQ_PICKER_GREP_WORD;
        return true;
    }
    if (m->pending == 3)
    {
        m->pending = 0;
        if (ch == 'n') ss_add_next(ss, d);
        else if (ch == 'a') ss_add_all(ss, d, 0u, 0u);
        else if (ch == 'c') { ss_collapse_primary(ss); ss_sync_doc(ss, d); }
        return true;
    }

    if (m->pending == 'r')
    {
        if (ch) replace_char(m, d, ss, ch, now);
        else m->pending = 0;
        return true;
    }
    if (m->pending == 'f' || m->pending == 'F' || m->pending == 't' || m->pending == 'T')
    {
        if (ch)
        {
            m->last_find_char = ch;
            m->last_find_dir = (m->pending == 'f' || m->pending == 't') ? 1 : -1;
            m->last_find_till = (m->pending == 't' || m->pending == 'T');
            if (m->op) operator_motion(m, d, ss, m->pending, now);
            else
            {
                uint32_t heads[QUILL_MAX_CURSORS];
                for (i = 0u; i < ss->count; ++i)
                    heads[i] = find_char(d, ss->c[i].head, ch, m->last_find_dir, m->last_find_till, count_or(m, 1u));
                for (i = 0u; i < ss->count; ++i)
                {
                    ss->c[i].head = heads[i];
                    if (m->mode == QMODE_NORMAL) ss->c[i].anchor = heads[i];
                }
                ss_sync_doc(ss, d);
                m->pending = 0;
                m->count = 0u;
            }
        }
        else m->pending = 0;
        return true;
    }
    if (m->pending == '"')
    {
        if (ch) m->reg = ch;
        m->pending = 0;
        return true;
    }
    if (m->pending == 'g')
    {
        m->pending = 0;
        if (ch == 'g')
        {
            uint32_t target = 0u;
            if (m->count > 0u)
            {
                uint32_t line = m->count - 1u;
                if (line >= d->q.nlines) line = d->q.nlines ? d->q.nlines - 1u : 0u;
                target = mu_quill_line_offset(&d->q, line);
            }
            if (m->op)
            {
                uint32_t starts[QUILL_MAX_CURSORS], ends[QUILL_MAX_CURSORS];
                for (i = 0u; i < ss->count; ++i)
                {
                    uint32_t off = ss->c[i].head;
                    starts[i] = off < target ? off : target;
                    ends[i] = off > target ? off : target;
                }
                execute_op(m, d, ss, starts, ends, ss->count, true, now);
            }
            else
            {
                for (i = 0u; i < ss->count; ++i) ss->c[i].anchor = ss->c[i].head = target;
                ss_sync_doc(ss, d);
                m->count = 0u;
            }
            return true;
        }
        if (ch == 'u' || ch == 'U' || ch == '~')
        {
            m->case_op = ch;
            m->op = 'g';
            return true;
        }
        if (ch == 'c')
        {
            m->op = 'C';
            return true;
        }
        if (ch == 'n')
        {
            uint32_t s, e;
            if (m->search[0] && quill_find(d, m->search, ss_primary(ss)->head, 1, &s, &e))
            {
                ss_single(ss, e);
                ss->c[0].anchor = s;
                ss_sync_doc(ss, d);
            }
            return true;
        }
        return true;
    }
    if (m->pending == 'z')
    {
        m->pending = 0;
        if (ch == 'z') m->request = QREQ_SCROLL_CENTER;
        else if (ch == 't') m->request = QREQ_SCROLL_TOP;
        else if (ch == 'b') m->request = QREQ_SCROLL_BOTTOM;
        return true;
    }

    if (m->op && m->pending == 0)
    {
        if (ch >= '1' && ch <= '9')
        {
            m->count = m->count * 10u + (uint32_t)(ch - '0');
            return true;
        }
        if (ch == '0' && m->count != 0u)
        {
            m->count *= 10u;
            return true;
        }
        if (ch == m->op)
        {
            m->op_motion_char = 0;     /* linewise: dd / cc / yy / >> / << */
            m->op_motion_count = 0u;
            uint32_t starts[QUILL_MAX_CURSORS], ends[QUILL_MAX_CURSORS];
            /* >> / << / == with count > 1 touch count lines; the count must be
             * consumed here or execute_op hands it to the indenter, which then
             * indents that many lines starting from the buffer start. */
            uint32_t extra = count_or(m, 1u);
            for (i = 0u; i < ss->count; ++i)
            {
                starts[i] = line_start(d, ss->c[i].head);
                mu_quill_cursor c = mu_quill_offset_to_cursor(&d->q, starts[i]);
                uint32_t lastline = c.line + extra - 1u;
                if (lastline >= d->q.nlines) lastline = d->q.nlines - 1u;
                /* End on the last CHARACTER, not the newline.  line_end() points
                 * AT '\n', and line_no() maps that offset to the FOLLOWING line,
                 * so ending there made '>>' indent the next line too. */
                uint32_t le = line_end(d, mu_quill_line_offset(&d->q, lastline));
                ends[i] = le > 0u ? le - 1u : 0u;
            }
            m->count = 0u;
            execute_op(m, d, ss, starts, ends, ss->count, true, now);
            return true;
        }
        if (ch == 'i' || ch == 'a')
        {
            m->pending = ch;
            return true;
        }
        if (ch == 'f' || ch == 'F' || ch == 't' || ch == 'T')
        {
            m->pending = ch;
            return true;
        }
        if (ch == 'g')
        {
            m->pending = 'g';
            return true;
        }
        if (ch && operator_motion(m, d, ss, ch, now))
            return true;
        if (key == GLFW_KEY_LEFT) return operator_motion(m, d, ss, 'h', now);
        if (key == GLFW_KEY_RIGHT) return operator_motion(m, d, ss, 'l', now);
        if (key == GLFW_KEY_UP) return operator_motion(m, d, ss, 'k', now);
        if (key == GLFW_KEY_DOWN) return operator_motion(m, d, ss, 'j', now);
        m->op = 0;
        m->case_op = 0;
        return true;
    }
    if (m->op && (m->pending == 'i' || m->pending == 'a'))
    {
        bool around = m->pending == 'a';
        m->pending = 0;
        if (ch) operator_textobj(m, d, ss, ch, around, now);
        return true;
    }

    if (ch >= '1' && ch <= '9')
    {
        m->count = m->count * 10u + (uint32_t)(ch - '0');
        return true;
    }
    if (ch == '0' && m->count != 0u)
    {
        m->count = m->count * 10u;
        return true;
    }

    if (ch == ' ')
    {
        m->pending = 1;
        return true;
    }
    if (ch == '"')
    {
        m->pending = '"';
        return true;
    }
    if (ch == 'd' || ch == 'c' || ch == 'y' || ch == '>' || ch == '<')
    {
        if (m->mode == QMODE_VISUAL || m->mode == QMODE_VISUAL_LINE || m->mode == QMODE_VISUAL_BLOCK)
        {
            uint32_t starts[QUILL_MAX_CURSORS], ends[QUILL_MAX_CURSORS];
            for (i = 0u; i < ss->count; ++i)
            {
                starts[i] = ss_min(&ss->c[i]);
                ends[i] = ss_max(&ss->c[i]);
                if (m->mode == QMODE_VISUAL && ends[i] < d->q.text_len) ends[i]++;
            }
            m->op = ch;
            execute_op(m, d, ss, starts, ends, ss->count, m->mode == QMODE_VISUAL_LINE, now);
            return true;
        }
        if (m->op == ch)
        {
            uint32_t starts[QUILL_MAX_CURSORS], ends[QUILL_MAX_CURSORS];
            for (i = 0u; i < ss->count; ++i)
            {
                starts[i] = line_start(d, ss->c[i].head);
                ends[i] = line_end(d, ss->c[i].head);
            }
            execute_op(m, d, ss, starts, ends, ss->count, true, now);
        }
        else
        {
            m->op = ch;
            m->pending = 0;
        }
        return true;
    }
    if (ch == 'g' || ch == 'z' || ch == 'r' || ch == 'f' || ch == 'F' || ch == 't' || ch == 'T')
    {
        m->pending = ch;
        return true;
    }
    if (ch == 'v' || ch == 'V' || (ctrl && key == GLFW_KEY_V))
    {
        if (ctrl && key == GLFW_KEY_V)
        {
            if (m->mode == QMODE_VISUAL_BLOCK) { modal_escape(m, d, ss); return true; }
            m->mode = QMODE_VISUAL_BLOCK;
            m->block_anchor = ss_primary(ss)->head;
        }
        else if (ch == 'V')
        {
            if (m->mode == QMODE_VISUAL_LINE) { modal_escape(m, d, ss); return true; }
            m->mode = QMODE_VISUAL_LINE;
        }
        else
        {
            if (m->mode == QMODE_VISUAL) { modal_escape(m, d, ss); return true; }
            m->mode = QMODE_VISUAL;
        }
        for (i = 0u; i < ss->count; ++i) ss->c[i].anchor = ss->c[i].head;
        visual_update(m, d, ss);
        return true;
    }
    if (ch == 'i' || ch == 'I' || ch == 'a' || ch == 'A' || ch == 'o' || ch == 'O')
    {
        simple_insert(m, d, ss, ch, now);
        return true;
    }
    if (ch == 's' || ch == 'S')
    {
        simple_insert(m, d, ss, ch, now);
        return true;
    }
    if (ch == 'x' || ch == 'X')
    {
        uint32_t starts[QUILL_MAX_CURSORS], ends[QUILL_MAX_CURSORS];
        for (i = 0u; i < ss->count; ++i)
        {
            uint32_t off = ss->c[i].head;
            starts[i] = ch == 'x' ? off : (off > line_start(d, off) ? off - 1u : off);
            ends[i] = ch == 'x' ? off + 1u : off;
            if (ends[i] > d->q.text_len) ends[i] = d->q.text_len;
        }
        delete_ranges(m, d, ss, starts, ends, ss->count, false, false, now);
        dot_keys(m, ch == 'x' ? "x" : "X");
        return true;
    }
    if (ch == 'D' || ch == 'C' || ch == 'Y')
    {
        uint32_t starts[QUILL_MAX_CURSORS], ends[QUILL_MAX_CURSORS];
        for (i = 0u; i < ss->count; ++i)
        {
            starts[i] = ss->c[i].head;
            ends[i] = line_end(d, starts[i]);
        }
        m->op = ch == 'D' ? 'd' : (ch == 'C' ? 'c' : 'y');
        m->op_motion_char = '$';
        m->op_motion_count = 0u;
        execute_op(m, d, ss, starts, ends, ss->count, false, now);
        return true;
    }
    if (ch == 'p' || ch == 'P')
    {
        put_register(m, d, ss, ch == 'P', now);
        return true;
    }
    if (ch == 'J')
    {
        join_lines(m, d, ss, now);
        return true;
    }
    if (ch == '~')
    {
        toggle_case_char(m, d, ss, now);
        return true;
    }
    if (ch == 'u')
    {
        doc_undo(d);
        ss_from_doc(ss, d);
        return true;
    }
    if (ch == '.')
    {
        dot_repeat(m, d, ss, now);
        return true;
    }
    if (ch == '/')
    {
        m->request = QREQ_SEARCH_FWD;
        return true;
    }
    if (ch == '?')
    {
        m->request = QREQ_SEARCH_REV;
        return true;
    }
    if (ch == '*') { search_word(m, d, ss, 1); return true; }
    if (ch == '#') { search_word(m, d, ss, -1); return true; }
    if (ch == 'n') { modal_search_next(m, d, ss, m->search_dir); return true; }
    if (ch == 'N') { modal_search_next(m, d, ss, -m->search_dir); return true; }
    if (ch == ':' ) { m->request = QREQ_PICKER_COMMANDS; return true; }

    if (ch == 'h' || ch == 'j' || ch == 'k' || ch == 'l' ||
        ch == 'w' || ch == 'b' || ch == 'e' || ch == 'W' || ch == 'B' || ch == 'E' ||
        ch == '0' || ch == '^' || ch == '$' || ch == '{' || ch == '}' || ch == '%' || ch == ';' || ch == ',' ||
        ch == 'G')
    {
        uint32_t heads[QUILL_MAX_CURSORS];
        bool lw, inc;
        for (i = 0u; i < ss->count; ++i)
            motion_target(d, ss->c[i].head, ch, count_or(m, 1u), m, &heads[i], &lw, &inc);
        for (i = 0u; i < ss->count; ++i)
        {
            ss->c[i].head = heads[i];
            if (m->mode == QMODE_NORMAL) ss->c[i].anchor = heads[i];
            ss->c[i].anim_valid = false;
        }
        visual_update(m, d, ss);
        m->count = 0u;
        return true;
    }
    if (key == GLFW_KEY_LEFT || key == GLFW_KEY_RIGHT || key == GLFW_KEY_UP || key == GLFW_KEY_DOWN ||
        key == GLFW_KEY_HOME || key == GLFW_KEY_END)
    {
        int mk = key == GLFW_KEY_LEFT ? 'h' : key == GLFW_KEY_RIGHT ? 'l' :
                 key == GLFW_KEY_UP ? 'k' : key == GLFW_KEY_DOWN ? 'j' :
                 key == GLFW_KEY_HOME ? '0' : '$';
        uint32_t heads[QUILL_MAX_CURSORS];
        bool lw, inc;
        for (i = 0u; i < ss->count; ++i)
        {
            if (key == GLFW_KEY_LEFT)
                heads[i] = arrow_left(d, ss->c[i].head, count_or(m, 1u));
            else if (key == GLFW_KEY_RIGHT)
                heads[i] = arrow_right(d, ss->c[i].head, count_or(m, 1u), false);
            else
                motion_target(d, ss->c[i].head, mk, count_or(m, 1u), m, &heads[i], &lw, &inc);
        }
        for (i = 0u; i < ss->count; ++i)
        {
            ss->c[i].head = heads[i];
            if (m->mode == QMODE_NORMAL) ss->c[i].anchor = heads[i];
            ss->c[i].anim_valid = false;
        }
        visual_update(m, d, ss);
        m->count = 0u;
        return true;
    }
    return false;
}

bool modal_key(ModalState* m, Document* d, SelectionSet* ss, int key, int mods, uint64_t now)
{
    return modal_key_ch(m, d, ss, key_ascii(key, mods), key, mods, now);
}

bool modal_printable(ModalState* m, Document* d, SelectionSet* ss, unsigned int cp, uint64_t now)
{
    int ch = cp < 128u ? (int)cp : 0;
    if (m->mode == QMODE_INSERT)
        return modal_char(m, d, ss, cp, now);
    return modal_key_ch(m, d, ss, ch, 0, 0, now);
}

void modal_init(ModalState* m)
{
    memset(m, 0, sizeof *m);
    m->mode = QMODE_NORMAL;
    m->search_dir = 1;
    m->auto_save_on_mode_change = true;
}

/* QUILL_THEME (the active palette) is defined in theme.c and can be replaced
 * at runtime by a theme file; the built-in default is Noir. */

static void emit_solid_r(DrawList* dl, float x, float y, float w, float h,
                         const float c[4], float radius)
{
    SolidQuad* q;
    uint32_t*  n;
    SolidQuad* arr;
    if (w <= 0.0f || h <= 0.0f) return;
    if (dl->in_overlay)
    {
        n = &dl->nov_solids;
        arr = dl->ov_solids;
        if (*n >= QUILL_MAX_OVERLAY_SOLIDS) { dl->overflow++; return; }
    }
    else
    {
        n = &dl->nsolids;
        arr = dl->solids;
        if (*n >= QUILL_MAX_SOLIDS) { dl->overflow++; return; }
    }
    q = &arr[(*n)++];
    q->x = x; q->y = y; q->w = w; q->h = h;
    q->r = c[0]; q->g = c[1]; q->b = c[2]; q->a = c[3];
    q->radius = radius > 0.0f ? radius : 0.0f;
}

static void emit_solid(DrawList* dl, float x, float y, float w, float h,
                       const float c[4])
{
    emit_solid_r(dl, x, y, w, h, c, 0.0f);
}

static void emit_glyph(DrawList* dl, float x, float y, const AtlasEntry* e,
                       const float c[4], FontSystem* fs)
{
    GlyphQuad* q;
    uint32_t*  n;
    GlyphQuad* arr;
    uint32_t atlas_w, atlas_h;
    if (!e || e->w == 0u || e->h == 0u) return;
    /* Read the atlas size *now*: font_atlas_get() can grow the atlas while a
     * frame is being built, and UVs computed with the previous size sample the
     * wrong region. */
    atlas_w = font_atlas_width(fs);
    atlas_h = font_atlas_height(fs);
    if (atlas_w == 0u || atlas_h == 0u) return;
    if (dl->in_overlay)
    {
        n = &dl->nov_glyphs;
        arr = dl->ov_glyphs;
        if (*n >= QUILL_MAX_OVERLAY_GLYPHS) { dl->overflow++; return; }
    }
    else
    {
        n = &dl->nglyphs;
        arr = dl->glyphs;
        if (*n >= QUILL_MAX_GLYPHS) { dl->overflow++; return; }
    }
    q = &arr[(*n)++];
    q->x = x; q->y = y; q->w = (float)e->w; q->h = (float)e->h;
    q->u0 = (float)e->x / (float)atlas_w;
    q->v0 = (float)e->y / (float)atlas_h;
    q->u1 = (float)(e->x + e->w) / (float)atlas_w;
    q->v1 = (float)(e->y + e->h) / (float)atlas_h;
    q->r = c[0]; q->g = c[1]; q->b = c[2]; q->a = c[3];
}

static void emit_shaped(DrawList* dl, FontSystem* fs, const ShapedGlyph* g,
                        uint32_t n, float x, float baseline_y,
                        const uint8_t* color, uint32_t color_len,
                        const float lin[16][4], float clip_x0, float clip_x1,
                        float scroll_x)
{
    uint32_t i;
    for (i = 0u; i < n; ++i)
    {
        const AtlasEntry* e;
        float gx, gy;
        uint8_t ci;
        uint32_t phase;
        float frac;
        e = NULL;
        frac = (x + g[i].x_offset - scroll_x) - quill_floorf(x + g[i].x_offset - scroll_x);
        phase = (uint32_t)(frac * 4.0f) % 4u;
        e = font_atlas_get(fs, g[i].face, g[i].glyph, phase);
        if (!e) continue;
        if (e->w <= 1u && e->h <= 1u && e->left == 0 && e->top == 0)
            continue; /* zero-ink space */
        gx = quill_floorf(x + g[i].x_offset - scroll_x) + (float)e->left;
        gy = baseline_y - (float)e->top - g[i].y_offset;
        if (gx + (float)e->w < clip_x0 || gx > clip_x1)
            continue;
        ci = g[i].cluster < color_len ? color[g[i].cluster] : QC_DEFAULT;
        if (ci >= 16u) ci = QC_DEFAULT;
        emit_glyph(dl, gx, gy, e, lin[ci], fs);
    }
}

/* Pick whichever of two theme colours reads better on `bg`. Palettes are user
 * supplied, so `accent` can legitimately sit close to `status_bg`; writing the
 * mode label in status_bg unconditionally would make it vanish there. */
static void text_on(const float bg[4], const float a[4], const float b[4], float out[4])
{
    float lb = 0.2126f * bg[0] + 0.7152f * bg[1] + 0.0722f * bg[2];
    float la = 0.2126f * a[0] + 0.7152f * a[1] + 0.0722f * a[2];
    float lc = 0.2126f * b[0] + 0.7152f * b[1] + 0.0722f * b[2];
    const float* pick = quill_fabsf(la - lb) >= quill_fabsf(lc - lb) ? a : b;
    out[0] = pick[0]; out[1] = pick[1]; out[2] = pick[2]; out[3] = pick[3];
}

void frame_build(Document* d, FontSystem* fs, const FrameParams* p,
                 DrawList* dl, FrameScratch* scratch,
                 LineLayout* layouts, uint32_t* nlayouts)
{
    float lin[16][4];
    float bg[4], fg[4], gut_bg[4], gut_fg[4], line_hl[4], sel[4], cur[4];
    float st_bg[4], st_fg[4], accent[4], guide[4];
    bool guides;
    float lh, base, adv, pad, gutter, text_x, status_h, text_h, op;
    uint32_t rows, i, digits, nlines, cursor_line, cursor_col;
    uint32_t nsp = 0u;
    mu_quill_view view;
    mu_quill_cursor cc;
    uint32_t nl = 0u;
    SelectionSet fallback;
    const SelectionSet* ss = p->selections;
    const SelCursor* prim;

    dl->nsolids = 0u;
    dl->nglyphs = 0u;
    dl->nvfx = 0u;
    /* The overlay layer is only filled while something is open, so clearing it
     * there is not enough: on the first frame after the picker closes nothing
     * calls frame_overlay_begin(), the previous frame's ov_solids/ov_glyphs stay
     * live, and the renderer keeps drawing that stale overlay. */
    dl->nov_solids = 0u;
    dl->nov_glyphs = 0u;
    dl->in_overlay = false;
    dl->overflow = 0u;
    *nlayouts = 0u;

    for (i = 0u; i < 16u; ++i)
        quill_color_linear(QUILL_THEME.syntax[i], lin[i]);
    quill_color_linear(QUILL_THEME.bg, bg);
    quill_color_linear(QUILL_THEME.fg, fg);
    quill_color_linear(QUILL_THEME.gutter_bg, gut_bg);
    quill_color_linear(QUILL_THEME.gutter_fg, gut_fg);
    quill_color_linear(QUILL_THEME.line_hl, line_hl);
    quill_color_linear(QUILL_THEME.selection, sel);
    quill_color_linear(QUILL_THEME.cursor, cur);
    quill_color_linear(QUILL_THEME.status_bg, st_bg);
    quill_color_linear(QUILL_THEME.status_fg, st_fg);
    quill_color_linear(QUILL_THEME.accent, accent);
    /* Indent guides are a hint, not a feature. The colour is the foreground
     * scaled down in linear space, so the on-screen result is roughly a 15%
     * grey on a dark theme: visible against the wallpaper, never competing
     * with text. */
    guide[0] = fg[0]; guide[1] = fg[1]; guide[2] = fg[2]; guide[3] = fg[3] * 0.045f;
    guides = p->motion && p->motion->indent_guides;

    /* Editor opacity fades only the chrome (background, gutter, highlights,
     * selections, status bar) so text/cursor/VFX stay readable. The default
     * 1.0 skips this entirely, keeping the unconfigured path unchanged. */
    op = p->motion ? p->motion->editor_opacity : 1.0f;
    if (op < 0.0f) op = 0.0f;
    if (op > 1.0f) op = 1.0f;
    if (op < 1.0f)
    {
        bg[3] *= op;
        gut_bg[3] *= op;
        line_hl[3] *= op;
        sel[3] *= op;
        st_bg[3] *= op;
        accent[3] *= op;
        guide[3] *= op;
    }

    lh = font_line_height(fs);
    base = font_baseline(fs);
    adv = font_advance(fs);
    pad = 8.0f;
    status_h = lh + 2.0f * pad;
    text_h = (float)p->height > status_h ? (float)p->height - status_h : 0.0f;
    rows = (uint32_t)(text_h / lh) + 1u;
    if (rows > QUILL_MAX_VISIBLE) rows = QUILL_MAX_VISIBLE;
    nlines = d->q.nlines ? d->q.nlines : 1u;
    digits = 1u;
    {
        uint32_t t = nlines;
        while (t >= 10u) { t /= 10u; digits++; }
    }
    gutter = p->line_numbers ? (float)digits * adv + 2.0f * pad : 0.0f;
    text_x = gutter + pad;

    emit_solid(dl, 0.0f, 0.0f, (float)p->width, (float)p->height, bg);
    if (p->line_numbers)
        emit_solid(dl, 0.0f, 0.0f, gutter, text_h, gut_bg);

    if (!ss)
    {
        ss_init(&fallback);
        fallback.c[0].anchor = d->anchor;
        fallback.c[0].head = d->cursor;
        ss = &fallback;
    }
    prim = &ss->c[ss->primary < ss->count ? ss->primary : 0u];
    cc = mu_quill_offset_to_cursor(&d->q, prim->head);
    cursor_line = cc.line;
    cursor_col = cc.col;

    if (cursor_line >= p->top_line && cursor_line < p->top_line + rows)
    {
        float y = (float)(cursor_line - p->top_line) * lh - p->scroll_y_offset;
        emit_solid(dl, 0.0f, y, (float)p->width, lh, line_hl);
    }

    if (d->syntax && d->q.nlines != 0u)
    {
        uint32_t start_off = mu_quill_line_offset(&d->q, p->top_line);
        uint32_t end_line = p->top_line + rows;
        uint32_t end_off;
        if (end_line >= nlines) end_line = nlines - 1u;
        end_off = (end_line + 1u < nlines)
            ? mu_quill_line_offset(&d->q, end_line + 1u)
            : d->q.text_len;
        nsp = syntax_highlight(d->syntax, &d->q, start_off, end_off,
                               scratch->spans, QUILL_MAX_SPANS);
    }
    mu_quill_view_start(&d->q, p->top_line, &view);
    for (i = 0u; i < rows; ++i)
    {
        mu_quill_line l;
        uint32_t len, k, ng;
        const ShapedGlyph* g;
        float y = (float)i * lh - p->scroll_y_offset;
        float baseline_y = y + base;
        LineLayout* ll;

        if (!mu_quill_view_next_text(&d->q, &view, (char*)scratch->line,
                                     QUILL_MAX_LINE, &l))
            break;
        len = l.len < QUILL_MAX_LINE ? l.len : QUILL_MAX_LINE;
        memset(scratch->color, QC_DEFAULT, len);
        for (k = 0u; k < nsp; ++k)
        {
            uint32_t a, b, j;
            if (scratch->spans[k].end <= l.offset ||
                scratch->spans[k].start >= l.offset + len)
                continue;
            a = scratch->spans[k].start > l.offset ? scratch->spans[k].start - l.offset : 0u;
            b = scratch->spans[k].end < l.offset + len ? scratch->spans[k].end - l.offset : len;
            if (a > len) a = len;
            if (b > len) b = len;
            for (j = a; j < b; ++j)
                scratch->color[j] = scratch->spans[k].color;
        }
        ng = font_shape_line(fs, scratch->line, len, p->tab_width, &g);

        if (nl < QUILL_MAX_VISIBLE)
        {
            ll = &layouts[nl++];
            ll->line = p->top_line + i;
            ll->offset = l.offset;
            ll->len = l.len;
            ll->nglyphs = ng;
            ll->y = y;
            ll->glyphs = g;
        }

        /* Indent guides: one faint rule per indent stop, behind everything
         * else on the line. Columns are expanded the same way the shaper does
         * it (tabs advance to the next tab stop), so the rules line up with
         * both space- and tab-indented code. */
        if (guides && len > 0u)
        {
            uint32_t tw = p->tab_width ? p->tab_width : 1u;
            uint32_t k2 = 0u, col = 0u, gc;
            while (k2 < len)
            {
                unsigned char ch = scratch->line[k2];
                if (ch == ' ') col++;
                else if (ch == '\t')
                    col = (col / tw + 1u) * tw;
                else break;
                k2++;
            }
            /* Draw at every stop up to and including the line's own indent:
             * a 4-space block gets one rule under its first character, a
             * nested 8-space block gets two. Stops strictly below the indent
             * (the first version) meant ordinary 4-space code showed none. */
            for (gc = tw; gc <= col; gc += tw)
            {
                float gx = quill_floorf(text_x + (float)gc * adv - p->scroll_x);
                if (gx >= text_x && gx + 1.0f <= (float)p->width)
                    emit_solid(dl, gx, y, 1.0f, lh, guide);
            }
        }

        /* Search matches behind selection. */
        if (p->search_query && p->search_query[0] && len > 0u)
        {
            SearchRange matches[64];
            uint32_t nm = quill_find_all(d, p->search_query, l.offset, l.offset + len, matches, 64u), mi;
            float match[4];
            quill_color_linear(QUILL_THEME.search, match);
            match[3] *= op;
            for (mi = 0u; mi < nm; ++mi)
            {
                uint32_t a = matches[mi].start - l.offset;
                uint32_t b = matches[mi].end - l.offset;
                float x1 = text_x + font_line_x_for_byte(g, ng, a) - p->scroll_x;
                float x2 = text_x + font_line_x_for_byte(g, ng, b) - p->scroll_x;
                if (x1 < text_x) x1 = text_x;
                emit_solid(dl, x1, y, x2 - x1, lh, match);
            }
        }

        /* Selections behind text. */
        {
            uint32_t si;
            for (si = 0u; si < ss->count; ++si)
            {
                uint32_t sel_a = ss_min(&ss->c[si]);
                uint32_t sel_b = ss_max(&ss->c[si]);
                if (p->modal && p->modal->mode == QMODE_VISUAL && sel_b < d->q.text_len) sel_b++;
                uint32_t a, b;
                float x1, x2;
                if (sel_a == sel_b || l.offset >= sel_b || l.offset + l.len <= sel_a) continue;
                a = sel_a > l.offset ? sel_a - l.offset : 0u;
                b = sel_b < l.offset + l.len ? sel_b - l.offset : l.len;
                if (a > len) a = len;
                if (b > len) b = len;
                x1 = text_x + font_line_x_for_byte(g, ng, a) - p->scroll_x;
                x2 = text_x + font_line_x_for_byte(g, ng, b) - p->scroll_x;
                if (x2 < x1) { float t = x1; x1 = x2; x2 = t; }
                if (x1 < text_x) x1 = text_x;
                emit_solid(dl, x1, y, x2 - x1, lh, sel);
            }
        }

        /* Line number. */
        if (p->line_numbers)
        {
            char num[32];
            const ShapedGlyph* nglyphs;
            uint32_t nn = (uint32_t)snprintf(num, sizeof num, "%u", p->top_line + i + 1u);
            uint32_t nng = font_shape_line(fs, (const uint8_t*)num, nn, p->tab_width, &nglyphs);
            float w = font_line_x_for_byte(nglyphs, nng, UINT32_MAX);
            uint8_t numcolor[32];
            memset(numcolor, QC_DEFAULT, sizeof numcolor);
            /* Gutter uses its own colour: emit manually. */
            {
                uint32_t j;
                for (j = 0u; j < nng; ++j)
                {
                    const AtlasEntry* e = font_atlas_get(fs, nglyphs[j].face,
                                                         nglyphs[j].glyph, 0u);
                    if (!e || (e->w <= 1u && e->h <= 1u)) continue;
                    emit_glyph(dl, gutter - pad - w + nglyphs[j].x_offset,
                               baseline_y - (float)e->top - nglyphs[j].y_offset,
                               e, gut_fg, fs);
                }
            }
        }

        emit_shaped(dl, fs, g, ng, text_x, baseline_y, scratch->color, len,
                    lin, text_x, (float)p->width, p->scroll_x);


    }
    *nlayouts = nl;

    /* Cursors: Neovide-style critically damped springs + fading trail. */
    {
        uint32_t si;
        float blink = p->motion ? p->blink_alpha : 1.0f;
        for (si = 0u; si < ss->count; ++si)
        {
            mu_quill_cursor sc = mu_quill_offset_to_cursor(&d->q, ss->c[si].head);
            uint32_t li;
            float tx = 0.0f, ty = 0.0f, tw = 2.0f, th = lh;
            bool insert = !p->modal || p->modal->mode == QMODE_INSERT;
            bool found = false;
            for (li = 0u; li < nl; ++li)
            {
                if (layouts[li].line == sc.line)
                {
                    tx = text_x + font_line_x_for_byte(layouts[li].glyphs, layouts[li].nglyphs, sc.col) - p->scroll_x;
                    ty = layouts[li].y;
                    found = true;
                    break;
                }
            }
            if (!insert) tw = adv;
            /* Snap the animation target to whole device pixels.
             *
             * Glyphs are emitted at quill_floorf(x) (see the emit path above),
             * but the cursor rectangle was animated toward the *unrounded*
             * advance, which is fractional for any font whose advance is not an
             * integer (Fira Code at 16px is 9.6px). The spring was therefore
             * chasing a position it could never settle on, and the 0.05px
             * settle test below never fired: every cursor move kept the app in
             * its 250Hz animating loop for ~0.7s. Snapping here makes the
             * cursor crisp (it no longer lands between pixels) and gives the
             * spring a reachable target. */
            tx = quill_floorf(tx);
            ty = quill_floorf(ty);
            if (!found || tx < text_x - adv || tx > (float)p->width)
            {
                if (p->cursor_anim && si < QUILL_MAX_CURSORS)
                    p->cursor_anim[si].valid = false;
                continue;
            }
            if (!p->cursor_anim || !p->motion || si >= QUILL_MAX_CURSORS)
            {
                float c[4] = { cur[0], cur[1], cur[2], cur[3] * (insert ? 1.0f : 0.45f) * blink };
                emit_solid(dl, tx, ty, tw, th, c);
                continue;
            }
            {
                CursorAnim* ca = &p->cursor_anim[si];
                const MotionConfig* cfg = p->motion;
                float len_ms = (float)cfg->cursor_ms;
                /* Use the caller's high-resolution delta so cursor and VFX
                 * motion do not step in whole milliseconds; fall back to the
                 * millisecond clock for harnesses that only set now_ms. */
                float dt = 0.0f;
                if (ca->valid)
                {
                    dt = p->dt > 0.0f ? p->dt
                         : (p->now_ms > ca->last_ms ? (float)(p->now_ms - ca->last_ms) * 0.001f : 0.0f);
                }
                if (dt < 0.0f) dt = 0.0f;
                float base_alpha = insert ? 1.0f : 0.45f;
                bool active = false;
                uint32_t ti;
                if (cfg->reduced_motion || cfg->style == MOTION_INSTANT) len_ms = 0.0f;
                if (insert && !cfg->animate_insert) len_ms = 0.0f;
                if (dt < 0.0f) dt = 0.0f;
                if (!ca->valid || len_ms <= 0.0f)
                {
                    ca->x = tx; ca->y = ty; ca->w = tw; ca->h = th;
                    ca->vx = ca->vy = ca->vw = ca->vh = 0.0f;
                    ca->valid = true;
                    ca->trail_count = 0u;
                    ca->trail_head = 0u;
                }
                else
                {
                    quill_spring_step(&ca->x, &ca->vx, tx, dt, len_ms);
                    quill_spring_step(&ca->y, &ca->vy, ty, dt, len_ms);
                    quill_spring_step(&ca->w, &ca->vw, tw, dt, len_ms);
                    quill_spring_step(&ca->h, &ca->vh, th, dt, len_ms);
                    /* Settle when the cursor is within half a pixel and
                     * moving slowly. The old 0.05px / 0.5px-per-frame pair was
                     * stricter than the spring's own tail, so "settled" was
                     * reached tens of frames after the eye could no longer see
                     * motion, and each of those frames cost a full render. */
                    if (quill_fabsf(ca->x - tx) < 0.5f && quill_fabsf(ca->vx) < 5.0f &&
                        quill_fabsf(ca->y - ty) < 0.5f && quill_fabsf(ca->vy) < 5.0f &&
                        quill_fabsf(ca->w - tw) < 0.5f && quill_fabsf(ca->h - th) < 0.5f)
                    {
                        ca->x = tx; ca->y = ty; ca->w = tw; ca->h = th;
                        ca->vx = ca->vy = ca->vw = ca->vh = 0.0f;
                    }
                    else
                        active = true;
                }
                ca->last_ms = p->now_ms;

                if (p->vfx && si == ss->primary)
                {
                    /* A real cursor move is a change of logical target.  The
                     * pixel target also moves every frame during smooth
                     * scrolling, and treating that as a move restarts the
                     * highlight rings continuously, which looks like a pulse
                     * that never expands. */
                    bool target_moved = !ca->target_valid ||
                                        ca->target_line != sc.line || ca->target_col != sc.col;
                    ca->target_line = sc.line;
                    ca->target_col = sc.col;
                    ca->target_valid = true;
                    vfx_notify_cursor(p->vfx, target_moved);
                    /* Emit from the cursor position that is actually on screen
                     * this frame, not from the spring's destination.  Using
                     * the destination made a jump dump its whole particle
                     * burst on one frame while the cursor was still sliding
                     * toward it: the trail popped into existence ahead of the
                     * cursor and then sat there, which reads as jitter.  The
                     * animated position spreads the same number of particles
                     * evenly over the movement, so the trail is drawn by the
                     * cursor as it travels. */
                    bool vfx_on = vfx_update(p->vfx, cfg, dt, ca->x, ca->y, ca->w, ca->h,
                                             len_ms <= 0.0f, cur);
                    if (vfx_on && p->animating) *p->animating = true;
                }

                if (active && len_ms > 0.0f && cfg->trail_size > 0.0f)
                {
                    ca->trail_x[ca->trail_head] = ca->x;
                    ca->trail_y[ca->trail_head] = ca->y;
                    ca->trail_w[ca->trail_head] = ca->w;
                    ca->trail_h[ca->trail_head] = ca->h;
                    ca->trail_t[ca->trail_head] = p->now_ms;
                    ca->trail_head = (ca->trail_head + 1u) % QUILL_CURSOR_TRAIL;
                    if (ca->trail_count < QUILL_CURSOR_TRAIL) ca->trail_count++;
                }
                if (cfg->trail_size > 0.0f && len_ms > 0.0f)
                {
                    float trail_ms = len_ms * cfg->trail_size;
                    for (ti = 0u; ti < ca->trail_count; ++ti)
                    {
                        float age = (float)(p->now_ms - ca->trail_t[ti]);
                        float fade = 1.0f - age / trail_ms;
                        float c[4];
                        if (age < 0.0f || fade <= 0.0f) continue;
                        active = true;
                        c[0] = cur[0]; c[1] = cur[1]; c[2] = cur[2];
                        c[3] = cur[3] * base_alpha * 0.35f * cfg->trail_size * fade;
                        emit_solid(dl, ca->trail_x[ti], ca->trail_y[ti],
                                   ca->trail_w[ti], ca->trail_h[ti], c);
                    }
                }
                {
                    float c[4] = { cur[0], cur[1], cur[2], cur[3] * base_alpha * blink };
                    emit_solid(dl, ca->x, ca->y, ca->w, ca->h, c);
                }
                if (active && p->animating) *p->animating = true;
            }
        }
    }

    if (p->vfx && p->motion)
        vfx_render(p->vfx, p->motion, dl, adv, lh);

    /* Status bar: an accent chip carrying the current mode, then the details.
     * The chip is what makes INSERT/VISUAL obvious without reading the text,
     * and it gives the palette's accent colour a real job (it used to be used
     * only by the picker's top rule). */
    {
        float sy = (float)p->height - status_h;
        const char* mode = p->modal ? modal_mode_name(p->modal) : "NORMAL";
        uint32_t mlen = (uint32_t)strlen(mode);
        const ShapedGlyph* sg;
        uint32_t sn, j;
        float chip_w, chip_fg[4];
        int len;
        emit_solid(dl, 0.0f, sy, (float)p->width, status_h, st_bg);
        text_on(accent, st_bg, st_fg, chip_fg);
        sn = font_shape_line(fs, (const uint8_t*)mode, mlen, p->tab_width, &sg);
        chip_w = font_line_x_for_byte(sg, sn, UINT32_MAX) + 2.0f * pad;
        emit_solid(dl, 0.0f, sy, chip_w, status_h, accent);
        for (j = 0u; j < sn; ++j)
        {
            const AtlasEntry* e = font_atlas_get(fs, sg[j].face, sg[j].glyph, 0u);
            if (!e || (e->w <= 1u && e->h <= 1u)) continue;
            emit_glyph(dl, pad + sg[j].x_offset,
                       sy + (status_h - lh) * 0.5f + base - (float)e->top - sg[j].y_offset,
                       e, chip_fg, fs);
        }
        len = snprintf(scratch->status, sizeof scratch->status, "  %s%s  Ln %u, Col %u  %s  %u cursor%s",
                       d->path[0] ? d->path : "[No Name]", d->dirty ? " *" : "",
                       cursor_line + 1u, cursor_col + 1u, syntax_name(d->syntax),
                       ss->count, ss->count == 1u ? "" : "s");
        if (len < 0) len = 0;
        if ((uint32_t)len > sizeof scratch->status - 1u)
            len = (int)sizeof scratch->status - 1u;
        sn = font_shape_line(fs, (const uint8_t*)scratch->status, (uint32_t)len,
                             p->tab_width, &sg);
        for (j = 0u; j < sn; ++j)
        {
            const AtlasEntry* e = font_atlas_get(fs, sg[j].face, sg[j].glyph, 0u);
            if (!e || (e->w <= 1u && e->h <= 1u)) continue;
            emit_glyph(dl, chip_w + pad + sg[j].x_offset,
                       sy + (status_h - lh) * 0.5f + base - (float)e->top - sg[j].y_offset,
                       e, st_fg, fs);
        }
    }
}

uint32_t frame_hit_test(const FrameParams* p, const LineLayout* layouts,
                        uint32_t nlayouts, float line_height, float gutter,
                        float x, float y, Document* d)
{
    uint32_t idx, i;
    float lx;
    const LineLayout* ll;
    if (nlayouts == 0u) return d->q.text_len;
    if (y < 0.0f) y = 0.0f;
    idx = (uint32_t)(y / line_height);
    if (idx >= nlayouts) idx = nlayouts - 1u;
    ll = &layouts[idx];
    lx = x - gutter - 8.0f + p->scroll_x;
    if (lx <= 0.0f) return ll->offset;
    for (i = 0u; i < ll->nglyphs; ++i)
    {
        const ShapedGlyph* g = &ll->glyphs[i];
        if (lx < g->x_offset + g->x_advance * 0.5f)
            return ll->offset + g->cluster;
    }
    return ll->offset + ll->len;
}

void frame_overlay_begin(DrawList* dl)
{
    if (!dl || dl->in_overlay) return;
    dl->nov_solids = 0u;
    dl->nov_glyphs = 0u;
    dl->in_overlay = true;
}

void frame_overlay_end(DrawList* dl)
{
    if (!dl) return;
    dl->in_overlay = false;
}

void frame_rect(DrawList* dl, float x, float y, float w, float h, const float c[4])
{
    emit_solid(dl, x, y, w, h, c);
}

void frame_rect_rounded(DrawList* dl, float x, float y, float w, float h,
                        const float c[4], float radius)
{
    emit_solid_r(dl, x, y, w, h, c, radius);
}

void frame_text(FontSystem* fs, DrawList* dl, const char* text, uint32_t len,
                float x, float baseline_y, const float c[4], float clip_x1)
{
    const ShapedGlyph* g;
    uint32_t n, i;
    n = font_shape_line(fs, (const uint8_t*)text, len, 4u, &g);
    for (i = 0u; i < n; ++i)
    {
        const AtlasEntry* e = font_atlas_get(fs, g[i].face, g[i].glyph, 0u);
        float gx = x + g[i].x_offset;
        if (!e || (e->w <= 1u && e->h <= 1u)) continue;
        if (gx > clip_x1) break;
        emit_glyph(dl, gx, baseline_y - (float)e->top - g[i].y_offset, e, c, fs);
    }
}
#include <limits.h>
#include <unistd.h>
#include <sys/stat.h>

static bool resolve_path(const char* path, char* out, size_t outsz)
{
    char rtmp[PATH_MAX];
    char dir[PATH_MAX];
    char rdir[PATH_MAX];
    const char* slash;
    size_t rlen, blen;
    if (!path || !path[0] || outsz == 0u) return false;
    if (realpath(path, rtmp))
    {
        if (strlen(rtmp) >= outsz) return false;
        snprintf(out, outsz, "%s", rtmp);
        return true;
    }

    slash = strrchr(path, '/');
    if (slash)
    {
        size_t dlen = (size_t)(slash - path);
        if (dlen == 0u) dlen = 1u;
        if (dlen >= sizeof dir) return false;
        memcpy(dir, path, dlen);
        dir[dlen] = 0;
        if (realpath(dir, rdir))
        {
            const char* base = slash + 1;
            rlen = strlen(rdir);
            blen = strlen(base);
            if (rlen + 1u + blen + 1u > outsz) return false;
            if (strcmp(rdir, "/") == 0)
            {
                out[0] = '/';
                memcpy(out + 1u, base, blen + 1u);
            }
            else
            {
                memcpy(out, rdir, rlen);
                out[rlen] = '/';
                memcpy(out + rlen + 1u, base, blen + 1u);
            }
            return true;
        }
    }
    else
    {
        if (getcwd(rdir, sizeof rdir))
        {
            rlen = strlen(rdir);
            blen = strlen(path);
            if (rlen + 1u + blen + 1u > outsz) return false;
            memcpy(out, rdir, rlen);
            out[rlen] = '/';
            memcpy(out + rlen + 1u, path, blen + 1u);
            return true;
        }
    }
    return false;
}

static bool is_same_file(const char* p1, const char* p2)
{
    char r1[PATH_MAX], r2[PATH_MAX];
    struct stat st1, st2;
    if (!p1 || !p2 || !p1[0] || !p2[0]) return false;
    if (strcmp(p1, p2) == 0) return true;
    if (resolve_path(p1, r1, sizeof r1) && resolve_path(p2, r2, sizeof r2))
    {
        if (strcmp(r1, r2) == 0) return true;
    }
    if (stat(p1, &st1) == 0 && stat(p2, &st2) == 0)
        return (st1.st_dev == st2.st_dev && st1.st_ino == st2.st_ino);
    return false;
}

void bm_init(BufferManager* bm)
{
    memset(bm, 0, sizeof *bm);
}

void bm_destroy(BufferManager* bm)
{
    uint32_t i;
    for (i = 0u; i < bm->count; ++i)
    {
        if (bm->docs[i])
        {
            doc_destroy(bm->docs[i]);
            MU_FREE(bm->docs[i]);
        }
    }
    memset(bm, 0, sizeof *bm);
}

Document* bm_current(BufferManager* bm)
{
    if (bm->count == 0u) return NULL;
    return bm->docs[bm->current < bm->count ? bm->current : 0u];
}

Document* bm_open(BufferManager* bm, const char* path)
{
    uint32_t i;
    Document* d;
    for (i = 0u; i < bm->count; ++i)
        if (bm->docs[i] && is_same_file(bm->docs[i]->path, path))
        {
            bm->current = i;
            bm_touch_recent(bm, bm->docs[i]->path);
            return bm->docs[i];
        }
    if (bm->count >= QUILL_MAX_BUFFERS) return NULL;
    d = (Document*)MU_CALLOC(1u, sizeof *d);
    if (!d) return NULL;
    if (!doc_init(d, 64u << 20))
    {
        MU_FREE(d);
        return NULL;
    }
    if (path && path[0])
    {
        if (!doc_load_file(d, path))
        {
            /* Keep an empty buffer with the requested path. */
            snprintf(d->path, sizeof d->path, "%s", path);
            doc_attach_syntax(d, syntax_create_for_path(path));
        }
        bm_touch_recent(bm, path);
    }
    bm->docs[bm->count] = d;
    bm->current = bm->count;
    bm->count++;
    return d;
}

bool bm_switch(BufferManager* bm, uint32_t idx)
{
    if (idx >= bm->count) return false;
    bm->current = idx;
    return true;
}

bool bm_close(BufferManager* bm, uint32_t idx)
{
    uint32_t i;
    if (idx >= bm->count) return false;
    doc_destroy(bm->docs[idx]);
    MU_FREE(bm->docs[idx]);
    for (i = idx; i + 1u < bm->count; ++i)
        bm->docs[i] = bm->docs[i + 1u];
    bm->count--;
    if (bm->count == 0u) bm->current = 0u;
    else if (bm->current >= bm->count) bm->current = bm->count - 1u;
    return true;
}

void bm_touch_recent(BufferManager* bm, const char* path)
{
    uint32_t i, j;
    if (!path || !path[0]) return;
    for (i = 0u; i < bm->nrecent; ++i)
        if (strcmp(bm->recent[i], path) == 0) break;
    if (i == bm->nrecent)
    {
        if (bm->nrecent < QUILL_MAX_BUFFERS)
            bm->nrecent++;
        else
            i = QUILL_MAX_BUFFERS - 1u;
    }
    for (j = i; j > 0u; --j)
        memcpy(bm->recent[j], bm->recent[j - 1u], sizeof bm->recent[j]);
    snprintf(bm->recent[0], sizeof bm->recent[0], "%s", path);
}
#include <GLFW/glfw3.h>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>


/* --- shaders (generated SPIR-V, formerly src/spv.h) --- */
/* Generated SPIR-V. Do not edit. */
#ifndef QUILL_SPV_H
#define QUILL_SPV_H
#include <stdint.h>
static const uint32_t solid_vert[] = {
    0x07230203u, 0x00010000u, 0x0008000bu, 0x0000003eu, 0x00000000u, 0x00020011u, 0x00000001u, 0x0006000bu,
    0x00000001u, 0x4c534c47u, 0x6474732eu, 0x3035342eu, 0x00000000u, 0x0003000eu, 0x00000000u, 0x00000001u,
    0x0010000fu, 0x00000000u, 0x00000004u, 0x6e69616du, 0x00000000u, 0x0000000bu, 0x00000021u, 0x00000029u,
    0x0000002bu, 0x0000002eu, 0x0000002fu, 0x00000031u, 0x00000032u, 0x00000035u, 0x00000037u, 0x00000039u,
    0x00030003u, 0x00000002u, 0x000001c2u, 0x00040005u, 0x00000004u, 0x6e69616du, 0x00000000u, 0x00030005u,
    0x00000009u, 0x0063646eu, 0x00030005u, 0x0000000bu, 0x00736f70u, 0x00030005u, 0x0000000du, 0x00004350u,
    0x00050006u, 0x0000000du, 0x00000000u, 0x65726373u, 0x00006e65u, 0x00050006u, 0x0000000du, 0x00000001u,
    0x646e6977u, 0x0000776fu, 0x00040006u, 0x0000000du, 0x00000002u, 0x00646170u, 0x00030005u, 0x0000000fu,
    0x00006370u, 0x00060005u, 0x0000001fu, 0x505f6c67u, 0x65567265u, 0x78657472u, 0x00000000u, 0x00060006u,
    0x0000001fu, 0x00000000u, 0x505f6c67u, 0x7469736fu, 0x006e6f69u, 0x00070006u, 0x0000001fu, 0x00000001u,
    0x505f6c67u, 0x746e696fu, 0x657a6953u, 0x00000000u, 0x00070006u, 0x0000001fu, 0x00000002u, 0x435f6c67u,
    0x4470696cu, 0x61747369u, 0x0065636eu, 0x00070006u, 0x0000001fu, 0x00000003u, 0x435f6c67u, 0x446c6c75u,
    0x61747369u, 0x0065636eu, 0x00030005u, 0x00000021u, 0x00000000u, 0x00040005u, 0x00000029u, 0x6c6f4376u,
    0x0000726fu, 0x00040005u, 0x0000002bu, 0x6f6c6f63u, 0x00000072u, 0x00030005u, 0x0000002eu, 0x00565576u,
    0x00030005u, 0x0000002fu, 0x00007675u, 0x00040005u, 0x00000031u, 0x7a695376u, 0x00000065u, 0x00040005u,
    0x00000032u, 0x657a6973u, 0x00000000u, 0x00040005u, 0x00000035u, 0x64615276u, 0x00737569u, 0x00040005u,
    0x00000037u, 0x69646172u, 0x00007375u, 0x00040005u, 0x00000039u, 0x6e695776u, 0x00776f64u, 0x00040047u,
    0x0000000bu, 0x0000001eu, 0x00000000u, 0x00030047u, 0x0000000du, 0x00000002u, 0x00050048u, 0x0000000du,
    0x00000000u, 0x00000023u, 0x00000000u, 0x00050048u, 0x0000000du, 0x00000001u, 0x00000023u, 0x00000008u,
    0x00050048u, 0x0000000du, 0x00000002u, 0x00000023u, 0x0000000cu, 0x00030047u, 0x0000001fu, 0x00000002u,
    0x00050048u, 0x0000001fu, 0x00000000u, 0x0000000bu, 0x00000000u, 0x00050048u, 0x0000001fu, 0x00000001u,
    0x0000000bu, 0x00000001u, 0x00050048u, 0x0000001fu, 0x00000002u, 0x0000000bu, 0x00000003u, 0x00050048u,
    0x0000001fu, 0x00000003u, 0x0000000bu, 0x00000004u, 0x00040047u, 0x00000029u, 0x0000001eu, 0x00000000u,
    0x00040047u, 0x0000002bu, 0x0000001eu, 0x00000001u, 0x00040047u, 0x0000002eu, 0x0000001eu, 0x00000001u,
    0x00040047u, 0x0000002fu, 0x0000001eu, 0x00000002u, 0x00040047u, 0x00000031u, 0x0000001eu, 0x00000002u,
    0x00040047u, 0x00000032u, 0x0000001eu, 0x00000003u, 0x00040047u, 0x00000035u, 0x0000001eu, 0x00000003u,
    0x00040047u, 0x00000037u, 0x0000001eu, 0x00000004u, 0x00040047u, 0x00000039u, 0x0000001eu, 0x00000004u,
    0x00020013u, 0x00000002u, 0x00030021u, 0x00000003u, 0x00000002u, 0x00030016u, 0x00000006u, 0x00000020u,
    0x00040017u, 0x00000007u, 0x00000006u, 0x00000002u, 0x00040020u, 0x00000008u, 0x00000007u, 0x00000007u,
    0x00040020u, 0x0000000au, 0x00000001u, 0x00000007u, 0x0004003bu, 0x0000000au, 0x0000000bu, 0x00000001u,
    0x0005001eu, 0x0000000du, 0x00000007u, 0x00000006u, 0x00000006u, 0x00040020u, 0x0000000eu, 0x00000009u,
    0x0000000du, 0x0004003bu, 0x0000000eu, 0x0000000fu, 0x00000009u, 0x00040015u, 0x00000010u, 0x00000020u,
    0x00000001u, 0x0004002bu, 0x00000010u, 0x00000011u, 0x00000000u, 0x00040020u, 0x00000012u, 0x00000009u,
    0x00000007u, 0x0004002bu, 0x00000006u, 0x00000016u, 0x40000000u, 0x0004002bu, 0x00000006u, 0x00000018u,
    0x3f800000u, 0x00040017u, 0x0000001bu, 0x00000006u, 0x00000004u, 0x00040015u, 0x0000001cu, 0x00000020u,
    0x00000000u, 0x0004002bu, 0x0000001cu, 0x0000001du, 0x00000001u, 0x0004001cu, 0x0000001eu, 0x00000006u,
    0x0000001du, 0x0006001eu, 0x0000001fu, 0x0000001bu, 0x00000006u, 0x0000001eu, 0x0000001eu, 0x00040020u,
    0x00000020u, 0x00000003u, 0x0000001fu, 0x0004003bu, 0x00000020u, 0x00000021u, 0x00000003u, 0x0004002bu,
    0x00000006u, 0x00000023u, 0x00000000u, 0x00040020u, 0x00000027u, 0x00000003u, 0x0000001bu, 0x0004003bu,
    0x00000027u, 0x00000029u, 0x00000003u, 0x00040020u, 0x0000002au, 0x00000001u, 0x0000001bu, 0x0004003bu,
    0x0000002au, 0x0000002bu, 0x00000001u, 0x00040020u, 0x0000002du, 0x00000003u, 0x00000007u, 0x0004003bu,
    0x0000002du, 0x0000002eu, 0x00000003u, 0x0004003bu, 0x0000000au, 0x0000002fu, 0x00000001u, 0x0004003bu,
    0x0000002du, 0x00000031u, 0x00000003u, 0x0004003bu, 0x0000000au, 0x00000032u, 0x00000001u, 0x00040020u,
    0x00000034u, 0x00000003u, 0x00000006u, 0x0004003bu, 0x00000034u, 0x00000035u, 0x00000003u, 0x00040020u,
    0x00000036u, 0x00000001u, 0x00000006u, 0x0004003bu, 0x00000036u, 0x00000037u, 0x00000001u, 0x0004003bu,
    0x00000034u, 0x00000039u, 0x00000003u, 0x0004002bu, 0x00000010u, 0x0000003au, 0x00000001u, 0x00040020u,
    0x0000003bu, 0x00000009u, 0x00000006u, 0x00050036u, 0x00000002u, 0x00000004u, 0x00000000u, 0x00000003u,
    0x000200f8u, 0x00000005u, 0x0004003bu, 0x00000008u, 0x00000009u, 0x00000007u, 0x0004003du, 0x00000007u,
    0x0000000cu, 0x0000000bu, 0x00050041u, 0x00000012u, 0x00000013u, 0x0000000fu, 0x00000011u, 0x0004003du,
    0x00000007u, 0x00000014u, 0x00000013u, 0x00050088u, 0x00000007u, 0x00000015u, 0x0000000cu, 0x00000014u,
    0x0005008eu, 0x00000007u, 0x00000017u, 0x00000015u, 0x00000016u, 0x00050050u, 0x00000007u, 0x00000019u,
    0x00000018u, 0x00000018u, 0x00050083u, 0x00000007u, 0x0000001au, 0x00000017u, 0x00000019u, 0x0003003eu,
    0x00000009u, 0x0000001au, 0x0004003du, 0x00000007u, 0x00000022u, 0x00000009u, 0x00050051u, 0x00000006u,
    0x00000024u, 0x00000022u, 0x00000000u, 0x00050051u, 0x00000006u, 0x00000025u, 0x00000022u, 0x00000001u,
    0x00070050u, 0x0000001bu, 0x00000026u, 0x00000024u, 0x00000025u, 0x00000023u, 0x00000018u, 0x00050041u,
    0x00000027u, 0x00000028u, 0x00000021u, 0x00000011u, 0x0003003eu, 0x00000028u, 0x00000026u, 0x0004003du,
    0x0000001bu, 0x0000002cu, 0x0000002bu, 0x0003003eu, 0x00000029u, 0x0000002cu, 0x0004003du, 0x00000007u,
    0x00000030u, 0x0000002fu, 0x0003003eu, 0x0000002eu, 0x00000030u, 0x0004003du, 0x00000007u, 0x00000033u,
    0x00000032u, 0x0003003eu, 0x00000031u, 0x00000033u, 0x0004003du, 0x00000006u, 0x00000038u, 0x00000037u,
    0x0003003eu, 0x00000035u, 0x00000038u, 0x00050041u, 0x0000003bu, 0x0000003cu, 0x0000000fu, 0x0000003au,
    0x0004003du, 0x00000006u, 0x0000003du, 0x0000003cu, 0x0003003eu, 0x00000039u, 0x0000003du, 0x000100fdu,
    0x00010038u,
};
static const uint32_t solid_frag[] = {
    0x07230203u, 0x00010000u, 0x0008000bu, 0x00000062u, 0x00000000u, 0x00020011u, 0x00000001u, 0x0006000bu,
    0x00000001u, 0x4c534c47u, 0x6474732eu, 0x3035342eu, 0x00000000u, 0x0003000eu, 0x00000000u, 0x00000001u,
    0x000b000fu, 0x00000004u, 0x00000004u, 0x6e69616du, 0x00000000u, 0x0000000bu, 0x00000016u, 0x00000028u,
    0x0000004du, 0x00000053u, 0x00000057u, 0x00030010u, 0x00000004u, 0x00000007u, 0x00030003u, 0x00000002u,
    0x000001c2u, 0x00040005u, 0x00000004u, 0x6e69616du, 0x00000000u, 0x00040005u, 0x00000008u, 0x68706c61u,
    0x00000061u, 0x00040005u, 0x0000000bu, 0x64615276u, 0x00737569u, 0x00050005u, 0x00000014u, 0x666c6168u,
    0x7a69735fu, 0x00000065u, 0x00040005u, 0x00000016u, 0x7a695376u, 0x00000065u, 0x00030005u, 0x0000001cu,
    0x00000072u, 0x00030005u, 0x00000027u, 0x00000070u, 0x00030005u, 0x00000028u, 0x00565576u, 0x00030005u,
    0x0000002eu, 0x00000071u, 0x00030005u, 0x00000036u, 0x00000064u, 0x00030005u, 0x0000004au, 0x00000061u,
    0x00040005u, 0x0000004du, 0x6c6f4376u, 0x0000726fu, 0x00040005u, 0x00000053u, 0x6e695776u, 0x00776f64u,
    0x00050005u, 0x00000057u, 0x4374756fu, 0x726f6c6fu, 0x00000000u, 0x00040047u, 0x0000000bu, 0x0000001eu,
    0x00000003u, 0x00040047u, 0x00000016u, 0x0000001eu, 0x00000002u, 0x00040047u, 0x00000028u, 0x0000001eu,
    0x00000001u, 0x00040047u, 0x0000004du, 0x0000001eu, 0x00000000u, 0x00040047u, 0x00000053u, 0x0000001eu,
    0x00000004u, 0x00040047u, 0x00000057u, 0x0000001eu, 0x00000000u, 0x00020013u, 0x00000002u, 0x00030021u,
    0x00000003u, 0x00000002u, 0x00030016u, 0x00000006u, 0x00000020u, 0x00040020u, 0x00000007u, 0x00000007u,
    0x00000006u, 0x0004002bu, 0x00000006u, 0x00000009u, 0x3f800000u, 0x00040020u, 0x0000000au, 0x00000001u,
    0x00000006u, 0x0004003bu, 0x0000000au, 0x0000000bu, 0x00000001u, 0x0004002bu, 0x00000006u, 0x0000000du,
    0x3f000000u, 0x00020014u, 0x0000000eu, 0x00040017u, 0x00000012u, 0x00000006u, 0x00000002u, 0x00040020u,
    0x00000013u, 0x00000007u, 0x00000012u, 0x00040020u, 0x00000015u, 0x00000001u, 0x00000012u, 0x0004003bu,
    0x00000015u, 0x00000016u, 0x00000001u, 0x0004002bu, 0x00000006u, 0x00000019u, 0x3a83126fu, 0x0005002cu,
    0x00000012u, 0x0000001au, 0x00000019u, 0x00000019u, 0x00040015u, 0x0000001eu, 0x00000020u, 0x00000000u,
    0x0004002bu, 0x0000001eu, 0x0000001fu, 0x00000000u, 0x0004002bu, 0x0000001eu, 0x00000022u, 0x00000001u,
    0x0004003bu, 0x00000015u, 0x00000028u, 0x00000001u, 0x0004002bu, 0x00000006u, 0x00000038u, 0x00000000u,
    0x0004002bu, 0x00000006u, 0x00000045u, 0xbf400000u, 0x0004002bu, 0x00000006u, 0x00000046u, 0x3f400000u,
    0x00040017u, 0x0000004bu, 0x00000006u, 0x00000004u, 0x00040020u, 0x0000004cu, 0x00000001u, 0x0000004bu,
    0x0004003bu, 0x0000004cu, 0x0000004du, 0x00000001u, 0x0004002bu, 0x0000001eu, 0x0000004eu, 0x00000003u,
    0x0004003bu, 0x0000000au, 0x00000053u, 0x00000001u, 0x00040020u, 0x00000056u, 0x00000003u, 0x0000004bu,
    0x0004003bu, 0x00000056u, 0x00000057u, 0x00000003u, 0x00040017u, 0x00000058u, 0x00000006u, 0x00000003u,
    0x00050036u, 0x00000002u, 0x00000004u, 0x00000000u, 0x00000003u, 0x000200f8u, 0x00000005u, 0x0004003bu,
    0x00000007u, 0x00000008u, 0x00000007u, 0x0004003bu, 0x00000013u, 0x00000014u, 0x00000007u, 0x0004003bu,
    0x00000007u, 0x0000001cu, 0x00000007u, 0x0004003bu, 0x00000013u, 0x00000027u, 0x00000007u, 0x0004003bu,
    0x00000013u, 0x0000002eu, 0x00000007u, 0x0004003bu, 0x00000007u, 0x00000036u, 0x00000007u, 0x0004003bu,
    0x00000007u, 0x0000004au, 0x00000007u, 0x0003003eu, 0x00000008u, 0x00000009u, 0x0004003du, 0x00000006u,
    0x0000000cu, 0x0000000bu, 0x000500bau, 0x0000000eu, 0x0000000fu, 0x0000000cu, 0x0000000du, 0x000300f7u,
    0x00000011u, 0x00000000u, 0x000400fau, 0x0000000fu, 0x00000010u, 0x00000011u, 0x000200f8u, 0x00000010u,
    0x0004003du, 0x00000012u, 0x00000017u, 0x00000016u, 0x0005008eu, 0x00000012u, 0x00000018u, 0x00000017u,
    0x0000000du, 0x0007000cu, 0x00000012u, 0x0000001bu, 0x00000001u, 0x00000028u, 0x00000018u, 0x0000001au,
    0x0003003eu, 0x00000014u, 0x0000001bu, 0x0004003du, 0x00000006u, 0x0000001du, 0x0000000bu, 0x00050041u,
    0x00000007u, 0x00000020u, 0x00000014u, 0x0000001fu, 0x0004003du, 0x00000006u, 0x00000021u, 0x00000020u,
    0x00050041u, 0x00000007u, 0x00000023u, 0x00000014u, 0x00000022u, 0x0004003du, 0x00000006u, 0x00000024u,
    0x00000023u, 0x0007000cu, 0x00000006u, 0x00000025u, 0x00000001u, 0x00000025u, 0x00000021u, 0x00000024u,
    0x0007000cu, 0x00000006u, 0x00000026u, 0x00000001u, 0x00000025u, 0x0000001du, 0x00000025u, 0x0003003eu,
    0x0000001cu, 0x00000026u, 0x0004003du, 0x00000012u, 0x00000029u, 0x00000028u, 0x00050050u, 0x00000012u,
    0x0000002au, 0x0000000du, 0x0000000du, 0x00050083u, 0x00000012u, 0x0000002bu, 0x00000029u, 0x0000002au,
    0x0004003du, 0x00000012u, 0x0000002cu, 0x00000016u, 0x00050085u, 0x00000012u, 0x0000002du, 0x0000002bu,
    0x0000002cu, 0x0003003eu, 0x00000027u, 0x0000002du, 0x0004003du, 0x00000012u, 0x0000002fu, 0x00000027u,
    0x0006000cu, 0x00000012u, 0x00000030u, 0x00000001u, 0x00000004u, 0x0000002fu, 0x0004003du, 0x00000012u,
    0x00000031u, 0x00000014u, 0x0004003du, 0x00000006u, 0x00000032u, 0x0000001cu, 0x00050050u, 0x00000012u,
    0x00000033u, 0x00000032u, 0x00000032u, 0x00050083u, 0x00000012u, 0x00000034u, 0x00000031u, 0x00000033u,
    0x00050083u, 0x00000012u, 0x00000035u, 0x00000030u, 0x00000034u, 0x0003003eu, 0x0000002eu, 0x00000035u,
    0x0004003du, 0x00000012u, 0x00000037u, 0x0000002eu, 0x00050050u, 0x00000012u, 0x00000039u, 0x00000038u,
    0x00000038u, 0x0007000cu, 0x00000012u, 0x0000003au, 0x00000001u, 0x00000028u, 0x00000037u, 0x00000039u,
    0x0006000cu, 0x00000006u, 0x0000003bu, 0x00000001u, 0x00000042u, 0x0000003au, 0x00050041u, 0x00000007u,
    0x0000003cu, 0x0000002eu, 0x0000001fu, 0x0004003du, 0x00000006u, 0x0000003du, 0x0000003cu, 0x00050041u,
    0x00000007u, 0x0000003eu, 0x0000002eu, 0x00000022u, 0x0004003du, 0x00000006u, 0x0000003fu, 0x0000003eu,
    0x0007000cu, 0x00000006u, 0x00000040u, 0x00000001u, 0x00000028u, 0x0000003du, 0x0000003fu, 0x0007000cu,
    0x00000006u, 0x00000041u, 0x00000001u, 0x00000025u, 0x00000040u, 0x00000038u, 0x00050081u, 0x00000006u,
    0x00000042u, 0x0000003bu, 0x00000041u, 0x0004003du, 0x00000006u, 0x00000043u, 0x0000001cu, 0x00050083u,
    0x00000006u, 0x00000044u, 0x00000042u, 0x00000043u, 0x0003003eu, 0x00000036u, 0x00000044u, 0x0004003du,
    0x00000006u, 0x00000047u, 0x00000036u, 0x0008000cu, 0x00000006u, 0x00000048u, 0x00000001u, 0x00000031u,
    0x00000045u, 0x00000046u, 0x00000047u, 0x00050083u, 0x00000006u, 0x00000049u, 0x00000009u, 0x00000048u,
    0x0003003eu, 0x00000008u, 0x00000049u, 0x000200f9u, 0x00000011u, 0x000200f8u, 0x00000011u, 0x00050041u,
    0x0000000au, 0x0000004fu, 0x0000004du, 0x0000004eu, 0x0004003du, 0x00000006u, 0x00000050u, 0x0000004fu,
    0x0004003du, 0x00000006u, 0x00000051u, 0x00000008u, 0x00050085u, 0x00000006u, 0x00000052u, 0x00000050u,
    0x00000051u, 0x0004003du, 0x00000006u, 0x00000054u, 0x00000053u, 0x00050085u, 0x00000006u, 0x00000055u,
    0x00000052u, 0x00000054u, 0x0003003eu, 0x0000004au, 0x00000055u, 0x0004003du, 0x0000004bu, 0x00000059u,
    0x0000004du, 0x0008004fu, 0x00000058u, 0x0000005au, 0x00000059u, 0x00000059u, 0x00000000u, 0x00000001u,
    0x00000002u, 0x0004003du, 0x00000006u, 0x0000005bu, 0x0000004au, 0x0005008eu, 0x00000058u, 0x0000005cu,
    0x0000005au, 0x0000005bu, 0x0004003du, 0x00000006u, 0x0000005du, 0x0000004au, 0x00050051u, 0x00000006u,
    0x0000005eu, 0x0000005cu, 0x00000000u, 0x00050051u, 0x00000006u, 0x0000005fu, 0x0000005cu, 0x00000001u,
    0x00050051u, 0x00000006u, 0x00000060u, 0x0000005cu, 0x00000002u, 0x00070050u, 0x0000004bu, 0x00000061u,
    0x0000005eu, 0x0000005fu, 0x00000060u, 0x0000005du, 0x0003003eu, 0x00000057u, 0x00000061u, 0x000100fdu,
    0x00010038u,
};
static const uint32_t glyph_vert[] = {
    0x07230203u, 0x00010000u, 0x0008000bu, 0x00000031u, 0x00000000u, 0x00020011u, 0x00000001u, 0x0006000bu,
    0x00000001u, 0x4c534c47u, 0x6474732eu, 0x3035342eu, 0x00000000u, 0x0003000eu, 0x00000000u, 0x00000001u,
    0x000b000fu, 0x00000000u, 0x00000004u, 0x6e69616du, 0x00000000u, 0x0000000bu, 0x00000021u, 0x0000002au,
    0x0000002bu, 0x0000002du, 0x0000002fu, 0x00030003u, 0x00000002u, 0x000001c2u, 0x00040005u, 0x00000004u,
    0x6e69616du, 0x00000000u, 0x00030005u, 0x00000009u, 0x0063646eu, 0x00030005u, 0x0000000bu, 0x00736f70u,
    0x00030005u, 0x0000000du, 0x00004350u, 0x00050006u, 0x0000000du, 0x00000000u, 0x65726373u, 0x00006e65u,
    0x00050006u, 0x0000000du, 0x00000001u, 0x6d6d6167u, 0x00000061u, 0x00060006u, 0x0000000du, 0x00000002u,
    0x746e6f63u, 0x74736172u, 0x00000000u, 0x00050006u, 0x0000000du, 0x00000003u, 0x646e6977u, 0x0000776fu,
    0x00040006u, 0x0000000du, 0x00000004u, 0x00646170u, 0x00030005u, 0x0000000fu, 0x00006370u, 0x00060005u,
    0x0000001fu, 0x505f6c67u, 0x65567265u, 0x78657472u, 0x00000000u, 0x00060006u, 0x0000001fu, 0x00000000u,
    0x505f6c67u, 0x7469736fu, 0x006e6f69u, 0x00070006u, 0x0000001fu, 0x00000001u, 0x505f6c67u, 0x746e696fu,
    0x657a6953u, 0x00000000u, 0x00070006u, 0x0000001fu, 0x00000002u, 0x435f6c67u, 0x4470696cu, 0x61747369u,
    0x0065636eu, 0x00070006u, 0x0000001fu, 0x00000003u, 0x435f6c67u, 0x446c6c75u, 0x61747369u, 0x0065636eu,
    0x00030005u, 0x00000021u, 0x00000000u, 0x00030005u, 0x0000002au, 0x00565576u, 0x00030005u, 0x0000002bu,
    0x00007675u, 0x00040005u, 0x0000002du, 0x6c6f4376u, 0x0000726fu, 0x00040005u, 0x0000002fu, 0x6f6c6f63u,
    0x00000072u, 0x00040047u, 0x0000000bu, 0x0000001eu, 0x00000000u, 0x00030047u, 0x0000000du, 0x00000002u,
    0x00050048u, 0x0000000du, 0x00000000u, 0x00000023u, 0x00000000u, 0x00050048u, 0x0000000du, 0x00000001u,
    0x00000023u, 0x00000008u, 0x00050048u, 0x0000000du, 0x00000002u, 0x00000023u, 0x0000000cu, 0x00050048u,
    0x0000000du, 0x00000003u, 0x00000023u, 0x00000010u, 0x00050048u, 0x0000000du, 0x00000004u, 0x00000023u,
    0x00000014u, 0x00030047u, 0x0000001fu, 0x00000002u, 0x00050048u, 0x0000001fu, 0x00000000u, 0x0000000bu,
    0x00000000u, 0x00050048u, 0x0000001fu, 0x00000001u, 0x0000000bu, 0x00000001u, 0x00050048u, 0x0000001fu,
    0x00000002u, 0x0000000bu, 0x00000003u, 0x00050048u, 0x0000001fu, 0x00000003u, 0x0000000bu, 0x00000004u,
    0x00040047u, 0x0000002au, 0x0000001eu, 0x00000000u, 0x00040047u, 0x0000002bu, 0x0000001eu, 0x00000001u,
    0x00040047u, 0x0000002du, 0x0000001eu, 0x00000001u, 0x00040047u, 0x0000002fu, 0x0000001eu, 0x00000002u,
    0x00020013u, 0x00000002u, 0x00030021u, 0x00000003u, 0x00000002u, 0x00030016u, 0x00000006u, 0x00000020u,
    0x00040017u, 0x00000007u, 0x00000006u, 0x00000002u, 0x00040020u, 0x00000008u, 0x00000007u, 0x00000007u,
    0x00040020u, 0x0000000au, 0x00000001u, 0x00000007u, 0x0004003bu, 0x0000000au, 0x0000000bu, 0x00000001u,
    0x0007001eu, 0x0000000du, 0x00000007u, 0x00000006u, 0x00000006u, 0x00000006u, 0x00000006u, 0x00040020u,
    0x0000000eu, 0x00000009u, 0x0000000du, 0x0004003bu, 0x0000000eu, 0x0000000fu, 0x00000009u, 0x00040015u,
    0x00000010u, 0x00000020u, 0x00000001u, 0x0004002bu, 0x00000010u, 0x00000011u, 0x00000000u, 0x00040020u,
    0x00000012u, 0x00000009u, 0x00000007u, 0x0004002bu, 0x00000006u, 0x00000016u, 0x40000000u, 0x0004002bu,
    0x00000006u, 0x00000018u, 0x3f800000u, 0x00040017u, 0x0000001bu, 0x00000006u, 0x00000004u, 0x00040015u,
    0x0000001cu, 0x00000020u, 0x00000000u, 0x0004002bu, 0x0000001cu, 0x0000001du, 0x00000001u, 0x0004001cu,
    0x0000001eu, 0x00000006u, 0x0000001du, 0x0006001eu, 0x0000001fu, 0x0000001bu, 0x00000006u, 0x0000001eu,
    0x0000001eu, 0x00040020u, 0x00000020u, 0x00000003u, 0x0000001fu, 0x0004003bu, 0x00000020u, 0x00000021u,
    0x00000003u, 0x0004002bu, 0x00000006u, 0x00000023u, 0x00000000u, 0x00040020u, 0x00000027u, 0x00000003u,
    0x0000001bu, 0x00040020u, 0x00000029u, 0x00000003u, 0x00000007u, 0x0004003bu, 0x00000029u, 0x0000002au,
    0x00000003u, 0x0004003bu, 0x0000000au, 0x0000002bu, 0x00000001u, 0x0004003bu, 0x00000027u, 0x0000002du,
    0x00000003u, 0x00040020u, 0x0000002eu, 0x00000001u, 0x0000001bu, 0x0004003bu, 0x0000002eu, 0x0000002fu,
    0x00000001u, 0x00050036u, 0x00000002u, 0x00000004u, 0x00000000u, 0x00000003u, 0x000200f8u, 0x00000005u,
    0x0004003bu, 0x00000008u, 0x00000009u, 0x00000007u, 0x0004003du, 0x00000007u, 0x0000000cu, 0x0000000bu,
    0x00050041u, 0x00000012u, 0x00000013u, 0x0000000fu, 0x00000011u, 0x0004003du, 0x00000007u, 0x00000014u,
    0x00000013u, 0x00050088u, 0x00000007u, 0x00000015u, 0x0000000cu, 0x00000014u, 0x0005008eu, 0x00000007u,
    0x00000017u, 0x00000015u, 0x00000016u, 0x00050050u, 0x00000007u, 0x00000019u, 0x00000018u, 0x00000018u,
    0x00050083u, 0x00000007u, 0x0000001au, 0x00000017u, 0x00000019u, 0x0003003eu, 0x00000009u, 0x0000001au,
    0x0004003du, 0x00000007u, 0x00000022u, 0x00000009u, 0x00050051u, 0x00000006u, 0x00000024u, 0x00000022u,
    0x00000000u, 0x00050051u, 0x00000006u, 0x00000025u, 0x00000022u, 0x00000001u, 0x00070050u, 0x0000001bu,
    0x00000026u, 0x00000024u, 0x00000025u, 0x00000023u, 0x00000018u, 0x00050041u, 0x00000027u, 0x00000028u,
    0x00000021u, 0x00000011u, 0x0003003eu, 0x00000028u, 0x00000026u, 0x0004003du, 0x00000007u, 0x0000002cu,
    0x0000002bu, 0x0003003eu, 0x0000002au, 0x0000002cu, 0x0004003du, 0x0000001bu, 0x00000030u, 0x0000002fu,
    0x0003003eu, 0x0000002du, 0x00000030u, 0x000100fdu, 0x00010038u,
};
static const uint32_t glyph_frag[] = {
    0x07230203u, 0x00010000u, 0x0008000bu, 0x00000048u, 0x00000000u, 0x00020011u, 0x00000001u, 0x0006000bu,
    0x00000001u, 0x4c534c47u, 0x6474732eu, 0x3035342eu, 0x00000000u, 0x0003000eu, 0x00000000u, 0x00000001u,
    0x0008000fu, 0x00000004u, 0x00000004u, 0x6e69616du, 0x00000000u, 0x00000010u, 0x00000031u, 0x0000003du,
    0x00030010u, 0x00000004u, 0x00000007u, 0x00030003u, 0x00000002u, 0x000001c2u, 0x00040005u, 0x00000004u,
    0x6e69616du, 0x00000000u, 0x00030005u, 0x00000008u, 0x00766f63u, 0x00040005u, 0x0000000cu, 0x616c7461u,
    0x00000073u, 0x00030005u, 0x00000010u, 0x00565576u, 0x00030005u, 0x00000017u, 0x00000061u, 0x00030005u,
    0x00000019u, 0x00004350u, 0x00050006u, 0x00000019u, 0x00000000u, 0x65726373u, 0x00006e65u, 0x00050006u,
    0x00000019u, 0x00000001u, 0x6d6d6167u, 0x00000061u, 0x00060006u, 0x00000019u, 0x00000002u, 0x746e6f63u,
    0x74736172u, 0x00000000u, 0x00050006u, 0x00000019u, 0x00000003u, 0x646e6977u, 0x0000776fu, 0x00040006u,
    0x00000019u, 0x00000004u, 0x00646170u, 0x00030005u, 0x0000001bu, 0x00006370u, 0x00030005u, 0x0000002fu,
    0x00000041u, 0x00040005u, 0x00000031u, 0x6c6f4376u, 0x0000726fu, 0x00050005u, 0x0000003du, 0x4374756fu,
    0x726f6c6fu, 0x00000000u, 0x00040047u, 0x0000000cu, 0x00000021u, 0x00000000u, 0x00040047u, 0x0000000cu,
    0x00000022u, 0x00000000u, 0x00040047u, 0x00000010u, 0x0000001eu, 0x00000000u, 0x00030047u, 0x00000019u,
    0x00000002u, 0x00050048u, 0x00000019u, 0x00000000u, 0x00000023u, 0x00000000u, 0x00050048u, 0x00000019u,
    0x00000001u, 0x00000023u, 0x00000008u, 0x00050048u, 0x00000019u, 0x00000002u, 0x00000023u, 0x0000000cu,
    0x00050048u, 0x00000019u, 0x00000003u, 0x00000023u, 0x00000010u, 0x00050048u, 0x00000019u, 0x00000004u,
    0x00000023u, 0x00000014u, 0x00040047u, 0x00000031u, 0x0000001eu, 0x00000001u, 0x00040047u, 0x0000003du,
    0x0000001eu, 0x00000000u, 0x00020013u, 0x00000002u, 0x00030021u, 0x00000003u, 0x00000002u, 0x00030016u,
    0x00000006u, 0x00000020u, 0x00040020u, 0x00000007u, 0x00000007u, 0x00000006u, 0x00090019u, 0x00000009u,
    0x00000006u, 0x00000001u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000001u, 0x00000000u, 0x0003001bu,
    0x0000000au, 0x00000009u, 0x00040020u, 0x0000000bu, 0x00000000u, 0x0000000au, 0x0004003bu, 0x0000000bu,
    0x0000000cu, 0x00000000u, 0x00040017u, 0x0000000eu, 0x00000006u, 0x00000002u, 0x00040020u, 0x0000000fu,
    0x00000001u, 0x0000000eu, 0x0004003bu, 0x0000000fu, 0x00000010u, 0x00000001u, 0x00040017u, 0x00000012u,
    0x00000006u, 0x00000004u, 0x00040015u, 0x00000014u, 0x00000020u, 0x00000000u, 0x0004002bu, 0x00000014u,
    0x00000015u, 0x00000000u, 0x0007001eu, 0x00000019u, 0x0000000eu, 0x00000006u, 0x00000006u, 0x00000006u,
    0x00000006u, 0x00040020u, 0x0000001au, 0x00000009u, 0x00000019u, 0x0004003bu, 0x0000001au, 0x0000001bu,
    0x00000009u, 0x00040015u, 0x0000001cu, 0x00000020u, 0x00000001u, 0x0004002bu, 0x0000001cu, 0x0000001du,
    0x00000002u, 0x00040020u, 0x0000001eu, 0x00000009u, 0x00000006u, 0x0004002bu, 0x00000006u, 0x00000023u,
    0x3f800000u, 0x0004002bu, 0x00000006u, 0x00000028u, 0x00000000u, 0x0004002bu, 0x0000001cu, 0x0000002bu,
    0x00000001u, 0x00040020u, 0x00000030u, 0x00000001u, 0x00000012u, 0x0004003bu, 0x00000030u, 0x00000031u,
    0x00000001u, 0x0004002bu, 0x00000014u, 0x00000032u, 0x00000003u, 0x00040020u, 0x00000033u, 0x00000001u,
    0x00000006u, 0x0004002bu, 0x0000001cu, 0x00000038u, 0x00000003u, 0x00040020u, 0x0000003cu, 0x00000003u,
    0x00000012u, 0x0004003bu, 0x0000003cu, 0x0000003du, 0x00000003u, 0x00040017u, 0x0000003eu, 0x00000006u,
    0x00000003u, 0x00050036u, 0x00000002u, 0x00000004u, 0x00000000u, 0x00000003u, 0x000200f8u, 0x00000005u,
    0x0004003bu, 0x00000007u, 0x00000008u, 0x00000007u, 0x0004003bu, 0x00000007u, 0x00000017u, 0x00000007u,
    0x0004003bu, 0x00000007u, 0x0000002fu, 0x00000007u, 0x0004003du, 0x0000000au, 0x0000000du, 0x0000000cu,
    0x0004003du, 0x0000000eu, 0x00000011u, 0x00000010u, 0x00050057u, 0x00000012u, 0x00000013u, 0x0000000du,
    0x00000011u, 0x00050051u, 0x00000006u, 0x00000016u, 0x00000013u, 0x00000000u, 0x0003003eu, 0x00000008u,
    0x00000016u, 0x0004003du, 0x00000006u, 0x00000018u, 0x00000008u, 0x00050041u, 0x0000001eu, 0x0000001fu,
    0x0000001bu, 0x0000001du, 0x0004003du, 0x00000006u, 0x00000020u, 0x0000001fu, 0x0004003du, 0x00000006u,
    0x00000021u, 0x00000008u, 0x00050085u, 0x00000006u, 0x00000022u, 0x00000020u, 0x00000021u, 0x0004003du,
    0x00000006u, 0x00000024u, 0x00000008u, 0x00050083u, 0x00000006u, 0x00000025u, 0x00000023u, 0x00000024u,
    0x00050085u, 0x00000006u, 0x00000026u, 0x00000022u, 0x00000025u, 0x00050081u, 0x00000006u, 0x00000027u,
    0x00000018u, 0x00000026u, 0x0008000cu, 0x00000006u, 0x00000029u, 0x00000001u, 0x0000002bu, 0x00000027u,
    0x00000028u, 0x00000023u, 0x0003003eu, 0x00000017u, 0x00000029u, 0x0004003du, 0x00000006u, 0x0000002au,
    0x00000017u, 0x00050041u, 0x0000001eu, 0x0000002cu, 0x0000001bu, 0x0000002bu, 0x0004003du, 0x00000006u,
    0x0000002du, 0x0000002cu, 0x0007000cu, 0x00000006u, 0x0000002eu, 0x00000001u, 0x0000001au, 0x0000002au,
    0x0000002du, 0x0003003eu, 0x00000017u, 0x0000002eu, 0x00050041u, 0x00000033u, 0x00000034u, 0x00000031u,
    0x00000032u, 0x0004003du, 0x00000006u, 0x00000035u, 0x00000034u, 0x0004003du, 0x00000006u, 0x00000036u,
    0x00000017u, 0x00050085u, 0x00000006u, 0x00000037u, 0x00000035u, 0x00000036u, 0x00050041u, 0x0000001eu,
    0x00000039u, 0x0000001bu, 0x00000038u, 0x0004003du, 0x00000006u, 0x0000003au, 0x00000039u, 0x00050085u,
    0x00000006u, 0x0000003bu, 0x00000037u, 0x0000003au, 0x0003003eu, 0x0000002fu, 0x0000003bu, 0x0004003du,
    0x00000012u, 0x0000003fu, 0x00000031u, 0x0008004fu, 0x0000003eu, 0x00000040u, 0x0000003fu, 0x0000003fu,
    0x00000000u, 0x00000001u, 0x00000002u, 0x0004003du, 0x00000006u, 0x00000041u, 0x0000002fu, 0x0005008eu,
    0x0000003eu, 0x00000042u, 0x00000040u, 0x00000041u, 0x0004003du, 0x00000006u, 0x00000043u, 0x0000002fu,
    0x00050051u, 0x00000006u, 0x00000044u, 0x00000042u, 0x00000000u, 0x00050051u, 0x00000006u, 0x00000045u,
    0x00000042u, 0x00000001u, 0x00050051u, 0x00000006u, 0x00000046u, 0x00000042u, 0x00000002u, 0x00070050u,
    0x00000012u, 0x00000047u, 0x00000044u, 0x00000045u, 0x00000046u, 0x00000043u, 0x0003003eu, 0x0000003du,
    0x00000047u, 0x000100fdu, 0x00010038u,
};
static const uint32_t vfx_vert[] = {
    0x07230203u, 0x00010000u, 0x0008000bu, 0x00000034u, 0x00000000u, 0x00020011u, 0x00000001u, 0x0006000bu,
    0x00000001u, 0x4c534c47u, 0x6474732eu, 0x3035342eu, 0x00000000u, 0x0003000eu, 0x00000000u, 0x00000001u,
    0x000f000fu, 0x00000000u, 0x00000004u, 0x6e69616du, 0x00000000u, 0x0000000du, 0x00000012u, 0x00000026u,
    0x00000028u, 0x0000002au, 0x0000002bu, 0x0000002eu, 0x0000002fu, 0x00000031u, 0x00000032u, 0x00030003u,
    0x00000002u, 0x000001c2u, 0x00040005u, 0x00000004u, 0x6e69616du, 0x00000000u, 0x00060005u, 0x0000000bu,
    0x505f6c67u, 0x65567265u, 0x78657472u, 0x00000000u, 0x00060006u, 0x0000000bu, 0x00000000u, 0x505f6c67u,
    0x7469736fu, 0x006e6f69u, 0x00070006u, 0x0000000bu, 0x00000001u, 0x505f6c67u, 0x746e696fu, 0x657a6953u,
    0x00000000u, 0x00070006u, 0x0000000bu, 0x00000002u, 0x435f6c67u, 0x4470696cu, 0x61747369u, 0x0065636eu,
    0x00070006u, 0x0000000bu, 0x00000003u, 0x435f6c67u, 0x446c6c75u, 0x61747369u, 0x0065636eu, 0x00030005u,
    0x0000000du, 0x00000000u, 0x00040005u, 0x00000012u, 0x705f6e69u, 0x0000736fu, 0x00040005u, 0x00000014u,
    0x68737550u, 0x00000000u, 0x00050006u, 0x00000014u, 0x00000000u, 0x65726373u, 0x00006e65u, 0x00050006u,
    0x00000014u, 0x00000001u, 0x646e6977u, 0x0000776fu, 0x00040006u, 0x00000014u, 0x00000002u, 0x00646170u,
    0x00040005u, 0x00000016u, 0x68737570u, 0x00000000u, 0x00040005u, 0x00000026u, 0x6f635f76u, 0x00726f6cu,
    0x00050005u, 0x00000028u, 0x635f6e69u, 0x726f6c6fu, 0x00000000u, 0x00050005u, 0x0000002au, 0x61705f76u,
    0x736d6172u, 0x00000000u, 0x00050005u, 0x0000002bu, 0x705f6e69u, 0x6d617261u, 0x00000073u, 0x00040005u,
    0x0000002eu, 0x69735f76u, 0x0000657au, 0x00040005u, 0x0000002fu, 0x735f6e69u, 0x00657a69u, 0x00040005u,
    0x00000031u, 0x76755f76u, 0x00000000u, 0x00040005u, 0x00000032u, 0x755f6e69u, 0x00000076u, 0x00030047u,
    0x0000000bu, 0x00000002u, 0x00050048u, 0x0000000bu, 0x00000000u, 0x0000000bu, 0x00000000u, 0x00050048u,
    0x0000000bu, 0x00000001u, 0x0000000bu, 0x00000001u, 0x00050048u, 0x0000000bu, 0x00000002u, 0x0000000bu,
    0x00000003u, 0x00050048u, 0x0000000bu, 0x00000003u, 0x0000000bu, 0x00000004u, 0x00040047u, 0x00000012u,
    0x0000001eu, 0x00000000u, 0x00030047u, 0x00000014u, 0x00000002u, 0x00050048u, 0x00000014u, 0x00000000u,
    0x00000023u, 0x00000000u, 0x00050048u, 0x00000014u, 0x00000001u, 0x00000023u, 0x00000008u, 0x00050048u,
    0x00000014u, 0x00000002u, 0x00000023u, 0x0000000cu, 0x00040047u, 0x00000026u, 0x0000001eu, 0x00000000u,
    0x00040047u, 0x00000028u, 0x0000001eu, 0x00000001u, 0x00040047u, 0x0000002au, 0x0000001eu, 0x00000001u,
    0x00040047u, 0x0000002bu, 0x0000001eu, 0x00000002u, 0x00040047u, 0x0000002eu, 0x0000001eu, 0x00000002u,
    0x00040047u, 0x0000002fu, 0x0000001eu, 0x00000003u, 0x00040047u, 0x00000031u, 0x0000001eu, 0x00000003u,
    0x00040047u, 0x00000032u, 0x0000001eu, 0x00000004u, 0x00020013u, 0x00000002u, 0x00030021u, 0x00000003u,
    0x00000002u, 0x00030016u, 0x00000006u, 0x00000020u, 0x00040017u, 0x00000007u, 0x00000006u, 0x00000004u,
    0x00040015u, 0x00000008u, 0x00000020u, 0x00000000u, 0x0004002bu, 0x00000008u, 0x00000009u, 0x00000001u,
    0x0004001cu, 0x0000000au, 0x00000006u, 0x00000009u, 0x0006001eu, 0x0000000bu, 0x00000007u, 0x00000006u,
    0x0000000au, 0x0000000au, 0x00040020u, 0x0000000cu, 0x00000003u, 0x0000000bu, 0x0004003bu, 0x0000000cu,
    0x0000000du, 0x00000003u, 0x00040015u, 0x0000000eu, 0x00000020u, 0x00000001u, 0x0004002bu, 0x0000000eu,
    0x0000000fu, 0x00000000u, 0x00040017u, 0x00000010u, 0x00000006u, 0x00000002u, 0x00040020u, 0x00000011u,
    0x00000001u, 0x00000010u, 0x0004003bu, 0x00000011u, 0x00000012u, 0x00000001u, 0x0005001eu, 0x00000014u,
    0x00000010u, 0x00000006u, 0x00000006u, 0x00040020u, 0x00000015u, 0x00000009u, 0x00000014u, 0x0004003bu,
    0x00000015u, 0x00000016u, 0x00000009u, 0x00040020u, 0x00000017u, 0x00000009u, 0x00000010u, 0x0004002bu,
    0x00000006u, 0x0000001bu, 0x40000000u, 0x0004002bu, 0x00000006u, 0x0000001du, 0x3f800000u, 0x0004002bu,
    0x00000006u, 0x00000020u, 0x00000000u, 0x00040020u, 0x00000024u, 0x00000003u, 0x00000007u, 0x0004003bu,
    0x00000024u, 0x00000026u, 0x00000003u, 0x00040020u, 0x00000027u, 0x00000001u, 0x00000007u, 0x0004003bu,
    0x00000027u, 0x00000028u, 0x00000001u, 0x0004003bu, 0x00000024u, 0x0000002au, 0x00000003u, 0x0004003bu,
    0x00000027u, 0x0000002bu, 0x00000001u, 0x00040020u, 0x0000002du, 0x00000003u, 0x00000010u, 0x0004003bu,
    0x0000002du, 0x0000002eu, 0x00000003u, 0x0004003bu, 0x00000011u, 0x0000002fu, 0x00000001u, 0x0004003bu,
    0x0000002du, 0x00000031u, 0x00000003u, 0x0004003bu, 0x00000011u, 0x00000032u, 0x00000001u, 0x00050036u,
    0x00000002u, 0x00000004u, 0x00000000u, 0x00000003u, 0x000200f8u, 0x00000005u, 0x0004003du, 0x00000010u,
    0x00000013u, 0x00000012u, 0x00050041u, 0x00000017u, 0x00000018u, 0x00000016u, 0x0000000fu, 0x0004003du,
    0x00000010u, 0x00000019u, 0x00000018u, 0x00050088u, 0x00000010u, 0x0000001au, 0x00000013u, 0x00000019u,
    0x0005008eu, 0x00000010u, 0x0000001cu, 0x0000001au, 0x0000001bu, 0x00050050u, 0x00000010u, 0x0000001eu,
    0x0000001du, 0x0000001du, 0x00050083u, 0x00000010u, 0x0000001fu, 0x0000001cu, 0x0000001eu, 0x00050051u,
    0x00000006u, 0x00000021u, 0x0000001fu, 0x00000000u, 0x00050051u, 0x00000006u, 0x00000022u, 0x0000001fu,
    0x00000001u, 0x00070050u, 0x00000007u, 0x00000023u, 0x00000021u, 0x00000022u, 0x00000020u, 0x0000001du,
    0x00050041u, 0x00000024u, 0x00000025u, 0x0000000du, 0x0000000fu, 0x0003003eu, 0x00000025u, 0x00000023u,
    0x0004003du, 0x00000007u, 0x00000029u, 0x00000028u, 0x0003003eu, 0x00000026u, 0x00000029u, 0x0004003du,
    0x00000007u, 0x0000002cu, 0x0000002bu, 0x0003003eu, 0x0000002au, 0x0000002cu, 0x0004003du, 0x00000010u,
    0x00000030u, 0x0000002fu, 0x0003003eu, 0x0000002eu, 0x00000030u, 0x0004003du, 0x00000010u, 0x00000033u,
    0x00000032u, 0x0003003eu, 0x00000031u, 0x00000033u, 0x000100fdu, 0x00010038u,
};
static const uint32_t vfx_frag[] = {
    0x07230203u, 0x00010000u, 0x0008000bu, 0x000000b5u, 0x00000000u, 0x00020011u, 0x00000001u, 0x0006000bu,
    0x00000001u, 0x4c534c47u, 0x6474732eu, 0x3035342eu, 0x00000000u, 0x0003000eu, 0x00000000u, 0x00000001u,
    0x000a000fu, 0x00000004u, 0x00000004u, 0x6e69616du, 0x00000000u, 0x00000027u, 0x0000002fu, 0x00000038u,
    0x0000009au, 0x000000aau, 0x00030010u, 0x00000004u, 0x00000007u, 0x00030003u, 0x00000002u, 0x000001c2u,
    0x00040005u, 0x00000004u, 0x6e69616du, 0x00000000u, 0x00070005u, 0x0000000cu, 0x74636572u, 0x6664735fu,
    0x32667628u, 0x3266763bu, 0x0000003bu, 0x00030005u, 0x0000000au, 0x00000070u, 0x00030005u, 0x0000000bu,
    0x00000062u, 0x00030005u, 0x0000000eu, 0x00000071u, 0x00030005u, 0x00000025u, 0x00000062u, 0x00040005u,
    0x00000027u, 0x69735f76u, 0x0000657au, 0x00030005u, 0x0000002eu, 0x00000070u, 0x00040005u, 0x0000002fu,
    0x76755f76u, 0x00000000u, 0x00040005u, 0x00000035u, 0x70616873u, 0x00000065u, 0x00050005u, 0x00000038u,
    0x61705f76u, 0x736d6172u, 0x00000000u, 0x00040005u, 0x0000003cu, 0x6f727473u, 0x0000656bu, 0x00030005u,
    0x0000003fu, 0x00006161u, 0x00030005u, 0x00000049u, 0x00000064u, 0x00040005u, 0x00000056u, 0x68706c61u,
    0x00000061u, 0x00040005u, 0x0000007eu, 0x61726170u, 0x0000006du, 0x00040005u, 0x00000080u, 0x61726170u,
    0x0000006du, 0x00040005u, 0x0000008eu, 0x61726170u, 0x0000006du, 0x00040005u, 0x00000090u, 0x61726170u,
    0x0000006du, 0x00030005u, 0x00000099u, 0x00000061u, 0x00040005u, 0x0000009au, 0x6f635f76u, 0x00726f6cu,
    0x00040005u, 0x000000a0u, 0x68737550u, 0x00000000u, 0x00050006u, 0x000000a0u, 0x00000000u, 0x65726373u,
    0x00006e65u, 0x00050006u, 0x000000a0u, 0x00000001u, 0x646e6977u, 0x0000776fu, 0x00040006u, 0x000000a0u,
    0x00000002u, 0x00646170u, 0x00030005u, 0x000000a2u, 0x00006370u, 0x00050005u, 0x000000aau, 0x5f74756fu,
    0x6f6c6f63u, 0x00000072u, 0x00040047u, 0x00000027u, 0x0000001eu, 0x00000002u, 0x00040047u, 0x0000002fu,
    0x0000001eu, 0x00000003u, 0x00040047u, 0x00000038u, 0x0000001eu, 0x00000001u, 0x00040047u, 0x0000009au,
    0x0000001eu, 0x00000000u, 0x00030047u, 0x000000a0u, 0x00000002u, 0x00050048u, 0x000000a0u, 0x00000000u,
    0x00000023u, 0x00000000u, 0x00050048u, 0x000000a0u, 0x00000001u, 0x00000023u, 0x00000008u, 0x00050048u,
    0x000000a0u, 0x00000002u, 0x00000023u, 0x0000000cu, 0x00040047u, 0x000000aau, 0x0000001eu, 0x00000000u,
    0x00020013u, 0x00000002u, 0x00030021u, 0x00000003u, 0x00000002u, 0x00030016u, 0x00000006u, 0x00000020u,
    0x00040017u, 0x00000007u, 0x00000006u, 0x00000002u, 0x00040020u, 0x00000008u, 0x00000007u, 0x00000007u,
    0x00050021u, 0x00000009u, 0x00000006u, 0x00000008u, 0x00000008u, 0x0004002bu, 0x00000006u, 0x00000014u,
    0x00000000u, 0x00040015u, 0x00000018u, 0x00000020u, 0x00000000u, 0x0004002bu, 0x00000018u, 0x00000019u,
    0x00000000u, 0x00040020u, 0x0000001au, 0x00000007u, 0x00000006u, 0x0004002bu, 0x00000018u, 0x0000001du,
    0x00000001u, 0x00040020u, 0x00000026u, 0x00000001u, 0x00000007u, 0x0004003bu, 0x00000026u, 0x00000027u,
    0x00000001u, 0x0004002bu, 0x00000006u, 0x00000029u, 0x3f000000u, 0x0004002bu, 0x00000006u, 0x0000002bu,
    0x3a83126fu, 0x0005002cu, 0x00000007u, 0x0000002cu, 0x0000002bu, 0x0000002bu, 0x0004003bu, 0x00000026u,
    0x0000002fu, 0x00000001u, 0x00040017u, 0x00000036u, 0x00000006u, 0x00000004u, 0x00040020u, 0x00000037u,
    0x00000001u, 0x00000036u, 0x0004003bu, 0x00000037u, 0x00000038u, 0x00000001u, 0x00040020u, 0x00000039u,
    0x00000001u, 0x00000006u, 0x0004002bu, 0x00000018u, 0x00000040u, 0x00000002u, 0x00020014u, 0x00000045u,
    0x0004002bu, 0x00000006u, 0x0000004eu, 0x3f800000u, 0x0004002bu, 0x00000006u, 0x0000005fu, 0x3fc00000u,
    0x0004002bu, 0x00000006u, 0x0000007au, 0x40200000u, 0x0004003bu, 0x00000037u, 0x0000009au, 0x00000001u,
    0x0004002bu, 0x00000018u, 0x0000009bu, 0x00000003u, 0x0005001eu, 0x000000a0u, 0x00000007u, 0x00000006u,
    0x00000006u, 0x00040020u, 0x000000a1u, 0x00000009u, 0x000000a0u, 0x0004003bu, 0x000000a1u, 0x000000a2u,
    0x00000009u, 0x00040015u, 0x000000a3u, 0x00000020u, 0x00000001u, 0x0004002bu, 0x000000a3u, 0x000000a4u,
    0x00000001u, 0x00040020u, 0x000000a5u, 0x00000009u, 0x00000006u, 0x00040020u, 0x000000a9u, 0x00000003u,
    0x00000036u, 0x0004003bu, 0x000000a9u, 0x000000aau, 0x00000003u, 0x00040017u, 0x000000abu, 0x00000006u,
    0x00000003u, 0x00050036u, 0x00000002u, 0x00000004u, 0x00000000u, 0x00000003u, 0x000200f8u, 0x00000005u,
    0x0004003bu, 0x00000008u, 0x00000025u, 0x00000007u, 0x0004003bu, 0x00000008u, 0x0000002eu, 0x00000007u,
    0x0004003bu, 0x0000001au, 0x00000035u, 0x00000007u, 0x0004003bu, 0x0000001au, 0x0000003cu, 0x00000007u,
    0x0004003bu, 0x0000001au, 0x0000003fu, 0x00000007u, 0x0004003bu, 0x0000001au, 0x00000049u, 0x00000007u,
    0x0004003bu, 0x0000001au, 0x00000056u, 0x00000007u, 0x0004003bu, 0x00000008u, 0x0000007eu, 0x00000007u,
    0x0004003bu, 0x00000008u, 0x00000080u, 0x00000007u, 0x0004003bu, 0x00000008u, 0x0000008eu, 0x00000007u,
    0x0004003bu, 0x00000008u, 0x00000090u, 0x00000007u, 0x0004003bu, 0x0000001au, 0x00000099u, 0x00000007u,
    0x0004003du, 0x00000007u, 0x00000028u, 0x00000027u, 0x0005008eu, 0x00000007u, 0x0000002au, 0x00000028u,
    0x00000029u, 0x0007000cu, 0x00000007u, 0x0000002du, 0x00000001u, 0x00000028u, 0x0000002au, 0x0000002cu,
    0x0003003eu, 0x00000025u, 0x0000002du, 0x0004003du, 0x00000007u, 0x00000030u, 0x0000002fu, 0x00050050u,
    0x00000007u, 0x00000031u, 0x00000029u, 0x00000029u, 0x00050083u, 0x00000007u, 0x00000032u, 0x00000030u,
    0x00000031u, 0x0004003du, 0x00000007u, 0x00000033u, 0x00000027u, 0x00050085u, 0x00000007u, 0x00000034u,
    0x00000032u, 0x00000033u, 0x0003003eu, 0x0000002eu, 0x00000034u, 0x00050041u, 0x00000039u, 0x0000003au,
    0x00000038u, 0x00000019u, 0x0004003du, 0x00000006u, 0x0000003bu, 0x0000003au, 0x0003003eu, 0x00000035u,
    0x0000003bu, 0x00050041u, 0x00000039u, 0x0000003du, 0x00000038u, 0x0000001du, 0x0004003du, 0x00000006u,
    0x0000003eu, 0x0000003du, 0x0003003eu, 0x0000003cu, 0x0000003eu, 0x00050041u, 0x00000039u, 0x00000041u,
    0x00000038u, 0x00000040u, 0x0004003du, 0x00000006u, 0x00000042u, 0x00000041u, 0x0007000cu, 0x00000006u,
    0x00000043u, 0x00000001u, 0x00000028u, 0x00000042u, 0x00000029u, 0x0003003eu, 0x0000003fu, 0x00000043u,
    0x0004003du, 0x00000006u, 0x00000044u, 0x00000035u, 0x000500b8u, 0x00000045u, 0x00000046u, 0x00000044u,
    0x00000029u, 0x000300f7u, 0x00000048u, 0x00000000u, 0x000400fau, 0x00000046u, 0x00000047u, 0x0000005du,
    0x000200f8u, 0x00000047u, 0x0004003du, 0x00000007u, 0x0000004au, 0x0000002eu, 0x0004003du, 0x00000007u,
    0x0000004bu, 0x00000025u, 0x00050088u, 0x00000007u, 0x0000004cu, 0x0000004au, 0x0000004bu, 0x0006000cu,
    0x00000006u, 0x0000004du, 0x00000001u, 0x00000042u, 0x0000004cu, 0x00050083u, 0x00000006u, 0x0000004fu,
    0x0000004du, 0x0000004eu, 0x00050041u, 0x0000001au, 0x00000050u, 0x00000025u, 0x00000019u, 0x0004003du,
    0x00000006u, 0x00000051u, 0x00000050u, 0x00050041u, 0x0000001au, 0x00000052u, 0x00000025u, 0x0000001du,
    0x0004003du, 0x00000006u, 0x00000053u, 0x00000052u, 0x0007000cu, 0x00000006u, 0x00000054u, 0x00000001u,
    0x00000025u, 0x00000051u, 0x00000053u, 0x00050085u, 0x00000006u, 0x00000055u, 0x0000004fu, 0x00000054u,
    0x0003003eu, 0x00000049u, 0x00000055u, 0x0004003du, 0x00000006u, 0x00000057u, 0x0000003fu, 0x0004007fu,
    0x00000006u, 0x00000058u, 0x00000057u, 0x0004003du, 0x00000006u, 0x00000059u, 0x0000003fu, 0x0004003du,
    0x00000006u, 0x0000005au, 0x00000049u, 0x0008000cu, 0x00000006u, 0x0000005bu, 0x00000001u, 0x00000031u,
    0x00000058u, 0x00000059u, 0x0000005au, 0x00050083u, 0x00000006u, 0x0000005cu, 0x0000004eu, 0x0000005bu,
    0x0003003eu, 0x00000056u, 0x0000005cu, 0x000200f9u, 0x00000048u, 0x000200f8u, 0x0000005du, 0x0004003du,
    0x00000006u, 0x0000005eu, 0x00000035u, 0x000500b8u, 0x00000045u, 0x00000060u, 0x0000005eu, 0x0000005fu,
    0x000300f7u, 0x00000062u, 0x00000000u, 0x000400fau, 0x00000060u, 0x00000061u, 0x00000078u, 0x000200f8u,
    0x00000061u, 0x0004003du, 0x00000007u, 0x00000063u, 0x0000002eu, 0x0004003du, 0x00000007u, 0x00000064u,
    0x00000025u, 0x00050088u, 0x00000007u, 0x00000065u, 0x00000063u, 0x00000064u, 0x0006000cu, 0x00000006u,
    0x00000066u, 0x00000001u, 0x00000042u, 0x00000065u, 0x00050083u, 0x00000006u, 0x00000067u, 0x00000066u,
    0x0000004eu, 0x00050041u, 0x0000001au, 0x00000068u, 0x00000025u, 0x00000019u, 0x0004003du, 0x00000006u,
    0x00000069u, 0x00000068u, 0x00050041u, 0x0000001au, 0x0000006au, 0x00000025u, 0x0000001du, 0x0004003du,
    0x00000006u, 0x0000006bu, 0x0000006au, 0x0007000cu, 0x00000006u, 0x0000006cu, 0x00000001u, 0x00000025u,
    0x00000069u, 0x0000006bu, 0x00050085u, 0x00000006u, 0x0000006du, 0x00000067u, 0x0000006cu, 0x0003003eu,
    0x00000049u, 0x0000006du, 0x0004003du, 0x00000006u, 0x0000006eu, 0x0000003fu, 0x0004007fu, 0x00000006u,
    0x0000006fu, 0x0000006eu, 0x0004003du, 0x00000006u, 0x00000070u, 0x0000003fu, 0x0004003du, 0x00000006u,
    0x00000071u, 0x00000049u, 0x0006000cu, 0x00000006u, 0x00000072u, 0x00000001u, 0x00000004u, 0x00000071u,
    0x0004003du, 0x00000006u, 0x00000073u, 0x0000003cu, 0x00050085u, 0x00000006u, 0x00000074u, 0x00000073u,
    0x00000029u, 0x00050083u, 0x00000006u, 0x00000075u, 0x00000072u, 0x00000074u, 0x0008000cu, 0x00000006u,
    0x00000076u, 0x00000001u, 0x00000031u, 0x0000006fu, 0x00000070u, 0x00000075u, 0x00050083u, 0x00000006u,
    0x00000077u, 0x0000004eu, 0x00000076u, 0x0003003eu, 0x00000056u, 0x00000077u, 0x000200f9u, 0x00000062u,
    0x000200f8u, 0x00000078u, 0x0004003du, 0x00000006u, 0x00000079u, 0x00000035u, 0x000500b8u, 0x00000045u,
    0x0000007bu, 0x00000079u, 0x0000007au, 0x000300f7u, 0x0000007du, 0x00000000u, 0x000400fau, 0x0000007bu,
    0x0000007cu, 0x0000008du, 0x000200f8u, 0x0000007cu, 0x0004003du, 0x00000007u, 0x0000007fu, 0x0000002eu,
    0x0003003eu, 0x0000007eu, 0x0000007fu, 0x0004003du, 0x00000007u, 0x00000081u, 0x00000025u, 0x0003003eu,
    0x00000080u, 0x00000081u, 0x00060039u, 0x00000006u, 0x00000082u, 0x0000000cu, 0x0000007eu, 0x00000080u,
    0x0003003eu, 0x00000049u, 0x00000082u, 0x0004003du, 0x00000006u, 0x00000083u, 0x0000003fu, 0x0004007fu,
    0x00000006u, 0x00000084u, 0x00000083u, 0x0004003du, 0x00000006u, 0x00000085u, 0x0000003fu, 0x0004003du,
    0x00000006u, 0x00000086u, 0x00000049u, 0x0006000cu, 0x00000006u, 0x00000087u, 0x00000001u, 0x00000004u,
    0x00000086u, 0x0004003du, 0x00000006u, 0x00000088u, 0x0000003cu, 0x00050085u, 0x00000006u, 0x00000089u,
    0x00000088u, 0x00000029u, 0x00050083u, 0x00000006u, 0x0000008au, 0x00000087u, 0x00000089u, 0x0008000cu,
    0x00000006u, 0x0000008bu, 0x00000001u, 0x00000031u, 0x00000084u, 0x00000085u, 0x0000008au, 0x00050083u,
    0x00000006u, 0x0000008cu, 0x0000004eu, 0x0000008bu, 0x0003003eu, 0x00000056u, 0x0000008cu, 0x000200f9u,
    0x0000007du, 0x000200f8u, 0x0000008du, 0x0004003du, 0x00000007u, 0x0000008fu, 0x0000002eu, 0x0003003eu,
    0x0000008eu, 0x0000008fu, 0x0004003du, 0x00000007u, 0x00000091u, 0x00000025u, 0x0003003eu, 0x00000090u,
    0x00000091u, 0x00060039u, 0x00000006u, 0x00000092u, 0x0000000cu, 0x0000008eu, 0x00000090u, 0x0003003eu,
    0x00000049u, 0x00000092u, 0x0004003du, 0x00000006u, 0x00000093u, 0x0000003fu, 0x0004007fu, 0x00000006u,
    0x00000094u, 0x00000093u, 0x0004003du, 0x00000006u, 0x00000095u, 0x0000003fu, 0x0004003du, 0x00000006u,
    0x00000096u, 0x00000049u, 0x0008000cu, 0x00000006u, 0x00000097u, 0x00000001u, 0x00000031u, 0x00000094u,
    0x00000095u, 0x00000096u, 0x00050083u, 0x00000006u, 0x00000098u, 0x0000004eu, 0x00000097u, 0x0003003eu,
    0x00000056u, 0x00000098u, 0x000200f9u, 0x0000007du, 0x000200f8u, 0x0000007du, 0x000200f9u, 0x00000062u,
    0x000200f8u, 0x00000062u, 0x000200f9u, 0x00000048u, 0x000200f8u, 0x00000048u, 0x00050041u, 0x00000039u,
    0x0000009cu, 0x0000009au, 0x0000009bu, 0x0004003du, 0x00000006u, 0x0000009du, 0x0000009cu, 0x0004003du,
    0x00000006u, 0x0000009eu, 0x00000056u, 0x00050085u, 0x00000006u, 0x0000009fu, 0x0000009du, 0x0000009eu,
    0x00050041u, 0x000000a5u, 0x000000a6u, 0x000000a2u, 0x000000a4u, 0x0004003du, 0x00000006u, 0x000000a7u,
    0x000000a6u, 0x00050085u, 0x00000006u, 0x000000a8u, 0x0000009fu, 0x000000a7u, 0x0003003eu, 0x00000099u,
    0x000000a8u, 0x0004003du, 0x00000036u, 0x000000acu, 0x0000009au, 0x0008004fu, 0x000000abu, 0x000000adu,
    0x000000acu, 0x000000acu, 0x00000000u, 0x00000001u, 0x00000002u, 0x0004003du, 0x00000006u, 0x000000aeu,
    0x00000099u, 0x0005008eu, 0x000000abu, 0x000000afu, 0x000000adu, 0x000000aeu, 0x0004003du, 0x00000006u,
    0x000000b0u, 0x00000099u, 0x00050051u, 0x00000006u, 0x000000b1u, 0x000000afu, 0x00000000u, 0x00050051u,
    0x00000006u, 0x000000b2u, 0x000000afu, 0x00000001u, 0x00050051u, 0x00000006u, 0x000000b3u, 0x000000afu,
    0x00000002u, 0x00070050u, 0x00000036u, 0x000000b4u, 0x000000b1u, 0x000000b2u, 0x000000b3u, 0x000000b0u,
    0x0003003eu, 0x000000aau, 0x000000b4u, 0x000100fdu, 0x00010038u, 0x00050036u, 0x00000006u, 0x0000000cu,
    0x00000000u, 0x00000009u, 0x00030037u, 0x00000008u, 0x0000000au, 0x00030037u, 0x00000008u, 0x0000000bu,
    0x000200f8u, 0x0000000du, 0x0004003bu, 0x00000008u, 0x0000000eu, 0x00000007u, 0x0004003du, 0x00000007u,
    0x0000000fu, 0x0000000au, 0x0006000cu, 0x00000007u, 0x00000010u, 0x00000001u, 0x00000004u, 0x0000000fu,
    0x0004003du, 0x00000007u, 0x00000011u, 0x0000000bu, 0x00050083u, 0x00000007u, 0x00000012u, 0x00000010u,
    0x00000011u, 0x0003003eu, 0x0000000eu, 0x00000012u, 0x0004003du, 0x00000007u, 0x00000013u, 0x0000000eu,
    0x00050050u, 0x00000007u, 0x00000015u, 0x00000014u, 0x00000014u, 0x0007000cu, 0x00000007u, 0x00000016u,
    0x00000001u, 0x00000028u, 0x00000013u, 0x00000015u, 0x0006000cu, 0x00000006u, 0x00000017u, 0x00000001u,
    0x00000042u, 0x00000016u, 0x00050041u, 0x0000001au, 0x0000001bu, 0x0000000eu, 0x00000019u, 0x0004003du,
    0x00000006u, 0x0000001cu, 0x0000001bu, 0x00050041u, 0x0000001au, 0x0000001eu, 0x0000000eu, 0x0000001du,
    0x0004003du, 0x00000006u, 0x0000001fu, 0x0000001eu, 0x0007000cu, 0x00000006u, 0x00000020u, 0x00000001u,
    0x00000028u, 0x0000001cu, 0x0000001fu, 0x0007000cu, 0x00000006u, 0x00000021u, 0x00000001u, 0x00000025u,
    0x00000020u, 0x00000014u, 0x00050081u, 0x00000006u, 0x00000022u, 0x00000017u, 0x00000021u, 0x000200feu,
    0x00000022u, 0x00010038u,
};
static const uint32_t bg_vert[] = {
    0x07230203u, 0x00010000u, 0x0008000bu, 0x0000002eu, 0x00000000u, 0x00020011u, 0x00000001u, 0x0006000bu,
    0x00000001u, 0x4c534c47u, 0x6474732eu, 0x3035342eu, 0x00000000u, 0x0003000eu, 0x00000000u, 0x00000001u,
    0x0008000fu, 0x00000000u, 0x00000004u, 0x6e69616du, 0x00000000u, 0x0000000cu, 0x00000018u, 0x00000020u,
    0x00030003u, 0x00000002u, 0x000001c2u, 0x00040005u, 0x00000004u, 0x6e69616du, 0x00000000u, 0x00030005u,
    0x00000009u, 0x00000070u, 0x00060005u, 0x0000000cu, 0x565f6c67u, 0x65747265u, 0x646e4978u, 0x00007865u,
    0x00030005u, 0x00000018u, 0x00565576u, 0x00060005u, 0x0000001eu, 0x505f6c67u, 0x65567265u, 0x78657472u,
    0x00000000u, 0x00060006u, 0x0000001eu, 0x00000000u, 0x505f6c67u, 0x7469736fu, 0x006e6f69u, 0x00070006u,
    0x0000001eu, 0x00000001u, 0x505f6c67u, 0x746e696fu, 0x657a6953u, 0x00000000u, 0x00070006u, 0x0000001eu,
    0x00000002u, 0x435f6c67u, 0x4470696cu, 0x61747369u, 0x0065636eu, 0x00070006u, 0x0000001eu, 0x00000003u,
    0x435f6c67u, 0x446c6c75u, 0x61747369u, 0x0065636eu, 0x00030005u, 0x00000020u, 0x00000000u, 0x00040047u,
    0x0000000cu, 0x0000000bu, 0x0000002au, 0x00040047u, 0x00000018u, 0x0000001eu, 0x00000000u, 0x00030047u,
    0x0000001eu, 0x00000002u, 0x00050048u, 0x0000001eu, 0x00000000u, 0x0000000bu, 0x00000000u, 0x00050048u,
    0x0000001eu, 0x00000001u, 0x0000000bu, 0x00000001u, 0x00050048u, 0x0000001eu, 0x00000002u, 0x0000000bu,
    0x00000003u, 0x00050048u, 0x0000001eu, 0x00000003u, 0x0000000bu, 0x00000004u, 0x00020013u, 0x00000002u,
    0x00030021u, 0x00000003u, 0x00000002u, 0x00030016u, 0x00000006u, 0x00000020u, 0x00040017u, 0x00000007u,
    0x00000006u, 0x00000002u, 0x00040020u, 0x00000008u, 0x00000007u, 0x00000007u, 0x00040015u, 0x0000000au,
    0x00000020u, 0x00000001u, 0x00040020u, 0x0000000bu, 0x00000001u, 0x0000000au, 0x0004003bu, 0x0000000bu,
    0x0000000cu, 0x00000001u, 0x0004002bu, 0x0000000au, 0x0000000eu, 0x00000001u, 0x0004002bu, 0x0000000au,
    0x00000010u, 0x00000002u, 0x00040020u, 0x00000017u, 0x00000003u, 0x00000007u, 0x0004003bu, 0x00000017u,
    0x00000018u, 0x00000003u, 0x00040017u, 0x0000001au, 0x00000006u, 0x00000004u, 0x00040015u, 0x0000001bu,
    0x00000020u, 0x00000000u, 0x0004002bu, 0x0000001bu, 0x0000001cu, 0x00000001u, 0x0004001cu, 0x0000001du,
    0x00000006u, 0x0000001cu, 0x0006001eu, 0x0000001eu, 0x0000001au, 0x00000006u, 0x0000001du, 0x0000001du,
    0x00040020u, 0x0000001fu, 0x00000003u, 0x0000001eu, 0x0004003bu, 0x0000001fu, 0x00000020u, 0x00000003u,
    0x0004002bu, 0x0000000au, 0x00000021u, 0x00000000u, 0x0004002bu, 0x00000006u, 0x00000023u, 0x40000000u,
    0x0004002bu, 0x00000006u, 0x00000025u, 0x3f800000u, 0x0004002bu, 0x00000006u, 0x00000028u, 0x00000000u,
    0x00040020u, 0x0000002cu, 0x00000003u, 0x0000001au, 0x00050036u, 0x00000002u, 0x00000004u, 0x00000000u,
    0x00000003u, 0x000200f8u, 0x00000005u, 0x0004003bu, 0x00000008u, 0x00000009u, 0x00000007u, 0x0004003du,
    0x0000000au, 0x0000000du, 0x0000000cu, 0x000500c4u, 0x0000000au, 0x0000000fu, 0x0000000du, 0x0000000eu,
    0x000500c7u, 0x0000000au, 0x00000011u, 0x0000000fu, 0x00000010u, 0x0004006fu, 0x00000006u, 0x00000012u,
    0x00000011u, 0x0004003du, 0x0000000au, 0x00000013u, 0x0000000cu, 0x000500c7u, 0x0000000au, 0x00000014u,
    0x00000013u, 0x00000010u, 0x0004006fu, 0x00000006u, 0x00000015u, 0x00000014u, 0x00050050u, 0x00000007u,
    0x00000016u, 0x00000012u, 0x00000015u, 0x0003003eu, 0x00000009u, 0x00000016u, 0x0004003du, 0x00000007u,
    0x00000019u, 0x00000009u, 0x0003003eu, 0x00000018u, 0x00000019u, 0x0004003du, 0x00000007u, 0x00000022u,
    0x00000009u, 0x0005008eu, 0x00000007u, 0x00000024u, 0x00000022u, 0x00000023u, 0x00050050u, 0x00000007u,
    0x00000026u, 0x00000025u, 0x00000025u, 0x00050083u, 0x00000007u, 0x00000027u, 0x00000024u, 0x00000026u,
    0x00050051u, 0x00000006u, 0x00000029u, 0x00000027u, 0x00000000u, 0x00050051u, 0x00000006u, 0x0000002au,
    0x00000027u, 0x00000001u, 0x00070050u, 0x0000001au, 0x0000002bu, 0x00000029u, 0x0000002au, 0x00000028u,
    0x00000025u, 0x00050041u, 0x0000002cu, 0x0000002du, 0x00000020u, 0x00000021u, 0x0003003eu, 0x0000002du,
    0x0000002bu, 0x000100fdu, 0x00010038u,
};
static const uint32_t bg_frag[] = {
    0x07230203u, 0x00010000u, 0x0008000bu, 0x0000007au, 0x00000000u, 0x00020011u, 0x00000001u, 0x0006000bu,
    0x00000001u, 0x4c534c47u, 0x6474732eu, 0x3035342eu, 0x00000000u, 0x0003000eu, 0x00000000u, 0x00000001u,
    0x0007000fu, 0x00000004u, 0x00000004u, 0x6e69616du, 0x00000000u, 0x0000000bu, 0x0000003du, 0x00030010u,
    0x00000004u, 0x00000007u, 0x00030003u, 0x00000002u, 0x000001c2u, 0x00040005u, 0x00000004u, 0x6e69616du,
    0x00000000u, 0x00030005u, 0x00000009u, 0x00007675u, 0x00030005u, 0x0000000bu, 0x00565576u, 0x00030005u,
    0x0000000du, 0x00004350u, 0x00060006u, 0x0000000du, 0x00000000u, 0x735f7675u, 0x656c6163u, 0x00000000u,
    0x00060006u, 0x0000000du, 0x00000001u, 0x6f5f7675u, 0x65736666u, 0x00000074u, 0x00050006u, 0x0000000du,
    0x00000002u, 0x6361706fu, 0x00797469u, 0x00040006u, 0x0000000du, 0x00000003u, 0x006d6964u, 0x00060006u,
    0x0000000du, 0x00000004u, 0x6e676976u, 0x65747465u, 0x00000000u, 0x00050006u, 0x0000000du, 0x00000005u,
    0x646e6977u, 0x0000776fu, 0x00030005u, 0x0000000fu, 0x00006370u, 0x00050005u, 0x0000003du, 0x4374756fu,
    0x726f6c6fu, 0x00000000u, 0x00030005u, 0x00000041u, 0x00000063u, 0x00030005u, 0x00000045u, 0x00786574u,
    0x00030005u, 0x00000049u, 0x00000076u, 0x00040005u, 0x00000053u, 0x64616873u, 0x00000065u, 0x00030005u,
    0x00000062u, 0x00000061u, 0x00040047u, 0x0000000bu, 0x0000001eu, 0x00000000u, 0x00030047u, 0x0000000du,
    0x00000002u, 0x00050048u, 0x0000000du, 0x00000000u, 0x00000023u, 0x00000000u, 0x00050048u, 0x0000000du,
    0x00000001u, 0x00000023u, 0x00000008u, 0x00050048u, 0x0000000du, 0x00000002u, 0x00000023u, 0x00000010u,
    0x00050048u, 0x0000000du, 0x00000003u, 0x00000023u, 0x00000014u, 0x00050048u, 0x0000000du, 0x00000004u,
    0x00000023u, 0x00000018u, 0x00050048u, 0x0000000du, 0x00000005u, 0x00000023u, 0x0000001cu, 0x00040047u,
    0x0000003du, 0x0000001eu, 0x00000000u, 0x00040047u, 0x00000045u, 0x00000021u, 0x00000000u, 0x00040047u,
    0x00000045u, 0x00000022u, 0x00000000u, 0x00020013u, 0x00000002u, 0x00030021u, 0x00000003u, 0x00000002u,
    0x00030016u, 0x00000006u, 0x00000020u, 0x00040017u, 0x00000007u, 0x00000006u, 0x00000002u, 0x00040020u,
    0x00000008u, 0x00000007u, 0x00000007u, 0x00040020u, 0x0000000au, 0x00000001u, 0x00000007u, 0x0004003bu,
    0x0000000au, 0x0000000bu, 0x00000001u, 0x0008001eu, 0x0000000du, 0x00000007u, 0x00000007u, 0x00000006u,
    0x00000006u, 0x00000006u, 0x00000006u, 0x00040020u, 0x0000000eu, 0x00000009u, 0x0000000du, 0x0004003bu,
    0x0000000eu, 0x0000000fu, 0x00000009u, 0x00040015u, 0x00000010u, 0x00000020u, 0x00000001u, 0x0004002bu,
    0x00000010u, 0x00000011u, 0x00000000u, 0x00040020u, 0x00000012u, 0x00000009u, 0x00000007u, 0x0004002bu,
    0x00000010u, 0x00000016u, 0x00000001u, 0x00020014u, 0x0000001au, 0x00040015u, 0x0000001bu, 0x00000020u,
    0x00000000u, 0x0004002bu, 0x0000001bu, 0x0000001cu, 0x00000000u, 0x00040020u, 0x0000001du, 0x00000007u,
    0x00000006u, 0x0004002bu, 0x00000006u, 0x00000020u, 0x00000000u, 0x0004002bu, 0x00000006u, 0x00000027u,
    0x3f800000u, 0x0004002bu, 0x0000001bu, 0x0000002du, 0x00000001u, 0x00040017u, 0x0000003bu, 0x00000006u,
    0x00000004u, 0x00040020u, 0x0000003cu, 0x00000003u, 0x0000003bu, 0x0004003bu, 0x0000003cu, 0x0000003du,
    0x00000003u, 0x0007002cu, 0x0000003bu, 0x0000003eu, 0x00000020u, 0x00000020u, 0x00000020u, 0x00000020u,
    0x00040020u, 0x00000040u, 0x00000007u, 0x0000003bu, 0x00090019u, 0x00000042u, 0x00000006u, 0x00000001u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000001u, 0x00000000u, 0x0003001bu, 0x00000043u, 0x00000042u,
    0x00040020u, 0x00000044u, 0x00000000u, 0x00000043u, 0x0004003bu, 0x00000044u, 0x00000045u, 0x00000000u,
    0x0004002bu, 0x00000006u, 0x0000004bu, 0x3f000000u, 0x0004002bu, 0x00000006u, 0x0000004eu, 0x40000000u,
    0x0004002bu, 0x00000006u, 0x00000051u, 0x3f3504f3u, 0x0004002bu, 0x00000010u, 0x00000054u, 0x00000003u,
    0x00040020u, 0x00000055u, 0x00000009u, 0x00000006u, 0x0004002bu, 0x00000010u, 0x00000059u, 0x00000004u,
    0x0004002bu, 0x00000006u, 0x0000005cu, 0x3ee66666u, 0x0004002bu, 0x0000001bu, 0x00000063u, 0x00000003u,
    0x0004002bu, 0x00000010u, 0x00000066u, 0x00000002u, 0x0004002bu, 0x00000010u, 0x0000006au, 0x00000005u,
    0x00040017u, 0x0000006eu, 0x00000006u, 0x00000003u, 0x00050036u, 0x00000002u, 0x00000004u, 0x00000000u,
    0x00000003u, 0x000200f8u, 0x00000005u, 0x0004003bu, 0x00000008u, 0x00000009u, 0x00000007u, 0x0004003bu,
    0x00000040u, 0x00000041u, 0x00000007u, 0x0004003bu, 0x0000001du, 0x00000049u, 0x00000007u, 0x0004003bu,
    0x0000001du, 0x00000053u, 0x00000007u, 0x0004003bu, 0x0000001du, 0x00000062u, 0x00000007u, 0x0004003du,
    0x00000007u, 0x0000000cu, 0x0000000bu, 0x00050041u, 0x00000012u, 0x00000013u, 0x0000000fu, 0x00000011u,
    0x0004003du, 0x00000007u, 0x00000014u, 0x00000013u, 0x00050085u, 0x00000007u, 0x00000015u, 0x0000000cu,
    0x00000014u, 0x00050041u, 0x00000012u, 0x00000017u, 0x0000000fu, 0x00000016u, 0x0004003du, 0x00000007u,
    0x00000018u, 0x00000017u, 0x00050081u, 0x00000007u, 0x00000019u, 0x00000015u, 0x00000018u, 0x0003003eu,
    0x00000009u, 0x00000019u, 0x00050041u, 0x0000001du, 0x0000001eu, 0x00000009u, 0x0000001cu, 0x0004003du,
    0x00000006u, 0x0000001fu, 0x0000001eu, 0x000500b8u, 0x0000001au, 0x00000021u, 0x0000001fu, 0x00000020u,
    0x000400a8u, 0x0000001au, 0x00000022u, 0x00000021u, 0x000300f7u, 0x00000024u, 0x00000000u, 0x000400fau,
    0x00000022u, 0x00000023u, 0x00000024u, 0x000200f8u, 0x00000023u, 0x00050041u, 0x0000001du, 0x00000025u,
    0x00000009u, 0x0000001cu, 0x0004003du, 0x00000006u, 0x00000026u, 0x00000025u, 0x000500bau, 0x0000001au,
    0x00000028u, 0x00000026u, 0x00000027u, 0x000200f9u, 0x00000024u, 0x000200f8u, 0x00000024u, 0x000700f5u,
    0x0000001au, 0x00000029u, 0x00000021u, 0x00000005u, 0x00000028u, 0x00000023u, 0x000400a8u, 0x0000001au,
    0x0000002au, 0x00000029u, 0x000300f7u, 0x0000002cu, 0x00000000u, 0x000400fau, 0x0000002au, 0x0000002bu,
    0x0000002cu, 0x000200f8u, 0x0000002bu, 0x00050041u, 0x0000001du, 0x0000002eu, 0x00000009u, 0x0000002du,
    0x0004003du, 0x00000006u, 0x0000002fu, 0x0000002eu, 0x000500b8u, 0x0000001au, 0x00000030u, 0x0000002fu,
    0x00000020u, 0x000200f9u, 0x0000002cu, 0x000200f8u, 0x0000002cu, 0x000700f5u, 0x0000001au, 0x00000031u,
    0x00000029u, 0x00000024u, 0x00000030u, 0x0000002bu, 0x000400a8u, 0x0000001au, 0x00000032u, 0x00000031u,
    0x000300f7u, 0x00000034u, 0x00000000u, 0x000400fau, 0x00000032u, 0x00000033u, 0x00000034u, 0x000200f8u,
    0x00000033u, 0x00050041u, 0x0000001du, 0x00000035u, 0x00000009u, 0x0000002du, 0x0004003du, 0x00000006u,
    0x00000036u, 0x00000035u, 0x000500bau, 0x0000001au, 0x00000037u, 0x00000036u, 0x00000027u, 0x000200f9u,
    0x00000034u, 0x000200f8u, 0x00000034u, 0x000700f5u, 0x0000001au, 0x00000038u, 0x00000031u, 0x0000002cu,
    0x00000037u, 0x00000033u, 0x000300f7u, 0x0000003au, 0x00000000u, 0x000400fau, 0x00000038u, 0x00000039u,
    0x0000003au, 0x000200f8u, 0x00000039u, 0x0003003eu, 0x0000003du, 0x0000003eu, 0x000100fdu, 0x000200f8u,
    0x0000003au, 0x0004003du, 0x00000043u, 0x00000046u, 0x00000045u, 0x0004003du, 0x00000007u, 0x00000047u,
    0x00000009u, 0x00050057u, 0x0000003bu, 0x00000048u, 0x00000046u, 0x00000047u, 0x0003003eu, 0x00000041u,
    0x00000048u, 0x0004003du, 0x00000007u, 0x0000004au, 0x0000000bu, 0x00050050u, 0x00000007u, 0x0000004cu,
    0x0000004bu, 0x0000004bu, 0x00050083u, 0x00000007u, 0x0000004du, 0x0000004au, 0x0000004cu, 0x0005008eu,
    0x00000007u, 0x0000004fu, 0x0000004du, 0x0000004eu, 0x0006000cu, 0x00000006u, 0x00000050u, 0x00000001u,
    0x00000042u, 0x0000004fu, 0x00050085u, 0x00000006u, 0x00000052u, 0x00000050u, 0x00000051u, 0x0003003eu,
    0x00000049u, 0x00000052u, 0x00050041u, 0x00000055u, 0x00000056u, 0x0000000fu, 0x00000054u, 0x0004003du,
    0x00000006u, 0x00000057u, 0x00000056u, 0x00050083u, 0x00000006u, 0x00000058u, 0x00000027u, 0x00000057u,
    0x00050041u, 0x00000055u, 0x0000005au, 0x0000000fu, 0x00000059u, 0x0004003du, 0x00000006u, 0x0000005bu,
    0x0000005au, 0x0004003du, 0x00000006u, 0x0000005du, 0x00000049u, 0x0008000cu, 0x00000006u, 0x0000005eu,
    0x00000001u, 0x00000031u, 0x0000005cu, 0x00000027u, 0x0000005du, 0x00050085u, 0x00000006u, 0x0000005fu,
    0x0000005bu, 0x0000005eu, 0x00050083u, 0x00000006u, 0x00000060u, 0x00000027u, 0x0000005fu, 0x00050085u,
    0x00000006u, 0x00000061u, 0x00000058u, 0x00000060u, 0x0003003eu, 0x00000053u, 0x00000061u, 0x00050041u,
    0x0000001du, 0x00000064u, 0x00000041u, 0x00000063u, 0x0004003du, 0x00000006u, 0x00000065u, 0x00000064u,
    0x00050041u, 0x00000055u, 0x00000067u, 0x0000000fu, 0x00000066u, 0x0004003du, 0x00000006u, 0x00000068u,
    0x00000067u, 0x00050085u, 0x00000006u, 0x00000069u, 0x00000065u, 0x00000068u, 0x00050041u, 0x00000055u,
    0x0000006bu, 0x0000000fu, 0x0000006au, 0x0004003du, 0x00000006u, 0x0000006cu, 0x0000006bu, 0x00050085u,
    0x00000006u, 0x0000006du, 0x00000069u, 0x0000006cu, 0x0003003eu, 0x00000062u, 0x0000006du, 0x0004003du,
    0x0000003bu, 0x0000006fu, 0x00000041u, 0x0008004fu, 0x0000006eu, 0x00000070u, 0x0000006fu, 0x0000006fu,
    0x00000000u, 0x00000001u, 0x00000002u, 0x0004003du, 0x00000006u, 0x00000071u, 0x00000053u, 0x0005008eu,
    0x0000006eu, 0x00000072u, 0x00000070u, 0x00000071u, 0x0004003du, 0x00000006u, 0x00000073u, 0x00000062u,
    0x0005008eu, 0x0000006eu, 0x00000074u, 0x00000072u, 0x00000073u, 0x0004003du, 0x00000006u, 0x00000075u,
    0x00000062u, 0x00050051u, 0x00000006u, 0x00000076u, 0x00000074u, 0x00000000u, 0x00050051u, 0x00000006u,
    0x00000077u, 0x00000074u, 0x00000001u, 0x00050051u, 0x00000006u, 0x00000078u, 0x00000074u, 0x00000002u,
    0x00070050u, 0x0000003bu, 0x00000079u, 0x00000076u, 0x00000077u, 0x00000078u, 0x00000075u, 0x0003003eu,
    0x0000003du, 0x00000079u, 0x000100fdu, 0x00010038u,
};
#endif
/* --- Vulkan renderer (formerly src/render_vk.c) --- */



#include <GLFW/glfw3.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__linux__)
#include <dirent.h>
#include <unistd.h>
#endif

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_ONLY_BMP
#define STBI_ONLY_TGA
#define STBI_NO_HDR
#define STBI_NO_LINEAR
#include "stb/stb_image.h"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb/stb_image_write.h"

#define VK_TRY(call) do { VkResult _r = (call); if (_r != VK_SUCCESS) { \
    fprintf(stderr, "Vulkan error %d at %s:%d (%s)\n", _r, __FILE__, __LINE__, #call); \
    return false; } } while (0)

#define STAGING_SIZE (1u << 20)
#define SOLID_VERT_SIZE (QUILL_MAX_SOLIDS * 6u * 24u)
#define GLYPH_VERT_SIZE (QUILL_MAX_GLYPHS * 6u * 32u)
#define VFX_VERT_SIZE   ((VkDeviceSize)QUILL_MAX_VFX * 6u * sizeof(VfxVert))

/* uv/size/radius feed the rounded-rect SDF in solid.frag. Quads with
 * radius = 0 take the pixel-exact path, so text highlights and the cursor
 * keep the sharp edges they had before rounding existed. */
typedef struct SolidVert {
    float pos[2]; float color[4]; float uv[2]; float size[2]; float radius; float pad;
} SolidVert;
typedef struct GlyphVert { float pos[2]; float uv[2]; float color[4]; } GlyphVert;
typedef struct VfxVert { float pos[2]; float color[4]; float params[4]; float size[2]; float uv[2]; } VfxVert;

typedef struct FrameRes
{
    VkCommandBuffer cmd;
    VkFence         fence;
    VkSemaphore     acquire;
    VkBuffer        solid_buf, glyph_buf, vfx_buf;
    VkDeviceMemory  solid_mem, glyph_mem, vfx_mem;
    void*           solid_map;
    void*           glyph_map;
    void*           vfx_map;
} FrameRes;

struct VkRenderer
{
    VkInstance       instance;
    VkDebugUtilsMessengerEXT debug;
    VkPhysicalDevice phys;
    VkDevice         dev;
    VkQueue          queue;
    uint32_t         queue_family;
    VkSurfaceKHR     surface;
    VkSwapchainKHR   swapchain;
    VkFormat         format;
    VkExtent2D       extent;
    uint32_t         nimages;
    VkImage          images[8];
    VkImageView      views[8];
    VkFramebuffer    fbs[8];
    VkSemaphore      finished[8];
    bool             headless;
    VkImage          target;
    VkDeviceMemory   target_mem;
    VkImageView      target_view;
    VkFramebuffer    target_fb;
    VkBuffer         readback;
    VkDeviceMemory   readback_mem;
    void*            readback_map;

    VkCommandPool    pool;
    VkRenderPass     pass;
    VkDescriptorSetLayout desc_layout;
    VkDescriptorPool desc_pool;
    VkDescriptorSet  desc;
    VkPipelineLayout solid_layout, glyph_layout, vfx_layout;
    VkPipeline       solid_pipe, glyph_pipe, vfx_pipe;

    VkImage          atlas;
    VkDeviceMemory   atlas_mem;
    VkImageView      atlas_view;
    VkSampler        sampler;
    VkImageLayout    atlas_layout;
    uint32_t         atlas_size;

    /* Optional background image. All handles are VK_NULL_HANDLE / 0 when
     * disabled, so the frame path skips it without touching any texture. */
    VkImage          bg_image;
    VkDeviceMemory   bg_mem;
    VkImageView      bg_view;
    VkSampler        bg_sampler;
    VkDescriptorPool bg_pool;
    VkDescriptorSet  bg_desc;
    VkPipelineLayout bg_layout;
    VkPipeline       bg_pipe;
    uint32_t         bg_w, bg_h;
    BackgroundFit    bg_fit;
    float            bg_dim, bg_vignette;
    /* Whole-window opacity; 1 is opaque. Every shader premultiplies its
     * output by this, and the swapchain uses PRE_MULTIPLIED when available,
     * so the compositor can blend the window with the desktop. */
    float            window_opacity;

    FrameRes         frames[QUILL_FRAMES];
    uint32_t         frame_index;
    bool             first_frame_trimmed;
    char             device_name[256];
};

static VKAPI_ATTR VkBool32 VKAPI_CALL debug_cb(
    VkDebugUtilsMessageSeverityFlagBitsEXT severity,
    VkDebugUtilsMessageTypeFlagsEXT type,
    const VkDebugUtilsMessengerCallbackDataEXT* data,
    void* user)
{
    (void)type; (void)user;
    if (severity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT)
        fprintf(stderr, "[vulkan] %s\n", data->pMessage ? data->pMessage : "");
    return VK_FALSE;
}

static uint32_t find_mem(VkRenderer* r, uint32_t type_bits, VkMemoryPropertyFlags props)
{
    VkPhysicalDeviceMemoryProperties mp;
    uint32_t i;
    vkGetPhysicalDeviceMemoryProperties(r->phys, &mp);
    for (i = 0u; i < mp.memoryTypeCount; ++i)
        if ((type_bits & (1u << i)) &&
            (mp.memoryTypes[i].propertyFlags & props) == props)
            return i;
    return UINT32_MAX;
}

static bool make_buffer(VkRenderer* r, VkDeviceSize size, VkBufferUsageFlags usage,
                        VkMemoryPropertyFlags props, VkBuffer* buf,
                        VkDeviceMemory* mem, void** map)
{
    VkBufferCreateInfo bi;
    VkMemoryRequirements req;
    VkMemoryAllocateInfo ai;
    uint32_t mt;
    memset(&bi, 0, sizeof bi);
    bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bi.size = size;
    bi.usage = usage;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VK_TRY(vkCreateBuffer(r->dev, &bi, NULL, buf));
    vkGetBufferMemoryRequirements(r->dev, *buf, &req);
    mt = find_mem(r, req.memoryTypeBits, props);
    if (mt == UINT32_MAX) return false;
    memset(&ai, 0, sizeof ai);
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = mt;
    VK_TRY(vkAllocateMemory(r->dev, &ai, NULL, mem));
    VK_TRY(vkBindBufferMemory(r->dev, *buf, *mem, 0));
    if (map)
        VK_TRY(vkMapMemory(r->dev, *mem, 0, size, 0, map));
    return true;
}

static bool make_image(VkRenderer* r, uint32_t w, uint32_t h, VkFormat format,
                       VkImageUsageFlags usage, VkImage* img, VkDeviceMemory* mem)
{
    VkImageCreateInfo ii;
    VkMemoryRequirements req;
    VkMemoryAllocateInfo ai;
    uint32_t mt;
    memset(&ii, 0, sizeof ii);
    ii.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = format;
    ii.extent.width = w;
    ii.extent.height = h;
    ii.extent.depth = 1u;
    ii.mipLevels = 1u;
    ii.arrayLayers = 1u;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = usage;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VK_TRY(vkCreateImage(r->dev, &ii, NULL, img));
    vkGetImageMemoryRequirements(r->dev, *img, &req);
    mt = find_mem(r, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt == UINT32_MAX) return false;
    memset(&ai, 0, sizeof ai);
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = mt;
    VK_TRY(vkAllocateMemory(r->dev, &ai, NULL, mem));
    VK_TRY(vkBindImageMemory(r->dev, *img, *mem, 0));
    return true;
}

static bool make_view(VkRenderer* r, VkImage img, VkFormat format, VkImageView* view)
{
    VkImageViewCreateInfo vi;
    memset(&vi, 0, sizeof vi);
    vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vi.image = img;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = format;
    vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    vi.subresourceRange.levelCount = 1u;
    vi.subresourceRange.layerCount = 1u;
    VK_TRY(vkCreateImageView(r->dev, &vi, NULL, view));
    return true;
}

static bool make_shader(VkRenderer* r, const uint32_t* code, size_t bytes, VkShaderModule* mod)
{
    VkShaderModuleCreateInfo si;
    memset(&si, 0, sizeof si);
    si.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    si.codeSize = bytes;
    si.pCode = code;
    VK_TRY(vkCreateShaderModule(r->dev, &si, NULL, mod));
    return true;
}

static bool make_pipeline(VkRenderer* r, const uint32_t* vs, size_t vs_size,
                          const uint32_t* fs, size_t fs_size,
                          VkVertexInputBindingDescription* binding,
                          VkVertexInputAttributeDescription* attrs, uint32_t nattrs,
                          VkPipelineLayout layout, VkPipeline* pipe)
{
    VkShaderModule vsm, fsm;
    VkPipelineShaderStageCreateInfo stages[2];
    VkPipelineVertexInputStateCreateInfo vi;
    VkPipelineInputAssemblyStateCreateInfo ia;
    VkPipelineViewportStateCreateInfo vp;
    VkPipelineRasterizationStateCreateInfo rs;
    VkPipelineMultisampleStateCreateInfo ms;
    VkPipelineColorBlendAttachmentState cba;
    VkPipelineColorBlendStateCreateInfo cb;
    VkPipelineDynamicStateCreateInfo dyn;
    VkDynamicState dyn_states[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkGraphicsPipelineCreateInfo pi;
    bool ok = false;

    if (!make_shader(r, vs, vs_size, &vsm)) return false;
    if (!make_shader(r, fs, fs_size, &fsm)) { vkDestroyShaderModule(r->dev, vsm, NULL); return false; }
    memset(stages, 0, sizeof stages);
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vsm;
    stages[0].pName = "main";
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fsm;
    stages[1].pName = "main";
    memset(&vi, 0, sizeof vi);
    vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    vi.vertexBindingDescriptionCount = binding ? 1u : 0u;
    vi.pVertexBindingDescriptions = binding;
    vi.vertexAttributeDescriptionCount = nattrs;
    vi.pVertexAttributeDescriptions = attrs;
    memset(&ia, 0, sizeof ia);
    ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    memset(&vp, 0, sizeof vp);
    vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vp.viewportCount = 1u;
    vp.scissorCount = 1u;
    memset(&rs, 0, sizeof rs);
    rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rs.lineWidth = 1.0f;
    memset(&ms, 0, sizeof ms);
    ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    memset(&cba, 0, sizeof cba);
    cba.blendEnable = VK_TRUE;
    /* Premultiplied source-over. Every shader multiplies rgb and alpha by the
     * quad's own alpha (and the window opacity) before writing, which makes
     * opaque frames render exactly as before while letting a translucent
     * window composite correctly: alpha accumulates toward the cleared value
     * instead of doubling. */
    cba.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
    cba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    cba.colorBlendOp = VK_BLEND_OP_ADD;
    /* Leave the destination alpha alone. The window alpha is set once by the
     * clear (window_opacity) and must stay there; accumulating source alpha
     * would push it back toward 1 and cancel the transparency (a 0.5 window
     * measured 0.86 with the usual ONE / ONE_MINUS_SRC_ALPHA alpha factors).
     * Colour still composites normally, premultiplied. */
    cba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
    cba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    cba.alphaBlendOp = VK_BLEND_OP_ADD;
    cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                         VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    memset(&cb, 0, sizeof cb);
    cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    cb.attachmentCount = 1u;
    cb.pAttachments = &cba;
    memset(&dyn, 0, sizeof dyn);
    dyn.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dyn.dynamicStateCount = 2u;
    dyn.pDynamicStates = dyn_states;
    memset(&pi, 0, sizeof pi);
    pi.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    pi.stageCount = 2u;
    pi.pStages = stages;
    pi.pVertexInputState = &vi;
    pi.pInputAssemblyState = &ia;
    pi.pViewportState = &vp;
    pi.pRasterizationState = &rs;
    pi.pMultisampleState = &ms;
    pi.pColorBlendState = &cb;
    pi.pDynamicState = &dyn;
    pi.layout = layout;
    pi.renderPass = r->pass;
    if (vkCreateGraphicsPipelines(r->dev, VK_NULL_HANDLE, 1u, &pi, NULL, pipe) == VK_SUCCESS)
        ok = true;
    vkDestroyShaderModule(r->dev, vsm, NULL);
    vkDestroyShaderModule(r->dev, fsm, NULL);
    return ok;
}

static bool create_pass(VkRenderer* r)
{
    VkAttachmentDescription att;
    VkAttachmentReference ref;
    VkSubpassDescription sub;
    VkSubpassDependency dep;
    VkRenderPassCreateInfo rp;
    memset(&att, 0, sizeof att);
    att.format = r->format;
    att.samples = VK_SAMPLE_COUNT_1_BIT;
    att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    att.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    ref.attachment = 0u;
    ref.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    memset(&sub, 0, sizeof sub);
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = 1u;
    sub.pColorAttachments = &ref;
    memset(&dep, 0, sizeof dep);
    dep.srcSubpass = VK_SUBPASS_EXTERNAL;
    dep.dstSubpass = 0u;
    dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep.srcAccessMask = 0u;
    dep.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    memset(&rp, 0, sizeof rp);
    rp.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rp.attachmentCount = 1u;
    rp.pAttachments = &att;
    rp.subpassCount = 1u;
    rp.pSubpasses = &sub;
    rp.dependencyCount = 1u;
    rp.pDependencies = &dep;
    VK_TRY(vkCreateRenderPass(r->dev, &rp, NULL, &r->pass));
    return true;
}

static bool create_atlas(VkRenderer* r)
{
    VkDescriptorSetLayoutBinding bind;
    VkDescriptorSetLayoutCreateInfo dl;
    VkDescriptorPoolSize ps;
    VkDescriptorPoolCreateInfo dp;
    VkDescriptorSetAllocateInfo da;
    VkSamplerCreateInfo si;
    VkDescriptorImageInfo img;
    VkWriteDescriptorSet wr;

    if (!make_image(r, QUILL_ATLAS_SMALL_SIZE, QUILL_ATLAS_SMALL_SIZE, VK_FORMAT_R8_UNORM,
                    VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                    &r->atlas, &r->atlas_mem))
        return false;
    if (!make_view(r, r->atlas, VK_FORMAT_R8_UNORM, &r->atlas_view))
        return false;
    memset(&si, 0, sizeof si);
    si.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    si.magFilter = VK_FILTER_NEAREST;
    si.minFilter = VK_FILTER_NEAREST;
    si.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    si.maxLod = 1.0f;
    VK_TRY(vkCreateSampler(r->dev, &si, NULL, &r->sampler));

    memset(&bind, 0, sizeof bind);
    bind.binding = 0u;
    bind.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    bind.descriptorCount = 1u;
    bind.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    memset(&dl, 0, sizeof dl);
    dl.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dl.bindingCount = 1u;
    dl.pBindings = &bind;
    VK_TRY(vkCreateDescriptorSetLayout(r->dev, &dl, NULL, &r->desc_layout));
    ps.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    ps.descriptorCount = 1u;
    memset(&dp, 0, sizeof dp);
    dp.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dp.poolSizeCount = 1u;
    dp.pPoolSizes = &ps;
    dp.maxSets = 1u;
    VK_TRY(vkCreateDescriptorPool(r->dev, &dp, NULL, &r->desc_pool));
    memset(&da, 0, sizeof da);
    da.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    da.descriptorPool = r->desc_pool;
    da.descriptorSetCount = 1u;
    da.pSetLayouts = &r->desc_layout;
    VK_TRY(vkAllocateDescriptorSets(r->dev, &da, &r->desc));
    memset(&img, 0, sizeof img);
    img.sampler = r->sampler;
    img.imageView = r->atlas_view;
    img.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    memset(&wr, 0, sizeof wr);
    wr.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    wr.dstSet = r->desc;
    wr.dstBinding = 0u;
    wr.descriptorCount = 1u;
    wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    wr.pImageInfo = &img;
    vkUpdateDescriptorSets(r->dev, 1u, &wr, 0u, NULL);
    r->atlas_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    r->atlas_size = QUILL_ATLAS_SMALL_SIZE;
    return true;
}

static bool create_pipelines(VkRenderer* r)
{
    VkPushConstantRange solid_pc, glyph_pc, vfx_pc;
    VkPipelineLayoutCreateInfo pl;
    VkVertexInputBindingDescription sb, gb, vb;
    VkVertexInputAttributeDescription sa[5], ga[3], va[5];

    memset(&solid_pc, 0, sizeof solid_pc);
    solid_pc.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
    solid_pc.size = 16u; /* vec2 screen + float window + float pad */
    memset(&glyph_pc, 0, sizeof glyph_pc);
    glyph_pc.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    glyph_pc.size = 24u; /* vec2 screen + gamma + contrast + window + pad */
    memset(&pl, 0, sizeof pl);
    pl.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pl.pushConstantRangeCount = 1u;
    pl.pPushConstantRanges = &solid_pc;
    VK_TRY(vkCreatePipelineLayout(r->dev, &pl, NULL, &r->solid_layout));
    memset(&vfx_pc, 0, sizeof vfx_pc);
    vfx_pc.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    vfx_pc.size = 16u; /* vec2 screen + float window + float pad */
    pl.pushConstantRangeCount = 1u;
    pl.pPushConstantRanges = &vfx_pc;
    pl.setLayoutCount = 0u;
    pl.pSetLayouts = NULL;
    VK_TRY(vkCreatePipelineLayout(r->dev, &pl, NULL, &r->vfx_layout));
    pl.pushConstantRangeCount = 1u;
    pl.pPushConstantRanges = &glyph_pc;
    pl.setLayoutCount = 1u;
    pl.pSetLayouts = &r->desc_layout;
    VK_TRY(vkCreatePipelineLayout(r->dev, &pl, NULL, &r->glyph_layout));

    sb.binding = 0u; sb.stride = sizeof(SolidVert); sb.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
    sa[0].binding = 0u; sa[0].location = 0u; sa[0].format = VK_FORMAT_R32G32_SFLOAT; sa[0].offset = 0u;
    sa[1].binding = 0u; sa[1].location = 1u; sa[1].format = VK_FORMAT_R32G32B32A32_SFLOAT; sa[1].offset = 8u;
    sa[2].binding = 0u; sa[2].location = 2u; sa[2].format = VK_FORMAT_R32G32_SFLOAT; sa[2].offset = 24u;
    sa[3].binding = 0u; sa[3].location = 3u; sa[3].format = VK_FORMAT_R32G32_SFLOAT; sa[3].offset = 32u;
    sa[4].binding = 0u; sa[4].location = 4u; sa[4].format = VK_FORMAT_R32_SFLOAT; sa[4].offset = 40u;
    if (!make_pipeline(r, solid_vert, sizeof solid_vert, solid_frag, sizeof solid_frag,
                       &sb, sa, 5u, r->solid_layout, &r->solid_pipe))
        return false;
    gb.binding = 0u; gb.stride = sizeof(GlyphVert); gb.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
    ga[0].binding = 0u; ga[0].location = 0u; ga[0].format = VK_FORMAT_R32G32_SFLOAT; ga[0].offset = 0u;
    ga[1].binding = 0u; ga[1].location = 1u; ga[1].format = VK_FORMAT_R32G32_SFLOAT; ga[1].offset = 8u;
    ga[2].binding = 0u; ga[2].location = 2u; ga[2].format = VK_FORMAT_R32G32B32A32_SFLOAT; ga[2].offset = 16u;
    if (!make_pipeline(r, glyph_vert, sizeof glyph_vert, glyph_frag, sizeof glyph_frag,
                       &gb, ga, 3u, r->glyph_layout, &r->glyph_pipe))
        return false;
    vb.binding = 0u; vb.stride = sizeof(VfxVert); vb.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
    va[0].binding = 0u; va[0].location = 0u; va[0].format = VK_FORMAT_R32G32_SFLOAT; va[0].offset = 0u;
    va[1].binding = 0u; va[1].location = 1u; va[1].format = VK_FORMAT_R32G32B32A32_SFLOAT; va[1].offset = 8u;
    va[2].binding = 0u; va[2].location = 2u; va[2].format = VK_FORMAT_R32G32B32A32_SFLOAT; va[2].offset = 24u;
    va[3].binding = 0u; va[3].location = 3u; va[3].format = VK_FORMAT_R32G32_SFLOAT; va[3].offset = 40u;
    va[4].binding = 0u; va[4].location = 4u; va[4].format = VK_FORMAT_R32G32_SFLOAT; va[4].offset = 48u;
    if (!make_pipeline(r, vfx_vert, sizeof vfx_vert, vfx_frag, sizeof vfx_frag,
                       &vb, va, 5u, r->vfx_layout, &r->vfx_pipe))
        return false;
    return true;
}

/* Background image pipeline. Created lazily, only when an image is loaded,
 * so the unconfigured editor never pays for it. Re-callable: it rebuilds
 * the pipeline if the swapchain format changed. */
static bool create_bg_pipeline(VkRenderer* r)
{
    VkPushConstantRange pc;
    VkPipelineLayoutCreateInfo pl;
    if (r->bg_pipe) { vkDestroyPipeline(r->dev, r->bg_pipe, NULL); r->bg_pipe = VK_NULL_HANDLE; }
    if (r->bg_layout) { vkDestroyPipelineLayout(r->dev, r->bg_layout, NULL); r->bg_layout = VK_NULL_HANDLE; }
    memset(&pc, 0, sizeof pc);
    pc.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    pc.size = 32u; /* vec2 uv_scale + vec2 uv_offset + opacity + dim + vignette + pad */
    memset(&pl, 0, sizeof pl);
    pl.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pl.pushConstantRangeCount = 1u;
    pl.pPushConstantRanges = &pc;
    pl.setLayoutCount = 1u;
    pl.pSetLayouts = &r->desc_layout;
    VK_TRY(vkCreatePipelineLayout(r->dev, &pl, NULL, &r->bg_layout));
    if (!make_pipeline(r, bg_vert, sizeof bg_vert, bg_frag, sizeof bg_frag,
                       NULL, NULL, 0u, r->bg_layout, &r->bg_pipe))
        return false;
    return true;
}

static void destroy_bg(VkRenderer* r)
{
    if (r->bg_pipe) { vkDestroyPipeline(r->dev, r->bg_pipe, NULL); r->bg_pipe = VK_NULL_HANDLE; }
    if (r->bg_layout) { vkDestroyPipelineLayout(r->dev, r->bg_layout, NULL); r->bg_layout = VK_NULL_HANDLE; }
    if (r->bg_pool) { vkDestroyDescriptorPool(r->dev, r->bg_pool, NULL); r->bg_pool = VK_NULL_HANDLE; r->bg_desc = VK_NULL_HANDLE; }
    if (r->bg_sampler) { vkDestroySampler(r->dev, r->bg_sampler, NULL); r->bg_sampler = VK_NULL_HANDLE; }
    if (r->bg_view) { vkDestroyImageView(r->dev, r->bg_view, NULL); r->bg_view = VK_NULL_HANDLE; }
    if (r->bg_image) { vkDestroyImage(r->dev, r->bg_image, NULL); r->bg_image = VK_NULL_HANDLE; }
    if (r->bg_mem) { vkFreeMemory(r->dev, r->bg_mem, NULL); r->bg_mem = VK_NULL_HANDLE; }
    r->bg_w = 0u; r->bg_h = 0u;
}

void vk_render_set_background_style(VkRenderer* r, float dim, float vignette)
{
    if (!r) return;
    r->bg_dim = dim < 0.0f ? 0.0f : (dim > 1.0f ? 1.0f : dim);
    r->bg_vignette = vignette < 0.0f ? 0.0f : (vignette > 1.0f ? 1.0f : vignette);
}

bool vk_render_set_background(VkRenderer* r, const char* path, BackgroundFit fit)
{
    unsigned char* pixels;
    int w = 0, h = 0, n = 0;
    VkBuffer staging = VK_NULL_HANDLE;
    VkDeviceMemory staging_mem = VK_NULL_HANDLE;
    void* staging_map = NULL;
    VkCommandBuffer cmd;
    VkCommandBufferAllocateInfo ca;
    VkCommandBufferBeginInfo bi;
    VkSubmitInfo si;
    VkImageMemoryBarrier bar;
    VkBufferImageCopy copy;
    VkSamplerCreateInfo sci;
    VkDescriptorPoolSize ps;
    VkDescriptorPoolCreateInfo dp;
    VkDescriptorSetAllocateInfo da;
    VkDescriptorImageInfo img;
    VkWriteDescriptorSet wr;
    VkDeviceSize bytes;

    if (!r) return false;
    if (!path || !path[0] || strcmp(path, "none") == 0)
    {
        vkDeviceWaitIdle(r->dev);
        destroy_bg(r);
        return true;
    }

    pixels = stbi_load(path, &w, &h, &n, 4);
    if (!pixels || w <= 0 || h <= 0)
    {
        fprintf(stderr, "background: cannot load '%s'\n", path);
        if (pixels) stbi_image_free(pixels);
        return false;
    }
    bytes = (VkDeviceSize)w * (VkDeviceSize)h * 4u;

    vkDeviceWaitIdle(r->dev);
    destroy_bg(r);

    if (!make_image(r, (uint32_t)w, (uint32_t)h, VK_FORMAT_R8G8B8A8_SRGB,
                    VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                    &r->bg_image, &r->bg_mem)) goto fail;
    if (!make_view(r, r->bg_image, VK_FORMAT_R8G8B8A8_SRGB, &r->bg_view)) goto fail;
    if (!make_buffer(r, bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                     &staging, &staging_mem, &staging_map)) goto fail;
    memcpy(staging_map, pixels, (size_t)bytes);
    stbi_image_free(pixels);
    pixels = NULL;

    memset(&ca, 0, sizeof ca);
    ca.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    ca.commandPool = r->pool;
    ca.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ca.commandBufferCount = 1u;
    if (vkAllocateCommandBuffers(r->dev, &ca, &cmd) != VK_SUCCESS) goto fail;
    memset(&bi, 0, sizeof bi);
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkBeginCommandBuffer(cmd, &bi) != VK_SUCCESS) goto fail;

    memset(&bar, 0, sizeof bar);
    bar.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    bar.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    bar.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    bar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bar.image = r->bg_image;
    bar.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    bar.subresourceRange.levelCount = 1u;
    bar.subresourceRange.layerCount = 1u;
    bar.srcAccessMask = 0u;
    bar.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0u, 0u, NULL, 0u, NULL, 1u, &bar);
    memset(&copy, 0, sizeof copy);
    copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    copy.imageSubresource.layerCount = 1u;
    copy.imageExtent.width = (uint32_t)w;
    copy.imageExtent.height = (uint32_t)h;
    copy.imageExtent.depth = 1u;
    vkCmdCopyBufferToImage(cmd, staging, r->bg_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &copy);
    bar.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    bar.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    bar.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    bar.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                         0u, 0u, NULL, 0u, NULL, 1u, &bar);
    if (vkEndCommandBuffer(cmd) != VK_SUCCESS) goto fail;
    memset(&si, 0, sizeof si);
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1u;
    si.pCommandBuffers = &cmd;
    if (vkQueueSubmit(r->queue, 1u, &si, VK_NULL_HANDLE) != VK_SUCCESS) goto fail;
    vkQueueWaitIdle(r->queue);
    vkFreeCommandBuffers(r->dev, r->pool, 1u, &cmd);
    vkUnmapMemory(r->dev, staging_mem);
    vkDestroyBuffer(r->dev, staging, NULL);
    vkFreeMemory(r->dev, staging_mem, NULL);
    staging = VK_NULL_HANDLE; staging_mem = VK_NULL_HANDLE;

    memset(&sci, 0, sizeof sci);
    sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sci.magFilter = VK_FILTER_LINEAR;
    sci.minFilter = VK_FILTER_LINEAR;
    sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    sci.maxLod = 1.0f;
    if (vkCreateSampler(r->dev, &sci, NULL, &r->bg_sampler) != VK_SUCCESS) goto fail;

    ps.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    ps.descriptorCount = 1u;
    memset(&dp, 0, sizeof dp);
    dp.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dp.poolSizeCount = 1u;
    dp.pPoolSizes = &ps;
    dp.maxSets = 1u;
    if (vkCreateDescriptorPool(r->dev, &dp, NULL, &r->bg_pool) != VK_SUCCESS) goto fail;
    memset(&da, 0, sizeof da);
    da.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    da.descriptorPool = r->bg_pool;
    da.descriptorSetCount = 1u;
    da.pSetLayouts = &r->desc_layout;
    if (vkAllocateDescriptorSets(r->dev, &da, &r->bg_desc) != VK_SUCCESS) goto fail;
    memset(&img, 0, sizeof img);
    img.sampler = r->bg_sampler;
    img.imageView = r->bg_view;
    img.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    memset(&wr, 0, sizeof wr);
    wr.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    wr.dstSet = r->bg_desc;
    wr.dstBinding = 0u;
    wr.descriptorCount = 1u;
    wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    wr.pImageInfo = &img;
    vkUpdateDescriptorSets(r->dev, 1u, &wr, 0u, NULL);

    if (!create_bg_pipeline(r)) goto fail;
    r->bg_w = (uint32_t)w;
    r->bg_h = (uint32_t)h;
    r->bg_fit = fit;
    return true;

fail:
    if (pixels) stbi_image_free(pixels);
    if (staging_map) vkUnmapMemory(r->dev, staging_mem);
    if (staging) vkDestroyBuffer(r->dev, staging, NULL);
    if (staging_mem) vkFreeMemory(r->dev, staging_mem, NULL);
    destroy_bg(r);
    return false;
}

static bool create_frames(VkRenderer* r)
{
    VkCommandPoolCreateInfo pc;
    VkCommandBufferAllocateInfo ca;
    VkFenceCreateInfo fc;
    VkSemaphoreCreateInfo sc;
    uint32_t i;
    memset(&pc, 0, sizeof pc);
    pc.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pc.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pc.queueFamilyIndex = r->queue_family;
    VK_TRY(vkCreateCommandPool(r->dev, &pc, NULL, &r->pool));
    memset(&ca, 0, sizeof ca);
    ca.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    ca.commandPool = r->pool;
    ca.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ca.commandBufferCount = QUILL_FRAMES;
    {
        VkCommandBuffer cmds[QUILL_FRAMES];
        VK_TRY(vkAllocateCommandBuffers(r->dev, &ca, cmds));
        for (i = 0u; i < QUILL_FRAMES; ++i)
            r->frames[i].cmd = cmds[i];
    }
    memset(&fc, 0, sizeof fc);
    fc.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    fc.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    memset(&sc, 0, sizeof sc);
    sc.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    for (i = 0u; i < QUILL_FRAMES; ++i)
    {
        FrameRes* f = &r->frames[i];
        VK_TRY(vkCreateFence(r->dev, &fc, NULL, &f->fence));
        VK_TRY(vkCreateSemaphore(r->dev, &sc, NULL, &f->acquire));
        if (!make_buffer(r, SOLID_VERT_SIZE, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                         &f->solid_buf, &f->solid_mem, &f->solid_map))
            return false;
        if (!make_buffer(r, GLYPH_VERT_SIZE, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                         &f->glyph_buf, &f->glyph_mem, &f->glyph_map))
            return false;
    }
    return true;
}

static bool ensure_vfx_buffer(VkRenderer* r, FrameRes* f)
{
    if (f->vfx_buf) return true;
    if (make_buffer(r, VFX_VERT_SIZE, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                    &f->vfx_buf, &f->vfx_mem, &f->vfx_map))
        return true;
    if (f->vfx_map) vkUnmapMemory(r->dev, f->vfx_mem);
    if (f->vfx_mem) vkFreeMemory(r->dev, f->vfx_mem, NULL);
    if (f->vfx_buf) vkDestroyBuffer(r->dev, f->vfx_buf, NULL);
    f->vfx_map = NULL;
    f->vfx_mem = VK_NULL_HANDLE;
    f->vfx_buf = VK_NULL_HANDLE;
    return false;
}

static bool create_target_headless(VkRenderer* r)
{
    VkFramebufferCreateInfo fb;
    if (!make_image(r, r->extent.width, r->extent.height, r->format,
                    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                    &r->target, &r->target_mem))
        return false;
    if (!make_view(r, r->target, r->format, &r->target_view))
        return false;
    memset(&fb, 0, sizeof fb);
    fb.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    fb.renderPass = r->pass;
    fb.attachmentCount = 1u;
    fb.pAttachments = &r->target_view;
    fb.width = r->extent.width;
    fb.height = r->extent.height;
    fb.layers = 1u;
    VK_TRY(vkCreateFramebuffer(r->dev, &fb, NULL, &r->target_fb));
    if (!make_buffer(r, (VkDeviceSize)r->extent.width * r->extent.height * 4u,
                     VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                     &r->readback, &r->readback_mem, &r->readback_map))
        return false;
    return true;
}

static bool create_swapchain(VkRenderer* r)
{
    VkSurfaceCapabilitiesKHR caps;
    VkSurfaceFormatKHR formats[32];
    VkPresentModeKHR modes[16];
    uint32_t nf = 32u, nm = 16u, i, count;
    VkSwapchainCreateInfoKHR sc;
    VkFramebufferCreateInfo fb;
    VkSemaphoreCreateInfo sem;
    VkSurfaceFormatKHR chosen;

    VK_TRY(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(r->phys, r->surface, &caps));
    VK_TRY(vkGetPhysicalDeviceSurfaceFormatsKHR(r->phys, r->surface, &nf, formats));
    VK_TRY(vkGetPhysicalDeviceSurfacePresentModesKHR(r->phys, r->surface, &nm, modes));
    chosen = formats[0];
    for (i = 0u; i < nf; ++i)
        if (formats[i].format == VK_FORMAT_B8G8R8A8_SRGB &&
            formats[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
        {
            chosen = formats[i];
            break;
        }
    r->format = chosen.format;
    if (caps.currentExtent.width != UINT32_MAX)
        r->extent = caps.currentExtent;
    else
    {
        r->extent.width = r->extent.width < caps.minImageExtent.width ? caps.minImageExtent.width : r->extent.width;
        r->extent.height = r->extent.height < caps.minImageExtent.height ? caps.minImageExtent.height : r->extent.height;
        if (r->extent.width > caps.maxImageExtent.width) r->extent.width = caps.maxImageExtent.width;
        if (r->extent.height > caps.maxImageExtent.height) r->extent.height = caps.maxImageExtent.height;
    }
    /* Keep just two swapchain images when the surface allows it; FIFO still
     * queues presentation, and the smaller image set saves framebuffers. */
    count = 2u;
    if (count < caps.minImageCount) count = caps.minImageCount;
    if (caps.maxImageCount && count > caps.maxImageCount) count = caps.maxImageCount;
    if (count < caps.minImageCount) count = caps.minImageCount;
    if (count > 8u) count = 8u;
    memset(&sc, 0, sizeof sc);
    sc.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    sc.surface = r->surface;
    sc.minImageCount = count;
    sc.imageFormat = chosen.format;
    sc.imageColorSpace = chosen.colorSpace;
    sc.imageExtent = r->extent;
    sc.imageArrayLayers = 1u;
    sc.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    sc.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    sc.preTransform = caps.currentTransform;
    /* Wayland advertises PRE_MULTIPLIED; use it only when the window really is
     * translucent, otherwise keep OPAQUE (some compositors are slower and X11
     * may not support alpha at all). */
    sc.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    if (r->window_opacity < 1.0f &&
        (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR))
        sc.compositeAlpha = VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR;
    sc.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    sc.clipped = VK_TRUE;
    VK_TRY(vkCreateSwapchainKHR(r->dev, &sc, NULL, &r->swapchain));
    VK_TRY(vkGetSwapchainImagesKHR(r->dev, r->swapchain, &r->nimages, NULL));
    if (r->nimages > 8u) r->nimages = 8u;
    VK_TRY(vkGetSwapchainImagesKHR(r->dev, r->swapchain, &r->nimages, r->images));
    memset(&sem, 0, sizeof sem);
    sem.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    for (i = 0u; i < r->nimages; ++i)
    {
        if (!make_view(r, r->images[i], r->format, &r->views[i])) return false;
        memset(&fb, 0, sizeof fb);
        fb.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fb.renderPass = r->pass;
        fb.attachmentCount = 1u;
        fb.pAttachments = &r->views[i];
        fb.width = r->extent.width;
        fb.height = r->extent.height;
        fb.layers = 1u;
        VK_TRY(vkCreateFramebuffer(r->dev, &fb, NULL, &r->fbs[i]));
        VK_TRY(vkCreateSemaphore(r->dev, &sem, NULL, &r->finished[i]));
    }
    return true;
}

static void destroy_target(VkRenderer* r)
{
    uint32_t i;
    if (r->headless)
    {
        if (r->readback_map) vkUnmapMemory(r->dev, r->readback_mem);
        r->readback_map = NULL;
        if (r->readback) vkDestroyBuffer(r->dev, r->readback, NULL);
        if (r->readback_mem) vkFreeMemory(r->dev, r->readback_mem, NULL);
        r->readback = VK_NULL_HANDLE; r->readback_mem = VK_NULL_HANDLE;
        if (r->target_fb) vkDestroyFramebuffer(r->dev, r->target_fb, NULL);
        if (r->target_view) vkDestroyImageView(r->dev, r->target_view, NULL);
        if (r->target) vkDestroyImage(r->dev, r->target, NULL);
        if (r->target_mem) vkFreeMemory(r->dev, r->target_mem, NULL);
        r->target_fb = VK_NULL_HANDLE; r->target_view = VK_NULL_HANDLE;
        r->target = VK_NULL_HANDLE; r->target_mem = VK_NULL_HANDLE;
    }
    else
    {
        for (i = 0u; i < r->nimages; ++i)
        {
            if (r->fbs[i]) vkDestroyFramebuffer(r->dev, r->fbs[i], NULL);
            if (r->views[i]) vkDestroyImageView(r->dev, r->views[i], NULL);
            if (r->finished[i]) vkDestroySemaphore(r->dev, r->finished[i], NULL);
            r->fbs[i] = VK_NULL_HANDLE; r->views[i] = VK_NULL_HANDLE; r->finished[i] = VK_NULL_HANDLE;
        }
        r->nimages = 0u;
        if (r->swapchain) vkDestroySwapchainKHR(r->dev, r->swapchain, NULL);
        r->swapchain = VK_NULL_HANDLE;
    }
}

#if defined(__linux__)
typedef struct DrmVendors
{
    unsigned int ids[16];
    size_t       count;
    bool         all_readable;
} DrmVendors;

static DrmVendors scan_drm_vendors(void)
{
    DrmVendors info;
    DIR* dir;
    struct dirent* ent;

    memset(&info, 0, sizeof info);
    info.all_readable = true;
    dir = opendir("/sys/class/drm");
    if (!dir) { info.all_readable = false; return info; }
    while ((ent = readdir(dir)) != NULL)
    {
        char path[256];
        FILE* f;
        unsigned int v = 0u;
        int n;

        if (strncmp(ent->d_name, "renderD", 7) != 0) continue;
        n = snprintf(path, sizeof path, "/sys/class/drm/%s/device/vendor", ent->d_name);
        if (n < 0 || (size_t)n >= sizeof path) { info.all_readable = false; continue; }
        f = fopen(path, "r");
        if (!f) { info.all_readable = false; continue; }
        if (fscanf(f, "%x", &v) != 1)
            info.all_readable = false;
        else if (info.count < sizeof info.ids / sizeof info.ids[0])
            info.ids[info.count++] = v;
        fclose(f);
    }
    closedir(dir);
    return info;
}

static bool drm_has_vendor(const DrmVendors* info, unsigned int vendor)
{
    size_t i;
    for (i = 0; i < info->count; ++i)
        if (info->ids[i] == vendor) return true;
    return false;
}

static bool drm_render_node_present(void)
{
    DIR* dir = opendir("/dev/dri");
    bool found = false;
    struct dirent* ent;

    if (!dir) return false;
    while ((ent = readdir(dir)) != NULL)
    {
        char path[256];
        int n;

        if (strncmp(ent->d_name, "renderD", 7) != 0) continue;
        n = snprintf(path, sizeof path, "/dev/dri/%s", ent->d_name);
        if (n < 0 || (size_t)n >= sizeof path) continue;
        if (access(path, R_OK | W_OK) == 0) { found = true; break; }
    }
    closedir(dir);
    return found;
}

static void append_driver_pattern(char* buf, size_t cap, const char* pattern)
{
    size_t len = strlen(buf);
    if (len < cap)
        snprintf(buf + len, cap - len, "%s%s", len ? "," : "", pattern);
}

/* The Vulkan loader eagerly loads every installed ICD. On Linux this can
 * pull in Mesa's lavapipe (libLLVM) and drivers for GPUs that are not
 * present, costing well over 100 MiB before the first frame.  Keep the
 * hardware drivers that match the DRM devices we actually have.  Explicit
 * user driver selection always wins. */
static void filter_unneeded_vulkan_drivers(void)
{
    char disable[192] = "";
    DrmVendors vendors;

    if (getenv("VK_LOADER_DRIVERS_DISABLE") ||
        getenv("VK_LOADER_DRIVERS_SELECT") ||
        getenv("VK_DRIVER_FILES") ||
        getenv("VK_ICD_FILENAMES"))
        return;
    if (!drm_render_node_present()) return;

    append_driver_pattern(disable, sizeof disable, "*lvp*");
    append_driver_pattern(disable, sizeof disable, "*lavapipe*");
    append_driver_pattern(disable, sizeof disable, "*swiftshader*");

    vendors = scan_drm_vendors();
    if (vendors.all_readable && vendors.count > 0u)
    {
        if (!drm_has_vendor(&vendors, 0x1002)) append_driver_pattern(disable, sizeof disable, "*radeon*");
        if (!drm_has_vendor(&vendors, 0x10de)) append_driver_pattern(disable, sizeof disable, "*nouveau*");
        if (!drm_has_vendor(&vendors, 0x8086)) append_driver_pattern(disable, sizeof disable, "*intel*");
    }
    setenv("VK_LOADER_DRIVERS_DISABLE", disable, 1);
}
#endif

VkRenderer* vk_render_create(const VkRenderCreateInfo* info)
{
    VkRenderer* r;
    VkApplicationInfo app;
    VkInstanceCreateInfo ic;
    const char* layers[1];
    const char* exts[16];
    uint32_t next = 0u, i, ndev = 0u;
    VkPhysicalDevice devs[16];
    VkDeviceQueueCreateInfo qci;
    float prio = 1.0f;
    VkDeviceCreateInfo dc;
    const char* dev_exts[2];
    VkDebugUtilsMessengerCreateInfoEXT dbg;
    VkPhysicalDeviceProperties props;
    VkPhysicalDeviceFeatures feats;
    VkQueueFamilyProperties qprops[16];
    bool have_validation = false;
    uint32_t nlayers = 0u;
    VkLayerProperties layer_props[32];

    r = (VkRenderer*)MU_CALLOC(1u, sizeof *r);
    if (!r) return NULL;
    r->headless = info->headless || !info->window;
    r->extent.width = info->width ? info->width : 1280u;
    r->extent.height = info->height ? info->height : 800u;
    r->format = VK_FORMAT_B8G8R8A8_SRGB;
    /* Below 0.2 the editor would be a barely visible ghost, so clamp there:
     * the feature is for a translucent editor, not an invisible one. */
    r->window_opacity = info->window_opacity > 0.0f ? info->window_opacity : 1.0f;
    if (r->window_opacity < 0.2f) r->window_opacity = 0.2f;
    if (r->window_opacity > 1.0f) r->window_opacity = 1.0f;

#if defined(__linux__)
    filter_unneeded_vulkan_drivers();
#endif

    memset(&app, 0, sizeof app);
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "Quill";
    app.apiVersion = VK_API_VERSION_1_2;
    memset(&ic, 0, sizeof ic);
    ic.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ic.pApplicationInfo = &app;

    if (info->validation)
    {
        vkEnumerateInstanceLayerProperties(&nlayers, NULL);
        if (nlayers > 32u) nlayers = 32u;
        vkEnumerateInstanceLayerProperties(&nlayers, layer_props);
        for (i = 0u; i < nlayers; ++i)
            if (strcmp(layer_props[i].layerName, "VK_LAYER_KHRONOS_validation") == 0)
                have_validation = true;
        if (have_validation)
        {
            layers[0] = "VK_LAYER_KHRONOS_validation";
            ic.enabledLayerCount = 1u;
            ic.ppEnabledLayerNames = layers;
            exts[next++] = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;
        }
    }
    if (!r->headless)
    {
        uint32_t ng = 0u;
        const char** ge = glfwGetRequiredInstanceExtensions(&ng);
        for (i = 0u; i < ng && next < 16u; ++i)
            exts[next++] = ge[i];
    }
    ic.enabledExtensionCount = next;
    ic.ppEnabledExtensionNames = exts;
    if (vkCreateInstance(&ic, NULL, &r->instance) != VK_SUCCESS)
        goto fail;

    if (have_validation)
    {
        PFN_vkCreateDebugUtilsMessengerEXT fn =
            (PFN_vkCreateDebugUtilsMessengerEXT)vkGetInstanceProcAddr(r->instance, "vkCreateDebugUtilsMessengerEXT");
        memset(&dbg, 0, sizeof dbg);
        dbg.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
        dbg.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
                              VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
        dbg.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                          VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                          VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
        dbg.pfnUserCallback = debug_cb;
        if (fn) fn(r->instance, &dbg, NULL, &r->debug);
    }

    if (!r->headless)
    {
        if (glfwCreateWindowSurface(r->instance, info->window, NULL, &r->surface) != VK_SUCCESS)
            goto fail;
    }

    vkEnumeratePhysicalDevices(r->instance, &ndev, NULL);
    if (ndev == 0u) goto fail;
    if (ndev > 16u) ndev = 16u;
    vkEnumeratePhysicalDevices(r->instance, &ndev, devs);
    for (i = 0u; i < ndev; ++i)
    {
        uint32_t j, nqq = 16u;
        vkGetPhysicalDeviceQueueFamilyProperties(devs[i], &nqq, qprops);
        for (j = 0u; j < nqq; ++j)
        {
            VkBool32 present = VK_TRUE;
            if (!(qprops[j].queueFlags & VK_QUEUE_GRAPHICS_BIT)) continue;
            if (!r->headless)
                vkGetPhysicalDeviceSurfaceSupportKHR(devs[i], j, r->surface, &present);
            if (present)
            {
                r->phys = devs[i];
                r->queue_family = j;
                break;
            }
        }
        if (r->phys) break;
    }
    if (!r->phys) goto fail;
    vkGetPhysicalDeviceProperties(r->phys, &props);
    snprintf(r->device_name, sizeof r->device_name, "%s", props.deviceName);
    memset(&feats, 0, sizeof feats);

    memset(&qci, 0, sizeof qci);
    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueFamilyIndex = r->queue_family;
    qci.queueCount = 1u;
    qci.pQueuePriorities = &prio;
    memset(&dc, 0, sizeof dc);
    dc.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dc.queueCreateInfoCount = 1u;
    dc.pQueueCreateInfos = &qci;
    dc.pEnabledFeatures = &feats;
    if (!r->headless)
    {
        dev_exts[0] = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
        dc.enabledExtensionCount = 1u;
        dc.ppEnabledExtensionNames = dev_exts;
    }
    if (vkCreateDevice(r->phys, &dc, NULL, &r->dev) != VK_SUCCESS)
        goto fail;
    vkGetDeviceQueue(r->dev, r->queue_family, 0u, &r->queue);

    if (!create_pass(r)) goto fail;
    if (!create_atlas(r)) goto fail;
    if (!create_pipelines(r)) goto fail;
    if (!create_frames(r)) goto fail;
    if (r->headless)
    {
        if (!create_target_headless(r)) goto fail;
    }
    else
    {
        VkFormat initial = r->format;
        if (!create_swapchain(r)) goto fail;
        if (r->format != initial)
        {
            vkDestroyPipeline(r->dev, r->solid_pipe, NULL);
            vkDestroyPipeline(r->dev, r->glyph_pipe, NULL);
            vkDestroyRenderPass(r->dev, r->pass, NULL);
            r->solid_pipe = VK_NULL_HANDLE;
            r->glyph_pipe = VK_NULL_HANDLE;
            r->pass = VK_NULL_HANDLE;
            if (!create_pass(r)) goto fail;
            if (!create_pipelines(r)) goto fail;
        }
    }
    quill_trim_allocator();
    return r;

fail:
    vk_render_destroy(r);
    return NULL;
}

void vk_render_destroy(VkRenderer* r)
{
    uint32_t i;
    if (!r) return;
    if (r->dev) vkDeviceWaitIdle(r->dev);
    destroy_target(r);
    for (i = 0u; i < QUILL_FRAMES; ++i)
    {
        FrameRes* f = &r->frames[i];
        if (f->solid_map) vkUnmapMemory(r->dev, f->solid_mem);
        if (f->glyph_map) vkUnmapMemory(r->dev, f->glyph_mem);
        if (f->vfx_map) vkUnmapMemory(r->dev, f->vfx_mem);
        if (f->solid_buf) vkDestroyBuffer(r->dev, f->solid_buf, NULL);
        if (f->solid_mem) vkFreeMemory(r->dev, f->solid_mem, NULL);
        if (f->glyph_buf) vkDestroyBuffer(r->dev, f->glyph_buf, NULL);
        if (f->glyph_mem) vkFreeMemory(r->dev, f->glyph_mem, NULL);
        if (f->vfx_buf) vkDestroyBuffer(r->dev, f->vfx_buf, NULL);
        if (f->vfx_mem) vkFreeMemory(r->dev, f->vfx_mem, NULL);
        if (f->fence) vkDestroyFence(r->dev, f->fence, NULL);
        if (f->acquire) vkDestroySemaphore(r->dev, f->acquire, NULL);
    }
    if (r->pool) vkDestroyCommandPool(r->dev, r->pool, NULL);
    if (r->solid_pipe) vkDestroyPipeline(r->dev, r->solid_pipe, NULL);
    if (r->glyph_pipe) vkDestroyPipeline(r->dev, r->glyph_pipe, NULL);
    if (r->vfx_pipe) vkDestroyPipeline(r->dev, r->vfx_pipe, NULL);
    if (r->solid_layout) vkDestroyPipelineLayout(r->dev, r->solid_layout, NULL);
    if (r->glyph_layout) vkDestroyPipelineLayout(r->dev, r->glyph_layout, NULL);
    if (r->vfx_layout) vkDestroyPipelineLayout(r->dev, r->vfx_layout, NULL);
    destroy_bg(r);
    if (r->sampler) vkDestroySampler(r->dev, r->sampler, NULL);
    if (r->atlas_view) vkDestroyImageView(r->dev, r->atlas_view, NULL);
    if (r->atlas) vkDestroyImage(r->dev, r->atlas, NULL);
    if (r->atlas_mem) vkFreeMemory(r->dev, r->atlas_mem, NULL);
    if (r->desc_pool) vkDestroyDescriptorPool(r->dev, r->desc_pool, NULL);
    if (r->desc_layout) vkDestroyDescriptorSetLayout(r->dev, r->desc_layout, NULL);
    if (r->pass) vkDestroyRenderPass(r->dev, r->pass, NULL);
    if (r->dev) vkDestroyDevice(r->dev, NULL);
    if (r->surface) vkDestroySurfaceKHR(r->instance, r->surface, NULL);
    if (r->debug)
    {
        PFN_vkDestroyDebugUtilsMessengerEXT fn =
            (PFN_vkDestroyDebugUtilsMessengerEXT)vkGetInstanceProcAddr(r->instance, "vkDestroyDebugUtilsMessengerEXT");
        if (fn) fn(r->instance, r->debug, NULL);
    }
    if (r->instance) vkDestroyInstance(r->instance, NULL);
    MU_FREE(r);
}

bool vk_render_resize(VkRenderer* r, uint32_t width, uint32_t height)
{
    if (!r || width == 0u || height == 0u) return false;
    vkDeviceWaitIdle(r->dev);
    destroy_target(r);
    r->extent.width = width;
    r->extent.height = height;
    if (r->headless)
        return create_target_headless(r);
    return create_swapchain(r);
}

static void write_vertices(FrameRes* f, const DrawList* dl)
{
    SolidVert* sv = (SolidVert*)f->solid_map;
    GlyphVert* gv = (GlyphVert*)f->glyph_map;
    uint32_t i;
    for (i = 0u; i < dl->nsolids; ++i)
    {
        const SolidQuad* q = &dl->solids[i];
        SolidVert* v = sv + (size_t)i * 6u;
        float x0 = q->x, y0 = q->y, x1 = q->x + q->w, y1 = q->y + q->h;
        v[0].pos[0] = x0; v[0].pos[1] = y0; v[0].uv[0] = 0.0f; v[0].uv[1] = 0.0f;
        v[1].pos[0] = x1; v[1].pos[1] = y0; v[1].uv[0] = 1.0f; v[1].uv[1] = 0.0f;
        v[2].pos[0] = x0; v[2].pos[1] = y1; v[2].uv[0] = 0.0f; v[2].uv[1] = 1.0f;
        v[3].pos[0] = x1; v[3].pos[1] = y0; v[3].uv[0] = 1.0f; v[3].uv[1] = 0.0f;
        v[4].pos[0] = x0; v[4].pos[1] = y1; v[4].uv[0] = 0.0f; v[4].uv[1] = 1.0f;
        v[5].pos[0] = x1; v[5].pos[1] = y1; v[5].uv[0] = 1.0f; v[5].uv[1] = 1.0f;
        for (uint32_t k = 0u; k < 6u; ++k)
        {
            v[k].color[0] = q->r; v[k].color[1] = q->g;
            v[k].color[2] = q->b; v[k].color[3] = q->a;
            v[k].size[0] = q->w; v[k].size[1] = q->h;
            v[k].radius = q->radius; v[k].pad = 0.0f;
        }
    }
    for (i = 0u; f->vfx_buf && i < dl->nvfx; ++i)
    {
        const VfxQuad* q = &dl->vfx[i];
        VfxVert* v = (VfxVert*)f->vfx_map + (size_t)i * 6u;
        float x0 = q->x, y0 = q->y, x1 = q->x + q->w, y1 = q->y + q->h;
        v[0].pos[0] = x0; v[0].pos[1] = y0; v[0].uv[0] = 0.0f; v[0].uv[1] = 0.0f;
        v[1].pos[0] = x1; v[1].pos[1] = y0; v[1].uv[0] = 1.0f; v[1].uv[1] = 0.0f;
        v[2].pos[0] = x0; v[2].pos[1] = y1; v[2].uv[0] = 0.0f; v[2].uv[1] = 1.0f;
        v[3].pos[0] = x1; v[3].pos[1] = y0; v[3].uv[0] = 1.0f; v[3].uv[1] = 0.0f;
        v[4].pos[0] = x0; v[4].pos[1] = y1; v[4].uv[0] = 0.0f; v[4].uv[1] = 1.0f;
        v[5].pos[0] = x1; v[5].pos[1] = y1; v[5].uv[0] = 1.0f; v[5].uv[1] = 1.0f;
        for (uint32_t k = 0u; k < 6u; ++k)
        {
            v[k].color[0] = q->r; v[k].color[1] = q->g;
            v[k].color[2] = q->b; v[k].color[3] = q->a;
            v[k].params[0] = q->shape; v[k].params[1] = q->stroke;
            v[k].params[2] = q->soft; v[k].params[3] = q->pad;
            v[k].size[0] = q->w; v[k].size[1] = q->h;
        }
    }
    for (i = 0u; i < dl->nglyphs; ++i)
    {
        const GlyphQuad* q = &dl->glyphs[i];
        GlyphVert* v = gv + (size_t)i * 6u;
        float x0 = q->x, y0 = q->y, x1 = q->x + q->w, y1 = q->y + q->h;
        v[0].pos[0] = x0; v[0].pos[1] = y0; v[0].uv[0] = q->u0; v[0].uv[1] = q->v0;
        v[1].pos[0] = x1; v[1].pos[1] = y0; v[1].uv[0] = q->u1; v[1].uv[1] = q->v0;
        v[2].pos[0] = x0; v[2].pos[1] = y1; v[2].uv[0] = q->u0; v[2].uv[1] = q->v1;
        v[3].pos[0] = x1; v[3].pos[1] = y0; v[3].uv[0] = q->u1; v[3].uv[1] = q->v0;
        v[4].pos[0] = x0; v[4].pos[1] = y1; v[4].uv[0] = q->u0; v[4].uv[1] = q->v1;
        v[5].pos[0] = x1; v[5].pos[1] = y1; v[5].uv[0] = q->u1; v[5].uv[1] = q->v1;
        for (uint32_t k = 0u; k < 6u; ++k)
        {
            v[k].color[0] = q->r; v[k].color[1] = q->g;
            v[k].color[2] = q->b; v[k].color[3] = q->a;
        }
    }
    /* Overlay layer: appended after the base layer in BOTH buffers so the
     * overlay's solids and glyphs are drawn in a later batch and composite on
     * top of every base-layer primitive. */
    for (i = 0u; i < dl->nov_solids; ++i)
    {
        const SolidQuad* q = &dl->ov_solids[i];
        SolidVert* v = sv + (size_t)(dl->nsolids + i) * 6u;
        float x0 = q->x, y0 = q->y, x1 = q->x + q->w, y1 = q->y + q->h;
        v[0].pos[0] = x0; v[0].pos[1] = y0; v[0].uv[0] = 0.0f; v[0].uv[1] = 0.0f;
        v[1].pos[0] = x1; v[1].pos[1] = y0; v[1].uv[0] = 1.0f; v[1].uv[1] = 0.0f;
        v[2].pos[0] = x0; v[2].pos[1] = y1; v[2].uv[0] = 0.0f; v[2].uv[1] = 1.0f;
        v[3].pos[0] = x1; v[3].pos[1] = y0; v[3].uv[0] = 1.0f; v[3].uv[1] = 0.0f;
        v[4].pos[0] = x0; v[4].pos[1] = y1; v[4].uv[0] = 0.0f; v[4].uv[1] = 1.0f;
        v[5].pos[0] = x1; v[5].pos[1] = y1; v[5].uv[0] = 1.0f; v[5].uv[1] = 1.0f;
        for (uint32_t k = 0u; k < 6u; ++k)
        {
            v[k].color[0] = q->r; v[k].color[1] = q->g;
            v[k].color[2] = q->b; v[k].color[3] = q->a;
            v[k].size[0] = q->w; v[k].size[1] = q->h;
            v[k].radius = q->radius; v[k].pad = 0.0f;
        }
    }
    for (i = 0u; i < dl->nov_glyphs; ++i)
    {
        const GlyphQuad* q = &dl->ov_glyphs[i];
        GlyphVert* v = gv + (size_t)(dl->nglyphs + i) * 6u;
        float x0 = q->x, y0 = q->y, x1 = q->x + q->w, y1 = q->y + q->h;
        v[0].pos[0] = x0; v[0].pos[1] = y0; v[0].uv[0] = q->u0; v[0].uv[1] = q->v0;
        v[1].pos[0] = x1; v[1].pos[1] = y0; v[1].uv[0] = q->u1; v[1].uv[1] = q->v0;
        v[2].pos[0] = x0; v[2].pos[1] = y1; v[2].uv[0] = q->u0; v[2].uv[1] = q->v1;
        v[3].pos[0] = x1; v[3].pos[1] = y0; v[3].uv[0] = q->u1; v[3].uv[1] = q->v0;
        v[4].pos[0] = x0; v[4].pos[1] = y1; v[4].uv[0] = q->u0; v[4].uv[1] = q->v1;
        v[5].pos[0] = x1; v[5].pos[1] = y1; v[5].uv[0] = q->u1; v[5].uv[1] = q->v1;
        for (uint32_t k = 0u; k < 6u; ++k)
        {
            v[k].color[0] = q->r; v[k].color[1] = q->g;
            v[k].color[2] = q->b; v[k].color[3] = q->a;
        }
    }

}

static bool ensure_atlas_image(VkRenderer* r, FontSystem* fs)
{
    uint32_t size = font_atlas_width(fs);
    VkDescriptorImageInfo img;
    VkWriteDescriptorSet wr;

    if (r->atlas_size == size) return true;
    if (!r->desc) return false;
    vkDeviceWaitIdle(r->dev);
    if (r->atlas_view) vkDestroyImageView(r->dev, r->atlas_view, NULL);
    if (r->atlas) vkDestroyImage(r->dev, r->atlas, NULL);
    if (r->atlas_mem) vkFreeMemory(r->dev, r->atlas_mem, NULL);
    r->atlas_view = VK_NULL_HANDLE;
    r->atlas = VK_NULL_HANDLE;
    r->atlas_mem = VK_NULL_HANDLE;
    r->atlas_size = 0u;
    if (!make_image(r, size, size, VK_FORMAT_R8_UNORM,
                    VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                    &r->atlas, &r->atlas_mem))
        return false;
    if (!make_view(r, r->atlas, VK_FORMAT_R8_UNORM, &r->atlas_view))
        return false;
    memset(&img, 0, sizeof img);
    img.sampler = r->sampler;
    img.imageView = r->atlas_view;
    img.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    memset(&wr, 0, sizeof wr);
    wr.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    wr.dstSet = r->desc;
    wr.dstBinding = 0u;
    wr.descriptorCount = 1u;
    wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    wr.pImageInfo = &img;
    vkUpdateDescriptorSets(r->dev, 1u, &wr, 0u, NULL);
    r->atlas_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    r->atlas_size = size;
    return true;
}

static bool flush_atlas_batch(VkRenderer* r, FrameRes* f, VkBuffer staging,
                              const VkBufferImageCopy* copies, uint32_t nc)
{
    VkCommandBufferBeginInfo bi;
    VkSubmitInfo si;
    VkImageMemoryBarrier bar;
    VkResult res;

    if (nc == 0u) return true;
    if (vkResetCommandBuffer(f->cmd, 0u) != VK_SUCCESS) return false;
    memset(&bi, 0, sizeof bi);
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkBeginCommandBuffer(f->cmd, &bi) != VK_SUCCESS) return false;

    memset(&bar, 0, sizeof bar);
    bar.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    bar.oldLayout = r->atlas_layout;
    bar.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    bar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bar.image = r->atlas;
    bar.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    bar.subresourceRange.levelCount = 1u;
    bar.subresourceRange.layerCount = 1u;
    bar.srcAccessMask = r->atlas_layout == VK_IMAGE_LAYOUT_UNDEFINED ? 0u : VK_ACCESS_SHADER_READ_BIT;
    bar.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(f->cmd,
        r->atlas_layout == VK_IMAGE_LAYOUT_UNDEFINED ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT,
        0u, 0u, NULL, 0u, NULL, 1u, &bar);
    vkCmdCopyBufferToImage(f->cmd, staging, r->atlas, VK_IMAGE_LAYOUT_GENERAL, nc, copies);
    memset(&bar, 0, sizeof bar);
    bar.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    bar.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    bar.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    bar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bar.image = r->atlas;
    bar.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    bar.subresourceRange.levelCount = 1u;
    bar.subresourceRange.layerCount = 1u;
    bar.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    bar.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(f->cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                         0u, 0u, NULL, 0u, NULL, 1u, &bar);
    if (vkEndCommandBuffer(f->cmd) != VK_SUCCESS) return false;

    vkResetFences(r->dev, 1u, &f->fence);
    memset(&si, 0, sizeof si);
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1u;
    si.pCommandBuffers = &f->cmd;
    res = vkQueueSubmit(r->queue, 1u, &si, f->fence);
    if (res != VK_SUCCESS) return false;
    res = vkWaitForFences(r->dev, 1u, &f->fence, VK_TRUE, UINT64_MAX);
    if (res != VK_SUCCESS) return false;
    r->atlas_layout = VK_IMAGE_LAYOUT_GENERAL;
    return true;
}

static bool upload_atlas(VkRenderer* r, FrameRes* f, FontSystem* fs)
{
    uint32_t nd = font_atlas_dirty_count(fs);
    const DirtyRect* dr = font_atlas_dirty(fs);
    uint32_t aw = font_atlas_width(fs);
    const uint8_t* px = font_atlas_pixels(fs);
    uint32_t i;
    VkDeviceSize off = 0u;
    VkDeviceSize stage_size = 0u;
    VkBufferImageCopy copies[512];
    uint32_t nc = 0u;
    VkBuffer staging = VK_NULL_HANDLE;
    VkDeviceMemory staging_mem = VK_NULL_HANDLE;
    void* staging_map = NULL;
    bool ok = false;

    if (nd == 0u) return true;
    for (i = 0u; i < nd; ++i)
    {
        if (dr[i].w == 0u || dr[i].h == 0u || dr[i].w > STAGING_SIZE) return false;
        stage_size += (VkDeviceSize)dr[i].w * dr[i].h;
        stage_size = (stage_size + 3u) & ~(VkDeviceSize)3u;
    }
    if (stage_size > STAGING_SIZE) stage_size = STAGING_SIZE;
    /* Font changes and atlas overflows are rare.  Allocate a staging buffer
     * only for this upload and release it afterwards instead of reserving
     * memory for every frame. */
    if (!make_buffer(r, stage_size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                     &staging, &staging_mem, &staging_map))
        goto done;

    for (i = 0u; i < nd; ++i)
    {
        uint32_t x = dr[i].x, y = dr[i].y, w = dr[i].w, h = dr[i].h;
        uint32_t row = 0u;

        while (row < h)
        {
            uint32_t rows, rr;
            uint8_t* dst;

            if (off >= stage_size || nc >= (uint32_t)(sizeof copies / sizeof copies[0]))
            {
                if (!flush_atlas_batch(r, f, staging, copies, nc)) goto done;
                off = 0u;
                nc = 0u;
            }
            rows = (uint32_t)((stage_size - off) / w);
            if (rows == 0u)
            {
                if (nc == 0u || !flush_atlas_batch(r, f, staging, copies, nc)) goto done;
                off = 0u;
                nc = 0u;
                continue;
            }
            if (rows > h - row) rows = h - row;
            dst = (uint8_t*)staging_map + off;
            for (rr = 0u; rr < rows; ++rr)
                memcpy(dst + (size_t)rr * w,
                       px + (size_t)(y + row + rr) * aw + x, w);
            memset(&copies[nc], 0, sizeof copies[nc]);
            copies[nc].bufferOffset = off;
            copies[nc].bufferRowLength = w;
            copies[nc].imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            copies[nc].imageSubresource.layerCount = 1u;
            copies[nc].imageOffset.x = (int32_t)x;
            copies[nc].imageOffset.y = (int32_t)(y + row);
            copies[nc].imageExtent.width = w;
            copies[nc].imageExtent.height = rows;
            copies[nc].imageExtent.depth = 1u;
            nc++;
            off = (off + (VkDeviceSize)w * rows + 3u) & ~(VkDeviceSize)3u;
            row += rows;
        }
    }
    if (!flush_atlas_batch(r, f, staging, copies, nc)) goto done;
    font_atlas_clear_dirty(fs);
    ok = true;

done:
    if (staging_map) vkUnmapMemory(r->dev, staging_mem);
    if (staging) vkDestroyBuffer(r->dev, staging, NULL);
    if (staging_mem) vkFreeMemory(r->dev, staging_mem, NULL);
    return ok;
}

bool vk_render_frame(VkRenderer* r, const DrawList* dl, FontSystem* fs)
{
    FrameRes* f;
    uint32_t image_index = 0u;
    VkCommandBufferBeginInfo bi;
    VkClearValue clear;
    VkRenderPassBeginInfo rp;
    VkViewport vp;
    VkRect2D sc;
    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSubmitInfo si;
    VkPresentInfoKHR pi;
    VkImageMemoryBarrier bar;
    VkBufferImageCopy copy;
    struct { float screen[2]; float window; float pad; } spc;
    struct { float screen[2]; float gamma; float contrast; float window; float pad; } gpc;
    struct { float uv_scale[2]; float uv_offset[2]; float opacity;
             float dim; float vignette; float window; } bgpc;
    float bg[4];
    VkFramebuffer fb;
    VkResult res;

    if (!r || r->extent.width == 0u || r->extent.height == 0u) return false;
    f = &r->frames[r->frame_index];
    vkWaitForFences(r->dev, 1u, &f->fence, VK_TRUE, UINT64_MAX);
    vkResetFences(r->dev, 1u, &f->fence);

    if (!r->headless)
    {
        res = vkAcquireNextImageKHR(r->dev, r->swapchain, UINT64_MAX, f->acquire, VK_NULL_HANDLE, &image_index);
        if (res == VK_ERROR_OUT_OF_DATE_KHR)
        {
            vk_render_resize(r, r->extent.width, r->extent.height);
            return false;
        }
        if (res != VK_SUCCESS && res != VK_SUBOPTIMAL_KHR)
            return false;
    }

    if (!ensure_atlas_image(r, fs)) return false;
    if (dl->nvfx) (void)ensure_vfx_buffer(r, f);
    write_vertices(f, dl);
    if (!upload_atlas(r, f, fs)) return false;
    vkResetCommandBuffer(f->cmd, 0u);
    memset(&bi, 0, sizeof bi);
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkBeginCommandBuffer(f->cmd, &bi) != VK_SUCCESS) return false;

    quill_color_linear(QUILL_THEME.bg, bg);
    memset(&clear, 0, sizeof clear);
    /* Premultiplied clear so a translucent window starts at exactly
     * window_opacity; opaque windows get the same values as before. */
    clear.color.float32[3] = bg[3] * r->window_opacity;
    clear.color.float32[0] = bg[0] * clear.color.float32[3];
    clear.color.float32[1] = bg[1] * clear.color.float32[3];
    clear.color.float32[2] = bg[2] * clear.color.float32[3];
    fb = r->headless ? r->target_fb : r->fbs[image_index];
    memset(&rp, 0, sizeof rp);
    rp.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rp.renderPass = r->pass;
    rp.framebuffer = fb;
    rp.renderArea.extent = r->extent;
    rp.clearValueCount = 1u;
    rp.pClearValues = &clear;
    vkCmdBeginRenderPass(f->cmd, &rp, VK_SUBPASS_CONTENTS_INLINE);
    vp.x = 0.0f; vp.y = 0.0f;
    vp.width = (float)r->extent.width;
    vp.height = (float)r->extent.height;
    vp.minDepth = 0.0f; vp.maxDepth = 1.0f;
    sc.offset.x = 0; sc.offset.y = 0; sc.extent = r->extent;
    vkCmdSetViewport(f->cmd, 0u, 1u, &vp);
    vkCmdSetScissor(f->cmd, 0u, 1u, &sc);

    spc.screen[0] = (float)r->extent.width;
    spc.screen[1] = (float)r->extent.height;
    spc.window = r->window_opacity;
    spc.pad = 0.0f;
    gpc.screen[0] = spc.screen[0];
    gpc.screen[1] = spc.screen[1];
    gpc.gamma = 1.0f;
    gpc.contrast = 0.0f;
    gpc.window = r->window_opacity;
    gpc.pad = 0.0f;

    /* Optional background image, drawn fullscreen beneath the chrome. When
     * no image is loaded bg_pipe is NULL and this whole block is skipped. */
    if (r->bg_pipe)
    {
        float sw = (float)r->extent.width, sh = (float)r->extent.height;
        float iw = (float)r->bg_w, ih = (float)r->bg_h;
        float sa = sw / sh, ia = iw / ih, s;
        if (r->bg_fit == BG_FIT_STRETCH)
        {
            bgpc.uv_scale[0] = 1.0f; bgpc.uv_scale[1] = 1.0f;
        }
        else if (r->bg_fit == BG_FIT_CONTAIN)
        {
            s = ia > sa ? ia / sa : sa / ia;
            if (ia > sa) { bgpc.uv_scale[0] = 1.0f; bgpc.uv_scale[1] = s; }
            else         { bgpc.uv_scale[0] = s;    bgpc.uv_scale[1] = 1.0f; }
        }
        else /* BG_FIT_COVER */
        {
            s = ia > sa ? sa / ia : ia / sa;
            if (ia > sa) { bgpc.uv_scale[0] = s;    bgpc.uv_scale[1] = 1.0f; }
            else         { bgpc.uv_scale[0] = 1.0f; bgpc.uv_scale[1] = s; }
        }
        bgpc.uv_offset[0] = (1.0f - bgpc.uv_scale[0]) * 0.5f;
        bgpc.uv_offset[1] = (1.0f - bgpc.uv_scale[1]) * 0.5f;
        bgpc.opacity = 1.0f;
        bgpc.dim = r->bg_dim;
        bgpc.vignette = r->bg_vignette;
        bgpc.window = r->window_opacity;
        vkCmdBindPipeline(f->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, r->bg_pipe);
        vkCmdPushConstants(f->cmd, r->bg_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0u, 32u, &bgpc);
        vkCmdBindDescriptorSets(f->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, r->bg_layout,
                                0u, 1u, &r->bg_desc, 0u, NULL);
        vkCmdDraw(f->cmd, 3u, 1u, 0u, 0u);
    }

    if (dl->nsolids)
    {
        VkDeviceSize offset = 0u;
        vkCmdBindPipeline(f->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, r->solid_pipe);
        vkCmdPushConstants(f->cmd, r->solid_layout, VK_SHADER_STAGE_VERTEX_BIT, 0u, 16u, &spc);
        vkCmdBindVertexBuffers(f->cmd, 0u, 1u, &f->solid_buf, &offset);
        vkCmdDraw(f->cmd, dl->nsolids * 6u, 1u, 0u, 0u);
    }
    if (dl->nglyphs)
    {
        VkDeviceSize offset = 0u;
        vkCmdBindPipeline(f->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, r->glyph_pipe);
        vkCmdPushConstants(f->cmd, r->glyph_layout,
                           VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                           0u, 24u, &gpc);
        vkCmdBindDescriptorSets(f->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, r->glyph_layout,
                                0u, 1u, &r->desc, 0u, NULL);
        vkCmdBindVertexBuffers(f->cmd, 0u, 1u, &f->glyph_buf, &offset);
        vkCmdDraw(f->cmd, dl->nglyphs * 6u, 1u, 0u, 0u);
    }
    if (dl->nvfx && f->vfx_buf)
    {
        VkDeviceSize offset = 0u;
        vkCmdBindPipeline(f->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, r->vfx_pipe);
        vkCmdPushConstants(f->cmd, r->vfx_layout,
                           VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                           0u, 16u, &spc);
        vkCmdBindVertexBuffers(f->cmd, 0u, 1u, &f->vfx_buf, &offset);
        vkCmdDraw(f->cmd, dl->nvfx * 6u, 1u, 0u, 0u);
    }
    /* Overlay pass: its vertices live after the base layer in the same two
     * rings, so draw them as a separate batch with a first-vertex offset. This
     * is what keeps the picker/search panel above the editor text instead of
     * underneath it. */
    if (dl->nov_solids)
    {
        VkDeviceSize off = (VkDeviceSize)dl->nsolids * 6u * sizeof(SolidVert);
        vkCmdBindPipeline(f->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, r->solid_pipe);
        vkCmdPushConstants(f->cmd, r->solid_layout, VK_SHADER_STAGE_VERTEX_BIT, 0u, 16u, &spc);
        vkCmdBindVertexBuffers(f->cmd, 0u, 1u, &f->solid_buf, &off);
        vkCmdDraw(f->cmd, dl->nov_solids * 6u, 1u, 0u, 0u);
    }
    if (dl->nov_glyphs)
    {
        VkDeviceSize off = (VkDeviceSize)dl->nglyphs * 6u * sizeof(GlyphVert);
        vkCmdBindPipeline(f->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, r->glyph_pipe);
        vkCmdPushConstants(f->cmd, r->glyph_layout,
                           VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                           0u, 24u, &gpc);
        vkCmdBindDescriptorSets(f->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, r->glyph_layout,
                                0u, 1u, &r->desc, 0u, NULL);
        vkCmdBindVertexBuffers(f->cmd, 0u, 1u, &f->glyph_buf, &off);
        vkCmdDraw(f->cmd, dl->nov_glyphs * 6u, 1u, 0u, 0u);
    }
    vkCmdEndRenderPass(f->cmd);

    memset(&bar, 0, sizeof bar);
    bar.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    bar.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    bar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bar.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    bar.subresourceRange.levelCount = 1u;
    bar.subresourceRange.layerCount = 1u;
    bar.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    if (r->headless)
    {
        bar.image = r->target;
        bar.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        bar.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        vkCmdPipelineBarrier(f->cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 0u, NULL, 0u, NULL, 1u, &bar);
        memset(&copy, 0, sizeof copy);
        copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        copy.imageSubresource.layerCount = 1u;
        copy.imageExtent.width = r->extent.width;
        copy.imageExtent.height = r->extent.height;
        copy.imageExtent.depth = 1u;
        vkCmdCopyImageToBuffer(f->cmd, r->target, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               r->readback, 1u, &copy);
    }
    else
    {
        bar.image = r->images[image_index];
        bar.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        bar.dstAccessMask = 0u;
        vkCmdPipelineBarrier(f->cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                             VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0u, 0u, NULL, 0u, NULL, 1u, &bar);
    }
    if (vkEndCommandBuffer(f->cmd) != VK_SUCCESS) return false;

    memset(&si, 0, sizeof si);
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1u;
    si.pCommandBuffers = &f->cmd;
    if (!r->headless)
    {
        si.waitSemaphoreCount = 1u;
        si.pWaitSemaphores = &f->acquire;
        si.pWaitDstStageMask = &wait_stage;
        si.signalSemaphoreCount = 1u;
        si.pSignalSemaphores = &r->finished[image_index];
    }
    vkResetFences(r->dev, 1u, &f->fence);
    if (vkQueueSubmit(r->queue, 1u, &si, f->fence) != VK_SUCCESS) return false;

    if (r->headless)
    {
        vkWaitForFences(r->dev, 1u, &f->fence, VK_TRUE, UINT64_MAX);
    }
    else
    {
        memset(&pi, 0, sizeof pi);
        pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
        pi.waitSemaphoreCount = 1u;
        pi.pWaitSemaphores = &r->finished[image_index];
        pi.swapchainCount = 1u;
        pi.pSwapchains = &r->swapchain;
        pi.pImageIndices = &image_index;
        res = vkQueuePresentKHR(r->queue, &pi);
        if (res == VK_ERROR_OUT_OF_DATE_KHR || res == VK_SUBOPTIMAL_KHR)
            vk_render_resize(r, r->extent.width, r->extent.height);
        else if (res != VK_SUCCESS)
            return false;
    }
    if (!r->first_frame_trimmed)
    {
        quill_trim_allocator();
        r->first_frame_trimmed = true;
    }
    r->frame_index = (r->frame_index + 1u) % QUILL_FRAMES;
    return true;
}

bool vk_render_screenshot(VkRenderer* r, const char* path)
{
    uint32_t y;
    uint8_t* pixels;
    int ok;
    if (!r || !r->headless || !r->readback_map) return false;
    pixels = (uint8_t*)MU_MALLOC((size_t)r->extent.width * r->extent.height * 4u);
    if (!pixels) return false;
    for (y = 0u; y < r->extent.height; ++y)
    {
        const uint8_t* src = (const uint8_t*)r->readback_map + (size_t)y * r->extent.width * 4u;
        uint8_t* dst = pixels + (size_t)y * r->extent.width * 4u;
        uint32_t x;
        for (x = 0u; x < r->extent.width; ++x)
        {
            dst[x * 4u + 0u] = src[x * 4u + 2u];
            dst[x * 4u + 1u] = src[x * 4u + 1u];
            dst[x * 4u + 2u] = src[x * 4u + 0u];
            dst[x * 4u + 3u] = src[x * 4u + 3u];
        }
    }
    ok = stbi_write_png(path, (int)r->extent.width, (int)r->extent.height, 4, pixels,
                        (int)(r->extent.width * 4u));
    MU_FREE(pixels);
    return ok != 0;
}

uint32_t vk_render_width(const VkRenderer* r) { return r->extent.width; }
float vk_render_window_opacity(const VkRenderer* r) { return r ? r->window_opacity : 1.0f; }
uint32_t vk_render_height(const VkRenderer* r) { return r->extent.height; }
const char* vk_render_device_name(const VkRenderer* r) { return r->device_name; }
static const char* src_name(PickerSource s)
{
    switch (s)
    {
    case PSRC_FILES: return "Files";
    case PSRC_BUFFERS: return "Buffers";
    case PSRC_GREP: return "Live Grep";
    case PSRC_SYMBOLS: return "Symbols";
    case PSRC_PROJECT_SYMBOLS: return "Project Symbols";
    case PSRC_RECENT: return "Recent";
    case PSRC_COMMANDS: return "Commands";
    case PSRC_KEYMAPS: return "Keymaps";
    case PSRC_HELP: return "Help";
    default: return "Picker";
    }
}

static int lower_ch(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }

static bool ci_contains(const char* hay, const char* needle)
{
    size_t n = strlen(needle), i, j;
    if (n == 0u) return true;
    for (i = 0u; hay[i]; ++i)
    {
        for (j = 0u; j < n && hay[i + j]; ++j)
            if (lower_ch((unsigned char)hay[i + j]) != lower_ch((unsigned char)needle[j]))
                break;
        if (j == n) return true;
    }
    return false;
}

int picker_fuzzy_score(const char* query, const char* text)
{
    int score = 0, streak = 0;
    uint32_t qi = 0, ti = 0, qn = (uint32_t)strlen(query);
    if (qn == 0u) return 0;
    while (text[ti] && qi < qn)
    {
        int a = lower_ch((unsigned char)query[qi]);
        int b = lower_ch((unsigned char)text[ti]);
        if (a == b)
        {
            streak++;
            score += 4 + streak * 2;
            if (ti == 0u || text[ti - 1u] == '/' || text[ti - 1u] == '_' || text[ti - 1u] == '-')
                score += 8;
            if (query[qi] == text[ti]) score += 1;
            qi++;
        }
        else
            streak = 0;
        ti++;
    }
    if (qi < qn) return -1;
    score -= (int)ti / 8;
    return score;
}

static int item_cmp(const void* a, const void* b)
{
    const PickerItem* x = (const PickerItem*)a;
    const PickerItem* y = (const PickerItem*)b;
    if (x->score != y->score) return y->score - x->score;
    return strcmp(x->label, y->label);
}

static void add_item(PickerItem* items, uint32_t* n, uint32_t cap,
                     const char* label, const char* path, uint32_t line,
                     uint32_t offset, uint8_t kind, int score)
{
    PickerItem* it;
    if (*n >= cap) return;
    it = &items[(*n)++];
    memset(it, 0, sizeof *it);
    { size_t l = strlen(label); if (l >= sizeof it->label) l = sizeof it->label - 1u; memcpy(it->label, label, l); it->label[l] = 0; }
    { const char* pp = path ? path : ""; size_t l = strlen(pp); if (l >= sizeof it->path) l = sizeof it->path - 1u; memcpy(it->path, pp, l); it->path[l] = 0; }
    it->line = line;
    it->offset = offset;
    it->kind = kind;
    it->score = score;
}

static bool skip_dir(const char* name)
{
    return strcmp(name, ".") == 0 || strcmp(name, "..") == 0 ||
           strcmp(name, ".git") == 0 || strcmp(name, "build") == 0 ||
           strcmp(name, "node_modules") == 0 || strcmp(name, "third_party") == 0 ||
           strcmp(name, ".cache") == 0 || strcmp(name, "target") == 0;
}

static bool text_ext(const char* name)
{
    const char* dot = strrchr(name, '.');
    if (!dot) return true;
    return strcmp(dot, ".c") == 0 || strcmp(dot, ".h") == 0 || strcmp(dot, ".rs") == 0 ||
           strcmp(dot, ".py") == 0 || strcmp(dot, ".js") == 0 || strcmp(dot, ".json") == 0 ||
           strcmp(dot, ".md") == 0 || strcmp(dot, ".txt") == 0 || strcmp(dot, ".toml") == 0 ||
           strcmp(dot, ".yaml") == 0 || strcmp(dot, ".yml") == 0 || strcmp(dot, ".sh") == 0 ||
           strcmp(dot, ".css") == 0 || strcmp(dot, ".html") == 0 || strcmp(dot, ".glsl") == 0 ||
           strcmp(dot, ".vert") == 0 || strcmp(dot, ".frag") == 0;
}

typedef struct WalkCtx
{
    Picker*  p;
    uint32_t gen;
    char     root[512];
    char     query[256];
} WalkCtx;

static bool walk_cancelled(Picker* p, uint32_t gen)
{
    bool dead;
    pthread_mutex_lock(&p->mu);
    dead = (p->generation != gen);
    pthread_mutex_unlock(&p->mu);
    return dead;
}

static void walk_files(WalkCtx* ctx, const char* rel, uint32_t depth,
                       PickerItem* items, uint32_t* n, uint32_t cap,
                       int mode)
{
    char dirpath[1024];
    DIR* dir;
    struct dirent* ent;
    if (depth > 12u || *n >= cap) return;
    if (rel[0]) snprintf(dirpath, sizeof dirpath, "%s/%s", ctx->root, rel);
    else snprintf(dirpath, sizeof dirpath, "%s", ctx->root);
    dir = opendir(dirpath);
    if (!dir) return;
    while ((ent = readdir(dir)) != NULL)
    {
        char child[1024], full[1536];
        struct stat st;
        if (skip_dir(ent->d_name)) continue;
        if (rel[0]) snprintf(child, sizeof child, "%s/%s", rel, ent->d_name);
        else snprintf(child, sizeof child, "%s", ent->d_name);
        snprintf(full, sizeof full, "%s/%s", ctx->root, child);
        if (stat(full, &st) != 0) continue;
        if (S_ISDIR(st.st_mode))
        {
            walk_files(ctx, child, depth + 1u, items, n, cap, mode);
        }
        else if (S_ISREG(st.st_mode) && text_ext(ent->d_name))
        {
            if (mode == 0)
            {
                int score = picker_fuzzy_score(ctx->query, child);
                if (score >= 0)
                    add_item(items, n, cap, child, child, 0u, 0u, 0u, score);
            }
            else if (mode == 1)
            {
                FILE* f = fopen(full, "r");
                char line[1024];
                uint32_t ln = 0u;
                if (!f) continue;
                while (fgets(line, sizeof line, f) && *n < cap)
                {
                    ln++;
                    if (ctx->query[0] == 0 || ci_contains(line, ctx->query))
                    {
                        char label[768];
                        line[strcspn(line, "\r\n")] = 0;
                        snprintf(label, sizeof label, "%.200s:%u: %.400s", child, ln, line);
                        add_item(items, n, cap, label, child, ln - 1u, 0u, 0u, 0);
                    }
                    if ((ln & 1023u) == 0u && walk_cancelled(ctx->p, ctx->gen))
                    { fclose(f); closedir(dir); return; }
                }
                fclose(f);
            }
            else if (mode == 2)
            {
                Document tmp;
                if (doc_init(&tmp, 64u << 20) && doc_load_file(&tmp, full))
                {
                    QuillSymbol syms[256];
                    uint32_t ns = syntax_symbols(tmp.syntax, &tmp.q, syms, 256u), i;
                    for (i = 0u; i < ns && *n < cap; ++i)
                    {
                        char label[768];
                        snprintf(label, sizeof label, "%.200s:%u: %.120s", child, syms[i].line + 1u, syms[i].name);
                        add_item(items, n, cap, label, child, syms[i].line, syms[i].offset, syms[i].kind,
                                 picker_fuzzy_score(ctx->query, syms[i].name));
                    }
                }
                doc_destroy(&tmp);
            }
        }
        if ((*n & 63u) == 0u && walk_cancelled(ctx->p, ctx->gen))
        { closedir(dir); return; }
        if (*n >= cap) break;
    }
    closedir(dir);
}

static void* picker_worker(void* arg)
{
    Picker* p = (Picker*)arg;
    for (;;)
    {
        PickerSource src;
        uint32_t gen;
        WalkCtx ctx;
        pthread_mutex_lock(&p->mu);
        while (!p->job_pending && p->thread_run)
            pthread_cond_wait(&p->cv, &p->mu);
        if (!p->thread_run)
        {
            pthread_mutex_unlock(&p->mu);
            break;
        }
        p->job_pending = false;
        src = p->job_source;
        gen = p->job_gen;
        snprintf(ctx.query, sizeof ctx.query, "%s", p->job_query);
        pthread_mutex_unlock(&p->mu);

        ctx.p = p;
        ctx.gen = gen;
        snprintf(ctx.root, sizeof ctx.root, "%s", p->root);
        p->job_count = 0u;
        if (src == PSRC_FILES)
            walk_files(&ctx, "", 0u, p->job_items, &p->job_count, QUILL_PICKER_RESULTS, 0);
        else if (src == PSRC_GREP)
            walk_files(&ctx, "", 0u, p->job_items, &p->job_count, QUILL_PICKER_RESULTS, 1);
        else if (src == PSRC_PROJECT_SYMBOLS)
            walk_files(&ctx, "", 0u, p->job_items, &p->job_count, QUILL_PICKER_RESULTS, 2);
        if (src == PSRC_FILES)
            qsort(p->job_items, p->job_count, sizeof p->job_items[0], item_cmp);

        pthread_mutex_lock(&p->mu);
        if (p->generation == gen)
            p->job_done = true;
        pthread_mutex_unlock(&p->mu);
    }
    return NULL;
}

static void start_job(Picker* p, PickerSource src)
{
    pthread_mutex_lock(&p->mu);
    p->generation++;
    p->job_gen = p->generation;
    p->job_source = src;
    snprintf(p->job_query, sizeof p->job_query, "%s", p->query);
    p->job_done = false;
    p->job_pending = true;
    pthread_cond_signal(&p->cv);
    pthread_mutex_unlock(&p->mu);
}

static void filter_static(Picker* p)
{
    uint32_t i;
    p->count = 0u;
    for (i = 0u; i < p->base_count; ++i)
    {
        int score = picker_fuzzy_score(p->query, p->base[i].label);
        if (score >= 0)
        {
            p->items[p->count] = p->base[i];
            p->items[p->count].score = score;
            p->count++;
        }
    }
    if (p->count > 1u)
        qsort(p->items, p->count, sizeof p->items[0], item_cmp);
    if (p->selected >= p->count) p->selected = p->count ? p->count - 1u : 0u;
}

static void build_preview(Picker* p)
{
    const PickerItem* it;
    FILE* f;
    char line[512];
    uint32_t ln = 0u, len = 0u, start, end;
    p->preview[0] = 0;
    if (p->count == 0u) return;
    it = &p->items[p->selected];
    if (it->path[0] == 0) return;
    f = fopen(it->path, "r");
    if (!f) return;
    start = it->line > 10u ? it->line - 10u : 0u;
    end = start + 40u;
    while (fgets(line, sizeof line, f) && ln < end)
    {
        if (ln >= start)
        {
            uint32_t l = (uint32_t)strlen(line);
            if (len + l + 1u >= sizeof p->preview) break;
            memcpy(p->preview + len, line, l);
            len += l;
            p->preview[len++] = '\n';
        }
        ln++;
    }
    p->preview[len] = 0;
    fclose(f);
}

void picker_init(Picker* p, Document* doc, const char* root)
{
    memset(p, 0, sizeof *p);
    p->doc = doc;
    pthread_mutex_init(&p->mu, NULL);
    pthread_cond_init(&p->cv, NULL);
    if (root && root[0]) snprintf(p->root, sizeof p->root, "%s", root);
    else if (!getcwd(p->root, sizeof p->root)) snprintf(p->root, sizeof p->root, ".");
    p->thread_run = true;
    if (pthread_create(&p->thread, NULL, picker_worker, p) == 0)
        p->thread_started = true;
}

void picker_destroy(Picker* p)
{
    if (p->thread_started)
    {
        pthread_mutex_lock(&p->mu);
        p->thread_run = false;
        pthread_cond_signal(&p->cv);
        pthread_mutex_unlock(&p->mu);
        pthread_join(p->thread, NULL);
    }
    pthread_mutex_destroy(&p->mu);
    pthread_cond_destroy(&p->cv);
}

void picker_set_doc(Picker* p, Document* doc) { p->doc = doc; }

void picker_open_items(Picker* p, PickerSource src, const PickerItem* items, uint32_t n)
{
    uint32_t i;
    p->open = true;
    p->accepted = false;
    p->source = src;
    p->query[0] = 0;
    p->query_len = 0u;
    p->selected = 0u;
    p->base_count = n < QUILL_PICKER_RESULTS ? n : QUILL_PICKER_RESULTS;
    for (i = 0u; i < p->base_count; ++i) p->base[i] = items[i];
    filter_static(p);
    build_preview(p);
}

void picker_open(Picker* p, PickerSource src)
{
    p->open = true;
    p->accepted = false;
    p->source = src;
    p->query[0] = 0;
    p->query_len = 0u;
    p->selected = 0u;
    p->count = 0u;
    p->base_count = 0u;
    p->preview[0] = 0;
    if (src == PSRC_FILES || src == PSRC_GREP || src == PSRC_PROJECT_SYMBOLS)
    {
        start_job(p, src);
        return;
    }
    if (src == PSRC_SYMBOLS && p->doc)
    {
        QuillSymbol syms[QUILL_PICKER_RESULTS];
        uint32_t n, i;
        if (p->doc->syntax) syntax_parse(p->doc->syntax, &p->doc->q);
        n = syntax_symbols(p->doc->syntax, &p->doc->q, syms, QUILL_PICKER_RESULTS);
        for (i = 0u; i < n; ++i)
            add_item(p->base, &p->base_count, QUILL_PICKER_RESULTS, syms[i].name,
                     p->doc->path, syms[i].line, syms[i].offset, syms[i].kind, 0);
        filter_static(p);
        build_preview(p);
        return;
    }
    if (src == PSRC_COMMANDS)
    {
        static const char* cmds[] = {
            "Save", "Save and Quit", "Quit", "Toggle Line Numbers", "Dramatic Mode", "Zoom In", "Zoom Out",
            "Find Files", "Buffers", "Next Buffer", "Previous Buffer", "Close Buffer", "Live Grep", "Live Grep Word Under Cursor",
            "Document Symbols",
            "Project Symbols", "Recent Files", "Keymaps", "Help",
            "Cursor VFX: none", "Cursor VFX: railgun", "Cursor VFX: torpedo",
            "Cursor VFX: pixiedust", "Cursor VFX: sonicboom", "Cursor VFX: ripple",
            "Cursor VFX: wireframe", "Cursor VFX: comet", "Cursor VFX: ember",
            "Cursor VFX: aurora", "Cursor VFX: glitch", "Cursor VFX: pulse",
            "Cursor VFX: snow", "Cursor VFX: confetti", "Cursor VFX: spark",
            "Cursor VFX: smoke", "Cursor VFX: shockwave", "Cursor VFX: halo",
            "Editor Opacity: 100%", "Editor Opacity: 90%", "Editor Opacity: 80%",
            "Editor Opacity: 70%", "Editor Opacity: 60%", "Editor Opacity: 50%",
            "Background Image: None",
            "Theme: Reload", "Theme: Default",
            "Terminal: Open", "Terminal: Close"
        };
        uint32_t i;
        for (i = 0u; i < sizeof cmds / sizeof cmds[0]; ++i)
            add_item(p->base, &p->base_count, QUILL_PICKER_RESULTS, cmds[i], "", 0u, i, 0u, 0);
    }
    else if (src == PSRC_KEYMAPS)
    {
        static const char* keys[] = {
            "Space leader", "Space <Space>  recent (top 5)", "Space f  files", "Space b  buffers",
            "Space s w  grep word under cursor", "Space c  commands",
            "Space k  keymaps", "Space h  help",
            "Space t  terminal", "Space w  save", "Space q  quit",
            ":w  save", ":q  quit", ":wq  save and quit",
            "Ctrl-n  add next cursor", "Ctrl-Alt-p  remove cursor", "Alt-click  add cursor",
            "i a o I A O  insert", "v V Ctrl-v  visual", "d c y  operators",
            "p P  put", "u Ctrl-r  undo/redo", ".  repeat", "/ ? n N  search",
            "zz zt zb  scroll", "gc  comment", ">> <<  indent", "Space m v  cycle cursor VFX",
            "Space t  terminal", "Ctrl-:  open/close terminal", "Ctrl-\\ Ctrl-n  leave terminal", "Shift-PgUp/PgDn  terminal scroll"
        };
        uint32_t i;
        for (i = 0u; i < sizeof keys / sizeof keys[0]; ++i)
            add_item(p->base, &p->base_count, QUILL_PICKER_RESULTS, keys[i], "", 0u, 0u, 0u, 0);
    }
    else if (src == PSRC_HELP)
    {
        static const char* help[] = {
            "Quill modal editor", "Normal mode is the default.", "Press i to insert, Esc to return.",
            "Operators combine with motions: dw, d$, dd, yw, yy.", "Text objects: iw, aw, i\", a(, ip.",
            "Registers: \"ayy yanks into a, \"ap puts.", "Multicursor: Ctrl-n adds next occurrence.",
            "Picker: Space f files, Space s w grep word under cursor.",
            "Motion is configurable in quill.conf."
        };
        uint32_t i;
        for (i = 0u; i < sizeof help / sizeof help[0]; ++i)
            add_item(p->base, &p->base_count, QUILL_PICKER_RESULTS, help[i], "", 0u, 0u, 0u, 0);
    }
    filter_static(p);
    build_preview(p);
}

/* Opens a query-driven source with the prompt already filled in. Used by
 * Space s w to grep the word under the cursor: the picker comes up on real
 * hits instead of an empty prompt, and editing the query narrows it further
 * through the usual query_changed() path. */
void picker_open_query(Picker* p, PickerSource src, const char* query)
{
    size_t len;
    picker_open(p, src);
    if (!query || !query[0]) return;
    len = strlen(query);
    if (len >= sizeof p->query) len = sizeof p->query - 1u;
    memcpy(p->query, query, len);
    p->query[len] = 0;
    p->query_len = (uint32_t)len;
    /* picker_open() already launched a job for the empty query. Bumping the
     * generation through start_job() cancels that one and re-walks with the
     * seed, so no stale "match everything" result can land later. */
    if (src == PSRC_FILES || src == PSRC_GREP || src == PSRC_PROJECT_SYMBOLS)
        start_job(p, src);
    else
    {
        filter_static(p);
        build_preview(p);
    }
}

void picker_close(Picker* p)
{
    if (!p) return;
    p->open = false;
    pthread_mutex_lock(&p->mu);
    p->generation++;
    p->job_pending = false;
    pthread_mutex_unlock(&p->mu);
}

/* Returns the index of the item at screen coordinates (x, y), or -1 if outside
 * the list. Used by mouse clicks to select and close the picker. */
int picker_hit_test(const Picker* p, uint32_t width, uint32_t height,
                    float font_line_height, float x, float y)
{
    float w, h, px, py, rowh, pad, list_w;
    uint32_t maxrows, start, end, i;
    if (!p->open || p->count == 0u) return -1;
    w = (float)width * 0.86f;
    h = (float)height * 0.82f;
    if (w > 1100.0f) w = 1100.0f;
    if (h > 720.0f) h = 720.0f;
    px = ((float)width - w) * 0.5f;
    py = ((float)height - h) * 0.5f;
    pad = 10.0f;
    rowh = font_line_height + 4.0f;
    list_w = w * 0.55f;
    if (x < px || x > px + list_w || y < py || y > py + h) return -1;
    maxrows = (uint32_t)((h - 2.0f * pad - font_line_height - 10.0f) / rowh);
    if (maxrows == 0u) maxrows = 1u;
    start = p->selected > maxrows / 2u ? p->selected - maxrows / 2u : 0u;
    end = start + maxrows;
    if (end > p->count) end = p->count;
    for (i = start; i < end; ++i)
    {
        float ry = py + pad + font_line_height + 10.0f + (float)(i - start) * rowh;
        if (y >= ry && y < ry + rowh) return (int)i;
    }
    return -1;
}

void picker_poll(Picker* p)
{
    pthread_mutex_lock(&p->mu);
    if (p->job_done && p->job_gen == p->generation)
    {
        memcpy(p->items, p->job_items, p->job_count * sizeof p->items[0]);
        p->count = p->job_count;
        p->job_done = false;
        if (p->selected >= p->count) p->selected = p->count ? p->count - 1u : 0u;
        pthread_mutex_unlock(&p->mu);
        build_preview(p);
        return;
    }
    pthread_mutex_unlock(&p->mu);
}

const PickerItem* picker_selected(const Picker* p)
{
    if (!p->open || p->count == 0u) return NULL;
    return &p->items[p->selected < p->count ? p->selected : 0u];
}

static void query_changed(Picker* p)
{
    p->selected = 0u;
    if (p->source == PSRC_FILES || p->source == PSRC_GREP || p->source == PSRC_PROJECT_SYMBOLS)
        start_job(p, p->source);
    else
    {
        filter_static(p);
        build_preview(p);
    }
}

void picker_char(Picker* p, unsigned int cp)
{
    char utf8[4];
    uint32_t n = 0u;
    if (!p->open) return;
    if (cp < 0x80u) utf8[n++] = (char)cp;
    else if (cp < 0x800u) { utf8[n++] = (char)(0xC0u | (cp >> 6)); utf8[n++] = (char)(0x80u | (cp & 63)); }
    else if (cp < 0x10000u) { utf8[n++] = (char)(0xE0u | (cp >> 12)); utf8[n++] = (char)(0x80u | ((cp >> 6) & 63)); utf8[n++] = (char)(0x80u | (cp & 63)); }
    else { utf8[n++] = (char)(0xF0u | (cp >> 18)); utf8[n++] = (char)(0x80u | ((cp >> 12) & 63)); utf8[n++] = (char)(0x80u | ((cp >> 6) & 63)); utf8[n++] = (char)(0x80u | (cp & 63)); }
    if (p->query_len + n >= sizeof p->query) return;
    memcpy(p->query + p->query_len, utf8, n);
    p->query_len += n;
    p->query[p->query_len] = 0;
    query_changed(p);
}

/* Vim-style shorthands typed into the `:` command palette. Exact matches run
 * the command directly, so `:w` saves instead of selecting whatever fuzzy
 * match happens to be first. */
static const char* ex_alias(const char* q)
{
    if (strcmp(q, "w") == 0 || strcmp(q, "write") == 0 || strcmp(q, "w!") == 0)
        return "Save";
    if (strcmp(q, "q") == 0 || strcmp(q, "quit") == 0 || strcmp(q, "q!") == 0)
        return "Quit";
    if (strcmp(q, "wq") == 0 || strcmp(q, "x") == 0 || strcmp(q, "xit") == 0)
        return "Save and Quit";
    if (strcmp(q, "b") == 0 || strcmp(q, "buffers") == 0 || strcmp(q, "ls") == 0)
        return "Buffers";
    if (strcmp(q, "bn") == 0 || strcmp(q, "bnext") == 0)
        return "Next Buffer";
    if (strcmp(q, "bp") == 0 || strcmp(q, "bprev") == 0 || strcmp(q, "bprevious") == 0)
        return "Previous Buffer";
    if (strcmp(q, "bd") == 0 || strcmp(q, "bdelete") == 0)
        return "Close Buffer";
    return NULL;
}

bool picker_key(Picker* p, int key, int mods)
{
    bool ctrl = (mods & GLFW_MOD_CONTROL) != 0;
    if (!p->open) return false;
    if (key == GLFW_KEY_ESCAPE)
    {
        picker_close(p);
        return true;
    }
    if (key == GLFW_KEY_ENTER || key == GLFW_KEY_KP_ENTER)
    {
        const char* alias = p->source == PSRC_COMMANDS ? ex_alias(p->query) : NULL;
        if (alias)
        {
            snprintf(p->result.label, sizeof p->result.label, "%s", alias);
            p->result.path[0] = 0;
            p->result.line = 0u;
            p->result.offset = 0u;
            p->result.score = 0;
            p->result.kind = 0u;
            p->accepted = true;
            p->open = false;
            return true;
        }
        if (p->count > 0u)
        {
            p->result = p->items[p->selected];
            p->accepted = true;
        }
        p->open = false;
        return true;
    }
    if (key == GLFW_KEY_UP || (ctrl && key == GLFW_KEY_P))
    {
        if (p->selected > 0u) p->selected--;
        build_preview(p);
        return true;
    }
    if (key == GLFW_KEY_DOWN || (ctrl && key == GLFW_KEY_N) || key == GLFW_KEY_TAB)
    {
        if (p->selected + 1u < p->count) p->selected++;
        build_preview(p);
        return true;
    }
    if (key == GLFW_KEY_BACKSPACE)
    {
        if (p->query_len > 0u)
        {
            p->query_len--;
            while (p->query_len > 0u && (p->query[p->query_len] & 0xC0) == 0x80)
                p->query_len--;
            p->query[p->query_len] = 0;
            query_changed(p);
        }
        return true;
    }
    return true; /* consume all other keys while open */
}

void picker_render(const Picker* p, FontSystem* fs, DrawList* dl, uint32_t width, uint32_t height,
                   float editor_opacity)
{
    float panel[4], border[4], fg[4], dim[4], selbg[4], accent[4];
    float w, h, x, y, lh, pad, rowh, list_w, prev_x;
    uint32_t i, maxrows, start, end;
    char header[320];
    if (!p->open) return;
    /* The picker is a modal surface: it always renders opaque, independent of
     * the editor chrome opacity, so text stays legible over a background
     * image or a translucent editor. */
    (void)editor_opacity;
    /* Surface colours. `status_bg` is the bare background in Noir (0x000000),
     * so a panel painted with it is invisible against the editor regardless of
     * layering: there is no edge, only the scrim. Use `gutter_bg` for the panel
     * and `gutter_fg` for rules so the surface reads as a distinct plane.
     * Both are opaque, and `selection` is forced opaque here: an alpha of 0x66
     * (40%) over a dark panel leaves the selected row almost indistinguishable
     * from the rows around it, which is what made the list hard to scan. */
    quill_color_linear(QUILL_THEME.gutter_bg, panel);
    quill_color_linear(QUILL_THEME.gutter_fg, border);
    quill_color_linear(QUILL_THEME.fg, fg);
    quill_color_linear(QUILL_THEME.gutter_fg, dim);
    quill_color_linear(QUILL_THEME.selection, selbg);
    quill_color_linear(QUILL_THEME.accent, accent);
    panel[3] = 1.0f;
    border[3] = 0.75f;
    selbg[3] = 1.0f;
    /* Lift the selected row above the panel surface; with selection at 0x303030
     * opaque the contrast against gutter_bg 0x121212 is only ~1.3:1, too flat
     * to find at a glance, so blend it toward the foreground. */
    selbg[0] = selbg[0] * 0.55f + fg[0] * 0.45f * 0.18f;
    selbg[1] = selbg[1] * 0.55f + fg[1] * 0.45f * 0.18f;
    selbg[2] = selbg[2] * 0.55f + fg[2] * 0.45f * 0.18f;
    lh = font_line_height(fs);
    pad = 10.0f;
    w = (float)width * 0.86f;
    h = (float)height * 0.82f;
    if (w > 1100.0f) w = 1100.0f;
    if (h > 720.0f) h = 720.0f;
    x = ((float)width - w) * 0.5f;
    y = ((float)height - h) * 0.5f;
    frame_rect(dl, 0.0f, 0.0f, (float)width, (float)height, (float[4]){0.0f,0.0f,0.0f,0.45f});
    frame_rect_rounded(dl, x, y, w, h, panel, 10.0f);
    /* Inset accent rule so it follows the rounded top edge instead of
     * sticking out past the corners. */
    frame_rect_rounded(dl, x + 10.0f, y + 1.0f, w - 20.0f, 2.0f, accent, 1.0f);
    rowh = lh + 4.0f;
    snprintf(header, sizeof header, "%s  > %s", src_name(p->source), p->query);
    frame_text(fs, dl, header, (uint32_t)strlen(header), x + pad, y + pad + font_baseline(fs), fg, x + w - pad);
    frame_rect(dl, x + pad, y + pad + lh + 4.0f, w - 2.0f * pad, 1.0f, border);
    list_w = w * 0.55f;
    prev_x = x + list_w + pad;
    maxrows = (uint32_t)((h - 2.0f * pad - lh - 10.0f) / rowh);
    if (maxrows == 0u) maxrows = 1u;
    start = p->selected > maxrows / 2u ? p->selected - maxrows / 2u : 0u;
    end = start + maxrows;
    if (end > p->count) end = p->count;
    for (i = start; i < end; ++i)
    {
        float ry = y + pad + lh + 10.0f + (float)(i - start) * rowh;
        if (i == p->selected)
            frame_rect_rounded(dl, x + pad * 0.5f, ry, list_w - pad, rowh, selbg, 4.0f);
        frame_text(fs, dl, p->items[i].label, (uint32_t)strlen(p->items[i].label),
                   x + pad, ry + font_baseline(fs) + 2.0f,
                   i == p->selected ? accent : fg, x + list_w - pad);
    }
    if (p->preview[0])
    {
        char line[512];
        uint32_t pos = 0u, row = 0u;
        frame_rect(dl, prev_x - pad * 0.5f, y + pad + lh + 6.0f, 1.0f, h - 2.0f * pad - lh - 12.0f, border);
        while (p->preview[pos] && row < maxrows)
        {
            uint32_t l = 0u;
            while (p->preview[pos + l] && p->preview[pos + l] != '\n' && l < sizeof line - 1u) l++;
            memcpy(line, p->preview + pos, l);
            line[l] = 0;
            frame_text(fs, dl, line, l, prev_x, y + pad + lh + 10.0f + (float)row * rowh + font_baseline(fs),
                       dim, x + w - pad);
            pos += l;
            if (p->preview[pos] == '\n') pos++;
            row++;
        }
    }
}
#include <unistd.h>
#include <sys/stat.h>
#include <limits.h>

/* Expand a leading ~/ against $HOME. Load/save-time only. */
static void expand_session_home(const char* in, char* out, size_t outsz)
{
    if (in[0] == '~' && (in[1] == '/' || in[1] == 0))
    {
        const char* home = getenv("HOME");
        if (home && home[0])
        {
            snprintf(out, outsz, "%s%s", home, in + 1);
            return;
        }
    }
    snprintf(out, outsz, "%s", in);
}

static void mkdir_parents(const char* path)
{
    char tmp[1024];
    char* p;
    snprintf(tmp, sizeof tmp, "%s", path);
    for (p = tmp + 1; *p; ++p)
    {
        if (*p == '/')
        {
            *p = 0;
            mkdir(tmp, 0755);
            *p = '/';
        }
    }
}

/* Absolute path for a buffer, falling back to the stored path. */
static void abs_path(const char* in, char* out, size_t outsz)
{
    char resolved[PATH_MAX];
    if (in[0] && realpath(in, resolved))
        snprintf(out, outsz, "%s", resolved);
    else
        snprintf(out, outsz, "%s", in);
}

bool session_save(const char* path, const BufferManager* bm)
{
    char expanded[1024];
    char current[PATH_MAX];
    FILE* f;
    uint32_t i;
    if (!path || !path[0] || !bm) return false;
    expand_session_home(path, expanded, sizeof expanded);
    mkdir_parents(expanded);
    f = fopen(expanded, "w");
    if (!f) return false;

    current[0] = 0;
    if (bm->count > 0u && bm->current < bm->count && bm->docs[bm->current])
        abs_path(bm->docs[bm->current]->path, current, sizeof current);

    fprintf(f, "quill-session 1\n");
    fprintf(f, "current %s\n", current);
    for (i = 0u; i < bm->count; ++i)
    {
        const Document* d = bm->docs[i];
        char full[PATH_MAX];
        if (!d || !d->path[0]) continue; /* skip unnamed buffers */
        abs_path(d->path, full, sizeof full);
        fprintf(f, "begin\n");
        fprintf(f, "path %s\n", full);
        fprintf(f, "cursor %u\n", d->cursor);
        fprintf(f, "anchor %u\n", d->anchor);
        fprintf(f, "top %.6f\n", (double)d->view_top);
        fprintf(f, "scrollx %.6f\n", (double)d->scroll_x);
        fprintf(f, "end\n");
    }
    fclose(f);
    return true;
}

uint32_t session_load(const char* path, BufferManager* bm)
{
    char expanded[1024];
    char line[1200];
    char current[PATH_MAX];
    char e_path[PATH_MAX];
    uint32_t e_cursor = 0u, e_anchor = 0u, count = 0u, i;
    float e_top = 0.0f, e_scrollx = 0.0f;
    bool in = false;
    FILE* f;
    if (!path || !path[0] || !bm) return 0u;
    expand_session_home(path, expanded, sizeof expanded);
    f = fopen(expanded, "r");
    if (!f) return 0u;
    if (!fgets(line, sizeof line, f) || strncmp(line, "quill-session 1", 15u) != 0)
    {
        fclose(f);
        return 0u;
    }
    current[0] = 0;
    while (fgets(line, sizeof line, f))
    {
        char* nl = strchr(line, '\n');
        if (nl) *nl = 0;
        if (strncmp(line, "current ", 8u) == 0)
        {
            snprintf(current, sizeof current, "%s", line + 8u);
        }
        else if (strcmp(line, "begin") == 0)
        {
            in = true;
            e_path[0] = 0; e_cursor = 0u; e_anchor = 0u; e_top = 0.0f; e_scrollx = 0.0f;
        }
        else if (strncmp(line, "path ", 5u) == 0)
        {
            snprintf(e_path, sizeof e_path, "%s", line + 5u);
        }
        else if (strncmp(line, "cursor ", 7u) == 0) e_cursor = (uint32_t)strtoul(line + 7u, NULL, 10);
        else if (strncmp(line, "anchor ", 7u) == 0) e_anchor = (uint32_t)strtoul(line + 7u, NULL, 10);
        else if (strncmp(line, "top ", 4u) == 0) e_top = (float)strtod(line + 4u, NULL);
        else if (strncmp(line, "scrollx ", 8u) == 0) e_scrollx = (float)strtod(line + 8u, NULL);
        else if (strcmp(line, "end") == 0 && in)
        {
            Document* d;
            in = false;
            if (!e_path[0] || access(e_path, F_OK) != 0) continue; /* gone */
            if (bm->count >= QUILL_MAX_BUFFERS) break;
            d = bm_open(bm, e_path);
            if (!d) continue;
            d->cursor = e_cursor < d->q.text_len ? e_cursor : d->q.text_len;
            d->anchor = e_anchor < d->q.text_len ? e_anchor : d->q.text_len;
            d->view_top = e_top > 0.0f ? e_top : 0.0f;
            d->scroll_x = e_scrollx > 0.0f ? e_scrollx : 0.0f;
            count++;
        }
    }
    fclose(f);

    if (count > 0u)
    {
        bm->current = 0u;
        if (current[0])
            for (i = 0u; i < bm->count; ++i)
                if (strcmp(bm->docs[i]->path, current) == 0) { bm->current = i; break; }
    }
    return count;
}

#include <vterm.h>
#include <vterm_keycodes.h>
#include <GLFW/glfw3.h>

#include <pty.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <math.h>

#define TERM_MAX_COLS    512u
#define TERM_MAX_ROWS    256u
#define TERM_SCROLLBACK  2000u
#define TERM_READ_CHUNK  65536u
#define TERM_READ_BUDGET 16u   /* max chunks drained per poll, keeps UI responsive */

/* Per-cell attributes we actually render. */
#define TERM_ATTR_BOLD      1u
#define TERM_ATTR_UNDERLINE 2u
#define TERM_ATTR_REVERSE   4u
#define TERM_ATTR_STRIKE    8u

/* One screen cell. AoS: the renderer reads every field per cell, so keeping
 * them together is cache-friendly. Colors are 0xRRGGBB (alpha added at draw). */
typedef struct TermCell
{
    uint32_t cp;      /* codepoint; 0 or UINT32_MAX = blank */
    uint32_t fg, bg;
    uint8_t  attrs;
    uint8_t  width;   /* 1, 2 (wide), or 0 (continuation of a wide char) */
    uint16_t pad;
} TermCell;

struct Terminal
{
    VTerm*       vt;
    VTermScreen* screen;
    VTermState*  state;
    int          master_fd;
    pid_t        pid;
    uint32_t     cols, rows;

    TermCell*    grid;        /* rows*cols, refreshed from libvterm on damage */
    TermCell*    scrollback;  /* TERM_SCROLLBACK*cols ring */
    uint32_t     sb_head, sb_count;
    uint32_t     scroll_offset; /* 0 = live; >0 = lines scrolled into history */
    uint32_t     sel_anchor, sel_cursor; /* inclusive viewport cells: row*cols+col */
    bool         selection_active;
    bool         altscreen;
    int          mouse;

    int          cursor_row, cursor_col;
    bool         cursor_visible;
    bool         damaged;
    bool         exited;
    bool         title_changed;
    char         title[256];
    uint32_t     title_len;
    uint32_t     default_fg, default_bg;
};

/* ---- color helpers ------------------------------------------------------ */

static uint32_t rgb_of(uint32_t rgba) { return rgba >> 8; } /* 0xRRGGBBAA -> 0xRRGGBB */
/* Grid colors are 0xRRGGBB; quill_color_linear wants 0xRRGGBBAA (alpha low). */
#define TERM_RGBA(rgb) ((((uint32_t)(rgb)) << 8) | 0xFFu)

static uint32_t vcolor_to_rgb(Terminal* t, VTermColor c)
{
    vterm_screen_convert_color_to_rgb(t->screen, &c);
    return ((uint32_t)c.rgb.red << 16) | ((uint32_t)c.rgb.green << 8) | (uint32_t)c.rgb.blue;
}

static void convert_cell(Terminal* t, const VTermScreenCell* sc, TermCell* dc)
{
    uint32_t fg, bg;
    dc->cp = sc->chars[0];
    dc->width = (uint8_t)sc->width;
    fg = vcolor_to_rgb(t, sc->fg);
    bg = vcolor_to_rgb(t, sc->bg);
    dc->attrs = 0u;
    if (sc->attrs.bold)      dc->attrs |= TERM_ATTR_BOLD;
    if (sc->attrs.underline) dc->attrs |= TERM_ATTR_UNDERLINE;
    if (sc->attrs.strike)    dc->attrs |= TERM_ATTR_STRIKE;
    if (sc->attrs.reverse)
    {
        uint32_t tmp = fg; fg = bg; bg = tmp;
        dc->attrs |= TERM_ATTR_REVERSE;
    }
    dc->fg = fg;
    dc->bg = bg;
    dc->pad = 0u;
}

/* ---- libvterm callbacks ------------------------------------------------- */

static int cb_damage(VTermRect rect, void* user)
{
    Terminal* t = (Terminal*)user;
    (void)rect;
    t->damaged = true;
    return 1;
}

static int cb_movecursor(VTermPos pos, VTermPos oldpos, int visible, void* user)
{
    Terminal* t = (Terminal*)user;
    (void)oldpos;
    t->cursor_row = pos.row;
    t->cursor_col = pos.col;
    t->cursor_visible = visible != 0;
    t->damaged = true;
    return 1;
}

static int cb_settermprop(VTermProp prop, VTermValue* val, void* user)
{
    Terminal* t = (Terminal*)user;
    if (prop == VTERM_PROP_TITLE)
    {
        if (val->string.initial) t->title_len = 0u;
        if (t->title_len + val->string.len < sizeof t->title)
        {
            memcpy(t->title + t->title_len, val->string.str, val->string.len);
            t->title_len += (uint32_t)val->string.len;
        }
        t->title[t->title_len] = 0;
        t->title_changed = true;
    }
    else if (prop == VTERM_PROP_CURSORVISIBLE)
    {
        t->cursor_visible = val->boolean != 0;
        t->damaged = true;
    }
    else if (prop == VTERM_PROP_ALTSCREEN)
    {
        t->altscreen = val->boolean != 0;
        if (t->altscreen) t->scroll_offset = 0u;
        t->damaged = true;
    }
    else if (prop == VTERM_PROP_MOUSE)
    {
        t->mouse = val->number;
    }
    return 1;
}

static int cb_bell(void* user) { (void)user; return 1; }

static int cb_resize(int rows, int cols, void* user)
{
    (void)rows; (void)cols; (void)user;
    return 1; /* grid is (re)allocated by terminal_resize, not here */
}

static int cb_sb_pushline(int cols, const VTermScreenCell* cells, void* user)
{
    Terminal* t = (Terminal*)user;
    TermCell* dst;
    int c;
    if ((uint32_t)cols != t->cols) return 0;
    dst = t->scrollback + (size_t)t->sb_head * t->cols;
    for (c = 0; c < cols; ++c) convert_cell(t, &cells[c], &dst[c]);
    t->sb_head = (t->sb_head + 1u) % TERM_SCROLLBACK;
    if (t->sb_count < TERM_SCROLLBACK) t->sb_count++;
    if (t->scroll_offset > 0u && t->scroll_offset < t->sb_count) t->scroll_offset++;
    return 1;
}

static int cb_sb_popline(int cols, VTermScreenCell* cells, void* user)
{
    Terminal* t = (Terminal*)user;
    int c;
    if (t->sb_count == 0u || (uint32_t)cols != t->cols) return 0;
    t->sb_head = (t->sb_head + TERM_SCROLLBACK - 1u) % TERM_SCROLLBACK;
    t->sb_count--;
    {
        const TermCell* src = t->scrollback + (size_t)t->sb_head * t->cols;
        for (c = 0; c < cols; ++c)
        {
            memset(&cells[c], 0, sizeof cells[c]);
            cells[c].chars[0] = src[c].cp;
            cells[c].width = (char)src[c].width;
            vterm_color_rgb(&cells[c].fg, (uint8_t)(src[c].fg >> 16), (uint8_t)(src[c].fg >> 8), (uint8_t)src[c].fg);
            vterm_color_rgb(&cells[c].bg, (uint8_t)(src[c].bg >> 16), (uint8_t)(src[c].bg >> 8), (uint8_t)src[c].bg);
        }
    }
    if (t->scroll_offset > t->sb_count) t->scroll_offset = t->sb_count;
    return 1;
}

static int cb_sb_clear(void* user)
{
    Terminal* t = (Terminal*)user;
    t->sb_head = 0u; t->sb_count = 0u; t->scroll_offset = 0u;
    return 1;
}

static const VTermScreenCallbacks SCREEN_CBS = {
    .damage      = cb_damage,
    .moverect    = NULL,
    .movecursor  = cb_movecursor,
    .settermprop = cb_settermprop,
    .bell        = cb_bell,
    .resize      = cb_resize,
    .sb_pushline = cb_sb_pushline,
    .sb_popline  = cb_sb_popline,
    .sb_clear    = cb_sb_clear,
};

/* libvterm -> PTY (keyboard echo, device responses). */
static void cb_output(const char* bytes, size_t len, void* user)
{
    Terminal* t = (Terminal*)user;
    size_t off = 0u;
    while (off < len)
    {
        ssize_t n = write(t->master_fd, bytes + off, len - off);
        if (n > 0) { off += (size_t)n; continue; }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        break;
    }
}

/* ---- palette / theme ---------------------------------------------------- */

static const uint32_t ANSI_16[16] = {
    0x000000u, 0xCD0000u, 0x00CD00u, 0xCDCD00u, 0x0000EEu, 0xCD00CDu, 0x00CDCDu, 0xE5E5E5u,
    0x7F7F7Fu, 0xFF0000u, 0x00FF00u, 0xFFFF00u, 0x5C5CFFu, 0xFF00FFu, 0x00FFFFu, 0xFFFFFFu,
};

static void apply_theme_colors(Terminal* t)
{
    VTermColor fg, bg;
    int i;
    t->default_fg = rgb_of(QUILL_THEME.fg);
    t->default_bg = rgb_of(QUILL_THEME.bg);
    vterm_color_rgb(&fg, (uint8_t)(t->default_fg >> 16), (uint8_t)(t->default_fg >> 8), (uint8_t)t->default_fg);
    vterm_color_rgb(&bg, (uint8_t)(t->default_bg >> 16), (uint8_t)(t->default_bg >> 8), (uint8_t)t->default_bg);
    vterm_screen_set_default_colors(t->screen, &fg, &bg);
    for (i = 0; i < 16; ++i)
    {
        VTermColor c;
        vterm_color_rgb(&c, (uint8_t)(ANSI_16[i] >> 16), (uint8_t)(ANSI_16[i] >> 8), (uint8_t)ANSI_16[i]);
        vterm_state_set_palette_color(t->state, i, &c);
    }
    vterm_state_set_bold_highbright(t->state, 1);
}

/* ---- grid --------------------------------------------------------------- */

static bool alloc_grid(Terminal* t)
{
    MU_FREE(t->grid);
    MU_FREE(t->scrollback);
    t->grid = (TermCell*)MU_CALLOC((size_t)t->rows * t->cols, sizeof *t->grid);
    t->scrollback = (TermCell*)MU_CALLOC((size_t)TERM_SCROLLBACK * t->cols, sizeof *t->scrollback);
    t->sb_head = 0u; t->sb_count = 0u; t->scroll_offset = 0u;
    return t->grid && t->scrollback;
}

static void refresh_grid(Terminal* t)
{
    uint32_t r, c;
    VTermPos cp;
    for (r = 0u; r < t->rows; ++r)
    {
        for (c = 0u; c < t->cols; ++c)
        {
            VTermScreenCell sc;
            VTermPos pos = { (int)r, (int)c };
            vterm_screen_get_cell(t->screen, pos, &sc);
            convert_cell(t, &sc, &t->grid[(size_t)r * t->cols + c]);
        }
    }
    vterm_state_get_cursorpos(t->state, &cp);
    t->cursor_row = cp.row;
    t->cursor_col = cp.col;
}

/* ---- lifecycle ---------------------------------------------------------- */

Terminal* terminal_create(uint32_t cols, uint32_t rows)
{
    Terminal* t;
    struct winsize ws;
    const char* shell;
    if (cols == 0u || rows == 0u) return NULL;
    if (cols > TERM_MAX_COLS) cols = TERM_MAX_COLS;
    if (rows > TERM_MAX_ROWS) rows = TERM_MAX_ROWS;
    t = (Terminal*)MU_CALLOC(1u, sizeof *t);
    if (!t) return NULL;
    t->cols = cols; t->rows = rows;
    t->master_fd = -1;
    t->cursor_visible = true;

    t->vt = vterm_new((int)rows, (int)cols);
    if (!t->vt) { MU_FREE(t); return NULL; }
    vterm_set_utf8(t->vt, 1);
    t->screen = vterm_obtain_screen(t->vt);
    t->state = vterm_obtain_state(t->vt);
    vterm_screen_set_callbacks(t->screen, &SCREEN_CBS, t);
    vterm_output_set_callback(t->vt, cb_output, t);
    vterm_screen_enable_altscreen(t->screen, 1);
    vterm_screen_set_damage_merge(t->screen, VTERM_DAMAGE_ROW);
    vterm_screen_reset(t->screen, 1);
    apply_theme_colors(t);
    if (!alloc_grid(t)) { terminal_destroy(t); return NULL; }

    ws.ws_row = (unsigned short)rows;
    ws.ws_col = (unsigned short)cols;
    ws.ws_xpixel = 0; ws.ws_ypixel = 0;
    t->pid = forkpty(&t->master_fd, NULL, NULL, &ws);
    if (t->pid < 0) { terminal_destroy(t); return NULL; }
    if (t->pid == 0)
    {
        /* child */
        setenv("TERM", "xterm-256color", 1);
        setenv("COLORTERM", "truecolor", 1);
        shell = getenv("SHELL");
        if (!shell || !shell[0]) shell = "/bin/sh";
        execl(shell, shell, (char*)NULL);
        _exit(127);
    }
    /* parent */
    fcntl(t->master_fd, F_SETFL, O_NONBLOCK);
    refresh_grid(t);
    t->damaged = false;
    return t;
}

void terminal_destroy(Terminal* t)
{
    if (!t) return;
    if (t->pid > 0)
    {
        kill(t->pid, SIGHUP);
        waitpid(t->pid, NULL, 0);
    }
    if (t->master_fd >= 0) close(t->master_fd);
    if (t->vt) vterm_free(t->vt);
    MU_FREE(t->grid);
    MU_FREE(t->scrollback);
    MU_FREE(t);
}

void terminal_resize(Terminal* t, uint32_t cols, uint32_t rows)
{
    struct winsize ws;
    if (!t || cols == 0u || rows == 0u) return;
    if (cols > TERM_MAX_COLS) cols = TERM_MAX_COLS;
    if (rows > TERM_MAX_ROWS) rows = TERM_MAX_ROWS;
    if (cols == t->cols && rows == t->rows) return;

    if (cols != t->cols)
    {
        TermCell* new_sb = (TermCell*)MU_CALLOC((size_t)TERM_SCROLLBACK * cols, sizeof *new_sb);
        if (new_sb)
        {
            if (t->scrollback && t->sb_count > 0u)
            {
                uint32_t k;
                uint32_t copy_cols = cols < t->cols ? cols : t->cols;
                for (k = 0u; k < t->sb_count; ++k)
                {
                    uint32_t old_idx = (t->sb_head + TERM_SCROLLBACK - t->sb_count + k) % TERM_SCROLLBACK;
                    const TermCell* src = t->scrollback + (size_t)old_idx * t->cols;
                    TermCell* dst = new_sb + (size_t)k * cols;
                    memcpy(dst, src, copy_cols * sizeof(TermCell));
                }
                t->sb_head = t->sb_count % TERM_SCROLLBACK;
            }
            else
            {
                t->sb_head = 0u;
                t->sb_count = 0u;
            }
            MU_FREE(t->scrollback);
            t->scrollback = new_sb;
        }
    }
    MU_FREE(t->grid);
    t->grid = (TermCell*)MU_CALLOC((size_t)rows * cols, sizeof *t->grid);
    t->cols = cols;
    t->rows = rows;
    t->selection_active = false;
    if (t->scroll_offset > t->sb_count) t->scroll_offset = t->sb_count;
    vterm_set_size(t->vt, (int)rows, (int)cols);
    if (t->master_fd >= 0)
    {
        ws.ws_row = (unsigned short)rows;
        ws.ws_col = (unsigned short)cols;
        ws.ws_xpixel = 0; ws.ws_ypixel = 0;
        ioctl(t->master_fd, TIOCSWINSZ, &ws);
    }
    refresh_grid(t);
    t->damaged = false;
}

/* ---- pump --------------------------------------------------------------- */

bool terminal_poll(Terminal* t)
{
    char buf[TERM_READ_CHUNK];
    bool changed = false;
    uint32_t budget = TERM_READ_BUDGET;
    if (!t) return false;

    while (budget-- > 0u)
    {
        ssize_t n = read(t->master_fd, buf, sizeof buf);
        if (n > 0)
        {
            vterm_input_write(t->vt, buf, (size_t)n);
            changed = true;
        }
        else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        else break; /* EOF / EIO: child gone */
    }

    if (!t->exited && t->pid > 0)
    {
        int status;
        pid_t r = waitpid(t->pid, &status, WNOHANG);
        if (r == t->pid)
        {
            t->exited = true;
            t->pid = -1;
            changed = true;
        }
    }

    if (t->damaged)
    {
        refresh_grid(t);
        t->damaged = false;
        changed = true;
    }
    return changed;
}

/* ---- input -------------------------------------------------------------- */

void terminal_send_char(Terminal* t, uint32_t codepoint)
{
    if (!t || t->exited) return;
    if (t->scroll_offset > 0u) t->scroll_offset = 0u;
    vterm_keyboard_unichar(t->vt, codepoint, VTERM_MOD_NONE);
}

void terminal_paste(Terminal* t, const char* utf8, size_t len)
{
    size_t off = 0u;
    if (!t || t->exited || !utf8) return;
    vterm_keyboard_start_paste(t->vt);
    while (off < len)
    {
        const uint8_t* s = (const uint8_t*)utf8;
        uint8_t c = s[off];
        uint32_t cp = 0xFFFDu;
        size_t n = 1u;
        if (c < 0x80u) cp = c;
        else if ((c & 0xE0u) == 0xC0u && off + 1u < len &&
                 (s[off + 1u] & 0xC0u) == 0x80u)
        {
            cp = ((uint32_t)(c & 0x1Fu) << 6) | (uint32_t)(s[off + 1u] & 0x3Fu);
            n = 2u;
        }
        else if ((c & 0xF0u) == 0xE0u && off + 2u < len &&
                 (s[off + 1u] & 0xC0u) == 0x80u && (s[off + 2u] & 0xC0u) == 0x80u)
        {
            cp = ((uint32_t)(c & 0x0Fu) << 12) |
                 ((uint32_t)(s[off + 1u] & 0x3Fu) << 6) |
                 (uint32_t)(s[off + 2u] & 0x3Fu);
            n = 3u;
        }
        else if ((c & 0xF8u) == 0xF0u && off + 3u < len &&
                 (s[off + 1u] & 0xC0u) == 0x80u &&
                 (s[off + 2u] & 0xC0u) == 0x80u &&
                 (s[off + 3u] & 0xC0u) == 0x80u)
        {
            cp = ((uint32_t)(c & 0x07u) << 18) |
                 ((uint32_t)(s[off + 1u] & 0x3Fu) << 12) |
                 ((uint32_t)(s[off + 2u] & 0x3Fu) << 6) |
                 (uint32_t)(s[off + 3u] & 0x3Fu);
            n = 4u;
        }
        off += n;
        if (cp == '\r' && off < len && s[off] == '\n') off++;
        if (cp == '\n' || cp == '\r') cp = '\r';
        vterm_keyboard_unichar(t->vt, cp, VTERM_MOD_NONE);
    }
    vterm_keyboard_end_paste(t->vt);
}

static VTermKey map_key(int k)
{
    switch (k)
    {
    case GLFW_KEY_ENTER: case GLFW_KEY_KP_ENTER: return VTERM_KEY_ENTER;
    case GLFW_KEY_TAB:         return VTERM_KEY_TAB;
    case GLFW_KEY_BACKSPACE:   return VTERM_KEY_BACKSPACE;
    case GLFW_KEY_ESCAPE:      return VTERM_KEY_ESCAPE;
    case GLFW_KEY_UP:          return VTERM_KEY_UP;
    case GLFW_KEY_DOWN:        return VTERM_KEY_DOWN;
    case GLFW_KEY_LEFT:        return VTERM_KEY_LEFT;
    case GLFW_KEY_RIGHT:       return VTERM_KEY_RIGHT;
    case GLFW_KEY_INSERT:      return VTERM_KEY_INS;
    case GLFW_KEY_DELETE:      return VTERM_KEY_DEL;
    case GLFW_KEY_HOME:        return VTERM_KEY_HOME;
    case GLFW_KEY_END:         return VTERM_KEY_END;
    case GLFW_KEY_PAGE_UP:     return VTERM_KEY_PAGEUP;
    case GLFW_KEY_PAGE_DOWN:   return VTERM_KEY_PAGEDOWN;
    default: break;
    }
    if (k >= GLFW_KEY_F1 && k <= GLFW_KEY_F25) return (VTermKey)VTERM_KEY_FUNCTION(k - GLFW_KEY_F1 + 1);
    return VTERM_KEY_NONE;
}

void terminal_send_key(Terminal* t, int glfw_key, int glfw_mods)
{
    VTermModifier mod = VTERM_MOD_NONE;
    VTermKey key;
    if (!t || t->exited) return;
    if (t->scroll_offset > 0u) t->scroll_offset = 0u;
    if (glfw_mods & GLFW_MOD_SHIFT)   mod |= VTERM_MOD_SHIFT;
    if (glfw_mods & GLFW_MOD_CONTROL) mod |= VTERM_MOD_CTRL;
    if (glfw_mods & GLFW_MOD_ALT)     mod |= VTERM_MOD_ALT;
    key = map_key(glfw_key);
    if (key != VTERM_KEY_NONE)
    {
        vterm_keyboard_key(t->vt, key, mod);
        return;
    }
    /* Ctrl/Alt + a printable position: encode the base character. GLFW key
     * codes for letters coincide with ASCII capitals, so fold case according
     * to Shift; Ctrl chords still map to the right control codes because
     * libvterm treats control letters case-insensitively. Symbols are emitted
     * as-is here -- shifted symbols are resolved by the layout-aware char
     * callback and never reach this branch for plain printable input. */
    {
        uint32_t c = 0u;
        bool upper = (mod & VTERM_MOD_SHIFT) != 0u;
        if (glfw_key >= GLFW_KEY_A && glfw_key <= GLFW_KEY_Z)
            c = upper ? (uint32_t)glfw_key : (uint32_t)(glfw_key + 32);
        else if (glfw_key >= GLFW_KEY_SPACE && glfw_key <= GLFW_KEY_GRAVE_ACCENT)
            c = (uint32_t)glfw_key;
        if (c) vterm_keyboard_unichar(t->vt, c, mod);
    }
}

void terminal_select_start(Terminal* t, uint32_t row, uint32_t col)
{
    uint32_t cell;
    if (!t || t->rows == 0u || t->cols == 0u) return;
    if (row >= t->rows) row = t->rows - 1u;
    if (col >= t->cols) col = t->cols - 1u;
    cell = row * t->cols + col;
    t->sel_anchor = t->sel_cursor = cell;
    t->selection_active = true;
}

void terminal_select_extend(Terminal* t, uint32_t row, uint32_t col)
{
    if (!t || t->rows == 0u || t->cols == 0u) return;
    if (!t->selection_active) { terminal_select_start(t, row, col); return; }
    if (row >= t->rows) row = t->rows - 1u;
    if (col >= t->cols) col = t->cols - 1u;
    t->sel_cursor = row * t->cols + col;
}

void terminal_select_clear(Terminal* t)
{
    if (t) t->selection_active = false;
}

bool terminal_has_selection(const Terminal* t)
{
    return t && t->selection_active;
}

void terminal_scroll(Terminal* t, int lines)
{
    if (!t) return;
    if (lines != 0) t->selection_active = false;
    if (lines > 0)
    {
        t->scroll_offset += (uint32_t)lines;
        if (t->scroll_offset > t->sb_count) t->scroll_offset = t->sb_count;
    }
    else if (lines < 0)
    {
        uint32_t n = (uint32_t)(-lines);
        t->scroll_offset = n > t->scroll_offset ? 0u : t->scroll_offset - n;
    }
}

void terminal_scroll_wheel(Terminal* t, int lines)
{
    if (!t || lines == 0) return;
    if (t->mouse != VTERM_PROP_MOUSE_NONE)
    {
        int btn = lines > 0 ? 4 : 5;
        int count = lines > 0 ? lines : -lines;
        int i;
        for (i = 0; i < count; ++i)
        {
            vterm_mouse_button(t->vt, btn, true, VTERM_MOD_NONE);
        }
        return;
    }
    if (t->altscreen)
    {
        VTermKey k = lines > 0 ? VTERM_KEY_UP : VTERM_KEY_DOWN;
        int count = lines > 0 ? lines : -lines;
        int i;
        for (i = 0; i < count; ++i)
            vterm_keyboard_key(t->vt, k, VTERM_MOD_NONE);
        return;
    }
    terminal_scroll(t, lines);
}

bool terminal_is_altscreen(const Terminal* t)
{
    return t && t->altscreen;
}

/* ---- render ------------------------------------------------------------- */

static void term_emit_glyph(DrawList* dl, float x, float y, const AtlasEntry* e,
                            const float c[4], FontSystem* fs)
{
    GlyphQuad* q;
    uint32_t aw, ah;
    if (!e || e->w == 0u || e->h == 0u) return;
    /* The atlas may grow inside font_atlas_get(); use its current size so the
     * UVs never sample the wrong glyph region. */
    aw = font_atlas_width(fs);
    ah = font_atlas_height(fs);
    if (aw == 0u || ah == 0u) return;
    if (dl->nglyphs >= QUILL_MAX_GLYPHS) { dl->overflow++; return; }
    q = &dl->glyphs[dl->nglyphs++];
    q->x = x; q->y = y; q->w = (float)e->w; q->h = (float)e->h;
    q->u0 = (float)e->x / (float)aw;
    q->v0 = (float)e->y / (float)ah;
    q->u1 = (float)(e->x + e->w) / (float)aw;
    q->v1 = (float)(e->y + e->h) / (float)ah;
    q->r = c[0]; q->g = c[1]; q->b = c[2]; q->a = c[3];
}

static uint32_t encode_utf8(uint32_t cp, uint8_t out[4])
{
    if (cp < 0x80u) { out[0] = (uint8_t)cp; return 1u; }
    if (cp < 0x800u)
    {
        out[0] = (uint8_t)(0xC0u | (cp >> 6));
        out[1] = (uint8_t)(0x80u | (cp & 0x3Fu));
        return 2u;
    }
    if (cp < 0x10000u)
    {
        out[0] = (uint8_t)(0xE0u | (cp >> 12));
        out[1] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
        out[2] = (uint8_t)(0x80u | (cp & 0x3Fu));
        return 3u;
    }
    out[0] = (uint8_t)(0xF0u | (cp >> 18));
    out[1] = (uint8_t)(0x80u | ((cp >> 12) & 0x3Fu));
    out[2] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
    out[3] = (uint8_t)(0x80u | (cp & 0x3Fu));
    return 4u;
}

/* The scrollback/live line shown at viewport row i. */
static const TermCell* viewport_line(const Terminal* t, uint32_t i)
{
    int idx = (int)i - (int)t->scroll_offset;
    if (idx >= 0) return t->grid + (size_t)idx * t->cols;
    {
        int si = ((int)t->sb_head + idx) % (int)TERM_SCROLLBACK;
        if (si < 0) si += (int)TERM_SCROLLBACK;
        return t->scrollback + (size_t)si * t->cols;
    }
}

char* terminal_selection_text(const Terminal* t)
{
    uint32_t lo, hi, r;
    size_t cap, at = 0u;
    bool wrote_row = false;
    char* out;
    if (!t || !t->selection_active || t->rows == 0u || t->cols == 0u) return NULL;
    lo = t->sel_anchor < t->sel_cursor ? t->sel_anchor : t->sel_cursor;
    hi = t->sel_anchor < t->sel_cursor ? t->sel_cursor : t->sel_anchor;
    cap = (size_t)t->rows * t->cols * 4u + t->rows + 1u;
    out = (char*)MU_MALLOC(cap);
    if (!out) return NULL;
    for (r = 0u; r < t->rows; ++r)
    {
        uint32_t row0 = r * t->cols;
        uint32_t c0, c1, c;
        size_t row_start;
        const TermCell* line;
        if (row0 > hi || row0 + t->cols - 1u < lo) continue;
        c0 = row0 < lo ? lo - row0 : 0u;
        c1 = row0 + t->cols - 1u > hi ? hi - row0 : t->cols - 1u;
        if (wrote_row) out[at++] = '\n';
        wrote_row = true;
        row_start = at;
        line = viewport_line(t, r);
        for (c = c0; c <= c1; ++c)
        {
            uint32_t cp = line[c].cp;
            if (line[c].width == 0u) continue;
            if (cp == 0u || cp == UINT32_MAX || cp < 0x20u) cp = ' ';
            at += encode_utf8(cp, (uint8_t*)out + at);
        }
        while (at > row_start && out[at - 1u] == ' ') at--;
    }
    out[at] = 0;
    return out;
}

static bool cell_selected(const Terminal* t, uint32_t row, uint32_t col)
{
    uint32_t lo, hi, cell;
    if (!t->selection_active) return false;
    lo = t->sel_anchor < t->sel_cursor ? t->sel_anchor : t->sel_cursor;
    hi = t->sel_anchor < t->sel_cursor ? t->sel_cursor : t->sel_anchor;
    cell = row * t->cols + col;
    return cell >= lo && cell <= hi;
}

/* Shape one cell's codepoint and emit it at a fixed grid position. Per-cell
 * shaping (not per-row) so font ligatures never merge adjacent cells. */
static void draw_cell_glyph(Terminal* t, FontSystem* fs, DrawList* dl,
                            const TermCell* cell, float cx, float ry,
                            float baseline, const float fg[4])
{
    uint8_t utf8[4];
    uint32_t len, j, n;
    const ShapedGlyph* g;
    (void)t;
    if (cell->width == 0u || cell->cp == 0u || cell->cp == UINT32_MAX || cell->cp < 0x20u) return;
    len = encode_utf8(cell->cp, utf8);
    n = font_shape_line(fs, utf8, len, 1u, &g);
    for (j = 0u; j < n; ++j)
    {
        const AtlasEntry* e = font_atlas_get(fs, g[j].face, g[j].glyph, 0u);
        float gx, gy;
        if (!e || (e->w <= 1u && e->h <= 1u)) continue;
        gx = quill_floorf(cx + g[j].x_offset) + (float)e->left;
        gy = ry + baseline - (float)e->top - g[j].y_offset;
        term_emit_glyph(dl, gx, gy, e, fg, fs);
    }
}

void terminal_render(Terminal* t, FontSystem* fs, DrawList* dl,
                     float x, float y, float w, float h)
{
    float advance, lh, baseline, bg[4];
    uint32_t i, c;
    if (!t || !fs || !dl) return;
    advance = font_advance(fs);
    lh = font_line_height(fs);
    baseline = font_baseline(fs);

    quill_color_linear(TERM_RGBA(t->default_bg), bg);
    frame_rect(dl, x, y, w, h, bg);

    for (i = 0u; i < t->rows; ++i)
    {
        const TermCell* line = viewport_line(t, i);
        float ry = y + (float)i * lh;
        if (ry >= y + h) break;
        for (c = 0u; c < t->cols; ++c)
        {
            const TermCell* cell = &line[c];
            float cx = x + (float)c * advance;
            float cw = advance * (cell->width == 2u ? 2.0f : 1.0f);
            float fg[4];
            if (cx >= x + w) break;
            if (cell->bg != t->default_bg)
            {
                float cb[4];
                quill_color_linear(TERM_RGBA(cell->bg), cb);
                frame_rect(dl, cx, ry, cw, lh, cb);
            }
            if (cell_selected(t, i, c))
            {
                float sel[4];
                quill_color_linear(QUILL_THEME.selection, sel);
                frame_rect(dl, cx, ry, cw, lh, sel);
            }
            quill_color_linear(TERM_RGBA(cell->fg), fg);
            draw_cell_glyph(t, fs, dl, cell, cx, ry, baseline, fg);
            if (cell->attrs & TERM_ATTR_UNDERLINE)
                frame_rect(dl, cx, ry + lh - 2.0f, cw, 1.0f, fg);
            if (cell->attrs & TERM_ATTR_STRIKE)
                frame_rect(dl, cx, ry + lh * 0.5f, cw, 1.0f, fg);
        }
    }

    /* Block cursor (live view only): fill the cell, then redraw its glyph in
     * the background color so the character stays readable. */
    if (t->scroll_offset == 0u && t->cursor_visible && !t->exited &&
        t->cursor_row >= 0 && t->cursor_row < (int)t->rows &&
        t->cursor_col >= 0 && t->cursor_col < (int)t->cols)
    {
        const TermCell* cell = &t->grid[(size_t)t->cursor_row * t->cols + (uint32_t)t->cursor_col];
        float cx = x + (float)t->cursor_col * advance;
        float ry = y + (float)t->cursor_row * lh;
        float cc[4], inv[4];
        quill_color_linear(QUILL_THEME.cursor, cc);
        frame_rect(dl, cx, ry, advance, lh, cc);
        quill_color_linear(TERM_RGBA(t->default_bg), inv);
        draw_cell_glyph(t, fs, dl, cell, cx, ry, baseline, inv);
    }
}

/* ---- queries ------------------------------------------------------------ */

bool terminal_exited(const Terminal* t) { return !t || t->exited; }
const char* terminal_title(const Terminal* t) { return t && t->title[0] ? t->title : "terminal"; }
uint32_t terminal_cols(const Terminal* t) { return t ? t->cols : 0u; }
uint32_t terminal_rows(const Terminal* t) { return t ? t->rows : 0u; }
bool terminal_scrolled(const Terminal* t) { return t && t->scroll_offset > 0u; }

uint32_t terminal_cell_cp(const Terminal* t, uint32_t row, uint32_t col)
{
    if (!t || row >= t->rows || col >= t->cols) return 0u;
    return t->grid[(size_t)row * t->cols + col].cp;
}

uint32_t terminal_cell_fg(const Terminal* t, uint32_t row, uint32_t col)
{
    if (!t || row >= t->rows || col >= t->cols) return 0u;
    return t->grid[(size_t)row * t->cols + col].fg;
}

uint32_t terminal_view_cp(const Terminal* t, uint32_t row, uint32_t col)
{
    if (!t || row >= t->rows || col >= t->cols) return 0u;
    return viewport_line(t, row)[col].cp;
}

#define VFX_PI 3.14159265358979323846f
#define MU_TWO_PI   6.28318530717958647692f

/* Simulation limits.  Frames are integrated in sub-steps no longer than
 * 1/120 s, matching Neovide's animation step cap: a variable per-frame step
 * makes particle motion depend on frame pacing and reads as jitter. */
#define VFX_MAX_DT   0.1f
#define VFX_STEP_DT  (1.0f / 120.0f)
#define MU_HALF_PI  1.57079632679489661923f
#define MU_INV_TWO_PI 0.15915494309189533577f

// Fast approximate sine and cosine.
// Input must be in [-PI, PI].
// No libm dependencies.

static inline float
mu_sin_poly(float x)
{
    float x2 = x * x;

    return x * (1.0f + x2 *
        (-0.1666666716f + x2 *
        (0.0083333477f + x2 *
        (-0.0001984090f + x2 * 0.0000027526f))));
}

static inline float
mu_cos_poly(float x)
{
    float x2 = x * x;

    return 1.0f + x2 *
        (-0.5f + x2 *
        (0.0416666418f + x2 *
        (-0.0013888397f + x2 * 0.0000247609f)));
}

static inline void
mu_sincosf(float x, float *s, float *c)
{
    // Fast quadrant reduction.
    // Input is assumed to be in [-PI, PI].

    float sign_c = 1.0f;

    if (x > MU_HALF_PI) {
        x = MU_PI - x;
        sign_c = -1.0f;
    } else if (x < -MU_HALF_PI) {
        x = -MU_PI - x;
        sign_c = -1.0f;
    }

    *s = mu_sin_poly(x);
    *c = sign_c * mu_cos_poly(x);
}

static inline float
mu_sinf(float x)
{
    float s, c;
    mu_sincosf(x, &s, &c);
    return s;
}

static inline float
mu_cosf(float x)
{
    float s, c;
    mu_sincosf(x, &s, &c);
    return c;
}


static const uint32_t TRAIL_BITS[VFX_TRAIL_COUNT] = {
    VFX_RAILGUN, VFX_TORPEDO, VFX_PIXIEDUST, VFX_COMET, VFX_EMBER, VFX_AURORA, VFX_GLITCH,
    VFX_SNOW, VFX_CONFETTI, VFX_SPARK, VFX_SMOKE
};
static const uint32_t HL_BITS[VFX_HL_COUNT] = {
    VFX_SONICBOOM, VFX_RIPPLE, VFX_WIREFRAME, VFX_PULSE, VFX_SHOCKWAVE, VFX_HALO
};

static const char* MODE_NAMES[] = {
    "railgun", "torpedo", "pixiedust", "sonicboom", "ripple", "wireframe",
    "comet", "ember", "aurora", "glitch", "pulse",
    "snow", "confetti", "spark", "smoke", "shockwave", "halo"
};
static const uint32_t MODE_BITS[] = {
    VFX_RAILGUN, VFX_TORPEDO, VFX_PIXIEDUST, VFX_SONICBOOM, VFX_RIPPLE, VFX_WIREFRAME,
    VFX_COMET, VFX_EMBER, VFX_AURORA, VFX_GLITCH, VFX_PULSE,
    VFX_SNOW, VFX_CONFETTI, VFX_SPARK, VFX_SMOKE, VFX_SHOCKWAVE, VFX_HALO
};

uint32_t vfx_parse_modes(const char* s)
{
    char buf[256];
    char* tok;
    char* save;
    uint32_t modes = 0u;
    uint32_t i;
    if (!s) return 0u;
    snprintf(buf, sizeof buf, "%s", s);
    for (tok = strtok_r(buf, ",; \t", &save); tok; tok = strtok_r(NULL, ",; \t", &save))
    {
        if (strcmp(tok, "none") == 0 || strcmp(tok, "off") == 0 || tok[0] == 0)
            continue;
        for (i = 0u; i < sizeof MODE_BITS / sizeof MODE_BITS[0]; ++i)
            if (strcmp(tok, MODE_NAMES[i]) == 0)
            {
                modes |= MODE_BITS[i];
                break;
            }
    }
    return modes;
}

const char* vfx_mode_name(uint32_t bit)
{
    uint32_t i;
    for (i = 0u; i < sizeof MODE_BITS / sizeof MODE_BITS[0]; ++i)
        if (MODE_BITS[i] == bit) return MODE_NAMES[i];
    return "none";
}

static uint32_t rng_next(uint64_t* state)
{
    uint64_t old = *state;
    uint32_t xorshifted, rot;
    *state = old * 6364136223846793005ULL + 1442695040888963407ULL;
    xorshifted = (uint32_t)(((old >> 18u) ^ old) >> 27u);
    rot = (uint32_t)(old >> 59u);
    return (xorshifted >> rot) | (xorshifted << ((-rot) & 31u));
}

static float rng_f(uint64_t* state)
{
    return (float)(rng_next(state) >> 8) * (1.0f / 16777216.0f);
}

static void rng_dir(uint64_t* state, float* x, float* y)
{
    float dx = rng_f(state) * 2.0f - 1.0f;
    float dy = rng_f(state) * 2.0f - 1.0f;
    float l = quill_sqrtf(dx * dx + dy * dy);
    if (l < 1e-6f) { *x = 1.0f; *y = 0.0f; return; }
    *x = dx / l;
    *y = dy / l;
}

void vfx_init(VfxState* v)
{
    uint32_t i;
    memset(v, 0, sizeof *v);
    for (i = 0u; i < VFX_TRAIL_COUNT; ++i)
        v->trail[i].rng = 0x853C49E6748FEA9BULL + i * 0x9E3779B97F4A7C15ULL;
}

void vfx_reset(VfxState* v)
{
    uint32_t i;
    for (i = 0u; i < VFX_TRAIL_COUNT; ++i)
    {
        v->trail[i].count = 0u;
        v->trail[i].remainder = 0.0f;
        v->trail[i].prev_valid = false;
    }
    for (i = 0u; i < VFX_HL_COUNT; ++i)
        v->hl[i].active = false;
    v->dest_valid = false;
    v->move_hint_valid = false;
    v->cursor_moved = false;
}

static void pool_push(VfxPool* p, float x, float y, float vx, float vy,
                      float rot, float life, float size,
                      float r, float g, float b)
{
    uint32_t i;
    if (p->count >= QUILL_VFX_POOL) return;
    i = p->count++;
    p->x[i] = x; p->y[i] = y;
    p->vx[i] = vx; p->vy[i] = vy;
    p->rot[i] = rot; p->life[i] = life;
    p->size[i] = size;
    p->cr[i] = r; p->cg[i] = g; p->cb[i] = b;
}

static void color_lin(uint32_t rgba, float out[4])
{
    quill_color_linear(rgba, out);
}

/* --- Neovide trail spawn ports ----------------------------------------- */

static void spawn_railgun(VfxPool* p, const MotionConfig* cfg,
                          float px, float py, float dx, float dy,
                          float dist, float t, float h, const float base[4])
{
    float phase = t / VFX_PI * cfg->vfx_phase * (dist / h);
    float vx = mu_sinf(phase) * 2.0f * cfg->vfx_speed;
    float vy = mu_cosf(phase) * 2.0f * cfg->vfx_speed;
    (void)dx; (void)dy;
    pool_push(p, px + dx * t, py + dy * t, vx, vy,
              VFX_PI * cfg->vfx_curl, t * cfg->vfx_lifetime, 1.0f,
              base[0], base[1], base[2]);
}

static void spawn_torpedo(VfxPool* p, const MotionConfig* cfg,
                          float px, float py, float dx, float dy,
                          float dist, float t, float h, const float base[4])
{
    float rx, ry, l, inv;
    float tx = 0.0f, ty = 0.0f;
    (void)dist; (void)t;
    if (dist > 1e-6f) { tx = dx / dist; ty = dy / dist; }
    rng_dir(&p->rng, &rx, &ry);
    rx -= tx * 1.5f;
    ry -= ty * 1.5f;
    l = quill_sqrtf(rx * rx + ry * ry);
    inv = l > 1e-6f ? 1.0f / l : 0.0f;
    pool_push(p, px + dx * rng_f(&p->rng), py + dy * rng_f(&p->rng) + h * 0.5f,
              rx * inv * cfg->vfx_speed, ry * inv * cfg->vfx_speed,
              (rng_f(&p->rng) - 0.5f) * (VFX_PI * 0.5f) * cfg->vfx_curl,
              t * cfg->vfx_lifetime, 1.0f, base[0], base[1], base[2]);
}

static void spawn_pixiedust(VfxPool* p, const MotionConfig* cfg,
                            float px, float py, float dx, float dy,
                            float dist, float t, float h, const float base[4])
{
    float rx, ry;
    (void)dist;
    rng_dir(&p->rng, &rx, &ry);
    pool_push(p, px + dx * rng_f(&p->rng), py + dy * rng_f(&p->rng) + h * 0.5f,
              rx * 0.5f * 3.0f * cfg->vfx_speed,
              (0.4f + quill_fabsf(ry)) * 3.0f * cfg->vfx_speed,
              (rng_f(&p->rng) - 0.5f) * (VFX_PI * 0.5f) * cfg->vfx_curl,
              t * cfg->vfx_lifetime, 1.0f, base[0], base[1], base[2]);
}

/* --- Quill extra trail modes ------------------------------------------- */

static void spawn_comet(VfxPool* p, const MotionConfig* cfg,
                        float px, float py, float dx, float dy,
                        float dist, float t, float h, const float base[4])
{
    float tx = 0.0f, ty = 0.0f, c[4];
    if (dist > 1e-6f) { tx = dx / dist; ty = dy / dist; }
    color_lin(0xB4E0FFFFu, c);
    (void)base; (void)h;
    pool_push(p, px + dx * t, py + dy * t,
              -tx * cfg->vfx_speed * 1.5f + (rng_f(&p->rng) - 0.5f) * 4.0f,
              -ty * cfg->vfx_speed * 1.5f + (rng_f(&p->rng) - 0.5f) * 4.0f,
              0.0f, t * cfg->vfx_lifetime, 1.0f, c[0], c[1], c[2]);
}

static void spawn_ember(VfxPool* p, const MotionConfig* cfg,
                        float px, float py, float dx, float dy,
                        float dist, float t, float h, const float base[4])
{
    float c[4];
    (void)dist; (void)base;
    color_lin(0xFAB387FFu, c);
    pool_push(p, px + dx * rng_f(&p->rng), py + dy * rng_f(&p->rng) + h * 0.5f,
              (rng_f(&p->rng) - 0.5f) * cfg->vfx_speed,
              -(0.5f + rng_f(&p->rng)) * cfg->vfx_speed * 2.0f,
              (rng_f(&p->rng) - 0.5f) * 2.0f,
              t * cfg->vfx_lifetime, 1.0f, c[0], c[1], c[2]);
}

static void spawn_aurora(VfxPool* p, const MotionConfig* cfg,
                         float px, float py, float dx, float dy,
                         float dist, float t, float h, const float base[4])
{
    float c[4];
    (void)dist; (void)base; (void)h;
    color_lin(0xA6E3A1FFu, c);
    pool_push(p, px + dx * t, py + dy * t,
              (rng_f(&p->rng) - 0.5f) * cfg->vfx_speed * 0.5f,
              -cfg->vfx_speed * 0.3f,
              2.0f + rng_f(&p->rng) * 3.0f,
              t * cfg->vfx_lifetime, 1.0f, c[0], c[1], c[2]);
}

static void spawn_glitch(VfxPool* p, const MotionConfig* cfg,
                         float px, float py, float dx, float dy,
                         float dist, float t, float h, const float base[4])
{
    float c[4];
    uint32_t pick = rng_next(&p->rng) % 3u;
    (void)dist; (void)base; (void)h;
    color_lin(pick == 0u ? 0xF38BA8FFu : (pick == 1u ? 0x89DCEBFFu : 0xF9E2AFFFu), c);
    pool_push(p, px + dx * rng_f(&p->rng), py + dy * rng_f(&p->rng),
              (rng_f(&p->rng) - 0.5f) * cfg->vfx_speed * 6.0f,
              (rng_f(&p->rng) - 0.5f) * cfg->vfx_speed,
              0.0f, t * cfg->vfx_lifetime * 0.6f, 1.0f, c[0], c[1], c[2]);
}

static void spawn_snow(VfxPool* p, const MotionConfig* cfg,
                       float px, float py, float dx, float dy,
                       float dist, float t, float h, const float base[4])
{
    float c[4];
    (void)dist; (void)base;
    color_lin(0xE6EDF3FFu, c);
    pool_push(p, px + dx * rng_f(&p->rng), py + dy * rng_f(&p->rng) + h * 0.5f,
              (rng_f(&p->rng) - 0.5f) * cfg->vfx_speed * 0.4f,
              (0.3f + rng_f(&p->rng) * 0.3f) * cfg->vfx_speed,
              rng_f(&p->rng) * 6.2831853f,
              t * cfg->vfx_lifetime * 1.3f, 0.6f + rng_f(&p->rng) * 0.7f,
              c[0], c[1], c[2]);
}

static void spawn_confetti(VfxPool* p, const MotionConfig* cfg,
                           float px, float py, float dx, float dy,
                           float dist, float t, float h, const float base[4])
{
    static const uint32_t CONF[5] = {
        0xF38BA8FFu, 0xA6E3A1FFu, 0x89B4FAFFu, 0xF9E2AFFFu, 0xCBA6F7FFu
    };
    float c[4];
    (void)dist; (void)base;
    color_lin(CONF[rng_next(&p->rng) % 5u], c);
    pool_push(p, px + dx * rng_f(&p->rng), py + dy * rng_f(&p->rng) + h * 0.5f,
              (rng_f(&p->rng) - 0.5f) * cfg->vfx_speed * 2.5f,
              -(0.3f + rng_f(&p->rng)) * cfg->vfx_speed * 1.2f,
              rng_f(&p->rng) * 6.2831853f,
              t * cfg->vfx_lifetime * 1.4f, 0.7f + rng_f(&p->rng) * 0.6f,
              c[0], c[1], c[2]);
}

static void spawn_spark(VfxPool* p, const MotionConfig* cfg,
                        float px, float py, float dx, float dy,
                        float dist, float t, float h, const float base[4])
{
    float rx, ry, c[4], sp;
    (void)dist; (void)base; (void)h;
    color_lin(0xFFF6C2FFu, c);
    rng_dir(&p->rng, &rx, &ry);
    sp = (2.5f + rng_f(&p->rng) * 2.0f) * cfg->vfx_speed;
    pool_push(p, px + dx * t, py + dy * t, rx * sp, ry * sp,
              0.0f, t * cfg->vfx_lifetime * 0.5f, 0.5f + rng_f(&p->rng) * 0.5f,
              c[0], c[1], c[2]);
}

static void spawn_smoke(VfxPool* p, const MotionConfig* cfg,
                        float px, float py, float dx, float dy,
                        float dist, float t, float h, const float base[4])
{
    float c[4];
    (void)dist; (void)base;
    color_lin(0x7F849CFFu, c);
    pool_push(p, px + dx * rng_f(&p->rng), py + dy * rng_f(&p->rng) + h * 0.5f,
              (rng_f(&p->rng) - 0.5f) * cfg->vfx_speed * 0.4f,
              -(0.3f + rng_f(&p->rng) * 0.4f) * cfg->vfx_speed * 0.5f,
              rng_f(&p->rng) * 6.2831853f,
              t * cfg->vfx_lifetime * 1.6f, 0.8f + rng_f(&p->rng) * 0.6f,
              c[0], c[1], c[2]);
}

typedef void (*SpawnFn)(VfxPool*, const MotionConfig*, float, float, float, float,
                        float, float, float, const float[4]);
static const SpawnFn SPAWN[VFX_TRAIL_COUNT] = {
    spawn_railgun, spawn_torpedo, spawn_pixiedust,
    spawn_comet, spawn_ember, spawn_aurora, spawn_glitch,
    spawn_snow, spawn_confetti, spawn_spark, spawn_smoke
};

#define INTEGRATE(...) \
    do { \
        uint32_t i; \
        for (i = 0u; i < p->count; ++i) \
        { \
            p->x[i] += p->vx[i] * dt; \
            p->y[i] += p->vy[i] * dt; \
            __VA_ARGS__; \
        } \
    } while (0)

static void update_rotate(VfxPool* p, float dt)
{
    INTEGRATE({
        float a = p->rot[i] * dt;
        float s = mu_sinf(a), c = mu_cosf(a);
        float vx = p->vx[i] * c - p->vy[i] * s;
        float vy = p->vx[i] * s + p->vy[i] * c;
        p->vx[i] = vx; p->vy[i] = vy;
    });
}

/* Damping used to be a per-frame multiplier (0.98, 0.90, ...), which makes a
 * particle's trajectory depend on the frame rate: at 144 Hz it slowed down
 * 2.4x faster than at 60 Hz, so the same trail moved at a different speed
 * whenever the compositor changed pace.  These are the same rates expressed
 * per second and applied exponentially, so the motion is identical for any dt
 * (and is exact under the sub-stepping above). */
#define VFX_DAMP_COMET    1.212f  /* 0.98 per 1/60 s */
#define VFX_DAMP_GLITCH   6.324f  /* 0.90 per 1/60 s */
#define VFX_DAMP_AURORA   0.603f  /* 0.99 per 1/60 s */
#define VFX_DAMP_SPARK    2.449f  /* 0.96 per 1/60 s */
#define VFX_DAMP_SMOKE    1.212f  /* 0.98 per 1/60 s */

static void update_comet(VfxPool* p, float dt)
{
    float d = quill_exp_neg(VFX_DAMP_COMET * dt);
    INTEGRATE({
        p->vx[i] *= d;
        p->vy[i] *= d;
    });
}

static void update_ember(VfxPool* p, float dt)
{
    INTEGRATE({
        p->vy[i] -= 30.0f * dt;
        p->vx[i] += mu_sinf(p->life[i] * 12.0f + p->rot[i]) * 8.0f * dt;
    });
}

static void update_aurora(VfxPool* p, float dt)
{
    float d = quill_exp_neg(VFX_DAMP_AURORA * dt);
    INTEGRATE({
        p->vx[i] += mu_sinf(p->life[i] * p->rot[i]) * 24.0f * dt;
        p->vy[i] *= d;
    });
}

static void update_glitch(VfxPool* p, float dt)
{
    float d = quill_exp_neg(VFX_DAMP_GLITCH * dt);
    INTEGRATE({
        p->x[i] += mu_sinf(p->life[i] * 80.0f) * 12.0f * dt;
        p->vx[i] *= d;
    });
}

static void update_snow(VfxPool* p, float dt)
{
    INTEGRATE({
        p->vx[i] = mu_sinf(p->life[i] * 2.0f + p->rot[i]) * 10.0f;
    });
}

static void update_confetti(VfxPool* p, float dt)
{
    INTEGRATE({
        p->vy[i] += 60.0f * dt;
        p->vx[i] += mu_sinf(p->life[i] * 6.0f + p->rot[i]) * 20.0f * dt;
    });
}

static void update_spark(VfxPool* p, float dt)
{
    float d = quill_exp_neg(VFX_DAMP_SPARK * dt);
    INTEGRATE({
        p->vy[i] += 80.0f * dt;
        p->vx[i] *= d;
    });
}

static void update_smoke(VfxPool* p, float dt)
{
    float d = quill_exp_neg(VFX_DAMP_SMOKE * dt);
    INTEGRATE({
        p->vy[i] *= d;
        p->vx[i] += mu_sinf(p->life[i] + p->rot[i]) * 4.0f * dt;
    });
}

typedef void (*UpdateFn)(VfxPool*, float);
static const UpdateFn UPDATE[VFX_TRAIL_COUNT] = {
    update_rotate, update_rotate, update_rotate,
    update_comet, update_ember, update_aurora, update_glitch,
    update_snow, update_confetti, update_spark, update_smoke
};

static void pool_update(VfxPool* p, uint32_t mode, const MotionConfig* cfg,
                        float dt, float dest_x, float dest_y,
                        float h, bool immediate, const float base[4])
{
    uint32_t i;
    float dx, dy, dist, fcount;
    uint32_t count, spawn_cap;

    i = 0u;
    while (i < p->count)
    {
        p->life[i] -= dt;
        if (p->life[i] <= 0.0f)
        {
            uint32_t last = --p->count;
            p->x[i] = p->x[last]; p->y[i] = p->y[last];
            p->vx[i] = p->vx[last]; p->vy[i] = p->vy[last];
            p->rot[i] = p->rot[last]; p->life[i] = p->life[last];
            p->size[i] = p->size[last];
            p->cr[i] = p->cr[last]; p->cg[i] = p->cg[last]; p->cb[i] = p->cb[last];
        }
        else
            ++i;
    }

    UPDATE[mode](p, dt);

    if (!p->prev_valid)
    {
        p->prev_x = dest_x;
        p->prev_y = dest_y;
        p->prev_valid = true;
        return;
    }
    dx = dest_x - p->prev_x;
    dy = dest_y - p->prev_y;
    dist = quill_sqrtf(dx * dx + dy * dy);
    if (dist > 0.0f && !immediate && h > 0.0f)
    {
        fcount = (dist / h) * cfg->vfx_density + p->remainder;
        count = (uint32_t)fcount;
        p->remainder = fcount - (float)count;
        spawn_cap = QUILL_VFX_POOL - p->count;
        if (count > spawn_cap) count = spawn_cap;
        if (count > 256u) count = 256u;
        for (i = 0u; i < count; ++i)
        {
            float t = (float)(i + 1u) / (float)count;
            SPAWN[mode](p, cfg, p->prev_x, p->prev_y, dx, dy, dist, t, h, base);
        }
    }
    p->prev_x = dest_x;
    p->prev_y = dest_y;
}

/* Tell the VFX system whether the logical cursor target moved this frame.
 * Called by the frame builder; without it, highlights treat any pixel change
 * (including the continuous destination change caused by smooth scrolling)
 * as a cursor move and restart every frame, so they pulse in place instead of
 * expanding. */
void vfx_notify_cursor(VfxState* v, bool moved)
{
    if (!v) return;
    v->move_hint_valid = true;
    v->cursor_moved = moved;
}

bool vfx_update(VfxState* v, const MotionConfig* cfg, float dt,
                float dest_x, float dest_y, float w, float h,
                bool immediate, const float base_lin[4])
{
    uint32_t i, s, steps;
    float total, step;
    bool moved;
    if (!v || !cfg || cfg->vfx_modes == VFX_NONE || cfg->reduced_motion)
        return false;

    total = dt;
    if (total < 0.0f) total = 0.0f;
    /* Never integrate a whole idle period in one step; the spawn distance is
     * derived from the destination delta, so a genuine long jump still draws
     * its full streak. */
    if (total > VFX_MAX_DT) total = VFX_MAX_DT;

    if (v->move_hint_valid)
        moved = v->cursor_moved;
    else
        moved = !v->dest_valid ||
                quill_fabsf(dest_x - v->dest_x) > 0.5f ||
                quill_fabsf(dest_y - v->dest_y) > 0.5f;

    /* Fixed sub-steps with the cursor destination interpolated across the
     * frame.  Neovide caps its animation step at 1/120 s for the same reason:
     * integrating once per presented frame ties particle speed to frame
     * pacing, which shows up as shimmer when a frame arrives early or late. */
    steps = total > 0.0f ? (uint32_t)(total / VFX_STEP_DT + 0.9999f) : 0u;
    if (steps == 0u && total > 0.0f) steps = 1u;
    step = steps ? total / (float)steps : 0.0f;

    if (steps > 0u)
    {
        float ox = v->dest_valid ? v->dest_x : dest_x;
        float oy = v->dest_valid ? v->dest_y : dest_y;
        for (s = 1u; s <= steps; ++s)
        {
            float f = (float)s / (float)steps;
            float ix = ox + (dest_x - ox) * f;
            float iy = oy + (dest_y - oy) * f;
            for (i = 0u; i < VFX_TRAIL_COUNT; ++i)
            {
                if ((cfg->vfx_modes & TRAIL_BITS[i]) == 0u) continue;
                pool_update(&v->trail[i], i, cfg, step, ix, iy, h, immediate, base_lin);
            }
        }
    }

    for (i = 0u; i < VFX_HL_COUNT; ++i)
    {
        if ((cfg->vfx_modes & HL_BITS[i]) == 0u) continue;
        if (moved)
        {
            v->hl[i].t = 0.0f;
            v->hl[i].active = true;
        }
        if (v->hl[i].active)
        {
            float life = cfg->vfx_highlight_lifetime > 0.0f ? cfg->vfx_highlight_lifetime : cfg->vfx_lifetime;
            v->hl[i].cx = dest_x + w * 0.5f;
            v->hl[i].cy = dest_y + h * 0.5f;
            v->hl[i].t += life > 0.0f ? total / life : 1.0f;
            if (v->hl[i].t >= 1.0f) v->hl[i].active = false;
        }
    }

    v->dest_x = dest_x;
    v->dest_y = dest_y;
    v->dest_valid = true;
    return vfx_active(v);
}

bool vfx_active(const VfxState* v)
{
    uint32_t i;
    for (i = 0u; i < VFX_TRAIL_COUNT; ++i)
        if (v->trail[i].count > 0u) return true;
    for (i = 0u; i < VFX_HL_COUNT; ++i)
        if (v->hl[i].active) return true;
    return false;
}

static void emit_vfx(DrawList* dl, float x, float y, float w, float h,
                     float r, float g, float b, float a,
                     float shape, float stroke)
{
    VfxQuad* q;
    if (w <= 0.0f || h <= 0.0f || a <= 0.0f) return;
    if (dl->nvfx >= QUILL_MAX_VFX) { dl->overflow++; return; }
    q = &dl->vfx[dl->nvfx++];
    q->x = x; q->y = y; q->w = w; q->h = h;
    q->r = r; q->g = g; q->b = b; q->a = a;
    q->shape = shape; q->stroke = stroke; q->soft = 1.0f; q->pad = 0.0f;
}

void vfx_render(const VfxState* v, const MotionConfig* cfg, DrawList* dl,
                float font_w, float font_h)
{
    uint32_t m, i;
    float opacity = cfg->vfx_opacity / 255.0f;
    if (!v || !cfg || cfg->vfx_modes == VFX_NONE) return;

    for (m = 0u; m < VFX_TRAIL_COUNT; ++m)
    {
        const VfxPool* p = &v->trail[m];
        float shape, stroke, base_size;
        if ((cfg->vfx_modes & TRAIL_BITS[m]) == 0u || p->count == 0u) continue;
        switch (m)
        {
        case 0: case 1: shape = 1.0f; stroke = font_h * 0.2f; base_size = font_w * 0.5f; break;
        case 2: shape = 3.0f; stroke = 0.0f; base_size = font_w * 0.2f; break;
        case 3: shape = 0.0f; stroke = 0.0f; base_size = font_w * 0.4f; break;
        case 4: shape = 3.0f; stroke = 0.0f; base_size = font_w * 0.18f; break;
        case 5: shape = 0.0f; stroke = 0.0f; base_size = font_w * 0.3f; break;
        case 7: shape = 0.0f; stroke = 0.0f; base_size = font_w * 0.22f; break;  /* snow */
        case 8: shape = 3.0f; stroke = 0.0f; base_size = font_w * 0.30f; break;  /* confetti */
        case 9: shape = 0.0f; stroke = 0.0f; base_size = font_w * 0.28f; break;  /* spark */
        case 10: shape = 0.0f; stroke = 0.0f; base_size = font_w * 0.50f; break; /* smoke */
        default: shape = 3.0f; stroke = 0.0f; base_size = font_w * 0.5f; break;
        }
        /* Budget check per mode: if the frame cannot hold a whole mode's
         * particles, draw a proportional subset rather than filling the list
         * and starving every later mode. Without this, enabling several modes
         * at once made the trailing modes disappear entirely. */
        {
            uint32_t room = dl->nvfx < QUILL_MAX_VFX ? QUILL_MAX_VFX - dl->nvfx : 0u;
            uint32_t draw = p->count < room ? p->count : room;
            uint32_t stride = (draw > 0u && draw < p->count) ? (p->count + draw - 1u) / draw : 1u;
            for (i = 0u; i < p->count; i += stride)
        {
            float ratio = cfg->vfx_lifetime > 0.0f ? p->life[i] / cfg->vfx_lifetime : 0.0f;
            float size = base_size * (m == 2u ? 1.0f : ratio) * p->size[i];
            float alpha = ratio * opacity;
            float w = size, h = size;
            if (m == 5u) h = font_h * 0.8f * ratio;
            if (m == 6u) { w = font_w * 0.6f * ratio; h = font_h * 0.2f; }
            if (m == 7u) { size = base_size * (0.6f + 0.4f * ratio) * p->size[i]; w = size; h = size; }
            if (m == 8u) { size = base_size * p->size[i]; w = size * 0.7f; h = size; }
            if (m == 10u) { size = base_size * (1.0f + (1.0f - ratio) * 1.6f) * p->size[i]; w = size; h = size; alpha = ratio * opacity * 0.35f; }
            emit_vfx(dl, p->x[i] - w * 0.5f, p->y[i] - h * 0.5f, w, h,
                     p->cr[i], p->cg[i], p->cb[i], alpha, shape, stroke);
        }
        }
    }

    for (i = 0u; i < VFX_HL_COUNT; ++i)
    {
        const VfxHighlight* hl = &v->hl[i];
        float t, size, alpha, w, h;
        if ((cfg->vfx_modes & HL_BITS[i]) == 0u || !hl->active) continue;
        t = hl->t;
        alpha = (1.0f - t * t) * opacity;
        size = t * 3.0f * font_h;
        switch (i)
        {
        case 0: /* sonicboom: filled oval */
            emit_vfx(dl, hl->cx - size * 0.5f, hl->cy - size * 0.5f, size, size,
                     0.8f, 0.85f, 1.0f, alpha, 0.0f, 0.0f);
            break;
        case 1: /* ripple: stroked oval */
            emit_vfx(dl, hl->cx - size * 0.5f, hl->cy - size * 0.5f, size, size,
                     0.8f, 0.85f, 1.0f, alpha, 1.0f, font_h * 0.2f);
            break;
        case 2: /* wireframe: stroked rect */
            emit_vfx(dl, hl->cx - size * 0.5f, hl->cy - size * 0.5f, size, size,
                     0.8f, 0.85f, 1.0f, alpha, 2.0f, font_h * 0.2f);
            break;
        case 3: /* pulse: filled rect */
            w = font_w * 2.0f + t * font_w * 4.0f; h = font_h + t * font_h * 2.0f;
            emit_vfx(dl, hl->cx - w * 0.5f, hl->cy - h * 0.5f, w, h,
                     0.8f, 0.85f, 1.0f, alpha, 3.0f, 0.0f);
            break;
        case 4: /* shockwave: double expanding ring */
            size = t * 4.0f * font_h;
            emit_vfx(dl, hl->cx - size * 0.5f, hl->cy - size * 0.5f, size, size,
                     0.8f, 0.85f, 1.0f, alpha, 1.0f, font_h * 0.25f);
            w = size * 0.6f;
            emit_vfx(dl, hl->cx - w * 0.5f, hl->cy - w * 0.5f, w, w,
                     0.8f, 0.85f, 1.0f, alpha * 0.6f, 1.0f, font_h * 0.2f);
            break;
        default: /* halo: soft thick ring, gentle linear fade */
            size = (0.6f + t * 1.8f) * font_h * 2.0f;
            alpha = (1.0f - t) * opacity * 0.5f;
            emit_vfx(dl, hl->cx - size * 0.5f, hl->cy - size * 0.5f, size, size,
                     0.8f, 0.85f, 1.0f, alpha, 1.0f, font_h * 0.35f);
            break;
        }
    }
}

#include <ctype.h>
#include <stdio.h>
#include <string.h>

/* MuKey (logical, platform-free) -> GLFW key code. Indexed by MuKey; order
 * must match the MuKey enum in mu/mu_input.h. */
static const int k_mu_key_to_glfw[MU_KEY_COUNT] = {
    GLFW_KEY_UNKNOWN,      /* MU_KEY_UNKNOWN */
    GLFW_KEY_ESCAPE,       /* MU_KEY_ESCAPE */
    GLFW_KEY_SPACE,        /* MU_KEY_SPACE */
    GLFW_KEY_TAB,          /* MU_KEY_TAB */
    GLFW_KEY_ENTER,        /* MU_KEY_ENTER */
    GLFW_KEY_BACKSPACE,    /* MU_KEY_BACKSPACE */
    GLFW_KEY_DELETE,       /* MU_KEY_DELETE */
    GLFW_KEY_INSERT,       /* MU_KEY_INSERT */
    GLFW_KEY_HOME,         /* MU_KEY_HOME */
    GLFW_KEY_END,          /* MU_KEY_END */
    GLFW_KEY_PAGE_UP,      /* MU_KEY_PAGE_UP */
    GLFW_KEY_PAGE_DOWN,    /* MU_KEY_PAGE_DOWN */
    GLFW_KEY_LEFT,         /* MU_KEY_LEFT */
    GLFW_KEY_RIGHT,        /* MU_KEY_RIGHT */
    GLFW_KEY_UP,           /* MU_KEY_UP */
    GLFW_KEY_DOWN,         /* MU_KEY_DOWN */
    GLFW_KEY_LEFT_SHIFT,   /* MU_KEY_LEFT_SHIFT */
    GLFW_KEY_RIGHT_SHIFT,  /* MU_KEY_RIGHT_SHIFT */
    GLFW_KEY_LEFT_CONTROL, /* MU_KEY_LEFT_CTRL */
    GLFW_KEY_RIGHT_CONTROL,/* MU_KEY_RIGHT_CTRL */
    GLFW_KEY_LEFT_ALT,     /* MU_KEY_LEFT_ALT */
    GLFW_KEY_RIGHT_ALT,    /* MU_KEY_RIGHT_ALT */
    GLFW_KEY_MINUS,        /* MU_KEY_MINUS */
    GLFW_KEY_EQUAL,        /* MU_KEY_EQUAL */
    GLFW_KEY_LEFT_BRACKET, /* MU_KEY_LEFT_BRACKET */
    GLFW_KEY_RIGHT_BRACKET,/* MU_KEY_RIGHT_BRACKET */
    GLFW_KEY_COMMA,        /* MU_KEY_COMMA */
    GLFW_KEY_PERIOD,       /* MU_KEY_PERIOD */
    GLFW_KEY_SLASH,        /* MU_KEY_SLASH */
    GLFW_KEY_SEMICOLON,    /* MU_KEY_SEMICOLON */
    GLFW_KEY_APOSTROPHE,   /* MU_KEY_APOSTROPHE */
    GLFW_KEY_BACKSLASH,    /* MU_KEY_BACKSLASH */
    GLFW_KEY_GRAVE_ACCENT, /* MU_KEY_GRAVE */
    GLFW_KEY_F1, GLFW_KEY_F2, GLFW_KEY_F3, GLFW_KEY_F4, GLFW_KEY_F5, GLFW_KEY_F6,
    GLFW_KEY_F7, GLFW_KEY_F8, GLFW_KEY_F9, GLFW_KEY_F10, GLFW_KEY_F11, GLFW_KEY_F12,
    GLFW_KEY_A, GLFW_KEY_B, GLFW_KEY_C, GLFW_KEY_D, GLFW_KEY_E, GLFW_KEY_F,
    GLFW_KEY_G, GLFW_KEY_H, GLFW_KEY_I, GLFW_KEY_J, GLFW_KEY_K, GLFW_KEY_L,
    GLFW_KEY_M, GLFW_KEY_N, GLFW_KEY_O, GLFW_KEY_P, GLFW_KEY_Q, GLFW_KEY_R,
    GLFW_KEY_S, GLFW_KEY_T, GLFW_KEY_U, GLFW_KEY_V, GLFW_KEY_W, GLFW_KEY_X,
    GLFW_KEY_Y, GLFW_KEY_Z,
    GLFW_KEY_0, GLFW_KEY_1, GLFW_KEY_2, GLFW_KEY_3, GLFW_KEY_4,
    GLFW_KEY_5, GLFW_KEY_6, GLFW_KEY_7, GLFW_KEY_8, GLFW_KEY_9,
};

static uint32_t slot_from_key(MuKey key)
{
    int scancode;
    if ((uint32_t)key >= (uint32_t)MU_KEY_COUNT) return MU_INPUT_SLOT_NONE;
    if (k_mu_key_to_glfw[key] == GLFW_KEY_UNKNOWN) return MU_INPUT_SLOT_NONE;
    scancode = glfwGetKeyScancode(k_mu_key_to_glfw[key]);
    return scancode < 0 ? MU_INPUT_SLOT_NONE : (uint32_t)scancode;
}

/* Fill the state's MuKey -> slot map so mu_input_key_down() works. */
static void fill_key_slots(MuInputState *state)
{
    uint32_t i;
    for (i = 0; i < (uint32_t)MU_KEY_COUNT; ++i)
    {
        const uint32_t slot = slot_from_key((MuKey)i);
        if (slot != MU_INPUT_SLOT_NONE)
            mu_input_key_set_slot(state, (MuKey)i, slot);
    }
}

/* ---- gamepads (polled; GLFW has no button events) ---------------------- */

static int find_free_pad_slot(const Platform *p)
{
    uint32_t slot;
    int jid;
    for (slot = 0; slot < MU_INPUT_MAX_PADS; ++slot)
    {
        bool used = false;
        for (jid = GLFW_JOYSTICK_1; jid <= GLFW_JOYSTICK_LAST; ++jid)
            if (p->pad_of_jid[jid] == (uint8_t)slot) { used = true; break; }
        if (!used) return (int)slot;
    }
    return -1;
}

static void poll_gamepads(Platform *p)
{
    int jid;
    for (jid = GLFW_JOYSTICK_1; jid <= GLFW_JOYSTICK_LAST; ++jid)
    {
        GLFWgamepadstate state;
        uint32_t axis, button;
        const bool is_pad = glfwJoystickIsGamepad(jid) == GLFW_TRUE &&
                            glfwGetGamepadState(jid, &state) == GLFW_TRUE;

        if (!is_pad)
        {
            if (p->pad_of_jid[jid] != 0xFFu)
            {
                const uint32_t slot = p->pad_of_jid[jid];
                mu_input_pad_connect(&p->state, slot, false, p->now_ns);
                memset(p->pad_prev[slot], 0, sizeof p->pad_prev[slot]);
                p->pad_of_jid[jid] = 0xFFu;
            }
            continue;
        }
        if (p->pad_of_jid[jid] == 0xFFu)
        {
            const int slot = find_free_pad_slot(p);
            if (slot < 0) continue; /* all 4 slots taken */
            p->pad_of_jid[jid] = (uint8_t)slot;
            memset(p->pad_prev[slot], 0, sizeof p->pad_prev[slot]);
            mu_input_pad_connect(&p->state, (uint32_t)slot, true, p->now_ns);
        }

        const uint32_t this_pad = p->pad_of_jid[jid];
        for (axis = 0; axis < MU_INPUT_PAD_AXES; ++axis)
            mu_input_pad_axis(&p->state, this_pad, axis, state.axes[axis]);

        for (button = 0; button <= (uint32_t)GLFW_GAMEPAD_BUTTON_LAST &&
                           button < MU_INPUT_PAD_BUTTONS;
             ++button)
        {
            const uint8_t down = (uint8_t)(state.buttons[button] == GLFW_PRESS);
            if (down != p->pad_prev[this_pad][button])
            {
                p->pad_prev[this_pad][button] = down;
                mu_input_push_pad_button(&p->state, this_pad, button, down != 0u,
                                         p->now_ns);
            }
        }
    }
}

/* ---- lifecycle --------------------------------------------------------- */

bool platform_init(Platform *p, GLFWwindow *window)
{
    double x = 0.0, y = 0.0;
    if (!p || !window) return false;
    memset(p, 0, sizeof *p);
    for (int jid = 0; jid <= GLFW_JOYSTICK_LAST; ++jid) p->pad_of_jid[jid] = 0xFFu;

    p->window = window;
    mu_input_init(&p->state);
    fill_key_slots(&p->state);
    mu_input_map_init(&p->map, MU_INPUT_MAX_ACTIONS);
    mu_input_actions_reset(&p->actions);
    glfwGetCursorPos(window, &x, &y);
    mu_input_mouse_warp(&p->state, (float)x, (float)y);
    p->now_ns = (uint64_t)(glfwGetTime() * 1e9);
    return true;
}

void platform_destroy(Platform *p)
{
    if (!p) return;
    /* Quill owns the GLFW window and calls glfwDestroyWindow/glfwTerminate
     * itself; the platform layer only adopted the window. */
    memset(p, 0, sizeof *p);
}

GLFWwindow *platform_window(const Platform *p) { return p ? p->window : NULL; }
bool platform_should_close(const Platform *p)
{
    return p && p->window && glfwWindowShouldClose(p->window) == GLFW_TRUE;
}
void platform_request_close(Platform *p)
{
    if (p && p->window) glfwSetWindowShouldClose(p->window, GLFW_TRUE);
}

/* ---- input ------------------------------------------------------------- */

void platform_push_key(Platform *p, uint32_t scancode, bool down)
{
    if (!p) return;
    p->now_ns = (uint64_t)(glfwGetTime() * 1e9);
    mu_input_push_control(&p->state, scancode, down, p->now_ns);
}

void platform_poll(Platform *p)
{
    double x = 0.0, y = 0.0;
    if (!p || !p->window) return;

    /* Single clock reading for the whole poll: callbacks (which fire inside
     * glfwPollEvents) and pad edges all share it, so events are attributed
     * to exactly one frame. */
    p->now_ns = (uint64_t)(glfwGetTime() * 1e9);
    glfwPollEvents();

    glfwGetCursorPos(p->window, &x, &y);
    mu_input_mouse_pos(&p->state, (float)x, (float)y);
    poll_gamepads(p);

    mu_input_frame_begin(&p->state, p->now_ns);
    mu_input_resolve(&p->state, &p->map, &p->actions, p->state.dt);
}

bool platform_key_down(const Platform *p, MuKey key)
{
    return p && mu_input_key_down(&p->state, key);
}
bool platform_key_pressed(const Platform *p, MuKey key)
{
    return p && mu_input_key_pressed(&p->state, key);
}
bool platform_key_released(const Platform *p, MuKey key)
{
    return p && mu_input_key_released(&p->state, key);
}
bool platform_mouse_down(const Platform *p, MuMouseButton button)
{
    return p && mu_input_mouse_button_down(&p->state, button);
}
bool platform_mouse_pressed(const Platform *p, MuMouseButton button)
{
    return p && mu_input_mouse_button_pressed(&p->state, button);
}
bool platform_mouse_released(const Platform *p, MuMouseButton button)
{
    return p && mu_input_mouse_button_released(&p->state, button);
}

/* ---- Vulkan surface ---------------------------------------------------- */

bool platform_create_surface(const Platform *p, VkInstance instance,
                             VkSurfaceKHR *out_surface)
{
    VkResult result;
    *out_surface = VK_NULL_HANDLE;
    if (!p || !p->window) return false;
    result = glfwCreateWindowSurface(instance, p->window, NULL, out_surface);
    if (result != VK_SUCCESS)
    {
        fprintf(stderr, "[platform] glfwCreateWindowSurface failed: %d\n",
                (int)result);
        *out_surface = VK_NULL_HANDLE;
        return false;
    }
    return true;
}

#include <GLFW/glfw3.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <sys/stat.h>
#include <ctype.h>

typedef struct App
{
    BufferManager bm;
    Document*     doc;
    FontSystem*   fs;
    VkRenderer*   vk;
    DrawList*     dl;
    FrameScratch* scratch;
    LineLayout    layouts[QUILL_MAX_VISIBLE];
    uint32_t      nlayouts;
    FrameParams   params;
    GLFWwindow*   window;
    Platform      platform; /* mu_input + GLFW backend (adopts `window`) */
    SelectionSet  ss;
    ModalState    modal;
    Picker*       picker;
    MotionConfig  cfg;
    uint32_t      size_px;
    uint32_t      scale;
    bool          dragging;
    bool          redraw;
    uint64_t      parse_due;
    float         view_top;
    float         target_top;
    float         scroll_vel;
    /* Horizontal scroll: target_x is what the scroll policy asks for, view_x
     * is where the view actually is (they only differ while springing in
     * dramatic mode), and params.scroll_x is fed the rendered value so the
     * renderer and hit-testing always agree on what is on screen. */
    float         target_x;
    float         view_x;
    float         scroll_x_vel;
    uint64_t      last_frame_ns;
    bool          animating;
    bool          blink_active;
    CursorAnim    cursor_anim[QUILL_MAX_CURSORS];
    VfxState      vfx;
    bool          search_open;
    char          search_query[256];
    uint32_t      search_len;
    int           search_dir;
    Terminal*     term;
    bool          term_active;
    bool          term_esc_pending;  /* saw Ctrl-\, waiting for Ctrl-n to exit */
    bool          term_skip_char;    /* key callback handled/suppressed this char */
    double        term_scroll_accum; /* fractional wheel/touchpad accumulator */
    char          root[1024];        /* picker root (folder given on the CLI) */
    bool          open_files_on_start; /* root was a directory: show the picker */
    /* Reusable clipboard buffer: copy/paste stage through here instead of
     * malloc/free on every operation. */
    char          clipboard_buf[QUILL_CLIPBOARD_CAP];
} App;

static const char SAMPLE_C[] =
"/* Quill -- a Vulkan text editor backed by mu_quill.\n"
" * Tree-sitter only: no LSP, no completion.\n"
" */\n"
"#include <stdio.h>\n"
"#include <stdint.h>\n"
"\n"
"typedef struct Point { float x, y; } Point;\n"
"\n"
"static float length(Point p)\n"
"{\n"
"    return sqrtf(p.x * p.x + p.y * p.y);\n"
"}\n"
"\n"
"int main(void)\n"
"{\n"
"    Point a = { 3.0f, 4.0f };\n"
"    const char* msg = \"hello, quill\";\n"
"    for (int i = 0; i < 10; ++i) {\n"
"        printf(\"%s %d: %.2f\\n\", msg, i, length(a));\n"
"    }\n"
"    return 0;\n"
"}\n";

static uint64_t app_now_ms(void)
{
    return (uint64_t)(mu_time_now() * 1000.0 / mu_time_freq());
}

static void note_edit(App* a)
{
    /* Small files reparse before the next render (0 ms). Large files use a
     * one-frame debounce; highlights stay visible (optimistic) meanwhile, so
     * this only affects how fast the edited span's color corrects, never
     * whether the region blanks. */
    a->parse_due = app_now_ms() + (a->doc->q.text_len <= 262144u ? 0u : 16u);
    a->redraw = true;
}

static uint32_t visible_rows(const App* a)
{
    float lh = font_line_height(a->fs);
    float status_h = lh + 16.0f;
    float h = (float)a->params.height > status_h ? (float)a->params.height - status_h : 0.0f;
    uint32_t rows = (uint32_t)(h / lh);
    return rows ? rows : 1u;
}

static float gutter_width(const App* a)
{
    uint32_t digits = 1u, t = a->doc->q.nlines ? a->doc->q.nlines : 1u;
    while (t >= 10u) { t /= 10u; digits++; }
    return a->params.line_numbers ? (float)digits * font_advance(a->fs) + 16.0f : 0.0f;
}

static void clamp_scroll(App* a)
{
    uint32_t n = a->doc->q.nlines ? a->doc->q.nlines : 1u;
    uint32_t rows = visible_rows(a);
    uint32_t max_top = n > rows ? n - rows : 0u;
    if (a->target_top > (float)max_top) a->target_top = (float)max_top;
    if (a->target_top < 0.0f) a->target_top = 0.0f;
    if (a->target_x < 0.0f) a->target_x = 0.0f;
    if (a->view_x < 0.0f) a->view_x = 0.0f;
}

static void set_target_top(App* a, float top)
{
    a->target_top = top;
    clamp_scroll(a);
    if ((a->cfg.dramatic ? a->cfg.dramatic_ms : a->cfg.scroll_ms) == 0u ||
        a->cfg.reduced_motion || a->cfg.style == MOTION_INSTANT)
    {
        a->view_top = a->target_top;
        a->scroll_vel = 0.0f;
    }
    a->redraw = true;
}

/* Cursor position within its line, measured with the renderer's own full-line
 * shaping: c.col is a byte offset, so tabs (which expand to their next stop)
 * and multi-byte UTF-8 would drift if this multiplied the nominal advance. */
typedef struct CursorMetrics
{
    float x;        /* cursor x inside the line, in pixels */
    float w;        /* cursor width (bar in Insert, cell in Normal) */
    float text_x;   /* left edge of the text area (after the gutter) */
    float text_w;   /* width of the text area */
} CursorMetrics;

static void cursor_metrics(const App* a, mu_quill_cursor c, CursorMetrics* m)
{
    uint8_t line[QUILL_MAX_LINE];
    uint32_t line_start = mu_quill_line_offset(&a->doc->q, c.line);
    uint32_t line_end = a->doc->q.text_len;
    uint32_t len;
    const ShapedGlyph* glyphs = NULL;
    uint32_t nglyphs = 0u;
    m->x = 0.0f;
    m->text_x = gutter_width(a) + 8.0f;
    m->text_w = (float)a->params.width > m->text_x ? (float)a->params.width - m->text_x : 0.0f;
    m->w = a->modal.mode == QMODE_INSERT ? 2.0f : font_advance(a->fs);
    if (c.line + 1u < a->doc->q.nlines)
        line_end = mu_quill_line_offset(&a->doc->q, c.line + 1u) - 1u;
    len = line_end - line_start;
    if (len > QUILL_MAX_LINE) len = QUILL_MAX_LINE;
    if (len == 0u) return;
    mu_quill_text(&a->doc->q, line_start, len, (char*)line);
    nglyphs = font_shape_line(a->fs, line, len, a->params.tab_width, &glyphs);
    m->x = font_line_x_for_byte(glyphs, nglyphs, c.col);
}

/* Dramatic camera: park the cursor at a fixed lead point of the viewport
 * instead of scrolling the minimum distance needed to reveal it, and let the
 * existing springs carry the view there. This is only a scroll *policy* -- it
 * writes the same target_top/scroll_x the normal path writes, so rendering,
 * hit-testing, selection and the cursor animation need no camera-aware code,
 * and the renderer's draw list keeps its final pixel coordinates.
 *
 * The 1/3 lead is what makes motion read as a camera pan rather than a jump:
 * every cursor move drags the page under a cursor that barely appears to
 * move. Clamped targets keep the page pinned at the top/left edges, so the
 * first and last screens of a file behave exactly like they do without it. */
static void dramatic_target(App* a)
{
    const SelCursor* p = ss_primary_const(&a->ss);
    mu_quill_cursor c = mu_quill_offset_to_cursor(&a->doc->q, p->head);
    uint32_t rows = visible_rows(a);
    CursorMetrics m;
    float lead_x = a->cfg.dramatic_lead_x;
    float lead_y = a->cfg.dramatic_lead_y;
    float top, scroll_x;

    if (lead_x < 0.0f) lead_x = 0.0f;
    if (lead_x > 0.5f) lead_x = 0.5f;
    if (lead_y < 0.0f) lead_y = 0.0f;
    if (lead_y > 0.5f) lead_y = 0.5f;

    top = (float)c.line - (float)rows * lead_y;
    if (top != a->target_top) set_target_top(a, top);
    else a->redraw = true;

    cursor_metrics(a, c, &m);
    scroll_x = m.x - lead_x * m.text_w;
    if (scroll_x < 0.0f) scroll_x = 0.0f;
    /* Never scroll past the end of the line: the last character stays at or
     * left of the right edge so short files do not drift into empty space. */
    if (scroll_x > m.x + m.w) scroll_x = m.x + m.w;
    if (scroll_x != a->target_x)
    {
        a->target_x = scroll_x;
        a->redraw = true;
    }
}

static void ensure_cursor_visible(App* a)
{
    const SelCursor* p;
    mu_quill_cursor c;
    uint32_t rows;
    float top;
    CursorMetrics m;

    if (a->cfg.dramatic)
    {
        dramatic_target(a);
        return;
    }

    p = ss_primary_const(&a->ss);
    c = mu_quill_offset_to_cursor(&a->doc->q, p->head);
    rows = visible_rows(a);
    top = a->target_top;
    if ((float)c.line < top) top = (float)c.line;
    else if ((float)c.line >= top + (float)rows) top = (float)c.line - (float)rows + 1.0f;
    if (top != a->target_top) set_target_top(a, top);

    /* Scroll by the smallest amount in either direction, so moving left off
     * the viewport reveals that character without resetting the whole line. */
    cursor_metrics(a, c, &m);
    {
        float scroll_x = a->target_x;
        if (m.x < scroll_x)
            scroll_x = m.x;
        else if (m.text_w > m.w && m.x + m.w > scroll_x + m.text_w)
            scroll_x = m.x + m.w - m.text_w;
        if (scroll_x < 0.0f) scroll_x = 0.0f;
        if (scroll_x != a->target_x)
        {
            a->target_x = scroll_x;
            a->redraw = true;
        }
    }
}

static void sync_after_edit(App* a)
{
    ss_sync_doc(&a->ss, a->doc);
    ensure_cursor_visible(a);
    note_edit(a);
    if (a->modal.mode == QMODE_NORMAL && a->modal.auto_save_on_mode_change &&
        a->doc && a->doc->dirty && a->doc->path[0])
    {
        doc_save_file(a->doc, NULL);
    }
}

/* Flush the live scroll position into the active Document so it survives a
 * buffer switch or a session save. */
static void save_current_view(App* a)
{
    if (!a->doc) return;
    a->doc->view_top = a->target_top;
    a->doc->scroll_x = a->target_x;
}

/* Switch the active buffer, preserving each buffer's own scroll position. */
static void app_set_doc(App* a, Document* d)
{
    if (!d) return;
    if (d != a->doc)
    {
        if (a->doc)
        {
            if (a->modal.mode != QMODE_NORMAL)
                modal_escape(&a->modal, a->doc, &a->ss);
            save_current_view(a);
            ss_sync_doc(&a->ss, a->doc);
            if (a->cfg.auto_save_on_buffer_switch && a->doc->dirty && a->doc->path[0])
                doc_save_file(a->doc, NULL);
        }
        a->doc = d;
        {
            uint32_t i;
            for (i = 0u; i < a->bm.count; ++i)
                if (a->bm.docs[i] == d) { a->bm.current = i; break; }
        }
        a->view_top = a->target_top = d->view_top;
        a->scroll_vel = 0.0f;
        a->target_x = a->view_x = a->params.scroll_x = d->scroll_x;
        clamp_scroll(a);
    }
    ss_from_doc(&a->ss, d);
    if (a->picker) picker_set_doc(a->picker, d);
    ensure_cursor_visible(a);
    a->redraw = true;
}

/* ---- integrated terminal ------------------------------------------------ */

static void term_grid_size(App* a, uint32_t* cols, uint32_t* rows)
{
    float advance = font_advance(a->fs);
    float lh = font_line_height(a->fs);
    float status_h = lh + 16.0f;
    float h = (float)a->params.height > status_h ? (float)a->params.height - status_h : 0.0f;
    *cols = advance > 0.0f ? (uint32_t)((float)a->params.width / advance) : 80u;
    *rows = lh > 0.0f ? (uint32_t)(h / lh) : 24u;
    if (*cols < 1u) *cols = 1u;
    if (*rows < 1u) *rows = 1u;
}

static void term_open(App* a)
{
    uint32_t cols, rows;
    if (a->term) { a->term_active = true; a->redraw = true; return; }
    term_grid_size(a, &cols, &rows);
    a->term = terminal_create(cols, rows);
    if (!a->term) return;
    a->term_active = true;
    a->term_esc_pending = false;
    a->redraw = true;
}

static void term_close(App* a)
{
    if (a->term) { terminal_destroy(a->term); a->term = NULL; }
    a->term_active = false;
    a->term_esc_pending = false;
    a->redraw = true;
}

static void render_term_status(App* a)
{
    float lh = font_line_height(a->fs);
    float status_h = lh + 16.0f;
    float sy = (float)a->params.height - status_h;
    float bg[4], fg[4], accent[4];
    char status[300];
    int len;
    quill_color_linear(QUILL_THEME.status_bg, bg);
    quill_color_linear(QUILL_THEME.status_fg, fg);
    quill_color_linear(QUILL_THEME.accent, accent);
    frame_rect(a->dl, 0.0f, sy, (float)a->params.width, status_h, bg);
    len = snprintf(status, sizeof status, "TERMINAL  %s%s  %s",
                   terminal_title(a->term),
                   terminal_exited(a->term) ? "  [exited]" : "",
                   terminal_scrolled(a->term) ? "[scroll]  " : "");
    if (len < 0) len = 0;
    frame_text(a->fs, a->dl, status, (uint32_t)len, 8.0f,
               sy + (status_h - lh) * 0.5f + font_baseline(a->fs), fg, (float)a->params.width - 8.0f);
    (void)accent;
}

static void open_picker_source_items(App* a, Picker* picker, PickerSource src, uint32_t max_items);

static Picker* ensure_picker(App* a)
{
    if (!a->picker)
    {
        a->picker = (Picker*)MU_CALLOC(1u, sizeof *a->picker);
        if (!a->picker) return NULL;
        picker_init(a->picker, a->doc, a->root[0] ? a->root : NULL);
    }
    return a->picker;
}

static bool is_word_byte(uint8_t c)
{
    if (c >= 0x80u) return true; /* non-ASCII bytes belong to the word */
    return c == '_' || isalnum((int)c) != 0;
}

static bool doc_byte_at(const Document* d, uint32_t off, uint8_t* out)
{
    if (off >= d->q.text_len) return false;
    mu_quill_text(&d->q, off, 1u, (char*)out);
    return true;
}

/* Seed for Space s w: the word under the primary cursor, or the visual
 * selection when there is one (so a selected identifier, or a phrase, can be
 * grepped as-is). The result is trimmed, single-line and literal -- the picker
 * grep is a case-insensitive substring search, not a regex -- so nothing needs
 * escaping. Returns false when there is nothing useful to search for. */
static bool word_under_cursor(App* a, char* out, size_t cap)
{
    const SelCursor* p;
    uint32_t start, end;
    uint8_t left = 0u, right = 0u;
    size_t len, skip;

    if (!a->doc || cap < 2u) return false;
    out[0] = 0;
    p = ss_primary_const(&a->ss);

    if (ss_min(p) != ss_max(p) || (a->modal.mode == QMODE_VISUAL && p->anchor != p->head))
    {
        start = ss_min(p);
        end = ss_max(p);
        /* Visual char mode is inclusive of the head character. */
        if (a->modal.mode == QMODE_VISUAL && end < a->doc->q.text_len) end++;
    }
    else
    {
        uint32_t anchor = p->head;
        /* quill_word_range() only reports the byte *before* a cursor that sits
         * on whitespace, punctuation or the end of the line, so resolve the
         * word from the word byte itself: the one under the cursor, else the
         * one it sits just past. In a blank column there is no word at all and
         * Space s w opens a plain grep prompt instead of searching for a
         * single stray character. */
        if (!(doc_byte_at(a->doc, p->head, &right) && is_word_byte(right)))
        {
            if (p->head == 0u) return false;
            if (!doc_byte_at(a->doc, p->head - 1u, &left) || !is_word_byte(left)) return false;
            anchor = p->head - 1u;
        }
        quill_word_range(a->doc, anchor, &start, &end);
        if (end <= start) return false;
    }

    len = end - start;
    if (len > cap - 1u) len = cap - 1u;
    mu_quill_text(&a->doc->q, start, (uint32_t)len, out);
    out[len] = 0;

    /* Grep is line oriented: stop at the first line break. */
    for (skip = 0u; skip < len; ++skip)
        if (out[skip] == '\n' || out[skip] == '\r') { out[skip] = 0; len = skip; break; }
    /* Trim the blanks a selection may carry on either edge. */
    while (len > 0u && isspace((unsigned char)out[len - 1u])) out[--len] = 0;
    skip = 0u;
    while (skip < len && isspace((unsigned char)out[skip])) skip++;
    if (skip > 0u) memmove(out, out + skip, len - skip + 1u);
    return out[0] != 0;
}

static void open_picker_source(App* a, PickerSource src, uint32_t max_items)
{
    Picker* picker = ensure_picker(a);
    if (picker) open_picker_source_items(a, picker, src, max_items);
}

/* Same as open_picker_source(), but seeds the query first (Space s w). */
static void open_picker_query(App* a, PickerSource src, const char* query)
{
    Picker* picker = ensure_picker(a);
    if (!picker) return;
    picker_open_query(picker, src, query);
    a->redraw = true;
}

static void open_picker_source_items(App* a, Picker* picker, PickerSource src, uint32_t max_items)
{
    if (src == PSRC_BUFFERS)
    {
        PickerItem items[QUILL_MAX_BUFFERS];
        uint32_t i;
        for (i = 0u; i < a->bm.count; ++i)
        {
            memset(&items[i], 0, sizeof items[i]);
            snprintf(items[i].label, sizeof items[i].label, "%.240s%s", a->bm.docs[i]->path[0] ? a->bm.docs[i]->path : "[No Name]", a->bm.docs[i]->dirty ? " *" : "");
            snprintf(items[i].path, sizeof items[i].path, "%s", a->bm.docs[i]->path);
            items[i].offset = i;
        }
        picker_open_items(picker, src, items, a->bm.count);
    }
    else if (src == PSRC_RECENT)
    {
        PickerItem items[QUILL_MAX_BUFFERS];
        uint32_t i, n = a->bm.nrecent;
        if (max_items != 0u && n > max_items) n = max_items;
        for (i = 0u; i < n; ++i)
        {
            memset(&items[i], 0, sizeof items[i]);
            snprintf(items[i].label, sizeof items[i].label, "%.250s", a->bm.recent[i]);
            snprintf(items[i].path, sizeof items[i].path, "%s", a->bm.recent[i]);
        }
        picker_open_items(picker, src, items, n);
    }
    else
        picker_open(picker, src);
    a->redraw = true;
}

/* Space s w: live grep seeded with the word under the cursor. With nothing to
 * search for (empty buffer, cursor in blank space) it degrades to the plain
 * grep prompt rather than doing nothing. */
static void open_picker_grep_word(App* a)
{
    char word[128];
    if (!ensure_picker(a)) return;
    if (!word_under_cursor(a, word, sizeof word))
    {
        open_picker_source(a, PSRC_GREP, 0u);
        return;
    }
    open_picker_query(a, PSRC_GREP, word);
}

static void execute_command(App* a, const char* cmd)
{
    if (strcmp(cmd, "Save") == 0) doc_save_file(a->doc, NULL);
    else if (strcmp(cmd, "Save and Quit") == 0)
    {
        doc_save_file(a->doc, NULL);
        if (a->window) glfwSetWindowShouldClose(a->window, 1);
    }
    else if (strcmp(cmd, "Quit") == 0) { if (a->window) glfwSetWindowShouldClose(a->window, 1); }
    else if (strcmp(cmd, "Next Buffer") == 0)
    {
        if (a->bm.count > 1u)
        {
            uint32_t next = (a->bm.current + 1u) % a->bm.count;
            bm_switch(&a->bm, next);
            app_set_doc(a, bm_current(&a->bm));
        }
    }
    else if (strcmp(cmd, "Previous Buffer") == 0)
    {
        if (a->bm.count > 1u)
        {
            uint32_t prev = (a->bm.current + a->bm.count - 1u) % a->bm.count;
            bm_switch(&a->bm, prev);
            app_set_doc(a, bm_current(&a->bm));
        }
    }
    else if (strcmp(cmd, "Close Buffer") == 0)
    {
        if (a->bm.count > 0u)
        {
            uint32_t cur = a->bm.current;
            if (a->modal.mode != QMODE_NORMAL && a->doc)
                modal_escape(&a->modal, a->doc, &a->ss);
            if (a->cfg.auto_save_on_buffer_switch && a->doc && a->doc->dirty && a->doc->path[0])
                doc_save_file(a->doc, NULL);
            bm_close(&a->bm, cur);
            a->doc = NULL;
            if (a->bm.count > 0u)
                app_set_doc(a, bm_current(&a->bm));
            else
                app_set_doc(a, bm_open(&a->bm, NULL));
        }
    }
    else if (strcmp(cmd, "Toggle Line Numbers") == 0) a->params.line_numbers = !a->params.line_numbers;
    else if (strcmp(cmd, "Dramatic Mode") == 0)
    {
        a->cfg.dramatic = !a->cfg.dramatic;
        /* Turning it off drops the view exactly where the minimal-scroll
         * policy expects it, instead of leaving it mid-slide. */
        if (!a->cfg.dramatic)
        {
            a->target_x = a->view_x;
            a->scroll_x_vel = 0.0f;
            ensure_cursor_visible(a);
        }
    }
    else if (strcmp(cmd, "Zoom In") == 0) { if (a->size_px < 64u) { a->size_px += 2u; font_set_size(a->fs, a->size_px, a->scale); } }
    else if (strcmp(cmd, "Zoom Out") == 0) { if (a->size_px > 8u) { a->size_px -= 2u; font_set_size(a->fs, a->size_px, a->scale); } }
    else if (strcmp(cmd, "Find Files") == 0) open_picker_source(a, PSRC_FILES, 0u);
    else if (strcmp(cmd, "Buffers") == 0) open_picker_source(a, PSRC_BUFFERS, 0u);
    else if (strcmp(cmd, "Live Grep") == 0) open_picker_source(a, PSRC_GREP, 0u);
    else if (strcmp(cmd, "Live Grep Word Under Cursor") == 0) open_picker_grep_word(a);
    else if (strcmp(cmd, "Document Symbols") == 0) open_picker_source(a, PSRC_SYMBOLS, 0u);
    else if (strcmp(cmd, "Project Symbols") == 0) open_picker_source(a, PSRC_PROJECT_SYMBOLS, 0u);
    else if (strcmp(cmd, "Recent Files") == 0) open_picker_source(a, PSRC_RECENT, 0u);
    else if (strcmp(cmd, "Keymaps") == 0) open_picker_source(a, PSRC_KEYMAPS, 0u);
    else if (strcmp(cmd, "Help") == 0) open_picker_source(a, PSRC_HELP, 0u);
    else if (strncmp(cmd, "Cursor VFX: ", 12u) == 0)
    {
        a->cfg.vfx_modes = vfx_parse_modes(cmd + 12);
        vfx_reset(&a->vfx);
    }
    else if (strncmp(cmd, "Editor Opacity: ", 16u) == 0)
    {
        float op = (float)atoi(cmd + 16) / 100.0f;
        if (op < 0.0f) op = 0.0f;
        if (op > 1.0f) op = 1.0f;
        a->cfg.editor_opacity = op;
    }
    else if (strcmp(cmd, "Background Image: None") == 0)
    {
        a->cfg.background_image[0] = 0;
        if (a->vk) vk_render_set_background(a->vk, NULL, a->cfg.background_fit);
    }
    else if (strcmp(cmd, "Theme: Reload") == 0)
    {
        theme_load_file(a->cfg.theme);
    }
    else if (strcmp(cmd, "Theme: Default") == 0)
    {
        a->cfg.theme[0] = 0;
        theme_reset();
    }
    else if (strcmp(cmd, "Terminal: Open") == 0) term_open(a);
    else if (strcmp(cmd, "Terminal: Close") == 0) term_close(a);
    a->redraw = true;
}

static void accept_picker(App* a)
{
    const PickerItem* it = &a->picker->result;
    if (a->picker->source == PSRC_COMMANDS)
    {
        execute_command(a, it->label);
        return;
    }
    if (a->picker->source == PSRC_BUFFERS)
    {
        bm_switch(&a->bm, it->offset);
        app_set_doc(a, bm_current(&a->bm));
        return;
    }
    if (it->path[0])
    {
        char full[1024];
        Document* d;
        if (it->path[0] == '/') snprintf(full, sizeof full, "%s", it->path);
        else snprintf(full, sizeof full, "%s/%s", a->picker->root, it->path);
        d = bm_open(&a->bm, full);
        if (d)
        {
            app_set_doc(a, d);
            if (it->offset > 0u || it->line > 0u)
            {
                uint32_t off = it->offset;
                if (off == 0u && it->line > 0u)
                    off = mu_quill_line_offset(&d->q, it->line);
                ss_single(&a->ss, off);
                ss_sync_doc(&a->ss, d);
                ensure_cursor_visible(a);
            }
        }
    }
    else if (a->picker->source == PSRC_SYMBOLS && it->offset > 0u)
    {
        ss_single(&a->ss, it->offset);
        ss_sync_doc(&a->ss, a->doc);
        ensure_cursor_visible(a);
    }
    a->redraw = true;
}

static void handle_request(App* a)
{
    QRequest r = a->modal.request;
    uint32_t rows = visible_rows(a);
    const SelCursor* p = ss_primary_const(&a->ss);
    mu_quill_cursor c = mu_quill_offset_to_cursor(&a->doc->q, p->head);
    a->modal.request = QREQ_NONE;
    switch (r)
    {
    case QREQ_PICKER_FILES: open_picker_source(a, PSRC_FILES, 0u); break;
    case QREQ_PICKER_BUFFERS: open_picker_source(a, PSRC_BUFFERS, 0u); break;
    case QREQ_PICKER_GREP: open_picker_source(a, PSRC_GREP, 0u); break;
    case QREQ_PICKER_GREP_WORD: open_picker_grep_word(a); break;
    case QREQ_PICKER_SYMBOLS: open_picker_source(a, PSRC_SYMBOLS, 0u); break;
    case QREQ_PICKER_PROJECT_SYMBOLS: open_picker_source(a, PSRC_PROJECT_SYMBOLS, 0u); break;
    case QREQ_PICKER_RECENT: open_picker_source(a, PSRC_RECENT, 5u); break; /* top five recents */
    case QREQ_PICKER_COMMANDS: open_picker_source(a, PSRC_COMMANDS, 0u); break;
    case QREQ_PICKER_KEYMAPS: open_picker_source(a, PSRC_KEYMAPS, 0u); break;
    case QREQ_PICKER_HELP: open_picker_source(a, PSRC_HELP, 0u); break;
    case QREQ_SEARCH_FWD:
    case QREQ_SEARCH_REV:
        a->search_open = true;
        a->search_len = 0u;
        a->search_query[0] = 0;
        a->search_dir = r == QREQ_SEARCH_FWD ? 1 : -1;
        break;
    case QREQ_SAVE: doc_save_file(a->doc, NULL); break;
    case QREQ_QUIT: if (a->window) glfwSetWindowShouldClose(a->window, 1); break;
    case QREQ_TOGGLE_LINE_NUMBERS: a->params.line_numbers = !a->params.line_numbers; break;
    case QREQ_SCROLL_CENTER: set_target_top(a, (float)c.line - (float)rows * 0.5f); break;
    case QREQ_SCROLL_TOP: set_target_top(a, (float)c.line); break;
    case QREQ_SCROLL_BOTTOM: set_target_top(a, (float)c.line - (float)rows + 1.0f); break;
    case QREQ_CYCLE_VFX:
    {
        static const uint32_t cycle[] = { VFX_NONE, VFX_RAILGUN, VFX_TORPEDO, VFX_PIXIEDUST,
                                          VFX_SONICBOOM, VFX_RIPPLE, VFX_WIREFRAME,
                                          VFX_COMET, VFX_EMBER, VFX_AURORA, VFX_GLITCH, VFX_PULSE,
                                          VFX_SNOW, VFX_CONFETTI, VFX_SPARK, VFX_SMOKE,
                                          VFX_SHOCKWAVE, VFX_HALO };
        uint32_t i, n = sizeof cycle / sizeof cycle[0], next = VFX_NONE;
        for (i = 0u; i < n; ++i)
            if (a->cfg.vfx_modes == cycle[i]) { next = cycle[(i + 1u) % n]; break; }
        a->cfg.vfx_modes = next;
        vfx_reset(&a->vfx);
        break;
    }
    case QREQ_TERMINAL: term_open(a); break;
    default: break;
    }
    a->redraw = true;
}

static void search_key(App* a, int key, int mods)
{
    (void)mods;
    if (key == GLFW_KEY_ESCAPE)
    {
        a->search_open = false;
    }
    else if (key == GLFW_KEY_ENTER || key == GLFW_KEY_KP_ENTER)
    {
        a->search_open = false;
        modal_search_set(&a->modal, a->search_query, a->search_dir);
        modal_search_next(&a->modal, a->doc, &a->ss, a->search_dir);
        ensure_cursor_visible(a);
    }
    else if (key == GLFW_KEY_BACKSPACE)
    {
        if (a->search_len > 0u)
        {
            a->search_len--;
            while (a->search_len > 0u && (a->search_query[a->search_len] & 0xC0) == 0x80)
                a->search_len--;
            a->search_query[a->search_len] = 0;
        }
    }
    a->redraw = true;
}

static void search_char(App* a, unsigned int cp)
{
    char utf8[4];
    uint32_t n = 0u;
    if (cp < 0x80u) utf8[n++] = (char)cp;
    else if (cp < 0x800u) { utf8[n++] = (char)(0xC0u | (cp >> 6)); utf8[n++] = (char)(0x80u | (cp & 63)); }
    else if (cp < 0x10000u) { utf8[n++] = (char)(0xE0u | (cp >> 12)); utf8[n++] = (char)(0x80u | ((cp >> 6) & 63)); utf8[n++] = (char)(0x80u | (cp & 63)); }
    else { utf8[n++] = (char)(0xF0u | (cp >> 18)); utf8[n++] = (char)(0x80u | ((cp >> 12) & 63)); utf8[n++] = (char)(0x80u | ((cp >> 6) & 63)); utf8[n++] = (char)(0x80u | (cp & 63)); }
    if (a->search_len + n >= sizeof a->search_query) return;
    memcpy(a->search_query + a->search_len, utf8, n);
    a->search_len += n;
    a->search_query[a->search_len] = 0;
    a->redraw = true;
}

static uint32_t line_start_offset(App* a, uint32_t off)
{
    uint32_t i;
    if (off > a->doc->q.text_len) off = a->doc->q.text_len;
    for (i = off; i > 0u; --i)
    {
        char ch;
        mu_quill_text(&a->doc->q, i - 1u, 1u, &ch);
        if (ch == '\n') return i;
    }
    return 0u;
}

static uint32_t line_end_offset(App* a, uint32_t off)
{
    uint32_t i;
    if (off > a->doc->q.text_len) off = a->doc->q.text_len;
    for (i = off; i < a->doc->q.text_len; ++i)
    {
        char ch;
        mu_quill_text(&a->doc->q, i, 1u, &ch);
        if (ch == '\n') return i;
    }
    return a->doc->q.text_len;
}

static void set_ranges_for_clipboard(App* a, const uint32_t* starts, const uint32_t* ends)
{
    uint32_t i;
    for (i = 0u; i < a->ss.count; ++i)
    {
        a->ss.c[i].anchor = starts[i];
        a->ss.c[i].head = ends[i];
        a->ss.c[i].anim_valid = false;
    }
    ss_normalize(&a->ss);
}

/* ---- clipboard ---------------------------------------------------------- */

/* Copy `len` bytes of `src` (NUL-terminated) into the reusable clipboard
 * buffer, discarding whatever was there before. No malloc is involved.
 * Returns a NUL-terminated pointer into a->clipboard_buf, or NULL if `src`
 * is NULL. The buffer is reused on every call, so the previous content is
 * simply overwritten -- no allocator latency on copy or paste.
 *
 * `glfwSetClipboardString` copies the string internally (on Wayland it keeps
 * a local mirror via wl_data_source), so the staged buffer only needs to be
 * valid during this call. */
static const char* clipboard_stage(App* a, const char* src, uint32_t len)
{
    if (!src) return NULL;
    if (len >= QUILL_CLIPBOARD_CAP) len = QUILL_CLIPBOARD_CAP - 1u;
    memcpy(a->clipboard_buf, src, len);
    a->clipboard_buf[len] = '\0';
    return a->clipboard_buf;
}

/* Set the system clipboard from a NUL-terminated string. Guarded so we never
 * call GLFW with a NULL window or a NULL string. On Wayland this goes through
 * wl_data_device_set_selection, which requires a valid event serial; all
 * call sites are inside key/button callbacks so a serial is current. */
static bool clipboard_set(GLFWwindow* w, const char* text)
{
    if (!w || !text) return false;
    glfwSetClipboardString(w, text);
    return true;
}

/* Copy the system clipboard contents into the reusable buffer (no malloc).
 * Returns byte length, or -1 if unavailable/empty. Copies immediately to
 * avoid a use-after-free: glfwGetClipboardString() points at GLFW-internal
 * storage that is freed on the next clipboard-set call. */
static int clipboard_get(App* a, GLFWwindow* w)
{
    const char* s;
    uint32_t len;
    if (!w) return -1;
    s = glfwGetClipboardString(w);
    if (!s) return -1;
    len = (uint32_t)strlen(s);
    if (len == 0u) return -1;
    return clipboard_stage(a, s, len) ? (int)len : -1;
}

static bool copy_selection_to_clipboard(App* a, bool cut)
{
    uint32_t starts[QUILL_MAX_CURSORS], ends[QUILL_MAX_CURSORS];
    uint32_t total = 0u, i, at = 0u;

    if (!a->window) return false;
    if (a->ss.count == 0u) return false;

    for (i = 0u; i < a->ss.count; ++i)
    {
        starts[i] = ss_min(&a->ss.c[i]);
        ends[i] = ss_max(&a->ss.c[i]);
        if (starts[i] == ends[i])
        {
            starts[i] = line_start_offset(a, a->ss.c[i].head);
            ends[i] = line_end_offset(a, a->ss.c[i].head);
            if (ends[i] < a->doc->q.text_len) ends[i]++;
        }
        if (i > 0u)
        {
            total += 1u;
        }
        total += ends[i] - starts[i];
    }

    if (total < QUILL_CLIPBOARD_CAP)
    {
        /* Fast path: stage into the reusable buffer, no heap at all. */
        for (i = 0u; i < a->ss.count; ++i)
        {
            uint32_t len = ends[i] - starts[i];
            if (i > 0u) a->clipboard_buf[at++] = '\n';
            mu_quill_text(&a->doc->q, starts[i], len, a->clipboard_buf + at);
            at += len;
        }
        a->clipboard_buf[at] = '\0';
        clipboard_set(a->window, a->clipboard_buf);
    }
    else
    {
        /* Rare path: a single copy larger than the reusable buffer.
         * Allocate once instead of silently truncating. */
        char* data = (char*)MU_MALLOC((size_t)total + 1u);
        if (!data) return false;
        for (i = 0u; i < a->ss.count; ++i)
        {
            uint32_t len = ends[i] - starts[i];
            if (i > 0u) data[at++] = '\n';
            mu_quill_text(&a->doc->q, starts[i], len, data + at);
            at += len;
        }
        data[at] = '\0';
        clipboard_set(a->window, data);
        MU_FREE(data);
    }
    if (cut)
    {
        set_ranges_for_clipboard(a, starts, ends);
        ss_replace_all(&a->ss, a->doc, "", 0u, app_now_ms());
        sync_after_edit(a);
    }
    a->redraw = true;
    return true;
}

static bool paste_clipboard(App* a)
{
    const char* s;
    size_t len;
    if (!a->window || !a->doc) return false;
    s = glfwGetClipboardString(a->window);
    if (!s) return false;
    len = strlen(s);
    if (len == 0u) return false;
    if (!ss_replace_all(&a->ss, a->doc, s, (uint32_t)len, app_now_ms()))
        return false;
    sync_after_edit(a);
    a->redraw = true;
    return true;
}

static bool term_copy_clipboard(App* a)
{
    char* text;
    if (!a->window || !a->term) return false;
    text = terminal_selection_text(a->term);
    if (!text) return false;
    clipboard_set(a->window, clipboard_stage(a, text, (uint32_t)strlen(text)));
    MU_FREE(text);
    a->redraw = true;
    return true;
}

static bool term_paste_clipboard(App* a)
{
    int len;
    if (!a->window || !a->term) return false;
    len = clipboard_get(a, a->window);
    if (len < 0) return false;
    terminal_paste(a->term, a->clipboard_buf, (size_t)len);
    a->redraw = true;
    return true;
}

static void app_on_key(App* a, int key, int scancode, int action, int mods)
{
    bool ctrl = (mods & GLFW_MOD_CONTROL) != 0;
    bool alt = (mods & GLFW_MOD_ALT) != 0;
    bool shift = (mods & GLFW_MOD_SHIFT) != 0;
    uint64_t now = app_now_ms();
    (void)scancode;
    if (action != GLFW_PRESS && action != GLFW_REPEAT) return;

    /* GLFW delivers the Unicode character after the key callback. This flag
     * belongs to that one key event, not to the terminal session: leaving it
     * set after a chord which produces no char would swallow a later key. */
    a->term_skip_char = false;

    if (a->term_active && a->term)
    {
        /* Standard terminal clipboard chords. Keep plain Ctrl-C as SIGINT and
         * plain Ctrl-V as the shell's quoted-insert command. */
        if ((ctrl && shift && key == GLFW_KEY_C) ||
            (ctrl && !shift && key == GLFW_KEY_INSERT))
        {
            term_copy_clipboard(a);
            a->term_skip_char = true;
            return;
        }
        if ((ctrl && shift && key == GLFW_KEY_V) ||
            (shift && !ctrl && !alt && key == GLFW_KEY_INSERT))
        {
            term_paste_clipboard(a);
            a->term_skip_char = true;
            return;
        }
        /* Ctrl+: is the terminal toggle. While the terminal is focused it
         * returns to the editor; the shell keeps running. Suppress the ':'
         * char callback as well, or it would immediately open the palette. */
        if (ctrl && key == GLFW_KEY_SEMICOLON)
        {
            a->term_active = false;
            a->term_esc_pending = false;
            a->term_skip_char = true;
            a->redraw = true;
            return;
        }
        /* <C-\><C-n> returns to the editor (Neovim convention). A lone C-\
         * followed by anything else is forwarded to the shell. */
        if (a->term_esc_pending)
        {
            a->term_esc_pending = false;
            if (ctrl && key == GLFW_KEY_N) { a->term_active = false; a->redraw = true; return; }
            terminal_send_key(a->term, GLFW_KEY_BACKSLASH, GLFW_MOD_CONTROL);
        }
        if (ctrl && key == GLFW_KEY_BACKSLASH) { a->term_esc_pending = true; return; }
        if (key == GLFW_KEY_PAGE_UP && ((mods & GLFW_MOD_SHIFT) || !terminal_is_altscreen(a->term)))
        { terminal_scroll(a->term, (int)visible_rows(a)); a->redraw = true; return; }
        if (key == GLFW_KEY_PAGE_DOWN && ((mods & GLFW_MOD_SHIFT) || terminal_scrolled(a->term)))
        { terminal_scroll(a->term, -(int)visible_rows(a)); a->redraw = true; return; }
        /* Plain printable positions defer to the char callback (layout-aware).
         * Ctrl+Alt is AltGr on many layouts and must defer too: on Bépo, for
         * example, AltGr+X produces '{', not a physical Ctrl+Alt+X chord.
         * Plain Ctrl and Alt keep their normal terminal key encodings. */
        if (((key >= GLFW_KEY_SPACE && key <= GLFW_KEY_GRAVE_ACCENT) || key == GLFW_KEY_UNKNOWN)
            && ((!ctrl && !alt) || (ctrl && alt)))
            return;
        terminal_send_key(a->term, key, mods);
        a->term_skip_char = true;
        return;
    }

    if (a->picker && a->picker->open)
    {
        bool was = a->picker->open;
        picker_key(a->picker, key, mods);
        if (was && !a->picker->open && a->picker->accepted)
            accept_picker(a);
        a->redraw = true;
        return;
    }
    if (a->search_open)
    {
        search_key(a, key, mods);
        return;
    }

    if (ctrl && !alt)
    {
        switch (key)
        {
        case GLFW_KEY_C:
            if (a->modal.mode == QMODE_INSERT)
            {
                modal_escape(&a->modal, a->doc, &a->ss);
                sync_after_edit(a);
                a->redraw = true;
                return;
            }
            copy_selection_to_clipboard(a, false);
            return;
        case GLFW_KEY_X: copy_selection_to_clipboard(a, true); return;
        case GLFW_KEY_V: paste_clipboard(a); return;
        case GLFW_KEY_S: doc_save_file(a->doc, NULL); a->redraw = true; return;
        case GLFW_KEY_P: open_picker_source(a, PSRC_FILES, 0u); return;
        case GLFW_KEY_D: { int n = (int)(visible_rows(a) / 2u); modal_scroll(&a->modal, a->doc, &a->ss, n, visible_rows(a)); set_target_top(a, a->target_top + (float)n); a->redraw = true; return; }
        case GLFW_KEY_U: { int n = (int)(visible_rows(a) / 2u); modal_scroll(&a->modal, a->doc, &a->ss, -n, visible_rows(a)); set_target_top(a, a->target_top - (float)n); a->redraw = true; return; }
        case GLFW_KEY_F: { int n = (int)visible_rows(a); modal_scroll(&a->modal, a->doc, &a->ss, n, visible_rows(a)); set_target_top(a, a->target_top + (float)n); a->redraw = true; return; }
        case GLFW_KEY_B: { int n = (int)visible_rows(a); modal_scroll(&a->modal, a->doc, &a->ss, -n, visible_rows(a)); set_target_top(a, a->target_top - (float)n); a->redraw = true; return; }
        case GLFW_KEY_EQUAL: case GLFW_KEY_KP_ADD: execute_command(a, "Zoom In"); return;
        case GLFW_KEY_MINUS: case GLFW_KEY_KP_SUBTRACT: execute_command(a, "Zoom Out"); return;
        case GLFW_KEY_SEMICOLON:
            term_open(a);
            a->term_skip_char = true; /* don't type ':' into the new terminal */
            return;
        default: break;
        }
    }
    if (key == GLFW_KEY_PAGE_DOWN)
    {
        { int n = (int)visible_rows(a); modal_scroll(&a->modal, a->doc, &a->ss, n, visible_rows(a)); set_target_top(a, a->target_top + (float)n); }
        a->redraw = true;
        return;
    }
    if (key == GLFW_KEY_PAGE_UP)
    {
        { int n = (int)visible_rows(a); modal_scroll(&a->modal, a->doc, &a->ss, -n, visible_rows(a)); set_target_top(a, a->target_top - (float)n); }
        a->redraw = true;
        return;
    }

    /* Layout-aware input: printable keys are handled by the char callback,
     * which receives the user's keyboard layout output (e.g. ':' on any
     * layer/position), not the QWERTY physical key. Defer every printable
     * position — and GLFW_KEY_UNKNOWN, which some layouts emit for keys with
     * no US counterpart — to the char callback. Keep physical Ctrl shortcuts
     * and Ctrl-Alt multicursor chords here. Non-char command keys (arrows,
     * F-keys, Enter, ...) are NOT deferred so they still reach modal_key. */
    if ((key >= GLFW_KEY_SPACE && key <= GLFW_KEY_GRAVE_ACCENT) || key == GLFW_KEY_UNKNOWN)
    {
        bool ctrl_chord = ctrl && !alt;
        bool mc_chord = ctrl && alt && (key == GLFW_KEY_N || key == GLFW_KEY_P);
        if (!ctrl_chord && !mc_chord)
            return;
    }

    if (modal_key(&a->modal, a->doc, &a->ss, key, mods, now))
    {
        if (a->modal.request != QREQ_NONE) handle_request(a);
        sync_after_edit(a);
    }
}

static void key_callback(GLFWwindow* w, int key, int scancode, int action, int mods)
{
    App* a = (App*)glfwGetWindowUserPointer(w);
    app_on_key(a, key, scancode, action, mods);
    /* Feed the same key edge into the mu_input platform state so
     * platform_key_down()/platform_key_pressed() stay current. */
    platform_push_key(&a->platform, (uint32_t)(scancode >= 0 ? scancode : key),
                      action == GLFW_PRESS);
}

static void app_on_char(App* a, unsigned int cp)
{
    uint64_t now = app_now_ms();
    /* Check this before dispatching to the newly focused view. Ctrl+: can
     * switch focus between the key and char callbacks; its ':' must go to
     * neither the shell nor the editor command palette. */
    if (a->term_skip_char) { a->term_skip_char = false; return; }
    if (a->term_active && a->term)
    {
        if (cp < 0x20u) return; /* control chars are encoded by the key callback */
        terminal_send_char(a->term, cp);
        return;
    }
    if (a->picker && a->picker->open)
    {
        picker_char(a->picker, cp);
        a->redraw = true;
        return;
    }
    if (a->search_open)
    {
        search_char(a, cp);
        return;
    }
    if (modal_wants_char(&a->modal))
    {
        modal_char(&a->modal, a->doc, &a->ss, cp, now);
        sync_after_edit(a);
    }
    else if (a->modal.mode != QMODE_INSERT)
    {
        if (modal_printable(&a->modal, a->doc, &a->ss, cp, now))
        {
            if (a->modal.request != QREQ_NONE) handle_request(a);
            sync_after_edit(a);
        }
    }
}

static void char_callback(GLFWwindow* w, unsigned int cp)
{
    app_on_char((App*)glfwGetWindowUserPointer(w), cp);
}

static void term_cell_at_pixel(const App* a, double x, double y,
                               uint32_t* row, uint32_t* col)
{
    float advance = font_advance(a->fs);
    float lh = font_line_height(a->fs);
    uint32_t cols = terminal_cols(a->term);
    uint32_t rows = terminal_rows(a->term);
    if (advance <= 0.0f) advance = 1.0f;
    if (lh <= 0.0f) lh = 1.0f;
    *col = x <= 0.0 ? 0u : (uint32_t)(x / (double)advance);
    *row = y <= 0.0 ? 0u : (uint32_t)(y / (double)lh);
    if (*col >= cols) *col = cols - 1u;
    if (*row >= rows) *row = rows - 1u;
}

static void mouse_callback(GLFWwindow* w, int button, int action, int mods)
{
    App* a = (App*)glfwGetWindowUserPointer(w);
    double x, y;
    uint32_t off;
    bool alt = (mods & GLFW_MOD_ALT) != 0;
    bool shift = (mods & GLFW_MOD_SHIFT) != 0;
    if (button != GLFW_MOUSE_BUTTON_LEFT) return;
    glfwGetCursorPos(w, &x, &y);
    /* Picker: click an item to select and close. */
    if (a->picker && a->picker->open)
    {
        int hit = picker_hit_test(a->picker, a->params.width, a->params.height,
                                  font_line_height(a->fs), (float)x, (float)y);
        if (action == GLFW_PRESS && hit >= 0)
        {
            bool was = a->picker->open;
            a->picker->selected = (uint32_t)hit;
            a->picker->result = a->picker->items[hit];
            a->picker->accepted = true;
            a->picker->open = false;
            if (was && !a->picker->open && a->picker->accepted)
                accept_picker(a);
            a->redraw = true;
        }
        return;
    }
    if (a->term_active && a->term)
    {
        uint32_t row, col;
        term_cell_at_pixel(a, x, y, &row, &col);
        if (action == GLFW_PRESS)
        {
            terminal_select_start(a->term, row, col);
            a->dragging = true;
        }
        else if (action == GLFW_RELEASE)
            a->dragging = false;
        a->redraw = true;
        return;
    }
    off = frame_hit_test(&a->params, a->layouts, a->nlayouts,
                         font_line_height(a->fs), gutter_width(a),
                         (float)x, (float)y + a->params.scroll_y_offset, a->doc);
    if (action == GLFW_PRESS)
    {
        if (alt)
            ss_add(&a->ss, off, off);
        else if (shift)
            ss_primary(&a->ss)->head = off;
        else
            ss_single(&a->ss, off);
        ss_sync_doc(&a->ss, a->doc);
        a->dragging = !alt;
        a->redraw = true;
    }
    else if (action == GLFW_RELEASE)
        a->dragging = false;
}

static void cursor_callback(GLFWwindow* w, double x, double y)
{
    App* a = (App*)glfwGetWindowUserPointer(w);
    uint32_t off;
    if (!a->dragging) return;
    if (a->term_active && a->term)
    {
        uint32_t row, col;
        term_cell_at_pixel(a, x, y, &row, &col);
        terminal_select_extend(a->term, row, col);
        a->redraw = true;
        return;
    }
    off = frame_hit_test(&a->params, a->layouts, a->nlayouts,
                         font_line_height(a->fs), gutter_width(a),
                         (float)x, (float)y + a->params.scroll_y_offset, a->doc);
    ss_primary(&a->ss)->head = off;
    ss_sync_doc(&a->ss, a->doc);
    a->redraw = true;
}

static void scroll_callback(GLFWwindow* w, double dx, double dy)
{
    App* a = (App*)glfwGetWindowUserPointer(w);
    if (a->term_active && a->term)
    {
        /* Accumulate fractional scroll wheel / touchpad delta.
         * dy > 0 is scroll up (into history). 3 lines per standard wheel tick. */
        a->term_scroll_accum += dy * 3.0;
        int lines = (int)a->term_scroll_accum;
        if (lines != 0)
        {
            a->term_scroll_accum -= (double)lines;
            terminal_scroll_wheel(a->term, lines);
            a->redraw = true;
        }
        return;
    }
    int lines = (int)(-dy * 3.0);
    if (lines != 0)
        set_target_top(a, a->target_top + (float)lines);
    if (dx != 0.0)
    {
        a->target_x += (float)(dx * font_advance(a->fs));
        if (a->target_x < 0.0f) a->target_x = 0.0f;
    }
    clamp_scroll(a);
    a->redraw = true;
}

static void size_callback(GLFWwindow* w, int width, int height)
{
    App* a = (App*)glfwGetWindowUserPointer(w);
    if (width <= 0 || height <= 0) return;
    a->params.width = (uint32_t)width;
    a->params.height = (uint32_t)height;
    vk_render_resize(a->vk, (uint32_t)width, (uint32_t)height);
    if (a->term)
    {
        uint32_t cols, rows;
        term_grid_size(a, &cols, &rows);
        terminal_resize(a->term, cols, rows);
    }
    clamp_scroll(a);
    a->redraw = true;
}

static void render_search_prompt(App* a)
{
    float fg[4], bg[4], accent[4];
    float lh = font_line_height(a->fs);
    float y = (float)a->params.height - lh * 2.0f - 16.0f;
    char prompt[300];
    quill_color_linear(QUILL_THEME.status_bg, bg);
    quill_color_linear(QUILL_THEME.fg, fg);
    quill_color_linear(QUILL_THEME.accent, accent);
    bg[3] = 0.95f * a->cfg.editor_opacity;
    frame_rect_rounded(a->dl, 8.0f, y, (float)a->params.width - 16.0f, lh + 16.0f, bg, 8.0f);
    snprintf(prompt, sizeof prompt, "%s%s", a->search_dir > 0 ? "/" : "?", a->search_query);
    frame_text(a->fs, a->dl, prompt, (uint32_t)strlen(prompt), 16.0f, y + 8.0f + font_baseline(a->fs), accent, (float)a->params.width - 16.0f);
    (void)fg;
}

/* Step the view toward its targets. Vertical uses the configured spring;
 * horizontal only moves at all in dramatic mode, where it uses the same
 * spring so both axes settle together instead of one lagging the other. */
static void advance_view(App* a, float dt, bool* scroll_active)
{
    uint32_t ms = a->cfg.dramatic ? a->cfg.dramatic_ms : a->cfg.scroll_ms;
    bool snap = (ms == 0u || a->cfg.reduced_motion || a->cfg.style == MOTION_INSTANT);

    if (!a->cfg.dramatic)
    {
        a->view_x = a->target_x;
        a->scroll_x_vel = 0.0f;
    }
    if (snap)
    {
        a->view_top = a->target_top;
        a->scroll_vel = 0.0f;
        a->view_x = a->target_x;
        a->scroll_x_vel = 0.0f;
    }
    else
    {
        float far = (float)a->cfg.scroll_far_lines;
        float diff = a->target_top - a->view_top;
        if (far > 0.0f && quill_fabsf(diff) > far)
        {
            a->view_top = a->target_top - (diff > 0.0f ? far : -far);
            a->scroll_vel = 0.0f;
        }
        quill_spring_step(&a->view_top, &a->scroll_vel, a->target_top, dt, (float)ms);
        if (quill_fabsf(a->view_top - a->target_top) < 0.001f && quill_fabsf(a->scroll_vel) < 0.01f)
        {
            a->view_top = a->target_top;
            a->scroll_vel = 0.0f;
        }
        else
            *scroll_active = true;

        if (a->cfg.dramatic)
        {
            quill_spring_step(&a->view_x, &a->scroll_x_vel, a->target_x, dt, (float)ms);
            if (quill_fabsf(a->view_x - a->target_x) < 0.01f && quill_fabsf(a->scroll_x_vel) < 0.1f)
            {
                a->view_x = a->target_x;
                a->scroll_x_vel = 0.0f;
            }
            else
                *scroll_active = true;
        }
    }
    if (a->view_top < 0.0f) a->view_top = 0.0f;
    if (a->view_x < 0.0f) a->view_x = 0.0f;
    /* The renderer and hit-testing read params.scroll_x, so it always carries
     * the rendered offset rather than the target. Outside dramatic mode the
     * two are the same value, making this a plain copy. */
    a->params.scroll_x = a->view_x;
}

static void render_app(App* a)
{
    uint64_t now = app_now_ms();
    uint64_t now_ns = mu_time_now();
    float lh = font_line_height(a->fs);
    /* Nanosecond frame delta.  The old millisecond clock quantised every
     * frame to 1 ms (16 or 17 ms at 60 Hz), which is enough to make particle
     * speeds visibly uneven at high refresh rates. */
    float dt = a->last_frame_ns ? (float)((double)(now_ns - a->last_frame_ns) * 1e-9) : 0.016f;
    if (dt < 0.0f) dt = 0.0f;
    if (dt > 0.25f) dt = 0.25f;
    bool scroll_active = false;
    if (a->term_active && a->term)
    {
        float status_h = lh + 16.0f;
        float th = (float)a->params.height > status_h ? (float)a->params.height - status_h : 0.0f;
        a->dl->nsolids = 0u;
        a->dl->nglyphs = 0u;
        a->dl->nvfx = 0u;
        a->dl->nov_solids = 0u;
        a->dl->nov_glyphs = 0u;
        a->dl->in_overlay = false;
        a->dl->overflow = 0u;
        a->animating = false;
        a->blink_active = false;
        terminal_render(a->term, a->fs, a->dl, 0.0f, 0.0f, (float)a->params.width, th);
        render_term_status(a);
        if (a->picker && a->picker->open)
            picker_render(a->picker, a->fs, a->dl, a->params.width, a->params.height, a->cfg.editor_opacity);
        vk_render_frame(a->vk, a->dl, a->fs);
        a->last_frame_ns = now_ns;
        return;
    }
    clamp_scroll(a);
    a->last_frame_ns = now_ns;
    advance_view(a, dt, &scroll_active);
    a->params.top_line = (uint32_t)a->view_top;
    a->params.scroll_y_offset = (a->view_top - (float)a->params.top_line) * lh;
    a->params.selections = &a->ss;
    a->params.modal = &a->modal;
    a->params.search_query = a->modal.search[0] ? a->modal.search : NULL;
    a->params.now_ms = now;
    a->params.dt = dt;
    a->params.cursor_ms = a->cfg.reduced_motion ? 0u : a->cfg.cursor_ms;
    a->params.motion = &a->cfg;
    a->params.cursor_anim = a->cursor_anim;
    a->params.vfx = &a->vfx;
    a->params.animating = &a->animating;
    a->animating = false;
    a->blink_active = false;
    if (a->cfg.blink_ms > 0u && !a->cfg.reduced_motion)
    {
        a->blink_active = true;
        if (a->cfg.smooth_blink)
        {
            float period = (float)a->cfg.blink_ms * 2.0f;
            float phase = (float)(now % (uint64_t)period) / period;
            a->params.blink_alpha = 0.5f + 0.5f * quill_cosf(6.28318530718f * phase);
        }
        else
        {
            a->params.blink_alpha = ((now / a->cfg.blink_ms) & 1u) ? 0.0f : 1.0f;
        }
    }
    else
        a->params.blink_alpha = 1.0f;

    frame_build(a->doc, a->fs, &a->params, a->dl, a->scratch, a->layouts, &a->nlayouts);
    /* The renderer batches by primitive type, so an overlay appended to the
     * same list would have its panel drawn under the editor glyphs. Start a new
     * layer for anything that must appear above the editor. */
    if ((a->picker && a->picker->open) || a->search_open)
    {
        frame_overlay_begin(a->dl);
        if (a->picker && a->picker->open)
            picker_render(a->picker, a->fs, a->dl, a->params.width, a->params.height, a->cfg.editor_opacity);
        if (a->search_open)
            render_search_prompt(a);
        frame_overlay_end(a->dl);
    }
    vk_render_frame(a->vk, a->dl, a->fs);
    a->animating = a->animating || scroll_active;
}

static bool is_directory(const char* path)
{
    struct stat st;
    return path && path[0] && stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static bool app_init_doc(App* a, const char* file)
{
    bm_init(&a->bm);
    if (file && is_directory(file))
    {
        /* `quill <folder>`: start on an empty buffer and show the file picker
         * rooted at that folder. */
        snprintf(a->root, sizeof a->root, "%s", file);
        a->open_files_on_start = true;
        a->doc = bm_open(&a->bm, NULL);
    }
    else if (file)
        a->doc = bm_open(&a->bm, file);
    else if (a->cfg.session_restore && session_load(a->cfg.session_file, &a->bm) > 0u)
        a->doc = bm_current(&a->bm);
    else
    {
        a->doc = bm_open(&a->bm, NULL);
        if (a->doc)
        {
            doc_set_text(a->doc, SAMPLE_C, (uint32_t)strlen(SAMPLE_C));
            doc_attach_syntax(a->doc, syntax_create_for_path("sample.c"));
            if (a->doc->syntax) syntax_parse(a->doc->syntax, &a->doc->q);
            snprintf(a->doc->path, sizeof a->doc->path, "sample.c");
        }
    }
    if (!a->doc) return false;
    ss_init(&a->ss);
    ss_from_doc(&a->ss, a->doc);
    /* Restore the active buffer's saved scroll (clamped on first render). */
    a->view_top = a->target_top = a->doc->view_top;
    a->target_x = a->view_x = a->params.scroll_x = a->doc->scroll_x;
    modal_init(&a->modal);
    a->modal.window = a->window;
    a->modal.auto_save_on_mode_change = a->cfg.auto_save_on_mode_change;
    return true;
}

static int run_headless(int argc, char** argv)
{
    App a;
    const char* cfgpath = NULL;
    const char* file = NULL;
    const char* shot = "quill.png";
    const char* vfx = NULL;
    const char* bg = NULL;
    const char* bg_fit = NULL;
    const char* opacity = NULL;
    const char* theme = NULL;
    uint32_t width = 1280u, height = 800u, size = 16u, scale = 1u, top = 0u;
    bool validation = false;
    bool vfx_demo = false;
    bool dramatic = false, dramatic_set = false;
    int i;
    VkRenderCreateInfo ci;

    memset(&a, 0, sizeof a);
    vfx_init(&a.vfx);
    for (i = 1; i < argc; ++i)
    {
        if (strcmp(argv[i], "--config") == 0 && i + 1 < argc) cfgpath = argv[++i];
        else if (strcmp(argv[i], "--screenshot") == 0 && i + 1 < argc) shot = argv[++i];
        else if (strcmp(argv[i], "--width") == 0 && i + 1 < argc) width = (uint32_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--height") == 0 && i + 1 < argc) height = (uint32_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--size") == 0 && i + 1 < argc) size = (uint32_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--scale") == 0 && i + 1 < argc) scale = (uint32_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--top-line") == 0 && i + 1 < argc) top = (uint32_t)atoi(argv[++i]);
        else if (strcmp(argv[i], "--validation") == 0) validation = true;
        else if (strcmp(argv[i], "--dramatic") == 0) { dramatic = true; dramatic_set = true; }
        else if (strcmp(argv[i], "--no-dramatic") == 0) { dramatic = false; dramatic_set = true; }
        else if (strcmp(argv[i], "--vfx") == 0 && i + 1 < argc) vfx = argv[++i];
        else if (strcmp(argv[i], "--vfx-demo") == 0) vfx_demo = true;
        else if (strcmp(argv[i], "--background") == 0 && i + 1 < argc) bg = argv[++i];
        else if (strcmp(argv[i], "--background-fit") == 0 && i + 1 < argc) bg_fit = argv[++i];
        else if (strcmp(argv[i], "--editor-opacity") == 0 && i + 1 < argc) opacity = argv[++i];
        else if (strcmp(argv[i], "--theme") == 0 && i + 1 < argc) theme = argv[++i];
        else if (argv[i][0] != '-') file = argv[i];
    }
    /* Headless used to ignore --config entirely, so a config-driven background
     * or theme silently did nothing in screenshots. Load it, then let the CLI
     * flags below override individual keys. */
    config_load_file(&a.cfg, cfgpath ? cfgpath : config_default_path());
    a.cfg.session_restore = false; /* headless screenshots are deterministic */
    if (vfx) a.cfg.vfx_modes = vfx_parse_modes(vfx);
    /* Screenshots of the camera lead are only reproducible with the mode
     * explicitly set; otherwise the config file decides. */
    if (dramatic_set) a.cfg.dramatic = dramatic;
    if (vfx_demo && a.cfg.vfx_modes == VFX_NONE) a.cfg.vfx_modes = VFX_RAILGUN | VFX_RIPPLE;
    /* CLI paths get the same ~ expansion as config paths; relative ones are
     * taken from the current directory, which is what a shell would do. */
    if (bg)
    {
        if (!config_resolve_path(bg, NULL, a.cfg.background_image,
                                 sizeof a.cfg.background_image))
        {
            a.cfg.background_image[0] = 0;
            fprintf(stderr, "background: cannot find '%s'\n", bg);
        }
    }
    if (bg_fit)
    {
        if (strcmp(bg_fit, "contain") == 0) a.cfg.background_fit = BG_FIT_CONTAIN;
        else if (strcmp(bg_fit, "stretch") == 0) a.cfg.background_fit = BG_FIT_STRETCH;
        else a.cfg.background_fit = BG_FIT_COVER;
    }
    if (opacity)
    {
        float op = (float)strtod(opacity, NULL);
        if (op < 0.0f) op = 0.0f;
        if (op > 1.0f) op = 1.0f;
        a.cfg.editor_opacity = op;
    }
    if (theme)
    {
        char tpath[512];
        if (config_resolve_path(theme, NULL, tpath, sizeof tpath))
            theme_load_file(tpath);
        else
            fprintf(stderr, "theme: cannot find '%s'\n", theme);
    }
    else theme_load_file(NULL);
    /* Same rule as the config path: a background with a fully opaque editor is
     * invisible, so reveal it unless --editor-opacity was given. */
    if (a.cfg.background_image[0] && !opacity && a.cfg.editor_opacity >= 1.0f)
        a.cfg.editor_opacity = 0.85f;
    if (!app_init_doc(&a, file)) return 1;
    a.fs = font_create(size, scale);
    if (!a.fs) { bm_destroy(&a.bm); return 1; }
    a.dl = (DrawList*)MU_CALLOC(1u, sizeof *a.dl);
    a.scratch = (FrameScratch*)MU_CALLOC(1u, sizeof *a.scratch);
    memset(&ci, 0, sizeof ci);
    ci.headless = true;
    ci.width = width;
    ci.height = height;
    ci.validation = validation;
    ci.window_opacity = a.cfg.window_opacity;
    a.vk = vk_render_create(&ci);
    if (!a.vk || !a.dl || !a.scratch)
    {
        fprintf(stderr, "headless Vulkan init failed\n");
        vk_render_destroy(a.vk);
        font_destroy(a.fs);
        bm_destroy(&a.bm);
        return 1;
    }
    if (a.cfg.background_image[0])
        vk_render_set_background(a.vk, a.cfg.background_image, a.cfg.background_fit);
    vk_render_set_background_style(a.vk, a.cfg.background_dim, a.cfg.background_vignette);
    a.params.width = width;
    a.params.height = height;
    a.params.tab_width = QUILL_TAB_WIDTH;
    a.params.line_numbers = true;
    a.view_top = a.target_top = (float)top;
    if (a.doc->syntax) syntax_parse(a.doc->syntax, &a.doc->q);
    render_app(&a);
    if (vfx_demo && a.doc->q.text_len > 0u)
    {
        uint32_t f;
        for (f = 0u; f < 48u; ++f)
        {
            uint32_t off = (f * 97u) % a.doc->q.text_len;
            struct timespec ts = { 0, 16000000 };
            ss_single(&a.ss, off);
            ss_sync_doc(&a.ss, a.doc);
            ensure_cursor_visible(&a);
            nanosleep(&ts, NULL);
            render_app(&a);
        }
    }
    if (!vk_render_screenshot(a.vk, shot))
        fprintf(stderr, "screenshot failed\n");
    else
        printf("wrote %s (%ux%u, device: %s)\n", shot, width, height, vk_render_device_name(a.vk));
    vk_render_destroy(a.vk);
    MU_FREE(a.dl);
    MU_FREE(a.scratch);
    font_destroy(a.fs);
    bm_destroy(&a.bm);
    return 0;
}

int main(int argc, char** argv)
{
    App a;
    const char* file = NULL;
    const char* cfgpath = NULL;
    const char* vfx_cli = NULL;
    const char* bg_cli = NULL;
    const char* bg_fit_cli = NULL;
    const char* opacity_cli = NULL;
    const char* theme_cli = NULL;
    bool no_session = false;
    int i;
    float xscale = 1.0f, yscale = 1.0f;
    VkRenderCreateInfo ci;
    int fbw, fbh;

    for (i = 1; i < argc; ++i)
    {
        if (strcmp(argv[i], "--headless") == 0)
            return run_headless(argc, argv);
        if (strcmp(argv[i], "--config") == 0 && i + 1 < argc)
            cfgpath = argv[++i];
        if (strcmp(argv[i], "--vfx") == 0 && i + 1 < argc)
            vfx_cli = argv[++i];
        if (strcmp(argv[i], "--background") == 0 && i + 1 < argc)
            bg_cli = argv[++i];
        if (strcmp(argv[i], "--background-fit") == 0 && i + 1 < argc)
            bg_fit_cli = argv[++i];
        if (strcmp(argv[i], "--editor-opacity") == 0 && i + 1 < argc)
            opacity_cli = argv[++i];
        if (strcmp(argv[i], "--theme") == 0 && i + 1 < argc)
            theme_cli = argv[++i];
        if (strcmp(argv[i], "--no-session") == 0)
            no_session = true;
        if (strcmp(argv[i], "--help") == 0)
        {
            printf("mu [file|directory] [--config path] [--theme file] [--no-session]\n"
                   "      [--background img] [--background-fit cover|contain|stretch] [--editor-opacity 0..1]\n"
                   "mu --headless [file] --screenshot out.png [--width W --height H] [--size px] [--scale n] [--theme file] [--validation]\n");
            return 0;
        }
        if (argv[i][0] != '-') file = argv[i];
    }

    memset(&a, 0, sizeof a);
    vfx_init(&a.vfx);
    config_load_file(&a.cfg, cfgpath ? cfgpath : config_default_path());
    if (vfx_cli) a.cfg.vfx_modes = vfx_parse_modes(vfx_cli);
    if (bg_cli &&
        !config_resolve_path(bg_cli, NULL, a.cfg.background_image,
                             sizeof a.cfg.background_image))
    {
        a.cfg.background_image[0] = 0;
        fprintf(stderr, "background: cannot find '%s'\n", bg_cli);
    }
    if (bg_fit_cli)
    {
        if (strcmp(bg_fit_cli, "contain") == 0) a.cfg.background_fit = BG_FIT_CONTAIN;
        else if (strcmp(bg_fit_cli, "stretch") == 0) a.cfg.background_fit = BG_FIT_STRETCH;
        else a.cfg.background_fit = BG_FIT_COVER;
    }
    if (opacity_cli)
    {
        float op = (float)strtod(opacity_cli, NULL);
        if (op < 0.0f) op = 0.0f;
        if (op > 1.0f) op = 1.0f;
        a.cfg.editor_opacity = op;
    }
    if (theme_cli &&
        !config_resolve_path(theme_cli, NULL, a.cfg.theme, sizeof a.cfg.theme))
    {
        a.cfg.theme[0] = 0;
        fprintf(stderr, "theme: cannot find '%s'\n", theme_cli);
    }
    if (no_session) a.cfg.session_restore = false;
    theme_load_file(a.cfg.theme);
#if defined(GLFW_WAYLAND_LIBDECOR) && defined(GLFW_WAYLAND_DISABLE_LIBDECOR)
    /* libdecor-gtk pulls in GTK/GLib/ICU (~20 MiB RSS) just to draw window
     * decorations.  Always use the compositor/GLFW fallback instead. */
    glfwInitHint(GLFW_WAYLAND_LIBDECOR, GLFW_WAYLAND_DISABLE_LIBDECOR);
#endif
    if (!glfwInit()) {
        /* With a platform-specific GLFW (e.g. the vendored Wayland-only build)
         * a missing display server is a common, silent failure.  Say what is
         * missing instead of exiting 1 with no output. */
        const char* desc = NULL;
        int code = glfwGetError(&desc);
        if (desc && code) fprintf(stderr, "glfw: init failed: %s (0x%X)\n", desc, code);
        else if (desc)     fprintf(stderr, "glfw: init failed: %s\n", desc);
        else               fprintf(stderr, "glfw: init failed (no diagnostic)\n");
        fprintf(stderr, "glfw: no usable display server. This build was compiled "
                        "for: %s\n", glfwGetVersionString());
        fprintf(stderr, "glfw: WAYLAND_DISPLAY=%s DISPLAY=%s\n",
                getenv("WAYLAND_DISPLAY") ? getenv("WAYLAND_DISPLAY") : "(unset)",
                getenv("DISPLAY") ? getenv("DISPLAY") : "(unset)");
        return 1;
    }
    glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
    glfwWindowHint(GLFW_VISIBLE, GLFW_TRUE);
    /* Without this hint GLFW marks the Wayland surface opaque and the
     * compositor ignores the alpha channel, so window_opacity would do
     * nothing. Opaque windows keep the default (cheaper) surface. */
    if (a.cfg.window_opacity < 0.999f)
        glfwWindowHint(GLFW_TRANSPARENT_FRAMEBUFFER, GLFW_TRUE);
    a.window = glfwCreateWindow(1280, 800, "Quill", NULL, NULL);
    if (!a.window) {
        const char* desc = NULL;
        glfwGetError(&desc);
        fprintf(stderr, "glfw: cannot create window: %s\n",
                desc ? desc : "unknown error");
        glfwTerminate();
        return 1;
    }
    glfwSetWindowUserPointer(a.window, &a);
    if (!platform_init(&a.platform, a.window))
    {
        fprintf(stderr, "platform: cannot initialise input backend");
        glfwDestroyWindow(a.window);
        glfwTerminate();
        return 1;
    }
    glfwGetWindowContentScale(a.window, &xscale, &yscale);
    a.scale = (uint32_t)(xscale > yscale ? xscale : yscale);
    if (a.scale < 1u) a.scale = 1u;
    a.size_px = 16u;
    if (a.cfg.background_image[0] && !opacity_cli && a.cfg.editor_opacity >= 1.0f)
        a.cfg.editor_opacity = 0.85f;
    if (!app_init_doc(&a, file)) return 1;
    a.fs = font_create(a.size_px, a.scale);
    a.dl = (DrawList*)MU_CALLOC(1u, sizeof *a.dl);
    a.scratch = (FrameScratch*)MU_CALLOC(1u, sizeof *a.scratch);
    glfwGetFramebufferSize(a.window, &fbw, &fbh);
    memset(&ci, 0, sizeof ci);
    ci.window = a.window;
    ci.width = (uint32_t)fbw;
    ci.height = (uint32_t)fbh;
    ci.validation = getenv("QUILL_VK_VALIDATION") != NULL;
    ci.window_opacity = a.cfg.window_opacity;
    a.vk = vk_render_create(&ci);
    if (!a.fs || !a.dl || !a.scratch || !a.vk)
    {
        fprintf(stderr, "init failed\n");
        return 1;
    }
    if (a.cfg.background_image[0])
        vk_render_set_background(a.vk, a.cfg.background_image, a.cfg.background_fit);
    vk_render_set_background_style(a.vk, a.cfg.background_dim, a.cfg.background_vignette);
    a.params.width = (uint32_t)fbw;
    a.params.height = (uint32_t)fbh;
    a.params.tab_width = QUILL_TAB_WIDTH;
    a.params.line_numbers = true;
    a.redraw = true;

    glfwSetKeyCallback(a.window, key_callback);
    glfwSetCharCallback(a.window, char_callback);
    glfwSetMouseButtonCallback(a.window, mouse_callback);
    glfwSetCursorPosCallback(a.window, cursor_callback);
    glfwSetScrollCallback(a.window, scroll_callback);
    glfwSetFramebufferSizeCallback(a.window, size_callback);

    /* Started on a folder: show the file picker for that folder immediately. */
    if (a.open_files_on_start)
        open_picker_source(&a, PSRC_FILES, 0u);

    while (!glfwWindowShouldClose(a.window))
    {
        /* Wake interval while motion is in flight. This was 0.004s (250Hz),
         * four times faster than any display refreshes: the extra wakeups cost
         * a full frame_build + Vulkan submit each and bought nothing visible.
         * 0.008s matches a 120Hz display and halves the render count for a
         * scroll or cursor spring without changing how it looks. */
        double timeout = 0.1;
        if (a.term_active && a.term && !terminal_exited(a.term)) timeout = 0.008;
        else if (a.animating) timeout = 0.008;
        else if (a.picker && a.picker->open) timeout = 0.03;
        /* Cursor blink. A stepped blink only changes state twice per period, so
         * wake just past the next edge instead of polling at 33Hz. A smooth
         * blink does need frames, but the whole draw list is rebuilt and
         * re-submitted each time purely to change one quad's alpha, so it is
         * paced to 20Hz: the fade is still continuous to the eye and the idle
         * cost drops by a third. Step blink was 60% of idle CPU on its own. */
        else if (a.blink_active)
            timeout = a.cfg.smooth_blink ? 0.05
                                         : (double)(a.cfg.blink_ms % 1000u) / 1000.0;
        glfwWaitEventsTimeout(timeout);
        platform_poll(&a.platform);
        if (a.term_active && a.term && terminal_poll(a.term)) a.redraw = true;
        if (a.picker) picker_poll(a.picker);
        if (a.parse_due && app_now_ms() >= a.parse_due)
        {
            if (a.doc->syntax) syntax_parse(a.doc->syntax, &a.doc->q);
            a.parse_due = 0u;
            a.redraw = true;
        }
        if (a.redraw)
        {
            render_app(&a);
            a.redraw = a.animating || a.blink_active;
        }
    }

    if (a.cfg.auto_save_on_buffer_switch || a.cfg.auto_save_on_mode_change)
    {
        uint32_t i;
        for (i = 0u; i < a.bm.count; ++i)
        {
            if (a.bm.docs[i] && a.bm.docs[i]->dirty && a.bm.docs[i]->path[0])
                doc_save_file(a.bm.docs[i], NULL);
        }
    }

    if (a.cfg.session_restore)
    {
        save_current_view(&a);
        session_save(a.cfg.session_file, &a.bm);
    }

    if (a.term) terminal_destroy(a.term);

    if (a.picker)
    {
        picker_destroy(a.picker);
        MU_FREE(a.picker);
    }
    vk_render_destroy(a.vk);
    MU_FREE(a.dl);
    MU_FREE(a.scratch);
    font_destroy(a.fs);
    bm_destroy(&a.bm);
    platform_destroy(&a.platform);
    glfwDestroyWindow(a.window);
    glfwTerminate();
    return 0;
}
