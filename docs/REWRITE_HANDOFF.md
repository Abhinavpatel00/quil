# Quill single-file rewrite — handoff

State: quill.c (single TU, ~13.9k lines) replaced src/ modules; Makefile builds
`quill` from quill.o and tests from quill_lib.o (main renamed via -D).
src/ kept as reference until simplification passes finish. Gates: `make check`
(19 tests + 3 headless screenshots w/ validation + libvterm upstream 42/42).
Render-equivalence check: pixel-diff headless screenshots; only the status-bar
clock box (x44-53, y0-21) may differ between runs. Sanitizer gate: build quill_lib.o + tests with
-fsanitize=address,undefined -O1 and run (core/syntax/modal/picker/session/
theme all pass clean).
Pass 3 started: shaping-cache hash now mu_hash_bytes (wyhash) instead of a
local FNV clone; remaining single-use helpers audited and kept (all are
distinct transforms per AGENTS rule 15). Line-copy (yy with no selection) now
uses mu_quill_offset_to_cursor + mu_quill_line_offset instead of two
char-by-char newline scans; both App helpers deleted.

Done:
- Single-file assembly (commit "single-file rewrite"), make check green.
- Pass 1: write_vertices 150->75 lines (write_solids/write_glyphs, branchless
  corner index arrays QUAD_CX/QUAD_CY, bit-exact).
- Pass 2: VK_DESTROY macro (nulls handle, prevents double-destroy) + vert_attr.

Next passes (each: edit -> make check -> pixel-diff -> commit):
1. Editing core (modal.c ~1.9k, main.c ~1.9k, document/buffers): collapse
   DrawList/FrameScratch indirection that only served the 15-file layout;
   inline single-use helpers (AGENTS rule 15); drop dead null checks (rule 4).
2. render_vk: vk_render_set_background (~130 lines of Vulkan boilerplate) and
   create_swapchain/create_frames dedup; ensure_atlas_image descriptor-write
   pattern repeats in 2 places.
3. picker/terminal/session cleanup last (user uses them but edits matter most).
Watch: expand_home (font) vs expand_session_home (session) were renamed apart;
GLFW/glfw3.h must be included after vulkan/vulkan.h (VK_VERSION_1_0 guard).
