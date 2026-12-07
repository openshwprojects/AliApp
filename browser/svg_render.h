/* svg_render.h: Freestanding integer SVG XML & DOM vector rasterizer
   (<path d="M,L,H,V,C,S,Q,T,A,Z">, <g transform>, <polygon>, <polyline>,
   <rect>, <circle>, <ellipse>, <line>, <style>, <linearGradient>) to ARGB1555. */
#ifndef DEMO_SVG_RENDER_H
#define DEMO_SVG_RENDER_H

#include "html_dom.h"

/* Probe raw bytes for an <svg> root element and extract natural pixel size.
   Returns 1 if valid SVG XML, 0 otherwise. */
int svg_probe_xml(const u8 *data, u32 len, u32 *out_w, u32 *out_h);

/* Rasterize standalone SVG XML into `dst` (dst_w * dst_h ARGB1555 pixels,
   0x0000 = transparent, or blended against `bg_hint` when non-zero).
   `scratch` should be >= 16 KB (e.g. layout_state downscaler scratch).
   Returns number of rendered primitives (> 0 on success). */
int svg_rasterize_xml(const u8 *data, u32 len, u16 *dst, int dst_w, int dst_h,
                      u16 current_color, u16 bg_hint, void *scratch, u32 scratch_bytes);

/* Check if an inline DOM <svg> subtree contains any drawable shape element. */
int svg_dom_has_drawable(const struct dom_doc *doc, int svg_node);

/* Rasterize an inline DOM <svg> subtree into `dst` (dst_w * dst_h ARGB1555). */
int svg_rasterize_dom(const struct dom_doc *doc, int svg_node,
                      u16 *dst, int dst_w, int dst_h,
                      u16 current_color, u16 bg_hint, void *scratch, u32 scratch_bytes);

#endif
