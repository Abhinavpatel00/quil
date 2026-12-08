#ifndef QUILL_CONFIG_H
#define QUILL_CONFIG_H

#include "quill.h"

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
