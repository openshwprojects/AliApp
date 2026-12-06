/* css_layout.h: CSS2.1/CSS3 subset cascade, proportional + Polish/Latin glyph
   renderer, block/inline/flex/table layout engine, image & canvas pixel cache,
   and hit-testing for AliBrowser.
   Zero static .bss: layout arena at LAYOUT_ARENA_PHYS (0x02B00000, 8 MB),
   offscreen 1280x720 RGB555 composition surface at BROWSER_BACKBUF_PHYS. */
#ifndef DEMO_CSS_LAYOUT_H
#define DEMO_CSS_LAYOUT_H

#include "html_dom.h"

#define LAYOUT_ARENA_PHYS     0x02B00000u
#define LAYOUT_ARENA_SIZE     0x00800000u   /* 8 MB */

#define BROWSER_BACKBUF_PHYS  0x03300000u   /* 1280 * 720 * 2 = 0x1C2000 (1.8 MB) */
#define BROWSER_BACKBUF_SIZE  0x00200000u

/* 5.5 MB RGB555 pixel cache in high RAM (0x05800000..0x05D80000, unused while browser runs) */
#define BROWSER_PIXPOOL_PHYS  0x05800000u
#define CSS_PIXEL_POOL        0x00580000u   /* 5.5 MB = 2,883,584 RGB555 pixels */

/* RGB555 helper matching gfx.c's ARGB1555 format (bit 15 = 1 opaque, bit 15 = 0 transparent sentinel) */
#define CSS_RGB(r, g, b) ((u16)(0x8000u | ((((u32)(r) & 0xFFu) >> 3) << 10) | ((((u32)(g) & 0xFFu) >> 3) << 5) | (((u32)(b) & 0xFFu) >> 3)))
#define CSS_COLOR_NONE   0x0000u

enum {
    HIT_NONE = 0,
    HIT_LINK,
    HIT_BUTTON,
    HIT_INPUT_TEXT,
    HIT_CHECKBOX,
    HIT_RADIO,
    HIT_SELECT,
    HIT_SUMMARY,
    HIT_JS_CLICK
};

struct hit_box {
    s32 x, y, w, h;         /* document coordinates */
    s16 dom_node;           /* target DOM element */
    s16 action_node;        /* enclosing <a href>, <button>, <label>, etc. */
    u8  kind;               /* HIT_* */
    u8  pad;
    u32 href_off;           /* DOM string pool offset if HIT_LINK, else 0 */
};

#define CSS_MAX_IMAGES   192
#define CSS_MAX_CANVASES 16

struct web_image_slot {
    u8  state;              /* 0=unused, 1=pending, 2=decoded, 3=failed */
    u8  has_alpha;
    u16 nat_w, nat_h;       /* original image dimensions */
    u16 tex_w, tex_h;       /* stored RGB555 dimensions in pixel_pool */
    u32 url_hash;
    u32 pix_off;            /* index (in u16 units) into pixel_pool */
    char url[1024];
};

struct web_canvas_slot {
    u8  used;
    u8  pad;
    s16 dom_node;
    u16 w, h;
    u32 pix_off;            /* index (in u16 units) into pixel_pool */
};

struct render_surface {
    u16 *pixels;            /* width * height RGB555 buffer */
    int  w, h, pitch;
    int  clip_x0, clip_y0, clip_x1, clip_y1;
};

struct layout_state;

/* Access high-RAM layout arena & 1280x720 RGB555 offscreen surface */
struct layout_state *css_layout_arena(void);
u16                 *css_backbuf(void);

/* Reset stylesheets, image/canvas caches, or layout only */
void css_reset_all(struct layout_state *ls);
void css_reset_styles(struct layout_state *ls);

/* Parse a CSS stylesheet (from <style> or external <link rel="stylesheet">) */
void css_add_stylesheet(struct layout_state *ls, const char *css_text, u32 len);

/* Collect all <style> blocks inside `doc` (plus UA defaults) */
void css_collect_document_styles(struct layout_state *ls, const struct dom_doc *doc, int reader_mode);

/* Parse CSS color string ("#rrggbb", "rgb(...)", "navy", ...) -> ARGB1555 (or CSS_COLOR_NONE) */
u16  css_parse_color(const char *s, int len, u16 current_color);

/* Image & Canvas surface management */
int  css_image_find_or_queue(struct layout_state *ls, const char *resolved_url);
int  css_image_decode_into_slot(struct layout_state *ls, int slot, u8 *raw, u32 len, int max_w, int max_h);
struct web_image_slot  *css_image_get(struct layout_state *ls, int slot);
u16                    *css_image_pixels(struct layout_state *ls, const struct web_image_slot *img);

int  css_canvas_ensure(struct layout_state *ls, struct dom_doc *doc, int dom_node, int w, int h);
struct web_canvas_slot *css_canvas_get(struct layout_state *ls, int slot);
u16                    *css_canvas_pixels(struct layout_state *ls, const struct web_canvas_slot *cv);

/* Compute styles and lay out `doc` for a viewport of `vp_w x vp_h` pixels.
   Returns total document height in pixels. */
int  css_layout_document(struct layout_state *ls, struct dom_doc *doc, int vp_w, int vp_h, int reader_mode);

/* Paint laid-out document into `surf` at screen rect (dst_x, dst_y, vp_w, vp_h)
   scrolled by (scroll_x, scroll_y), highlighting focused node & find-in-page query. */
void css_set_paint_poll(void (*fn)(void));

void css_paint_document(struct layout_state *ls, const struct dom_doc *doc,
                        struct render_surface *surf,
                        int dst_x, int dst_y, int vp_w, int vp_h,
                        int scroll_x, int scroll_y,
                        int focused_node, int caret_pos, const char *find_term);

/* Hit-testing & keyboard focus traversal (document coordinates) */
const struct hit_box *css_hit_test(const struct layout_state *ls, int doc_x, int doc_y);
int                   css_hit_count(const struct layout_state *ls);
const struct hit_box *css_hit_get(const struct layout_state *ls, int idx);
int                   css_next_focus(const struct layout_state *ls, int cur_dom_node, int dir);
int                   css_node_doc_y(const struct dom_doc *doc, int dom_node);

/* Low-level anti-aliased UI & font drawing primitives (also used by browser chrome & canvas 2D) */
void surf_init(struct render_surface *s, u16 *pixels, int w, int h);
void surf_clip(struct render_surface *s, int x, int y, int w, int h);
void surf_fill_rect(struct render_surface *s, int x, int y, int w, int h, u16 col);
void surf_fill_round_rect(struct render_surface *s, int x, int y, int w, int h, int radius, u16 col);
void surf_stroke_round_rect(struct render_surface *s, int x, int y, int w, int h, int radius, int thick, u16 col);
void surf_fill_gradient_v(struct render_surface *s, int x, int y, int w, int h, u16 top_col, u16 bot_col);
void surf_draw_line(struct render_surface *s, int x0, int y0, int x1, int y1, int thick, u16 col);
void surf_fill_circle(struct render_surface *s, int cx, int cy, int r, u16 col);
void surf_stroke_circle(struct render_surface *s, int cx, int cy, int r, int thick, u16 col);

/* Font metrics & UTF-8 text rendering (supports ASCII + Polish + Latin-1 + web symbols) */
int  font_line_height(int px_size);
int  font_measure_utf8(const char *s, int byte_len, int px_size, int bold, int monospace);
int  font_draw_utf8(struct render_surface *s, int x, int y, const char *txt, int byte_len,
                    int px_size, int bold, int italic, int monospace, u16 fg);

#endif
