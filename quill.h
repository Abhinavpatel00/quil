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

#include "qtext.h"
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

/* sRGB 0xRRGGBBAA -> linear float, with an 8-bit channel lookup table.
 * Each channel is one of 256 values, so the Newton fifth-root loop is paid
 * once per channel value instead of once per quad/cell/color conversion. */
static float quill__srgb_lut[256];
static bool quill__srgb_ready;

static float quill__srgb_to_linear_slow(float c)
{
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

static void quill__srgb_init(void)
{
    uint32_t i;
    for (i = 0u; i < 256u; ++i)
        quill__srgb_lut[i] = quill__srgb_to_linear_slow((float)i / 255.0f);
    quill__srgb_ready = true;
}

static inline void quill_color_linear(uint32_t rgba, float out[4])
{
    if (!quill__srgb_ready) quill__srgb_init();
    out[0] = quill__srgb_lut[(rgba >> 24) & 255u];
    out[1] = quill__srgb_lut[(rgba >> 16) & 255u];
    out[2] = quill__srgb_lut[(rgba >> 8) & 255u];
    out[3] = (float)(rgba & 255u) / 255.0f;
}

/* math.h already supplies these; -march=native lowers them to SSE/AVX
 * instructions instead of the old per-call Newton/branch loops. */
static inline float quill_fabsf(float x) { return fabsf(x); }
static inline float quill_floorf(float x) { return floorf(x); }
static inline float quill_ceilf(float x) { return ceilf(x); }
static inline float quill_roundf(float x) { return roundf(x); }
static inline float quill_sqrtf(float x) { return sqrtf(x); }
static inline float quill_cosf(float x) { return cosf(x); }
static inline float quill_exp_neg(float x)
{
    if (x <= 0.0f) return 1.0f;
    if (x > 12.0f) return 0.0f;
    return expf(-x);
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

static inline uint32_t quill_utf8_encode(uint32_t cp, char out[4])
{
    if (cp < 0x80u) { out[0] = (char)cp; return 1u; }
    if (cp < 0x800u)
    {
        out[0] = (char)(0xC0u | (cp >> 6));
        out[1] = (char)(0x80u | (cp & 63u));
        return 2u;
    }
    if (cp < 0x10000u)
    {
        out[0] = (char)(0xE0u | (cp >> 12));
        out[1] = (char)(0x80u | ((cp >> 6) & 63u));
        out[2] = (char)(0x80u | (cp & 63u));
        return 3u;
    }
    out[0] = (char)(0xF0u | (cp >> 18));
    out[1] = (char)(0x80u | ((cp >> 12) & 63u));
    out[2] = (char)(0x80u | ((cp >> 6) & 63u));
    out[3] = (char)(0x80u | (cp & 63u));
    return 4u;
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
bool ss_add_prev(SelectionSet* ss, Document* d);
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
    QREQ_SEARCH_FWD, QREQ_SEARCH_REV, QREQ_SEARCH_REPLACE,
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
    const char*         status_message;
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
