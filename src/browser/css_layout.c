/* css_layout.c: CSS cascade, proportional + Polish/Latin anti-aliased glyph
   renderer, block/inline/flex/table layout engine, image & canvas pixel cache,
   and hit-testing for AliBrowser.
   Zero static .bss, zero floating-point, zero 64-bit division (-nostdlib safe). */

#ifdef WEB_HOST
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#else
#include "hw.h"
#endif

#include "font5x7.h"
#include "image.h"
#include "web_fetch.h"
#include "css_layout.h"
#include "svg_render.h"

/* ---- Low-level string / integer helpers ---- */

static int cl_tolower(int c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }
static int cl_isspace(int c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f'; }
static int cl_isdigit(int c) { return c >= '0' && c <= '9'; }

static int cl_strlen(const char *s)
{
    int n = 0;
    if (!s) return 0;
    while (s[n]) n++;
    return n;
}

static void cl_memcpy(void *dst, const void *src, u32 n)
{
    u8 *d = (u8 *)dst;
    const u8 *s = (const u8 *)src;
    if (n >= 16 && (((unsigned long)d | (unsigned long)s) & 3u) == 0) {
        u32 *d32 = (u32 *)d;
        const u32 *s32 = (const u32 *)s;
        while (n >= 16) {
            d32[0] = s32[0]; d32[1] = s32[1]; d32[2] = s32[2]; d32[3] = s32[3];
            d32 += 4; s32 += 4; n -= 16;
        }
        while (n >= 4) { *d32++ = *s32++; n -= 4; }
        d = (u8 *)d32;
        s = (const u8 *)s32;
    }
    while (n--) *d++ = *s++;
}

static void cl_memset(void *dst, int v, u32 n)
{
    u8 *d = (u8 *)dst;
    u8 b = (u8)v;
    while (n && ((unsigned long)d & 3u)) { *d++ = b; n--; }
    if (n >= 16) {
        u32 w = (u32)b * 0x01010101u;
        u32 *d32 = (u32 *)d;
        while (n >= 16) {
            d32[0] = w; d32[1] = w; d32[2] = w; d32[3] = w;
            d32 += 4; n -= 16;
        }
        while (n >= 4) { *d32++ = w; n -= 4; }
        d = (u8 *)d32;
    }
    while (n--) *d++ = b;
}

static int cl_strncasecmp(const char *a, const char *b, int n)
{
    for (int i = 0; i < n; i++) {
        int ca = cl_tolower((u8)a[i]);
        int cb = cl_tolower((u8)b[i]);
        if (ca != cb || !ca) return ca - cb;
    }
    return 0;
}

static int cl_strcasecmp(const char *a, const char *b)
{
    while (*a && *b) {
        int ca = cl_tolower((u8)*a++);
        int cb = cl_tolower((u8)*b++);
        if (ca != cb) return ca - cb;
    }
    return cl_tolower((u8)*a) - cl_tolower((u8)*b);
}

static int cl_memeq(const char *a, const char *b, int n)
{
    for (int i = 0; i < n; i++) {
        if (a[i] != b[i]) return 0;
    }
    return 1;
}

static int cl_memcasecmp_eq(const char *s, int slen, const char *lit)
{
    int llen = cl_strlen(lit);
    return slen == llen && cl_strncasecmp(s, lit, llen) == 0;
}

static int cl_contains_ci(const char *hay, int hlen, const char *needle)
{
    int nlen = cl_strlen(needle);
    if (nlen == 0 || hlen < nlen) return 0;
    for (int i = 0; i <= hlen - nlen; i++) {
        if (cl_strncasecmp(hay + i, needle, nlen) == 0) return 1;
    }
    return 0;
}

static u32 cl_hash_str(const char *s)
{
    u32 h = 2166136261u;
    while (*s) {
        h ^= (u8)*s++;
        h *= 16777619u;
    }
    return h ? h : 1u;
}

/* Parse fixed-point decimal (x100) without floating point: "1.5em" -> 150, "-20px" -> -2000 */
static int cl_parse_fixed100(const char *s, int len, int *end_idx)
{
    int i = 0;
    while (i < len && cl_isspace((u8)s[i])) i++;
    int neg = 0;
    if (i < len && (s[i] == '-' || s[i] == '+')) {
        neg = (s[i] == '-');
        i++;
    }
    s32 whole = 0;
    int any = 0;
    while (i < len && cl_isdigit((u8)s[i])) {
        if (whole < 100000) whole = whole * 10 + (s[i] - '0');
        i++;
        any = 1;
    }
    s32 frac = 0;
    if (i < len && s[i] == '.') {
        i++;
        if (i < len && cl_isdigit((u8)s[i])) { frac += (s[i] - '0') * 10; i++; any = 1; }
        if (i < len && cl_isdigit((u8)s[i])) { frac += (s[i] - '0'); i++; }
        while (i < len && cl_isdigit((u8)s[i])) i++;
    }
    if (end_idx) *end_idx = any ? i : 0;
    s32 v = whole * 100 + frac;
    return neg ? -v : v;
}

/* ---- RGB555 Surface Drawing Primitives ---- */

static inline u16 blend50(u16 a, u16 b)
{
    u32 ar = (a >> 10) & 31u, ag = (a >> 5) & 31u, ab = a & 31u;
    u32 br = (b >> 10) & 31u, bg = (b >> 5) & 31u, bb = b & 31u;
    return (u16)(0x8000u | (((ar + br) >> 1) << 10) | (((ag + bg) >> 1) << 5) | ((ab + bb) >> 1));
}

static inline u16 blend_alpha(u16 fg, u16 bg, int alpha255)
{
    if (alpha255 >= 250) return fg;
    if (alpha255 <= 4) return bg;
    if ((bg & 0x8000u) == 0) return (alpha255 >= 110) ? fg : 0x0000u;
    int ar = (fg >> 10) & 31, ag = (fg >> 5) & 31, ab = fg & 31;
    int br = (bg >> 10) & 31, bgc = (bg >> 5) & 31, bb = bg & 31;
    int r = br + ((ar - br) * alpha255 >> 8);
    int g = bgc + ((ag - bgc) * alpha255 >> 8);
    int b = bb + ((ab - bb) * alpha255 >> 8);
    return (u16)(0x8000u | (r << 10) | (g << 5) | b);
}

void surf_init(struct render_surface *s, u16 *pixels, int w, int h)
{
    s->pixels = pixels;
    s->w = w;
    s->h = h;
    s->pitch = w;
    s->clip_x0 = 0;
    s->clip_y0 = 0;
    s->clip_x1 = w;
    s->clip_y1 = h;
}

void surf_clip(struct render_surface *s, int x, int y, int w, int h)
{
    int x0 = x < 0 ? 0 : x;
    int y0 = y < 0 ? 0 : y;
    int x1 = x + w > s->w ? s->w : x + w;
    int y1 = y + h > s->h ? s->h : y + h;
    if (x1 < x0) x1 = x0;
    if (y1 < y0) y1 = y0;
    s->clip_x0 = x0;
    s->clip_y0 = y0;
    s->clip_x1 = x1;
    s->clip_y1 = y1;
}

void surf_fill_rect(struct render_surface *s, int x, int y, int w, int h, u16 col)
{
    if ((col & 0x8000u) == 0 || w <= 0 || h <= 0) return;
    int x0 = x < s->clip_x0 ? s->clip_x0 : x;
    int y0 = y < s->clip_y0 ? s->clip_y0 : y;
    int x1 = x + w > s->clip_x1 ? s->clip_x1 : x + w;
    int y1 = y + h > s->clip_y1 ? s->clip_y1 : y + h;
    if (x0 >= x1 || y0 >= y1) return;
    int span = x1 - x0;
    u32 pair = ((u32)col << 16) | col;
    for (int ry = y0; ry < y1; ry++) {
        u16 *p = s->pixels + ry * s->pitch + x0;
        int n = span;
        if (((u32)(unsigned long)p & 2u) && n > 0) { *p++ = col; n--; }
        u32 *p32 = (u32 *)p;
        while (n >= 8) {
            p32[0] = pair; p32[1] = pair; p32[2] = pair; p32[3] = pair;
            p32 += 4; n -= 8;
        }
        while (n >= 2) { *p32++ = pair; n -= 2; }
        if (n) *(u16 *)p32 = col;
    }
}

/* Integer square root for rounded rectangle corners & circles */
static int cl_isqrt(int n)
{
    if (n <= 0) return 0;
    int x = n, y = (x + 1) >> 1;
    while (y < x) {
        x = y;
        y = (x + n / x) >> 1;
    }
    return x;
}

void surf_fill_round_rect(struct render_surface *s, int x, int y, int w, int h, int radius, u16 col)
{
    if ((col & 0x8000u) == 0 || w <= 0 || h <= 0) return;
    if (radius <= 1) {
        surf_fill_rect(s, x, y, w, h, col);
        return;
    }
    if (radius * 2 > w) radius = w / 2;
    if (radius * 2 > h) radius = h / 2;
    surf_fill_rect(s, x, y + radius, w, h - 2 * radius, col);
    int r2 = radius * radius;
    for (int dy = 0; dy < radius; dy++) {
        int ry_off = radius - dy;
        int dx = radius - cl_isqrt(r2 - ry_off * ry_off + radius);
        if (dx < 0) dx = 0;
        surf_fill_rect(s, x + dx, y + dy, w - 2 * dx, 1, col);
        surf_fill_rect(s, x + dx, y + h - 1 - dy, w - 2 * dx, 1, col);
    }
}

void surf_stroke_round_rect(struct render_surface *s, int x, int y, int w, int h, int radius, int thick, u16 col)
{
    if ((col & 0x8000u) == 0 || w <= 0 || h <= 0 || thick <= 0) return;
    if (radius <= 1) {
        surf_fill_rect(s, x, y, w, thick, col);
        surf_fill_rect(s, x, y + h - thick, w, thick, col);
        surf_fill_rect(s, x, y + thick, thick, h - 2 * thick, col);
        surf_fill_rect(s, x + w - thick, y + thick, thick, h - 2 * thick, col);
        return;
    }
    if (radius * 2 > w) radius = w / 2;
    if (radius * 2 > h) radius = h / 2;
    surf_fill_rect(s, x + radius, y, w - 2 * radius, thick, col);
    surf_fill_rect(s, x + radius, y + h - thick, w - 2 * radius, thick, col);
    surf_fill_rect(s, x, y + radius, thick, h - 2 * radius, col);
    surf_fill_rect(s, x + w - thick, y + radius, thick, h - 2 * radius, col);
    int r_out2 = radius * radius;
    int r_in = radius - thick;
    int r_in2 = r_in > 0 ? r_in * r_in : 0;
    for (int dy = 0; dy < radius; dy++) {
        int ry = radius - dy;
        int x_out = radius - cl_isqrt(r_out2 - ry * ry + radius);
        int x_in = (ry <= r_in) ? (radius - cl_isqrt(r_in2 - ry * ry + r_in)) : radius;
        int span = x_in - x_out;
        if (span < thick) span = thick;
        surf_fill_rect(s, x + x_out, y + dy, span, 1, col);
        surf_fill_rect(s, x + w - x_out - span, y + dy, span, 1, col);
        surf_fill_rect(s, x + x_out, y + h - 1 - dy, span, 1, col);
        surf_fill_rect(s, x + w - x_out - span, y + h - 1 - dy, span, 1, col);
    }
}

void surf_fill_gradient_v(struct render_surface *s, int x, int y, int w, int h, u16 top_col, u16 bot_col)
{
    if (w <= 0 || h <= 0) return;
    int den = h > 1 ? h - 1 : 1;
    for (int r = 0; r < h; r++) {
        u16 c = blend_alpha(bot_col, top_col, (r * 255) / den);
        surf_fill_rect(s, x, y + r, w, 1, c);
    }
}

void surf_draw_line(struct render_surface *s, int x0, int y0, int x1, int y1, int thick, u16 col)
{
    if ((col & 0x8000u) == 0) return;
    if (thick < 1) thick = 1;
    int dx = x1 > x0 ? x1 - x0 : x0 - x1;
    int sx = x0 < x1 ? 1 : -1;
    int dy = y1 > y0 ? -(y1 - y0) : -(y0 - y1);
    int sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    int half = thick / 2;
    for (int guard = 0; guard < 4096; guard++) {
        surf_fill_rect(s, x0 - half, y0 - half, thick, thick, col);
        if (x0 == x1 && y0 == y1) break;
        int e2 = err * 2;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

void surf_fill_circle(struct render_surface *s, int cx, int cy, int r, u16 col)
{
    if ((col & 0x8000u) == 0 || r <= 0) return;
    int r2 = r * r;
    for (int dy = -r; dy <= r; dy++) {
        int dx = cl_isqrt(r2 - dy * dy);
        surf_fill_rect(s, cx - dx, cy + dy, dx * 2 + 1, 1, col);
    }
}

void surf_stroke_circle(struct render_surface *s, int cx, int cy, int r, int thick, u16 col)
{
    if ((col & 0x8000u) == 0 || r <= 0 || thick <= 0) return;
    int ro2 = r * r;
    int ri = r - thick;
    int ri2 = ri > 0 ? ri * ri : 0;
    for (int dy = -r; dy <= r; dy++) {
        int xo = cl_isqrt(ro2 - dy * dy);
        int ady = dy < 0 ? -dy : dy;
        if (ady >= ri) {
            surf_fill_rect(s, cx - xo, cy + dy, xo * 2 + 1, 1, col);
        } else {
            int xi = cl_isqrt(ri2 - dy * dy);
            int span = xo - xi;
            if (span < 1) span = 1;
            surf_fill_rect(s, cx - xo, cy + dy, span, 1, col);
            surf_fill_rect(s, cx + xi + 1, cy + dy, span, 1, col);
        }
    }
}

/* ---- Anti-Aliased DejaVu Sans & Mono Multi-Strike Optical Font Renderer ---- */

#define WEB_FONT_ARENA_RSV 0x00038000u  /* 224 KB at top of LAYOUT_ARENA_PHYS for unpacked font pack */

extern const u8 web_font_deflate[];
extern const u32 web_font_deflate_len;
extern const u32 web_font_unpacked_len;

static u16 wf_rd16(const u8 *p)
{
    return (u16)((u32)p[0] | ((u32)p[1] << 8));
}

static u32 wf_rd32(const u8 *p)
{
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

static const u8 *wf_pack(void)
{
#ifdef WEB_HOST
    static u8 *host_wf;
    if (!host_wf) {
        host_wf = (u8 *)calloc(1, WEB_FONT_ARENA_RSV);
        u32 made = 0;
        image_inflate(web_font_deflate, web_font_deflate_len, host_wf, WEB_FONT_ARENA_RSV, &made);
    }
    return host_wf;
#else
    u8 *dst = (u8 *)KSEG0(LAYOUT_ARENA_PHYS + LAYOUT_ARENA_SIZE - WEB_FONT_ARENA_RSV);
    if (dst[0] != 'W' || dst[1] != 'F' || dst[2] != 'N' || dst[3] != 'T') {
        u32 made = 0;
        image_inflate(web_font_deflate, web_font_deflate_len, dst, WEB_FONT_ARENA_RSV, &made);
    }
    return dst;
#endif
}

/* Decode next UTF-8 codepoint from `s[0..len-1]`, advancing `*idx` */
static u32 next_utf8(const char *s, int len, int *idx)
{
    int i = *idx;
    if (i >= len) return 0;
    u8 c = (u8)s[i++];
    if (c < 0x80) { *idx = i; return c; }
    if ((c & 0xE0) == 0xC0 && i < len) {
        u32 cp = ((u32)(c & 0x1F) << 6) | ((u8)s[i++] & 0x3F);
        *idx = i;
        return cp;
    }
    if ((c & 0xF0) == 0xE0 && i + 1 < len) {
        u32 cp = ((u32)(c & 0x0F) << 12) | ((u32)((u8)s[i] & 0x3F) << 6) | ((u8)s[i + 1] & 0x3F);
        *idx = i + 2;
        return cp;
    }
    if ((c & 0xF8) == 0xF0 && i + 2 < len) {
        u32 cp = ((u32)(c & 0x07) << 18) | ((u32)((u8)s[i] & 0x3F) << 12)
               | ((u32)((u8)s[i + 1] & 0x3F) << 6) | ((u8)s[i + 2] & 0x3F);
        *idx = i + 3;
        return cp;
    }
    *idx = i;
    return 0xFFFDu;
}

/* Map Unicode codepoint to glyph index in `wf_pack()` (-1 = zero-width invisible, -2 = vector mini-emoji) */
static int wf_is_emoji_cp(u32 cp)
{
    return (cp >= 0x1F300u && cp <= 0x1FAFFu) || cp == 0x2705u || cp == 0x26A0u ||
           cp == 0x2764u || cp == 0x2B50u || cp == 0x2728u || cp == 0x263Au;
}

static int wf_lookup_glyph(const u8 *pack, u32 cp)
{
    if (cp == 0x00ADu || (cp >= 0x200Bu && cp <= 0x200Fu) || cp == 0x2060u ||
        (cp >= 0xFE00u && cp <= 0xFE0Fu) || cp == 0xFEFFu ||
        (cp >= 0x1F3FBu && cp <= 0x1F3FFu) || cp == '\r')
        return -1;
    if (cp == 0x00A0u || cp == '\n' || (cp >= 0x2000u && cp <= 0x200Au) || cp == 0x202Fu || cp == 0x205Fu)
        cp = ' ';
    /* O(1) direct index for printable ASCII 0x20..0x7E */
    if (cp >= 0x20u && cp <= 0x7Eu)
        return (int)(cp - 0x20u);

    u16 num_cp = wf_rd16(pack + 4);
    u32 tbl_off = wf_rd32(pack + 8);
    const u8 *tbl = pack + tbl_off;

    if (cp <= 0xFFFFu) {
        int lo = 95, hi = (int)num_cp - 1;
        while (lo <= hi) {
            int mid = (lo + hi) >> 1;
            u16 mcp = wf_rd16(tbl + mid * 2);
            if (mcp == (u16)cp) return mid;
            if (mcp < (u16)cp) lo = mid + 1;
            else hi = mid - 1;
        }
    }
    if (wf_is_emoji_cp(cp))
        return -2;
    if (cp >= 0x10000u)
        return -1;
    /* Readable ASCII fallback for IPA pronunciation & typographic dashes absent from strike pack */
    int fb = 0;
    switch (cp) {
    case 0x02C8: case 0x02B9: case 0x02BC: case 0x0294: case 0x2032: fb = '\''; break;
    case 0x02CC: fb = ','; break;
    case 0x02D0: case 0x02D1: fb = ':'; break;
    case 0x0251: case 0x0250: case 0x0252: fb = 'a'; break;
    case 0x0259: case 0x025B: case 0x025C: case 0x0258: fb = 'e'; break;
    case 0x026A: case 0x0268: fb = 'i'; break;
    case 0x0254: case 0x0275: fb = 'o'; break;
    case 0x028A: case 0x0289: case 0x028C: fb = 'u'; break;
    case 0x0261: fb = 'g'; break;
    case 0x0279: case 0x027E: case 0x0280: fb = 'r'; break;
    case 0x0283: fb = 's'; break;
    case 0x0292: fb = 'z'; break;
    case 0x2010: case 0x2011: case 0x2012: case 0x2212: fb = '-'; break;
    default: break;
    }
    if (fb >= 0x20 && fb <= 0x7E)
        return fb - 0x20;
    /* Fallback to U+FFFD replacement glyph (last entry) or '?' */
    return (num_cp > 95 && wf_rd16(tbl + (num_cp - 1) * 2) == 0xFFFDu) ? ((int)num_cp - 1) : ('?' - 0x20);
}

/* Strikes in wf_pack():
   0: Sans 12R, 1: Sans 14R, 2: Sans 16R, 3: Sans 16B, 4: Sans 24B, 5: Mono 14R */
static int wf_choose_strike(int px_size, int bold, int italic, int monospace,
                            int *synth_bold, int *synth_italic, int *scale_pct)
{
    if (px_size < 7) px_size = 7;
    if (px_size > 48) px_size = 48;
    *synth_bold = 0;
    *synth_italic = 0;
    *scale_pct = 100;

    if (monospace) {
        *synth_bold = bold;
        *synth_italic = italic;
        if (px_size >= 18) *scale_pct = (px_size * 100) / 14;
        return 5;
    }
    if (px_size <= 9) {
        *synth_bold = bold;
        *synth_italic = italic;
        *scale_pct = (px_size * 100) / 12;
        return 0; /* 7..9px micro-badge scaled from 12px Regular */
    }
    if (px_size <= 13) {
        *synth_bold = bold;
        *synth_italic = italic;
        return 0; /* 12px Regular 1:1 */
    }
    if (px_size <= 15) {
        *synth_bold = bold;
        *synth_italic = italic;
        return 1; /* 14px Regular 1:1 (+ subtle embolden if bold) */
    }
    if (px_size <= 19) {
        *synth_italic = italic;
        return bold ? 3 : 2; /* 16px Bold / Regular 1:1 */
    }
    if (px_size <= 28) {
        *synth_italic = italic;
        return 4; /* 24px Bold 1:1 */
    }
    *synth_italic = italic;
    *scale_pct = (px_size * 100) / 24;
    return 4; /* 29..48px smooth half-texel bilinear scaled from 24px Bold */
}

int font_line_height(int px_size)
{
    if (px_size < 7) px_size = 7;
    if (px_size > 48) px_size = 48;
    return (px_size * 146 + 50) / 100;
}

static int wf_glyph_advance_idx(const u8 *glyphs_base, int gidx, int synth_bold, int scale_pct)
{
    if (gidx < 0) return 0;
    int adv = glyphs_base[gidx * 8];
    if (scale_pct != 100) adv = (adv * scale_pct + 50) / 100;
    if (synth_bold) adv += 1;
    return adv;
}

int font_measure_utf8(const char *s, int byte_len, int px_size, int bold, int monospace)
{
    if (!s || byte_len <= 0) return 0;
    const u8 *pack = wf_pack();
    int sb = 0, si = 0, spct = 100;
    int sid = wf_choose_strike(px_size, bold, 0, monospace, &sb, &si, &spct);
    const u8 *st = pack + wf_rd32(pack + 12) + sid * 16;
    const u8 *glyphs = pack + wf_rd32(st + 8);

    int idx = 0, total = 0;
    if (spct == 100) {
        while (idx < byte_len) {
            u8 b = (u8)s[idx];
            if (b >= 0x20u && b <= 0x7Eu) {
                total += (int)glyphs[(b - 0x20u) * 8u] + sb;
                idx++;
                continue;
            }
            if (!b) break;
            u32 cp = next_utf8(s, byte_len, &idx);
            if (!cp) break;
            if (cp == '\t') {
                total += ((int)glyphs[0] + sb) * 4;
                continue;
            }
            int gidx = wf_lookup_glyph(pack, cp);
            if (gidx >= 0) total += (int)glyphs[(u32)gidx * 8u] + sb;
            else if (gidx == -2) total += px_size + 2;
        }
        return total;
    }
    while (idx < byte_len) {
        u32 cp = next_utf8(s, byte_len, &idx);
        if (!cp) break;
        if (cp == '\t') {
            total += wf_glyph_advance_idx(glyphs, 0, sb, spct) * 4;
            continue;
        }
        int gidx = wf_lookup_glyph(pack, cp);
        if (gidx == -2) total += px_size + 2;
        else total += wf_glyph_advance_idx(glyphs, gidx, sb, spct);
    }
    return total;
}

/* Gamma-boosted 4-bit alpha (0..15 -> 0..255) for crisp stem contrast on 720p RGB555 */
static const u8 wf_alpha_lut[16] = {
    0, 24, 46, 68, 90, 112, 134, 154, 174, 192, 208, 222, 234, 244, 251, 255
};

static inline u8 wf_sample_nibble(const u8 *bmp, int bit_idx)
{
    u8 b = bmp[bit_idx >> 1];
    return (bit_idx & 1) ? (b & 0x0Fu) : (b >> 4);
}

static void wf_draw_glyph(struct render_surface *s, int pen_x, int line_top_y, int box_lh,
                          const u8 *st, const u8 *glyphs, const u8 *bitmaps,
                          int gidx, int synth_bold, int synth_italic, int scale_pct, u16 fg)
{
    if (gidx < 0) return;
    const u8 *g = glyphs + gidx * 8;
    int bw = g[3], bh = g[4];
    if (bw <= 0 || bh <= 0) return;

    int xoff = (signed char)g[1];
    int yoff = (signed char)g[2];
    u32 boff = ((u32)g[5] << 16) | wf_rd16(g + 6);
    const u8 *bmp = bitmaps + boff;

    int st_lh = st[3];
    int scaled_st_lh = (scale_pct == 100) ? st_lh : ((st_lh * scale_pct + 50) / 100);
    int lead_top = (box_lh - scaled_st_lh) / 2;

    if (scale_pct == 100) {
        int gx0 = pen_x + xoff;
        int gy0 = line_top_y + lead_top + yoff;
        for (int py = 0; py < bh; py++) {
            int sy = gy0 + py;
            if (sy < s->clip_y0 || sy >= s->clip_y1) continue;
            int shear = synth_italic ? ((bh - 1 - py) / 4) : 0;
            u16 *dst_row = s->pixels + sy * s->pitch;
            int row_base = py * bw;

            for (int px = 0; px < bw; px++) {
                u8 a4 = wf_sample_nibble(bmp, row_base + px);
                if (!a4) continue;
                int sx = gx0 + px + shear;
                if (sx >= s->clip_x0 && sx < s->clip_x1) {
                    dst_row[sx] = (a4 == 15) ? fg : blend_alpha(fg, dst_row[sx], wf_alpha_lut[a4]);
                }
                if (synth_bold && sx + 1 >= s->clip_x0 && sx + 1 < s->clip_x1) {
                    u8 b_alpha = wf_alpha_lut[(a4 * 3) >> 2];
                    if (b_alpha) dst_row[sx + 1] = blend_alpha(fg, dst_row[sx + 1], b_alpha);
                }
            }
        }
        return;
    }

    /* Smooth bilinear 4-bit alpha upscaling for >= 30px hero display headings */
    int dw = (bw * scale_pct + 50) / 100;
    int dh = (bh * scale_pct + 50) / 100;
    if (dw < 1) dw = 1;
    if (dh < 1) dh = 1;
    int gx0 = pen_x + (xoff * scale_pct) / 100;
    int gy0 = line_top_y + lead_top + (yoff * scale_pct) / 100;

    for (int py = 0; py < dh; py++) {
        int sy = gy0 + py;
        if (sy < s->clip_y0 || sy >= s->clip_y1) continue;
        int shear = synth_italic ? ((dh - 1 - py) / 4) : 0;
        int fy256 = ((2 * py + 1) * bh * 128) / dh - 128;
        if (fy256 < 0) fy256 = 0;
        int sy0 = fy256 >> 8, wy = fy256 & 255;
        if (sy0 >= bh) { sy0 = bh - 1; wy = 0; }
        int sy1 = (sy0 + 1 < bh) ? sy0 + 1 : sy0;
        u16 *dst_row = s->pixels + sy * s->pitch;

        for (int px = 0; px < dw; px++) {
            int fx256 = ((2 * px + 1) * bw * 128) / dw - 128;
            if (fx256 < 0) fx256 = 0;
            int sx0 = fx256 >> 8, wx = fx256 & 255;
            if (sx0 >= bw) { sx0 = bw - 1; wx = 0; }
            int sx1 = (sx0 + 1 < bw) ? sx0 + 1 : sx0;

            int a00 = wf_sample_nibble(bmp, sy0 * bw + sx0);
            int a01 = wf_sample_nibble(bmp, sy0 * bw + sx1);
            int a10 = wf_sample_nibble(bmp, sy1 * bw + sx0);
            int a11 = wf_sample_nibble(bmp, sy1 * bw + sx1);
            int top = a00 * (256 - wx) + a01 * wx;
            int bot = a10 * (256 - wx) + a11 * wx;
            int a4 = (top * (256 - wy) + bot * wy + 32768) >> 16;
            if (a4 <= 0) continue;
            if (a4 > 15) a4 = 15;
            int sx = gx0 + px + shear;
            if (sx >= s->clip_x0 && sx < s->clip_x1) {
                dst_row[sx] = (a4 == 15) ? fg : blend_alpha(fg, dst_row[sx], wf_alpha_lut[a4]);
            }
        }
    }
}

static void wf_draw_mini_emoji(struct render_surface *s, int x, int y, int box_lh, int px_size, u32 cp)
{
    int d = px_size < 12 ? 12 : (px_size > 24 ? 24 : px_size);
    int r = d / 2;
    int cx = x + r + 1;
    int cy = y + box_lh / 2;
    if (cp == 0x2764u || (cp >= 0x1F490u && cp <= 0x1F49Fu) || cp == 0x1F9E1u) {
        u16 hc = (cp == 0x1F9E1u) ? CSS_RGB(249, 115, 22) : CSS_RGB(220, 38, 38);
        int hr = r > 3 ? r - 2 : 2;
        surf_fill_circle(s, cx - hr / 2, cy - hr / 3, hr / 2 + 1, hc);
        surf_fill_circle(s, cx + hr / 2, cy - hr / 3, hr / 2 + 1, hc);
        surf_draw_line(s, cx - hr, cy - 1, cx, cy + hr, 2, hc);
        surf_draw_line(s, cx + hr, cy - 1, cx, cy + hr, 2, hc);
        return;
    }
    if (cp == 0x2705u) {
        surf_fill_round_rect(s, cx - r + 1, cy - r + 1, d - 2, d - 2, 3, CSS_RGB(22, 163, 74));
        surf_draw_line(s, cx - r / 2, cy, cx - 1, cy + r / 2, 2, CSS_RGB(255, 255, 255));
        surf_draw_line(s, cx - 1, cy + r / 2, cx + r / 2 + 1, cy - r / 2, 2, CSS_RGB(255, 255, 255));
        return;
    }
    if (cp == 0x26A0u) {
        surf_fill_round_rect(s, cx - r + 1, cy - r + 2, d - 2, d - 3, 3, CSS_RGB(245, 158, 11));
        surf_fill_rect(s, cx, cy - r / 2, 2, r - 1, CSS_RGB(17, 24, 39));
        surf_fill_rect(s, cx, cy + r / 2, 2, 2, CSS_RGB(17, 24, 39));
        return;
    }
    if (cp == 0x2B50u || cp == 0x2728u || cp == 0x1F525u) {
        u16 sc = (cp == 0x1F525u) ? CSS_RGB(249, 115, 22) : CSS_RGB(234, 179, 8);
        surf_fill_circle(s, cx, cy, r - 1, sc);
        surf_fill_circle(s, cx, cy, r / 2, CSS_RGB(254, 249, 195));
        return;
    }
    /* Smiley / gesture / general emoji: warm golden circle with crisp eyes & smile */
    surf_fill_circle(s, cx, cy, r - 1, CSS_RGB(250, 204, 21));
    surf_stroke_circle(s, cx, cy, r - 1, 1, CSS_RGB(180, 83, 9));
    int ex = r >= 7 ? 3 : 2;
    surf_fill_rect(s, cx - ex, cy - 2, 2, 2, CSS_RGB(30, 41, 59));
    surf_fill_rect(s, cx + ex - 1, cy - 2, 2, 2, CSS_RGB(30, 41, 59));
    surf_draw_line(s, cx - ex, cy + 2, cx, cy + 3, 1, CSS_RGB(30, 41, 59));
    surf_draw_line(s, cx, cy + 3, cx + ex, cy + 2, 1, CSS_RGB(30, 41, 59));
}

int font_draw_utf8(struct render_surface *s, int x, int y, const char *txt, int byte_len,
                   int px_size, int bold, int italic, int monospace, u16 fg)
{
    if (!txt || byte_len <= 0 || (fg & 0x8000u) == 0) return x;
    const u8 *pack = wf_pack();
    int sb = 0, si = 0, spct = 100;
    int sid = wf_choose_strike(px_size, bold, italic, monospace, &sb, &si, &spct);
    const u8 *st = pack + wf_rd32(pack + 12) + sid * 16;
    const u8 *glyphs = pack + wf_rd32(st + 8);
    const u8 *bitmaps = pack + wf_rd32(st + 12);
    int box_lh = font_line_height(px_size);

    int idx = 0;
    while (idx < byte_len) {
        u32 cp = next_utf8(txt, byte_len, &idx);
        if (!cp) break;
        if (cp == '\t') {
            x += wf_glyph_advance_idx(glyphs, 0, sb, spct) * 4;
            continue;
        }
        int gidx = wf_lookup_glyph(pack, cp);
        if (gidx >= 0) {
            wf_draw_glyph(s, x, y, box_lh, st, glyphs, bitmaps, gidx, sb, si, spct, fg);
            x += wf_glyph_advance_idx(glyphs, gidx, sb, spct);
        } else if (gidx == -2) {
            wf_draw_mini_emoji(s, x, y, box_lh, px_size, cp);
            x += px_size + 2;
        }
    }
    return x;
}

/* ---- CSS Color Parser ---- */

struct named_color { const char *name; u32 hex; };
static const struct named_color css_colors[] = {
    {"black", 0x000000}, {"white", 0xFFFFFF}, {"red", 0xDC2626}, {"green", 0x15803D},
    {"blue", 0x2563EB}, {"yellow", 0xFACC15}, {"cyan", 0x06B6D4}, {"aqua", 0x06B6D4},
    {"magenta", 0xD946EF}, {"fuchsia", 0xD946EF}, {"gray", 0x6B7280}, {"grey", 0x6B7280},
    {"darkgray", 0x4B5563}, {"darkgrey", 0x4B5563}, {"lightgray", 0xD1D5DB}, {"lightgrey", 0xD1D5DB},
    {"dimgray", 0x4B5563}, {"dimgrey", 0x4B5563}, {"silver", 0xC0C0C0}, {"whitesmoke", 0xF5F5F5},
    {"gainsboro", 0xDCDCDC}, {"ivory", 0xFFFFF0}, {"snow", 0xFFFAFA}, {"linen", 0xFAF0E6},
    {"beige", 0xF5F5DC}, {"floralwhite", 0xFFFAF0}, {"ghostwhite", 0xF8F8FF}, {"aliceblue", 0xF0F8FF},
    {"azure", 0xF0FFFF}, {"mintcream", 0xF5FFFA}, {"honeydew", 0xF0FFF0}, {"cornsilk", 0xFFF8DC},
    {"lemonchiffon", 0xFFFACD}, {"lightyellow", 0xFEFCE8}, {"papayawhip", 0xFFEFD5},
    {"navy", 0x001F5B}, {"darkblue", 0x1E3A8A}, {"mediumblue", 0x1D4ED8}, {"royalblue", 0x4169E1},
    {"steelblue", 0x4682B4}, {"dodgerblue", 0x1E90FF}, {"deepskyblue", 0x00BFFF},
    {"cornflowerblue", 0x6495ED}, {"skyblue", 0x87CEEB}, {"lightskyblue", 0x87CEFA},
    {"lightblue", 0xADD8E6}, {"powderblue", 0xB0E0E6}, {"midnightblue", 0x191970},
    {"slateblue", 0x6A5ACD}, {"darkslateblue", 0x483D8B}, {"slategray", 0x64748B}, {"slategrey", 0x64748B},
    {"darkslategray", 0x334155}, {"darkslategrey", 0x334155}, {"lightslategray", 0x778899},
    {"teal", 0x0D9488}, {"darkcyan", 0x008B8B}, {"lightseagreen", 0x20B2AA}, {"turquoise", 0x40E0D0},
    {"darkgreen", 0x14532D}, {"forestgreen", 0x228B22}, {"seagreen", 0x2E8B57}, {"mediumseagreen", 0x3CB371},
    {"limegreen", 0x32CD32}, {"lime", 0x00FF00}, {"lightgreen", 0x86EFAC}, {"palegreen", 0x98FB98},
    {"olive", 0x808000}, {"darkolivegreen", 0x556B2F}, {"olivedrab", 0x6B8E23}, {"yellowgreen", 0x9ACD32},
    {"maroon", 0x800000}, {"darkred", 0x991B1B}, {"firebrick", 0xB22222}, {"crimson", 0xDC143C},
    {"indianred", 0xCD5C5C}, {"lightcoral", 0xF08080}, {"salmon", 0xFA8072}, {"tomato", 0xFF6347},
    {"coral", 0xFF7F50}, {"orangered", 0xFF4500}, {"darkorange", 0xFF8C00}, {"orange", 0xF97316},
    {"gold", 0xFFD700}, {"goldenrod", 0xDAA520}, {"darkgoldenrod", 0xB8860B}, {"khaki", 0xF0E68C},
    {"purple", 0x7E22CE}, {"indigo", 0x4B0082}, {"darkmagenta", 0x8B008B}, {"darkviolet", 0x9400D3},
    {"blueviolet", 0x8A2BE2}, {"rebeccapurple", 0x663399}, {"mediumpurple", 0x9370DB},
    {"orchid", 0xDA70D6}, {"plum", 0xDDA0DD}, {"violet", 0xEE82EE}, {"lavender", 0xE6E6FA},
    {"pink", 0xFFC0CB}, {"lightpink", 0xFFB6C1}, {"hotpink", 0xFF69B4}, {"deeppink", 0xFF1493},
    {"brown", 0x92400E}, {"saddlebrown", 0x8B4513}, {"sienna", 0xA0522D}, {"chocolate", 0xD2691E},
    {"peru", 0xCD853F}, {"tan", 0xD2B48C}, {"burlywood", 0xDEB887}, {"wheat", 0xF5DEB3},
    {"canvas", 0xFFFFFF}, {"canvastext", 0x111827}, {"linktext", 0x1A5FB4}, {"visitedtext", 0x6B21A8},
    {"buttontext", 0x111827}, {"buttonface", 0xF3F4F6}, {"field", 0xFFFFFF}, {"fieldtext", 0x111827}
};

static int hex_nibble(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int parse_rgb_component(const char *s, int len, int *pos, int *ok)
{
    int i = *pos;
    while (i < len && (cl_isspace((u8)s[i]) || s[i] == ',' || s[i] == '/')) i++;
    int used = 0;
    int v100 = cl_parse_fixed100(s + i, len - i, &used);
    if (used <= 0) {
        *ok = 0;
        return 0;
    }
    i += used;
    int is_pct = 0;
    if (i < len && s[i] == '%') { is_pct = 1; i++; }
    *pos = i;
    int v = is_pct ? (v100 * 255) / 10000 : v100 / 100;
    if (v < 0) v = 0;
    if (v > 255) v = 255;
    return v;
}

/* Preserve subtle off-white CSS surface tints (#f8f9fa, #f9fafb, #f8fafc, #fafafa) on 15-bit ARGB1555
   without altering pure white (#ffffff) or saturated colors */
static inline u16 css_surface_rgb(int r, int g, int b)
{
    if (r < 0) r = 0; else if (r > 255) r = 255;
    if (g < 0) g = 0; else if (g > 255) g = 255;
    if (b < 0) b = 0; else if (b > 255) b = 255;
    u32 r5 = (u32)r >> 3, g5 = (u32)g >> 3, b5 = (u32)b >> 3;
    if (r5 == 31u && g5 == 31u && b5 == 31u && (r <= 252 || g <= 252 || b <= 252)) {
        if (r <= 252) r5 = 30u;
        if (g <= 252) g5 = 30u;
        if (b <= 252) b5 = 30u;
    }
    return (u16)(0x8000u | (r5 << 10) | (g5 << 5) | b5);
}

/* HSL (h: 0..360, s: 0..100, l: 0..100) to RGB555 using integer arithmetic */
static u16 hsl_to_rgb555(int h, int s, int l)
{
    h = ((h % 360) + 360) % 360;
    if (s < 0) s = 0;
    if (s > 100) s = 100;
    if (l < 0) l = 0;
    if (l > 100) l = 100;
    int c = ((100 - (2 * l - 100 >= 0 ? 2 * l - 100 : -(2 * l - 100))) * s) / 100; /* 0..100 */
    int hmod = (h * 100 / 60) % 200 - 100;
    if (hmod < 0) hmod = -hmod;
    int x = (c * (100 - hmod)) / 100;
    int m = l - c / 2;
    int r1 = 0, g1 = 0, b1 = 0;
    if (h < 60)       { r1 = c; g1 = x; }
    else if (h < 120) { r1 = x; g1 = c; }
    else if (h < 180) { g1 = c; b1 = x; }
    else if (h < 240) { g1 = x; b1 = c; }
    else if (h < 300) { r1 = x; b1 = c; }
    else              { r1 = c; b1 = x; }
    int r = ((r1 + m) * 255) / 100;
    int g = ((g1 + m) * 255) / 100;
    int b = ((b1 + m) * 255) / 100;
    return css_surface_rgb(r, g, b);
}

static int rgb555_luma(u16 c)
{
    if ((c & 0x8000u) == 0) return 255;
    int r = ((c >> 10) & 31) * 8;
    int g = ((c >> 5) & 31) * 8;
    int b = (c & 31) * 8;
    return (r * 77 + g * 150 + b * 29) >> 8;
}

static u16 css_parse_color_ex(const char *s, int len, u16 current_color, u16 bg_hint, int *out_explicit_none)
{
    if (out_explicit_none) *out_explicit_none = 0;
    if (!s || len <= 0) return CSS_COLOR_NONE;
    while (len > 0 && cl_isspace((u8)*s)) { s++; len--; }
    while (len > 0 && (cl_isspace((u8)s[len - 1]) || s[len - 1] == ';')) len--;
    if (len <= 0) return CSS_COLOR_NONE;

    int bg_r = 255, bg_g = 255, bg_b = 255;
    if (bg_hint & 0x8000u) {
        bg_r = (((bg_hint >> 10) & 31) * 527 + 23) >> 6;
        bg_g = (((bg_hint >> 5) & 31) * 527 + 23) >> 6;
        bg_b = ((bg_hint & 31) * 527 + 23) >> 6;
    }

    /* light-dark(lightVal, darkVal): pick value matching page luminance */
    if (len > 12 && cl_strncasecmp(s, "light-dark(", 11) == 0) {
        int p = 11, depth = 1, comma = -1;
        while (p < len && depth > 0) {
            if (s[p] == '(') depth++;
            else if (s[p] == ')') { depth--; if (depth == 0) break; }
            else if (s[p] == ',' && depth == 1 && comma < 0) comma = p;
            p++;
        }
        if (comma > 11) {
            if (rgb555_luma(bg_hint) < 96)
                return css_parse_color_ex(s + comma + 1, p - (comma + 1), current_color, bg_hint, out_explicit_none);
            return css_parse_color_ex(s + 11, comma - 11, current_color, bg_hint, out_explicit_none);
        }
    }

    /* color-mix(in <space>, <c1> [p1%], <c2> [p2%]) */
    if (len > 14 && cl_strncasecmp(s, "color-mix(", 10) == 0) {
        int p = 10, depth = 1, c1 = -1, c2 = -1;
        while (p < len && depth > 0) {
            if (s[p] == '(') depth++;
            else if (s[p] == ')') { depth--; if (depth == 0) break; }
            else if (s[p] == ',' && depth == 1) {
                if (c1 < 0) c1 = p;
                else if (c2 < 0) c2 = p;
            }
            p++;
        }
        if (c1 > 10 && c2 > c1) {
            const char *a1 = s + c1 + 1; int l1 = c2 - (c1 + 1);
            const char *a2 = s + c2 + 1; int l2 = p - (c2 + 1);
            while (l1 > 0 && cl_isspace((u8)*a1)) { a1++; l1--; }
            while (l1 > 0 && cl_isspace((u8)a1[l1 - 1])) l1--;
            while (l2 > 0 && cl_isspace((u8)*a2)) { a2++; l2--; }
            while (l2 > 0 && cl_isspace((u8)a2[l2 - 1])) l2--;
            int pct1 = 50;
            if (l1 > 2 && a1[l1 - 1] == '%') {
                int pe = l1 - 1;
                while (pe > 0 && (cl_isdigit((u8)a1[pe - 1]) || a1[pe - 1] == '.')) pe--;
                int u = 0;
                int v = cl_parse_fixed100(a1 + pe, l1 - 1 - pe, &u);
                if (u > 0) { pct1 = v / 100; l1 = pe; while (l1 > 0 && cl_isspace((u8)a1[l1 - 1])) l1--; }
            } else if (l2 > 2 && a2[l2 - 1] == '%') {
                int pe = l2 - 1;
                while (pe > 0 && (cl_isdigit((u8)a2[pe - 1]) || a2[pe - 1] == '.')) pe--;
                int u = 0;
                int v = cl_parse_fixed100(a2 + pe, l2 - 1 - pe, &u);
                if (u > 0) { pct1 = 100 - (v / 100); l2 = pe; while (l2 > 0 && cl_isspace((u8)a2[l2 - 1])) l2--; }
            }
            if (pct1 < 0) pct1 = 0; else if (pct1 > 100) pct1 = 100;
            int ex1 = 0, ex2 = 0;
            u16 col1 = css_parse_color_ex(a1, l1, current_color, bg_hint, &ex1);
            u16 col2 = css_parse_color_ex(a2, l2, current_color, bg_hint, &ex2);
            if (ex1 && ex2) { if (out_explicit_none) *out_explicit_none = 1; return CSS_COLOR_NONE; }
            if (col1 != CSS_COLOR_NONE && ex2) {
                if (pct1 <= 5) { if (out_explicit_none) *out_explicit_none = 1; return CSS_COLOR_NONE; }
                return blend_alpha(col1, bg_hint ? bg_hint : CSS_RGB(255, 255, 255), (pct1 * 255) / 100);
            }
            if (col2 != CSS_COLOR_NONE && ex1) {
                int pct2 = 100 - pct1;
                if (pct2 <= 5) { if (out_explicit_none) *out_explicit_none = 1; return CSS_COLOR_NONE; }
                return blend_alpha(col2, bg_hint ? bg_hint : CSS_RGB(255, 255, 255), (pct2 * 255) / 100);
            }
            if (col1 != CSS_COLOR_NONE && col2 != CSS_COLOR_NONE)
                return blend_alpha(col1, col2, (pct1 * 255) / 100);
        }
    }

    if (cl_memcasecmp_eq(s, len, "transparent") || cl_memcasecmp_eq(s, len, "none") ||
        cl_memcasecmp_eq(s, len, "initial") || cl_memcasecmp_eq(s, len, "unset")) {
        if (out_explicit_none) *out_explicit_none = 1;
        return CSS_COLOR_NONE;
    }
    if (cl_memcasecmp_eq(s, len, "currentcolor"))
        return current_color;
    if (cl_memcasecmp_eq(s, len, "inherit")) {
        if (out_explicit_none) *out_explicit_none = 2;
        return CSS_COLOR_NONE;
    }

    if (s[0] == '#') {
        s++; len--;
        if (len == 3 || len == 4) {
            int r = hex_nibble(s[0]), g = hex_nibble(s[1]), b = hex_nibble(s[2]);
            int a = (len == 4) ? hex_nibble(s[3]) : 15;
            if (r < 0 || g < 0 || b < 0 || a < 0) return CSS_COLOR_NONE;
            if (a == 0) { if (out_explicit_none) *out_explicit_none = 1; return CSS_COLOR_NONE; }
            r *= 17; g *= 17; b *= 17;
            int a255 = a * 17;
            if (a255 < 245) {
                r = bg_r + ((r - bg_r) * a255) / 255;
                g = bg_g + ((g - bg_g) * a255) / 255;
                b = bg_b + ((b - bg_b) * a255) / 255;
            }
            return css_surface_rgb(r, g, b);
        }
        if (len == 6 || len == 8) {
            int r = (hex_nibble(s[0]) << 4) | hex_nibble(s[1]);
            int g = (hex_nibble(s[2]) << 4) | hex_nibble(s[3]);
            int b = (hex_nibble(s[4]) << 4) | hex_nibble(s[5]);
            int a = (len == 8) ? ((hex_nibble(s[6]) << 4) | hex_nibble(s[7])) : 255;
            if (r < 0 || g < 0 || b < 0 || a < 0) return CSS_COLOR_NONE;
            if (a < 14) { if (out_explicit_none) *out_explicit_none = 1; return CSS_COLOR_NONE; }
            if (a < 245) {
                r = bg_r + ((r - bg_r) * a) / 255;
                g = bg_g + ((g - bg_g) * a) / 255;
                b = bg_b + ((b - bg_b) * a) / 255;
            }
            return css_surface_rgb(r, g, b);
        }
        return CSS_COLOR_NONE;
    }

    /* Legacy HTML hex without leading '#' (e.g. bgcolor="f6f6ef") */
    if (len == 6) {
        int ok = 1;
        for (int i = 0; i < 6; i++) if (hex_nibble(s[i]) < 0) { ok = 0; break; }
        if (ok) {
            int r = (hex_nibble(s[0]) << 4) | hex_nibble(s[1]);
            int g = (hex_nibble(s[2]) << 4) | hex_nibble(s[3]);
            int b = (hex_nibble(s[4]) << 4) | hex_nibble(s[5]);
            return css_surface_rgb(r, g, b);
        }
    }

    if ((len > 5 && cl_strncasecmp(s, "rgb(", 4) == 0) || (len > 6 && cl_strncasecmp(s, "rgba(", 5) == 0)) {
        int pos = (s[3] == '(') ? 4 : 5;
        int end = len;
        while (end > pos && s[end - 1] != ')') end--;
        if (end > pos && s[end - 1] == ')') end--;
        int ok = 1;
        int r = parse_rgb_component(s, end, &pos, &ok);
        int g = parse_rgb_component(s, end, &pos, &ok);
        int b = parse_rgb_component(s, end, &pos, &ok);
        if (!ok) return CSS_COLOR_NONE;
        while (pos < end && (cl_isspace((u8)s[pos]) || s[pos] == ',' || s[pos] == '/')) pos++;
        if (pos < end) {
            int used = 0;
            int a100 = cl_parse_fixed100(s + pos, end - pos, &used);
            if (used > 0) {
                int is_pct = (pos + used < end && s[pos + used] == '%');
                int a255 = is_pct ? (a100 * 255) / 10000 : (a100 * 255) / 100;
                if (a255 < 12) { if (out_explicit_none) *out_explicit_none = 1; return CSS_COLOR_NONE; }
                if (a255 < 245) {
                    r = bg_r + ((r - bg_r) * a255) / 255;
                    g = bg_g + ((g - bg_g) * a255) / 255;
                    b = bg_b + ((b - bg_b) * a255) / 255;
                }
            }
        }
        return css_surface_rgb(r, g, b);
    }

    if ((len > 5 && cl_strncasecmp(s, "hsl(", 4) == 0) || (len > 6 && cl_strncasecmp(s, "hsla(", 5) == 0)) {
        int pos = (s[3] == '(') ? 4 : 5;
        int end = len;
        while (end > pos && s[end - 1] != ')') end--;
        if (end > pos && s[end - 1] == ')') end--;
        int used = 0;
        while (pos < end && cl_isspace((u8)s[pos])) pos++;
        int h = cl_parse_fixed100(s + pos, end - pos, &used) / 100;
        if (used <= 0) return CSS_COLOR_NONE;
        pos += used;
        while (pos < end && (s[pos] == 'd' || s[pos] == 'e' || s[pos] == 'g' || cl_isspace((u8)s[pos]) || s[pos] == ',')) pos++;
        int s_val = cl_parse_fixed100(s + pos, end - pos, &used) / 100;
        if (used <= 0) return CSS_COLOR_NONE;
        pos += used;
        if (pos < end && s[pos] == '%') pos++;
        while (pos < end && (cl_isspace((u8)s[pos]) || s[pos] == ',')) pos++;
        int l_val = cl_parse_fixed100(s + pos, end - pos, &used) / 100;
        if (used <= 0) return CSS_COLOR_NONE;
        pos += used;
        if (pos < end && s[pos] == '%') pos++;
        while (pos < end && (cl_isspace((u8)s[pos]) || s[pos] == ',' || s[pos] == '/')) pos++;
        if (pos < end) {
            int a100 = cl_parse_fixed100(s + pos, end - pos, &used);
            if (used > 0 && a100 <= 5) { if (out_explicit_none) *out_explicit_none = 1; return CSS_COLOR_NONE; }
        }
        return hsl_to_rgb555(h, s_val, l_val);
    }

    /* oklch(L C H [/ A]): approximate perceptual lightness/chroma/hue into HSL -> RGB555 */
    if (len > 7 && cl_strncasecmp(s, "oklch(", 6) == 0) {
        int pos = 6, end = len;
        while (end > pos && s[end - 1] != ')') end--;
        if (end > pos && s[end - 1] == ')') end--;
        int used = 0;
        while (pos < end && cl_isspace((u8)s[pos])) pos++;
        int l100 = cl_parse_fixed100(s + pos, end - pos, &used);
        if (used <= 0) return CSS_COLOR_NONE;
        pos += used;
        int l_pct = (pos < end && s[pos] == '%') ? (pos++, l100 / 100) : l100;
        while (pos < end && cl_isspace((u8)s[pos])) pos++;
        int c100 = cl_parse_fixed100(s + pos, end - pos, &used);
        pos += used;
        while (pos < end && (cl_isspace((u8)s[pos]) || (s[pos] >= 'a' && s[pos] <= 'z'))) pos++;
        int h = 0;
        if (pos < end && (cl_isdigit((u8)s[pos]) || s[pos] == '.'))
            h = cl_parse_fixed100(s + pos, end - pos, &used) / 100;
        int sat = c100 * 3;
        if (sat > 100) sat = 100;
        return hsl_to_rgb555((h - 28 + 360) % 360, sat, l_pct);
    }

    for (unsigned i = 0; i < sizeof(css_colors) / sizeof(css_colors[0]); i++) {
        if (cl_memcasecmp_eq(s, len, css_colors[i].name)) {
            u32 h = css_colors[i].hex;
            return css_surface_rgb((int)((h >> 16) & 0xFF), (int)((h >> 8) & 0xFF), (int)(h & 0xFF));
        }
    }
    return CSS_COLOR_NONE;
}

u16 css_parse_color(const char *s, int len, u16 current_color)
{
    return css_parse_color_ex(s, len, current_color, CSS_RGB(255, 255, 255), 0);
}

/* ---- CSS Rules, Cascade, Computed Style & Layout Arena ---- */

enum {
    DISP_INLINE = 0,
    DISP_BLOCK,
    DISP_INLINE_BLOCK,
    DISP_FLEX,
    DISP_TABLE,
    DISP_TABLE_ROW_GROUP,
    DISP_TABLE_ROW,
    DISP_TABLE_CELL,
    DISP_LIST_ITEM,
    DISP_NONE
};

enum {
    POS_STATIC = 0,
    POS_RELATIVE,
    POS_ABSOLUTE,
    POS_FIXED
};

enum {
    ALIGN_LEFT = 0,
    ALIGN_CENTER = 1,
    ALIGN_RIGHT = 2
};

enum {
    FLEX_ROW = 0,
    FLEX_COL = 1
};

enum {
    JUST_START = 0,
    JUST_CENTER,
    JUST_END,
    JUST_BETWEEN,
    JUST_AROUND
};

enum {
    FALIGN_STRETCH = 0,
    FALIGN_START,
    FALIGN_CENTER,
    FALIGN_END
};

enum {
    WS_NORMAL = 0,
    WS_NOWRAP,
    WS_PRE,
    WS_PRE_WRAP
};

/* Length unit representation */
enum {
    LEN_AUTO = 0,
    LEN_PX,
    LEN_PCT,    /* val is percent * 10 (e.g. 85.5% -> 855) */
    LEN_NONE
};

struct css_len {
    u8  kind;
    s16 val;
};

struct computed_style {
    u8  display;
    u8  position;
    u8  text_align;
    u8  white_space;
    u8  font_size;          /* px (10..48) */
    u8  flags;              /* BOLD=1, ITALIC=2, UNDERLINE=4, STRIKE=8, MONO=16, BORDER_BOX=32, HIDDEN_VIS=64, OVERFLOW_HID=128 */
    u8  flex_dir;           /* FLEX_ROW, FLEX_COL */
    u8  flex_wrap;
    u8  justify;
    u8  align_items;
    u8  flex_grow;
    u8  text_transform;     /* 0=none, 1=upper, 2=lower, 3=cap */
    u8  ext_flags;          /* CSX_BG_URL=1, CSX_IS_GRID=2, CSX_MASK_IMG=4, CSX_SUP=8, CSX_SUB=16, CSX_WORDMARK=32, CSX_TAGLINE=64 */
    u8  float_clear;        /* bits 0..1: float; bits 2..3: clear; FC_LIST_NONE=0x10, FC_INVERT_IMG=0x20, FC_FLEX_BASIS_0=0x40, FC_HTML_WH=0x80 */
    u8  aspect_w;           /* CSS aspect-ratio numerator (0 = auto) */
    u8  aspect_h;           /* CSS aspect-ratio denominator (0 = auto) */
    u16 color;
    u16 bg_color;
    u16 bg_grad_bot;        /* nonzero if linear-gradient */
    u16 border_color;
    s16 mt, mr, mb, ml;     /* px; AUTO margin encoded via margin_auto_flags */
    u8  margin_auto;        /* bit0=left auto, bit1=right auto */
    u8  bt, br, bb, bl;     /* border thickness px */
    u8  border_radius;
    u8  grid_cols;          /* 0=not multi-col grid, >=2 explicit grid column count */
    u8  grid_col_span;      /* 0/1=single track, >=2 spans multiple grid tracks (12 = full row) */
    u8  line_height_px;     /* 0=auto optical line height, >0 explicit line height px */
    s16 z_index;
    s16 pt, pr, pb, pl;     /* padding px */
    s16 gap_x, gap_y;
    s16 top_off, left_off;
    struct css_len width, min_width, max_width;
    struct css_len height, min_height, max_height;
};

#define CS_BOLD         0x01u
#define CS_ITALIC       0x02u
#define CS_UNDERLINE    0x04u
#define CS_STRIKE       0x08u
#define CS_MONO         0x10u
#define CS_BORDER_BOX   0x20u
#define CS_HIDDEN_VIS   0x40u
#define CS_OVERFLOW_HID 0x80u

#define CSX_BG_URL      0x01u
#define CSX_IS_GRID     0x02u
#define CSX_MASK_IMG    0x04u
#define CSX_SUP         0x08u
#define CSX_SUB         0x10u
#define CSX_WORDMARK    0x20u
#define CSX_TAGLINE     0x40u
#define CSX_NO_SHRINK   0x80u

#define FC_LIST_NONE    0x10u
#define FC_INVERT_IMG   0x20u
#define FC_FLEX_BASIS_0 0x40u
#define FC_HTML_W       0x80u

#define TT_MASK         0x03u
#define TT_HAS_LEFT     0x04u
#define TT_BOTTOM_OFF   0x08u
#define TT_RIGHT_OFF    0x10u
#define TT_LEFT_50      0x20u
#define TT_TRANS_X50    0x40u
#define TT_HIDE_TEXT    0x80u

struct float_zone {
    int y0, y1;
    int side;       /* 1 = left float (occupies ..x_edge), 2 = right float (occupies x_edge..) */
    int x_edge;     /* document X boundary including margin gutter */
};

static void (*g_paint_poll)(void);

#define MAX_CSS_VARS    1280
#define VAR_HT_SIZE     2048
#define MAX_CSS_RULES   10240
#define MAX_CSS_DECLS   40960
#define CSS_STR_CAP     786432
#define MAX_PAINT_CMDS  40960
#define MAX_HIT_BOXES   8192

struct css_var {
    u32  hash;
    u16  nlen;
    char name[62];
    char val[108];
};

#define DECL_IMPORTANT 0x01u
#define DECL_HAS_VAR   0x02u

struct css_decl {
    u32 val_off;
    u16 val_len;
    u8  prop_id;
    u8  flags;
};

#define RF_HAS_ATTR      0x01u
#define RF_SIMPLE        0x02u
#define RF_EXACT_TAG     0x04u
#define RF_EXACT_CLASS   0x08u
#define RF_ANC_TAG_EXACT 0x10u
#define RF_ANC_CLS_EXACT 0x20u
#define RF_DIRECT_PARENT 0x40u

struct css_rule {
    u32 sel_off;
    u32 cls_bloom;
    u32 cls_any_bloom;
    u32 req_attr_bloom;
    u32 anc_cls_bloom;
    u32 anc_cls_any;
    u16 req_anc_bit[4];
    u16 req_cls_h[4];
    u16 req_id_h[3];
    u16 req_attr_h[2];
    u16 req_id_hash16;
    u16 first_cls_hash16;
    u16 sel_len;
    u16 specificity;
    u16 decl_start;
    u16 decl_count;
    s16 media_min_w;
    s16 media_max_w;
    u8  key_tag;
    u8  req_anc_tag[2];
    u8  req_pseudo;
    u8  req_flags;
    u8  pad_rule;
    s16 next_bucket;
};

enum {
    PCMD_RECT = 0,
    PCMD_ROUND_RECT,
    PCMD_GRAD_RECT,
    PCMD_BORDER_ROUND,
    PCMD_LINE,
    PCMD_CIRCLE,
    PCMD_TEXT,
    PCMD_IMAGE,
    PCMD_CANVAS,
    PCMD_INPUT_BOX
};

struct paint_cmd {
    u8  kind;
    u8  font_size;
    u8  flags;          /* CS_BOLD | CS_ITALIC | CS_UNDERLINE | CS_STRIKE | CS_MONO | CS_OVERFLOW_HID */
    u8  radius;
    s32 x, y, w, h;
    u16 col1, col2;
    u32 text_off;       /* offset in dom->str_pool or css_str (high bit 0x80000000 = css_str) */
    u16 text_len;
    s16 slot_or_node;   /* image_slot, canvas_slot, or dom_node for PCMD_INPUT_BOX */
};

struct layout_state {
    u32 magic;
    int vp_w, vp_h;
    int doc_height;
    int recursion_depth;
    u32 layout_steps;
    u16 page_bg;
    u16 cur_eff_bg;
    u8  styles_valid;
    u8  styles_reader;
    u8  styles_pseudo;
    u8  any_attr_rules;
    u32 styles_dom_gen;
    int styles_rule_cnt;

    int var_count;
    int var_resolved_decl;
    int var_resolved_vcnt;
    int rule_count;
    int decl_count;
    int css_str_used;
    int cmd_count;
    int hit_count;
    u32 pix_used;       /* in u16 units (max CSS_PIXEL_POOL / 2) */

    int               float_count;
    struct float_zone floats[8];

    u8                    prop_lens[160];
    u8                    prop_ht[256];
    s16                   tag_head[TAG_COUNT + 2];
    s16                   anc_tag_head[TAG_COUNT + 2];
    s16                   id_head[128];
    s16                   cls_ht[512];
    s16                   anc_bit_head[1024];
    u32                   anc_rules_mask[32];
    u32                   anc_tag_mask[4];
    s16                   any_cls_head;
    s16                   univ_head;

    /* Cascade filter scratch (kept in layout arena to preserve 64 KB MIPS32 stack) */
    u32                   doc_cls_bits[128];
    u32                   doc_id_bits[1024];
    u32                   doc_attr_bits[128];
    u32                   stk_anc_bits[64][32];
    u32                   stk_anc_cls32[64];
    u32                   stk_anc_tag[64][4];
    u8                    stk_anc_slot[64];
    s16                   stk_tbl_pad[64];
    u8                    stk_tbl_bdr[64];
    s16                   stk_open_node[64];

    s16                   var_ht[VAR_HT_SIZE];
    struct css_var        vars[MAX_CSS_VARS];
    struct css_rule       rules[MAX_CSS_RULES];
    struct css_decl       decls[MAX_CSS_DECLS];
    char                  css_str[CSS_STR_CAP];
    struct computed_style styles[DOM_MAX_NODES];
    struct paint_cmd      cmds[MAX_PAINT_CMDS];
    struct hit_box        hits[MAX_HIT_BOXES];
    struct web_image_slot images[CSS_MAX_IMAGES];
    struct web_canvas_slot canvases[CSS_MAX_CANVASES];

    /* Downscaler scratch buffers for image decode */
    u32 img_acc[1280 * 4];
    u32 img_cols[1280];
    u16 img_xmap[4096];
    u8  img_alpha_row[4096];
};

typedef char check_layout_arena_fits[(sizeof(struct layout_state) + WEB_FONT_ARENA_RSV <= LAYOUT_ARENA_SIZE) ? 1 : -1];

static u16 *css_pixel_pool(void)
{
#ifdef WEB_HOST
    static u16 *host_pp;
    if (!host_pp) host_pp = (u16 *)calloc(CSS_PIXEL_POOL / 2, sizeof(u16));
    return host_pp;
#else
    return (u16 *)KSEG0(BROWSER_PIXPOOL_PHYS);
#endif
}

struct layout_state *css_layout_arena(void)
{
#ifdef WEB_HOST
    static struct layout_state *host_ls;
    if (!host_ls) {
        host_ls = (struct layout_state *)calloc(1, sizeof(struct layout_state));
    }
    return host_ls;
#else
    return (struct layout_state *)KSEG0(LAYOUT_ARENA_PHYS);
#endif
}

u16 *css_backbuf(void)
{
#ifdef WEB_HOST
    static u16 *host_bb;
    if (!host_bb) host_bb = (u16 *)calloc(1280 * 720, sizeof(u16));
    return host_bb;
#else
    return (u16 *)KSEG0(BROWSER_BACKBUF_PHYS);
#endif
}

static u32 css_intern(struct layout_state *ls, const char *s, int len)
{
    if (!s || len <= 0) return 0;
    if (ls->css_str_used + len + 1 >= CSS_STR_CAP) return 0;
    u32 off = (u32)ls->css_str_used;
    cl_memcpy(ls->css_str + off, s, (u32)len);
    ls->css_str[off + len] = 0;
    ls->css_str_used += len + 1;
    return off;
}

enum {
    P_DISPLAY = 0, P_GRID_TEMPLATE_COLUMNS, P_VISIBILITY, P_OPACITY, P_POSITION,
    P_LEFT, P_TOP, P_INSET, P_INSET_INLINE_START, P_INSET_BLOCK_START,
    P_OVERFLOW, P_OVERFLOW_X, P_OVERFLOW_Y, P_CLIP, P_CLIP_PATH,
    P_COLOR, P_BACKGROUND_COLOR, P_BACKGROUND, P_BACKGROUND_IMAGE,
    P_FONT, P_FONT_SIZE, P_LINE_HEIGHT, P_FONT_WEIGHT, P_FONT_STYLE, P_FONT_FAMILY,
    P_TEXT_DECORATION, P_TEXT_DECORATION_LINE, P_TEXT_ALIGN, P_TEXT_TRANSFORM, P_WHITE_SPACE,
    P_BOX_SIZING, P_WIDTH, P_INLINE_SIZE, P_MIN_WIDTH, P_MIN_INLINE_SIZE, P_MAX_WIDTH, P_MAX_INLINE_SIZE,
    P_HEIGHT, P_BLOCK_SIZE, P_MIN_HEIGHT, P_MIN_BLOCK_SIZE, P_MAX_HEIGHT, P_MAX_BLOCK_SIZE,
    P_MARGIN, P_MARGIN_INLINE, P_MARGIN_BLOCK, P_MARGIN_TOP, P_MARGIN_BOTTOM, P_MARGIN_LEFT, P_MARGIN_RIGHT,
    P_MARGIN_BLOCK_START, P_MARGIN_BLOCK_END, P_MARGIN_INLINE_START, P_MARGIN_INLINE_END,
    P_PADDING, P_PADDING_INLINE, P_PADDING_BLOCK, P_PADDING_TOP, P_PADDING_RIGHT, P_PADDING_BOTTOM, P_PADDING_LEFT,
    P_PADDING_BLOCK_START, P_PADDING_BLOCK_END, P_PADDING_INLINE_START, P_PADDING_INLINE_END,
    P_BORDER, P_BORDER_TOP, P_BORDER_RIGHT, P_BORDER_BOTTOM, P_BORDER_LEFT,
    P_BORDER_COLOR, P_BORDER_TOP_COLOR, P_BORDER_BOTTOM_COLOR, P_BORDER_LEFT_COLOR, P_BORDER_RIGHT_COLOR,
    P_BORDER_WIDTH, P_BORDER_TOP_WIDTH, P_BORDER_RIGHT_WIDTH, P_BORDER_BOTTOM_WIDTH, P_BORDER_LEFT_WIDTH,
    P_BORDER_RADIUS, P_FLEX_DIRECTION, P_FLEX_WRAP, P_FLEX_FLOW, P_FLEX_SHRINK,
    P_JUSTIFY_CONTENT, P_ALIGN_ITEMS, P_PLACE_ITEMS,
    P_GAP, P_GRID_GAP, P_COLUMN_GAP, P_ROW_GAP, P_FLEX, P_FLEX_GROW, P_FLEX_BASIS,
    P_GRID_COLUMN, P_GRID_COLUMN_START, P_GRID_COLUMN_END, P_GRID_TEMPLATE, P_GRID_TEMPLATE_AREAS,
    P_VERTICAL_ALIGN, P_Z_INDEX, P_ASPECT_RATIO, P_FILTER, P_WEBKIT_FILTER,
    P_LIST_STYLE, P_LIST_STYLE_TYPE,
    P_FLOAT, P_CLEAR, P_MASK_IMAGE, P_WEBKIT_MASK_IMAGE, P_MASK, P_WEBKIT_MASK,
    P_TEXT_INDENT, P_TRANSFORM, P_RIGHT, P_INSET_INLINE_END, P_BOTTOM, P_INSET_BLOCK_END,
    P_BOX_SHADOW, P_ANIMATION, P_ANIMATION_DIRECTION,
    P_CSS_PROP_COUNT
};

static const char * const k_css_props[P_CSS_PROP_COUNT] = {
    [P_DISPLAY] = "display", [P_GRID_TEMPLATE_COLUMNS] = "grid-template-columns",
    [P_VISIBILITY] = "visibility", [P_OPACITY] = "opacity", [P_POSITION] = "position",
    [P_LEFT] = "left", [P_TOP] = "top", [P_INSET] = "inset",
    [P_INSET_INLINE_START] = "inset-inline-start", [P_INSET_BLOCK_START] = "inset-block-start",
    [P_OVERFLOW] = "overflow", [P_OVERFLOW_X] = "overflow-x", [P_OVERFLOW_Y] = "overflow-y",
    [P_CLIP] = "clip", [P_CLIP_PATH] = "clip-path",
    [P_COLOR] = "color", [P_BACKGROUND_COLOR] = "background-color",
    [P_BACKGROUND] = "background", [P_BACKGROUND_IMAGE] = "background-image",
    [P_FONT] = "font", [P_FONT_SIZE] = "font-size", [P_LINE_HEIGHT] = "line-height",
    [P_FONT_WEIGHT] = "font-weight", [P_FONT_STYLE] = "font-style", [P_FONT_FAMILY] = "font-family",
    [P_TEXT_DECORATION] = "text-decoration", [P_TEXT_DECORATION_LINE] = "text-decoration-line",
    [P_TEXT_ALIGN] = "text-align", [P_TEXT_TRANSFORM] = "text-transform", [P_WHITE_SPACE] = "white-space",
    [P_BOX_SIZING] = "box-sizing",
    [P_WIDTH] = "width", [P_INLINE_SIZE] = "inline-size",
    [P_MIN_WIDTH] = "min-width", [P_MIN_INLINE_SIZE] = "min-inline-size",
    [P_MAX_WIDTH] = "max-width", [P_MAX_INLINE_SIZE] = "max-inline-size",
    [P_HEIGHT] = "height", [P_BLOCK_SIZE] = "block-size",
    [P_MIN_HEIGHT] = "min-height", [P_MIN_BLOCK_SIZE] = "min-block-size",
    [P_MAX_HEIGHT] = "max-height", [P_MAX_BLOCK_SIZE] = "max-block-size",
    [P_MARGIN] = "margin", [P_MARGIN_INLINE] = "margin-inline", [P_MARGIN_BLOCK] = "margin-block",
    [P_MARGIN_TOP] = "margin-top", [P_MARGIN_BOTTOM] = "margin-bottom",
    [P_MARGIN_LEFT] = "margin-left", [P_MARGIN_RIGHT] = "margin-right",
    [P_MARGIN_BLOCK_START] = "margin-block-start", [P_MARGIN_BLOCK_END] = "margin-block-end",
    [P_MARGIN_INLINE_START] = "margin-inline-start", [P_MARGIN_INLINE_END] = "margin-inline-end",
    [P_PADDING] = "padding", [P_PADDING_INLINE] = "padding-inline", [P_PADDING_BLOCK] = "padding-block",
    [P_PADDING_TOP] = "padding-top", [P_PADDING_RIGHT] = "padding-right",
    [P_PADDING_BOTTOM] = "padding-bottom", [P_PADDING_LEFT] = "padding-left",
    [P_PADDING_BLOCK_START] = "padding-block-start", [P_PADDING_BLOCK_END] = "padding-block-end",
    [P_PADDING_INLINE_START] = "padding-inline-start", [P_PADDING_INLINE_END] = "padding-inline-end",
    [P_BORDER] = "border", [P_BORDER_TOP] = "border-top", [P_BORDER_RIGHT] = "border-right",
    [P_BORDER_BOTTOM] = "border-bottom", [P_BORDER_LEFT] = "border-left",
    [P_BORDER_COLOR] = "border-color", [P_BORDER_TOP_COLOR] = "border-top-color",
    [P_BORDER_BOTTOM_COLOR] = "border-bottom-color", [P_BORDER_LEFT_COLOR] = "border-left-color",
    [P_BORDER_RIGHT_COLOR] = "border-right-color",
    [P_BORDER_WIDTH] = "border-width", [P_BORDER_TOP_WIDTH] = "border-top-width",
    [P_BORDER_RIGHT_WIDTH] = "border-right-width", [P_BORDER_BOTTOM_WIDTH] = "border-bottom-width",
    [P_BORDER_LEFT_WIDTH] = "border-left-width",
    [P_BORDER_RADIUS] = "border-radius",
    [P_FLEX_DIRECTION] = "flex-direction", [P_FLEX_WRAP] = "flex-wrap",
    [P_FLEX_FLOW] = "flex-flow", [P_FLEX_SHRINK] = "flex-shrink",
    [P_JUSTIFY_CONTENT] = "justify-content", [P_ALIGN_ITEMS] = "align-items", [P_PLACE_ITEMS] = "place-items",
    [P_GAP] = "gap", [P_GRID_GAP] = "grid-gap", [P_COLUMN_GAP] = "column-gap", [P_ROW_GAP] = "row-gap",
    [P_FLEX] = "flex", [P_FLEX_GROW] = "flex-grow", [P_FLEX_BASIS] = "flex-basis",
    [P_GRID_COLUMN] = "grid-column", [P_GRID_COLUMN_START] = "grid-column-start",
    [P_GRID_COLUMN_END] = "grid-column-end", [P_GRID_TEMPLATE] = "grid-template",
    [P_GRID_TEMPLATE_AREAS] = "grid-template-areas",
    [P_VERTICAL_ALIGN] = "vertical-align", [P_Z_INDEX] = "z-index",
    [P_ASPECT_RATIO] = "aspect-ratio", [P_FILTER] = "filter", [P_WEBKIT_FILTER] = "-webkit-filter",
    [P_LIST_STYLE] = "list-style", [P_LIST_STYLE_TYPE] = "list-style-type",
    [P_FLOAT] = "float", [P_CLEAR] = "clear",
    [P_MASK_IMAGE] = "mask-image", [P_WEBKIT_MASK_IMAGE] = "-webkit-mask-image",
    [P_MASK] = "mask", [P_WEBKIT_MASK] = "-webkit-mask",
    [P_TEXT_INDENT] = "text-indent", [P_TRANSFORM] = "transform",
    [P_RIGHT] = "right", [P_INSET_INLINE_END] = "inset-inline-end",
    [P_BOTTOM] = "bottom", [P_INSET_BLOCK_END] = "inset-block-end",
    [P_BOX_SHADOW] = "box-shadow",
    [P_ANIMATION] = "animation", [P_ANIMATION_DIRECTION] = "animation-direction"
};

static u32 hash_prop_name(const char *prop, int plen)
{
    u32 c0 = (u32)cl_tolower((u8)prop[0]);
    u32 c1 = (u32)cl_tolower((u8)prop[1]);
    u32 cl = (u32)cl_tolower((u8)prop[plen - 1]);
    return ((u32)plen * 41u + c0 * 131u + c1 * 17u + cl * 7u) & 255u;
}

static int lookup_prop_id(const struct layout_state *ls, const char *prop, int plen)
{
    if (plen < 3 || plen > 22 || (prop[0] == '-' && prop[1] == '-'))
        return -1;
    u32 c0 = (u32)cl_tolower((u8)prop[0]);
    u32 h = hash_prop_name(prop, plen);
    for (;;) {
        u8 slot = ls->prop_ht[h];
        if (!slot)
            return -1;
        unsigned k = (unsigned)(slot - 1u);
        if ((int)ls->prop_lens[k] == plen && c0 == (u32)(u8)k_css_props[k][0] &&
            cl_strncasecmp(prop, k_css_props[k], plen) == 0)
            return (int)k;
        h = (h + 1u) & 255u;
    }
}

void css_reset_styles(struct layout_state *ls)
{
    ls->styles_valid = 0;
    ls->var_count = 0;
    ls->var_resolved_decl = 0;
    ls->var_resolved_vcnt = 0;
    ls->rule_count = 0;
    ls->decl_count = 0;
    ls->css_str_used = 1;
    ls->css_str[0] = 0;
    cl_memset(ls->prop_ht, 0, sizeof(ls->prop_ht));
    for (unsigned k = 0; k < P_CSS_PROP_COUNT; k++) {
        int l = cl_strlen(k_css_props[k]);
        ls->prop_lens[k] = (u8)l;
        u32 h = hash_prop_name(k_css_props[k], l);
        while (ls->prop_ht[h])
            h = (h + 1u) & 255u;
        ls->prop_ht[h] = (u8)(k + 1u);
    }
    ls->cmd_count = 0;
    ls->hit_count = 0;
    for (int i = 0; i < VAR_HT_SIZE; i++) ls->var_ht[i] = -1;
}

void css_reset_all(struct layout_state *ls)
{
    css_reset_styles(ls);
    ls->pix_used = 0;
    ls->page_bg = CSS_RGB(255, 255, 255);
    cl_memset(ls->images, 0, sizeof(ls->images));
    cl_memset(ls->canvases, 0, sizeof(ls->canvases));
    ls->magic = 0x4353534Cu;
}

/* ---- CSS Parser (`@media`, `@layer`, `:root` / theme variables, specificity, rules) ---- */

static u32 css_hash_ci(const char *s, int len)
{
    u32 h = 2166136261u;
    for (int i = 0; i < len; i++) {
        h ^= (u32)cl_tolower((u8)s[i]);
        h *= 16777619u;
    }
    return h ? h : 1u;
}

static void css_set_var(struct layout_state *ls, const char *name, int nlen, const char *val, int vlen)
{
    if (nlen <= 2 || nlen >= 62) return;
    while (vlen > 0 && cl_isspace((u8)*val)) { val++; vlen--; }
    while (vlen > 0 && cl_isspace((u8)val[vlen - 1])) vlen--;
    if (vlen >= 108) vlen = 107;
    u32 h = css_hash_ci(name, nlen);
    u32 mask = VAR_HT_SIZE - 1u;
    u32 slot = h & mask;
    for (int probe = 0; probe < VAR_HT_SIZE; probe++) {
        int idx = ls->var_ht[slot];
        if (idx < 0) {
            if (ls->var_count >= MAX_CSS_VARS) return;
            idx = ls->var_count++;
            ls->var_ht[slot] = (s16)idx;
            struct css_var *v = &ls->vars[idx];
            v->hash = h;
            v->nlen = (u16)nlen;
            cl_memcpy(v->name, name, (u32)nlen);
            v->name[nlen] = 0;
            cl_memcpy(v->val, val, (u32)vlen);
            v->val[vlen] = 0;
            return;
        }
        struct css_var *v = &ls->vars[idx];
        if (v->hash == h && (int)v->nlen == nlen && cl_strncasecmp(v->name, name, nlen) == 0) {
            cl_memcpy(v->val, val, (u32)vlen);
            v->val[vlen] = 0;
            return;
        }
        slot = (slot + 1u) & mask;
    }
}

static const char *css_get_var(const struct layout_state *ls, const char *name, int nlen)
{
    if (nlen <= 2 || nlen >= 62) return 0;
    u32 h = css_hash_ci(name, nlen);
    u32 mask = VAR_HT_SIZE - 1u;
    u32 slot = h & mask;
    for (int probe = 0; probe < VAR_HT_SIZE; probe++) {
        int idx = ls->var_ht[slot];
        if (idx < 0) return 0;
        const struct css_var *v = &ls->vars[idx];
        if (v->hash == h && (int)v->nlen == nlen && cl_strncasecmp(v->name, name, nlen) == 0)
            return v->val;
        slot = (slot + 1u) & mask;
    }
    return 0;
}

/* Expand `var(--foo, fallback)` into `out` (supports nested custom properties up to 4 levels) */
static int css_expand_vars_once_ex(const struct layout_state *ls, const char *src, int len,
                                   char *out, int cap, int *io_had_missing)
{
    int o = 0, i = 0;
    while (i < len && o + 1 < cap) {
        if (i + 5 <= len && cl_strncasecmp(src + i, "var(", 4) == 0) {
            int p = i + 4, depth = 1, comma = -1;
            while (p < len && depth > 0) {
                if (src[p] == '(') depth++;
                else if (src[p] == ')') { depth--; if (depth == 0) break; }
                else if (src[p] == ',' && depth == 1 && comma < 0) comma = p;
                p++;
            }
            int name_end = (comma >= 0) ? comma : p;
            int ns = i + 4;
            while (ns < name_end && cl_isspace((u8)src[ns])) ns++;
            while (name_end > ns && cl_isspace((u8)src[name_end - 1])) name_end--;
            const char *found = css_get_var(ls, src + ns, name_end - ns);
            if (found) {
                int fl = cl_strlen(found);
                for (int k = 0; k < fl && o + 1 < cap; k++) out[o++] = found[k];
            } else {
                if (io_had_missing) *io_had_missing = 1;
                if (comma >= 0 && comma + 1 < p) {
                    int fs = comma + 1, fe = p;
                    while (fs < fe && cl_isspace((u8)src[fs])) fs++;
                    while (fe > fs && cl_isspace((u8)src[fe - 1])) fe--;
                    for (int k = fs; k < fe && o + 1 < cap; k++) out[o++] = src[k];
                }
            }
            i = (p < len && src[p] == ')') ? p + 1 : p;
            continue;
        }
        out[o++] = src[i++];
    }
    out[o] = 0;
    return o;
}

static int css_expand_vars_ex(const struct layout_state *ls, const char *src, int len,
                              char *out, int cap, int *out_missing)
{
    char tmp[256];
    int miss = 0;
    int cur_len = css_expand_vars_once_ex(ls, src, len, out, cap, &miss);
    for (int pass = 0; pass < 4 && cl_contains_ci(out, cur_len, "var("); pass++) {
        int tl = css_expand_vars_once_ex(ls, out, cur_len, tmp, sizeof(tmp), &miss);
        if (tl >= cap) tl = cap - 1;
        cl_memcpy(out, tmp, (u32)tl);
        out[tl] = 0;
        cur_len = tl;
    }
    if (out_missing) *out_missing = miss;
    return cur_len;
}

static int css_expand_vars(const struct layout_state *ls, const char *src, int len, char *out, int cap)
{
    return css_expand_vars_ex(ls, src, len, out, cap, 0);
}

static void pre_resolve_decl_vars(struct layout_state *ls)
{
    if (ls->var_count <= 0) return;
    if (ls->var_resolved_decl == ls->decl_count && ls->var_resolved_vcnt == ls->var_count) return;
    int start_d = (ls->var_resolved_vcnt == ls->var_count) ? ls->var_resolved_decl : 0;
    char exp_buf[256];
    for (int d = start_d; d < ls->decl_count; d++) {
        struct css_decl *dc = &ls->decls[d];
        if (!(dc->flags & DECL_HAS_VAR)) continue;
        int miss = 0;
        int elen = css_expand_vars_ex(ls, ls->css_str + dc->val_off, dc->val_len, exp_buf, sizeof(exp_buf), &miss);
        if (!miss && elen > 0 && !cl_contains_ci(exp_buf, elen, "var(") &&
            ls->css_str_used + elen + 1 < CSS_STR_CAP - 1024) {
            u32 noff = css_intern(ls, exp_buf, elen);
            if (noff) {
                dc->val_off = noff;
                dc->val_len = (u16)elen;
                dc->flags &= (u8)~DECL_HAS_VAR;
            }
        }
    }
    ls->var_resolved_decl = ls->decl_count;
    ls->var_resolved_vcnt = ls->var_count;
}

/* Compute CSS specificity: (#id * 256) + (.class/[attr]/:pseudo * 16) + tag (:where() = 0) */
static u16 calc_specificity(const char *sel, int len)
{
    int ids = 0, cls = 0, tags = 0;
    int i = 0;
    while (i < len) {
        char c = sel[i];
        if (c == '\\' && i + 1 < len) { i += 2; continue; }
        if (cl_isspace((u8)c) || c == '>' || c == '+' || c == '~') { i++; continue; }
        if (c == '*') { i++; continue; }
        if (c == '#') {
            ids++;
            i++;
            while (i < len) {
                if (sel[i] == '\\' && i + 1 < len) { i += 2; continue; }
                if (cl_isspace((u8)sel[i]) || sel[i] == '.' || sel[i] == '#' || sel[i] == '[' || sel[i] == ':' ||
                    sel[i] == '>' || sel[i] == '+' || sel[i] == '~') break;
                i++;
            }
        } else if (c == '.') {
            cls++;
            i++;
            while (i < len) {
                if (sel[i] == '\\' && i + 1 < len) { i += 2; continue; }
                if (cl_isspace((u8)sel[i]) || sel[i] == '.' || sel[i] == '#' || sel[i] == '[' || sel[i] == ':' ||
                    sel[i] == '>' || sel[i] == '+' || sel[i] == '~') break;
                i++;
            }
        } else if (c == '[') {
            cls++;
            while (i < len && sel[i] != ']') i++;
            if (i < len) i++;
        } else if (c == ':') {
            i++;
            if (i < len && sel[i] == ':') {
                /* Unsupported pseudo-element (::before / ::after / ::-webkit-*) -> mark unreachable! */
                return 0xFFFFu;
            }
            int ps = i;
            while (i < len && ((sel[i] >= 'a' && sel[i] <= 'z') || (sel[i] >= 'A' && sel[i] <= 'Z') ||
                   cl_isdigit((u8)sel[i]) || sel[i] == '-' || sel[i] == '_'))
                i++;
            int plen = i - ps;
            const char *pn = sel + ps;
            int sup = 0, is_where = 0;
            switch (plen) {
            case 2: sup = cl_strncasecmp(pn, "is", 2) == 0; break;
            case 3: sup = cl_strncasecmp(pn, "not", 3) == 0; break;
            case 4: sup = cl_strncasecmp(pn, "root", 4) == 0 || cl_strncasecmp(pn, "host", 4) == 0 ||
                          cl_strncasecmp(pn, "link", 4) == 0; break;
            case 5: is_where = cl_strncasecmp(pn, "where", 5) == 0;
                    sup = is_where || cl_strncasecmp(pn, "hover", 5) == 0 ||
                          cl_strncasecmp(pn, "focus", 5) == 0 || cl_strncasecmp(pn, "empty", 5) == 0; break;
            case 6: sup = cl_strncasecmp(pn, "active", 6) == 0; break;
            case 7: sup = cl_strncasecmp(pn, "visited", 7) == 0 || cl_strncasecmp(pn, "checked", 7) == 0 ||
                          cl_strncasecmp(pn, "enabled", 7) == 0; break;
            case 8: sup = cl_strncasecmp(pn, "any-link", 8) == 0 || cl_strncasecmp(pn, "disabled", 8) == 0 ||
                          cl_strncasecmp(pn, "required", 8) == 0 || cl_strncasecmp(pn, "optional", 8) == 0; break;
            case 9: sup = cl_strncasecmp(pn, "nth-child", 9) == 0 || cl_strncasecmp(pn, "read-only", 9) == 0; break;
            case 10: sup = cl_strncasecmp(pn, "last-child", 10) == 0 || cl_strncasecmp(pn, "only-child", 10) == 0 ||
                           cl_strncasecmp(pn, "read-write", 10) == 0; break;
            case 11: sup = cl_strncasecmp(pn, "first-child", 11) == 0; break;
            case 12: sup = cl_strncasecmp(pn, "focus-within", 12) == 0 || cl_strncasecmp(pn, "last-of-type", 12) == 0; break;
            case 13: sup = cl_strncasecmp(pn, "focus-visible", 13) == 0 || cl_strncasecmp(pn, "first-of-type", 13) == 0; break;
            case 17: sup = cl_strncasecmp(pn, "placeholder-shown", 17) == 0; break;
            default: sup = 0; break;
            }
            if (!sup)
                return 0xFFFFu;
            if (!is_where) cls++;
            if (i < len && sel[i] == '(') {
                int d = 1; i++;
                while (i < len && d > 0) {
                    if (sel[i] == '\\' && i + 1 < len) { i += 2; continue; }
                    if (sel[i] == '(') d++;
                    else if (sel[i] == ')') d--;
                    i++;
                }
            }
        } else {
            tags++;
            while (i < len) {
                if (sel[i] == '\\' && i + 1 < len) { i += 2; continue; }
                if (cl_isspace((u8)sel[i]) || sel[i] == '.' || sel[i] == '#' ||
                    sel[i] == '[' || sel[i] == ':' || sel[i] == '>' || sel[i] == '+' || sel[i] == '~')
                    break;
                i++;
            }
        }
    }
    if (ids > 60) ids = 60;
    if (cls > 15) cls = 15;
    if (tags > 15) tags = 15;
    return (u16)((ids << 8) | (cls << 4) | tags);
}

static u32 calc_cls_hash32(const char *s, int len)
{
    u32 h = 5381u;
    for (int i = 0; i < len; i++)
        h = ((h << 5) + h) ^ (u32)cl_tolower((u8)s[i]);
    return h;
}

static u32 calc_cls_token_bloom(const char *s, int len)
{
    u32 h = calc_cls_hash32(s, len);
    return (1u << (h & 31u)) | (1u << ((h >> 6) & 31u));
}

static u16 calc_id_hash16(const char *s, int len)
{
    u32 h = calc_cls_hash32(s, len);
    return (u16)(((h ^ (h >> 16)) & 0xFFFFu) | 1u);
}

static void set_anc_bits1024(u32 bits[32], u32 h)
{
    u32 b0 = h & 1023u;
    u32 b1 = (h >> 10) & 1023u;
    u32 b2 = (h >> 20) & 1023u;
    u32 b3 = ((h * 2654435761u) >> 22) & 1023u;
    bits[b0 >> 5] |= (1u << (b0 & 31u));
    bits[b1 >> 5] |= (1u << (b1 & 31u));
    bits[b2 >> 5] |= (1u << (b2 & 31u));
    bits[b3 >> 5] |= (1u << (b3 & 31u));
}

static void record_req_anc_bits(u16 req_anc_bit[4], int *anc_tok_cnt, u32 h)
{
    u16 b0 = (u16)(h & 1023u);
    u16 b1 = (u16)((h >> 10) & 1023u);
    u16 b2 = (u16)((h >> 20) & 1023u);
    u16 b3 = (u16)(((h * 2654435761u) >> 22) & 1023u);
    int n = *anc_tok_cnt;
    if (n == 0) {
        req_anc_bit[0] = b0;
        req_anc_bit[1] = b1;
        req_anc_bit[2] = b2;
        req_anc_bit[3] = b3;
    } else if (n == 1) {
        req_anc_bit[2] = b0;
        req_anc_bit[3] = b1;
    } else if (n == 2) {
        req_anc_bit[3] = b0;
    }
    (*anc_tok_cnt) = n + 1;
}

static void record_req_cls_hash(u16 req_cls_h[4], const char *s, int len)
{
    u32 h = calc_cls_hash32(s, len);
    u16 h1 = (u16)(h & 4095u);
    u16 h2 = (u16)(((h >> 12) ^ (h >> 20)) & 4095u);
    for (int k = 0; k + 1 < 4; k += 2) {
        if (req_cls_h[k] == 0xFFFFu) {
            req_cls_h[k] = h1;
            req_cls_h[k + 1] = h2;
            return;
        }
        if (req_cls_h[k] == h1 && req_cls_h[k + 1] == h2)
            return;
    }
}

static void record_req_id_hash(u16 req_id_h[3], const char *s, int len)
{
    if (req_id_h[0] != 0xFFFFu) return;
    u32 h = calc_cls_hash32(s, len);
    req_id_h[0] = (u16)(h & 32767u);
    req_id_h[1] = (u16)((h >> 15) & 32767u);
    req_id_h[2] = (u16)(((h * 2654435761u) >> 17) & 32767u);
}

static void record_req_attr_hash(u16 req_attr_h[2], const char *s, int len)
{
    if (req_attr_h[0] != 0xFFFFu) return;
    u32 h = calc_cls_hash32(s, len);
    req_attr_h[0] = (u16)(h & 4095u);
    req_attr_h[1] = (u16)(((h >> 12) ^ (h >> 20)) & 4095u);
}

static void extract_branch_rightmost_cls(const char *s, int len, u8 *out_tag,
                                         u32 *out_cls, u8 *out_ps)
{
    *out_tag = 0;
    *out_cls = 0;
    *out_ps = 0;
    int last_comb = -1, brk = 0, par = 0;
    for (int i = 0; i < len; i++) {
        char c = s[i];
        if (c == '\\' && i + 1 < len) { i++; continue; }
        if (c == '[') brk++;
        else if (c == ']' && brk > 0) brk--;
        else if (c == '(') par++;
        else if (c == ')' && par > 0) par--;
        else if (!brk && !par && (cl_isspace((u8)c) || c == '>' || c == '+' || c == '~'))
            last_comb = i;
    }
    const char *sub = s + (last_comb + 1);
    int slen = len - (last_comb + 1);
    int i = 0;
    if (slen > 0 && ((sub[0] >= 'a' && sub[0] <= 'z') || (sub[0] >= 'A' && sub[0] <= 'Z'))) {
        while (i < slen && ((sub[i] >= 'a' && sub[i] <= 'z') || (sub[i] >= 'A' && sub[i] <= 'Z') ||
               cl_isdigit((u8)sub[i]) || sub[i] == '-'))
            i++;
        u8 tg = dom_tag_from_name(sub, i);
        *out_tag = tg ? tg : 0xFEu;
    } else if (slen > 0 && sub[0] == '*') {
        i = 1;
    }
    while (i < slen) {
        char c = sub[i];
        if (c == '[') {
            while (i < slen && sub[i] != ']') i++;
            if (i < slen) i++;
        } else if (c == ':') {
            i++;
            int ps = i;
            while (i < slen && ((sub[i] >= 'a' && sub[i] <= 'z') || (sub[i] >= 'A' && sub[i] <= 'Z') ||
                   cl_isdigit((u8)sub[i]) || sub[i] == '-' || sub[i] == '_'))
                i++;
            int pl = i - ps;
            if (pl == 5 && cl_strncasecmp(sub + ps, "hover", 5) == 0) *out_ps |= DOM_PS_HOVER;
            else if ((pl == 5 && cl_strncasecmp(sub + ps, "focus", 5) == 0) ||
                     (pl == 13 && cl_strncasecmp(sub + ps, "focus-visible", 13) == 0) ||
                     (pl == 12 && cl_strncasecmp(sub + ps, "focus-within", 12) == 0)) *out_ps |= DOM_PS_FOCUS;
            else if (pl == 6 && cl_strncasecmp(sub + ps, "active", 6) == 0) *out_ps |= DOM_PS_ACTIVE;
            else if (pl == 7 && cl_strncasecmp(sub + ps, "visited", 7) == 0) *out_ps |= DOM_PS_VISITED;
            if (i < slen && sub[i] == '(') {
                int d = 1; i++;
                while (i < slen && d > 0) {
                    if (sub[i] == '\\' && i + 1 < slen) { i += 2; continue; }
                    if (sub[i] == '(') d++; else if (sub[i] == ')') d--;
                    i++;
                }
            }
        } else if (c == '.') {
            i++;
            char cbuf[128];
            int cl = 0;
            while (i < slen) {
                if (sub[i] == '\\' && i + 1 < slen) {
                    i++;
                    if (cl < 127) cbuf[cl++] = sub[i];
                    i++;
                } else if ((sub[i] >= 'a' && sub[i] <= 'z') || (sub[i] >= 'A' && sub[i] <= 'Z') ||
                           cl_isdigit((u8)sub[i]) || sub[i] == '-' || sub[i] == '_' || (u8)sub[i] >= 0x80u) {
                    if (cl < 127) cbuf[cl++] = sub[i];
                    i++;
                } else {
                    break;
                }
            }
            if (cl > 0)
                *out_cls |= calc_cls_token_bloom(cbuf, cl);
        } else {
            i++;
        }
    }
}

static void extract_compound_info(const char *sub, int slen,
                                  u8 *out_tag, u16 *out_id_hash16, u16 *out_first_cls_h16,
                                  u32 *out_cls_req, u32 *out_cls_any, u32 *out_attr_bloom,
                                  u8 *out_has_attr, u8 *out_pseudo, u8 *out_pure_tag,
                                  u16 req_cls_h[4], u16 req_id_h[3], u16 req_attr_h[2],
                                  u16 req_anc_bit[4], int *anc_tok_cnt)
{
    *out_tag = 0;
    *out_id_hash16 = 0;
    *out_first_cls_h16 = 0;
    *out_cls_req = 0;
    *out_cls_any = 0;
    *out_attr_bloom = 0;
    *out_has_attr = 0;
    *out_pseudo = 0;
    *out_pure_tag = 0;
    if (slen <= 0) return;

    int i = 0;
    if ((sub[0] >= 'a' && sub[0] <= 'z') || (sub[0] >= 'A' && sub[0] <= 'Z')) {
        while (i < slen && ((sub[i] >= 'a' && sub[i] <= 'z') || (sub[i] >= 'A' && sub[i] <= 'Z') ||
               cl_isdigit((u8)sub[i]) || sub[i] == '-'))
            i++;
        u8 tg = dom_tag_from_name(sub, i);
        *out_tag = tg ? tg : 0xFEu;
        if (i == slen && tg != 0)
            *out_pure_tag = 1;
    } else if (sub[0] == '*') {
        i = 1;
        if (i == slen)
            *out_pure_tag = 1;
    }

    while (i < slen) {
        char c = sub[i];
        if (c == '[') {
            *out_has_attr = 1;
            i++;
            while (i < slen && cl_isspace((u8)sub[i])) i++;
            int as = i;
            while (i < slen && ((sub[i] >= 'a' && sub[i] <= 'z') || (sub[i] >= 'A' && sub[i] <= 'Z') ||
                   cl_isdigit((u8)sub[i]) || sub[i] == '-' || sub[i] == '_' || sub[i] == ':'))
                i++;
            int al = i - as;
            if (al > 0) {
                *out_attr_bloom |= calc_cls_token_bloom(sub + as, al);
                if (req_attr_h) record_req_attr_hash(req_attr_h, sub + as, al);
            }
            while (i < slen && sub[i] != ']') i++;
            if (i < slen) i++;
        } else if (c == ':') {
            i++;
            int ps = i;
            while (i < slen && ((sub[i] >= 'a' && sub[i] <= 'z') || (sub[i] >= 'A' && sub[i] <= 'Z') ||
                   cl_isdigit((u8)sub[i]) || sub[i] == '-' || sub[i] == '_'))
                i++;
            int pl = i - ps;
            int arg_s = 0, arg_e = 0;
            if (i < slen && sub[i] == '(') {
                int d = 1; i++;
                arg_s = i;
                while (i < slen && d > 0) {
                    if (sub[i] == '\\' && i + 1 < slen) { i += 2; continue; }
                    if (sub[i] == '(') d++; else if (sub[i] == ')') d--;
                    if (d > 0) i++;
                }
                arg_e = i;
                if (i < slen && sub[i] == ')') i++;
            }
            if (pl == 5 && cl_strncasecmp(sub + ps, "hover", 5) == 0) *out_pseudo |= DOM_PS_HOVER;
            else if ((pl == 5 && cl_strncasecmp(sub + ps, "focus", 5) == 0) ||
                     (pl == 13 && cl_strncasecmp(sub + ps, "focus-visible", 13) == 0) ||
                     (pl == 12 && cl_strncasecmp(sub + ps, "focus-within", 12) == 0)) *out_pseudo |= DOM_PS_FOCUS;
            else if (pl == 6 && cl_strncasecmp(sub + ps, "active", 6) == 0) *out_pseudo |= DOM_PS_ACTIVE;
            else if (pl == 7 && cl_strncasecmp(sub + ps, "visited", 7) == 0) *out_pseudo |= DOM_PS_VISITED;
            else if (((pl == 2 && cl_strncasecmp(sub + ps, "is", 2) == 0) ||
                      (pl == 5 && cl_strncasecmp(sub + ps, "where", 5) == 0)) && arg_e > arg_s) {
                u32 common_cls = 0xFFFFFFFFu, union_cls = 0;
                u8  common_ps = 0xFFu, common_tag = 0;
                int all_have_cls = 1, same_tag = 1, nbr = 0, bp = arg_s;
                while (bp < arg_e) {
                    int bstart = bp, brk = 0, par = 0;
                    while (bp < arg_e) {
                        if (sub[bp] == '\\' && bp + 1 < arg_e) { bp += 2; continue; }
                        if (sub[bp] == '[') brk++;
                        else if (sub[bp] == ']' && brk > 0) brk--;
                        else if (sub[bp] == '(') par++;
                        else if (sub[bp] == ')' && par > 0) par--;
                        else if (!brk && !par && sub[bp] == ',') break;
                        bp++;
                    }
                    int bend = bp;
                    while (bstart < bend && cl_isspace((u8)sub[bstart])) bstart++;
                    while (bend > bstart && cl_isspace((u8)sub[bend - 1])) bend--;
                    if (bend > bstart) {
                        u32 b_cls = 0; u8 b_ps = 0, b_tg = 0;
                        extract_branch_rightmost_cls(sub + bstart, bend - bstart, &b_tg, &b_cls, &b_ps);
                        if (nbr == 0) common_tag = b_tg;
                        else if (b_tg != common_tag) same_tag = 0;
                        nbr++;
                        common_cls &= b_cls;
                        if (b_cls) union_cls |= b_cls; else all_have_cls = 0;
                        common_ps &= b_ps;
                    }
                    if (bp < arg_e && sub[bp] == ',') bp++;
                }
                if (nbr > 0) {
                    if (same_tag && common_tag && *out_tag == 0) *out_tag = common_tag;
                    *out_cls_req |= common_cls;
                    if (all_have_cls && union_cls && common_cls == 0 && *out_cls_any == 0)
                        *out_cls_any = union_cls;
                    *out_pseudo |= common_ps;
                }
            }
        } else if (c == '.') {
            i++;
            char cbuf[128];
            int cl = 0;
            while (i < slen) {
                if (sub[i] == '\\' && i + 1 < slen) {
                    i++;
                    if (cl < 127) cbuf[cl++] = sub[i];
                    i++;
                } else if ((sub[i] >= 'a' && sub[i] <= 'z') || (sub[i] >= 'A' && sub[i] <= 'Z') ||
                           cl_isdigit((u8)sub[i]) || sub[i] == '-' || sub[i] == '_' || (u8)sub[i] >= 0x80u) {
                    if (cl < 127) cbuf[cl++] = sub[i];
                    i++;
                } else {
                    break;
                }
            }
            if (cl > 0) {
                u32 ch32 = calc_cls_hash32(cbuf, cl);
                if (*out_first_cls_h16 == 0)
                    *out_first_cls_h16 = (u16)(((ch32 ^ (ch32 >> 16)) & 0xFFFFu) | 1u);
                *out_cls_req |= calc_cls_token_bloom(cbuf, cl);
                if (req_cls_h) record_req_cls_hash(req_cls_h, cbuf, cl);
                if (req_anc_bit && anc_tok_cnt)
                    record_req_anc_bits(req_anc_bit, anc_tok_cnt, ch32);
            }
        } else if (c == '#') {
            i++;
            char ibuf[128];
            int il = 0;
            while (i < slen) {
                if (sub[i] == '\\' && i + 1 < slen) {
                    i++;
                    if (il < 127) ibuf[il++] = sub[i];
                    i++;
                } else if (sub[i] == '.' || sub[i] == '#' || sub[i] == '[' || sub[i] == ':') {
                    break;
                } else {
                    if (il < 127) ibuf[il++] = sub[i];
                    i++;
                }
            }
            if (il > 0) {
                *out_id_hash16 = calc_id_hash16(ibuf, il);
                if (req_id_h) record_req_id_hash(req_id_h, ibuf, il);
                if (req_anc_bit && anc_tok_cnt)
                    record_req_anc_bits(req_anc_bit, anc_tok_cnt, calc_cls_hash32(ibuf, il) ^ 0x9E3779B9u);
            }
        } else {
            i++;
        }
    }
}

static int is_plain_cls_ident(const char *s, int len)
{
    if (len <= 0) return 0;
    for (int k = 0; k < len; k++) {
        char ch = s[k];
        if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
              cl_isdigit((u8)ch) || ch == '-' || ch == '_' || (u8)ch >= 0x80u))
            return 0;
    }
    return 1;
}

static int check_opt_tag_dot_cls(const char *s0, int l0, u8 key_tag, int *out_cls_off)
{
    if (key_tag == 0xFEu) return 0;
    int di = 0;
    while (di < l0 && ((s0[di] >= 'a' && s0[di] <= 'z') || (s0[di] >= 'A' && s0[di] <= 'Z') ||
           cl_isdigit((u8)s0[di]) || s0[di] == '-'))
        di++;
    if ((di == 0 || key_tag != 0) && di + 1 < l0 && s0[di] == '.' &&
        is_plain_cls_ident(s0 + di + 1, l0 - (di + 1))) {
        *out_cls_off = di + 1;
        return 1;
    }
    return 0;
}

/* Extract rightmost + strict-ancestor Bloom/tag/pseudo/doc-presence keys for O(1) CSS cascade rejection */
static void extract_selector_keys(const char *sel, int len, struct css_rule *rl)
{
    rl->key_tag = 0;
    rl->req_anc_tag[0] = rl->req_anc_tag[1] = 0;
    rl->req_pseudo = 0;
    rl->req_flags = 0;
    rl->cls_bloom = 0;
    rl->cls_any_bloom = 0;
    rl->req_attr_bloom = 0;
    rl->anc_cls_bloom = 0;
    rl->anc_cls_any = 0;
    rl->req_id_hash16 = 0;
    rl->first_cls_hash16 = 0;
    rl->req_anc_bit[0] = rl->req_anc_bit[1] = rl->req_anc_bit[2] = rl->req_anc_bit[3] = 0xFFFFu;
    rl->req_cls_h[0] = rl->req_cls_h[1] = rl->req_cls_h[2] = rl->req_cls_h[3] = 0xFFFFu;
    rl->req_id_h[0] = rl->req_id_h[1] = rl->req_id_h[2] = 0xFFFFu;
    rl->req_attr_h[0] = rl->req_attr_h[1] = 0xFFFFu;

    int p_start[16], p_len[16];
    char p_comb[16];
    int np = 0, i = 0;
    while (i < len && cl_isspace((u8)sel[i])) i++;
    if (i >= len || sel[i] == '>' || sel[i] == '+' || sel[i] == '~')
        return;

    char pending_comb = ' ';
    while (i < len && np < 16) {
        int st = i, brk = 0, par = 0;
        while (i < len) {
            char c = sel[i];
            if (c == '\\' && i + 1 < len) { i += 2; continue; }
            if (c == '[') brk++;
            else if (c == ']' && brk > 0) brk--;
            else if (c == '(') par++;
            else if (c == ')' && par > 0) par--;
            else if (!brk && !par && (cl_isspace((u8)c) || c == '>' || c == '+' || c == '~'))
                break;
            i++;
        }
        if (i == st) return;
        p_start[np] = st;
        p_len[np] = i - st;
        p_comb[np] = pending_comb;
        np++;

        pending_comb = ' ';
        while (i < len && (cl_isspace((u8)sel[i]) || sel[i] == '>' || sel[i] == '+' || sel[i] == '~')) {
            if (sel[i] == '>' || sel[i] == '+' || sel[i] == '~')
                pending_comb = sel[i];
            i++;
        }
    }
    if (np == 0 || i < len)
        return;

    u8 has_attr = 0, ps = 0, pure_tag = 0;
    extract_compound_info(sel + p_start[np - 1], p_len[np - 1],
                          &rl->key_tag, &rl->req_id_hash16, &rl->first_cls_hash16,
                          &rl->cls_bloom, &rl->cls_any_bloom, &rl->req_attr_bloom,
                          &has_attr, &ps, &pure_tag,
                          rl->req_cls_h, rl->req_id_h, rl->req_attr_h, 0, 0);
    rl->req_pseudo |= ps;
    if (has_attr) rl->req_flags |= RF_HAS_ATTR;
    int subj_cls_off = -1;
    int subj_is_tag_cls = check_opt_tag_dot_cls(sel + p_start[np - 1], p_len[np - 1], rl->key_tag, &subj_cls_off);
    int subj_pure_known_tag = (pure_tag && rl->key_tag >= 1 && rl->key_tag < 127);

    if (np == 1) {
        rl->req_flags |= RF_SIMPLE;
        if (pure_tag) {
            rl->req_flags |= RF_EXACT_TAG;
        } else if (subj_is_tag_cls && p_start[0] + subj_cls_off < 255) {
            rl->req_flags |= RF_EXACT_CLASS;
            rl->pad_rule = (u8)(p_start[0] + subj_cls_off);
        }
    } else if (np == 2 && (p_comb[1] == ' ' || p_comb[1] == '>') &&
               (subj_pure_known_tag || (subj_is_tag_cls && p_start[1] + subj_cls_off < 255))) {
        const char *a0 = sel + p_start[0];
        int al0 = p_len[0];
        u8 dp_flag = (p_comb[1] == '>') ? RF_DIRECT_PARENT : 0;
        if (p_start[0] == 0 && al0 > 1 && a0[0] == '.' && is_plain_cls_ident(a0 + 1, al0 - 1)) {
            rl->req_flags |= (u8)(RF_ANC_CLS_EXACT | dp_flag);
            if (subj_is_tag_cls) {
                rl->req_flags |= RF_EXACT_CLASS;
                rl->pad_rule = (u8)(p_start[1] + subj_cls_off);
            }
        } else {
            u8 a_tg = dom_tag_from_name(a0, al0);
            if (a_tg >= 1 && a_tg < 127) {
                int all_tag = 1;
                for (int k = 0; k < al0; k++) {
                    char ch = a0[k];
                    if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || cl_isdigit((u8)ch) || ch == '-')) {
                        all_tag = 0; break;
                    }
                }
                if (all_tag) {
                    rl->req_flags |= (u8)(RF_ANC_TAG_EXACT | dp_flag);
                    if (subj_is_tag_cls) {
                        rl->req_flags |= RF_EXACT_CLASS;
                        rl->pad_rule = (u8)(p_start[1] + subj_cls_off);
                    }
                }
            }
        }
    }

    int anc_tok_cnt = 0;
    for (int m = np - 2; m >= 0; m--) {
        /* In a DOM tree, siblings share the exact same parent & strict ancestors.
           Therefore compound P_m is a strict ancestor of P_{np-1} iff combinator c_{m+1} is ' ' or '>'. */
        int is_strict_anc = (p_comb[m + 1] == ' ' || p_comb[m + 1] == '>');
        u8 atag = 0, aattr = 0, aps = 0, apure = 0;
        u16 aid_h16 = 0, acls_h16 = 0;
        u32 acls = 0, aany = 0, aattr_bm = 0;
        extract_compound_info(sel + p_start[m], p_len[m],
                              &atag, &aid_h16, &acls_h16, &acls, &aany, &aattr_bm,
                              &aattr, &aps, &apure,
                              rl->req_cls_h, rl->req_id_h, rl->req_attr_h,
                              is_strict_anc ? rl->req_anc_bit : 0,
                              is_strict_anc ? &anc_tok_cnt : 0);
        (void)aid_h16; (void)acls_h16; (void)aattr_bm; (void)apure;
        rl->req_pseudo |= aps;
        if (is_strict_anc) {
            rl->anc_cls_bloom |= acls;
            if (aany && rl->anc_cls_any == 0)
                rl->anc_cls_any = aany;
            if (atag && atag < 127u) {
                if (!rl->req_anc_tag[0]) rl->req_anc_tag[0] = atag;
                else if (!rl->req_anc_tag[1] && rl->req_anc_tag[0] != atag) rl->req_anc_tag[1] = atag;
            }
        }
    }
}

static int skip_css_ws_comments(const char *s, int len, int i)
{
    while (i < len) {
        if (cl_isspace((u8)s[i])) { i++; continue; }
        if (i + 1 < len && s[i] == '/' && s[i + 1] == '*') {
            i += 2;
            while (i + 1 < len && !(s[i] == '*' && s[i + 1] == '/')) i++;
            i = (i + 1 < len) ? i + 2 : len;
            continue;
        }
        break;
    }
    return i;
}

static int selector_matches_root_or_body(const char *sel, int len);

static int parse_decl_block(struct layout_state *ls, const char *s, int start, int end,
                            const char *sel_ptr, int sel_len, int media_active, u16 *out_count)
{
    int first = ls->decl_count;
    int is_root_vars = -1;
    u16 count = 0;
    int i = start;
    while (i < end) {
        i = skip_css_ws_comments(s, end, i);
        if (i >= end) break;
        if (s[i] == ';') { i++; continue; }
        int ps = i;
        while (i < end && s[i] != ':' && s[i] != ';') i++;
        if (i >= end || s[i] == ';') { if (i < end) i++; continue; }
        int pe = i;
        while (pe > ps && cl_isspace((u8)s[pe - 1])) pe--;
        i++; /* skip ':' */
        int vs = skip_css_ws_comments(s, end, i);
        int paren = 0, quote = 0;
        while (i < end) {
            char c = s[i];
            if (quote) {
                if (c == quote) quote = 0;
                else if (c == '\\' && i + 1 < end) i++;
            } else {
                if (c == '"' || c == '\'') quote = c;
                else if (c == '(') paren++;
                else if (c == ')' && paren > 0) paren--;
                else if (c == ';' && paren == 0) break;
            }
            i++;
        }
        int ve = i;
        if (i < end && s[i] == ';') i++;
        while (ve > vs && cl_isspace((u8)s[ve - 1])) ve--;

        int plen = pe - ps, vlen = ve - vs;
        if (plen <= 0 || vlen <= 0) continue;

        /* Check !important */
        u8 imp = 0;
        if (vlen >= 10) {
            int k = ve - 1;
            while (k > vs && cl_isspace((u8)s[k])) k--;
            if (k - 9 >= vs && cl_strncasecmp(s + k - 9, "!important", 10) == 0) {
                imp = 1;
                ve = k - 9;
                while (ve > vs && cl_isspace((u8)s[ve - 1])) ve--;
                vlen = ve - vs;
            }
        }

        if (plen > 2 && s[ps] == '-' && s[ps + 1] == '-') {
            if (is_root_vars < 0)
                is_root_vars = media_active ? selector_matches_root_or_body(sel_ptr, sel_len) : 0;
            if (is_root_vars) css_set_var(ls, s + ps, plen, s + vs, vlen);
            continue;
        }

        if (ls->decl_count < MAX_CSS_DECLS) {
            int pid = lookup_prop_id(ls, s + ps, plen);
            if (pid >= 0) {
                u32 voff = css_intern(ls, s + vs, vlen);
                if (voff) {
                    struct css_decl *d = &ls->decls[ls->decl_count++];
                    u8 dflags = imp ? DECL_IMPORTANT : 0;
                    if (vlen >= 5 && cl_contains_ci(s + vs, vlen, "var("))
                        dflags |= DECL_HAS_VAR;
                    d->val_off = voff;
                    d->val_len = (u16)vlen;
                    d->prop_id = (u8)pid;
                    d->flags = dflags;
                    count++;
                }
            }
        }
    }
    *out_count = count;
    return first;
}

static struct css_len parse_css_length(const char *s, int len, int parent_font_px, int vp_w, int vp_h, int *is_auto);

static int parse_media_px(const char *mh, int mlen, int p)
{
    while (p < mlen && (cl_isspace((u8)mh[p]) || mh[p] == ':' || mh[p] == '=' || mh[p] == '>' || mh[p] == '<')) p++;
    if (p + 5 < mlen && (cl_strncasecmp(mh + p, "calc(", 5) == 0 ||
                         cl_strncasecmp(mh + p, "min(", 4) == 0 ||
                         cl_strncasecmp(mh + p, "max(", 4) == 0 ||
                         cl_strncasecmp(mh + p, "clamp(", 6) == 0)) {
        int q = p, par = 0;
        while (q < mlen) {
            if (mh[q] == '(') par++;
            else if (mh[q] == ')') {
                par--;
                if (par <= 0) { q++; break; }
            }
            q++;
        }
        struct css_len cl = parse_css_length(mh + p, q - p, 16, 1268, 650, 0);
        return (cl.kind == LEN_PX) ? cl.val : -1;
    }
    int u = 0;
    int v100 = cl_parse_fixed100(mh + p, mlen - p, &u);
    if (u <= 0) return -1;
    int px = v100 / 100;
    if (p + u + 1 < mlen && (cl_tolower((u8)mh[p + u]) == 'e' || cl_tolower((u8)mh[p + u]) == 'r'))
        px = (v100 * 16 + 50) / 100;
    return px;
}

/* Evaluate one `@media` clause (`mh[0..mlen)`), returning 1 if compatible with desktop screen and updating min_w/max_w */
static int eval_media_clause(const char *mh, int mlen, s16 *io_min_w, s16 *io_max_w)
{
    if (cl_contains_ci(mh, mlen, "print") && !cl_contains_ci(mh, mlen, "screen") && !cl_contains_ci(mh, mlen, "all"))
        return 0;
    if (cl_contains_ci(mh, mlen, "prefers-color-scheme") && cl_contains_ci(mh, mlen, "dark") &&
        !cl_contains_ci(mh, mlen, "light"))
        return 0;
    if (cl_contains_ci(mh, mlen, "pointer:coarse") || cl_contains_ci(mh, mlen, "pointer: coarse") ||
        cl_contains_ci(mh, mlen, "hover:none") || cl_contains_ci(mh, mlen, "hover: none") ||
        cl_contains_ci(mh, mlen, "prefers-contrast:more") || cl_contains_ci(mh, mlen, "prefers-contrast: more"))
        return 0;

    s16 sub_min = *io_min_w, sub_max = *io_max_w;
    for (int k = 0; k + 5 < mlen; k++) {
        if (k + 9 <= mlen && cl_strncasecmp(mh + k, "min-width", 9) == 0) {
            int v = parse_media_px(mh, mlen, k + 9);
            if (v > sub_min) sub_min = (s16)v;
            k += 8;
        } else if (k + 9 <= mlen && cl_strncasecmp(mh + k, "max-width", 9) == 0) {
            int v = parse_media_px(mh, mlen, k + 9);
            if (v > 0 && (sub_max == 0 || v < sub_max)) sub_max = (s16)v;
            k += 8;
        } else if (cl_strncasecmp(mh + k, "width", 5) == 0 &&
                   (k == 0 || !((mh[k - 1] >= 'a' && mh[k - 1] <= 'z') || mh[k - 1] == '-'))) {
            int p = k + 5;
            while (p < mlen && cl_isspace((u8)mh[p])) p++;
            if (p < mlen && mh[p] == '>') {
                int v = parse_media_px(mh, mlen, p);
                if (v > sub_min) sub_min = (s16)v;
            } else if (p < mlen && mh[p] == '<') {
                int v = parse_media_px(mh, mlen, p);
                if (v > 0 && (sub_max == 0 || v < sub_max)) sub_max = (s16)v;
            }
        }
    }
    *io_min_w = sub_min;
    *io_max_w = sub_max;
    return 1;
}

static int selector_matches_root_or_body(const char *sel, int len)
{
    if (len <= 0 || len >= 380) return 0;
    const struct dom_doc *doc = dom_arena();
    if (doc && doc->magic == 0x444F4D31u && doc->node_count > 1) {
        char sbuf[384];
        cl_memcpy(sbuf, sel, (u32)len);
        sbuf[len] = 0;
        if (doc->html_node > 0 && dom_matches_selector(doc, doc->html_node, sbuf)) return 1;
        if (doc->body_node > 0 && dom_matches_selector(doc, doc->body_node, sbuf)) return 1;
        return 0;
    }
    return cl_contains_ci(sel, len, ":root") ||
           cl_memcasecmp_eq(sel, len, "html") ||
           cl_memcasecmp_eq(sel, len, "body") ||
           cl_memcasecmp_eq(sel, len, "*");
}

static void parse_css_rules_range(struct layout_state *ls, const char *s, int start, int end, s16 min_w, s16 max_w)
{
    int i = start, poll_step = 0;
    while (i < end) {
        if (g_paint_poll && ((++poll_step) & 31) == 0) g_paint_poll();
        i = skip_css_ws_comments(s, end, i);
        if (i >= end) break;

        if (s[i] == '@') {
            int at_s = i;
            int brace = -1, semi = -1, quote = 0;
            while (i < end) {
                char c = s[i];
                if (quote) {
                    if (c == quote) quote = 0;
                } else {
                    if (c == '"' || c == '\'') quote = c;
                    else if (c == '{') { brace = i; break; }
                    else if (c == ';') { semi = i; break; }
                }
                i++;
            }
            if (semi >= 0 && brace < 0) { i = semi + 1; continue; }
            if (brace < 0) break;

            /* Find matching '}' of @-block */
            int b_start = brace + 1;
            int depth = 1;
            i = b_start;
            quote = 0;
            while (i < end && depth > 0) {
                char c = s[i];
                if (quote) {
                    if (c == quote) quote = 0;
                    else if (c == '\\' && i + 1 < end) i++;
                } else {
                    if (c == '"' || c == '\'') quote = c;
                    else if (c == '{') depth++;
                    else if (c == '}') { depth--; if (depth == 0) break; }
                }
                i++;
            }
            int b_end = i;
            if (i < end && s[i] == '}') i++;

            int head_len = brace - at_s;
            if (head_len >= 6 && cl_strncasecmp(s + at_s, "@media", 6) == 0) {
                const char *mh = s + at_s + 6;
                int mlen = head_len - 6;
                /* Evaluate comma-separated media query list (OR of clauses) */
                int mp = 0, any_ok = 0;
                s16 best_min = 32000, best_max = 0;
                while (mp < mlen) {
                    int par = 0, mq = mp;
                    while (mq < mlen && (par > 0 || mh[mq] != ',')) {
                        if (mh[mq] == '(') par++;
                        else if (mh[mq] == ')' && par > 0) par--;
                        mq++;
                    }
                    s16 cmin = min_w, cmax = max_w;
                    if (eval_media_clause(mh + mp, mq - mp, &cmin, &cmax)) {
                        int eff_vw = ls->vp_w > 0 ? ls->vp_w : 1268;
                        if ((cmin <= 0 || eff_vw >= cmin) && (cmax <= 0 || eff_vw <= cmax)) {
                            any_ok = 1;
                            best_min = cmin;
                            best_max = cmax;
                            break;
                        }
                        if (!any_ok) { best_min = cmin; best_max = cmax; any_ok = 2; }
                    }
                    mp = mq + 1;
                }
                if (any_ok == 1 || (any_ok == 2 && (best_max == 0 || best_max >= 760) && (best_min == 32000 || best_min <= 1280)))
                    parse_css_rules_range(ls, s, b_start, b_end, best_min == 32000 ? min_w : best_min, best_max);
            } else if ((head_len >= 9 && cl_strncasecmp(s + at_s, "@supports", 9) == 0) ||
                       (head_len >= 6 && cl_strncasecmp(s + at_s, "@layer", 6) == 0) ||
                       (head_len >= 10 && cl_strncasecmp(s + at_s, "@container", 10) == 0)) {
                parse_css_rules_range(ls, s, b_start, b_end, min_w, max_w);
            }
            /* @keyframes, @font-face, @page, @property are cleanly skipped! */
            continue;
        }

        /* Normal selector list { declarations } */
        int sel_s = i;
        while (i < end && s[i] != '{' && s[i] != '}') i++;
        if (i >= end) break;
        if (s[i] == '}') { i++; continue; }
        int sel_e = i;
        int decl_s = i + 1;
        int depth = 1, quote = 0;
        i = decl_s;
        while (i < end && depth > 0) {
            char c = s[i];
            if (quote) {
                if (c == quote) quote = 0;
                else if (c == '\\' && i + 1 < end) i++;
            } else {
                if (c == '"' || c == '\'') quote = c;
                else if (c == '{') depth++;
                else if (c == '}') { depth--; if (depth == 0) break; }
            }
            i++;
        }
        int decl_e = i;
        if (i < end && s[i] == '}') i++;

        while (sel_s < sel_e && cl_isspace((u8)s[sel_s])) sel_s++;
        while (sel_e > sel_s && cl_isspace((u8)s[sel_e - 1])) sel_e--;
        if (sel_e <= sel_s) continue;

        int eff_vw = ls->vp_w > 0 ? ls->vp_w : 1268;
        int media_active = (min_w <= 0 || eff_vw >= min_w) && (max_w <= 0 || eff_vw <= max_w);
        if (ls->rule_count >= MAX_CSS_RULES || ls->decl_count >= MAX_CSS_DECLS || ls->css_str_used >= CSS_STR_CAP - 128) {
            if (!media_active || ls->var_count >= MAX_CSS_VARS) continue;
            int has_var = 0;
            for (int k = decl_s; k + 1 < decl_e; k++) {
                if (s[k] == '-' && s[k + 1] == '-') { has_var = 1; break; }
            }
            if (!has_var) continue;
        }

        u16 dcount = 0;
        int dstart = parse_decl_block(ls, s, decl_s, decl_e, s + sel_s, sel_e - sel_s, media_active, &dcount);
        if (dcount == 0) continue;

        /* Split comma-separated selector group into individual rules for exact specificity */
        int p = sel_s;
        while (p < sel_e && ls->rule_count < MAX_CSS_RULES) {
            int paren = 0, q = p;
            while (q < sel_e) {
                if (s[q] == '\\' && q + 1 < sel_e) { q += 2; continue; }
                if (s[q] == '(' || s[q] == '[') paren++;
                else if ((s[q] == ')' || s[q] == ']') && paren > 0) paren--;
                else if (s[q] == ',' && paren == 0) break;
                q++;
            }
            int a = p, b = q;
            while (a < b && cl_isspace((u8)s[a])) a++;
            while (b > a && cl_isspace((u8)s[b - 1])) b--;
            if (b > a) {
                u16 spec = calc_specificity(s + a, b - a);
                if (spec != 0xFFFFu) {
                    u32 soff = css_intern(ls, s + a, b - a);
                    if (soff) {
                        struct css_rule *r = &ls->rules[ls->rule_count++];
                        r->sel_off = soff;
                        r->sel_len = (u16)(b - a);
                        r->specificity = spec;
                        r->decl_start = (u16)dstart;
                        r->decl_count = dcount;
                        r->media_min_w = min_w;
                        r->media_max_w = max_w;
                        extract_selector_keys(s + a, b - a, r);
                    }
                }
            }
            p = q + 1;
        }
    }
}

int css_tables_saturated(const struct layout_state *ls);
int css_tables_saturated(const struct layout_state *ls)
{
    if (!ls) return 1;
    return ls->rule_count >= MAX_CSS_RULES || ls->decl_count >= MAX_CSS_DECLS || ls->css_str_used >= CSS_STR_CAP - 512;
}

void css_add_stylesheet(struct layout_state *ls, const char *css_text, u32 len)
{
    if (!ls || !css_text || len == 0) return;
    if (len > 960 * 1024) len = 960 * 1024;
    parse_css_rules_range(ls, css_text, 0, (int)len, 0, 0);
}

void css_collect_document_styles(struct layout_state *ls, const struct dom_doc *doc, int reader_mode)
{
    if (reader_mode) return;
    for (u32 i = 1; i < doc->node_count; i++) {
        const struct dom_node *n = &doc->nodes[i];
        if (n->type == DOM_ELEMENT && n->tag == TAG_STYLE) {
            for (int c = n->first_child; c >= 0; c = doc->nodes[c].next_sib) {
                if (doc->nodes[c].type == DOM_TEXT) {
                    const char *t = dom_str(doc, doc->nodes[c].name_or_text);
                    css_add_stylesheet(ls, t, (u32)cl_strlen(t));
                }
            }
        }
    }
}

/* ---- CSS Property Value Application (with calc / min / max / clamp) ---- */

struct calc_parser_ctx {
    const char *s;
    int len, pos;
    int font_px, vp_w, vp_h;
    int ok;
};

static s32 eval_calc_expr(struct calc_parser_ctx *c, int *out_is_len);

static s32 unit_to_px100(s32 v100, const char *u, int ulen, int font_px, int vp_w, int vp_h, int *out_is_len)
{
    *out_is_len = 1;
    if (ulen == 0) { *out_is_len = 0; return v100; }
    if (cl_memcasecmp_eq(u, ulen, "px")) return v100;
    if (cl_memcasecmp_eq(u, ulen, "rem")) return v100 * 16;
    if (cl_memcasecmp_eq(u, ulen, "em")) return v100 * font_px;
    if (cl_memcasecmp_eq(u, ulen, "lh")) return v100 * font_line_height(font_px);
    if (cl_memcasecmp_eq(u, ulen, "ch")) return (v100 * font_px * 55) / 100;
    if (cl_memcasecmp_eq(u, ulen, "ex")) return (v100 * font_px) / 2;
    if (cl_memcasecmp_eq(u, ulen, "pt")) return (v100 * 4) / 3;
    if (cl_memcasecmp_eq(u, ulen, "%")) return ((v100 / 10) * (vp_w > 0 ? vp_w : 1268)) / 10;
    if (cl_memcasecmp_eq(u, ulen, "vw") || cl_memcasecmp_eq(u, ulen, "dvw") || cl_memcasecmp_eq(u, ulen, "svw") || cl_memcasecmp_eq(u, ulen, "vi"))
        return ((v100 / 10) * (vp_w > 0 ? vp_w : 1268)) / 10;
    if (cl_memcasecmp_eq(u, ulen, "vh") || cl_memcasecmp_eq(u, ulen, "dvh") || cl_memcasecmp_eq(u, ulen, "svh") || cl_memcasecmp_eq(u, ulen, "vb"))
        return ((v100 / 10) * (vp_h > 0 ? vp_h : 650)) / 10;
    return v100;
}

static s32 eval_calc_factor(struct calc_parser_ctx *c, int *out_is_len)
{
    while (c->pos < c->len && cl_isspace((u8)c->s[c->pos])) c->pos++;
    if (c->pos >= c->len) { c->ok = 0; *out_is_len = 0; return 0; }

    /* env(safe-area-inset-top[, fallback]): this screen has no notch or on-screen keyboard -- the fallback,
       else 0px (wykop.pl's header: calc(48px + env(safe-area-inset-top)) -- unknown, the whole calc was
       dropped and the header grew over the page) */
    if (c->pos + 4 <= c->len && cl_strncasecmp(c->s + c->pos, "env(", 4) == 0) {
        c->pos += 4;
        while (c->pos < c->len && c->s[c->pos] != ',' && c->s[c->pos] != ')') c->pos++;
        s32 v = 0;
        int is_l = 1;
        if (c->pos < c->len && c->s[c->pos] == ',') {
            c->pos++;
            v = eval_calc_expr(c, &is_l);
        }
        while (c->pos < c->len && c->s[c->pos] != ')') c->pos++;
        if (c->pos < c->len) c->pos++;
        *out_is_len = 1;
        return v;
    }

    /* Nested function: calc(...), min(...), max(...), clamp(...) */
    if (c->pos + 5 <= c->len && (cl_strncasecmp(c->s + c->pos, "calc(", 5) == 0 ||
                                 cl_strncasecmp(c->s + c->pos, "min(", 4) == 0 ||
                                 cl_strncasecmp(c->s + c->pos, "max(", 4) == 0 ||
                                 cl_strncasecmp(c->s + c->pos, "clamp(", 6) == 0)) {
        int fn_kind = 0; /* 0=calc, 1=min, 2=max, 3=clamp */
        if (cl_strncasecmp(c->s + c->pos, "min(", 4) == 0) { fn_kind = 1; c->pos += 4; }
        else if (cl_strncasecmp(c->s + c->pos, "max(", 4) == 0) { fn_kind = 2; c->pos += 4; }
        else if (cl_strncasecmp(c->s + c->pos, "clamp(", 6) == 0) { fn_kind = 3; c->pos += 6; }
        else { c->pos += 5; }

        s32 vals[4] = {0, 0, 0, 0};
        int is_l[4] = {0, 0, 0, 0};
        int nargs = 0;
        while (c->pos < c->len && nargs < 4) {
            vals[nargs] = eval_calc_expr(c, &is_l[nargs]);
            nargs++;
            while (c->pos < c->len && cl_isspace((u8)c->s[c->pos])) c->pos++;
            if (c->pos < c->len && c->s[c->pos] == ',') { c->pos++; continue; }
            break;
        }
        while (c->pos < c->len && c->s[c->pos] != ')') c->pos++;
        if (c->pos < c->len && c->s[c->pos] == ')') c->pos++;
        if (nargs == 0) { c->ok = 0; *out_is_len = 0; return 0; }
        *out_is_len = is_l[0] || (nargs > 1 && is_l[1]);
        if (fn_kind == 0) return vals[0];
        if (fn_kind == 1) {
            s32 b = vals[0];
            for (int k = 1; k < nargs; k++) if (vals[k] < b) b = vals[k];
            return b;
        }
        if (fn_kind == 2) {
            s32 b = vals[0];
            for (int k = 1; k < nargs; k++) if (vals[k] > b) b = vals[k];
            return b;
        }
        /* clamp(lo, pref, hi) */
        if (nargs >= 3) {
            s32 v = vals[1];
            if (v < vals[0]) v = vals[0];
            if (v > vals[2]) v = vals[2];
            *out_is_len = 1;
            return v;
        }
        return vals[0];
    }

    if (c->s[c->pos] == '(') {
        c->pos++;
        s32 v = eval_calc_expr(c, out_is_len);
        while (c->pos < c->len && cl_isspace((u8)c->s[c->pos])) c->pos++;
        if (c->pos < c->len && c->s[c->pos] == ')') c->pos++;
        return v;
    }

    int used = 0;
    s32 v100 = cl_parse_fixed100(c->s + c->pos, c->len - c->pos, &used);
    if (!used) { c->ok = 0; *out_is_len = 0; return 0; }
    c->pos += used;
    int us = c->pos;
    if (c->pos < c->len && c->s[c->pos] == '%') {
        c->pos++;
    } else {
        while (c->pos < c->len && ((c->s[c->pos] >= 'a' && c->s[c->pos] <= 'z') || (c->s[c->pos] >= 'A' && c->s[c->pos] <= 'Z')))
            c->pos++;
    }
    return unit_to_px100(v100, c->s + us, c->pos - us, c->font_px, c->vp_w, c->vp_h, out_is_len);
}

static s32 eval_calc_term(struct calc_parser_ctx *c, int *out_is_len)
{
    int l1 = 0;
    s32 left = eval_calc_factor(c, &l1);
    while (c->ok && c->pos < c->len) {
        while (c->pos < c->len && cl_isspace((u8)c->s[c->pos])) c->pos++;
        if (c->pos >= c->len || (c->s[c->pos] != '*' && c->s[c->pos] != '/')) break;
        char op = c->s[c->pos++];
        int l2 = 0;
        s32 right = eval_calc_factor(c, &l2);
        if (!c->ok) break;
        if (op == '*') {
            left = (left * right) / 100;
            l1 = l1 || l2;
        } else {
            if (right != 0) left = (left * 100) / right;
            if (l1 && l2) l1 = 0;
        }
    }
    *out_is_len = l1;
    return left;
}

static s32 eval_calc_expr(struct calc_parser_ctx *c, int *out_is_len)
{
    int l1 = 0;
    s32 left = eval_calc_term(c, &l1);
    while (c->ok && c->pos < c->len) {
        int ws_start = c->pos;
        while (c->pos < c->len && cl_isspace((u8)c->s[c->pos])) c->pos++;
        if (c->pos >= c->len) break;
        char op = c->s[c->pos];
        if (op != '+' && op != '-') break;
        /* Require whitespace before binary '-' so negative tokens aren't split, or allow if '+' */
        if (op == '-' && c->pos == ws_start && c->pos + 1 < c->len &&
            (cl_isdigit((u8)c->s[c->pos + 1]) || c->s[c->pos + 1] == '.')) {
            /* Unary negative in sum like `100px -20px` is still subtraction */
        }
        c->pos++;
        int l2 = 0;
        s32 right = eval_calc_term(c, &l2);
        if (!c->ok) break;
        left = (op == '+') ? (left + right) : (left - right);
        l1 = l1 || l2;
    }
    *out_is_len = l1;
    return left;
}

static struct css_len parse_css_length(const char *s, int len, int parent_font_px, int vp_w, int vp_h, int *is_auto)
{
    struct css_len out = {LEN_AUTO, 0};
    if (is_auto) *is_auto = 0;
    while (len > 0 && cl_isspace((u8)*s)) { s++; len--; }
    while (len > 0 && cl_isspace((u8)s[len - 1])) len--;
    if (len <= 0) return out;

    if (cl_memcasecmp_eq(s, len, "auto")) {
        if (is_auto) *is_auto = 1;
        return out;
    }
    if (cl_memcasecmp_eq(s, len, "none") || cl_memcasecmp_eq(s, len, "normal") || cl_memcasecmp_eq(s, len, "unset")) {
        out.kind = LEN_NONE;
        return out;
    }
    if (cl_memcasecmp_eq(s, len, "0")) {
        out.kind = LEN_PX;
        out.val = 0;
        return out;
    }
    /* max-content / fit-content / min-content -> auto */
    if (cl_contains_ci(s, len, "-content")) return out;

    if (len > 5 && (cl_strncasecmp(s, "calc(", 5) == 0 ||
                    cl_strncasecmp(s, "env(", 4) == 0 ||
                    cl_strncasecmp(s, "min(", 4) == 0 ||
                    cl_strncasecmp(s, "max(", 4) == 0 ||
                    cl_strncasecmp(s, "clamp(", 6) == 0)) {
        struct calc_parser_ctx ctx;
        ctx.s = s; ctx.len = len; ctx.pos = 0;
        ctx.font_px = parent_font_px > 0 ? parent_font_px : 16;
        ctx.vp_w = vp_w > 0 ? vp_w : 1268;
        ctx.vp_h = vp_h > 0 ? vp_h : 650;
        ctx.ok = 1;
        int is_l = 0;
        s32 px100 = eval_calc_factor(&ctx, &is_l);
        if (ctx.ok) {
            int px = (px100 + (px100 >= 0 ? 50 : -50)) / 100;
            if (px > 16000) px = 16000;
            if (px < -16000) px = -16000;
            out.kind = LEN_PX;
            out.val = (s16)px;
            return out;
        }
        return out;
    }

    int used = 0;
    int v100 = cl_parse_fixed100(s, len, &used);
    if (!used) return out;
    const char *u = s + used;
    int ulen = len - used;
    while (ulen > 0 && cl_isspace((u8)u[ulen - 1])) ulen--;

    int px = 0;
    if (ulen == 0 || cl_memcasecmp_eq(u, ulen, "px")) {
        px = (v100 + (v100 >= 0 ? 50 : -50)) / 100;
    } else if (cl_memcasecmp_eq(u, ulen, "%")) {
        out.kind = LEN_PCT;
        if (v100 > 100000) v100 = 100000;
        if (v100 < -100000) v100 = -100000;
        out.val = (s16)(v100 / 10); /* tenths of a percent */
        return out;
    } else {
        int dummy_l = 0;
        s32 px100 = unit_to_px100(v100, u, ulen, parent_font_px, vp_w, vp_h, &dummy_l);
        px = (px100 + (px100 >= 0 ? 50 : -50)) / 100;
    }
    if (px > 16000) px = 16000;
    if (px < -16000) px = -16000;
    out.kind = LEN_PX;
    out.val = (s16)px;
    return out;
}

static s16 parse_px_only(const char *s, int len, int font_px, int vp_w, int vp_h, int *is_auto)
{
    struct css_len l = parse_css_length(s, len, font_px, vp_w, vp_h, is_auto);
    if (l.kind == LEN_PX) return l.val;
    if (l.kind == LEN_PCT) return (s16)(((vp_w > 0 ? vp_w : 1268) * l.val) / 1000);
    return 0;
}

/* Split CSS shorthand (up to 4 space-separated tokens, respecting parentheses) */
static int split_shorthand(const char *s, int len, const char *toks[4], int tlens[4])
{
    int n = 0, i = 0;
    while (i < len && n < 4) {
        while (i < len && cl_isspace((u8)s[i])) i++;
        if (i >= len) break;
        int ts = i, paren = 0;
        while (i < len && (paren > 0 || !cl_isspace((u8)s[i]))) {
            if (s[i] == '(') paren++;
            else if (s[i] == ')' && paren > 0) paren--;
            i++;
        }
        toks[n] = s + ts;
        tlens[n] = i - ts;
        n++;
    }
    return n;
}

static void parse_box_quad(const char *s, int len, int font_px, int vp_w, int vp_h,
                           s16 *t, s16 *r, s16 *b, s16 *l, u8 *auto_flags)
{
    const char *toks[4];
    int tlens[4];
    int n = split_shorthand(s, len, toks, tlens);
    if (n <= 0) return;
    int a[4] = {0, 0, 0, 0};
    s16 v[4] = {0, 0, 0, 0};
    for (int i = 0; i < n; i++) v[i] = parse_px_only(toks[i], tlens[i], font_px, vp_w, vp_h, &a[i]);
    int ir = (n == 1) ? 0 : 1;
    int ib = (n == 1) ? 0 : (n == 2 ? 0 : 2);
    int il = (n == 1) ? 0 : (n <= 3 ? 1 : 3);
    *t = v[0]; *r = v[ir]; *b = v[ib]; *l = v[il];
    if (auto_flags) {
        *auto_flags = (u8)((a[il] ? 1u : 0u) | (a[ir] ? 2u : 0u));
    }
}

static void parse_border_shorthand(const char *s, int len, int font_px, u16 cur_col, u16 bg_hint, u8 *bw, u16 *bcol)
{
    if (cl_memcasecmp_eq(s, len, "none") || cl_memcasecmp_eq(s, len, "0")) {
        *bw = 0;
        return;
    }
    const char *toks[4];
    int tlens[4];
    int n = split_shorthand(s, len, toks, tlens);
    u8 w = 1;
    int has_none = 0;
    for (int i = 0; i < n; i++) {
        if (cl_memcasecmp_eq(toks[i], tlens[i], "none") || cl_memcasecmp_eq(toks[i], tlens[i], "hidden")) {
            has_none = 1;
        } else if (cl_memcasecmp_eq(toks[i], tlens[i], "thin")) {
            w = 1;
        } else if (cl_memcasecmp_eq(toks[i], tlens[i], "medium")) {
            w = 2;
        } else if (cl_memcasecmp_eq(toks[i], tlens[i], "thick")) {
            w = 3;
        } else if (cl_isdigit((u8)toks[i][0]) || toks[i][0] == '.' || cl_strncasecmp(toks[i], "calc(", 5) == 0) {
            int px = parse_px_only(toks[i], tlens[i], font_px, 1280, 720, 0);
            w = (u8)(px < 0 ? 0 : (px > 12 ? 12 : px));
        } else if (!cl_memcasecmp_eq(toks[i], tlens[i], "solid") &&
                   !cl_memcasecmp_eq(toks[i], tlens[i], "dashed") &&
                   !cl_memcasecmp_eq(toks[i], tlens[i], "dotted") &&
                   !cl_memcasecmp_eq(toks[i], tlens[i], "double") &&
                   !cl_memcasecmp_eq(toks[i], tlens[i], "inset") &&
                   !cl_memcasecmp_eq(toks[i], tlens[i], "outset")) {
            int ex_none = 0;
            u16 c = css_parse_color_ex(toks[i], tlens[i], cur_col, bg_hint, &ex_none);
            if (c != CSS_COLOR_NONE) *bcol = c;
            else if (ex_none) *bcol = CSS_COLOR_NONE;
        }
    }
    *bw = has_none ? 0 : w;
    if (*bw > 0 && *bcol == CSS_COLOR_NONE)
        *bcol = (rgb555_luma(bg_hint) < 96) ? CSS_RGB(55, 65, 81) : CSS_RGB(209, 213, 219);
}

static int parse_grid_col_count(const char *s, int len, int vp_w)
{
    while (len > 0 && cl_isspace((u8)*s)) { s++; len--; }
    while (len > 0 && cl_isspace((u8)s[len - 1])) len--;
    if (len <= 0 || cl_memcasecmp_eq(s, len, "none") || cl_memcasecmp_eq(s, len, "subgrid"))
        return 1;
    if (len > 8 && cl_strncasecmp(s, "repeat(", 7) == 0) {
        int p = 7;
        while (p < len && cl_isspace((u8)s[p])) p++;
        if (p + 8 <= len && (cl_strncasecmp(s + p, "auto-fit", 8) == 0 || cl_strncasecmp(s + p, "auto-fill", 9) == 0)) {
            /* Extract min card width if minmax(220px, 1fr) is present */
            int card_w = 240;
            for (int k = p; k + 7 < len; k++) {
                if (cl_strncasecmp(s + k, "minmax(", 7) == 0) {
                    int c = k + 7;
                    while (c < len && s[c] != ',' && s[c] != ')') c++;
                    int mw = parse_px_only(s + k + 7, c - (k + 7), 16, vp_w, 650, 0);
                    if (mw >= 60) card_w = mw;
                    break;
                }
            }
            int cols = (vp_w > 0 ? vp_w : 1200) / (card_w + 16);
            return cols < 1 ? 1 : (cols > 4 ? 4 : cols);
        }
        int u = 0;
        int n = cl_parse_fixed100(s + p, len - p, &u) / 100;
        if (u > 0 && n >= 1) return n > 8 ? 1 : n;
    }
    /* Count space-separated top-level track definitions (treat >8-col page grids like 12-col, or
       2-track sidebar+main page skeleton grids like `15.5rem minmax(0,1fr)` / `minmax(0,59.25rem) min-content`, as 1-col flow) */
    int tracks = 0, has_fr = 0, has_intrinsic_or_fixed = 0, i = 0;
    while (i < len) {
        while (i < len && cl_isspace((u8)s[i])) i++;
        if (i >= len) break;
        int ts = i, par = 0;
        while (i < len && (par > 0 || !cl_isspace((u8)s[i]))) {
            if (s[i] == '(') par++;
            else if (s[i] == ')' && par > 0) par--;
            i++;
        }
        int tl = i - ts;
        if (cl_contains_ci(s + ts, tl, "fr") || (tl >= 8 && cl_strncasecmp(s + ts, "minmax(0", 8) == 0))
            has_fr++;
        else if (cl_contains_ci(s + ts, tl, "-content") || cl_memcasecmp_eq(s + ts, tl, "auto") ||
                 cl_contains_ci(s + ts, tl, "rem") || cl_contains_ci(s + ts, tl, "em") || cl_contains_ci(s + ts, tl, "px"))
            has_intrinsic_or_fixed++;
        tracks++;
    }
    if (tracks == 2 && has_fr == 1 && has_intrinsic_or_fixed == 1)
        return 1;
    return (tracks < 1 || tracks > 8) ? 1 : tracks;
}

static void parse_line_height_val(struct computed_style *cs, const char *val, int vlen, int vp_w, int vp_h)
{
    if (cl_memcasecmp_eq(val, vlen, "normal") || cl_memcasecmp_eq(val, vlen, "inherit") || cl_memcasecmp_eq(val, vlen, "initial")) {
        cs->line_height_px = 0;
        return;
    }
    int u = 0;
    int v100 = cl_parse_fixed100(val, vlen, &u);
    if (u > 0) {
        int ul = vlen - u;
        const char *up = val + u;
        while (ul > 0 && cl_isspace((u8)up[ul - 1])) ul--;
        int lh = 0;
        if (ul == 0) {
            /* Unitless multiplier (e.g. line-height: 1.6) */
            if (v100 == 0) lh = cs->font_size;
            else lh = (cs->font_size * v100 + 50) / 100;
        } else {
            struct css_len l = parse_css_length(val, vlen, cs->font_size, vp_w, vp_h, 0);
            if (l.kind == LEN_PX) lh = l.val;
            else if (l.kind == LEN_PCT) lh = (cs->font_size * l.val + 500) / 1000;
        }
        if (lh >= 10 && lh <= 80) cs->line_height_px = (u8)lh;
    }
}

static u8 parse_grid_col_span(const char *val, int vlen)
{
    while (vlen > 0 && cl_isspace((u8)*val)) { val++; vlen--; }
    while (vlen > 0 && cl_isspace((u8)val[vlen - 1])) vlen--;
    if (vlen <= 0 || cl_memcasecmp_eq(val, vlen, "auto")) return 0;
    if (cl_memcasecmp_eq(val, vlen, "1 / -1") || cl_memcasecmp_eq(val, vlen, "1/-1") ||
        cl_memcasecmp_eq(val, vlen, "full"))
        return 12;
    for (int i = 0; i + 4 <= vlen; i++) {
        if (cl_strncasecmp(val + i, "span", 4) == 0) {
            int p = i + 4;
            while (p < vlen && cl_isspace((u8)val[p])) p++;
            int u = 0;
            int n = cl_parse_fixed100(val + p, vlen - p, &u) / 100;
            if (u > 0 && n >= 1) return (u8)(n > 12 ? 12 : n);
        }
    }
    int u1 = 0;
    int a = cl_parse_fixed100(val, vlen, &u1) / 100;
    if (u1 > 0) {
        int p = u1;
        while (p < vlen && cl_isspace((u8)val[p])) p++;
        if (p < vlen && val[p] == '/') {
            p++;
            while (p < vlen && cl_isspace((u8)val[p])) p++;
            int u2 = 0;
            int b = cl_parse_fixed100(val + p, vlen - p, &u2) / 100;
            if (u2 > 0) {
                if (b < 0) return 12;
                if (b > a) {
                    int sp = b - a;
                    return (u8)(sp > 12 ? 12 : sp);
                }
            }
        }
    }
    return 0;
}

static void apply_declaration_id(const struct layout_state *ls, struct computed_style *cs,
                                 int parent_font_px, int prop_id, const char *raw_val, int raw_vlen, int check_var)
{
    char exp_buf[256];
    const char *val = raw_val;
    int vlen = raw_vlen;
    if (check_var && vlen >= 5 && cl_contains_ci(raw_val, raw_vlen, "var(")) {
        vlen = css_expand_vars(ls, raw_val, raw_vlen, exp_buf, sizeof(exp_buf));
        val = exp_buf;
    }
    if (vlen <= 0) return;

    u16 bg_hint = ls->page_bg ? ls->page_bg : CSS_RGB(255, 255, 255);

    switch (prop_id) {
    case P_DISPLAY:
        if (cl_memcasecmp_eq(val, vlen, "none")) cs->display = DISP_NONE;
        else if (cl_memcasecmp_eq(val, vlen, "block") || cl_memcasecmp_eq(val, vlen, "flow-root") ||
                 cl_memcasecmp_eq(val, vlen, "contents") || cl_memcasecmp_eq(val, vlen, "table-caption") ||
                 cl_memcasecmp_eq(val, vlen, "-webkit-box")) {
            cs->display = DISP_BLOCK;
            cs->ext_flags &= (u8)~CSX_IS_GRID;
        }
        else if (cl_memcasecmp_eq(val, vlen, "inline")) cs->display = DISP_INLINE;
        else if (cl_memcasecmp_eq(val, vlen, "inline-block") || cl_memcasecmp_eq(val, vlen, "-webkit-inline-box")) cs->display = DISP_INLINE_BLOCK;
        else if (cl_memcasecmp_eq(val, vlen, "flex") || cl_memcasecmp_eq(val, vlen, "inline-flex")) {
            cs->display = DISP_FLEX;
            cs->ext_flags &= (u8)~CSX_IS_GRID;
        }
        else if (cl_memcasecmp_eq(val, vlen, "grid") || cl_memcasecmp_eq(val, vlen, "inline-grid")) {
            cs->display = DISP_FLEX;
            cs->ext_flags |= CSX_IS_GRID;
            if (cs->grid_cols < 2) cs->flex_dir = FLEX_COL;
            else { cs->flex_dir = FLEX_ROW; cs->flex_wrap = 1; }
        }
        else if (cl_memcasecmp_eq(val, vlen, "table")) cs->display = DISP_TABLE;
        else if (cl_memcasecmp_eq(val, vlen, "table-row")) cs->display = DISP_TABLE_ROW;
        else if (cl_memcasecmp_eq(val, vlen, "table-cell")) cs->display = DISP_TABLE_CELL;
        else if (cl_memcasecmp_eq(val, vlen, "list-item")) cs->display = DISP_LIST_ITEM;
        break;
    case P_GRID_TEMPLATE_COLUMNS: {
        int cols = parse_grid_col_count(val, vlen, ls->vp_w);
        cs->grid_cols = (u8)(cols >= 2 ? cols : 0);
        if (cs->ext_flags & CSX_IS_GRID) {
            if (cs->grid_cols >= 2) { cs->flex_dir = FLEX_ROW; cs->flex_wrap = 1; }
            else cs->flex_dir = FLEX_COL;
        }
        break;
    }
    case P_GRID_TEMPLATE: {
        int slash = -1;
        for (int i = 0; i < vlen; i++) if (val[i] == '/') { slash = i; break; }
        if (slash >= 0 && slash + 1 < vlen) {
            int cols = parse_grid_col_count(val + slash + 1, vlen - (slash + 1), ls->vp_w);
            cs->grid_cols = (u8)(cols >= 2 ? cols : 0);
            if (cs->ext_flags & CSX_IS_GRID) {
                if (cs->grid_cols >= 2) { cs->flex_dir = FLEX_ROW; cs->flex_wrap = 1; }
                else cs->flex_dir = FLEX_COL;
            }
        }
        break;
    }
    case P_GRID_TEMPLATE_AREAS: {
        /* Multi-row named grid-template-areas (e.g. 'titlebar col' 'toolbar col' 'content col') is a page skeleton */
        int quotes = 0;
        for (int i = 0; i < vlen; i++) if (val[i] == '\'' || val[i] == '"') quotes++;
        if (quotes >= 4 && cs->grid_cols <= 2) {
            cs->grid_cols = 0;
            if (cs->ext_flags & CSX_IS_GRID) cs->flex_dir = FLEX_COL;
        }
        break;
    }
    case P_GRID_COLUMN:
        cs->grid_col_span = parse_grid_col_span(val, vlen);
        break;
    case P_GRID_COLUMN_START:
    case P_GRID_COLUMN_END: {
        u8 sp = parse_grid_col_span(val, vlen);
        if (sp > 0) cs->grid_col_span = sp;
        else if (prop_id == P_GRID_COLUMN_END && cl_memcasecmp_eq(val, vlen, "-1")) cs->grid_col_span = 12;
        break;
    }
    case P_VISIBILITY:
        if (cl_memcasecmp_eq(val, vlen, "hidden") || cl_memcasecmp_eq(val, vlen, "collapse"))
            cs->flags |= CS_HIDDEN_VIS;
        else if (cl_memcasecmp_eq(val, vlen, "visible"))
            cs->flags &= (u8)~CS_HIDDEN_VIS;
        break;
    case P_OPACITY: {
        int u = 0;
        int op = cl_parse_fixed100(val, vlen, &u);
        if (u > 0 && op <= 2) cs->flags |= CS_HIDDEN_VIS;
        else if (u > 0) cs->flags &= (u8)~CS_HIDDEN_VIS;
        break;
    }
    case P_POSITION:
        if (cl_memcasecmp_eq(val, vlen, "relative") || cl_memcasecmp_eq(val, vlen, "sticky")) cs->position = POS_RELATIVE;
        else if (cl_memcasecmp_eq(val, vlen, "absolute")) cs->position = POS_ABSOLUTE;
        else if (cl_memcasecmp_eq(val, vlen, "fixed")) cs->position = POS_FIXED;
        else cs->position = POS_STATIC;
        break;
    case P_LEFT: case P_INSET_INLINE_START: {
        int a = 0;
        struct css_len l = parse_css_length(val, vlen, cs->font_size, ls->vp_w, ls->vp_h, &a);
        if (a) {
            cs->text_transform &= (u8)~(TT_LEFT_50 | TT_HAS_LEFT);
        } else if (l.kind == LEN_PCT && l.val >= 480 && l.val <= 520) {
            cs->left_off = 0;
            cs->text_transform = (u8)((cs->text_transform & ~(TT_RIGHT_OFF | TT_HAS_LEFT)) | TT_LEFT_50);
        } else {
            cs->left_off = parse_px_only(val, vlen, cs->font_size, ls->vp_w, ls->vp_h, 0);
            cs->text_transform = (u8)((cs->text_transform & ~TT_LEFT_50) | TT_HAS_LEFT);
        }
        break;
    }
    case P_RIGHT: case P_INSET_INLINE_END: {
        int a = 0;
        struct css_len rl = parse_css_length(val, vlen, cs->font_size, ls->vp_w, ls->vp_h, &a);
        if (a || rl.kind == LEN_PCT) {
            cs->text_transform &= (u8)~TT_RIGHT_OFF;
        } else if (!(cs->text_transform & TT_LEFT_50)) {
            int rx = parse_px_only(val, vlen, cs->font_size, ls->vp_w, ls->vp_h, 0);
            if (!(cs->text_transform & TT_HAS_LEFT))
                cs->left_off = (s16)rx;
            cs->text_transform |= TT_RIGHT_OFF;
        }
        break;
    }
    case P_TOP: case P_INSET_BLOCK_START: {
        int a = 0;
        struct css_len tl = parse_css_length(val, vlen, cs->font_size, ls->vp_w, ls->vp_h, &a);
        if (!a && tl.kind != LEN_PCT) {
            cs->top_off = parse_px_only(val, vlen, cs->font_size, ls->vp_w, ls->vp_h, 0);
            cs->text_transform &= (u8)~TT_BOTTOM_OFF;
        }
        break;
    }
    case P_BOTTOM: case P_INSET_BLOCK_END: {
        int a = 0;
        struct css_len bl = parse_css_length(val, vlen, cs->font_size, ls->vp_w, ls->vp_h, &a);
        if (a) {
            cs->text_transform &= (u8)~TT_BOTTOM_OFF;
        } else if (bl.kind == LEN_PCT) {
            if (bl.val >= 900 && bl.val <= 1100) {
                cs->top_off = -30000;
                cs->text_transform |= TT_BOTTOM_OFF;
            }
        } else {
            cs->top_off = parse_px_only(val, vlen, cs->font_size, ls->vp_w, ls->vp_h, 0);
            cs->text_transform |= TT_BOTTOM_OFF;
        }
        break;
    }
    case P_INSET: {
        s16 t = 0, r = 0, b = 0, l = 0;
        parse_box_quad(val, vlen, cs->font_size, ls->vp_w, ls->vp_h, &t, &r, &b, &l, 0);
        cs->top_off = t; cs->left_off = l;
        cs->text_transform &= (u8)~(TT_LEFT_50 | TT_RIGHT_OFF | TT_BOTTOM_OFF);
        break;
    }
    case P_OVERFLOW: case P_OVERFLOW_X: case P_OVERFLOW_Y:
        if (cl_contains_ci(val, vlen, "hidden")) cs->flags |= CS_OVERFLOW_HID;
        break;
    case P_CLIP: case P_CLIP_PATH:
        if (cl_contains_ci(val, vlen, "0, 0, 0, 0") || cl_contains_ci(val, vlen, "0,0,0,0") ||
            cl_contains_ci(val, vlen, "0 0 0 0") ||
            cl_contains_ci(val, vlen, "inset(50%)") || cl_contains_ci(val, vlen, "inset(100%)"))
            cs->display = DISP_NONE;
        break;
    case P_COLOR: {
        u16 c = css_parse_color_ex(val, vlen, cs->color, bg_hint, 0);
        if (c != CSS_COLOR_NONE) cs->color = c;
        break;
    }
    case P_BACKGROUND_COLOR: {
        int ex_none = 0;
        u16 c = css_parse_color_ex(val, vlen, cs->color, bg_hint, &ex_none);
        if (c != CSS_COLOR_NONE) { cs->bg_color = c; cs->bg_grad_bot = CSS_COLOR_NONE; }
        else if (ex_none) { cs->bg_color = CSS_COLOR_NONE; cs->bg_grad_bot = CSS_COLOR_NONE; }
        break;
    }
    case P_BACKGROUND: case P_BACKGROUND_IMAGE:
        if (cl_memcasecmp_eq(val, vlen, "none") || cl_memcasecmp_eq(val, vlen, "transparent") || cl_memcasecmp_eq(val, vlen, "0 0")) {
            if (prop_id == P_BACKGROUND) cs->bg_color = CSS_COLOR_NONE;
            cs->bg_grad_bot = CSS_COLOR_NONE;
            cs->ext_flags &= (u8)~CSX_BG_URL;
        } else {
            if (cl_contains_ci(val, vlen, "url("))
                cs->ext_flags |= CSX_BG_URL;
            if (cl_contains_ci(val, vlen, "linear-gradient(")) {
                int p = 0;
                while (p + 16 < vlen && cl_strncasecmp(val + p, "linear-gradient(", 16) != 0) p++;
                p += 16;
                u16 c1 = CSS_COLOR_NONE, c2 = CSS_COLOR_NONE;
                while (p < vlen && val[p] != ')') {
                    while (p < vlen && (cl_isspace((u8)val[p]) || val[p] == ',')) p++;
                    int ts = p, d = 0;
                    while (p < vlen && (d > 0 || (val[p] != ',' && val[p] != ')'))) {
                        if (val[p] == '(') d++;
                        else if (val[p] == ')' && d > 0) d--;
                        p++;
                    }
                    int tl = p - ts;
                    int ce = tl;
                    while (ce > 0 && cl_isspace((u8)val[ts + ce - 1])) ce--;
                    if (ce > 0 && val[ts + ce - 1] == '%') {
                        ce--;
                        while (ce > 0 && (cl_isdigit((u8)val[ts + ce - 1]) || val[ts + ce - 1] == '.')) ce--;
                        while (ce > 0 && cl_isspace((u8)val[ts + ce - 1])) ce--;
                    }
                    u16 parsed = css_parse_color_ex(val + ts, ce, cs->color, bg_hint, 0);
                    if (parsed != CSS_COLOR_NONE) {
                        if (c1 == CSS_COLOR_NONE) c1 = parsed;
                        c2 = parsed;
                    }
                }
                if (c1 != CSS_COLOR_NONE) {
                    cs->bg_color = c1;
                    cs->bg_grad_bot = (c2 != c1) ? c2 : CSS_COLOR_NONE;
                }
            } else if (prop_id == P_BACKGROUND) {
                const char *toks[4];
                int tlens[4];
                int n = split_shorthand(val, vlen, toks, tlens);
                for (int i = 0; i < n; i++) {
                    int ex_none = 0;
                    u16 c = css_parse_color_ex(toks[i], tlens[i], cs->color, bg_hint, &ex_none);
                    if (c != CSS_COLOR_NONE) {
                        cs->bg_color = c;
                        cs->bg_grad_bot = CSS_COLOR_NONE;
                        break;
                    }
                    if (ex_none) {
                        cs->bg_color = CSS_COLOR_NONE;
                        cs->bg_grad_bot = CSS_COLOR_NONE;
                    }
                }
            }
        }
        break;
    case P_FONT: {
        if (cl_contains_ci(val, vlen, "mono") || cl_contains_ci(val, vlen, "courier") || cl_contains_ci(val, vlen, "consolas"))
            cs->flags |= CS_MONO;
        if (cl_contains_ci(val, vlen, "bold")) cs->flags |= CS_BOLD;
        if (cl_contains_ci(val, vlen, "italic")) cs->flags |= CS_ITALIC;
        const char *toks[4]; int tlens[4];
        int n = split_shorthand(val, vlen, toks, tlens);
        for (int i = 0; i < n; i++) {
            const char *tk = toks[i]; int tl = tlens[i];
            if (tl == 3 && tk[0] >= '6' && tk[0] <= '9' && cl_isdigit((u8)tk[1]) && cl_isdigit((u8)tk[2])) {
                cs->flags |= CS_BOLD;
            } else if (cl_isdigit((u8)tk[0]) || tk[0] == '.') {
                int sl = 0;
                while (sl < tl && tk[sl] != '/') sl++;
                struct css_len l = parse_css_length(tk, sl, parent_font_px, ls->vp_w, ls->vp_h, 0);
                int px = (l.kind == LEN_PX) ? l.val : (l.kind == LEN_PCT ? (parent_font_px * l.val + 500) / 1000 : 0);
                if (px >= 10 && px <= 44) cs->font_size = (u8)px;
                if (sl + 1 < tl) parse_line_height_val(cs, tk + sl + 1, tl - sl - 1, ls->vp_w, ls->vp_h);
                break;
            }
        }
        break;
    }
    case P_FONT_SIZE: {
        int px = cs->font_size;
        if (cl_memcasecmp_eq(val, vlen, "xx-small")) px = 11;
        else if (cl_memcasecmp_eq(val, vlen, "x-small")) px = 12;
        else if (cl_memcasecmp_eq(val, vlen, "small") || cl_memcasecmp_eq(val, vlen, "smaller")) px = 14;
        else if (cl_memcasecmp_eq(val, vlen, "medium") || cl_memcasecmp_eq(val, vlen, "inherit")) px = (val[0] == 'i' || val[0] == 'I') ? parent_font_px : 16;
        else if (cl_memcasecmp_eq(val, vlen, "large") || cl_memcasecmp_eq(val, vlen, "larger")) px = 19;
        else if (cl_memcasecmp_eq(val, vlen, "x-large")) px = 24;
        else if (cl_memcasecmp_eq(val, vlen, "xx-large")) px = 30;
        else {
            struct css_len l = parse_css_length(val, vlen, parent_font_px, ls->vp_w, ls->vp_h, 0);
            if (l.kind == LEN_PX) px = l.val;
            else if (l.kind == LEN_PCT) px = (parent_font_px * l.val + 500) / 1000;
        }
        if (px == 0) cs->display = DISP_NONE;
        else {
            if (px < 7) px = 7;
            if (px > 44) px = 44;
            if (cs->line_height_px > 0 && cs->font_size > 0 && px != (int)cs->font_size) {
                int scaled_lh = ((int)cs->line_height_px * px + ((int)cs->font_size >> 1)) / (int)cs->font_size;
                if (scaled_lh < px + 2) scaled_lh = px + 2;
                if (scaled_lh > 96) scaled_lh = 96;
                cs->line_height_px = (u8)scaled_lh;
            }
            cs->font_size = (u8)px;
        }
        break;
    }
    case P_LINE_HEIGHT:
        parse_line_height_val(cs, val, vlen, ls->vp_w, ls->vp_h);
        break;
    case P_FONT_WEIGHT:
        if (cl_memcasecmp_eq(val, vlen, "bold") || cl_memcasecmp_eq(val, vlen, "bolder") ||
            (vlen == 3 && val[0] >= '6' && val[0] <= '9'))
            cs->flags |= CS_BOLD;
        else if (cl_memcasecmp_eq(val, vlen, "normal") || cl_memcasecmp_eq(val, vlen, "lighter") ||
                 (vlen == 3 && val[0] >= '1' && val[0] <= '5'))
            cs->flags &= (u8)~CS_BOLD;
        break;
    case P_FONT_STYLE:
        if (cl_memcasecmp_eq(val, vlen, "italic") || cl_memcasecmp_eq(val, vlen, "oblique"))
            cs->flags |= CS_ITALIC;
        else if (cl_memcasecmp_eq(val, vlen, "normal"))
            cs->flags &= (u8)~CS_ITALIC;
        break;
    case P_FONT_FAMILY:
        if (cl_contains_ci(val, vlen, "mono") || cl_contains_ci(val, vlen, "courier") || cl_contains_ci(val, vlen, "consolas"))
            cs->flags |= CS_MONO;
        else if (!cl_memcasecmp_eq(val, vlen, "inherit"))
            cs->flags &= (u8)~CS_MONO;
        break;
    case P_TEXT_DECORATION: case P_TEXT_DECORATION_LINE:
        if (cl_contains_ci(val, vlen, "none")) cs->flags &= (u8)~(CS_UNDERLINE | CS_STRIKE);
        if (cl_contains_ci(val, vlen, "underline")) cs->flags |= CS_UNDERLINE;
        if (cl_contains_ci(val, vlen, "line-through")) cs->flags |= CS_STRIKE;
        break;
    case P_TEXT_ALIGN:
        if (cl_memcasecmp_eq(val, vlen, "center") || cl_memcasecmp_eq(val, vlen, "-webkit-center")) cs->text_align = ALIGN_CENTER;
        else if (cl_memcasecmp_eq(val, vlen, "right") || cl_memcasecmp_eq(val, vlen, "end")) cs->text_align = ALIGN_RIGHT;
        else if (cl_memcasecmp_eq(val, vlen, "left") || cl_memcasecmp_eq(val, vlen, "start")) cs->text_align = ALIGN_LEFT;
        break;
    case P_TEXT_TRANSFORM: {
        u8 tt = 0;
        if (cl_memcasecmp_eq(val, vlen, "uppercase")) tt = 1;
        else if (cl_memcasecmp_eq(val, vlen, "lowercase")) tt = 2;
        else if (cl_memcasecmp_eq(val, vlen, "capitalize")) tt = 3;
        cs->text_transform = (u8)((cs->text_transform & ~TT_MASK) | tt);
        break;
    }
    case P_TEXT_INDENT: {
        int ti = parse_px_only(val, vlen, cs->font_size, ls->vp_w, ls->vp_h, 0);
        if (ti <= -400) cs->text_transform |= TT_HIDE_TEXT;
        else cs->text_transform &= (u8)~TT_HIDE_TEXT;
        break;
    }
    case P_TRANSFORM:
        if (cl_contains_ci(val, vlen, "translate(-50%") || cl_contains_ci(val, vlen, "translatex(-50%"))
            cs->text_transform |= TT_TRANS_X50;
        else if (cl_memcasecmp_eq(val, vlen, "none") || cl_memcasecmp_eq(val, vlen, "unset"))
            cs->text_transform &= (u8)~TT_TRANS_X50;
        break;
    case P_WHITE_SPACE:
        if (cl_memcasecmp_eq(val, vlen, "nowrap")) cs->white_space = WS_NOWRAP;
        else if (cl_memcasecmp_eq(val, vlen, "pre")) cs->white_space = WS_PRE;
        else if (cl_memcasecmp_eq(val, vlen, "pre-wrap") || cl_memcasecmp_eq(val, vlen, "pre-line")) cs->white_space = WS_PRE_WRAP;
        else cs->white_space = WS_NORMAL;
        break;
    case P_BOX_SIZING:
        if (cl_memcasecmp_eq(val, vlen, "border-box")) cs->flags |= CS_BORDER_BOX;
        else cs->flags &= (u8)~CS_BORDER_BOX;
        break;
    case P_WIDTH: case P_INLINE_SIZE:
        cs->width = parse_css_length(val, vlen, cs->font_size, ls->vp_w, ls->vp_h, 0);
        cs->float_clear &= (u8)~FC_HTML_W;
        break;
    case P_MIN_WIDTH: case P_MIN_INLINE_SIZE:
        cs->min_width = parse_css_length(val, vlen, cs->font_size, ls->vp_w, ls->vp_h, 0);
        break;
    case P_MAX_WIDTH: case P_MAX_INLINE_SIZE:
        cs->max_width = parse_css_length(val, vlen, cs->font_size, ls->vp_w, ls->vp_h, 0);
        break;
    case P_HEIGHT: case P_BLOCK_SIZE:
        cs->height = parse_css_length(val, vlen, cs->font_size, ls->vp_w, ls->vp_h, 0);
        break;
    case P_MIN_HEIGHT: case P_MIN_BLOCK_SIZE:
        cs->min_height = parse_css_length(val, vlen, cs->font_size, ls->vp_w, ls->vp_h, 0);
        break;
    case P_MAX_HEIGHT: case P_MAX_BLOCK_SIZE:
        cs->max_height = parse_css_length(val, vlen, cs->font_size, ls->vp_w, ls->vp_h, 0);
        break;
    case P_MARGIN:
        parse_box_quad(val, vlen, cs->font_size, ls->vp_w, ls->vp_h, &cs->mt, &cs->mr, &cs->mb, &cs->ml, &cs->margin_auto);
        break;
    case P_MARGIN_INLINE: {
        s16 t = 0, b = 0;
        parse_box_quad(val, vlen, cs->font_size, ls->vp_w, ls->vp_h, &t, &cs->mr, &b, &cs->ml, &cs->margin_auto);
        if (!cs->margin_auto && cl_contains_ci(val, vlen, "auto")) cs->margin_auto = 3;
        break;
    }
    case P_MARGIN_BLOCK: {
        s16 r = 0, l = 0;
        parse_box_quad(val, vlen, cs->font_size, ls->vp_w, ls->vp_h, &cs->mt, &r, &cs->mb, &l, 0);
        break;
    }
    case P_MARGIN_TOP: case P_MARGIN_BLOCK_START:
        cs->mt = parse_px_only(val, vlen, cs->font_size, ls->vp_w, ls->vp_h, 0);
        break;
    case P_MARGIN_BOTTOM: case P_MARGIN_BLOCK_END:
        cs->mb = parse_px_only(val, vlen, cs->font_size, ls->vp_w, ls->vp_h, 0);
        break;
    case P_MARGIN_LEFT: case P_MARGIN_INLINE_START: {
        int a = 0;
        cs->ml = parse_px_only(val, vlen, cs->font_size, ls->vp_w, ls->vp_h, &a);
        if (a) cs->margin_auto |= 1u; else cs->margin_auto &= (u8)~1u;
        break;
    }
    case P_MARGIN_RIGHT: case P_MARGIN_INLINE_END: {
        int a = 0;
        cs->mr = parse_px_only(val, vlen, cs->font_size, ls->vp_w, ls->vp_h, &a);
        if (a) cs->margin_auto |= 2u; else cs->margin_auto &= (u8)~2u;
        break;
    }
    case P_PADDING:
        parse_box_quad(val, vlen, cs->font_size, ls->vp_w, ls->vp_h, &cs->pt, &cs->pr, &cs->pb, &cs->pl, 0);
        break;
    case P_PADDING_INLINE: {
        s16 t = 0, b = 0;
        parse_box_quad(val, vlen, cs->font_size, ls->vp_w, ls->vp_h, &t, &cs->pr, &b, &cs->pl, 0);
        break;
    }
    case P_PADDING_BLOCK: {
        s16 r = 0, l = 0;
        parse_box_quad(val, vlen, cs->font_size, ls->vp_w, ls->vp_h, &cs->pt, &r, &cs->pb, &l, 0);
        break;
    }
    case P_PADDING_TOP: case P_PADDING_BLOCK_START:
        cs->pt = parse_px_only(val, vlen, cs->font_size, ls->vp_w, ls->vp_h, 0);
        break;
    case P_PADDING_RIGHT: case P_PADDING_INLINE_END:
        cs->pr = parse_px_only(val, vlen, cs->font_size, ls->vp_w, ls->vp_h, 0);
        break;
    case P_PADDING_BOTTOM: case P_PADDING_BLOCK_END:
        cs->pb = parse_px_only(val, vlen, cs->font_size, ls->vp_w, ls->vp_h, 0);
        break;
    case P_PADDING_LEFT: case P_PADDING_INLINE_START:
        cs->pl = parse_px_only(val, vlen, cs->font_size, ls->vp_w, ls->vp_h, 0);
        break;
    case P_BORDER: {
        u8 bw = 0;
        parse_border_shorthand(val, vlen, cs->font_size, cs->color, bg_hint, &bw, &cs->border_color);
        cs->bt = cs->br = cs->bb = cs->bl = bw;
        break;
    }
    case P_BORDER_TOP:
        parse_border_shorthand(val, vlen, cs->font_size, cs->color, bg_hint, &cs->bt, &cs->border_color);
        break;
    case P_BORDER_RIGHT:
        parse_border_shorthand(val, vlen, cs->font_size, cs->color, bg_hint, &cs->br, &cs->border_color);
        break;
    case P_BORDER_BOTTOM:
        parse_border_shorthand(val, vlen, cs->font_size, cs->color, bg_hint, &cs->bb, &cs->border_color);
        break;
    case P_BORDER_LEFT:
        parse_border_shorthand(val, vlen, cs->font_size, cs->color, bg_hint, &cs->bl, &cs->border_color);
        break;
    case P_BORDER_COLOR: case P_BORDER_TOP_COLOR: case P_BORDER_BOTTOM_COLOR:
    case P_BORDER_LEFT_COLOR: case P_BORDER_RIGHT_COLOR: {
        int ex_none = 0;
        u16 c = css_parse_color_ex(val, vlen, cs->color, bg_hint, &ex_none);
        if (c != CSS_COLOR_NONE) cs->border_color = c;
        else if (ex_none) cs->border_color = CSS_COLOR_NONE;
        break;
    }
    case P_BORDER_WIDTH: {
        int px = parse_px_only(val, vlen, cs->font_size, ls->vp_w, ls->vp_h, 0);
        if (px < 0) px = 0; else if (px > 12) px = 12;
        cs->bt = cs->br = cs->bb = cs->bl = (u8)px;
        if (px > 0 && cs->border_color == CSS_COLOR_NONE) cs->border_color = CSS_RGB(209, 213, 219);
        break;
    }
    case P_BORDER_TOP_WIDTH: {
        int px = parse_px_only(val, vlen, cs->font_size, ls->vp_w, ls->vp_h, 0);
        cs->bt = (u8)(px < 0 ? 0 : (px > 12 ? 12 : px));
        if (cs->bt > 0 && cs->border_color == CSS_COLOR_NONE) cs->border_color = CSS_RGB(209, 213, 219);
        break;
    }
    case P_BORDER_RIGHT_WIDTH: {
        int px = parse_px_only(val, vlen, cs->font_size, ls->vp_w, ls->vp_h, 0);
        cs->br = (u8)(px < 0 ? 0 : (px > 12 ? 12 : px));
        break;
    }
    case P_BORDER_BOTTOM_WIDTH: {
        int px = parse_px_only(val, vlen, cs->font_size, ls->vp_w, ls->vp_h, 0);
        cs->bb = (u8)(px < 0 ? 0 : (px > 12 ? 12 : px));
        if (cs->bb > 0 && cs->border_color == CSS_COLOR_NONE) cs->border_color = CSS_RGB(209, 213, 219);
        break;
    }
    case P_BORDER_LEFT_WIDTH: {
        int px = parse_px_only(val, vlen, cs->font_size, ls->vp_w, ls->vp_h, 0);
        cs->bl = (u8)(px < 0 ? 0 : (px > 12 ? 12 : px));
        if (cs->bl > 0 && cs->border_color == CSS_COLOR_NONE) cs->border_color = CSS_RGB(209, 213, 219);
        break;
    }
    case P_BORDER_RADIUS: {
        struct css_len l = parse_css_length(val, vlen, cs->font_size, ls->vp_w, ls->vp_h, 0);
        int r = (l.kind == LEN_PCT && l.val >= 400) ? 48 : (l.kind == LEN_PX ? l.val : 0);
        if (r < 0) r = 0;
        if (r > 48) r = 48;
        cs->border_radius = (u8)r;
        break;
    }
    case P_FLEX_DIRECTION:
        cs->flex_dir = cl_contains_ci(val, vlen, "column") ? FLEX_COL : FLEX_ROW;
        break;
    case P_FLEX_WRAP:
        cs->flex_wrap = cl_memcasecmp_eq(val, vlen, "nowrap") ? 0 : 1;
        break;
    case P_FLEX_FLOW:
        if (cl_contains_ci(val, vlen, "column")) cs->flex_dir = FLEX_COL;
        else if (cl_contains_ci(val, vlen, "row")) cs->flex_dir = FLEX_ROW;
        if (cl_contains_ci(val, vlen, "nowrap")) cs->flex_wrap = 0;
        else if (cl_contains_ci(val, vlen, "wrap")) cs->flex_wrap = 1;
        break;
    case P_FLEX_SHRINK: {
        int u = 0;
        int sh = cl_parse_fixed100(val, vlen, &u);
        if (u > 0 && sh == 0) cs->ext_flags |= CSX_NO_SHRINK;
        else if (u > 0) cs->ext_flags &= (u8)~CSX_NO_SHRINK;
        break;
    }
    case P_JUSTIFY_CONTENT:
        if (cl_contains_ci(val, vlen, "center")) cs->justify = JUST_CENTER;
        else if (cl_contains_ci(val, vlen, "between")) cs->justify = JUST_BETWEEN;
        else if (cl_contains_ci(val, vlen, "around") || cl_contains_ci(val, vlen, "evenly")) cs->justify = JUST_AROUND;
        else if (cl_contains_ci(val, vlen, "end") || cl_contains_ci(val, vlen, "right")) cs->justify = JUST_END;
        else cs->justify = JUST_START;
        break;
    case P_ALIGN_ITEMS: case P_PLACE_ITEMS:
        if (cl_contains_ci(val, vlen, "center")) cs->align_items = FALIGN_CENTER;
        else if (cl_contains_ci(val, vlen, "end")) cs->align_items = FALIGN_END;
        else if (cl_contains_ci(val, vlen, "start") || cl_contains_ci(val, vlen, "baseline")) cs->align_items = FALIGN_START;
        else cs->align_items = FALIGN_STRETCH;
        break;
    case P_GAP: case P_GRID_GAP: {
        const char *toks[4]; int tlens[4];
        int n = split_shorthand(val, vlen, toks, tlens);
        if (n >= 1) {
            cs->gap_y = parse_px_only(toks[0], tlens[0], cs->font_size, ls->vp_w, ls->vp_h, 0);
            cs->gap_x = (n >= 2) ? parse_px_only(toks[1], tlens[1], cs->font_size, ls->vp_w, ls->vp_h, 0) : cs->gap_y;
        }
        break;
    }
    case P_COLUMN_GAP:
        cs->gap_x = parse_px_only(val, vlen, cs->font_size, ls->vp_w, ls->vp_h, 0);
        break;
    case P_ROW_GAP:
        cs->gap_y = parse_px_only(val, vlen, cs->font_size, ls->vp_w, ls->vp_h, 0);
        break;
    case P_FLEX:
        if (cl_memcasecmp_eq(val, vlen, "none")) {
            cs->flex_grow = 0;
            cs->ext_flags |= CSX_NO_SHRINK;
            cs->float_clear &= (u8)~FC_FLEX_BASIS_0;
        } else if (cl_memcasecmp_eq(val, vlen, "auto")) {
            cs->flex_grow = 1;
            cs->ext_flags &= (u8)~CSX_NO_SHRINK;
            cs->float_clear &= (u8)~FC_FLEX_BASIS_0;
        } else {
            const char *toks[4]; int tlens[4];
            int nt = split_shorthand(val, vlen, toks, tlens);
            if (nt >= 1) {
                int u = 0;
                int g = cl_parse_fixed100(toks[0], tlens[0], &u) / 100;
                if (u > 0 && g >= 0 && g <= 16) {
                    cs->flex_grow = (u8)g;
                    if (nt == 1 && g > 0) cs->float_clear |= FC_FLEX_BASIS_0;
                }
            }
            int sh_zero = 0;
            if (nt >= 2) {
                int u = 0;
                int sh = cl_parse_fixed100(toks[1], tlens[1], &u);
                if (u > 0 && sh == 0) { cs->ext_flags |= CSX_NO_SHRINK; sh_zero = 1; }
                else if (u > 0) cs->ext_flags &= (u8)~CSX_NO_SHRINK;
            }
            if (nt >= 3) {
                struct css_len fb = parse_css_length(toks[2], tlens[2], cs->font_size, ls->vp_w, ls->vp_h, 0);
                if ((fb.kind == LEN_PX || fb.kind == LEN_PCT) && fb.val == 0 && cs->flex_grow > 0) {
                    cs->float_clear |= FC_FLEX_BASIS_0;
                    if (sh_zero) cs->ext_flags &= (u8)~CSX_NO_SHRINK;
                } else {
                    cs->float_clear &= (u8)~FC_FLEX_BASIS_0;
                    if (cs->width.kind == LEN_AUTO && ((fb.kind == LEN_PCT && fb.val > 0) || (fb.kind == LEN_PX && fb.val > 0)))
                        cs->width = fb;
                }
            }
        }
        break;
    case P_FLEX_GROW: {
        int u = 0;
        int g = cl_parse_fixed100(val, vlen, &u) / 100;
        if (u > 0 && g >= 0 && g <= 16) cs->flex_grow = (u8)g;
        break;
    }
    case P_FLEX_BASIS: {
        struct css_len fb = parse_css_length(val, vlen, cs->font_size, ls->vp_w, ls->vp_h, 0);
        if ((fb.kind == LEN_PX || fb.kind == LEN_PCT) && fb.val == 0) {
            cs->float_clear |= FC_FLEX_BASIS_0;
        } else {
            cs->float_clear &= (u8)~FC_FLEX_BASIS_0;
            if (cs->width.kind == LEN_AUTO && ((fb.kind == LEN_PCT && fb.val > 0) || (fb.kind == LEN_PX && fb.val > 0)))
                cs->width = fb;
        }
        break;
    }
    case P_ASPECT_RATIO: {
        if (cl_memcasecmp_eq(val, vlen, "auto") || cl_memcasecmp_eq(val, vlen, "none") || cl_memcasecmp_eq(val, vlen, "unset")) {
            cs->aspect_w = cs->aspect_h = 0;
        } else {
            int p = 0;
            while (p < vlen && (cl_isspace((u8)val[p]) || (val[p] >= 'a' && val[p] <= 'z') || (val[p] >= 'A' && val[p] <= 'Z'))) p++;
            int u1 = 0;
            int a100 = cl_parse_fixed100(val + p, vlen - p, &u1);
            if (u1 > 0 && a100 > 0) {
                p += u1;
                while (p < vlen && cl_isspace((u8)val[p])) p++;
                int b100 = 100;
                if (p < vlen && val[p] == '/') {
                    p++;
                    while (p < vlen && cl_isspace((u8)val[p])) p++;
                    int u2 = 0;
                    int tb = cl_parse_fixed100(val + p, vlen - p, &u2);
                    if (u2 > 0 && tb > 0) b100 = tb;
                }
                while ((a100 > 240 || b100 > 240) && a100 > 1 && b100 > 1) {
                    a100 = (a100 + 1) >> 1;
                    b100 = (b100 + 1) >> 1;
                }
                if (a100 >= 1 && a100 <= 255 && b100 >= 1 && b100 <= 255) {
                    cs->aspect_w = (u8)a100;
                    cs->aspect_h = (u8)b100;
                }
            }
        }
        break;
    }
    case P_FILTER: case P_WEBKIT_FILTER: {
        if (cl_memcasecmp_eq(val, vlen, "none") || cl_memcasecmp_eq(val, vlen, "unset")) {
            cs->float_clear &= (u8)~FC_INVERT_IMG;
        } else {
            for (int i = 0; i + 7 <= vlen; i++) {
                if (cl_strncasecmp(val + i, "invert(", 7) == 0) {
                    int p = i + 7;
                    while (p < vlen && cl_isspace((u8)val[p])) p++;
                    if (p < vlen && val[p] == ')') {
                        cs->float_clear |= FC_INVERT_IMG;
                    } else {
                        int u = 0;
                        int iv = cl_parse_fixed100(val + p, vlen - p, &u);
                        if (u > 0) {
                            int is_pct = (p + u < vlen && val[p + u] == '%');
                            if ((is_pct && iv >= 5000) || (!is_pct && iv >= 50))
                                cs->float_clear |= FC_INVERT_IMG;
                            else
                                cs->float_clear &= (u8)~FC_INVERT_IMG;
                        }
                    }
                    break;
                }
            }
        }
        break;
    }
    case P_VERTICAL_ALIGN:
        if (cl_memcasecmp_eq(val, vlen, "super")) {
            cs->ext_flags = (u8)((cs->ext_flags & ~CSX_SUB) | CSX_SUP);
        } else if (cl_memcasecmp_eq(val, vlen, "sub")) {
            cs->ext_flags = (u8)((cs->ext_flags & ~CSX_SUP) | CSX_SUB);
        } else if (!cl_memcasecmp_eq(val, vlen, "inherit")) {
            cs->ext_flags &= (u8)~(CSX_SUP | CSX_SUB);
        }
        break;
    case P_Z_INDEX: {
        if (cl_memcasecmp_eq(val, vlen, "auto")) {
            cs->z_index = 0;
        } else {
            int u = 0;
            int z = cl_parse_fixed100(val, vlen, &u) / 100;
            if (u > 0) {
                if (z < -30000) z = -30000;
                if (z > 30000) z = 30000;
                cs->z_index = (s16)z;
            }
        }
        break;
    }
    case P_LIST_STYLE: case P_LIST_STYLE_TYPE:
        if (cl_contains_ci(val, vlen, "none")) {
            cs->float_clear |= FC_LIST_NONE;
            if (cs->display == DISP_LIST_ITEM) cs->display = DISP_BLOCK;
        } else if (!cl_memcasecmp_eq(val, vlen, "inherit")) {
            cs->float_clear &= (u8)~FC_LIST_NONE;
        }
        break;
    case P_FLOAT:
        cs->float_clear &= (u8)~0x03u;
        if (cl_memcasecmp_eq(val, vlen, "left") || cl_memcasecmp_eq(val, vlen, "inline-start"))
            cs->float_clear |= 1u;
        else if (cl_memcasecmp_eq(val, vlen, "right") || cl_memcasecmp_eq(val, vlen, "inline-end"))
            cs->float_clear |= 2u;
        break;
    case P_CLEAR:
        cs->float_clear &= (u8)~0x0Cu;
        if (cl_memcasecmp_eq(val, vlen, "left") || cl_memcasecmp_eq(val, vlen, "inline-start"))
            cs->float_clear |= (1u << 2);
        else if (cl_memcasecmp_eq(val, vlen, "right") || cl_memcasecmp_eq(val, vlen, "inline-end"))
            cs->float_clear |= (2u << 2);
        else if (cl_memcasecmp_eq(val, vlen, "both"))
            cs->float_clear |= (3u << 2);
        break;
    case P_MASK_IMAGE: case P_WEBKIT_MASK_IMAGE: case P_MASK: case P_WEBKIT_MASK:
        if (cl_memcasecmp_eq(val, vlen, "none"))
            cs->ext_flags &= (u8)~CSX_MASK_IMG;
        else if (cl_contains_ci(val, vlen, "url("))
            cs->ext_flags |= CSX_MASK_IMG;
        break;
    case P_BOX_SHADOW: {
        if (cl_memcasecmp_eq(val, vlen, "none") || cl_memcasecmp_eq(val, vlen, "unset"))
            break;
        /* Recognize CSS 0-offset 0-blur spread border-ring idiom: `box-shadow: 0 0 0 1px #e0e0e0` */
        const char *toks[6]; int tlens[6];
        int nt = 0, bi = 0;
        while (bi < vlen && nt < 6) {
            while (bi < vlen && cl_isspace((u8)val[bi])) bi++;
            if (bi >= vlen || val[bi] == ',') break;
            int ts = bi, par = 0;
            while (bi < vlen && (par > 0 || (!cl_isspace((u8)val[bi]) && val[bi] != ','))) {
                if (val[bi] == '(') par++;
                else if (val[bi] == ')' && par > 0) par--;
                bi++;
            }
            toks[nt] = val + ts;
            tlens[nt] = bi - ts;
            nt++;
        }
        int ti = 0;
        if (nt >= 5 && cl_memcasecmp_eq(toks[0], tlens[0], "inset")) ti = 1;
        if (nt - ti >= 5) {
            int ox = parse_px_only(toks[ti], tlens[ti], cs->font_size, ls->vp_w, ls->vp_h, 0);
            int oy = parse_px_only(toks[ti + 1], tlens[ti + 1], cs->font_size, ls->vp_w, ls->vp_h, 0);
            int blr = parse_px_only(toks[ti + 2], tlens[ti + 2], cs->font_size, ls->vp_w, ls->vp_h, 0);
            int spr = parse_px_only(toks[ti + 3], tlens[ti + 3], cs->font_size, ls->vp_w, ls->vp_h, 0);
            if (ox == 0 && oy == 0 && blr >= 0 && blr <= 1 && spr >= 1 && spr <= 4 &&
                cs->bt == 0 && cs->br == 0 && cs->bb == 0 && cs->bl == 0) {
                u16 bc = css_parse_color_ex(toks[ti + 4], tlens[ti + 4], cs->color, bg_hint, 0);
                if (bc != CSS_COLOR_NONE) {
                    cs->bt = cs->br = cs->bb = cs->bl = (u8)spr;
                    cs->border_color = bc;
                }
            }
        }
        break;
    }
    case P_ANIMATION: case P_ANIMATION_DIRECTION: {
        /* At static snapshot t = 0.25T, alternating `reverse` keyframe slides are in their hidden phase */
        int p = 0;
        while (p < vlen) {
            while (p < vlen && (cl_isspace((u8)val[p]) || val[p] == ',')) p++;
            int ts = p;
            while (p < vlen && !cl_isspace((u8)val[p]) && val[p] != ',') p++;
            int tl = p - ts;
            if ((tl == 7 && cl_strncasecmp(val + ts, "reverse", 7) == 0) ||
                (tl == 17 && cl_strncasecmp(val + ts, "alternate-reverse", 17) == 0)) {
                cs->flags |= CS_HIDDEN_VIS;
                break;
            }
        }
        break;
    }
    default:
        break;
    }
}

static void apply_declaration(const struct layout_state *ls, struct computed_style *cs,
                              int parent_font_px, const char *prop, int plen, const char *raw_val, int raw_vlen)
{
    int pid = lookup_prop_id(ls, prop, plen);
    if (pid >= 0)
        apply_declaration_id(ls, cs, parent_font_px, pid, raw_val, raw_vlen, 1);
}

static int is_aria_collapsed_panel(const struct dom_doc *doc, int node_idx)
{
    const struct dom_node *n = &doc->nodes[node_idx];
    if (!n->id_off) return 0;
    if (n->tag == TAG_LI || n->tag == TAG_TR || n->tag == TAG_TD || n->tag == TAG_TH ||
        n->tag == TAG_SPAN || n->tag == TAG_SUP || n->tag == TAG_CITE || n->tag == TAG_A)
        return 0;
    const char *my_id = dom_str(doc, n->id_off);
    if (!my_id[0]) return 0;
    /* Check up to 6 immediate previous element siblings for <button aria-expanded="false" aria-controls="my_id"> */
    int checked = 0;
    for (int s = n->prev_sib; s >= 0 && checked < 6; s = doc->nodes[s].prev_sib) {
        if (doc->nodes[s].type != DOM_ELEMENT) continue;
        checked++;
        if (doc->nodes[s].first_attr < 0) continue;
        const char *exp = dom_attr_get(doc, s, "aria-expanded");
        if (!exp || cl_strcasecmp(exp, "false") != 0) continue;
        const char *ctl = dom_attr_get(doc, s, "aria-controls");
        if (ctl && cl_strcasecmp(ctl, my_id) == 0)
            return 1;
    }
    return 0;
}

enum {
    CLS_HIDE_NOW      = 1u << 0,
    CLS_D_NONE        = 1u << 1,
    CLS_VEC_DD        = 1u << 2,
    CLS_MODAL         = 1u << 3,
    CLS_SHOW          = 1u << 4,
    CLS_READER_HIDE   = 1u << 5,
    CLS_TOPIC_TAG     = 1u << 6,
    CLS_VEC_HDR       = 1u << 7,
    CLS_VEC_HDR_SUB   = 1u << 8,
    CLS_MW_LOGO       = 1u << 9,
    CLS_MW_LOGO_COL   = 1u << 10,
    CLS_LOGO_WORDMARK = 1u << 11,
    CLS_LOGO_TAGLINE  = 1u << 12,
    CLS_CDX_SEARCH    = 1u << 13,
    CLS_CDX_WRAP      = 1u << 14,
    CLS_MW_HEADING2   = 1u << 15,
    CLS_HATNOTE       = 1u << 16,
    CLS_REFERENCE     = 1u << 17,
    CLS_INFOBOX       = 1u << 18,
    CLS_INFOBOX_SUB   = 1u << 19,
    CLS_WIKITABLE     = 1u << 20
};

static inline int cl_ctz32(u32 x)
{
    int n = 0;
    if ((x & 0x0000FFFFu) == 0) { n += 16; x >>= 16; }
    if ((x & 0x000000FFu) == 0) { n += 8;  x >>= 8;  }
    if ((x & 0x0000000Fu) == 0) { n += 4;  x >>= 4;  }
    if ((x & 0x00000003u) == 0) { n += 2;  x >>= 2;  }
    if ((x & 0x00000001u) == 0) { n += 1; }
    return n;
}

static u32 classify_cls_token(const char *tok, int tlen, int vp_w)
{
    u32 f = 0;
    switch (tlen) {
    case 4:
        if (cl_memcasecmp_eq(tok, 4, "show")) f |= CLS_SHOW;
        break;
    case 5:
        if (cl_memcasecmp_eq(tok, 5, "modal")) f |= CLS_MODAL;
        else if (cl_memcasecmp_eq(tok, 5, "ambox")) f |= CLS_READER_HIDE;
        break;
    case 6:
        if (cl_memcasecmp_eq(tok, 6, "d-none") || cl_memcasecmp_eq(tok, 6, "hidden"))
            f |= CLS_D_NONE;
        else if (cl_memcasecmp_eq(tok, 6, "navbox"))
            f |= CLS_READER_HIDE;
        break;
    case 7:
        if (cl_memcasecmp_eq(tok, 7, "sr-only")) f |= CLS_HIDE_NOW;
        else if (cl_memcasecmp_eq(tok, 7, "noprint")) f |= CLS_READER_HIDE;
        else if (cl_memcasecmp_eq(tok, 7, "infobox")) f |= CLS_INFOBOX;
        else if (cl_memcasecmp_eq(tok, 7, "mw-logo")) f |= CLS_MW_LOGO;
        else if (cl_memcasecmp_eq(tok, 7, "hatnote") || cl_memcasecmp_eq(tok, 7, "dablink")) f |= CLS_HATNOTE;
        break;
    case 8:
        if (cl_memcasecmp_eq(tok, 8, "mfp-hide")) f |= CLS_HIDE_NOW;
        else if (cl_memcasecmp_eq(tok, 8, "catlinks")) f |= CLS_READER_HIDE;
        break;
    case 9:
        if (cl_memcasecmp_eq(tok, 9, "skip-link") ||
            cl_memcasecmp_eq(tok, 9, "is-hidden") ||
            cl_memcasecmp_eq(tok, 9, "uk-hidden") ||
            (vp_w >= 1024 && (
                cl_memcasecmp_eq(tok, 9, "d-sm-none") ||
                cl_memcasecmp_eq(tok, 9, "d-md-none") ||
                cl_memcasecmp_eq(tok, 9, "d-lg-none") ||
                cl_memcasecmp_eq(tok, 9, "md:hidden") ||
                cl_memcasecmp_eq(tok, 9, "lg:hidden"))))
            f |= CLS_HIDE_NOW;
        else if (cl_memcasecmp_eq(tok, 9, "topic-tag"))
            f |= CLS_TOPIC_TAG;
        else if (cl_memcasecmp_eq(tok, 9, "reference"))
            f |= CLS_REFERENCE;
        else if (cl_memcasecmp_eq(tok, 9, "mw-header"))
            f |= CLS_VEC_HDR;
        else if (cl_memcasecmp_eq(tok, 9, "wikitable"))
            f |= CLS_WIKITABLE;
        break;
    case 10:
        if (cl_memcasecmp_eq(tok, 10, "mbox-small") || cl_memcasecmp_eq(tok, 10, "portal-bar"))
            f |= CLS_READER_HIDE;
        break;
    case 11:
        if (cl_memcasecmp_eq(tok, 11, "show-for-sr") ||
            cl_memcasecmp_eq(tok, 11, "vector-icon") ||
            cl_memcasecmp_eq(tok, 11, "mw-EmptyElt") ||
            (vp_w >= 1024 && cl_memcasecmp_eq(tok, 11, "mobile-only")))
            f |= CLS_HIDE_NOW;
        else if (cl_memcasecmp_eq(tok, 11, "mw-heading2"))
            f |= CLS_MW_HEADING2;
        else if (cl_memcasecmp_eq(tok, 11, "printfooter"))
            f |= CLS_READER_HIDE;
        break;
    case 12:
        if (cl_memcasecmp_eq(tok, 12, "mw-jump-link") ||
            cl_memcasecmp_eq(tok, 12, "emptyPortlet"))
            f |= CLS_HIDE_NOW;
        break;
    case 13:
        if (cl_memcasecmp_eq(tok, 13, "search-toggle")) f |= CLS_HIDE_NOW;
        else if (cl_memcasecmp_eq(tok, 13, "vector-header")) f |= CLS_VEC_HDR;
        else if (cl_memcasecmp_eq(tok, 13, "mw-indicators") || cl_memcasecmp_eq(tok, 13, "sistersitebox"))
            f |= CLS_READER_HIDE;
        break;
    case 14:
        if (cl_memcasecmp_eq(tok, 14, "mw-editsection")) f |= CLS_HIDE_NOW;
        else if (cl_memcasecmp_eq(tok, 14, "cdx-text-input")) f |= CLS_CDX_WRAP;
        else if (cl_memcasecmp_eq(tok, 14, "infobox-subbox")) f |= CLS_INFOBOX_SUB;
        break;
    case 15:
        if (cl_memcasecmp_eq(tok, 15, "visually-hidden") ||
            cl_memcasecmp_eq(tok, 15, "skip-to-content"))
            f |= CLS_HIDE_NOW;
        else if (cl_memcasecmp_eq(tok, 15, "mw-logo-tagline"))
            f |= CLS_LOGO_TAGLINE;
        else if (cl_memcasecmp_eq(tok, 15, "vertical-navbox"))
            f |= CLS_READER_HIDE;
        break;
    case 16:
        if (cl_memcasecmp_eq(tok, 16, "cdx-button__icon")) f |= CLS_HIDE_NOW;
        else if (cl_memcasecmp_eq(tok, 16, "cdx-search-input")) f |= CLS_CDX_SEARCH;
        else if (cl_memcasecmp_eq(tok, 16, "mw-logo-wordmark")) f |= CLS_LOGO_WORDMARK;
        break;
    case 17:
        if (cl_memcasecmp_eq(tok, 17, "vector-column-end")) f |= CLS_HIDE_NOW;
        else if (cl_memcasecmp_eq(tok, 17, "vector-header-end")) f |= CLS_VEC_HDR_SUB;
        else if (cl_memcasecmp_eq(tok, 17, "mw-logo-container")) f |= CLS_MW_LOGO_COL;
        break;
    case 18:
        if (cl_memcasecmp_eq(tok, 18, "screen-reader-text")) f |= CLS_HIDE_NOW;
        break;
    case 19:
        if (cl_memcasecmp_eq(tok, 19, "mw-aria-live-region") ||
            cl_memcasecmp_eq(tok, 19, "vector-column-start") ||
            cl_memcasecmp_eq(tok, 19, "vector-toc-landmark"))
            f |= CLS_HIDE_NOW;
        else if (cl_memcasecmp_eq(tok, 19, "vector-header-start"))
            f |= CLS_VEC_HDR_SUB;
        else if (cl_memcasecmp_eq(tok, 19, "vector-page-toolbar"))
            f |= CLS_READER_HIDE;
        break;
    case 20:
        if (cl_memcasecmp_eq(tok, 20, "vector-sticky-header") ||
            cl_memcasecmp_eq(tok, 20, "cdx-text-input__icon"))
            f |= CLS_HIDE_NOW;
        break;
    case 21:
        if (cl_memcasecmp_eq(tok, 21, "cdx-button--icon-only")) f |= CLS_HIDE_NOW;
        break;
    case 23:
        if (cl_memcasecmp_eq(tok, 23, "vector-dropdown-content")) f |= CLS_VEC_DD;
        else if (cl_memcasecmp_eq(tok, 23, "vector-header-container")) f |= CLS_READER_HIDE;
        break;
    case 24:
        if (cl_memcasecmp_eq(tok, 24, "vector-dropdown-checkbox")) f |= CLS_HIDE_NOW;
        break;
    case 25:
        if (cl_memcasecmp_eq(tok, 25, "vector-main-menu-landmark")) f |= CLS_HIDE_NOW;
        break;
    case 27:
        if (cl_memcasecmp_eq(tok, 27, "js-render-enrichment-loader")) f |= CLS_HIDE_NOW;
        break;
    case 28:
        if (cl_memcasecmp_eq(tok, 28, "glue-cookie-notification-bar")) f |= CLS_HIDE_NOW;
        break;
    case 36:
        if (cl_memcasecmp_eq(tok, 36, "vector-pinnable-header-toggle-button")) f |= CLS_HIDE_NOW;
        break;
    default:
        break;
    }
    if (tlen >= 14 && cl_contains_ci(tok, tlen, "visuallyhidden"))
        f |= CLS_HIDE_NOW;
    if (vp_w >= 1024 && tlen >= 12 && cl_contains_ci(tok, tlen, "small-screen"))
        f |= CLS_HIDE_NOW;
    return f;
}

extern int dom_matches_rule_sel(const struct dom_doc *doc, int node, const char *s, int slen, int simple_only);

static u8 collect_doc_pseudo_mask(const struct dom_doc *doc)
{
    u8 pm = 0;
    for (u32 i = 1; i < doc->node_count; i++)
        pm |= doc->nodes[i].pseudo;
    return pm;
}

static void build_rule_buckets(struct layout_state *ls, u8 doc_pseudo,
                               const u32 doc_tag_exact[4])
{
    ls->univ_head = -1;
    ls->any_cls_head = -1;
    ls->any_attr_rules = 0;
    for (int i = 0; i < TAG_COUNT + 2; i++) {
        ls->tag_head[i] = -1;
        ls->anc_tag_head[i] = -1;
    }
    for (int i = 0; i < 4; i++) ls->anc_tag_mask[i] = 0;
    for (int i = 0; i < 128; i++) ls->id_head[i] = -1;
    for (int i = 0; i < 512; i++) ls->cls_ht[i] = -1;
    for (int i = 0; i < 1024; i++) ls->anc_bit_head[i] = -1;
    for (int i = 0; i < 32; i++) ls->anc_rules_mask[i] = 0;
    for (int r = ls->rule_count - 1; r >= 0; r--) {
        struct css_rule *rl = &ls->rules[r];
        if (rl->media_min_w > 0 && ls->vp_w < rl->media_min_w) continue;
        if (rl->media_max_w > 0 && ls->vp_w > rl->media_max_w) continue;
        if (rl->req_pseudo & (u8)~doc_pseudo) continue;
        if (rl->key_tag) {
            u32 tk = rl->key_tag < 127u ? rl->key_tag : 127u;
            if (!(doc_tag_exact[tk >> 5] & (1u << (tk & 31u)))) continue;
        }
        if (rl->req_anc_tag[0]) {
            u32 t0 = rl->req_anc_tag[0];
            if (!(doc_tag_exact[t0 >> 5] & (1u << (t0 & 31u)))) continue;
            u32 t1 = rl->req_anc_tag[1];
            if (t1 && !(doc_tag_exact[t1 >> 5] & (1u << (t1 & 31u)))) continue;
        }
        if (rl->req_id_h[0] != 0xFFFFu) {
            u16 ih0 = rl->req_id_h[0], ih1 = rl->req_id_h[1], ih2 = rl->req_id_h[2];
            if (!(ls->doc_id_bits[ih0 >> 5] & (1u << (ih0 & 31u))) ||
                !(ls->doc_id_bits[ih1 >> 5] & (1u << (ih1 & 31u))) ||
                !(ls->doc_id_bits[ih2 >> 5] & (1u << (ih2 & 31u))))
                continue;
        }
        if (rl->req_attr_h[0] != 0xFFFFu) {
            u16 ah0 = rl->req_attr_h[0], ah1 = rl->req_attr_h[1];
            if (!(ls->doc_attr_bits[ah0 >> 5] & (1u << (ah0 & 31u))) ||
                !(ls->doc_attr_bits[ah1 >> 5] & (1u << (ah1 & 31u))))
                continue;
        }
        if (rl->req_cls_h[0] != 0xFFFFu) {
            u16 h0 = rl->req_cls_h[0], h1 = rl->req_cls_h[1];
            if (!(ls->doc_cls_bits[h0 >> 5] & (1u << (h0 & 31u))) ||
                !(ls->doc_cls_bits[h1 >> 5] & (1u << (h1 & 31u))))
                continue;
            if (rl->req_cls_h[2] != 0xFFFFu) {
                u16 h2 = rl->req_cls_h[2], h3 = rl->req_cls_h[3];
                if (!(ls->doc_cls_bits[h2 >> 5] & (1u << (h2 & 31u))) ||
                    !(ls->doc_cls_bits[h3 >> 5] & (1u << (h3 & 31u))))
                    continue;
            }
        }
        if (rl->req_flags & RF_HAS_ATTR)
            ls->any_attr_rules = 1;
        if (rl->req_id_hash16) {
            int b = rl->req_id_hash16 & 127;
            rl->next_bucket = ls->id_head[b];
            ls->id_head[b] = (s16)r;
        } else if (rl->first_cls_hash16) {
            int b = rl->first_cls_hash16 & 511;
            rl->next_bucket = ls->cls_ht[b];
            ls->cls_ht[b] = (s16)r;
        } else if (rl->key_tag) {
            int b = (rl->key_tag < TAG_COUNT) ? (int)rl->key_tag : (TAG_COUNT + 1);
            rl->next_bucket = ls->tag_head[b];
            ls->tag_head[b] = (s16)r;
        } else if (rl->req_anc_tag[0]) {
            u32 t0 = rl->req_anc_tag[0] < 127u ? rl->req_anc_tag[0] : 127u;
            int b = (rl->req_anc_tag[0] < TAG_COUNT) ? (int)rl->req_anc_tag[0] : (TAG_COUNT + 1);
            rl->next_bucket = ls->anc_tag_head[b];
            ls->anc_tag_head[b] = (s16)r;
            ls->anc_tag_mask[t0 >> 5] |= (1u << (t0 & 31u));
        } else if (rl->req_anc_bit[0] != 0xFFFFu) {
            u16 ab = rl->req_anc_bit[0] & 1023u;
            rl->next_bucket = ls->anc_bit_head[ab];
            ls->anc_bit_head[ab] = (s16)r;
            ls->anc_rules_mask[ab >> 5] |= (1u << (ab & 31u));
        } else if (rl->cls_bloom || rl->cls_any_bloom) {
            rl->next_bucket = ls->any_cls_head;
            ls->any_cls_head = (s16)r;
        } else {
            rl->next_bucket = ls->univ_head;
            ls->univ_head = (s16)r;
        }
    }
}

static int dom_node_has_exact_cls(const struct dom_doc *doc, int node, const char *want_c, int want_l)
{
    u32 coff = doc->nodes[node].class_off;
    if (!coff || want_l <= 0) return 0;
    const char *p = doc->str_pool + coff;
    while (*p) {
        while (*p && cl_isspace((u8)*p)) p++;
        if (!*p) break;
        const char *s = p;
        while (*p && !cl_isspace((u8)*p)) p++;
        if ((int)(p - s) == want_l && cl_memeq(s, want_c, want_l))
            return 1;
    }
    return 0;
}

static void match_bucket_chain(const struct layout_state *ls, const struct dom_doc *doc,
                               int idx, int cur_depth, s16 head, u16 want_cls_h16, u8 ntag_key, u16 nid_hash16, u8 has_attr,
                               u32 ncls_bloom, u32 nattr_bloom,
                               const char * const *cls_ptrs, const u8 *cls_lens, int ncls_raw,
                               u32 cur_anc_cls32, const u32 cur_anc_bits[32], const u32 cur_anc_tag[4],
                               u32 *matched, int *io_mcount)
{
    int mc = *io_mcount;
    for (int r = head; r >= 0; r = ls->rules[r].next_bucket) {
        const struct css_rule *rl = &ls->rules[r];
        if (want_cls_h16 && rl->first_cls_hash16 != want_cls_h16) continue;
        if (rl->key_tag && rl->key_tag != ntag_key) continue;
        if (rl->cls_bloom && (ncls_bloom & rl->cls_bloom) != rl->cls_bloom) continue;
        if (rl->anc_cls_bloom && (cur_anc_cls32 & rl->anc_cls_bloom) != rl->anc_cls_bloom) continue;
        if (rl->req_id_hash16 && rl->req_id_hash16 != nid_hash16) continue;
        if (rl->req_anc_bit[0] != 0xFFFFu) {
            u16 b0 = rl->req_anc_bit[0], b1 = rl->req_anc_bit[1];
            if (!(cur_anc_bits[b0 >> 5] & (1u << (b0 & 31u))) ||
                !(cur_anc_bits[b1 >> 5] & (1u << (b1 & 31u))))
                continue;
            u16 b2 = rl->req_anc_bit[2], b3 = rl->req_anc_bit[3];
            if (!(cur_anc_bits[b2 >> 5] & (1u << (b2 & 31u))) ||
                !(cur_anc_bits[b3 >> 5] & (1u << (b3 & 31u))))
                continue;
        }
        if (rl->req_anc_tag[0]) {
            u8 t0 = rl->req_anc_tag[0];
            if (!(cur_anc_tag[t0 >> 5] & (1u << (t0 & 31u)))) continue;
            u8 t1 = rl->req_anc_tag[1];
            if (t1 && !(cur_anc_tag[t1 >> 5] & (1u << (t1 & 31u)))) continue;
        }
        if ((rl->req_flags & RF_HAS_ATTR) && (!has_attr || (nattr_bloom & rl->req_attr_bloom) != rl->req_attr_bloom))
            continue;
        if (rl->cls_any_bloom && (ncls_bloom & rl->cls_any_bloom) == 0) continue;
        if (rl->anc_cls_any && (cur_anc_cls32 & rl->anc_cls_any) == 0) continue;

        int ok;
        u8 rf = rl->req_flags;
        if (rf & RF_EXACT_TAG) {
            ok = 1;
        } else if (rf & (RF_EXACT_CLASS | RF_ANC_TAG_EXACT | RF_ANC_CLS_EXACT)) {
            int subj_ok = 1;
            if (rf & RF_EXACT_CLASS) {
                const char *wc = ls->css_str + rl->sel_off + rl->pad_rule;
                int wl = (int)rl->sel_len - (int)rl->pad_rule;
                subj_ok = 0;
                for (int j = 0; j < ncls_raw; j++) {
                    if ((int)cls_lens[j] == wl && cl_memeq(cls_ptrs[j], wc, wl)) { subj_ok = 1; break; }
                }
                if (!subj_ok && ncls_raw >= 48)
                    subj_ok = dom_node_has_exact_cls(doc, idx, wc, wl);
            }
            if (!subj_ok) {
                ok = 0;
            } else if (rf & RF_ANC_CLS_EXACT) {
                const char *sel_s = ls->css_str + rl->sel_off;
                int al = 1;
                while (al < (int)rl->sel_len && !cl_isspace((u8)sel_s[al]) && sel_s[al] != '>') al++;
                const char *anc_c = sel_s + 1;
                int anc_l = al - 1;
                u32 abm = rl->anc_cls_bloom;
                if (rf & RF_DIRECT_PARENT) {
                    int par = doc->nodes[idx].parent;
                    ok = (par > 0 && (doc->nodes[par].cls_bloom & abm) == abm &&
                          dom_node_has_exact_cls(doc, par, anc_c, anc_l));
                } else if (cur_depth <= 63) {
                    ok = 0;
                    for (int d = 0; d < cur_depth; d++) {
                        int anc = ls->stk_open_node[d];
                        if ((doc->nodes[anc].cls_bloom & abm) == abm &&
                            dom_node_has_exact_cls(doc, anc, anc_c, anc_l)) {
                            ok = 1;
                            break;
                        }
                    }
                } else {
                    ok = dom_matches_rule_sel(doc, idx, ls->css_str + rl->sel_off, rl->sel_len, 0);
                }
            } else if ((rf & (RF_ANC_TAG_EXACT | RF_DIRECT_PARENT)) == (RF_ANC_TAG_EXACT | RF_DIRECT_PARENT)) {
                int par = doc->nodes[idx].parent;
                ok = (par > 0 && doc->nodes[par].tag == rl->req_anc_tag[0]);
            } else {
                ok = 1;
            }
        } else {
            ok = dom_matches_rule_sel(doc, idx, ls->css_str + rl->sel_off, rl->sel_len, (rf & RF_SIMPLE) != 0);
        }
        if (ok && mc < 192)
            matched[mc++] = ((u32)rl->specificity << 16) | (u32)r;
    }
    *io_mcount = mc;
}

static void compute_one_element_style(struct layout_state *ls, const struct dom_doc *doc,
                                      u32 idx, int cur_depth, int reader_mode,
                                      u32 cur_anc_cls32, const u32 cur_anc_bits[32], const u32 cur_anc_tag[4],
                                      s16 in_tbl_pad, u8 in_tbl_bdr, s16 *out_tbl_pad, u8 *out_tbl_bdr,
                                      u32 *out_ncls_bloom, u32 out_cls_h32[48], int *out_ncls_h32, u32 *out_id_h32)
{
    *out_ncls_bloom = 0;
    *out_ncls_h32 = 0;
    *out_id_h32 = 0;
    *out_tbl_pad = in_tbl_pad;
    *out_tbl_bdr = in_tbl_bdr;
    const struct dom_node *n = &doc->nodes[idx];
    struct computed_style *cs = &ls->styles[idx];
    cl_memset(cs, 0, sizeof(*cs));
    if (n->type != DOM_ELEMENT) return;

    const struct computed_style *pcs = (n->parent >= 0) ? &ls->styles[n->parent] : &ls->styles[0];

    /* Inherited CSS properties */
    cs->color          = pcs->color;
    cs->font_size      = pcs->font_size;
    cs->line_height_px = pcs->line_height_px;
    cs->text_align     = pcs->text_align;
    cs->white_space    = pcs->white_space;
    cs->text_transform = (u8)(pcs->text_transform & (TT_MASK | TT_HIDE_TEXT));
    cs->flags          = (u8)(pcs->flags & (CS_BOLD | CS_ITALIC | CS_UNDERLINE | CS_STRIKE | CS_MONO | CS_HIDDEN_VIS));
    cs->ext_flags      = (u8)(pcs->ext_flags & (CSX_SUP | CSX_SUB));
    cs->float_clear    = (u8)(pcs->float_clear & FC_LIST_NONE);
    cs->max_width.kind = LEN_NONE;
    cs->max_height.kind = LEN_NONE;

    /* User-Agent Default Stylesheet */
        switch (n->tag) {
        case TAG_HEAD: case TAG_TITLE: case TAG_STYLE: case TAG_SCRIPT:
        case TAG_META: case TAG_LINK: case TAG_BASE: case TAG_NOSCRIPT:
        case TAG_TEMPLATE: case TAG_COL: case TAG_COLGROUP:
            cs->display = DISP_NONE;
            break;
        case TAG_HTML:
            cs->display = DISP_BLOCK;
            break;
        case TAG_BODY:
            cs->display = DISP_BLOCK;
            cs->pt = cs->pb = 12;
            cs->pl = cs->pr = 16;
            break;
        case TAG_DIV: case TAG_MAIN: case TAG_HEADER: case TAG_FOOTER:
        case TAG_NAV: case TAG_SECTION: case TAG_ARTICLE: case TAG_ASIDE:
        case TAG_FORM: case TAG_FIELDSET: case TAG_DETAILS: case TAG_SUMMARY:
        case TAG_FIGURE: case TAG_FIGCAPTION: case TAG_DL: case TAG_DT:
            cs->display = DISP_BLOCK;
            if (n->tag == TAG_FIELDSET) {
                cs->bt = cs->br = cs->bb = cs->bl = 1;
                cs->border_color = CSS_RGB(209, 213, 219);
                cs->pt = cs->pb = 8; cs->pl = cs->pr = 12;
                cs->mt = cs->mb = 8;
            }
            if (n->tag == TAG_DT || n->tag == TAG_SUMMARY) cs->flags |= CS_BOLD;
            break;
        case TAG_CENTER:
            cs->display = DISP_BLOCK;
            cs->text_align = ALIGN_CENTER;
            break;
        case TAG_P:
            cs->display = DISP_BLOCK;
            cs->mt = 8; cs->mb = 10;
            break;
        case TAG_H1:
            cs->display = DISP_BLOCK; cs->font_size = 28; cs->line_height_px = 0; cs->flags |= CS_BOLD; cs->mt = 14; cs->mb = 10;
            break;
        case TAG_H2:
            cs->display = DISP_BLOCK; cs->font_size = 22; cs->line_height_px = 0; cs->flags |= CS_BOLD; cs->mt = 12; cs->mb = 8;
            break;
        case TAG_H3:
            cs->display = DISP_BLOCK; cs->font_size = 19; cs->line_height_px = 0; cs->flags |= CS_BOLD; cs->mt = 10; cs->mb = 6;
            break;
        case TAG_H4:
            cs->display = DISP_BLOCK; cs->font_size = 16; cs->line_height_px = 0; cs->flags |= CS_BOLD; cs->mt = 8; cs->mb = 6;
            break;
        case TAG_H5:
            cs->display = DISP_BLOCK; cs->font_size = 14; cs->line_height_px = 0; cs->flags |= CS_BOLD; cs->mt = 6; cs->mb = 4;
            break;
        case TAG_H6:
            cs->display = DISP_BLOCK; cs->font_size = 13; cs->line_height_px = 0; cs->flags |= CS_BOLD; cs->mt = 6; cs->mb = 4;
            break;
        case TAG_UL: case TAG_OL: {
            int in_nav = 0;
            for (int anc = n->parent; anc > 0; anc = doc->nodes[anc].parent) {
                if (doc->nodes[anc].tag == TAG_NAV) { in_nav = 1; break; }
            }
            if (in_nav && n->tag == TAG_UL) {
                cs->display = DISP_FLEX; cs->flex_wrap = 1; cs->gap_x = 14; cs->gap_y = 6;
                cs->mt = 4; cs->mb = 4; cs->pl = 0;
            } else {
                cs->display = DISP_BLOCK; cs->mt = 6; cs->mb = 8; cs->pl = 26;
            }
            break;
        }
        case TAG_LI: {
            int in_nav = 0;
            for (int anc = n->parent; anc > 0; anc = doc->nodes[anc].parent) {
                if (doc->nodes[anc].tag == TAG_NAV) { in_nav = 1; break; }
            }
            cs->display = in_nav ? DISP_BLOCK : DISP_LIST_ITEM;
            cs->mt = 2; cs->mb = 3;
            break;
        }
        case TAG_DD:
            cs->display = DISP_BLOCK; cs->ml = 24; cs->mb = 6;
            break;
        case TAG_BLOCKQUOTE:
            cs->display = DISP_BLOCK;
            cs->mt = 8; cs->mb = 10; cs->ml = 12; cs->pl = 14; cs->pt = 4; cs->pb = 4;
            cs->bl = 3; cs->border_color = CSS_RGB(148, 163, 184);
            cs->color = (rgb555_luma(ls->page_bg) < 96) ? CSS_RGB(203, 213, 225) : CSS_RGB(55, 65, 81);
            break;
        case TAG_PRE:
            cs->display = DISP_BLOCK;
            cs->white_space = WS_PRE;
            cs->flags |= CS_MONO;
            cs->font_size = 14;
            cs->line_height_px = 21;
            cs->bg_color = (rgb555_luma(ls->page_bg) < 96) ? CSS_RGB(24, 28, 36) : CSS_RGB(243, 244, 246);
            cs->bt = cs->br = cs->bb = cs->bl = 1;
            cs->border_color = (rgb555_luma(ls->page_bg) < 96) ? CSS_RGB(51, 65, 85) : CSS_RGB(229, 231, 235);
            cs->border_radius = 6;
            cs->pt = cs->pb = 8; cs->pl = cs->pr = 10;
            cs->mt = 8; cs->mb = 10;
            break;
        case TAG_CODE: case TAG_KBD: case TAG_SAMP:
            cs->display = DISP_INLINE;
            cs->flags |= CS_MONO;
            if (n->parent >= 0 && doc->nodes[n->parent].tag != TAG_PRE) {
                cs->font_size = (u8)(pcs->font_size > 13 ? pcs->font_size - 1 : pcs->font_size);
                cs->bg_color = (rgb555_luma(ls->page_bg) < 96) ? CSS_RGB(30, 41, 59) : CSS_RGB(241, 245, 249);
            }
            break;
        case TAG_HR:
            cs->display = DISP_BLOCK;
            cs->mt = 10; cs->mb = 10;
            cs->bt = 1; cs->border_color = CSS_RGB(209, 213, 219);
            break;
        case TAG_A:
            cs->display = DISP_INLINE;
            if (dom_attr_has(doc, (int)idx, "href")) {
                if (rgb555_luma(ls->page_bg) < 96)
                    cs->color = (n->pseudo & DOM_PS_VISITED) ? CSS_RGB(192, 132, 252) : CSS_RGB(96, 165, 250);
                else
                    cs->color = (n->pseudo & DOM_PS_VISITED) ? CSS_RGB(107, 33, 168) : CSS_RGB(26, 95, 180);
                cs->flags |= CS_UNDERLINE;
            }
            break;
        case TAG_B: case TAG_STRONG:
            cs->display = DISP_INLINE; cs->flags |= CS_BOLD; break;
        case TAG_I: case TAG_EM: case TAG_CITE: case TAG_Q:
            cs->display = DISP_INLINE; cs->flags |= CS_ITALIC; break;
        case TAG_U: case TAG_INS:
            cs->display = DISP_INLINE; cs->flags |= CS_UNDERLINE; break;
        case TAG_S: case TAG_DEL:
            cs->display = DISP_INLINE; cs->flags |= CS_STRIKE; break;
        case TAG_SMALL: case TAG_SUB: case TAG_SUP:
            cs->display = DISP_INLINE;
            cs->font_size = (u8)((n->tag == TAG_SUP || n->tag == TAG_SUB)
                                 ? 11
                                 : (pcs->font_size > 12 ? (pcs->font_size * 84) / 100 : 11));
            if (n->tag == TAG_SUP) cs->ext_flags |= CSX_SUP;
            else if (n->tag == TAG_SUB) cs->ext_flags |= CSX_SUB;
            break;
        case TAG_BIG:
            cs->display = DISP_INLINE;
            cs->font_size = (u8)(pcs->font_size + 3);
            break;
        case TAG_MARK:
            cs->display = DISP_INLINE;
            cs->bg_color = CSS_RGB(254, 240, 138);
            cs->color = CSS_RGB(17, 24, 39);
            break;
        case TAG_TABLE:
            cs->display = DISP_TABLE; cs->text_align = ALIGN_LEFT; cs->mt = 6; cs->mb = 8; break;
        case TAG_THEAD: case TAG_TBODY: case TAG_TFOOT:
            cs->display = DISP_TABLE_ROW_GROUP; break;
        case TAG_TR:
            cs->display = DISP_TABLE_ROW; break;
        case TAG_TH:
            cs->display = DISP_TABLE_CELL; cs->text_align = ALIGN_CENTER; cs->flags |= CS_BOLD;
            cs->pt = cs->pb = 5; cs->pl = cs->pr = 8;
            break;
        case TAG_TD:
            cs->display = DISP_TABLE_CELL;
            cs->pt = cs->pb = 4; cs->pl = cs->pr = 6;
            break;
        case TAG_CAPTION:
            cs->display = DISP_BLOCK; cs->text_align = ALIGN_CENTER; cs->flags |= CS_BOLD; break;
        case TAG_IMG: case TAG_SVG: case TAG_CANVAS:
            cs->display = DISP_INLINE_BLOCK;
            cs->max_width.kind = LEN_PCT;
            cs->max_width.val = 1000; /* max-width: 100% by default so giant images fit viewport */
            break;
        case TAG_BUTTON: {
            int in_chrome = 0;
            for (int anc = n->parent; anc > 0; anc = doc->nodes[anc].parent) {
                u8 atg = doc->nodes[anc].tag;
                if (atg == TAG_NAV || atg == TAG_HEADER) { in_chrome = 1; break; }
            }
            cs->display = DISP_INLINE_BLOCK;
            if (in_chrome) {
                cs->bg_color = CSS_COLOR_NONE;
                cs->color = pcs->color;
                cs->pt = cs->pb = 4; cs->pl = cs->pr = 8;
            } else {
                cs->bg_color = CSS_RGB(241, 245, 249);
                cs->color = CSS_RGB(15, 23, 42);
                cs->bt = cs->br = cs->bb = cs->bl = 1;
                cs->border_color = CSS_RGB(148, 163, 184);
                cs->border_radius = 5;
                cs->pt = cs->pb = 5; cs->pl = cs->pr = 12;
            }
            cs->flags |= CS_BORDER_BOX;
            break;
        }
        case TAG_INPUT: {
            const char *tp = dom_attr_get(doc, (int)idx, "type");
            if (tp && cl_strcasecmp(tp, "hidden") == 0) {
                cs->display = DISP_NONE;
            } else if (tp && (cl_strcasecmp(tp, "submit") == 0 || cl_strcasecmp(tp, "button") == 0 || cl_strcasecmp(tp, "reset") == 0)) {
                cs->display = DISP_INLINE_BLOCK;
                cs->bg_color = CSS_RGB(37, 99, 235);
                cs->color = CSS_RGB(255, 255, 255);
                cs->bt = cs->br = cs->bb = cs->bl = 1;
                cs->border_color = CSS_RGB(29, 78, 216);
                cs->border_radius = 5;
                cs->pt = cs->pb = 5; cs->pl = cs->pr = 12;
                cs->flags |= CS_BOLD | CS_BORDER_BOX;
            } else if (tp && (cl_strcasecmp(tp, "checkbox") == 0 || cl_strcasecmp(tp, "radio") == 0)) {
                cs->display = DISP_INLINE_BLOCK;
                cs->width.kind = LEN_PX; cs->width.val = 16;
                cs->height.kind = LEN_PX; cs->height.val = 16;
                cs->mr = 4;
            } else {
                cs->display = DISP_INLINE_BLOCK;
                cs->bg_color = CSS_RGB(255, 255, 255);
                cs->color = CSS_RGB(17, 24, 39);
                cs->bt = cs->br = cs->bb = cs->bl = 1;
                cs->border_color = CSS_RGB(156, 163, 175);
                cs->border_radius = 4;
                cs->pt = cs->pb = 5; cs->pl = cs->pr = 8;
                cs->width.kind = LEN_PX; cs->width.val = 210;
                cs->flags |= CS_BORDER_BOX;
            }
            break;
        }
        case TAG_TEXTAREA:
            cs->display = DISP_INLINE_BLOCK;
            cs->bg_color = CSS_RGB(255, 255, 255);
            cs->color = CSS_RGB(17, 24, 39);
            cs->bt = cs->br = cs->bb = cs->bl = 1;
            cs->border_color = CSS_RGB(156, 163, 175);
            cs->border_radius = 4;
            cs->pt = cs->pb = 6; cs->pl = cs->pr = 8;
            cs->width.kind = LEN_PX; cs->width.val = 320;
            cs->height.kind = LEN_PX; cs->height.val = 76;
            cs->flags |= CS_BORDER_BOX;
            break;
        case TAG_SELECT:
            cs->display = DISP_INLINE_BLOCK;
            cs->bg_color = css_surface_rgb(248, 250, 252);
            cs->color = CSS_RGB(17, 24, 39);
            cs->bt = cs->br = cs->bb = cs->bl = 1;
            cs->border_color = CSS_RGB(156, 163, 175);
            cs->border_radius = 4;
            cs->pt = cs->pb = 5; cs->pl = 8; cs->pr = 22;
            cs->flags |= CS_BORDER_BOX;
            break;
        case TAG_OPTION: case TAG_OPTGROUP: case TAG_SOURCE:
            cs->display = DISP_NONE;
            break;
        default: {
            /* Closed <dialog> and custom tooltip popups (<tool-tip>, <primer-tooltip>) are hidden by default */
            const char *tname = dom_tag_name(doc, (int)idx);
            if ((n->tag_name_len == 6 && cl_strcasecmp(tname, "dialog") == 0 && !(n->flags & DOM_F_OPEN)) ||
                (n->tag_name_len == 8 && cl_strcasecmp(tname, "tool-tip") == 0) ||
                (n->tag_name_len == 14 && cl_strcasecmp(tname, "primer-tooltip") == 0))
                cs->display = DISP_NONE;
            else
                cs->display = DISP_INLINE;
            break;
        }
        }

        if (n->flags & DOM_F_HIDDEN) {
            cs->display = DISP_NONE;
            return;
        }

        /* Single-pass HTML attribute extraction + optional attribute-name Bloom filter */
        const char *at_role = 0, *at_bg = 0, *at_col = 0, *at_sz = 0, *at_al = 0;
        const char *at_w = 0, *at_h = 0, *at_bdr = 0, *at_cpad = 0, *at_typeof = 0;
        u32 nattr_bloom = 0;
        if (n->first_attr >= 0) {
            int want_abm = (!reader_mode && ls->any_attr_rules);
            for (s32 ai = n->first_attr; ai >= 0; ai = doc->attrs[ai].next_attr) {
                const char *an = doc->str_pool + doc->attrs[ai].name_off;
                const char *av = doc->str_pool + doc->attrs[ai].val_off;
                int alen = cl_strlen(an);
                if (want_abm)
                    nattr_bloom |= calc_cls_token_bloom(an, alen);
                switch (cl_tolower((u8)an[0])) {
                case 'a': if (alen == 5 && cl_memcasecmp_eq(an, 5, "align")) at_al = av; break;
                case 'b':
                    if (alen == 7 && cl_memcasecmp_eq(an, 7, "bgcolor")) at_bg = av;
                    else if (alen == 6 && cl_memcasecmp_eq(an, 6, "border")) at_bdr = av;
                    break;
                case 'c':
                    if (alen == 5 && cl_memcasecmp_eq(an, 5, "color") && n->tag == TAG_FONT) at_col = av;
                    else if (alen == 11 && cl_memcasecmp_eq(an, 11, "cellpadding") && n->tag == TAG_TABLE) at_cpad = av;
                    break;
                case 'h': if (alen == 6 && cl_memcasecmp_eq(an, 6, "height")) at_h = av; break;
                case 'r': if (alen == 4 && cl_memcasecmp_eq(an, 4, "role")) at_role = av; break;
                case 's': if (alen == 4 && cl_memcasecmp_eq(an, 4, "size")) at_sz = av; break;
                case 't':
                    if (alen == 4 && cl_memcasecmp_eq(an, 4, "text") && n->tag == TAG_BODY) at_col = av;
                    else if (alen == 6 && cl_memcasecmp_eq(an, 6, "typeof") && n->tag == TAG_FIGURE) at_typeof = av;
                    break;
                case 'w': if (alen == 5 && cl_memcasecmp_eq(an, 5, "width")) at_w = av; break;
                default: break;
                }
            }
            if (at_role && cl_strcasecmp(at_role, "tooltip") == 0) {
                cs->display = DISP_NONE;
                return;
            }
        }
        /* Closed <details> hides children except <summary> */
        if (n->parent >= 0 && doc->nodes[n->parent].tag == TAG_DETAILS &&
            !(doc->nodes[n->parent].flags & DOM_F_OPEN) && n->tag != TAG_SUMMARY) {
            cs->display = DISP_NONE;
            return;
        }
        /* Collapsed ARIA disclosure panel (`<button aria-expanded="false" aria-controls="X">`) */
        if (is_aria_collapsed_panel(doc, (int)idx)) {
            cs->display = DISP_NONE;
            return;
        }
        /* Hide common fixed cookie/GDPR modal overlays and un-openable JS language dropdown */
        const char *nid_str = n->id_off ? dom_str(doc, n->id_off) : 0;
        u16 nid_hash16 = 0;
        if (nid_str && nid_str[0]) {
            if (cl_strcasecmp(nid_str, "onetrust-consent-sdk") == 0 ||
                cl_strcasecmp(nid_str, "CybotCookiebotDialog") == 0 ||
                cl_strcasecmp(nid_str, "cookie-banner") == 0 ||
                cl_strcasecmp(nid_str, "p-lang-btn") == 0) {
                cs->display = DISP_NONE;
                return;
            }
            u32 ih32 = calc_cls_hash32(nid_str, cl_strlen(nid_str));
            *out_id_h32 = ih32 ^ 0x9E3779B9u;
            nid_hash16 = (u16)(((ih32 ^ (ih32 >> 16)) & 0xFFFFu) | 1u);
        }

        /* Single-pass class Bloom + exact 16-bit token hashes + classification */
        u32 ncls_bloom = n->cls_bloom;
        u32 cls_flags = 0;
        u16 tok_h16[48];
        const char *cls_ptrs[48];
        u8 cls_lens[48];
        int ntok = 0, ncls_raw = 0;
        if (n->class_off) {
            const char *cp = doc->str_pool + n->class_off;
            while (*cp) {
                while (*cp && cl_isspace((u8)*cp)) cp++;
                if (!*cp) break;
                const char *cs_tok = cp;
                while (*cp && !cl_isspace((u8)*cp)) cp++;
                int tlen = (int)(cp - cs_tok);
                cls_flags |= classify_cls_token(cs_tok, tlen, ls->vp_w);
                u32 ch32 = calc_cls_hash32(cs_tok, tlen);
                if (ncls_raw < 48) {
                    cls_ptrs[ncls_raw] = cs_tok;
                    cls_lens[ncls_raw] = (u8)(tlen > 255 ? 255 : tlen);
                    out_cls_h32[ncls_raw] = ch32;
                    ncls_raw++;
                }
                if (ntok < 48) {
                    u16 th16 = (u16)(((ch32 ^ (ch32 >> 16)) & 0xFFFFu) | 1u);
                    int dup = 0;
                    for (int k = 0; k < ntok; k++) {
                        if (tok_h16[k] == th16) { dup = 1; break; }
                    }
                    if (!dup) tok_h16[ntok++] = th16;
                }
            }
        }
        *out_ncls_h32 = ncls_raw;
        *out_ncls_bloom = ncls_bloom;
        if (cls_flags) {
            if ((cls_flags & CLS_HIDE_NOW) || ((cls_flags & CLS_MODAL) && !(cls_flags & CLS_SHOW))) {
                cs->display = DISP_NONE;
                return;
            }
            /* Set initial display:none for `.d-none` / `.hidden` WITHOUT skipping CSS cascade,
               so responsive overrides like `.d-sm-block`, `.d-md-flex`, `.md:block` work accurately! */
            if (cls_flags & CLS_D_NONE) {
                cs->display = DISP_NONE;
            }
            if (cls_flags & CLS_VEC_DD) {
                int psib = n->prev_sib;
                int open_dd = 0;
                while (psib >= 0) {
                    if (doc->nodes[psib].type == DOM_ELEMENT && doc->nodes[psib].tag == TAG_INPUT &&
                        (doc->nodes[psib].flags & DOM_F_CHECKED)) {
                        open_dd = 1;
                        break;
                    }
                    psib = doc->nodes[psib].prev_sib;
                }
                if (!open_dd) {
                    cs->display = DISP_NONE;
                    return;
                }
            }
            if (cls_flags & CLS_TOPIC_TAG) {
                cs->display = DISP_INLINE_BLOCK;
                cs->mr = 6; cs->mb = 4;
                cs->pl = 8; cs->pr = 8; cs->pt = 2; cs->pb = 2;
                cs->bg_color = (rgb555_luma(ls->page_bg) < 96) ? CSS_RGB(30, 58, 138) : CSS_RGB(221, 244, 255);
                cs->border_radius = 10;
                cs->flags &= (u8)~CS_UNDERLINE;
            }
        }

        /* Reader mode hides chrome/nav/aside/footer/header/form clutter cleanly */
        if (reader_mode) {
            if (n->tag == TAG_NAV || n->tag == TAG_ASIDE || n->tag == TAG_FOOTER ||
                n->tag == TAG_FORM || (n->tag == TAG_HEADER && n->parent == doc->body_node) ||
                (cls_flags & CLS_READER_HIDE)) {
                cs->display = DISP_NONE;
                return;
            }
            if (n->tag == TAG_BODY) {
                cs->bg_color = CSS_RGB(252, 251, 248);
                cs->color = CSS_RGB(30, 41, 59);
                cs->max_width.kind = LEN_PX; cs->max_width.val = 840;
                cs->margin_auto = 3;
                cs->font_size = 18;
                cs->line_height_px = 28;
                cs->pt = 24; cs->pb = 40;
            } else if ((cls_flags & CLS_INFOBOX) && !(cls_flags & CLS_INFOBOX_SUB)) {
                cs->bg_color = CSS_RGB(245, 244, 239);
                cs->bt = cs->br = cs->bb = cs->bl = 1;
                cs->border_color = CSS_RGB(196, 194, 186);
                cs->font_size = 14;
                cs->line_height_px = 20;
                cs->width.kind = LEN_PX; cs->width.val = 276;
                cs->ml = 18; cs->mb = 12;
                if (ls->vp_w >= 840) cs->float_clear = 2u | (2u << 2);
            } else if (cls_flags & CLS_WIKITABLE) {
                cs->bg_color = CSS_RGB(248, 247, 243);
                cs->bt = cs->br = cs->bb = cs->bl = 1;
                cs->border_color = CSS_RGB(196, 194, 186);
                cs->font_size = 15;
            } else if ((n->tag == TAG_TD || n->tag == TAG_TH) && n->parent > 0) {
                cs->bt = cs->br = cs->bb = cs->bl = 1;
                cs->border_color = CSS_RGB(214, 212, 204);
                if (n->tag == TAG_TH) cs->bg_color = CSS_RGB(238, 236, 229);
            } else if ((cls_flags & CLS_MW_HEADING2) || (nid_str && cl_strcasecmp(nid_str, "firstHeading") == 0)) {
                cs->bb = 1;
                cs->border_color = CSS_RGB(196, 194, 186);
                cs->pb = 4;
            } else if (n->tag == TAG_A && (pcs->ext_flags & CSX_SUP)) {
                cs->flags &= (u8)~CS_UNDERLINE;
            } else if (n->tag == TAG_FIGURE) {
                cs->bt = cs->br = cs->bb = cs->bl = 1;
                cs->border_color = CSS_RGB(203, 201, 193);
                cs->bg_color = CSS_RGB(246, 245, 240);
                cs->pt = cs->pl = cs->pr = 4; cs->pb = 6;
                cs->ml = 18; cs->mb = 12;
                if (ls->vp_w >= 840) cs->float_clear = 2u | (2u << 2);
            }
            return;
        }

        /* HTML presentational attributes (extracted in single pass above) */
        if (n->tag == TAG_TABLE) {
            *out_tbl_pad = -1;
            *out_tbl_bdr = 0;
        }
        if (n->first_attr >= 0) {
            if (at_bg) {
                u16 c = css_parse_color_ex(at_bg, cl_strlen(at_bg), cs->color, ls->page_bg, 0);
                if (c != CSS_COLOR_NONE) cs->bg_color = c;
            }
            if (n->tag == TAG_FONT || n->tag == TAG_BODY) {
                if (at_col) {
                    u16 c = css_parse_color_ex(at_col, cl_strlen(at_col), cs->color, ls->page_bg, 0);
                    if (c != CSS_COLOR_NONE) cs->color = c;
                }
                if (n->tag == TAG_FONT && at_sz && at_sz[0]) {
                    static const u8 html_font_px[8] = {12, 11, 13, 16, 18, 24, 30, 36};
                    int fv = 3;
                    if (at_sz[0] == '+' || at_sz[0] == '-') fv = 3 + (at_sz[0] == '+' ? (at_sz[1] - '0') : -(at_sz[1] - '0'));
                    else if (cl_isdigit((u8)at_sz[0])) fv = at_sz[0] - '0';
                    if (fv < 1) fv = 1;
                    if (fv > 7) fv = 7;
                    cs->font_size = html_font_px[fv];
                }
            }
            if (at_al) {
                if (cl_strcasecmp(at_al, "center") == 0 || cl_strcasecmp(at_al, "middle") == 0) {
                    if (n->tag == TAG_TABLE) cs->margin_auto = 3;
                    else cs->text_align = ALIGN_CENTER;
                } else if (cl_strcasecmp(at_al, "right") == 0) {
                    cs->text_align = ALIGN_RIGHT;
                } else if (cl_strcasecmp(at_al, "left") == 0) {
                    cs->text_align = ALIGN_LEFT;
                }
            }
            if (n->tag == TAG_TABLE || n->tag == TAG_TD || n->tag == TAG_TH ||
                n->tag == TAG_IMG || n->tag == TAG_SVG || n->tag == TAG_CANVAS) {
                if (at_w && at_w[0]) {
                    cs->width = parse_css_length(at_w, cl_strlen(at_w), cs->font_size, ls->vp_w, ls->vp_h, 0);
                    if (n->tag == TAG_IMG || n->tag == TAG_SVG)
                        cs->float_clear |= FC_HTML_W;
                }
                if (at_h && at_h[0])
                    cs->height = parse_css_length(at_h, cl_strlen(at_h), cs->font_size, ls->vp_w, ls->vp_h, 0);
            }
            if (n->tag == TAG_INPUT && at_sz && cl_isdigit((u8)at_sz[0])) {
                int chars = 0;
                for (int k = 0; cl_isdigit((u8)at_sz[k]) && chars < 200; k++) chars = chars * 10 + (at_sz[k] - '0');
                if (chars > 0) {
                    cs->width.kind = LEN_PX;
                    cs->width.val = (s16)(chars * 9 + 18);
                }
            }
            if (n->tag == TAG_TABLE) {
                if (at_cpad && at_cpad[0]) {
                    int pad = 0;
                    for (int k = 0; cl_isdigit((u8)at_cpad[k]) && pad < 64; k++) pad = pad * 10 + (at_cpad[k] - '0');
                    *out_tbl_pad = (s16)pad;
                }
                if (at_bdr && at_bdr[0] && at_bdr[0] != '0') {
                    cs->bt = cs->br = cs->bb = cs->bl = 1;
                    cs->border_color = CSS_RGB(180, 188, 198);
                    *out_tbl_bdr = 1;
                }
            }
        }
        /* Propagate nearest enclosing <table> border/cellpadding in O(1) */
        if (n->tag == TAG_TD || n->tag == TAG_TH) {
            if (in_tbl_pad >= 0)
                cs->pt = cs->pb = cs->pl = cs->pr = (s16)in_tbl_pad;
            if (in_tbl_bdr) {
                cs->bt = cs->br = cs->bb = cs->bl = 1;
                cs->border_color = CSS_RGB(203, 213, 225);
            }
        }

        /* Match CSS rules via disjoint tag / id / class-bloom / ancestor-bloom bucket index */
#ifndef WEB_HOST
        if ((idx & 63u) == 0) {
            if (g_paint_poll) g_paint_poll();
            else (void)now_ms();
        }
#endif
        u8 ntag_key = n->tag ? n->tag : 0xFEu;
        u8 has_attr = (n->first_attr >= 0) ? 1u : 0u;
        int tag_b = (ntag_key < TAG_COUNT) ? (int)ntag_key : (TAG_COUNT + 1);

        u32 matched[192];
        int mcount = 0;
        match_bucket_chain(ls, doc, (int)idx, cur_depth, ls->univ_head, 0, ntag_key, nid_hash16, has_attr,
                           ncls_bloom, nattr_bloom, cls_ptrs, cls_lens, ncls_raw,
                           cur_anc_cls32, cur_anc_bits, cur_anc_tag, matched, &mcount);
        if (ncls_bloom)
            match_bucket_chain(ls, doc, (int)idx, cur_depth, ls->any_cls_head, 0, ntag_key, nid_hash16, has_attr,
                               ncls_bloom, nattr_bloom, cls_ptrs, cls_lens, ncls_raw,
                               cur_anc_cls32, cur_anc_bits, cur_anc_tag, matched, &mcount);
        match_bucket_chain(ls, doc, (int)idx, cur_depth, ls->tag_head[tag_b], 0, ntag_key, nid_hash16, has_attr,
                           ncls_bloom, nattr_bloom, cls_ptrs, cls_lens, ncls_raw,
                           cur_anc_cls32, cur_anc_bits, cur_anc_tag, matched, &mcount);
        if (nid_hash16)
            match_bucket_chain(ls, doc, (int)idx, cur_depth, ls->id_head[nid_hash16 & 127], 0, ntag_key, nid_hash16, has_attr,
                               ncls_bloom, nattr_bloom, cls_ptrs, cls_lens, ncls_raw,
                               cur_anc_cls32, cur_anc_bits, cur_anc_tag, matched, &mcount);
        for (int k = 0; k < ntok; k++) {
            u16 th16 = tok_h16[k];
            match_bucket_chain(ls, doc, (int)idx, cur_depth, ls->cls_ht[th16 & 511], th16, ntag_key, nid_hash16, has_attr,
                               ncls_bloom, nattr_bloom, cls_ptrs, cls_lens, ncls_raw,
                               cur_anc_cls32, cur_anc_bits, cur_anc_tag, matched, &mcount);
        }
        for (int tw = 0; tw < 4; tw++) {
            u32 atw = cur_anc_tag[tw] & ls->anc_tag_mask[tw];
            while (atw) {
                int bit = cl_ctz32(atw);
                atw &= atw - 1u;
                int atg = (tw << 5) | bit;
                int ab = (atg < TAG_COUNT) ? atg : (TAG_COUNT + 1);
                match_bucket_chain(ls, doc, (int)idx, cur_depth, ls->anc_tag_head[ab], 0, ntag_key, nid_hash16, has_attr,
                                   ncls_bloom, nattr_bloom, cls_ptrs, cls_lens, ncls_raw,
                                   cur_anc_cls32, cur_anc_bits, cur_anc_tag, matched, &mcount);
            }
        }
        for (int aw = 0; aw < 32; aw++) {
            u32 active = cur_anc_bits[aw] & ls->anc_rules_mask[aw];
            while (active) {
                int bit = cl_ctz32(active);
                active &= active - 1u;
                match_bucket_chain(ls, doc, (int)idx, cur_depth, ls->anc_bit_head[(aw << 5) | bit], 0, ntag_key, nid_hash16, has_attr,
                                   ncls_bloom, nattr_bloom, cls_ptrs, cls_lens, ncls_raw,
                                   cur_anc_cls32, cur_anc_bits, cur_anc_tag, matched, &mcount);
            }
        }

        /* Insertion sort by (specificity << 16) | rule_idx (exact CSS cascade + source-order tie-break) */
        for (int a = 1; a < mcount; a++) {
            u32 key = matched[a];
            int b = a - 1;
            while (b >= 0 && matched[b] > key) {
                matched[b + 1] = matched[b];
                b--;
            }
            matched[b + 1] = key;
        }

        /* Pass 1: normal rule declarations */
        for (int m = 0; m < mcount; m++) {
            const struct css_rule *rl = &ls->rules[matched[m] & 0xFFFFu];
            for (int d = 0; d < rl->decl_count; d++) {
                const struct css_decl *dc = &ls->decls[rl->decl_start + d];
                if (!(dc->flags & DECL_IMPORTANT))
                    apply_declaration_id(ls, cs, pcs->font_size, dc->prop_id,
                                         ls->css_str + dc->val_off, dc->val_len,
                                         (dc->flags & DECL_HAS_VAR) != 0);
            }
        }

        /* Inline style="..." attribute */
        int inline_disp_none = 0;
        if (n->style_off) {
            const char *ist = dom_str(doc, n->style_off);
            int ilen = cl_strlen(ist);
            int i = 0;
            while (i < ilen) {
                while (i < ilen && (cl_isspace((u8)ist[i]) || ist[i] == ';')) i++;
                int ps = i;
                while (i < ilen && ist[i] != ':' && ist[i] != ';') i++;
                if (i >= ilen || ist[i] == ';') { i++; continue; }
                int pe = i++;
                while (pe > ps && cl_isspace((u8)ist[pe - 1])) pe--;
                int vs = i, paren = 0;
                while (i < ilen && (paren > 0 || ist[i] != ';')) {
                    if (ist[i] == '(') paren++;
                    else if (ist[i] == ')' && paren > 0) paren--;
                    i++;
                }
                int ve = i;
                while (vs < ve && cl_isspace((u8)ist[vs])) vs++;
                while (ve > vs && cl_isspace((u8)ist[ve - 1])) ve--;
                if (ve - vs >= 10 && cl_strncasecmp(ist + ve - 10, "!important", 10) == 0) {
                    ve -= 10;
                    while (ve > vs && cl_isspace((u8)ist[ve - 1])) ve--;
                }
                if (pe > ps && ve > vs) {
                    apply_declaration(ls, cs, pcs->font_size, ist + ps, pe - ps, ist + vs, ve - vs);
                    if (cl_memcasecmp_eq(ist + ps, pe - ps, "display") && cl_memcasecmp_eq(ist + vs, ve - vs, "none"))
                        inline_disp_none = 1;
                }
            }
        }

        /* Pass 2: !important rule declarations */
        for (int m = 0; m < mcount; m++) {
            const struct css_rule *rl = &ls->rules[matched[m] & 0xFFFFu];
            for (int d = 0; d < rl->decl_count; d++) {
                const struct css_decl *dc = &ls->decls[rl->decl_start + d];
                if (dc->flags & DECL_IMPORTANT)
                    apply_declaration_id(ls, cs, pcs->font_size, dc->prop_id,
                                         ls->css_str + dc->val_off, dc->val_len,
                                         (dc->flags & DECL_HAS_VAR) != 0);
            }
        }
        if (inline_disp_none) cs->display = DISP_NONE;

        /* Update live page_bg immediately as soon as <html> or <body> cascades, so all descendants composite accurately */
        if (((int)idx == doc->html_node || (int)idx == doc->body_node) && cs->bg_color != CSS_COLOR_NONE)
            ls->page_bg = cs->bg_color;

        /* Collapse invisible out-of-flow elements (hidden dropdowns/popovers/tooltips, negative z-index backdrops,
           empty absolute/fixed scrims) and off-screen skip links */
        if ((cs->position == POS_ABSOLUTE || cs->position == POS_FIXED) &&
            ((cs->flags & CS_HIDDEN_VIS) || cs->z_index < 0 ||
             cs->left_off <= -400 || cs->top_off <= -400 ||
             (cs->top_off <= -24 && n->tag == TAG_A) ||
             (n->first_child < 0 && n->tag != TAG_IMG && n->tag != TAG_INPUT &&
              n->tag != TAG_BUTTON && n->tag != TAG_CANVAS && n->tag != TAG_SVG))) {
            cs->display = DISP_NONE;
        }
        if ((cs->flags & CS_OVERFLOW_HID) &&
            ((cs->width.kind == LEN_PX && cs->width.val <= 1 && cs->height.kind == LEN_PX && cs->height.val <= 1) ||
             (cs->height.kind == LEN_PX && cs->height.val == 0) ||
             (cs->max_height.kind == LEN_PX && cs->max_height.val == 0) ||
             (cs->mt < 0 && cs->height.kind == LEN_PX && cs->mt + cs->height.val <= 0))) {
            cs->display = DISP_NONE;
        }
        /* CSS checkbox-hack `<input style="opacity:0">` -> hide completely */
        if (n->tag == TAG_INPUT && (cs->flags & CS_HIDDEN_VIS)) {
            cs->display = DISP_NONE;
        }
        /* Out-of-flow absolute/fixed elements never float per CSS2.1 §9.7 */
        if (cs->position == POS_ABSOLUTE || cs->position == POS_FIXED)
            cs->float_clear &= (u8)~0x03u;

        /* Collapse empty CSS mask-image icon spans cleanly (prevents solid opaque ■ squares!) */
        if (cs->ext_flags & CSX_MASK_IMG) {
            if (n->first_child < 0)
                cs->display = DISP_NONE;
            else
                cs->bg_color = CSS_COLOR_NONE;
        }

        /* MediaWiki / Vector-2022 & encyclopedia layout refinements */
        if (cs->display != DISP_NONE) {
            if (cls_flags & CLS_VEC_HDR) {
                cs->display = DISP_FLEX;
                cs->ext_flags &= (u8)~CSX_IS_GRID;
                cs->flex_dir = FLEX_ROW;
                cs->flex_wrap = 1;
                cs->justify = JUST_BETWEEN;
                cs->align_items = FALIGN_CENTER;
                cs->bb = 1;
                cs->border_color = CSS_RGB(234, 236, 240);
                if (cs->pb < 6) cs->pb = 6;
                if (cs->mb < 8) cs->mb = 8;
            } else if (cls_flags & CLS_VEC_HDR_SUB) {
                cs->display = DISP_FLEX;
                cs->ext_flags &= (u8)~CSX_IS_GRID;
                cs->flex_dir = FLEX_ROW;
                cs->flex_wrap = 1;
                cs->align_items = FALIGN_CENTER;
                if (cs->gap_x < 12) cs->gap_x = 12;
            }
            if (cls_flags & CLS_MW_LOGO) {
                cs->display = DISP_FLEX;
                cs->flex_dir = FLEX_ROW;
                cs->align_items = FALIGN_CENTER;
                cs->gap_x = 10;
                cs->flags &= (u8)~CS_UNDERLINE;
            } else if (cls_flags & CLS_MW_LOGO_COL) {
                cs->display = DISP_FLEX;
                cs->flex_dir = FLEX_COL;
                cs->gap_y = 1;
            }
            if (cls_flags & CLS_LOGO_WORDMARK) cs->ext_flags |= CSX_WORDMARK;
            if (cls_flags & CLS_LOGO_TAGLINE)  cs->ext_flags |= CSX_TAGLINE;
            if (cls_flags & CLS_CDX_SEARCH) {
                cs->display = DISP_FLEX;
                cs->flex_dir = FLEX_ROW;
                cs->align_items = FALIGN_CENTER;
                cs->gap_x = 4;
                cs->mt = 0; cs->mb = 0;
            }
            if (cls_flags & CLS_CDX_WRAP) {
                cs->bt = cs->br = cs->bb = cs->bl = 0;
                cs->pt = cs->pr = cs->pb = cs->pl = 0;
                cs->bg_color = CSS_COLOR_NONE;
            }
            if (nid_str && cl_strcasecmp(nid_str, "firstHeading") == 0) {
                if (!cs->bb) {
                    cs->bb = 1;
                    cs->border_color = CSS_RGB(162, 169, 177);
                }
                if (cs->pb < 4) cs->pb = 4;
                if (cs->mb < 10) cs->mb = 10;
            }
            if (cls_flags & CLS_MW_HEADING2) {
                if (!cs->bb) {
                    cs->bb = 1;
                    cs->border_color = CSS_RGB(162, 169, 177);
                }
                if (cs->pb < 3) cs->pb = 3;
                if (cs->mt < 14) cs->mt = 14;
                if (cs->mb < 8) cs->mb = 8;
            }
            if (n->tag == TAG_H2 && n->parent > 0 && dom_class_has(doc, n->parent, "mw-heading")) {
                cs->mt = 0;
                cs->mb = 0;
            }
            if (cls_flags & CLS_HATNOTE) {
                cs->flags |= CS_ITALIC;
                if (cs->pl < 16) cs->pl = 16;
                if (cs->mt < 4) cs->mt = 4;
                if (cs->mb < 8) cs->mb = 8;
            }
            if ((cls_flags & CLS_REFERENCE) || (n->tag == TAG_A && (pcs->ext_flags & CSX_SUP))) {
                cs->flags &= (u8)~CS_UNDERLINE;
            }
            if (n->tag == TAG_LI && cs->display == DISP_INLINE && cs->mr == 0) {
                cs->mr = 8;
            }
            if ((cls_flags & CLS_INFOBOX) && !(cls_flags & CLS_INFOBOX_SUB)) {
                if (cs->bg_color == CSS_COLOR_NONE) cs->bg_color = css_surface_rgb(248, 249, 250);
                if (!cs->bt && !cs->bb) {
                    cs->bt = cs->br = cs->bb = cs->bl = 1;
                    cs->border_color = CSS_RGB(162, 169, 177);
                }
                if (ls->vp_w >= 840 && (cs->float_clear & 3u) == 0)
                    cs->float_clear = (u8)((cs->float_clear & 0xF0u) | 2u | (2u << 2));
            }
            if (n->tag == TAG_FIGURE && at_typeof) {
                if (cl_contains_ci(at_typeof, cl_strlen(at_typeof), "mw:File/Thumb") ||
                    cl_contains_ci(at_typeof, cl_strlen(at_typeof), "mw:File/Frame")) {
                    if (!cs->bt && !cs->bb) {
                        cs->bt = cs->br = cs->bb = cs->bl = 1;
                        cs->border_color = CSS_RGB(200, 204, 209);
                    }
                    if (cs->bg_color == CSS_COLOR_NONE)
                        cs->bg_color = css_surface_rgb(248, 249, 250);
                    if (cs->pt < 4) { cs->pt = 4; cs->pl = 4; cs->pr = 4; }
                    if (cs->pb < 6) cs->pb = 6;
                }
            }
        }

        /* Promote horizontal floated tab/menu lists (`ul > li { float: left }`) into horizontal flex rows */
        if (cs->display != DISP_NONE && n->tag == TAG_LI && (cs->float_clear & 3u) == 1u &&
            n->parent > 0 && (doc->nodes[n->parent].tag == TAG_UL || doc->nodes[n->parent].tag == TAG_OL)) {
            struct computed_style *p_mut = &ls->styles[n->parent];
            if (p_mut->display != DISP_NONE) {
                p_mut->display = DISP_FLEX;
                p_mut->flex_dir = FLEX_ROW;
                p_mut->flex_wrap = 1;
            }
            cs->float_clear &= (u8)~0x03u;
            cs->display = DISP_BLOCK;
        }

        /* CSS `display: table-cell` inside non-<tr> (e.g. OOUI search input+button or Bootstrap `.nav-justified > li`) */
        if (cs->display == DISP_TABLE_CELL && n->tag != TAG_TD && n->tag != TAG_TH &&
            n->parent > 0 && doc->nodes[n->parent].tag != TAG_TR) {
            struct computed_style *p_mut = &ls->styles[n->parent];
            if (p_mut->display != DISP_NONE) {
                p_mut->display = DISP_FLEX;
                p_mut->flex_dir = FLEX_ROW;
                p_mut->flex_wrap = 0;
                p_mut->align_items = FALIGN_CENTER;
            }
            cs->display = DISP_BLOCK;
            if (cs->width.kind == LEN_PCT && cs->width.val <= 50) {
                cs->width.kind = LEN_AUTO;
                if (n->tag == TAG_LI) {
                    cs->flex_grow = 1;
                } else {
                    cs->flex_grow = 0;
                    cs->ext_flags |= CSX_NO_SHRINK;
                }
            } else {
                cs->flex_grow = 1;
                if (cs->width.kind == LEN_AUTO)
                    cs->float_clear |= FC_FLEX_BASIS_0;
            }
        }
}

/* UA Default Style + HTML presentational attributes + CSS Cascade via top-down tree walk
   (maintains exact ancestor class/tag Bloom filters and prunes display:none subtrees in O(1)) */
static void compute_all_styles(struct layout_state *ls, const struct dom_doc *doc, int reader_mode)
{
    ls->page_bg = reader_mode ? CSS_RGB(252, 251, 248) : CSS_RGB(255, 255, 255);

    if (!reader_mode) {
        pre_resolve_decl_vars(ls);
        u8 doc_pseudo = 0;
        u32 doc_tag_exact[4] = {0, 0, 0, 0};
        cl_memset(ls->doc_cls_bits, 0, sizeof(ls->doc_cls_bits));
        cl_memset(ls->doc_id_bits, 0, sizeof(ls->doc_id_bits));
        cl_memset(ls->doc_attr_bits, 0, sizeof(ls->doc_attr_bits));
        for (u32 i = 1; i < doc->node_count; i++) {
            if (g_paint_poll && (i & 255u) == 0) g_paint_poll();
            const struct dom_node *nd = &doc->nodes[i];
            if (nd->type != DOM_ELEMENT) continue;
            doc_pseudo |= nd->pseudo;
            u8 tk = nd->tag ? nd->tag : 0xFEu;
            u32 tk127 = tk < 127u ? tk : 127u;
            doc_tag_exact[tk127 >> 5] |= (1u << (tk127 & 31u));
            if (nd->id_off) {
                const char *idp = doc->str_pool + nd->id_off;
                int idl = cl_strlen(idp);
                if (idl > 0) {
                    u32 ih = calc_cls_hash32(idp, idl);
                    u32 ih0 = ih & 32767u;
                    u32 ih1 = (ih >> 15) & 32767u;
                    u32 ih2 = ((ih * 2654435761u) >> 17) & 32767u;
                    ls->doc_id_bits[ih0 >> 5] |= (1u << (ih0 & 31u));
                    ls->doc_id_bits[ih1 >> 5] |= (1u << (ih1 & 31u));
                    ls->doc_id_bits[ih2 >> 5] |= (1u << (ih2 & 31u));
                }
            }
            if (nd->class_off) {
                const char *cp = doc->str_pool + nd->class_off;
                while (*cp) {
                    while (*cp && cl_isspace((u8)*cp)) cp++;
                    if (!*cp) break;
                    const char *cs_tok = cp;
                    while (*cp && !cl_isspace((u8)*cp)) cp++;
                    u32 h = calc_cls_hash32(cs_tok, (int)(cp - cs_tok));
                    u32 h1 = h & 4095u;
                    u32 h2 = ((h >> 12) ^ (h >> 20)) & 4095u;
                    ls->doc_cls_bits[h1 >> 5] |= (1u << (h1 & 31u));
                    ls->doc_cls_bits[h2 >> 5] |= (1u << (h2 & 31u));
                }
            }
            for (s32 ai = nd->first_attr; ai >= 0; ai = doc->attrs[ai].next_attr) {
                const char *an = doc->str_pool + doc->attrs[ai].name_off;
                u32 ah = calc_cls_hash32(an, cl_strlen(an));
                u32 ah0 = ah & 4095u;
                u32 ah1 = ((ah >> 12) ^ (ah >> 20)) & 4095u;
                ls->doc_attr_bits[ah0 >> 5] |= (1u << (ah0 & 31u));
                ls->doc_attr_bits[ah1 >> 5] |= (1u << (ah1 & 31u));
            }
        }
        build_rule_buckets(ls, doc_pseudo, doc_tag_exact);
    }

    /* Root document default */
    cl_memset(&ls->styles[0], 0, sizeof(struct computed_style));
    ls->styles[0].display = DISP_BLOCK;
    ls->styles[0].font_size = 16;
    ls->styles[0].color = CSS_RGB(17, 24, 39);
    ls->styles[0].bg_color = CSS_COLOR_NONE;
    ls->styles[0].max_width.kind = LEN_NONE;
    ls->styles[0].max_height.kind = LEN_NONE;

    for (u32 i = 1; i < doc->node_count; i++) {
        ls->styles[i].display = DISP_NONE;
        ls->styles[i].flags = 0;
    }

    cl_memset(ls->stk_anc_bits[0], 0, sizeof(ls->stk_anc_bits[0]));
    ls->stk_anc_cls32[0] = 0;
    ls->stk_anc_tag[0][0] = ls->stk_anc_tag[0][1] = ls->stk_anc_tag[0][2] = ls->stk_anc_tag[0][3] = 0;
    ls->stk_anc_slot[0] = 0;
    ls->stk_tbl_pad[0] = -1;
    ls->stk_tbl_bdr[0] = 0;
    int depth = 0;

    int cur = (doc->root >= 0 && (u32)doc->root < doc->node_count) ? doc->nodes[doc->root].first_child : -1;
    u32 guard = 0, max_steps = doc->node_count * 2u + 8u;
    while (cur > 0 && (u32)cur < doc->node_count && guard++ < max_steps) {
        const struct dom_node *n = &doc->nodes[cur];
        int descend = 0;
        int sd = depth < 63 ? depth : 63;
        if (n->type == DOM_ELEMENT) {
            u32 cur_anc_cls32 = ls->stk_anc_cls32[sd];
            u8  cur_bslot = ls->stk_anc_slot[sd];
            u32 ncls_bloom = 0, cls_h32[48], id_h32 = 0;
            int ncls_h32 = 0;
            s16 next_tpad = ls->stk_tbl_pad[sd];
            u8  next_tbdr = ls->stk_tbl_bdr[sd];
            compute_one_element_style(ls, doc, (u32)cur, depth, reader_mode,
                                      cur_anc_cls32, ls->stk_anc_bits[cur_bslot], ls->stk_anc_tag[sd],
                                      ls->stk_tbl_pad[sd], ls->stk_tbl_bdr[sd], &next_tpad, &next_tbdr,
                                      &ncls_bloom, cls_h32, &ncls_h32, &id_h32);
            if (ls->styles[cur].display != DISP_NONE && n->first_child > 0) {
                if (depth < 64)
                    ls->stk_open_node[depth] = (s16)cur;
                u8 tkey = n->tag ? n->tag : 0xFEu;
                u32 tk127 = tkey < 127u ? tkey : 127u;
                int nd = (depth + 1) < 63 ? (depth + 1) : 63;
                int has_new_bits = (ncls_h32 > 0 || id_h32 != 0 || n->class_off != 0);
                u8  nd_bslot = cur_bslot;
                if (depth + 1 <= 63) {
                    if (has_new_bits) {
                        nd_bslot = (u8)nd;
                        if (nd_bslot != cur_bslot)
                            cl_memcpy(ls->stk_anc_bits[nd_bslot], ls->stk_anc_bits[cur_bslot], sizeof(ls->stk_anc_bits[0]));
                    }
                    ls->stk_anc_slot[nd] = nd_bslot;
                    ls->stk_tbl_pad[nd] = next_tpad;
                    ls->stk_tbl_bdr[nd] = next_tbdr;
                    ls->stk_anc_cls32[nd] = cur_anc_cls32 | ncls_bloom;
                    ls->stk_anc_tag[nd][0] = ls->stk_anc_tag[sd][0];
                    ls->stk_anc_tag[nd][1] = ls->stk_anc_tag[sd][1];
                    ls->stk_anc_tag[nd][2] = ls->stk_anc_tag[sd][2];
                    ls->stk_anc_tag[nd][3] = ls->stk_anc_tag[sd][3];
                } else {
                    if (has_new_bits && nd_bslot != 63u) {
                        cl_memcpy(ls->stk_anc_bits[63], ls->stk_anc_bits[cur_bslot], sizeof(ls->stk_anc_bits[0]));
                        nd_bslot = 63u;
                        ls->stk_anc_slot[63] = 63u;
                    }
                    ls->stk_anc_cls32[63] |= ncls_bloom;
                }
                ls->stk_anc_tag[nd][tk127 >> 5] |= (1u << (tk127 & 31u));
                if (ncls_h32 > 0) {
                    for (int k = 0; k < ncls_h32; k++)
                        set_anc_bits1024(ls->stk_anc_bits[nd_bslot], cls_h32[k]);
                    if (ncls_h32 >= 48 && n->class_off) {
                        const char *cp = doc->str_pool + n->class_off;
                        while (*cp) {
                            while (*cp && cl_isspace((u8)*cp)) cp++;
                            if (!*cp) break;
                            const char *cs_tok = cp;
                            while (*cp && !cl_isspace((u8)*cp)) cp++;
                            set_anc_bits1024(ls->stk_anc_bits[nd_bslot], calc_cls_hash32(cs_tok, (int)(cp - cs_tok)));
                        }
                    }
                }
                if (id_h32)
                    set_anc_bits1024(ls->stk_anc_bits[nd_bslot], id_h32);
                descend = 1;
            }
        }
        if (descend) {
            depth++;
            cur = n->first_child;
        } else if (n->next_sib > 0) {
            cur = n->next_sib;
        } else {
            int p = n->parent;
            cur = -1;
            while (p > 0 && (u32)p < doc->node_count) {
                if (depth > 0) depth--;
                if (doc->nodes[p].next_sib > 0) {
                    cur = doc->nodes[p].next_sib;
                    break;
                }
                p = doc->nodes[p].parent;
            }
        }
    }
}

/* ---- Image & Canvas Pixel Pool Management ---- */

int css_image_find_or_queue(struct layout_state *ls, const char *resolved_url)
{
    if (!ls || !resolved_url || !resolved_url[0]) return -1;
    u32 h = cl_hash_str(resolved_url);
    for (int i = 0; i < CSS_MAX_IMAGES; i++) {
        if (ls->images[i].state != 0 && ls->images[i].url_hash == h &&
            cl_strcasecmp(ls->images[i].url, resolved_url) == 0)
            return i;
    }
    for (int i = 0; i < CSS_MAX_IMAGES; i++) {
        if (ls->images[i].state == 0) {
            struct web_image_slot *im = &ls->images[i];
            cl_memset(im, 0, sizeof(*im));
            im->state = 1; /* pending fetch */
            im->url_hash = h;
            int n = cl_strlen(resolved_url);
            if (n >= (int)sizeof(im->url)) n = (int)sizeof(im->url) - 1;
            cl_memcpy(im->url, resolved_url, (u32)n);
            im->url[n] = 0;
            return i;
        }
    }
    return -1;
}

struct web_image_slot *css_image_get(struct layout_state *ls, int slot)
{
    if (!ls || slot < 0 || slot >= CSS_MAX_IMAGES) return 0;
    return &ls->images[slot];
}

u16 *css_image_pixels(struct layout_state *ls, const struct web_image_slot *img)
{
    if (!ls || !img || img->state != 2) return 0;
    return css_pixel_pool() + img->pix_off;
}

struct img_scale_ctx {
    struct layout_state *ls;
    u32 src_w, src_h;
    u32 dst_w, dst_h;
    u32 x_step, y_step, y_skip;
    u16 *out;
    u32 cur_oy, rows_acc;
    int saw_transparent;
};

/* the scaler set for rows of src_w x src_h into dw x dh at `out`: its steps, its columns' map, its sums zeroed */
static void img_scale_setup(struct layout_state *ls, struct img_scale_ctx *ctx, u32 src_w, u32 src_h, u32 dw,
                            u32 dh, u16 *out)
{
    ctx->ls = ls;
    ctx->src_w = src_w;
    ctx->src_h = src_h;
    ctx->dst_w = dw;
    ctx->dst_h = dh;
    ctx->x_step = src_w / dw;
    if (ctx->x_step < 1u) ctx->x_step = 1u;
    if (ctx->x_step > 4u) ctx->x_step = 4u;
    ctx->y_step = src_h / dh;
    if (ctx->y_step < 1u) ctx->y_step = 1u;
    if (ctx->y_step > 4u) ctx->y_step = 4u;
    ctx->y_skip = 0;
    ctx->out = out;
    ctx->cur_oy = 0;
    ctx->rows_acc = 0;
    ctx->saw_transparent = 0;
    for (u32 x = 0; x < dw; x++) ls->img_cols[x] = 0;
    for (u32 x = 0; x < dw * 4; x++) ls->img_acc[x] = 0;
    for (u32 x = 0; x < src_w; x++) ls->img_alpha_row[x] = 255;
    for (u32 x = 0; x < src_w; x += ctx->x_step) {
        u16 mx = (u16)((x * dw) / src_w);
        ls->img_xmap[x] = mx;
        ls->img_cols[mx]++;
    }
}

/* JPEGs the video engine decoded (since the start); why it did not take the last JPEG (0: it did, or no JPEG) */
u32 image_hw_jpegs;
const char *image_hw_why;

static void img_scale_flush(struct img_scale_ctx *c)
{
    if (!c->rows_acc || c->cur_oy >= c->dst_h) return;
    u16 *dst = c->out + c->cur_oy * c->dst_w;
    u32 *acc = c->ls->img_acc;
    const u32 *cols = c->ls->img_cols;
    u32 ra = c->rows_acc;
    for (u32 x = 0; x < c->dst_w; x++, acc += 4) {
        u32 cnt = cols[x] * ra;
        u32 opq = acc[3];
        if (cnt > 0 && opq * 2u <= cnt) {
            dst[x] = 0x0000u;
            c->saw_transparent = 1;
            acc[0] = acc[1] = acc[2] = acc[3] = 0;
            continue;
        }
        u32 r = 0, g = 0, b = 0;
        if (opq == 1) {
            r = acc[0]; g = acc[1]; b = acc[2];
        } else if (opq == 2) {
            r = acc[0] >> 1; g = acc[1] >> 1; b = acc[2] >> 1;
        } else if (opq == 4) {
            r = acc[0] >> 2; g = acc[1] >> 2; b = acc[2] >> 2;
        } else if (opq > 0) {
            u32 inv = ((1u << 16) + (opq >> 1)) / opq;
            r = (acc[0] * inv) >> 16;
            g = (acc[1] * inv) >> 16;
            b = (acc[2] * inv) >> 16;
            if (r > 255) r = 255;
            if (g > 255) g = 255;
            if (b > 255) b = 255;
        }
        dst[x] = CSS_RGB(r, g, b);
        acc[0] = acc[1] = acc[2] = acc[3] = 0;
    }
    c->rows_acc = 0;
}

static void img_scale_row(void *vp, u32 y, const u8 *rgb)
{
    struct img_scale_ctx *c = (struct img_scale_ctx *)vp;
    if (y >= c->src_h) return;
    u32 oy = (y * c->dst_h) / c->src_h;
    if (oy != c->cur_oy) {
        img_scale_flush(c);
        c->cur_oy = oy;
        c->y_skip = 0;
    }
    if (c->y_skip > 0 && c->rows_acc > 0) {
        c->y_skip--;
        return;
    }
    c->y_skip = c->y_step - 1u;
    u32 *acc = c->ls->img_acc;
    const u16 *xmap = c->ls->img_xmap;
    const u8 *arow = c->ls->img_alpha_row;
    u32 lim = c->src_w <= 4096 ? c->src_w : 4096;
    u32 step = c->x_step;
    u32 rgb_step = step * 3u;
    for (u32 x = 0; x < lim; x += step, rgb += rgb_step) {
        if (arow[x] < 96u) continue;
        u32 *a = acc + (u32)xmap[x] * 4u;
        a[0] += rgb[0];
        a[1] += rgb[1];
        a[2] += rgb[2];
        a[3] += 1u;
    }
    c->rows_acc++;
}

struct svg_data_img_ctx {
    u16 *dst;
    int dst_w, dst_h;
    int rx0, ry0, rw, rh;
    u32 src_w, src_h;
    int last_dy;
    u8 *alpha_row;
};

static void svg_data_img_row(void *vp, u32 y, const u8 *rgb)
{
    struct svg_data_img_ctx *c = (struct svg_data_img_ctx *)vp;
    if (y >= c->src_h || c->rw <= 0 || c->rh <= 0) return;
    int dy0 = c->ry0 + (int)((y * (u32)c->rh) / c->src_h);
    int dy1 = c->ry0 + (int)(((y + 1u) * (u32)c->rh) / c->src_h);
    if (dy1 <= dy0) dy1 = dy0 + 1;
    if (dy1 <= 0 || dy0 >= c->dst_h) return;
    if (dy0 < 0) dy0 = 0;
    if (dy1 > c->dst_h) dy1 = c->dst_h;
    int x0 = c->rx0 < 0 ? 0 : c->rx0;
    int x1 = (c->rx0 + c->rw > c->dst_w) ? c->dst_w : (c->rx0 + c->rw);
    if (x0 >= x1) return;
    for (int dy = dy0; dy < dy1; dy++) {
        u16 *row_out = c->dst + dy * c->dst_w;
        for (int dx = x0; dx < x1; dx++) {
            u32 sx = ((u32)(dx - c->rx0) * c->src_w) / (u32)c->rw;
            if (sx >= c->src_w) sx = c->src_w - 1u;
            if (c->alpha_row && sx < 4096u && c->alpha_row[sx] < 96u) continue;
            const u8 *p = rgb + sx * 3u;
            row_out[dx] = CSS_RGB(p[0], p[1], p[2]);
        }
    }
}

static int b64_val(int ch)
{
    if (ch >= 'A' && ch <= 'Z') return ch - 'A';
    if (ch >= 'a' && ch <= 'z') return ch - 'a' + 26;
    if (ch >= '0' && ch <= '9') return ch - '0' + 52;
    if (ch == '+' || ch == '-') return 62;
    if (ch == '/' || ch == '_') return 63;
    return -1;
}

int css_svg_draw_data_image(u16 *dst, int dst_w, int dst_h,
                            int rx0, int ry0, int rw, int rh,
                            const char *uri, int uri_len);
int css_svg_draw_data_image(u16 *dst, int dst_w, int dst_h,
                            int rx0, int ry0, int rw, int rh,
                            const char *uri, int uri_len)
{
    if (!dst || dst_w <= 0 || dst_h <= 0 || rw <= 0 || rh <= 0 || !uri || uri_len < 16)
        return 0;
    int comma = -1;
    for (int i = 0; i < uri_len && i < 128; i++) {
        if (uri[i] == ',') { comma = i; break; }
    }
    if (comma < 5 || !cl_contains_ci(uri, comma, "base64")) return 0;

#ifdef WEB_HOST
    u32 total_cap = 0x00800000u;
    u8 *work_all = (u8 *)malloc(total_cap);
    if (!work_all) return 0;
#else
    u32 total_cap = IMAGE_WORK_SIZE;
    u8 *work_all = (u8 *)KSEG0(IMAGE_WORK_PHYS);
#endif
    u8 *raw_buf = work_all;
    u32 raw_cap = 0x00040000u; /* 256 KB for embedded data-URI raster */
    u8 *arow_buf = work_all + raw_cap;
    u8 *dec_work = work_all + raw_cap + 4096u;
    u32 dec_cap  = total_cap - raw_cap - 4096u;

    u32 out_len = 0, acc = 0;
    int bits = 0;
    for (int i = comma + 1; i < uri_len && out_len + 3 < raw_cap; i++) {
        int v = b64_val((u8)uri[i]);
        if (v < 0) {
            if (uri[i] == '=') break;
            continue;
        }
        acc = (acc << 6) | (u32)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            raw_buf[out_len++] = (u8)((acc >> bits) & 0xFFu);
        }
    }

    int ok = 0;
    struct image_info info;
    if (out_len >= 8 && image_info(raw_buf, out_len, &info) == 0 &&
        info.width > 0 && info.height > 0 && info.width <= 16384 && info.height <= 8192) {
        extern u8 *image_alpha_row;
        u8 *prev_arow = image_alpha_row;
        u8 *use_arow = (info.width <= 4096u) ? arow_buf : 0;
        if (use_arow) {
            for (u32 x = 0; x < info.width; x++) use_arow[x] = 255;
        }
        image_alpha_row = use_arow;
        struct svg_data_img_ctx sctx = {dst, dst_w, dst_h, rx0, ry0, rw, rh, info.width, info.height, -1, use_arow};
        const char *err = image_decode(raw_buf, out_len, dec_work, dec_cap, svg_data_img_row, &sctx);
        image_alpha_row = prev_arow;
        if (!err || !err[0]) ok = 1;
    }
#ifdef WEB_HOST
    free(work_all);
#endif
    return ok;
}

int css_image_decode_into_slot(struct layout_state *ls, int slot, u8 *raw, u32 len, int max_w, int max_h)
{
    if (!ls || slot < 0 || slot >= CSS_MAX_IMAGES || !raw || len < 8) return 0;
    struct web_image_slot *im = &ls->images[slot];
    if (max_w <= 0 || max_w > 1160) max_w = 1160;
    if (max_h <= 0 || max_h > 640)  max_h = 640;

    /* Native freestanding SVG XML vector rasterizer path */
    u32 sv_w = 0, sv_h = 0;
    if (svg_probe_xml(raw, len, &sv_w, &sv_h) && sv_w > 0 && sv_h > 0) {
        im->nat_w = (u16)(sv_w > 4096 ? 4096 : sv_w);
        im->nat_h = (u16)(sv_h > 4096 ? 4096 : sv_h);
        u32 dw = im->nat_w, dh = im->nat_h;
        if ((int)dw > max_w) {
            dh = (dh * (u32)max_w + dw / 2) / dw;
            dw = (u32)max_w;
        }
        if ((int)dh > max_h) {
            dw = (dw * (u32)max_h + dh / 2) / dh;
            dh = (u32)max_h;
        }
        if (dw < 1) dw = 1;
        if (dh < 1) dh = 1;
        u32 needed = dw * dh;
        if (ls->pix_used + needed > CSS_PIXEL_POOL / 2) {
            im->state = 3;
            return -1;
        }
        u16 *out_px = css_pixel_pool() + ls->pix_used;
        u32 scratch_cap = (u32)(sizeof(ls->img_acc) + sizeof(ls->img_cols) + sizeof(ls->img_xmap));
        int drawn = svg_rasterize_xml(raw, len, out_px, (int)dw, (int)dh,
                                      CSS_RGB(17, 24, 39), 0x0000u, ls->img_acc, scratch_cap);
        if (drawn <= 0) {
            im->state = 3;
            return 0;
        }
        im->pix_off = ls->pix_used;
        im->tex_w = (u16)dw;
        im->tex_h = (u16)dh;
        im->has_alpha = 1;
        im->state = 2;
        ls->pix_used += needed;
        return 1;
    }

    struct image_info info;
    if (image_info(raw, len, &info) != 0 || info.width == 0 || info.height == 0 || info.width > 4096 || info.height > 4096) {
        im->state = 3;
        return 0;
    }
    im->nat_w = (u16)info.width;
    im->nat_h = (u16)info.height;
    im->has_alpha = 0;

    u32 dw = info.width, dh = info.height;
    if ((int)dw > max_w) {
        dh = (dh * (u32)max_w + dw / 2) / dw;
        dw = (u32)max_w;
    }
    if ((int)dh > max_h) {
        dw = (dw * (u32)max_h + dh / 2) / dh;
        dh = (u32)max_h;
    }
    if (dw < 1) dw = 1;
    if (dh < 1) dh = 1;

    u32 needed = dw * dh;
    if (ls->pix_used + needed > CSS_PIXEL_POOL / 2) {
        im->state = 3;
        return -1;
    }

    u16 bg16 = ls->page_bg ? ls->page_bg : CSS_RGB(255, 255, 255);
    u16 *out_px = css_pixel_pool() + ls->pix_used;
    for (u32 i = 0; i < needed; i++) out_px[i] = bg16;

    struct img_scale_ctx ctx;
    img_scale_setup(ls, &ctx, info.width, info.height, dw, dh, out_px);

    extern u8 image_bg_rgb[3];
    extern u8 *image_alpha_row;
    image_bg_rgb[0] = (u8)((((bg16 >> 10) & 31u) * 527u + 23u) >> 6);
    image_bg_rgb[1] = (u8)((((bg16 >> 5)  & 31u) * 527u + 23u) >> 6);
    image_bg_rgb[2] = (u8)((( bg16        & 31u) * 527u + 23u) >> 6);
    image_alpha_row = ls->img_alpha_row;

#ifdef WEB_HOST
    extern u8 image_row_stride;
    image_row_stride = (info.height >= dh * 2u) ? 2u : 0u;
    if (image_row_stride == 2u) ctx.y_step = 1u;
    u8 *work = (u8 *)malloc(0x01000000u);
    if (!work) {
        image_row_stride = 0;
        image_alpha_row = 0;
        image_bg_rgb[0] = image_bg_rgb[1] = image_bg_rgb[2] = 0;
        im->state = 3;
        return 0;
    }
    const char *err = image_decode(raw, len, work, 0x01000000u, img_scale_row, &ctx);
    image_row_stride = 0;
    image_alpha_row = 0;
    image_bg_rgb[0] = image_bg_rgb[1] = image_bg_rgb[2] = 0;
    free(work);
#else
    /* a baseline JPEG: the video engine first (jpeghw.c: 1920 x 1080 in 56 ms against the CPU's 1030), made at a
       1/2, 1/4 or 1/8 of its size when that is still no less than shown -- the page's decoders take the same
       work RAM (IMAGE_WORK_PHYS), the engine the video player's (never at the same time) */
    const char *err = "not tried";
    u32 hw_w = 0, hw_h = 0, hw_ms = 0;
    image_hw_why = 0;
    if (info.kind && info.kind[0] == 'J') {
        image_hw_why = jpeghw_plan(raw, len, (u32)(unsigned long)raw & 0x1FFFFFFFu, dw, dh, &hw_w, &hw_h);
        if (!image_hw_why && (!hw_w || !hw_h || hw_w > 4096u))
            image_hw_why = "too wide";
        if (!image_hw_why) {
            img_scale_setup(ls, &ctx, hw_w, hw_h, dw, dh, out_px);
            err = jpeghw_run(IMAGE_WORK_PHYS, IMAGE_WORK_SIZE, img_scale_row, &ctx, &hw_ms);
            if (!err)
                image_hw_jpegs++;
            else {                      /* (no row came: the CPU's decoder from the start) */
                image_hw_why = err;
                img_scale_setup(ls, &ctx, info.width, info.height, dw, dh, out_px);
            }
        }
    }
    extern u8 image_row_stride;
    image_row_stride = (info.height >= dh * 2u) ? 2u : 0u;
    if (image_row_stride == 2u) ctx.y_step = 1u;
    u8 *work = (u8 *)KSEG0(IMAGE_WORK_PHYS);
    if (err)
        err = image_decode(raw, len, work, IMAGE_WORK_SIZE, img_scale_row, &ctx);
    image_row_stride = 0;
    image_alpha_row = 0;
    image_bg_rgb[0] = image_bg_rgb[1] = image_bg_rgb[2] = 0;
#endif
    img_scale_flush(&ctx);
    if (err && err[0]) {
        im->state = 3;
        return 0;
    }

    im->pix_off = ls->pix_used;
    im->tex_w = (u16)dw;
    im->tex_h = (u16)dh;
    im->has_alpha = (u8)(ctx.saw_transparent ? 1 : 0);
    im->state = 2;
    ls->pix_used += needed;
    return 1;
}

int css_canvas_ensure(struct layout_state *ls, struct dom_doc *doc, int dom_node, int w, int h)
{
    if (!ls || !doc || dom_node <= 0 || (u32)dom_node >= doc->node_count) return -1;
    struct dom_node *n = &doc->nodes[dom_node];
    if (n->canvas_slot >= 0 && n->canvas_slot < CSS_MAX_CANVASES && ls->canvases[n->canvas_slot].used) {
        return n->canvas_slot;
    }
    if (w <= 0) {
        const char *wa = dom_attr_get(doc, dom_node, "width");
        w = (wa && cl_isdigit((u8)wa[0])) ? (cl_parse_fixed100(wa, cl_strlen(wa), 0) / 100) : 300;
    }
    if (h <= 0) {
        const char *ha = dom_attr_get(doc, dom_node, "height");
        h = (ha && cl_isdigit((u8)ha[0])) ? (cl_parse_fixed100(ha, cl_strlen(ha), 0) / 100) : 150;
    }
    if (w < 1) w = 1; else if (w > 1024) w = 1024;
    if (h < 1) h = 1; else if (h > 640)  h = 640;

    u32 needed = (u32)w * (u32)h;
    if (ls->pix_used + needed > CSS_PIXEL_POOL / 2) return -1;
    for (int s = 0; s < CSS_MAX_CANVASES; s++) {
        if (!ls->canvases[s].used) {
            struct web_canvas_slot *cv = &ls->canvases[s];
            cv->used = 1;
            cv->dom_node = (s16)dom_node;
            cv->w = (u16)w;
            cv->h = (u16)h;
            cv->pix_off = ls->pix_used;
            ls->pix_used += needed;
            u16 *px = css_pixel_pool() + cv->pix_off;
            for (u32 i = 0; i < needed; i++) px[i] = CSS_RGB(255, 255, 255);
            n->canvas_slot = (s16)s;
            return s;
        }
    }
    return -1;
}

struct web_canvas_slot *css_canvas_get(struct layout_state *ls, int slot)
{
    if (!ls || slot < 0 || slot >= CSS_MAX_CANVASES || !ls->canvases[slot].used) return 0;
    return &ls->canvases[slot];
}

u16 *css_canvas_pixels(struct layout_state *ls, const struct web_canvas_slot *cv)
{
    if (!ls || !cv || !cv->used) return 0;
    return css_pixel_pool() + cv->pix_off;
}

/* ---- Layout Engine & Paint List Builder ---- */

static struct paint_cmd *emit_cmd(struct layout_state *ls, u8 kind)
{
    if (ls->cmd_count >= MAX_PAINT_CMDS) return 0;
    struct paint_cmd *c = &ls->cmds[ls->cmd_count++];
    cl_memset(c, 0, sizeof(*c));
    c->kind = kind;
    return c;
}

static void add_hit_box(struct layout_state *ls, int x, int y, int w, int h,
                        int dom_node, int action_node, u8 kind, u32 href_off)
{
    if (ls->hit_count >= MAX_HIT_BOXES || w <= 0 || h <= 0) return;
    struct hit_box *hb = &ls->hits[ls->hit_count++];
    hb->x = x; hb->y = y; hb->w = w; hb->h = h;
    hb->dom_node = (s16)dom_node;
    hb->action_node = (s16)action_node;
    hb->kind = kind;
    hb->href_off = href_off;
}

static void emit_box_decorations(struct layout_state *ls, const struct computed_style *cs, int x, int y, int w, int h)
{
    if (cs->flags & CS_HIDDEN_VIS) return;
    if (cs->bg_color != CSS_COLOR_NONE) {
        if (cs->bg_grad_bot != CSS_COLOR_NONE) {
            struct paint_cmd *c = emit_cmd(ls, PCMD_GRAD_RECT);
            if (c) { c->x = x; c->y = y; c->w = w; c->h = h; c->col1 = cs->bg_color; c->col2 = cs->bg_grad_bot; }
        } else if (cs->border_radius > 1) {
            struct paint_cmd *c = emit_cmd(ls, PCMD_ROUND_RECT);
            if (c) { c->x = x; c->y = y; c->w = w; c->h = h; c->col1 = cs->bg_color; c->radius = cs->border_radius; }
        } else {
            struct paint_cmd *c = emit_cmd(ls, PCMD_RECT);
            if (c) { c->x = x; c->y = y; c->w = w; c->h = h; c->col1 = cs->bg_color; }
        }
    }
    if (cs->border_color != CSS_COLOR_NONE && (cs->bt || cs->br || cs->bb || cs->bl)) {
        if (cs->border_radius > 1 && cs->bt == cs->bb && cs->bl == cs->br && cs->bt > 0) {
            struct paint_cmd *c = emit_cmd(ls, PCMD_BORDER_ROUND);
            if (c) {
                c->x = x; c->y = y; c->w = w; c->h = h;
                c->col1 = cs->border_color; c->radius = cs->border_radius; c->flags = cs->bt;
            }
        } else {
            if (cs->bt) { struct paint_cmd *c = emit_cmd(ls, PCMD_RECT); if (c) { c->x = x; c->y = y; c->w = w; c->h = cs->bt; c->col1 = cs->border_color; } }
            if (cs->bb) { struct paint_cmd *c = emit_cmd(ls, PCMD_RECT); if (c) { c->x = x; c->y = y + h - cs->bb; c->w = w; c->h = cs->bb; c->col1 = cs->border_color; } }
            if (cs->bl) { struct paint_cmd *c = emit_cmd(ls, PCMD_RECT); if (c) { c->x = x; c->y = y; c->w = cs->bl; c->h = h; c->col1 = cs->border_color; } }
            if (cs->br) { struct paint_cmd *c = emit_cmd(ls, PCMD_RECT); if (c) { c->x = x + w - cs->br; c->y = y; c->w = cs->br; c->h = h; c->col1 = cs->border_color; } }
        }
    }
}

static int resolve_len_px(struct css_len l, int ref_px, int fallback)
{
    if (l.kind == LEN_PX) return l.val;
    if (l.kind == LEN_PCT) return (ref_px * l.val + 500) / 1000;
    return fallback;
}

/* Determine interactive action ancestor (<a href>, <button>, <summary>, onclick) */
static void find_interactive_target(const struct dom_doc *doc, int node, int *out_action, u8 *out_kind, u32 *out_href)
{
    *out_action = -1;
    *out_kind = HIT_NONE;
    *out_href = 0;
    for (int cur = node; cur > 0; cur = doc->nodes[cur].parent) {
        const struct dom_node *n = &doc->nodes[cur];
        if (n->type != DOM_ELEMENT) continue;
        if (n->tag == TAG_A && dom_attr_has(doc, cur, "href")) {
            *out_action = cur;
            *out_kind = HIT_LINK;
            const char *h = dom_attr_get(doc, cur, "href");
            if (h) *out_href = (u32)(h - doc->str_pool);
            return;
        }
        if (n->tag == TAG_BUTTON) { *out_action = cur; *out_kind = HIT_BUTTON; return; }
        if (n->tag == TAG_SUMMARY) { *out_action = cur; *out_kind = HIT_SUMMARY; return; }
        if ((n->flags & DOM_F_HAS_CLICK) || dom_attr_has(doc, cur, "onclick")) { *out_action = cur; *out_kind = HIT_JS_CLICK; return; }
    }
}

/* ---- CSS2.1 Float Exclusion Helpers ---- */

static int clear_floats_y(const struct layout_state *ls, int cur_y, int clear_bits)
{
    if (!clear_bits || ls->float_count <= 0) return cur_y;
    for (int k = 0; k < ls->float_count; k++) {
        const struct float_zone *fz = &ls->floats[k];
        if (((clear_bits & 1) && fz->side == 1) || ((clear_bits & 2) && fz->side == 2)) {
            if (fz->y1 > cur_y) cur_y = fz->y1;
        }
    }
    return cur_y;
}

static void clip_band_to_floats(const struct layout_state *ls, int y0, int y1, int *io_x, int *io_w)
{
    if (ls->float_count <= 0) return;
    int x0 = *io_x, x1 = x0 + *io_w;
    for (int k = 0; k < ls->float_count; k++) {
        const struct float_zone *fz = &ls->floats[k];
        if (fz->y1 > y0 && fz->y0 < y1) {
            if (fz->side == 1 && fz->x_edge > x0) x0 = fz->x_edge;
            else if (fz->side == 2 && fz->x_edge < x1) x1 = fz->x_edge;
        }
    }
    if (x1 - x0 >= 120) {
        *io_x = x0;
        *io_w = x1 - x0;
    }
}

/* Inline flow state for mixed text, links, spans, inline images, and form controls */
struct inline_flow {
    struct layout_state *ls;
    struct dom_doc      *doc;
    int base_x0, base_max_w;
    int x0, max_w;
    int cur_x, cur_y;
    int line_h;
    int line_cmd_start;
    int line_hit_start;
    u8  text_align;
    u8  use_floats;
    int at_line_start;
    int max_x_seen;
    int measure_only;
};

static void flow_sync_float_band(struct inline_flow *fl)
{
    if (!fl->use_floats || fl->measure_only || fl->ls->float_count <= 0) return;
    int x = fl->base_x0, w = fl->base_max_w;
    clip_band_to_floats(fl->ls, fl->cur_y, fl->cur_y + 20, &x, &w);
    fl->x0 = x;
    fl->max_w = w;
}

static void flow_finish_line(struct inline_flow *fl)
{
    int used_w = fl->cur_x - fl->x0;
    if (used_w > fl->max_x_seen) fl->max_x_seen = used_w;
    if (!fl->measure_only && fl->line_h > 0) {
        for (int i = fl->line_cmd_start; i < fl->ls->cmd_count; i++) {
            struct paint_cmd *c = &fl->ls->cmds[i];
            if (c->kind == PCMD_TEXT && c->y == fl->cur_y && c->h < fl->line_h)
                c->h = fl->line_h;
        }
    }
    if (!fl->measure_only && fl->text_align != ALIGN_LEFT && used_w < fl->max_w) {
        int shift = (fl->text_align == ALIGN_CENTER) ? (fl->max_w - used_w) / 2 : (fl->max_w - used_w);
        if (shift > 0) {
            for (int i = fl->line_cmd_start; i < fl->ls->cmd_count; i++) fl->ls->cmds[i].x += shift;
            for (int i = fl->line_hit_start; i < fl->ls->hit_count; i++) fl->ls->hits[i].x += shift;
        }
    }
    fl->cur_y += fl->line_h;
    flow_sync_float_band(fl);
    fl->cur_x = fl->x0;
    fl->line_h = 0;
    fl->line_cmd_start = fl->ls->cmd_count;
    fl->line_hit_start = fl->ls->hit_count;
    fl->at_line_start = 1;
}

static void flow_newline(struct inline_flow *fl, int default_lh)
{
    if (fl->line_h == 0) fl->line_h = default_lh;
    flow_finish_line(fl);
}

/* Extract visible text for <button>/<select>, skipping display:none, visibility:hidden, and .sr-only spans */
static void collect_visible_text_rec(const struct dom_doc *doc, const struct layout_state *ls,
                                     int idx, char *out, int *pos, int cap, int *last_sp)
{
    if (idx < 0 || *pos + 1 >= cap) return;
    const struct dom_node *nd = &doc->nodes[idx];
    if (nd->type == DOM_COMMENT) return;
    if (nd->type == DOM_TEXT) {
        const char *t = dom_str(doc, nd->name_or_text);
        for (int i = 0; t[i] && *pos + 1 < cap; i++) {
            if (cl_isspace((u8)t[i])) {
                if (!*last_sp && *pos > 0) { out[(*pos)++] = ' '; *last_sp = 1; }
            } else {
                out[(*pos)++] = t[i];
                *last_sp = 0;
            }
        }
        return;
    }
    if (nd->type == DOM_ELEMENT) {
        const struct computed_style *scs = &ls->styles[idx];
        if (scs->display == DISP_NONE || (scs->flags & CS_HIDDEN_VIS)) return;
        if (nd->tag == TAG_SCRIPT || nd->tag == TAG_STYLE || nd->tag == TAG_NOSCRIPT ||
            nd->tag == TAG_TEMPLATE || nd->tag == TAG_SVG) return;
        if (dom_class_has(doc, idx, "sr-only") || dom_class_has(doc, idx, "visually-hidden") ||
            dom_class_has(doc, idx, "screen-reader-text") || dom_class_has(doc, idx, "show-for-sr"))
            return;
        for (int ch = nd->first_child; ch >= 0; ch = doc->nodes[ch].next_sib)
            collect_visible_text_rec(doc, ls, ch, out, pos, cap, last_sp);
    }
}

static void collect_visible_text(const struct dom_doc *doc, const struct layout_state *ls,
                                 int idx, char *out, int cap)
{
    int pos = 0, last_sp = 1;
    if (cap <= 0) return;
    collect_visible_text_rec(doc, ls, idx, out, &pos, cap, &last_sp);
    while (pos > 0 && out[pos - 1] == ' ') pos--;
    out[pos] = 0;
}

/* Forward declaration for recursive block layout */
static int layout_block_node(struct layout_state *ls, struct dom_doc *doc, int node_idx,
                             int avail_x, int avail_y, int avail_w, int measure_only, int *out_used_w);

/* Rasterize or lookup cached inline DOM <svg> surface in pixel_pool */
static int ensure_inline_svg_slot(struct layout_state *ls, const struct dom_doc *doc,
                                  int node_idx, int w, int h, u16 current_col, u16 eff_bg)
{
    if (w < 1 || h < 1 || w > 640 || h > 360) return -1;
    char key[96];
    int kl = 0;
    const char *pfx = "inline-svg:";
    while (*pfx) key[kl++] = *pfx++;
    int vals[4] = {node_idx, w, h, (int)current_col ^ ((int)eff_bg << 1)};
    for (int vi = 0; vi < 4; vi++) {
        if (vi > 0) key[kl++] = ':';
        int v = vals[vi] < 0 ? 0 : vals[vi];
        char rev[12]; int rl = 0;
        do { rev[rl++] = (char)('0' + (v % 10)); v /= 10; } while (v > 0 && rl < 10);
        while (rl > 0) key[kl++] = rev[--rl];
    }
    key[kl] = 0;

    int slot = css_image_find_or_queue(ls, key);
    if (slot < 0) return -1;
    struct web_image_slot *im = &ls->images[slot];
    if (im->state == 2) return slot;
    if (im->state == 3) return -1;

    u32 needed = (u32)w * (u32)h;
    if (ls->pix_used + needed > CSS_PIXEL_POOL / 2) {
        im->state = 3;
        return -1;
    }
    u16 *out_px = css_pixel_pool() + ls->pix_used;
    u32 scratch_cap = (u32)(sizeof(ls->img_acc) + sizeof(ls->img_cols) + sizeof(ls->img_xmap));
    int drawn = svg_rasterize_dom(doc, node_idx, out_px, w, h, current_col, eff_bg, ls->img_acc, scratch_cap);
    if (drawn <= 0) {
        im->state = 3;
        return -1;
    }
    im->nat_w = im->tex_w = (u16)w;
    im->nat_h = im->tex_h = (u16)h;
    im->pix_off = ls->pix_used;
    im->has_alpha = 1;
    im->state = 2;
    ls->pix_used += needed;
    return slot;
}

/* Lay out replaced or form widget inline/block item; returns height */
static void layout_replaced_widget(struct layout_state *ls, struct dom_doc *doc, int node_idx,
                                   int x, int y, int max_w, int measure_only, int *out_w, int *out_h)
{
    struct dom_node *n = &doc->nodes[node_idx];
    const struct computed_style *cs = &ls->styles[node_idx];
    if (cs->flags & CS_HIDDEN_VIS) {
        *out_w = 0; *out_h = 0;
        return;
    }

    if (n->tag == TAG_IMG) {
        const char *src = dom_attr_get(doc, node_idx, "src");
        if (!src || !src[0]) src = dom_attr_get(doc, node_idx, "data-src");
        if (!src || !src[0]) src = dom_attr_get(doc, node_idx, "data-original");
        if (!src || !src[0]) src = dom_attr_get(doc, node_idx, "data-lazy-src");
        struct web_image_slot *im = 0;
        int slot = -1;
        if (src && src[0]) {
            char resolved[WEB_URL_MAX];
            if (web_url_resolve(doc->base_url, src, resolved, sizeof(resolved))) {
                u32 rh = cl_hash_str(resolved);
                for (int i = 0; i < CSS_MAX_IMAGES; i++) {
                    if (ls->images[i].state != 0 && ls->images[i].url_hash == rh &&
                        cl_strcasecmp(ls->images[i].url, resolved) == 0) {
                        slot = i; im = &ls->images[i]; break;
                    }
                }
            }
            if (!im) {
                for (int i = 0; i < CSS_MAX_IMAGES; i++) {
                    if (ls->images[i].state != 0 && cl_contains_ci(ls->images[i].url, cl_strlen(ls->images[i].url), src)) {
                        slot = i; im = &ls->images[i]; break;
                    }
                }
            }
        }
        const char *alt = dom_attr_get(doc, node_idx, "alt");
        if ((!im || im->state != 2) && alt && alt[0] && (cs->ext_flags & (CSX_WORDMARK | CSX_TAGLINE))) {
            int fs = (cs->ext_flags & CSX_WORDMARK) ? 20 : 12;
            int bold = (cs->ext_flags & CSX_WORDMARK) ? 1 : 0;
            int al = cl_strlen(alt);
            int w = font_measure_utf8(alt, al, fs, bold, 0) + 2;
            if (w > max_w) w = max_w;
            int h = font_line_height(fs);
            *out_w = w; *out_h = h;
            if (!measure_only) {
                n->box_x = (s16)x; n->box_y = (s16)y; n->box_w = (u16)w; n->box_h = (u16)h;
                struct paint_cmd *t = emit_cmd(ls, PCMD_TEXT);
                if (t) {
                    t->x = x; t->y = y; t->w = w; t->h = h;
                    t->font_size = (u8)fs;
                    t->flags = (u8)(bold ? CS_BOLD : 0);
                    t->col1 = (cs->ext_flags & CSX_WORDMARK) ? CSS_RGB(17, 24, 39) : CSS_RGB(75, 85, 99);
                    t->text_off = (u32)(alt - doc->str_pool);
                    t->text_len = (u16)al;
                }
            }
            return;
        }
        if ((!im || im->state != 2) && (!alt || !alt[0])) {
            /* Preserve explicit layout spacer images (e.g. Hacker News comment indentation s.gif width="120" height="1") */
            if (cs->width.kind == LEN_PX && cs->height.kind == LEN_PX &&
                cs->height.val >= 1 && cs->height.val <= 4 &&
                cs->width.val >= 0 && cs->width.val <= 640) {
                int sw = cs->width.val > max_w ? max_w : cs->width.val;
                int sh = cs->height.val;
                *out_w = sw; *out_h = sh;
                if (!measure_only) {
                    n->box_x = (s16)x; n->box_y = (s16)y; n->box_w = (u16)sw; n->box_h = (u16)sh;
                }
                return;
            }
            /* Collapse unloaded decorative icons (e.g. external .svg with alt="") cleanly */
            *out_w = 0; *out_h = 0;
            return;
        }
        int pad_b_x = cs->bl + cs->br + cs->pl + cs->pr;
        int pad_b_y = cs->bt + cs->bb + cs->pt + cs->pb;
        int inner_max_w = max_w > pad_b_x ? (max_w - pad_b_x) : max_w;
        int anc_px_h = 0;
        for (int anc = n->parent, d = 0; anc > 0 && d < 4; anc = doc->nodes[anc].parent, d++) {
            if (ls->styles[anc].height.kind == LEN_PX && ls->styles[anc].height.val > 0) {
                anc_px_h = ls->styles[anc].height.val;
                break;
            }
            if (ls->styles[anc].max_height.kind == LEN_PX && ls->styles[anc].max_height.val > 0) {
                anc_px_h = ls->styles[anc].max_height.val;
                break;
            }
        }
        int h_is_auto = (cs->height.kind == LEN_AUTO) || (cs->height.kind == LEN_PCT && anc_px_h <= 0);
        int w_is_auto = (cs->width.kind == LEN_AUTO) ||
                        ((cs->float_clear & FC_HTML_W) && cs->height.kind == LEN_PCT && anc_px_h > 0);
        int w = w_is_auto ? (im && im->state == 2 ? im->nat_w : 0)
                          : resolve_len_px(cs->width, inner_max_w, im && im->state == 2 ? im->nat_w : 0);
        int h = h_is_auto ? (im && im->state == 2 ? im->nat_h : 0)
                          : resolve_len_px(cs->height, anc_px_h, im && im->state == 2 ? im->nat_h : 0);
        int ar_w = (im && im->state == 2 && im->nat_w > 0) ? im->nat_w : cs->aspect_w;
        int ar_h = (im && im->state == 2 && im->nat_h > 0) ? im->nat_h : cs->aspect_h;
        if (ar_w > 0 && ar_h > 0) {
            if (w_is_auto && !h_is_auto && h > 0)
                w = (ar_w * h + ar_h / 2) / ar_h;
            else if ((h_is_auto || cs->width.kind == LEN_PCT) && !w_is_auto && w > 0)
                h = (ar_h * w + ar_w / 2) / ar_w;
        } else if (!(im && im->state == 2) && alt && alt[0]) {
            w = font_measure_utf8(alt, cl_strlen(alt), 13, 0, 0) + 14;
            if (w > inner_max_w) w = inner_max_w;
            h = 24;
        }
        if (w <= 0) {
            if (!alt || !alt[0]) { *out_w = 0; *out_h = 0; return; }
            w = font_measure_utf8(alt, cl_strlen(alt), 13, 0, 0) + 14;
            if (w > inner_max_w) w = inner_max_w;
            h = 24;
        }
        int mw = resolve_len_px(cs->max_width, inner_max_w, inner_max_w);
        if (mw > 0 && w > mw) {
            h = (h * mw) / (w > 0 ? w : 1);
            w = mw;
        }
        if (w > inner_max_w) {
            h = (h * inner_max_w) / (w > 0 ? w : 1);
            w = inner_max_w;
        }
        if (cs->max_height.kind == LEN_PX || (cs->max_height.kind == LEN_PCT && anc_px_h > 0)) {
            int mh = resolve_len_px(cs->max_height, anc_px_h, h);
            if (mh > 0 && h > mh) {
                if (w_is_auto) w = (w * mh) / (h > 0 ? h : 1);
                h = mh;
            }
        }
        if (h < 1) h = 1;
        int outer_w = w + pad_b_x;
        int outer_h = h + pad_b_y;
        *out_w = outer_w; *out_h = outer_h;
        if (!measure_only) {
            n->box_x = (s16)x; n->box_y = (s16)y; n->box_w = (u16)outer_w; n->box_h = (u16)outer_h;
            if (im && im->state == 2 && slot >= 0) {
                emit_box_decorations(ls, cs, x, y, outer_w, outer_h);
                struct paint_cmd *c = emit_cmd(ls, PCMD_IMAGE);
                if (c) {
                    c->x = x + cs->bl + cs->pl;
                    c->y = y + cs->bt + cs->pt;
                    c->w = w; c->h = h;
                    c->slot_or_node = (s16)slot;
                    c->flags = (u8)((cs->float_clear & FC_INVERT_IMG) ? 1u : 0u);
                }
            } else {
                const char *alt = dom_attr_get(doc, node_idx, "alt");
                if (alt && alt[0]) {
                    struct paint_cmd *r = emit_cmd(ls, PCMD_ROUND_RECT);
                    if (r) { r->x = x; r->y = y; r->w = outer_w; r->h = outer_h; r->col1 = CSS_RGB(241, 245, 249); r->radius = 4; }
                    if (outer_w >= 36 && outer_h >= 18) {
                        struct paint_cmd *t = emit_cmd(ls, PCMD_TEXT);
                        if (t) {
                            int al = cl_strlen(alt);
                            t->x = x + 6; t->y = y + 4; t->w = outer_w - 12; t->h = 18;
                            t->font_size = 13; t->col1 = CSS_RGB(100, 116, 139);
                            t->flags = CS_OVERFLOW_HID;
                            t->text_off = (u32)(alt - doc->str_pool); t->text_len = (u16)al;
                        }
                    }
                }
            }
        }
        return;
    }

    if (n->tag == TAG_SVG) {
        if ((cs->width.kind == LEN_PX && cs->width.val <= 0) ||
            (cs->height.kind == LEN_PX && cs->height.val <= 0) ||
            !svg_dom_has_drawable(doc, node_idx)) {
            *out_w = 0; *out_h = 0;
            return;
        }
        int vbw = 20, vbh = 20;
        const char *vb = dom_attr_get(doc, node_idx, "viewbox");
        if (vb) {
            const char *toks[4]; int tlens[4];
            if (split_shorthand(vb, cl_strlen(vb), toks, tlens) == 4) {
                int tw = cl_parse_fixed100(toks[2], tlens[2], 0) / 100;
                int th = cl_parse_fixed100(toks[3], tlens[3], 0) / 100;
                if (tw > 0 && th > 0) { vbw = tw; vbh = th; }
            }
        }
        int def_h = (vbh > 0 && vbh <= 36 && vbw <= 200) ? vbh : 20;
        int def_w = (vbw > 0 && vbh > 0) ? ((def_h * vbw + vbh / 2) / vbh) : 20;
        if (def_w > 180) { def_h = (def_h * 180) / def_w; def_w = 180; }
        int pct_h = def_h;
        for (int anc = n->parent, d = 0; anc > 0 && d < 3; anc = doc->nodes[anc].parent, d++) {
            if (ls->styles[anc].height.kind == LEN_PX && ls->styles[anc].height.val > 0) {
                pct_h = ls->styles[anc].height.val;
                break;
            }
        }
        int w = resolve_len_px(cs->width, max_w, def_w);
        int h = resolve_len_px(cs->height, pct_h, def_h);
        if (cs->width.kind == LEN_AUTO && cs->height.kind != LEN_AUTO && vbh > 0)
            w = (h * vbw + vbh / 2) / vbh;
        else if (cs->height.kind == LEN_AUTO && cs->width.kind != LEN_AUTO && vbw > 0)
            h = (w * vbh + vbw / 2) / vbw;
        if (w > max_w) { h = (h * max_w) / (w > 0 ? w : 1); w = max_w; }
        if (w > 240 && cs->width.kind == LEN_AUTO) w = 24;
        if (h > 240 && cs->height.kind == LEN_AUTO) h = 24;
        if (w < 1 || h < 1) { *out_w = 0; *out_h = 0; return; }
        *out_w = w; *out_h = h;
        if (!measure_only) {
            n->box_x = (s16)x; n->box_y = (s16)y; n->box_w = (u16)w; n->box_h = (u16)h;
            int slot = ensure_inline_svg_slot(ls, doc, node_idx, w, h, cs->color, ls->cur_eff_bg);
            if (slot >= 0) {
                struct paint_cmd *c = emit_cmd(ls, PCMD_IMAGE);
                if (c) {
                    c->x = x; c->y = y; c->w = w; c->h = h; c->slot_or_node = (s16)slot;
                    c->flags = (u8)((cs->float_clear & FC_INVERT_IMG) ? 1u : 0u);
                }
            }
        }
        return;
    }

    if (n->tag == TAG_CANVAS) {
        int slot = css_canvas_ensure(ls, doc, node_idx, 0, 0);
        struct web_canvas_slot *cv = css_canvas_get(ls, slot);
        int w = resolve_len_px(cs->width, max_w, cv ? cv->w : 300);
        int h = resolve_len_px(cs->height, 480, cv ? cv->h : 150);
        if (w > max_w) { h = (h * max_w) / (w > 0 ? w : 1); w = max_w; }
        *out_w = w; *out_h = h;
        if (!measure_only) {
            n->box_x = (s16)x; n->box_y = (s16)y; n->box_w = (u16)w; n->box_h = (u16)h;
            emit_box_decorations(ls, cs, x, y, w, h);
            if (slot >= 0) {
                struct paint_cmd *c = emit_cmd(ls, PCMD_CANVAS);
                if (c) { c->x = x + cs->bl; c->y = y + cs->bt; c->w = w - cs->bl - cs->br; c->h = h - cs->bt - cs->bb; c->slot_or_node = (s16)slot; }
            }
            if ((n->flags & DOM_F_HAS_CLICK) || dom_attr_has(doc, node_idx, "onclick"))
                add_hit_box(ls, x, y, w, h, node_idx, node_idx, HIT_JS_CLICK, 0);
        }
        return;
    }

    /* Form Controls (<input>, <textarea>, <select>, <button>) */
    if (n->tag == TAG_INPUT || n->tag == TAG_TEXTAREA || n->tag == TAG_SELECT || n->tag == TAG_BUTTON) {
        const char *tp = (n->tag == TAG_INPUT) ? dom_attr_get(doc, node_idx, "type") : 0;
        int is_chk = tp && cl_strcasecmp(tp, "checkbox") == 0;
        int is_rad = tp && cl_strcasecmp(tp, "radio") == 0;
        int is_btn = (n->tag == TAG_BUTTON) ||
                     (tp && (cl_strcasecmp(tp, "submit") == 0 || cl_strcasecmp(tp, "button") == 0 || cl_strcasecmp(tp, "reset") == 0));

        if (is_chk || is_rad) {
            int sz = 16;
            *out_w = sz; *out_h = sz;
            if (!measure_only) {
                n->box_x = (s16)x; n->box_y = (s16)y; n->box_w = (u16)sz; n->box_h = (u16)sz;
                struct paint_cmd *c = emit_cmd(ls, PCMD_INPUT_BOX);
                if (c) { c->x = x; c->y = y; c->w = sz; c->h = sz; c->slot_or_node = (s16)node_idx; c->flags = is_rad ? 2 : 1; }
                add_hit_box(ls, x, y, sz, sz, node_idx, node_idx, is_rad ? HIT_RADIO : HIT_CHECKBOX, 0);
            }
            return;
        }

        char label_buf[128];
        label_buf[0] = 0;
        int svg_icon_child = -1;
        if (is_btn) {
            if (n->tag == TAG_BUTTON) {
                collect_visible_text(doc, ls, node_idx, label_buf, sizeof(label_buf));
                if (!label_buf[0]) {
                    for (int ch = n->first_child; ch >= 0; ch = doc->nodes[ch].next_sib) {
                        if (doc->nodes[ch].type == DOM_ELEMENT && doc->nodes[ch].tag == TAG_SVG &&
                            ls->styles[ch].display != DISP_NONE && !(ls->styles[ch].flags & CS_HIDDEN_VIS)) {
                            for (int sc = doc->nodes[ch].first_child; sc >= 0; sc = doc->nodes[sc].next_sib) {
                                u8 stg = doc->nodes[sc].tag;
                                if (doc->nodes[sc].type == DOM_ELEMENT &&
                                    (stg == TAG_RECT || stg == TAG_CIRCLE || stg == TAG_LINE)) {
                                    svg_icon_child = ch;
                                    break;
                                }
                            }
                            if (svg_icon_child >= 0) break;
                        }
                    }
                }
            } else {
                const char *v = dom_input_value(doc, node_idx);
                if (v && v[0]) { int l = cl_strlen(v); if (l > 120) l = 120; cl_memcpy(label_buf, v, (u32)l); label_buf[l] = 0; }
                else {
                    const char *def = (tp && cl_strcasecmp(tp, "reset") == 0) ? "Reset" : "Submit";
                    cl_memcpy(label_buf, def, (u32)cl_strlen(def) + 1);
                }
            }
        } else if (n->tag == TAG_SELECT) {
            int idx_opt = 0, chosen = n->selected_idx;
            for (int ch = n->first_child; ch >= 0; ch = doc->nodes[ch].next_sib) {
                if (doc->nodes[ch].type != DOM_ELEMENT) continue;
                if (doc->nodes[ch].tag == TAG_OPTION) {
                    if (idx_opt == 0 || idx_opt == chosen || (chosen < 0 && dom_attr_has(doc, ch, "selected"))) {
                        dom_get_text_content(doc, ch, label_buf, sizeof(label_buf));
                        if (chosen < 0 && dom_attr_has(doc, ch, "selected")) n->selected_idx = (s16)idx_opt;
                    }
                    idx_opt++;
                } else if (doc->nodes[ch].tag == TAG_OPTGROUP) {
                    for (int og = doc->nodes[ch].first_child; og >= 0; og = doc->nodes[og].next_sib) {
                        if (doc->nodes[og].type == DOM_ELEMENT && doc->nodes[og].tag == TAG_OPTION) {
                            if (idx_opt == 0 || idx_opt == chosen || (chosen < 0 && dom_attr_has(doc, og, "selected"))) {
                                dom_get_text_content(doc, og, label_buf, sizeof(label_buf));
                                if (chosen < 0 && dom_attr_has(doc, og, "selected")) n->selected_idx = (s16)idx_opt;
                            }
                            idx_opt++;
                        }
                    }
                }
            }
            if (n->selected_idx < 0) n->selected_idx = 0;
        }

        /* Collapse empty unlabeled icon-only <button> elements cleanly so SPA toolbars don't draw blank gray boxes */
        if (n->tag == TAG_BUTTON && !label_buf[0] && svg_icon_child < 0) {
            *out_w = 0; *out_h = 0;
            return;
        }

        int lh = font_line_height(cs->font_size);
        int text_w = label_buf[0]
            ? font_measure_utf8(label_buf, cl_strlen(label_buf), cs->font_size, (cs->flags & CS_BOLD) != 0, 0)
            : (svg_icon_child >= 0 ? 18 : 12);
        int auto_w = text_w + cs->pl + cs->pr + cs->bl + cs->br + (n->tag == TAG_SELECT ? 28 : 4);
        if (n->tag == TAG_SELECT && auto_w < text_w + 30) auto_w = text_w + 30;
        if (!is_btn && n->tag != TAG_SELECT && auto_w < 180) auto_w = 180;
        int w = resolve_len_px(cs->width, max_w, auto_w);
        if (w > max_w) w = max_w;
        int auto_h = lh + cs->pt + cs->pb + cs->bt + cs->bb;
        int h = resolve_len_px(cs->height, 300, auto_h);
        if (h < auto_h && n->tag != TAG_TEXTAREA && cs->height.kind == LEN_AUTO) h = auto_h;

        *out_w = w; *out_h = h;
        if (!measure_only) {
            n->box_x = (s16)x; n->box_y = (s16)y; n->box_w = (u16)w; n->box_h = (u16)h;
            emit_box_decorations(ls, cs, x, y, w, h);
            if (svg_icon_child >= 0 && !label_buf[0]) {
                int sw = 0, sh = 0;
                layout_replaced_widget(ls, doc, svg_icon_child, 0, 0, w, 1, &sw, &sh);
                layout_replaced_widget(ls, doc, svg_icon_child, x + (w - sw) / 2, y + (h - sh) / 2, w, 0, &sw, &sh);
            } else {
                struct paint_cmd *c = emit_cmd(ls, PCMD_INPUT_BOX);
                if (c) {
                    u16 btn_bg = (cs->bg_color != CSS_COLOR_NONE) ? cs->bg_color : ls->cur_eff_bg;
                    u16 btn_fg = cs->color;
                    int lf = rgb555_luma(btn_fg), lb = rgb555_luma(btn_bg);
                    int df = lf > lb ? (lf - lb) : (lb - lf);
                    int min_df = (is_btn || n->tag == TAG_SELECT) ? 76 : 42;
                    if (df < min_df) btn_fg = (lb < 115) ? CSS_RGB(236, 240, 245) : CSS_RGB(24, 32, 44);
                    c->x = x; c->y = y; c->w = w; c->h = h;
                    c->font_size = cs->font_size;
                    c->col1 = btn_fg;
                    c->slot_or_node = (s16)node_idx;
                    c->flags = is_btn ? 3 : (n->tag == TAG_SELECT ? 4 : 0);
                    if ((is_btn || n->tag == TAG_SELECT) && label_buf[0]) {
                        u32 loff = css_intern(ls, label_buf, cl_strlen(label_buf));
                        c->text_off = 0x80000000u | loff;
                        c->text_len = (u16)cl_strlen(label_buf);
                    }
                }
            }
            u8 hk = is_btn ? HIT_BUTTON : (n->tag == TAG_SELECT ? HIT_SELECT : HIT_INPUT_TEXT);
            add_hit_box(ls, x, y, w, h, node_idx, node_idx, hk, 0);
        }
        return;
    }

    *out_w = 0; *out_h = 0;
}

static int is_inline_element(const struct dom_doc *doc, const struct layout_state *ls, int idx)
{
    const struct dom_node *n = &doc->nodes[idx];
    if (n->type == DOM_TEXT) return 1;
    if (n->type != DOM_ELEMENT) return 1;
    if (n->tag == TAG_BR || n->tag == TAG_WBR) return 1;
    u8 d = ls->styles[idx].display;
    return d == DISP_INLINE || d == DISP_INLINE_BLOCK || d == DISP_NONE;
}

/* Stream inline text + inline children into `fl` with clean word-wrapping */
static void flow_inline_subtree(struct inline_flow *fl, int node_idx)
{
    struct dom_doc *doc = fl->doc;
    struct layout_state *ls = fl->ls;
    struct dom_node *n = &doc->nodes[node_idx];

    if (n->type == DOM_COMMENT) return;

    if (n->type == DOM_TEXT) {
        int p = n->parent >= 0 ? n->parent : 0;
        const struct computed_style *cs = &ls->styles[p];
        if (cs->display == DISP_NONE || (cs->flags & CS_HIDDEN_VIS)) return;
        if (cs->text_transform & TT_HIDE_TEXT) {
            int lh = cs->line_height_px ? (int)cs->line_height_px : font_line_height(cs->font_size);
            if (lh < (int)cs->font_size + 2) lh = (int)cs->font_size + 2;
            if (fl->line_h < lh) fl->line_h = lh;
            fl->at_line_start = 0;
            return;
        }

        const char *txt = dom_str(doc, n->name_or_text);
        int tlen = cl_strlen(txt);
        if (tlen <= 0) return;

        int lh = cs->line_height_px ? (int)cs->line_height_px : font_line_height(cs->font_size);
        if (lh < (int)cs->font_size + 2) lh = (int)cs->font_size + 2;
        int bold = (cs->flags & CS_BOLD) != 0;
        int mono = (cs->flags & CS_MONO) != 0;
        int pre = (cs->white_space == WS_PRE || cs->white_space == WS_PRE_WRAP);
        int nowrap = (cs->white_space == WS_NOWRAP || cs->white_space == WS_PRE);

        int act_node = -1; u8 hkind = HIT_NONE; u32 href = 0;
        if (!fl->measure_only) find_interactive_target(doc, p, &act_node, &hkind, &href);

        int i = 0;
        while (i < tlen) {
            if (pre && txt[i] == '\n') {
                flow_newline(fl, lh);
                i++;
                continue;
            }
            if (!pre && cl_isspace((u8)txt[i])) {
                while (i < tlen && cl_isspace((u8)txt[i])) i++;
                if (!fl->at_line_start) {
                    int spw = font_measure_utf8(" ", 1, cs->font_size, bold, mono);
                    if (!nowrap && fl->cur_x + spw > fl->x0 + fl->max_w) {
                        flow_newline(fl, lh);
                    } else {
                        /* Extend previous word's underline seamlessly across intra-link spaces */
                        if (!fl->measure_only && (cs->flags & CS_UNDERLINE) && fl->ls->cmd_count > fl->line_cmd_start) {
                            struct paint_cmd *prev = &fl->ls->cmds[fl->ls->cmd_count - 1];
                            if (prev->kind == PCMD_TEXT && (prev->flags & CS_UNDERLINE) && prev->x + prev->w == fl->cur_x)
                                prev->w += spw;
                        }
                        fl->cur_x += spw;
                    }
                }
                continue;
            }

            /* Next word or run */
            int ws = i;
            if (pre) {
                while (i < tlen && txt[i] != '\n' && (txt[i] != ' ' || nowrap)) {
                    if (txt[i] == ' ' && !nowrap) break;
                    i++;
                }
                if (i == ws && i < tlen && txt[i] == ' ') {
                    while (i < tlen && txt[i] == ' ') i++;
                }
            } else {
                while (i < tlen && !cl_isspace((u8)txt[i])) {
                    /* Allow CSS soft-wrap opportunities right after intra-word '-' or UTF-8 en/em-dash '–'/'—' */
                    if (txt[i] == '-' && i > ws + 1 && i + 1 < tlen && !cl_isspace((u8)txt[i + 1]) &&
                        !(cl_isdigit((u8)txt[i - 1]) && cl_isdigit((u8)txt[i + 1]))) {
                        i++;
                        break;
                    }
                    if ((u8)txt[i] == 0xE2u && i + 2 < tlen && (u8)txt[i + 1] == 0x80u &&
                        ((u8)txt[i + 2] == 0x93u || (u8)txt[i + 2] == 0x94u) && i > ws) {
                        i += 3;
                        break;
                    }
                    i++;
                }
            }
            int wlen = i - ws;
            if (wlen <= 0) continue;

            /* Optional CSS text-transform (measured accurately in both measure_only and paint passes!) */
            u32 str_ref = (u32)((txt + ws) - doc->str_pool);
            const char *word_ptr = txt + ws;
            char tr[168];
            u8 tt_mode = (u8)(cs->text_transform & TT_MASK);
            if (tt_mode && wlen < 164) {
                for (int k = 0; k < wlen; k++) {
                    u8 b0 = (u8)word_ptr[k];
                    if ((b0 == 0xC3u || b0 == 0xC4u || b0 == 0xC5u) && k + 1 < wlen) {
                        u8 b1 = (u8)word_ptr[k + 1];
                        int do_up = (tt_mode == 1) || (tt_mode == 3 && k == 0);
                        int do_lo = (tt_mode == 2);
                        if (b0 == 0xC3u) {
                            if (do_up && b1 >= 0xA0u && b1 <= 0xBEu && b1 != 0xB7u) b1 -= 0x20u;
                            else if (do_lo && b1 >= 0x80u && b1 <= 0x9Eu && b1 != 0x97u) b1 += 0x20u;
                        } else if (b0 == 0xC4u) {
                            if (do_up && (b1 == 0x85u || b1 == 0x87u || b1 == 0x99u)) b1 -= 1u;
                            else if (do_lo && (b1 == 0x84u || b1 == 0x86u || b1 == 0x98u)) b1 += 1u;
                        } else if (b0 == 0xC5u) {
                            if (do_up && (b1 == 0x82u || b1 == 0x84u || b1 == 0x9Bu || b1 == 0xBAu || b1 == 0xBCu)) b1 -= 1u;
                            else if (do_lo && (b1 == 0x81u || b1 == 0x83u || b1 == 0x9Au || b1 == 0xB9u || b1 == 0xBBu)) b1 += 1u;
                        }
                        tr[k] = (char)b0;
                        tr[k + 1] = (char)b1;
                        k++;
                        continue;
                    }
                    char ch = (char)b0;
                    if (tt_mode == 1 && ch >= 'a' && ch <= 'z') ch = (char)(ch - 32);
                    else if (tt_mode == 2 && ch >= 'A' && ch <= 'Z') ch = (char)(ch + 32);
                    else if (tt_mode == 3 && k == 0 && ch >= 'a' && ch <= 'z') ch = (char)(ch - 32);
                    tr[k] = ch;
                }
                tr[wlen] = 0;
                word_ptr = tr;
                if (!fl->measure_only) {
                    u32 ioff = css_intern(ls, tr, wlen);
                    if (ioff) { str_ref = 0x80000000u | ioff; word_ptr = ls->css_str + ioff; }
                }
            }

            int ww = font_measure_utf8(word_ptr, wlen, cs->font_size, bold, mono);
            int punct_hang = (wlen <= 2 && (word_ptr[0] == ',' || word_ptr[0] == '.' || word_ptr[0] == ';' ||
                              word_ptr[0] == ':' || word_ptr[0] == ')' || word_ptr[0] == ']' ||
                              word_ptr[0] == '?' || word_ptr[0] == '!')) ? (ws == 0 ? 32 : 14) : 0;
            if (!nowrap && !fl->at_line_start && fl->cur_x + ww > fl->x0 + fl->max_w + punct_hang) {
                flow_newline(fl, lh);
            }
            /* overflow-wrap: break-word fallback when a single long word overflows a narrow column */
            if (!pre && !nowrap && !tt_mode && fl->at_line_start && fl->max_w >= 28 && fl->max_w <= 128 &&
                ww > fl->max_w + 1 && wlen >= 6) {
                while (wlen > 3 && ww > fl->max_w) {
                    do { wlen--; i--; } while (wlen > 1 && (((u8)txt[ws + wlen] & 0xC0u) == 0x80u));
                    ww = font_measure_utf8(word_ptr, wlen, cs->font_size, bold, mono);
                }
            }

            int is_sub_sup = (cs->ext_flags & (CSX_SUP | CSX_SUB)) != 0;
            int glh = font_line_height(cs->font_size);
            int line_need = is_sub_sup ? glh : lh;
            if (line_need > fl->line_h) fl->line_h = line_need;
            if (!fl->measure_only) {
                int has_inline_bg = (cs->bg_color != CSS_COLOR_NONE && doc->nodes[p].tag != TAG_BODY &&
                                     cs->display == DISP_INLINE);
                if (has_inline_bg) {
                    struct paint_cmd *bg = emit_cmd(ls, PCMD_RECT);
                    if (bg) { bg->x = fl->cur_x - 1; bg->y = fl->cur_y; bg->w = ww + 2; bg->h = lh; bg->col1 = cs->bg_color; }
                }
                u16 eff_bg = has_inline_bg ? cs->bg_color : ls->cur_eff_bg;
                u16 fg = cs->color;
                int l_fg = rgb555_luma(fg);
                int l_bg = rgb555_luma(eff_bg);
                int diff = l_fg > l_bg ? (l_fg - l_bg) : (l_bg - l_fg);
                if (diff < 42) {
                    fg = (l_bg < 115) ? CSS_RGB(236, 240, 245) : CSS_RGB(24, 32, 44);
                }
                int ty_cmd = fl->cur_y;
                int th_cmd = lh;
                if (cs->ext_flags & CSX_SUP) {
                    ty_cmd = fl->cur_y - 2;
                    th_cmd = glh;
                } else if (cs->ext_flags & CSX_SUB) {
                    ty_cmd = fl->cur_y + (fl->line_h > glh ? (fl->line_h - glh) : 4) + 2;
                    th_cmd = glh;
                }
                struct paint_cmd *tc = emit_cmd(ls, PCMD_TEXT);
                if (tc) {
                    tc->x = fl->cur_x; tc->y = ty_cmd; tc->w = ww; tc->h = th_cmd;
                    tc->font_size = cs->font_size;
                    tc->flags = (u8)(cs->flags & (CS_BOLD | CS_ITALIC | CS_UNDERLINE | CS_STRIKE | CS_MONO));
                    tc->col1 = fg;
                    tc->text_off = str_ref;
                    tc->text_len = (u16)wlen;
                }
                if (hkind != HIT_NONE) {
                    add_hit_box(ls, fl->cur_x, ty_cmd, ww, th_cmd, p, act_node, hkind, href);
                }
            }
            fl->cur_x += ww;
            fl->at_line_start = 0;
        }
        return;
    }

    /* DOM_ELEMENT */
    const struct computed_style *cs = &ls->styles[node_idx];
    if (cs->display == DISP_NONE) return;

    if (n->tag == TAG_BR) {
        int br_lh = cs->line_height_px ? (int)cs->line_height_px : font_line_height(cs->font_size);
        flow_newline(fl, br_lh);
        return;
    }
    if (n->tag == TAG_WBR) return;

    /* Replaced widgets (`<img>`, `<svg>`, `<canvas>`, `<input>`, `<button>`, `<select>`, `<textarea>`) */
    if (n->tag == TAG_IMG || n->tag == TAG_SVG || n->tag == TAG_CANVAS ||
        n->tag == TAG_INPUT || n->tag == TAG_TEXTAREA || n->tag == TAG_SELECT || n->tag == TAG_BUTTON) {
        int ww = 0, wh = 0;
        layout_replaced_widget(ls, doc, node_idx, 0, 0, fl->max_w, 1, &ww, &wh);
        if (ww <= 0 && wh <= 0) return;
        int total_w = cs->ml + ww + cs->mr;
        if (!fl->at_line_start && fl->cur_x + total_w > fl->x0 + fl->max_w) {
            flow_newline(fl, fl->line_h ? fl->line_h : wh);
        }
        int wx = fl->cur_x + cs->ml;
        int wy = fl->cur_y + cs->mt;
        if (!fl->measure_only) {
            layout_replaced_widget(ls, doc, node_idx, wx, wy, fl->max_w, 0, &ww, &wh);
            /* Wrap `<a><img></a>` in clickable hit box too */
            int act = -1; u8 hk = HIT_NONE; u32 href = 0;
            find_interactive_target(doc, node_idx, &act, &hk, &href);
            if (hk == HIT_LINK) add_hit_box(ls, wx, wy, ww, wh, node_idx, act, hk, href);
        }
        int line_need = cs->mt + wh + cs->mb;
        if (line_need > fl->line_h) fl->line_h = line_need;
        fl->cur_x += total_w;
        fl->at_line_start = 0;
        return;
    }

    /* Inline-block container (e.g. nav pill, badge, button-styled `<a>`) */
    if (cs->display == DISP_INLINE_BLOCK) {
        int probe_w = 0;
        int max_ib_w = resolve_len_px(cs->width, fl->max_w, fl->max_w);
        int probe_h = layout_block_node(ls, doc, node_idx, 0, 0, max_ib_w, 1, &probe_w);
        int box_w = (cs->width.kind != LEN_AUTO) ? max_ib_w : probe_w;
        if (box_w > fl->max_w) box_w = fl->max_w;
        int total_w = cs->ml + box_w + cs->mr;
        if (!fl->at_line_start && fl->cur_x + total_w > fl->x0 + fl->max_w) {
            flow_newline(fl, fl->line_h ? fl->line_h : probe_h);
        }
        if (!fl->measure_only) {
            int dummy_w = 0;
            int actual_h = layout_block_node(ls, doc, node_idx, fl->cur_x, fl->cur_y, box_w + cs->ml + cs->mr, 0, &dummy_w);
            if (actual_h > fl->line_h) fl->line_h = actual_h;
        } else {
            if (probe_h > fl->line_h) fl->line_h = probe_h;
        }
        fl->cur_x += total_w;
        fl->at_line_start = 0;
        return;
    }

    /* CSS2.1 block-in-inline split: when an inline wrapper (<react-partial>, <turbo-frame>, <a>, <span>)
       contains a block/flex/table/list-item child, flush the inline line and lay it out as a real block! */
    if (cs->display == DISP_BLOCK || cs->display == DISP_FLEX || cs->display == DISP_TABLE ||
        cs->display == DISP_LIST_ITEM || n->tag == TAG_TABLE) {
        if (!fl->at_line_start || fl->line_h > 0) flow_finish_line(fl);
        int bw = 0;
        int bh = layout_block_node(ls, doc, node_idx, fl->x0, fl->cur_y, fl->max_w, fl->measure_only, &bw);
        if (bw > fl->max_x_seen) fl->max_x_seen = bw;
        fl->cur_y += bh;
        fl->cur_x = fl->x0;
        fl->line_h = 0;
        fl->line_cmd_start = ls->cmd_count;
        fl->line_hit_start = ls->hit_count;
        fl->at_line_start = 1;
        return;
    }

    /* Plain inline element (`<span>`, `<a>`, `<b>`, `<i>`, `<code>`, ...) */
    int start_x = fl->cur_x, start_y = fl->cur_y;
    fl->cur_x += cs->ml + cs->pl;
    for (int ch = n->first_child; ch >= 0; ch = doc->nodes[ch].next_sib) {
        flow_inline_subtree(fl, ch);
    }
    fl->cur_x += cs->pr + cs->mr;
    if (!fl->measure_only) {
        n->box_x = (s16)start_x;
        n->box_y = (s16)start_y;
        n->box_w = (u16)(fl->cur_x > start_x ? fl->cur_x - start_x : 12);
        n->box_h = (u16)(fl->line_h ? fl->line_h : font_line_height(cs->font_size));
    }
}

/* Lay out an HTML <table> with colspan and proportional column widths */
static int layout_table_node(struct layout_state *ls, struct dom_doc *doc, int tbl_idx,
                             int x, int y, int avail_w, int measure_only, int *out_used_w)
{
    int saved_fc = ls->float_count;
    ls->float_count = 0;

    const struct computed_style *tcs = &ls->styles[tbl_idx];
    int inner_avail = avail_w - tcs->ml - tcs->mr;
    if (inner_avail < 32) inner_avail = avail_w;
    if (tcs->max_width.kind != LEN_AUTO && tcs->max_width.kind != LEN_NONE) {
        int mtw = resolve_len_px(tcs->max_width, inner_avail, inner_avail);
        if (mtw > 0 && mtw < inner_avail) inner_avail = mtw;
    }
    int req_w = resolve_len_px(tcs->width, inner_avail, 0);
    if (req_w > 0 && tcs->min_width.kind != LEN_AUTO && tcs->min_width.kind != LEN_NONE) {
        int mntw = resolve_len_px(tcs->min_width, inner_avail, 0);
        if (mntw > req_w) req_w = mntw;
    }
    if (req_w > inner_avail) req_w = inner_avail;
    int tbl_pad_border = tcs->bl + tcs->br + tcs->pl + tcs->pr;
    if (req_w > tbl_pad_border) req_w -= tbl_pad_border;

    /* Collect all <tr> rows across <thead>, <tbody>, <tfoot>, or direct children */
    s16 rows[256];
    int rcount = 0;
    for (int c1 = doc->nodes[tbl_idx].first_child; c1 >= 0 && rcount < 256; c1 = doc->nodes[c1].next_sib) {
        if (doc->nodes[c1].type != DOM_ELEMENT || ls->styles[c1].display == DISP_NONE) continue;
        u8 tg = doc->nodes[c1].tag;
        if (tg == TAG_TR) {
            rows[rcount++] = (s16)c1;
        } else if (tg == TAG_THEAD || tg == TAG_TBODY || tg == TAG_TFOOT) {
            for (int c2 = doc->nodes[c1].first_child; c2 >= 0 && rcount < 256; c2 = doc->nodes[c2].next_sib) {
                if (doc->nodes[c2].type == DOM_ELEMENT && doc->nodes[c2].tag == TAG_TR && ls->styles[c2].display != DISP_NONE)
                    rows[rcount++] = (s16)c2;
            }
        }
    }

    #define MAX_TBL_COLS 24
    int col_pref[MAX_TBL_COLS];
    int col_min[MAX_TBL_COLS];
    u8  occ_rem[MAX_TBL_COLS];
    cl_memset(col_pref, 0, sizeof(col_pref));
    cl_memset(col_min, 0, sizeof(col_min));
    cl_memset(occ_rem, 0, sizeof(occ_rem));
    int num_cols = 0;

    /* Pass 1: measure preferred width of each column (respecting colspan & rowspan occupancy) */
    for (int r = 0; r < rcount; r++) {
        int col = 0;
        for (int td = doc->nodes[rows[r]].first_child; td >= 0; td = doc->nodes[td].next_sib) {
            if (doc->nodes[td].type != DOM_ELEMENT) continue;
            if (doc->nodes[td].tag != TAG_TD && doc->nodes[td].tag != TAG_TH) continue;
            if (ls->styles[td].display == DISP_NONE) continue;
            while (col < MAX_TBL_COLS && occ_rem[col] > 0) col++;
            if (col >= MAX_TBL_COLS) break;

            int span = 1;
            const char *csa = dom_attr_get(doc, td, "colspan");
            if (csa && cl_isdigit((u8)csa[0])) {
                span = csa[0] - '0';
                if (cl_isdigit((u8)csa[1])) span = span * 10 + (csa[1] - '0');
                if (span < 1) span = 1;
                if (col + span > MAX_TBL_COLS) span = MAX_TBL_COLS - col;
            }
            int eff_span = 1;
            while (eff_span < span && col + eff_span < MAX_TBL_COLS && occ_rem[col + eff_span] == 0)
                eff_span++;
            span = eff_span;

            int rspan = 1;
            const char *rsa = dom_attr_get(doc, td, "rowspan");
            if (rsa && cl_isdigit((u8)rsa[0])) {
                rspan = rsa[0] - '0';
                if (cl_isdigit((u8)rsa[1])) rspan = rspan * 10 + (rsa[1] - '0');
                if (cl_isdigit((u8)rsa[2])) rspan = rspan * 10 + (rsa[2] - '0');
                if (rspan == 0 || r + rspan > rcount) rspan = rcount - r;
                if (rspan < 1) rspan = 1;
                if (rspan > 200) rspan = 200;
            }

            int cw = 0;
            const struct computed_style *ccs = &ls->styles[td];
            if (ccs->width.kind == LEN_PX) cw = ccs->width.val + ccs->pl + ccs->pr;
            else if (ccs->width.kind == LEN_PCT) cw = ((req_w ? req_w : inner_avail) * ccs->width.val) / 1000;
            else {
                layout_block_node(ls, doc, td, 0, 0, inner_avail, 1, &cw);
            }
            if (cw < 16) cw = 16;
            int min_cw = cw <= 56 ? cw + 4 : 44;
            if (cw > 56 && span == 1 && r < 64) {
                int w1 = 0;
                layout_block_node(ls, doc, td, 0, 0, 1, 1, &w1);
                if (w1 + 4 > min_cw) min_cw = w1 + 4;
                int cap_min = (req_w ? req_w : inner_avail) / 2;
                if (cap_min >= 60 && min_cw > cap_min) min_cw = cap_min;
            }
            int share = (cw + span - 1) / span;
            int min_share = (min_cw + span - 1) / span;
            for (int k = 0; k < span && col + k < MAX_TBL_COLS; k++) {
                if (share > col_pref[col + k]) col_pref[col + k] = share;
                if (min_share > col_min[col + k]) col_min[col + k] = min_share;
                occ_rem[col + k] = (u8)rspan;
            }
            col += span;
            if (col > num_cols) num_cols = col;
        }
        int end_occ = 0;
        for (int c = 0; c < MAX_TBL_COLS; c++) {
            if (occ_rem[c] > 0) {
                if (c + 1 > end_occ) end_occ = c + 1;
                occ_rem[c]--;
            }
        }
        if (end_occ > num_cols) num_cols = end_occ;
    }
    if (num_cols == 0) {
        if (out_used_w) *out_used_w = tcs->ml + req_w + tbl_pad_border + tcs->mr;
        ls->float_count = saved_fc;
        return 0;
    }

    int sum_pref = 0, sum_min = 0;
    for (int c = 0; c < num_cols; c++) {
        if (col_min[c] > col_pref[c]) col_pref[c] = col_min[c];
        sum_pref += col_pref[c];
        sum_min += col_min[c];
    }
    int max_cells_w = inner_avail - tbl_pad_border;
    if (max_cells_w < 16) max_cells_w = 16;
    int target_w = req_w > 0 ? req_w : (sum_pref < max_cells_w ? sum_pref : max_cells_w);
    if (target_w > max_cells_w) target_w = max_cells_w;
    if (target_w < sum_min && sum_min <= max_cells_w) target_w = sum_min;

    int col_w[MAX_TBL_COLS];
    int assigned = 0;
    if (sum_pref <= target_w) {
        int extra = req_w > 0 ? (target_w - sum_pref) : 0;
        for (int c = 0; c < num_cols; c++) {
            col_w[c] = col_pref[c] + (sum_pref > 0 ? (col_pref[c] * extra) / sum_pref : 0);
            assigned += col_w[c];
        }
    } else if (sum_min <= target_w) {
        int flex_pool = sum_pref - sum_min;
        int rem = target_w - sum_min;
        for (int c = 0; c < num_cols; c++) {
            int flx = col_pref[c] - col_min[c];
            col_w[c] = col_min[c] + (flex_pool > 0 ? (flx * rem) / flex_pool : (rem / num_cols));
            assigned += col_w[c];
        }
    } else {
        for (int c = 0; c < num_cols; c++) {
            col_w[c] = (sum_min > 0) ? (col_min[c] * target_w) / sum_min : (target_w / num_cols);
            if (col_w[c] < 16) col_w[c] = 16;
            assigned += col_w[c];
        }
    }
    if (req_w > 0 && assigned < target_w && num_cols > 0) {
        col_w[num_cols - 1] += (target_w - assigned);
        assigned = target_w;
    }

    if (out_used_w) *out_used_w = tcs->ml + assigned + tbl_pad_border + tcs->mr;
    if (measure_only) {
        ls->float_count = saved_fc;
        return tcs->mt + rcount * 24 + tcs->bt + tcs->bb + tcs->mb;
    }

    int box_w = assigned + tbl_pad_border;
    int tx = x + tcs->ml;
    if ((tcs->margin_auto == 3) && box_w < avail_w) tx = x + (avail_w - box_w) / 2;
    else if ((tcs->margin_auto == 1) && box_w < avail_w) tx = x + (avail_w - box_w);

    u16 saved_tbl_bg = ls->cur_eff_bg;
    int bg_cmd_idx = ls->cmd_count;
    if (tcs->bg_color != CSS_COLOR_NONE) {
        struct paint_cmd *bg = emit_cmd(ls, PCMD_RECT);
        if (bg) { bg->x = tx; bg->y = y + tcs->mt; bg->w = box_w; bg->col1 = tcs->bg_color; }
        ls->cur_eff_bg = tcs->bg_color;
    } else {
        bg_cmd_idx = -1;
    }

    int cur_y = y + tcs->mt + tcs->bt + tcs->pt;

    /* Optional <caption> */
    for (int c1 = doc->nodes[tbl_idx].first_child; c1 >= 0; c1 = doc->nodes[c1].next_sib) {
        if (doc->nodes[c1].type == DOM_ELEMENT && doc->nodes[c1].tag == TAG_CAPTION) {
            int dummy = 0;
            cur_y += layout_block_node(ls, doc, c1, tx + tcs->bl, cur_y, assigned, 0, &dummy);
        }
    }

    int col_x[MAX_TBL_COLS + 1];
    col_x[0] = tx + tcs->bl + tcs->pl;
    for (int c = 0; c < num_cols; c++)
        col_x[c + 1] = col_x[c] + col_w[c];

    u8  sp_rem[MAX_TBL_COLS];
    u8  sp_lead[MAX_TBL_COLS];
    s16 sp_td[MAX_TBL_COLS];
    s32 sp_bgi[MAX_TBL_COLS];
    s32 sp_x[MAX_TBL_COLS];
    s32 sp_y[MAX_TBL_COLS];
    s32 sp_w[MAX_TBL_COLS];
    s32 sp_need_h[MAX_TBL_COLS];
    cl_memset(sp_rem, 0, sizeof(sp_rem));
    cl_memset(sp_lead, 0, sizeof(sp_lead));

    for (int r = 0; r < rcount; r++) {
        int tr = rows[r];
        const struct computed_style *rcs = &ls->styles[tr];
        u16 saved_row_bg = ls->cur_eff_bg;
        int any_active_span = 0;
        for (int c = 0; c < num_cols; c++) if (sp_rem[c] > 0) { any_active_span = 1; break; }

        int tr_bg_first = ls->cmd_count, tr_bg_cnt = 0;
        if (rcs->bg_color != CSS_COLOR_NONE) {
            if (!any_active_span) {
                struct paint_cmd *rbg = emit_cmd(ls, PCMD_RECT);
                if (rbg) { rbg->x = tx + tcs->bl; rbg->y = cur_y; rbg->w = assigned; rbg->col1 = rcs->bg_color; tr_bg_cnt = 1; }
            } else {
                int c = 0;
                while (c < num_cols) {
                    while (c < num_cols && sp_rem[c] > 0) c++;
                    if (c >= num_cols) break;
                    int cs0 = c;
                    while (c < num_cols && sp_rem[c] == 0) c++;
                    struct paint_cmd *rbg = emit_cmd(ls, PCMD_RECT);
                    if (rbg) {
                        rbg->x = col_x[cs0]; rbg->y = cur_y;
                        rbg->w = col_x[c] - col_x[cs0]; rbg->col1 = rcs->bg_color;
                        tr_bg_cnt++;
                    }
                }
            }
            ls->cur_eff_bg = rcs->bg_color;
        }
        int row_h = 0;
        int col = 0;
        int cell_bg_idxs[MAX_TBL_COLS];
        int cell_tds[MAX_TBL_COLS];
        int cell_xs[MAX_TBL_COLS];
        int cell_ws[MAX_TBL_COLS];
        int cell_count = 0;

        for (int td = doc->nodes[tr].first_child; td >= 0; td = doc->nodes[td].next_sib) {
            if (doc->nodes[td].type != DOM_ELEMENT) continue;
            if (doc->nodes[td].tag != TAG_TD && doc->nodes[td].tag != TAG_TH) continue;
            if (ls->styles[td].display == DISP_NONE) continue;
            while (col < num_cols && sp_rem[col] > 0) col++;
            if (col >= num_cols) break;

            int span = 1;
            const char *csa = dom_attr_get(doc, td, "colspan");
            if (csa && cl_isdigit((u8)csa[0])) {
                span = csa[0] - '0';
                if (cl_isdigit((u8)csa[1])) span = span * 10 + (csa[1] - '0');
                if (span < 1) span = 1;
                if (col + span > num_cols) span = num_cols - col;
            }
            int eff_span = 1;
            while (eff_span < span && col + eff_span < num_cols && sp_rem[col + eff_span] == 0)
                eff_span++;
            span = eff_span;

            int rspan = 1;
            const char *rsa = dom_attr_get(doc, td, "rowspan");
            if (rsa && cl_isdigit((u8)rsa[0])) {
                rspan = rsa[0] - '0';
                if (cl_isdigit((u8)rsa[1])) rspan = rspan * 10 + (rsa[1] - '0');
                if (cl_isdigit((u8)rsa[2])) rspan = rspan * 10 + (rsa[2] - '0');
                if (rspan == 0 || r + rspan > rcount) rspan = rcount - r;
                if (rspan < 1) rspan = 1;
                if (rspan > 200) rspan = 200;
            }

            int cx = col_x[col];
            int cw = col_x[col + span] - cx;
            int bgi = ls->cmd_count;
            int dummy = 0;
            int ch = layout_block_node(ls, doc, td, cx, cur_y, cw, 0, &dummy);
            /* Clip any unbreakable token inside narrow table cells so text never bleeds across cell borders */
            int cell_rx1 = cx + cw - 2;
            for (int ci = bgi; ci < ls->cmd_count; ci++) {
                struct paint_cmd *pc = &ls->cmds[ci];
                if (pc->kind == PCMD_TEXT && pc->x < cell_rx1 && pc->x + pc->w > cell_rx1) {
                    pc->w = cell_rx1 - pc->x;
                    pc->flags |= CS_OVERFLOW_HID;
                }
            }

            if (rspan == 1) {
                cell_bg_idxs[cell_count] = bgi;
                cell_tds[cell_count] = td;
                cell_xs[cell_count] = cx;
                cell_ws[cell_count] = cw;
                if (ch > row_h) row_h = ch;
                cell_count++;
            } else {
                for (int k = 0; k < span; k++) {
                    sp_rem[col + k] = (u8)rspan;
                    sp_lead[col + k] = (u8)(k == 0 ? 1u : 0u);
                }
                sp_td[col] = (s16)td;
                sp_bgi[col] = bgi;
                sp_x[col] = cx;
                sp_y[col] = cur_y;
                sp_w[col] = cw;
                sp_need_h[col] = ch;
            }
            col += span;
        }

        /* Ensure row_h accommodates multi-row cells finishing on this row (or empty spanned rows) */
        for (int c = 0; c < num_cols; c++) {
            if (sp_rem[c] > 0 && sp_lead[c]) {
                if (sp_rem[c] == 1) {
                    if (sp_need_h[c] > row_h) row_h = sp_need_h[c];
                } else if (cell_count == 0) {
                    int share_h = (sp_need_h[c] + sp_rem[c] - 1) / sp_rem[c];
                    if (share_h > row_h) row_h = share_h;
                }
            }
        }
        if (row_h == 0 && cell_count == 0) row_h = 20;

        for (int bi = 0; bi < tr_bg_cnt; bi++) {
            if (tr_bg_first + bi < ls->cmd_count)
                ls->cmds[tr_bg_first + bi].h = row_h;
        }
        for (int k = 0; k < cell_count; k++) {
            int bgi = cell_bg_idxs[k];
            int td = cell_tds[k];
            const struct computed_style *ccs = &ls->styles[td];
            if (bgi >= 0 && bgi < ls->cmd_count &&
                (ls->cmds[bgi].kind == PCMD_RECT || ls->cmds[bgi].kind == PCMD_ROUND_RECT || ls->cmds[bgi].kind == PCMD_GRAD_RECT) &&
                ls->cmds[bgi].x == cell_xs[k] && ls->cmds[bgi].w == cell_ws[k] && ls->cmds[bgi].h < row_h) {
                ls->cmds[bgi].h = row_h;
            }
            if (!(ccs->flags & CS_HIDDEN_VIS) && ccs->border_color != CSS_COLOR_NONE &&
                (ccs->bt || ccs->br || ccs->bb || ccs->bl)) {
                struct computed_style bonly = *ccs;
                bonly.bg_color = CSS_COLOR_NONE;
                emit_box_decorations(ls, &bonly, cell_xs[k], cur_y, cell_ws[k], row_h);
            }
            doc->nodes[td].box_h = (u16)(row_h > 65535 ? 65535 : row_h);
        }

        /* Advance active rowspan cells and stretch background + borders when a rowspan finishes */
        for (int c = 0; c < num_cols; c++) {
            if (sp_rem[c] > 0) {
                if (sp_lead[c]) {
                    sp_need_h[c] -= row_h;
                    if (sp_need_h[c] < 0) sp_need_h[c] = 0;
                    if (sp_rem[c] == 1) {
                        int total_h = (cur_y + row_h) - sp_y[c];
                        int bgi = sp_bgi[c];
                        int td = sp_td[c];
                        const struct computed_style *ccs = &ls->styles[td];
                        if (bgi >= 0 && bgi < ls->cmd_count &&
                            (ls->cmds[bgi].kind == PCMD_RECT || ls->cmds[bgi].kind == PCMD_ROUND_RECT || ls->cmds[bgi].kind == PCMD_GRAD_RECT) &&
                            ls->cmds[bgi].x == sp_x[c] && ls->cmds[bgi].w == sp_w[c] && ls->cmds[bgi].h < total_h) {
                            ls->cmds[bgi].h = total_h;
                        }
                        if (!(ccs->flags & CS_HIDDEN_VIS) && ccs->border_color != CSS_COLOR_NONE &&
                            (ccs->bt || ccs->br || ccs->bb || ccs->bl)) {
                            struct computed_style bonly = *ccs;
                            bonly.bg_color = CSS_COLOR_NONE;
                            emit_box_decorations(ls, &bonly, sp_x[c], sp_y[c], sp_w[c], total_h);
                        }
                        doc->nodes[td].box_h = (u16)(total_h > 65535 ? 65535 : total_h);
                        sp_lead[c] = 0;
                    }
                }
                sp_rem[c]--;
            }
        }

        doc->nodes[tr].box_x = (s16)tx; doc->nodes[tr].box_y = (s16)cur_y;
        doc->nodes[tr].box_w = (u16)box_w; doc->nodes[tr].box_h = (u16)row_h;
        cur_y += row_h;
        ls->cur_eff_bg = saved_row_bg;
    }

    cur_y += tcs->pb + tcs->bb;
    int box_h = cur_y - (y + tcs->mt);
    if (bg_cmd_idx >= 0 && bg_cmd_idx < ls->cmd_count) ls->cmds[bg_cmd_idx].h = box_h;
    if (tcs->border_color != CSS_COLOR_NONE && (tcs->bt || tcs->bb || tcs->bl || tcs->br)) {
        struct computed_style bonly = *tcs;
        bonly.bg_color = CSS_COLOR_NONE;
        emit_box_decorations(ls, &bonly, tx, y + tcs->mt, box_w, box_h);
    }
    doc->nodes[tbl_idx].box_x = (s16)tx;
    doc->nodes[tbl_idx].box_y = (s16)(y + tcs->mt);
    doc->nodes[tbl_idx].box_w = (u16)box_w;
    doc->nodes[tbl_idx].box_h = (u16)box_h;
    ls->cur_eff_bg = saved_tbl_bg;
    ls->float_count = saved_fc;
    return tcs->mt + box_h + tcs->mb;
}

static int layout_flex_abs_items(struct layout_state *ls, struct dom_doc *doc,
                                 const s16 *abs_items, int acount,
                                 int content_x, int content_y, int content_w, int flex_h,
                                 int has_bg_photo, const struct computed_style *pcs,
                                 int measure_only, int *io_max_w, int *io_extra_h)
{
    int max_ah = 0;
    int box_h = flex_h;
    if (pcs->height.kind == LEN_PX && pcs->height.val > box_h)
        box_h = pcs->height.val;
    int eff_w = content_w > 4 ? content_w : 36;
    for (int i = 0; i < acount; i++) {
        int ach = abs_items[i];
        const struct computed_style *acs = &ls->styles[ach];
        int stretch_x = ((acs->text_transform & (TT_HAS_LEFT | TT_RIGHT_OFF)) == (TT_HAS_LEFT | TT_RIGHT_OFF)) &&
                        acs->width.kind == LEN_AUTO;
        int aw = 0;
        int ah = layout_block_node(ls, doc, ach, 0, 0, eff_w, 1, &aw);
        if (aw > *io_max_w) *io_max_w = aw;
        if (ah > max_ah) max_ah = ah;

        /* Auto-height vertical icon buttons with bottom-anchored label (e.g. Bell + Powiadomienia) */
        int cur_box_h = box_h;
        if (!has_bg_photo && (acs->text_transform & TT_BOTTOM_OFF) &&
            pcs->flex_dir == FLEX_COL && pcs->height.kind == LEN_AUTO && flex_h > 0 && flex_h <= 48 && ah <= 26) {
            cur_box_h = flex_h + ah + 2;
            if (io_extra_h && (ah + 2) > *io_extra_h) *io_extra_h = ah + 2;
        }

        if (!measure_only) {
            int ax = content_x + acs->left_off;
            if (acs->text_transform & TT_LEFT_50)
                ax = content_x + eff_w / 2 - ((acs->text_transform & TT_TRANS_X50) ? aw / 2 : 0);
            else if (stretch_x)
                ax = content_x + acs->left_off;
            else if (acs->text_transform & TT_RIGHT_OFF)
                ax = content_x + eff_w - aw - acs->left_off;
            else if (acs->margin_auto && acs->left_off == 0 && eff_w > aw)
                ax = content_x + (eff_w - aw) / 2;

            int ay = content_y + acs->top_off;
            if (acs->text_transform & TT_BOTTOM_OFF) {
                if (acs->top_off == -30000)
                    ay = content_y - ah - 4;
                else
                    ay = content_y + (cur_box_h > ah ? (cur_box_h - ah - acs->top_off) : 0);
            } else if (acs->margin_auto && acs->top_off == 0 && cur_box_h > ah)
                ay = content_y + (cur_box_h - ah) / 2;

            int lay_w = stretch_x ? eff_w : ((acs->width.kind == LEN_AUTO && aw > 0 && aw < eff_w) ? (aw + 4) : eff_w);
            u16 saved_bg = ls->cur_eff_bg;
            if (has_bg_photo && (acs->text_transform & TT_BOTTOM_OFF) && ah >= 18) {
                if (acs->bg_color == CSS_COLOR_NONE) {
                    struct paint_cmd *sc = emit_cmd(ls, PCMD_GRAD_RECT);
                    if (sc) {
                        int pad_top = ah >= 36 ? 10 : 4;
                        sc->x = content_x;
                        sc->y = ay > content_y + pad_top ? (ay - pad_top) : ay;
                        sc->w = eff_w;
                        sc->h = (content_y + cur_box_h) - sc->y;
                        if (sc->h < ah) sc->h = ah;
                        sc->col1 = CSS_RGB(28, 33, 44);
                        sc->col2 = CSS_RGB(12, 15, 22);
                    }
                }
                ls->cur_eff_bg = CSS_RGB(18, 22, 30);
            }
            int dummy_w = 0;
            layout_block_node(ls, doc, ach, ax, ay, lay_w, 0, &dummy_w);
            ls->cur_eff_bg = saved_bg;
        }
    }
    return max_ah;
}

/* Lay out a flex container (`display: flex` row or column, wrap, gap, justify, align) */
static int layout_flex_children(struct layout_state *ls, struct dom_doc *doc, int parent_idx,
                                int content_x, int content_y, int content_w, int measure_only, int *out_max_w)
{
    int saved_fc = ls->float_count;
    ls->float_count = 0;

    const struct computed_style *pcs = &ls->styles[parent_idx];
    s16 items[64];
    s16 abs_items[16];
    int icount = 0, acount = 0;
    for (int ch = doc->nodes[parent_idx].first_child; ch >= 0 && icount < 64; ch = doc->nodes[ch].next_sib) {
        const struct dom_node *cn = &doc->nodes[ch];
        if (cn->type == DOM_COMMENT) continue;
        if (cn->type == DOM_TEXT) {
            const char *t = dom_str(doc, cn->name_or_text);
            int non_ws = 0;
            for (int k = 0; t[k]; k++) if (!cl_isspace((u8)t[k])) { non_ws = 1; break; }
            if (!non_ws) continue;
        }
        if (cn->type == DOM_ELEMENT) {
            if (ls->styles[ch].display == DISP_NONE) continue;
            if (ls->styles[ch].position == POS_ABSOLUTE || ls->styles[ch].position == POS_FIXED) {
                if (acount < 16) abs_items[acount++] = (s16)ch;
                continue;
            }
        }
        items[icount++] = (s16)ch;
    }
    if (icount == 0) {
        int mw = 0, ah = 0, exh = 0;
        if (acount > 0)
            ah = layout_flex_abs_items(ls, doc, abs_items, acount, content_x, content_y, content_w, 0, 0, pcs, measure_only, &mw, &exh);
        if (out_max_w) *out_max_w = mw;
        ls->float_count = saved_fc;
        return (pcs->height.kind == LEN_AUTO && pcs->aspect_w == 0) ? ah : 0;
    }

    int flex_cmd_s = ls->cmd_count;
    if (pcs->flex_dir == FLEX_COL) {
        int cy = content_y, max_w = 0;
        for (int i = 0; i < icount; i++) {
            int ch = items[i], uw = 0;
            if (doc->nodes[ch].type == DOM_TEXT) {
                struct inline_flow fl;
                cl_memset(&fl, 0, sizeof(fl));
                fl.ls = ls; fl.doc = doc; fl.base_x0 = content_x; fl.base_max_w = content_w;
                fl.x0 = content_x; fl.cur_x = content_x; fl.cur_y = cy;
                fl.max_w = content_w;
                fl.text_align = (pcs->align_items == FALIGN_CENTER) ? ALIGN_CENTER : pcs->text_align;
                fl.at_line_start = 1;
                fl.line_cmd_start = ls->cmd_count; fl.line_hit_start = ls->hit_count; fl.measure_only = measure_only;
                flow_inline_subtree(&fl, ch);
                if (!fl.at_line_start || fl.line_h > 0) flow_finish_line(&fl);
                cy = fl.cur_y;
                if (fl.max_x_seen > max_w) max_w = fl.max_x_seen;
            } else {
                int cx = content_x, cw = content_w;
                int center_col = (!measure_only && pcs->align_items == FALIGN_CENTER);
                if (center_col && ls->styles[ch].width.kind == LEN_PX) {
                    const struct computed_style *ccs = &ls->styles[ch];
                    int ew = ccs->width.val + ccs->ml + ccs->mr +
                             ((ccs->flags & CS_BORDER_BOX) ? 0 : (ccs->pl + ccs->pr + ccs->bl + ccs->br));
                    if (ew > 0 && ew < content_w) {
                        cx = content_x + (content_w - ew) / 2;
                        cw = ew;
                        center_col = 0;
                    }
                }
                int cmd_s = ls->cmd_count, hit_s = ls->hit_count;
                cy += layout_block_node(ls, doc, ch, cx, cy, cw, measure_only, &uw);
                if (center_col && uw > 0 && uw < cw) {
                    u8 ctg = doc->nodes[ch].tag;
                    if (ctg == TAG_IMG || ctg == TAG_SVG || ctg == TAG_SPAN || ctg == TAG_A || ctg == TAG_BUTTON) {
                        int dx = (cw - uw) / 2;
                        doc->nodes[ch].box_x = (s16)(doc->nodes[ch].box_x + dx);
                        for (int ci = cmd_s; ci < ls->cmd_count; ci++) {
                            ls->cmds[ci].x += dx;
                            if (ls->cmds[ci].kind == PCMD_LINE) ls->cmds[ci].w += dx;
                        }
                        for (int hi = hit_s; hi < ls->hit_count; hi++)
                            ls->hits[hi].x += dx;
                    }
                }
                if (uw > max_w) max_w = uw;
            }
            if (i + 1 < icount) cy += pcs->gap_y;
        }
        int extra_h = 0;
        if (acount > 0) {
            int has_photo = 0;
            for (int ci = flex_cmd_s; ci < ls->cmd_count; ci++) {
                if (ls->cmds[ci].kind == PCMD_IMAGE && ls->cmds[ci].h >= 60) { has_photo = 1; break; }
            }
            layout_flex_abs_items(ls, doc, abs_items, acount, content_x, content_y, content_w,
                                  cy - content_y, has_photo, pcs, measure_only, &max_w, &extra_h);
        }
        if (out_max_w) *out_max_w = max_w;
        ls->float_count = saved_fc;
        return (cy - content_y) + extra_h;
    }

    /* Flex ROW / Multi-column CSS Grid (clamp grid column count to visible child count so hidden sidebars expand content!) */
    int eff_grid_cols = pcs->grid_cols;
    if (eff_grid_cols > 4) {
        int has_spans = 0;
        for (int i = 0; i < icount; i++) {
            if (doc->nodes[items[i]].type == DOM_ELEMENT && ls->styles[items[i]].grid_col_span >= 2)
                has_spans = 1;
        }
        if (!has_spans && icount < eff_grid_cols)
            eff_grid_cols = 1;
    }
    if (icount < eff_grid_cols && eff_grid_cols <= 4) eff_grid_cols = icount;
    int is_multi_grid = ((pcs->ext_flags & CSX_IS_GRID) && eff_grid_cols >= 2);
    int grid_col_w = is_multi_grid ? ((content_w - (eff_grid_cols - 1) * pcs->gap_x) / eff_grid_cols) : 0;
    if (is_multi_grid && grid_col_w < 24) grid_col_w = 24;

    int pref_w[64];
    for (int i = 0; i < icount; i++) {
        int ch = items[i];
        if (is_multi_grid) {
            int span = (doc->nodes[ch].type == DOM_ELEMENT && ls->styles[ch].grid_col_span >= 2)
                ? (int)ls->styles[ch].grid_col_span : 1;
            if (span > eff_grid_cols) span = eff_grid_cols;
            int area_w = span * grid_col_w + (span - 1) * pcs->gap_x;
            if (doc->nodes[ch].type != DOM_ELEMENT || ls->styles[ch].width.kind == LEN_AUTO) {
                pref_w[i] = area_w;
            } else {
                const struct computed_style *ccs = &ls->styles[ch];
                pref_w[i] = resolve_len_px(ccs->width, area_w, area_w) + ccs->ml + ccs->mr +
                            ((ccs->flags & CS_BORDER_BOX) ? 0 : (ccs->pl + ccs->pr + ccs->bl + ccs->br));
                if (pref_w[i] > area_w) pref_w[i] = area_w;
            }
        } else if (doc->nodes[ch].type == DOM_TEXT) {
            const char *t = dom_str(doc, doc->nodes[ch].name_or_text);
            pref_w[i] = font_measure_utf8(t, cl_strlen(t), pcs->font_size, (pcs->flags & CS_BOLD) != 0, 0);
        } else {
            const struct computed_style *ccs = &ls->styles[ch];
            if (!measure_only && !pcs->flex_wrap && ccs->flex_grow > 0 && (ccs->float_clear & FC_FLEX_BASIS_0)) {
                pref_w[i] = ccs->ml + ccs->mr;
            } else if (ccs->width.kind == LEN_PX || (!measure_only && ccs->width.kind == LEN_PCT)) {
                pref_w[i] = resolve_len_px(ccs->width, content_w, 80) + ccs->ml + ccs->mr +
                            ((ccs->flags & CS_BORDER_BOX) ? 0 : (ccs->pl + ccs->pr + ccs->bl + ccs->br));
            } else {
                int uw = 0;
                layout_block_node(ls, doc, ch, 0, 0, content_w, 1, &uw);
                pref_w[i] = uw;
            }
        }
        if (pref_w[i] > content_w && !(pcs->white_space == WS_NOWRAP || (pcs->ext_flags & CSX_NO_SHRINK)))
            pref_w[i] = content_w;
    }

    int cy = content_y, max_line_w = 0;
    int idx = 0;
    while (idx < icount) {
        int ls_idx = idx;
        int line_w = 0, total_grow = 0;
        while (idx < icount) {
            int add = pref_w[idx] + (idx > ls_idx ? pcs->gap_x : 0);
            if (pcs->flex_wrap && idx > ls_idx && line_w + add > content_w) break;
            line_w += add;
            if (doc->nodes[items[idx]].type == DOM_ELEMENT)
                total_grow += ls->styles[items[idx]].flex_grow;
            idx++;
        }
        int lcnt = idx - ls_idx;
        int free_space = content_w - line_w;

        /* Shrink shrinkable items proportionally if nowrap exceeds content_w (never crush flex:none / nowrap items!) */
        int fixed_w = (lcnt - 1) * pcs->gap_x;
        int shrink_pool = 0;
        if (free_space < 0) {
            for (int k = 0; k < lcnt; k++) {
                int ch = items[ls_idx + k];
                int no_sh = (pcs->white_space == WS_NOWRAP) || (pcs->ext_flags & CSX_NO_SHRINK);
                if (doc->nodes[ch].type == DOM_ELEMENT) {
                    const struct computed_style *ccs = &ls->styles[ch];
                    if ((ccs->ext_flags & CSX_NO_SHRINK) || ccs->white_space == WS_NOWRAP)
                        no_sh = 1;
                }
                if (no_sh) fixed_w += pref_w[ls_idx + k];
                else shrink_pool += pref_w[ls_idx + k];
            }
        }

        int final_w[64];
        int actual_line_w = 0;
        for (int k = 0; k < lcnt; k++) {
            int ch = items[ls_idx + k];
            int w = pref_w[ls_idx + k];
            if (free_space > 0 && total_grow > 0 && doc->nodes[ch].type == DOM_ELEMENT) {
                w += (free_space * ls->styles[ch].flex_grow) / total_grow;
            } else if (free_space < 0 && shrink_pool > 0) {
                int no_sh = (pcs->white_space == WS_NOWRAP) || (pcs->ext_flags & CSX_NO_SHRINK);
                if (doc->nodes[ch].type == DOM_ELEMENT) {
                    const struct computed_style *ccs = &ls->styles[ch];
                    if ((ccs->ext_flags & CSX_NO_SHRINK) || ccs->white_space == WS_NOWRAP)
                        no_sh = 1;
                }
                if (!no_sh) {
                    int rem_avail = content_w - fixed_w;
                    if (rem_avail < lcnt * 24) rem_avail = lcnt * 24;
                    w = (w * rem_avail) / shrink_pool;
                    if (w < 24) w = 24;
                }
            }
            final_w[k] = w;
            actual_line_w += w + (k > 0 ? pcs->gap_x : 0);
        }
        if (actual_line_w > max_line_w) max_line_w = actual_line_w;

        int start_x = content_x;
        int extra_gap = 0;
        if (actual_line_w < content_w && total_grow == 0 && !measure_only) {
            int rem = content_w - actual_line_w;
            if (pcs->justify == JUST_CENTER) start_x += rem / 2;
            else if (pcs->justify == JUST_END) start_x += rem;
            else if (pcs->justify == JUST_BETWEEN && lcnt > 1) extra_gap = rem / (lcnt - 1);
            else if (pcs->justify == JUST_AROUND && lcnt > 0) {
                extra_gap = rem / lcnt;
                start_x += extra_gap / 2;
            }
        }

        int cx = start_x, line_h = 0;
        for (int k = 0; k < lcnt; k++) {
            int ch = items[ls_idx + k];
            int ih = 0, uw = 0;
            if (doc->nodes[ch].type == DOM_TEXT) {
                struct inline_flow fl;
                cl_memset(&fl, 0, sizeof(fl));
                fl.ls = ls; fl.doc = doc; fl.x0 = cx; fl.cur_x = cx; fl.cur_y = cy;
                fl.max_w = final_w[k]; fl.text_align = pcs->text_align; fl.at_line_start = 1;
                fl.line_cmd_start = ls->cmd_count; fl.line_hit_start = ls->hit_count; fl.measure_only = measure_only;
                flow_inline_subtree(&fl, ch);
                if (!fl.at_line_start || fl.line_h > 0) flow_finish_line(&fl);
                ih = fl.cur_y - cy;
            } else {
                struct css_len saved_cw = ls->styles[ch].width;
                if (saved_cw.kind == LEN_PCT)
                    ls->styles[ch].width.kind = LEN_AUTO;
                ih = layout_block_node(ls, doc, ch, cx, cy, final_w[k], measure_only, &uw);
                ls->styles[ch].width = saved_cw;
            }
            if (ih > line_h) line_h = ih;
            cx += final_w[k] + pcs->gap_x + extra_gap;
        }
        cy += line_h;
        if (idx < icount) cy += pcs->gap_y;
    }
    int extra_h = 0;
    if (acount > 0) {
        int has_photo = 0;
        for (int ci = flex_cmd_s; ci < ls->cmd_count; ci++) {
            if (ls->cmds[ci].kind == PCMD_IMAGE && ls->cmds[ci].h >= 60) { has_photo = 1; break; }
        }
        layout_flex_abs_items(ls, doc, abs_items, acount, content_x, content_y, content_w,
                              cy - content_y, has_photo, pcs, measure_only, &max_line_w, &extra_h);
    }
    if (out_max_w) *out_max_w = max_line_w;
    ls->float_count = saved_fc;
    return (cy - content_y) + extra_h;
}

static int has_table_row_children(const struct dom_doc *doc, const struct layout_state *ls, int node_idx)
{
    for (int c = doc->nodes[node_idx].first_child; c >= 0; c = doc->nodes[c].next_sib) {
        if (doc->nodes[c].type != DOM_ELEMENT || ls->styles[c].display == DISP_NONE) continue;
        u8 tg = doc->nodes[c].tag;
        if (tg == TAG_TR || tg == TAG_THEAD || tg == TAG_TBODY || tg == TAG_TFOOT)
            return 1;
    }
    return 0;
}

static int find_figure_img_node(const struct dom_doc *doc, int fig_idx)
{
    for (int c = doc->nodes[fig_idx].first_child; c >= 0; c = doc->nodes[c].next_sib) {
        if (doc->nodes[c].type != DOM_ELEMENT) continue;
        if (doc->nodes[c].tag == TAG_IMG) return c;
        if (doc->nodes[c].tag == TAG_A || doc->nodes[c].tag == TAG_SPAN) {
            for (int g = doc->nodes[c].first_child; g >= 0; g = doc->nodes[g].next_sib) {
                if (doc->nodes[g].type == DOM_ELEMENT && doc->nodes[g].tag == TAG_IMG)
                    return g;
            }
        }
    }
    return -1;
}

/* Recursive Block / List-Item / Flex / Table Layout */
static int layout_block_node_impl(struct layout_state *ls, struct dom_doc *doc, int node_idx,
                                  int avail_x, int avail_y, int avail_w, int measure_only, int *out_used_w);

static int layout_block_node(struct layout_state *ls, struct dom_doc *doc, int node_idx,
                             int avail_x, int avail_y, int avail_w, int measure_only, int *out_used_w)
{
    if (ls->recursion_depth > 36) {
        if (out_used_w) *out_used_w = 0;
        return 0;
    }
#ifndef WEB_HOST
    if (((++ls->layout_steps) & 31u) == 0) {
        if (g_paint_poll) g_paint_poll();
        else (void)now_ms();
    }
#endif
    ls->recursion_depth++;
    int r = layout_block_node_impl(ls, doc, node_idx, avail_x, avail_y, avail_w, measure_only, out_used_w);
    ls->recursion_depth--;
    return r;
}

static int has_only_abs_placeholder_rec(const struct dom_doc *doc, const struct layout_state *ls,
                                        int parent_idx, int depth, int *io_has_abs)
{
    if (depth > 4) return 0;
    for (int c = doc->nodes[parent_idx].first_child; c >= 0; c = doc->nodes[c].next_sib) {
        if (doc->nodes[c].type == DOM_ELEMENT && ls->styles[c].display != DISP_NONE) {
            u8 tg = doc->nodes[c].tag;
            if ((tg == TAG_IMG || tg == TAG_SVG) && ls->styles[c].position == POS_ABSOLUTE) {
                *io_has_abs = 1;
            } else if ((tg == TAG_DIV || tg == TAG_SPAN) && !ls->styles[c].bt && !ls->styles[c].bb &&
                       !has_only_abs_placeholder_rec(doc, ls, c, depth + 1, io_has_abs)) {
                return 0;
            } else if (tg != TAG_DIV && tg != TAG_SPAN) {
                return 0;
            }
        } else if (doc->nodes[c].type == DOM_TEXT) {
            const char *t = dom_str(doc, doc->nodes[c].name_or_text);
            for (int k = 0; t[k]; k++) {
                if (!cl_isspace((u8)t[k])) return 0;
            }
        }
    }
    return 1;
}

static int layout_block_node_impl(struct layout_state *ls, struct dom_doc *doc, int node_idx,
                                  int avail_x, int avail_y, int avail_w, int measure_only, int *out_used_w)
{
    struct dom_node *n = &doc->nodes[node_idx];
    const struct computed_style *cs = &ls->styles[node_idx];
    if (cs->display == DISP_NONE) { if (out_used_w) *out_used_w = 0; return 0; }

    int orig_avail_y = avail_y;
    if (!measure_only && ((cs->float_clear >> 2) & 3u) != 0) {
        avail_y = clear_floats_y(ls, avail_y, (cs->float_clear >> 2) & 3);
    }

    if (n->tag == TAG_TABLE || (cs->display == DISP_TABLE && has_table_row_children(doc, ls, node_idx))) {
        int tx = avail_x, tw = avail_w;
        if (!measure_only && ls->float_count > 0 && (cs->float_clear & 3u) == 0) {
            clip_band_to_floats(ls, avail_y, avail_y + 32, &tx, &tw);
            if (tw < 340) {
                avail_y = clear_floats_y(ls, avail_y, 3);
                tx = avail_x;
                tw = avail_w;
            }
        }
        return (avail_y - orig_avail_y) + layout_table_node(ls, doc, node_idx, tx, avail_y, tw, measure_only, out_used_w);
    }

    if (n->tag == TAG_IMG || n->tag == TAG_SVG || n->tag == TAG_CANVAS ||
        n->tag == TAG_INPUT || n->tag == TAG_TEXTAREA || n->tag == TAG_SELECT || n->tag == TAG_BUTTON) {
        int ww = 0, wh = 0;
        layout_replaced_widget(ls, doc, node_idx, avail_x + cs->ml, avail_y + cs->mt,
                               avail_w - cs->ml - cs->mr, measure_only, &ww, &wh);
        if (out_used_w) *out_used_w = cs->ml + ww + cs->mr;
        return (avail_y - orig_avail_y) + cs->mt + wh + cs->mb;
    }

    if (n->tag == TAG_HR) {
        int hx = avail_x, hw = avail_w;
        if (!measure_only && ls->float_count > 0)
            clip_band_to_floats(ls, avail_y, avail_y + 8, &hx, &hw);
        int w = hw - cs->ml - cs->mr;
        if (w < 8) w = 8;
        if (!measure_only) {
            struct paint_cmd *c = emit_cmd(ls, PCMD_RECT);
            if (c) { c->x = hx + cs->ml; c->y = avail_y + cs->mt; c->w = w; c->h = cs->bt ? cs->bt : 1; c->col1 = cs->border_color; }
        }
        if (out_used_w) *out_used_w = hw;
        return (avail_y - orig_avail_y) + cs->mt + (cs->bt ? cs->bt : 1) + cs->mb;
    }

    /* Clip bordered/shaded leaf blocks (headings with bottom rule, blockquotes, pre) cleanly beside floats */
    if (!measure_only && ls->float_count > 0 && (cs->float_clear & 3u) == 0 &&
        n->tag != TAG_BODY && n->tag != TAG_HTML && n->tag != TAG_MAIN && n->tag != TAG_ARTICLE &&
        (n->tag == TAG_PRE || n->tag == TAG_BLOCKQUOTE || n->tag == TAG_H1 || n->tag == TAG_H2 ||
         n->tag == TAG_H3 || n->tag == TAG_LI || cs->bt || cs->bb || cs->bl || cs->br ||
         (cs->bg_color != CSS_COLOR_NONE && n->tag != TAG_DIV))) {
        clip_band_to_floats(ls, avail_y + cs->mt, avail_y + cs->mt + 24, &avail_x, &avail_w);
    } else if (!measure_only && ls->float_count > 0 && (cs->float_clear & 3u) == 0 &&
               n->tag == TAG_DIV && (cs->bb || cs->bt) && dom_class_has(doc, node_idx, "mw-heading")) {
        clip_band_to_floats(ls, avail_y + cs->mt, avail_y + cs->mt + 24, &avail_x, &avail_w);
    }

    /* Resolve outer & content width */
    int pad_border_x = cs->pl + cs->pr + cs->bl + cs->br;
    int max_outer = avail_w - cs->ml - cs->mr;
    if (max_outer < 12) max_outer = 12;

    int content_w;
    int explicit_w = (cs->width.kind == LEN_PX) || (!measure_only && cs->width.kind == LEN_PCT);
    if (explicit_w) {
        int w = resolve_len_px(cs->width, avail_w, max_outer);
        content_w = (cs->flags & CS_BORDER_BOX) ? (w - pad_border_x) : w;
    } else {
        content_w = max_outer - pad_border_x;
    }
    if (cs->max_width.kind != LEN_AUTO && cs->max_width.kind != LEN_NONE &&
        !(measure_only && cs->max_width.kind == LEN_PCT)) {
        int mw = resolve_len_px(cs->max_width, avail_w, max_outer);
        int mcw = (cs->flags & CS_BORDER_BOX) ? (mw - pad_border_x) : mw;
        if (content_w > mcw) content_w = mcw;
    }
    if (cs->min_width.kind != LEN_AUTO && cs->min_width.kind != LEN_NONE &&
        !(measure_only && cs->min_width.kind == LEN_PCT)) {
        int mnw = resolve_len_px(cs->min_width, avail_w, 0);
        int mncw = (cs->flags & CS_BORDER_BOX) ? (mnw - pad_border_x) : mnw;
        if (content_w < mncw) content_w = mncw;
    }
    if (content_w > max_outer - pad_border_x && !measure_only) content_w = max_outer - pad_border_x;
    if (content_w < 4) content_w = 4;

    int box_w = content_w + pad_border_x;
    int box_x = avail_x + cs->ml;
    if (!measure_only && box_w < avail_w) {
        if (cs->margin_auto == 3) box_x = avail_x + (avail_w - box_w) / 2;
        else if (cs->margin_auto == 1) box_x = avail_x + (avail_w - box_w);
    }
    int box_y = avail_y + cs->mt;
    if (cs->position == POS_RELATIVE) {
        box_x += cs->left_off;
        box_y += cs->top_off;
    }

    u16 saved_eff_bg = ls->cur_eff_bg;
    u16 draw_bg = cs->bg_color;
    if (draw_bg == CSS_COLOR_NONE && (cs->ext_flags & CSX_BG_URL) &&
        (n->tag == TAG_DIV || n->tag == TAG_MAIN || n->tag == TAG_ARTICLE ||
         n->tag == TAG_SECTION || n->tag == TAG_HEADER)) {
        int l_fg = rgb555_luma(cs->color);
        int l_bg = rgb555_luma(ls->cur_eff_bg);
        int diff = l_fg > l_bg ? (l_fg - l_bg) : (l_bg - l_fg);
        if (diff < 75) {
            /* Synthesize readable surface when container relies on an unloaded CSS background-image url(...) */
            draw_bg = (l_fg < 128) ? CSS_RGB(250, 248, 243) : CSS_RGB(24, 30, 42);
        }
    }

    /* Reserve paint slot for block background so children draw on top of it */
    int bg_cmd_idx = -1;
    if (!measure_only && !(cs->flags & CS_HIDDEN_VIS) && draw_bg != CSS_COLOR_NONE) {
        bg_cmd_idx = ls->cmd_count;
        if (cs->bg_grad_bot != CSS_COLOR_NONE) {
            struct paint_cmd *c = emit_cmd(ls, PCMD_GRAD_RECT);
            if (c) { c->x = box_x; c->y = box_y; c->w = box_w; c->col1 = draw_bg; c->col2 = cs->bg_grad_bot; }
        } else if (cs->border_radius > 1) {
            struct paint_cmd *c = emit_cmd(ls, PCMD_ROUND_RECT);
            if (c) { c->x = box_x; c->y = box_y; c->w = box_w; c->col1 = draw_bg; c->radius = cs->border_radius; }
        } else {
            struct paint_cmd *c = emit_cmd(ls, PCMD_RECT);
            if (c) { c->x = box_x; c->y = box_y; c->w = box_w; c->col1 = draw_bg; }
        }
        ls->cur_eff_bg = draw_bg;
    }

    int content_x = box_x + cs->bl + cs->pl;
    int content_y = box_y + cs->bt + cs->pt;

    /* List-item bullet or ordered number marker, or <summary> disclosure triangle */
    if (!measure_only && cs->display == DISP_LIST_ITEM && !(cs->float_clear & FC_LIST_NONE)) {
        char marker[20];
        if (n->parent >= 0 && doc->nodes[n->parent].tag == TAG_OL) {
            int ord = 1;
            const char *sa = dom_attr_get(doc, n->parent, "start");
            if (sa && cl_isdigit((u8)sa[0])) ord = cl_parse_fixed100(sa, cl_strlen(sa), 0) / 100;
            for (int sb = doc->nodes[n->parent].first_child; sb >= 0 && sb != node_idx; sb = doc->nodes[sb].next_sib) {
                if (doc->nodes[sb].type == DOM_ELEMENT && doc->nodes[sb].tag == TAG_LI) ord++;
            }
            int k = 0, tmp = ord < 0 ? 1 : ord;
            char rev[12]; int rl = 0;
            do { rev[rl++] = (char)('0' + (tmp % 10)); tmp /= 10; } while (tmp > 0 && rl < 10);
            while (rl > 0) marker[k++] = rev[--rl];
            marker[k++] = '.'; marker[k] = 0;
        } else {
            /* UTF-8 bullet • (E2 80 A2) */
            marker[0] = (char)0xE2; marker[1] = (char)0x80; marker[2] = (char)0xA2; marker[3] = 0;
        }
        int ml = cl_strlen(marker);
        int mw = font_measure_utf8(marker, ml, cs->font_size, 0, 0);
        u32 moff = css_intern(ls, marker, ml);
        struct paint_cmd *mc = emit_cmd(ls, PCMD_TEXT);
        if (mc && moff) {
            mc->x = content_x - mw - 6; mc->y = content_y; mc->w = mw; mc->h = font_line_height(cs->font_size);
            mc->font_size = cs->font_size; mc->col1 = cs->color;
            mc->text_off = 0x80000000u | moff; mc->text_len = (u16)ml;
        }
    } else if (!measure_only && n->tag == TAG_SUMMARY) {
        int open = (n->parent >= 0 && (doc->nodes[n->parent].flags & DOM_F_OPEN));
        /* UTF-8 ▾ (E2 96 BE) or ▸ (E2 96 B8) */
        char tri[4] = {(char)0xE2, (char)0x96, open ? (char)0xBE : (char)0xB8, 0};
        u32 toff = css_intern(ls, tri, 3);
        struct paint_cmd *tc = emit_cmd(ls, PCMD_TEXT);
        if (tc && toff) {
            tc->x = content_x; tc->y = content_y; tc->w = 12; tc->h = font_line_height(cs->font_size);
            tc->font_size = cs->font_size; tc->col1 = cs->color;
            tc->text_off = 0x80000000u | toff; tc->text_len = 3;
        }
        content_x += 14;
        if (content_w > 14) content_w -= 14;
    }

    int is_bfc = measure_only || cs->display == DISP_INLINE_BLOCK ||
                 (cs->flags & CS_OVERFLOW_HID) || n->tag == TAG_FIGURE ||
                 n->tag == TAG_TD || n->tag == TAG_TH;
    int saved_fc = ls->float_count;
    if (is_bfc)
        ls->float_count = 0;

    int used_inner_w = 0;
    int cur_y = content_y;
    int child_cmd_start = ls->cmd_count;
    int child_hit_start = ls->hit_count;

    if (cs->display == DISP_FLEX) {
        cur_y += layout_flex_children(ls, doc, node_idx, content_x, content_y, content_w, measure_only, &used_inner_w);
    } else {
        /* Normal block flow: place floating boxes, group contiguous inline runs & interleave child blocks */
        int ch = n->first_child;
        while (ch >= 0) {
            if (doc->nodes[ch].type == DOM_ELEMENT && ls->styles[ch].display == DISP_NONE) {
                ch = doc->nodes[ch].next_sib;
                continue;
            }
            if (doc->nodes[ch].type == DOM_ELEMENT &&
                (ls->styles[ch].float_clear & 3u) != 0 && !measure_only &&
                (content_w >= 460 || (content_w >= 240 && ls->styles[ch].width.kind != LEN_AUTO))) {
                struct computed_style *fcs = &ls->styles[ch];
                int fside = fcs->float_clear & 3;
                int fclr = (fcs->float_clear >> 2) & 3;
                struct css_len saved_fw_len = fcs->width;
                int prev_fc = ls->float_count;
                u8 saved_fl_bits = fcs->float_clear;
                int fw = 0;

                if (saved_fw_len.kind == LEN_PCT || saved_fw_len.kind == LEN_PX) {
                    int w = resolve_len_px(saved_fw_len, content_w, content_w);
                    fw = w + fcs->ml + fcs->mr +
                         ((fcs->flags & CS_BORDER_BOX) ? 0 : (fcs->pl + fcs->pr + fcs->bl + fcs->br));
                    if (fcs->max_width.kind != LEN_AUTO && fcs->max_width.kind != LEN_NONE) {
                        int mw = resolve_len_px(fcs->max_width, content_w, content_w) + fcs->ml + fcs->mr;
                        if (mw > 0 && fw > mw) fw = mw;
                    }
                } else {
                    int max_fw = (fside == 1 && doc->nodes[ch].tag != TAG_FIGURE)
                        ? content_w
                        : (content_w * 46) / 100;
                    if (fcs->max_width.kind != LEN_AUTO && fcs->max_width.kind != LEN_NONE) {
                        int mw = resolve_len_px(fcs->max_width, content_w, max_fw) + fcs->ml + fcs->mr;
                        if (mw > 0 && mw < max_fw) max_fw = mw;
                    }
                    if (doc->nodes[ch].tag == TAG_FIGURE) {
                        int img_nd = find_figure_img_node(doc, ch);
                        if (img_nd > 0) {
                            int iw = 0, ih = 0;
                            layout_replaced_widget(ls, doc, img_nd, 0, 0, max_fw, 1, &iw, &ih);
                            if (iw > 0) {
                                int fig_w = fcs->ml + fcs->bl + fcs->pl + iw + fcs->pr + fcs->br + fcs->mr;
                                if (fig_w >= 120 && fig_w < max_fw) max_fw = fig_w;
                            }
                        }
                    }
                    ls->float_count = 0;
                    fcs->float_clear &= (u8)~0x0Fu;
                    layout_block_node(ls, doc, ch, 0, 0, max_fw, 1, &fw);
                    fcs->float_clear = saved_fl_bits;
                    if (dom_class_has(doc, ch, "infobox") && !dom_class_has(doc, ch, "infobox-subbox")) {
                        int min_ib = 288 + fcs->ml + fcs->mr;
                        if (fw < min_ib && min_ib <= max_fw + 24) fw = min_ib;
                    }
                    if (doc->nodes[ch].tag == TAG_FIGURE && fw > max_fw)
                        fw = max_fw;
                }
                if (fw > content_w) fw = content_w;
                if (fw < 24) fw = 24;

                ls->float_count = prev_fc;
                int fy = clear_floats_y(ls, cur_y, fclr);
                int bx0 = content_x, bx1 = content_x + content_w;
                for (int step = 0; step < 8; step++) {
                    bx0 = content_x;
                    bx1 = content_x + content_w;
                    int next_y = 0x3FFFFFFF;
                    for (int k = 0; k < ls->float_count; k++) {
                        const struct float_zone *fz = &ls->floats[k];
                        if (fz->y1 > fy) {
                            if (fz->side == 1 && fz->x_edge > bx0) bx0 = fz->x_edge;
                            else if (fz->side == 2 && fz->x_edge < bx1) bx1 = fz->x_edge;
                            if (fz->y1 < next_y) next_y = fz->y1;
                        }
                    }
                    /* Allow 1px rounding tolerance so 33.3% + 33.3% + 33.3% or 66.7% + 33.3% fit on one row */
                    if (bx1 - bx0 + 2 >= fw || next_y == 0x3FFFFFFF) break;
                    fy = next_y;
                }
                if (fw > bx1 - bx0 && bx1 - bx0 >= fw - 2)
                    fw = bx1 - bx0;
                int fx = (fside == 2) ? (bx1 - fw) : bx0;
                ls->float_count = 0;
                fcs->float_clear &= (u8)~0x0Fu;
                if (saved_fw_len.kind == LEN_PCT)
                    fcs->width.kind = LEN_AUTO;
                int actual_fw = 0;
                int fh = layout_block_node(ls, doc, ch, fx, fy, fw, 0, &actual_fw);
                fcs->width = saved_fw_len;
                fcs->float_clear = saved_fl_bits;
                ls->float_count = prev_fc;

                if (fh > 0) {
                    int gutter = 0;
                    if (saved_fw_len.kind != LEN_PCT) {
                        gutter = (fside == 2) ? ((fcs->ml + fcs->pl >= 10) ? 2 : 14)
                                              : ((fcs->mr + fcs->pr >= 10) ? 2 : 14);
                    }
                    int slot = (ls->float_count < 8) ? ls->float_count++ : 7;
                    ls->floats[slot].y0 = fy;
                    ls->floats[slot].y1 = fy + fh;
                    ls->floats[slot].side = fside;
                    ls->floats[slot].x_edge = (fside == 2) ? (fx - gutter) : (fx + fw + gutter);
                }
                if (fw > used_inner_w) used_inner_w = fw;
                ch = doc->nodes[ch].next_sib;
                continue;
            }

            if (is_inline_element(doc, ls, ch)) {
                /* Skip pure-whitespace text nodes between block children so they don't advance cur_y */
                if (doc->nodes[ch].type == DOM_TEXT &&
                    (doc->nodes[ch].next_sib < 0 || !is_inline_element(doc, ls, doc->nodes[ch].next_sib))) {
                    const char *wt = dom_str(doc, doc->nodes[ch].name_or_text);
                    int only_ws = 1;
                    for (int k = 0; wt[k]; k++) if (!cl_isspace((u8)wt[k])) { only_ws = 0; break; }
                    if (only_ws) {
                        ch = doc->nodes[ch].next_sib;
                        continue;
                    }
                }
                struct inline_flow fl;
                cl_memset(&fl, 0, sizeof(fl));
                fl.ls = ls; fl.doc = doc;
                fl.base_x0 = content_x;
                fl.base_max_w = content_w;
                fl.x0 = content_x; fl.cur_x = content_x; fl.cur_y = cur_y;
                fl.max_w = content_w;
                fl.text_align = cs->text_align;
                fl.use_floats = measure_only ? 0 : 1;
                fl.at_line_start = 1;
                fl.line_cmd_start = ls->cmd_count;
                fl.line_hit_start = ls->hit_count;
                fl.measure_only = measure_only;
                flow_sync_float_band(&fl);
                fl.cur_x = fl.x0;

                while (ch >= 0 && is_inline_element(doc, ls, ch)) {
                    if (doc->nodes[ch].type == DOM_ELEMENT && ls->styles[ch].display != DISP_NONE &&
                        (ls->styles[ch].float_clear & 3u) != 0 && !measure_only &&
                        (content_w >= 460 || (content_w >= 240 && ls->styles[ch].width.kind != LEN_AUTO)))
                        break;
                    flow_inline_subtree(&fl, ch);
                    ch = doc->nodes[ch].next_sib;
                }
                if (!fl.at_line_start || fl.line_h > 0) flow_finish_line(&fl);
                cur_y = fl.cur_y;
                if (fl.max_x_seen > used_inner_w) used_inner_w = fl.max_x_seen;
            } else {
                int cw = 0;
                cur_y += layout_block_node(ls, doc, ch, content_x, cur_y, content_w, measure_only, &cw);
                if (cw > used_inner_w) used_inner_w = cw;
                ch = doc->nodes[ch].next_sib;
            }
        }
    }

    /* BFC, list items, multi-float rows, clearfix/row, & root/list containers auto-clear floats created inside them */
    int new_floats = ls->float_count - saved_fc;
    int auto_clr = is_bfc || n->tag == TAG_LI || n->tag == TAG_UL || n->tag == TAG_OL ||
                   n->tag == TAG_NAV || n->tag == TAG_HEADER ||
                   (!measure_only && new_floats > 0 &&
                    ((new_floats >= 2 && cur_y == content_y) ||
                     (n->class_off && (dom_class_has(doc, node_idx, "row") || dom_class_has(doc, node_idx, "clearfix")))));
    if (!measure_only && (auto_clr || n->tag == TAG_BODY || n->tag == TAG_HTML)) {
        int fc_from = is_bfc ? 0 : saved_fc;
        for (int k = fc_from; k < ls->float_count; k++) {
            if (ls->floats[k].y1 > cur_y)
                cur_y = ls->floats[k].y1;
        }
        if (auto_clr)
            ls->float_count = saved_fc;
    } else if (is_bfc) {
        ls->float_count = saved_fc;
    }

    int inner_h = cur_y - content_y;
    int css_req_h = 0;
    if (cs->height.kind == LEN_PX) {
        int eh = (cs->flags & CS_BORDER_BOX) ? (cs->height.val - cs->pt - cs->pb - cs->bt - cs->bb) : cs->height.val;
        if (eh > css_req_h) css_req_h = eh;
    }
    if (cs->min_height.kind == LEN_PX) {
        int mh = (cs->flags & CS_BORDER_BOX) ? (cs->min_height.val - cs->pt - cs->pb - cs->bt - cs->bb) : cs->min_height.val;
        if (mh > css_req_h) css_req_h = mh;
    }
    if (cs->aspect_w > 0 && cs->aspect_h > 0 && cs->height.kind == LEN_AUTO && content_w > 0 &&
        (inner_h == 0 || (cs->flags & CS_OVERFLOW_HID))) {
        int ah = (content_w * cs->aspect_h + cs->aspect_w / 2) / cs->aspect_w;
        if (ah > css_req_h && ah <= 960) css_req_h = ah;
    }
    /* Collapse unfilled transparent/light borderless ad-slot reservation containers (e.g. 300px top screening slots
       containing zero painted content or only a centered <=120px position:absolute placeholder outside any link) */
    int is_unfilled_slot = 0;
    if ((css_req_h >= 96 || inner_h >= 150) && (draw_bg == CSS_COLOR_NONE || rgb555_luma(draw_bg) >= 224) &&
        !(cs->ext_flags & CSX_BG_URL) && !cs->bt && !cs->bb && !cs->bl && !cs->br &&
        (n->tag == TAG_DIV || n->tag == TAG_ASIDE || n->tag == TAG_SECTION || n->tag == 0)) {
        if (inner_h == 0 || (!measure_only && ls->cmd_count == child_cmd_start && ls->hit_count == child_hit_start)) {
            if (!measure_only && bg_cmd_idx >= 0 && bg_cmd_idx < ls->cmd_count)
                ls->cmds[bg_cmd_idx].h = 0;
            inner_h = 0;
            is_unfilled_slot = 1;
        } else if (inner_h <= 124 && ls->hit_count == child_hit_start) {
            int has_abs_img = 0;
            if (has_only_abs_placeholder_rec(doc, ls, node_idx, 0, &has_abs_img) && has_abs_img) {
                if (!measure_only) {
                    ls->cmd_count = child_cmd_start;
                    if (bg_cmd_idx >= 0 && bg_cmd_idx < ls->cmd_count) ls->cmds[bg_cmd_idx].h = 0;
                }
                inner_h = 0;
                is_unfilled_slot = 1;
            }
        }
    }
    if (!is_unfilled_slot && css_req_h > inner_h)
        inner_h = css_req_h;

    int box_h = is_unfilled_slot ? 0 : (cs->bt + cs->pt + inner_h + cs->pb + cs->bb);

    if (!measure_only) {
        if ((cs->flags & CS_OVERFLOW_HID) && box_w > 0) {
            int rx0 = box_x, rx1 = box_x + box_w;
            for (int ci = child_cmd_start; ci < ls->cmd_count; ci++) {
                struct paint_cmd *pc = &ls->cmds[ci];
                if (pc->kind == PCMD_LINE || pc->kind == PCMD_CIRCLE) continue;
                if (pc->x >= rx1 || pc->x + pc->w <= rx0) {
                    pc->w = 0;
                    pc->h = 0;
                } else if (pc->x + pc->w > rx1) {
                    pc->w = rx1 - pc->x;
                    if (pc->kind == PCMD_TEXT) pc->flags |= CS_OVERFLOW_HID;
                }
            }
            for (int hi = child_hit_start; hi < ls->hit_count; hi++) {
                struct hit_box *hb = &ls->hits[hi];
                if (hb->x >= rx1 || hb->x + hb->w <= rx0) hb->w = 0;
                else if (hb->x + hb->w > rx1) hb->w = rx1 - hb->x;
            }
        }
        if (bg_cmd_idx >= 0 && bg_cmd_idx < ls->cmd_count) ls->cmds[bg_cmd_idx].h = box_h;
        if (cs->display != DISP_TABLE_CELL && !(cs->flags & CS_HIDDEN_VIS) &&
            cs->border_color != CSS_COLOR_NONE && (cs->bt || cs->br || cs->bb || cs->bl)) {
            struct computed_style bonly = *cs;
            bonly.bg_color = CSS_COLOR_NONE;
            emit_box_decorations(ls, &bonly, box_x, box_y, box_w, box_h);
        }
        n->box_x = (s16)box_x;
        n->box_y = (s16)box_y;
        n->box_w = (u16)(box_w > 65535 ? 65535 : box_w);
        n->box_h = (u16)(box_h > 65535 ? 65535 : box_h);

        int act = -1; u8 hk = HIT_NONE; u32 href = 0;
        find_interactive_target(doc, node_idx, &act, &hk, &href);
        if (act == node_idx && hk != HIT_NONE) {
            add_hit_box(ls, box_x, box_y, box_w, box_h, node_idx, act, hk, href);
        }
    }

    if (out_used_w) {
        *out_used_w = explicit_w ? (cs->ml + box_w + cs->mr) : (cs->ml + pad_border_x + used_inner_w + cs->mr);
    }
    ls->cur_eff_bg = saved_eff_bg;
    return (avail_y - orig_avail_y) + cs->mt + box_h + cs->mb;
}

void css_prepare_visibility(struct layout_state *ls, const struct dom_doc *doc, int vp_w, int vp_h, int reader_mode);
int  css_is_node_hidden(const struct layout_state *ls, const struct dom_doc *doc, int idx);

void css_prepare_visibility(struct layout_state *ls, const struct dom_doc *doc, int vp_w, int vp_h, int reader_mode)
{
    if (!ls || !doc) return;
    u8 rm = reader_mode ? 1u : 0u;
    u8 pm = collect_doc_pseudo_mask(doc);
    if (ls->styles_valid && ls->vp_w == vp_w && ls->vp_h == vp_h &&
        ls->styles_reader == rm && ls->styles_pseudo == pm &&
        ls->styles_dom_gen == doc->dirty_gen && ls->styles_rule_cnt == ls->rule_count)
        return;
    ls->vp_w = vp_w;
    ls->vp_h = vp_h;
    compute_all_styles(ls, doc, reader_mode);
    ls->styles_valid = 1;
    ls->styles_reader = rm;
    ls->styles_pseudo = pm;
    ls->styles_dom_gen = doc->dirty_gen;
    ls->styles_rule_cnt = ls->rule_count;
}

int css_is_node_hidden(const struct layout_state *ls, const struct dom_doc *doc, int idx)
{
    if (!ls || !doc || !ls->styles_valid) return 0;
    for (int a = idx; a > 0 && (u32)a < doc->node_count; a = doc->nodes[a].parent) {
        if (ls->styles[a].display == DISP_NONE || (ls->styles[a].flags & CS_HIDDEN_VIS))
            return 1;
    }
    return 0;
}

int css_layout_document(struct layout_state *ls, struct dom_doc *doc, int vp_w, int vp_h, int reader_mode)
{
    if (!ls || !doc) return 0;
    ls->cmd_count = 0;
    ls->hit_count = 0;
    ls->recursion_depth = 0;
    ls->layout_steps = 0;
    ls->float_count = 0;

    css_prepare_visibility(ls, doc, vp_w, vp_h, reader_mode);
    ls->cur_eff_bg = ls->page_bg;

    int start_node = doc->body_node > 0 ? doc->body_node : (doc->html_node > 0 ? doc->html_node : doc->root);
    int used_w = 0;
    int h = 0;
    if (doc->node_count > 1) {
        h = layout_block_node(ls, doc, start_node, 0, 0, vp_w, 0, &used_w);
        for (int k = 0; k < ls->float_count; k++) {
            if (ls->floats[k].y1 + 16 > h)
                h = ls->floats[k].y1 + 16;
        }
    }
    if (h < vp_h) h = vp_h;
    ls->doc_height = h;
    return h;
}

/* ---- Paint Document to Offscreen Surface ---- */

static inline u16 invert_rgb555(u16 v)
{
    return (u16)(0x8000u | (v ^ 0x7FFFu));
}

static void draw_scaled_rgb555(struct render_surface *s, int dx, int dy, int dw, int dh,
                               const u16 *src, int sw, int sh, int has_alpha, int invert)
{
    if (!src || sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return;
    int x0 = dx < s->clip_x0 ? s->clip_x0 : dx;
    int y0 = dy < s->clip_y0 ? s->clip_y0 : dy;
    int x1 = dx + dw > s->clip_x1 ? s->clip_x1 : dx + dw;
    int y1 = dy + dh > s->clip_y1 ? s->clip_y1 : dy + dh;
    if (x0 >= x1 || y0 >= y1) return;

    if (dw == sw && dh == sh) {
        for (int py = y0; py < y1; py++) {
            const u16 *sr = src + (py - dy) * sw + (x0 - dx);
            u16 *dr = s->pixels + py * s->pitch + x0;
            if (has_alpha) {
                for (int px = x0; px < x1; px++) {
                    u16 v = *sr++;
                    if (v & 0x8000u) *dr = invert ? invert_rgb555(v) : v;
                    dr++;
                }
            } else if (invert) {
                for (int px = x0; px < x1; px++) *dr++ = invert_rgb555(*sr++);
            } else {
                for (int px = x0; px < x1; px++) *dr++ = *sr++;
            }
        }
        return;
    }

    u32 step_x = ((u32)sw << 16) / (u32)dw;
    u32 init_sx = (u32)(x0 - dx) * step_x;
    for (int py = y0; py < y1; py++) {
        int sy = ((py - dy) * sh) / dh;
        if (sy >= sh) sy = sh - 1;
        const u16 *sr = src + sy * sw;
        u16 *dr = s->pixels + py * s->pitch + x0;
        u32 sx_fp = init_sx;
        if (has_alpha) {
            for (int px = x0; px < x1; px++) {
                int sx = (int)(sx_fp >> 16);
                if (sx >= sw) sx = sw - 1;
                u16 v = sr[sx];
                if (v & 0x8000u) *dr = invert ? invert_rgb555(v) : v;
                dr++;
                sx_fp += step_x;
            }
        } else {
            for (int px = x0; px < x1; px++) {
                int sx = (int)(sx_fp >> 16);
                if (sx >= sw) sx = sw - 1;
                u16 v = sr[sx];
                *dr++ = invert ? invert_rgb555(v) : v;
                sx_fp += step_x;
            }
        }
    }
}

void css_set_paint_poll(void (*fn)(void))
{
    g_paint_poll = fn;
}

void css_paint_document(struct layout_state *ls, const struct dom_doc *doc,
                        struct render_surface *surf,
                        int dst_x, int dst_y, int vp_w, int vp_h,
                        int scroll_x, int scroll_y,
                        int focused_node, int caret_pos, const char *find_term)
{
    surf_clip(surf, dst_x, dst_y, vp_w, vp_h);
    surf_fill_rect(surf, dst_x, dst_y, vp_w, vp_h, ls->page_bg);
    if (g_paint_poll) g_paint_poll();

    int ox = dst_x - scroll_x;
    int oy = dst_y - scroll_y;
    int find_len = find_term ? cl_strlen(find_term) : 0;

    for (int i = 0; i < ls->cmd_count; i++) {
        if (g_paint_poll && (i & 15) == 0) g_paint_poll();
        const struct paint_cmd *c = &ls->cmds[i];
        int sx = ox + c->x, sy = oy + c->y;
        if (c->kind != PCMD_LINE && c->kind != PCMD_CIRCLE) {
            if (c->w <= 0 || c->h <= 0) continue;
            if (sy + c->h < dst_y || sy >= dst_y + vp_h) continue;
            if (sx + c->w < dst_x || sx >= dst_x + vp_w) continue;
        }

        switch (c->kind) {
        case PCMD_RECT:
            surf_fill_rect(surf, sx, sy, c->w, c->h, c->col1);
            break;
        case PCMD_ROUND_RECT:
            surf_fill_round_rect(surf, sx, sy, c->w, c->h, c->radius, c->col1);
            break;
        case PCMD_GRAD_RECT:
            surf_fill_gradient_v(surf, sx, sy, c->w, c->h, c->col1, c->col2);
            break;
        case PCMD_BORDER_ROUND:
            surf_stroke_round_rect(surf, sx, sy, c->w, c->h, c->radius, c->flags ? c->flags : 1, c->col1);
            break;
        case PCMD_LINE:
            surf_draw_line(surf, ox + c->x, oy + c->y, ox + c->w, oy + c->h, c->radius ? c->radius : 1, c->col1);
            break;
        case PCMD_CIRCLE:
            surf_fill_circle(surf, sx, sy, c->w, c->col1);
            break;
        case PCMD_TEXT: {
            const char *txt = (c->text_off & 0x80000000u)
                ? (ls->css_str + (c->text_off & 0x7FFFFFFFu))
                : (doc->str_pool + c->text_off);
            int bold = (c->flags & CS_BOLD) != 0;
            int ital = (c->flags & CS_ITALIC) != 0;
            int mono = (c->flags & CS_MONO) != 0;
            int glh = font_line_height(c->font_size);
            int ty = sy + (c->h > glh ? (c->h - glh) / 2 : 0);
            int saved_cx1 = surf->clip_x1;
            if ((c->flags & CS_OVERFLOW_HID) && sx + c->w < surf->clip_x1)
                surf->clip_x1 = sx + c->w > surf->clip_x0 ? sx + c->w : surf->clip_x0;
            if (find_len > 0 && cl_contains_ci(txt, c->text_len, find_term)) {
                surf_fill_round_rect(surf, sx - 1, ty, c->w + 2, glh, 3, CSS_RGB(253, 224, 71));
            }
            if (c->flags & CS_UNDERLINE) {
                u16 ul_col = blend_alpha(c->col1, ls->page_bg, 150);
                surf_fill_rect(surf, sx, ty + glh - 2, c->w, 1, ul_col);
            }
            font_draw_utf8(surf, sx, ty, txt, c->text_len, c->font_size, bold, ital, mono, c->col1);
            if (c->flags & CS_STRIKE) {
                surf_fill_rect(surf, sx, ty + glh / 2, c->w, 1, c->col1);
            }
            surf->clip_x1 = saved_cx1;
            break;
        }
        case PCMD_IMAGE: {
            const struct web_image_slot *im = css_image_get(ls, c->slot_or_node);
            const u16 *px = css_image_pixels(ls, im);
            if (im && px) draw_scaled_rgb555(surf, sx, sy, c->w, c->h, px, im->tex_w, im->tex_h, im->has_alpha, (c->flags & 1u) != 0);
            break;
        }
        case PCMD_CANVAS: {
            const struct web_canvas_slot *cv = css_canvas_get(ls, c->slot_or_node);
            const u16 *px = css_canvas_pixels(ls, cv);
            if (cv && px) draw_scaled_rgb555(surf, sx, sy, c->w, c->h, px, cv->w, cv->h, 0, 0);
            break;
        }
        case PCMD_INPUT_BOX: {
            int dn = c->slot_or_node;
            if (dn <= 0 || (u32)dn >= doc->node_count) break;
            const struct dom_node *nd = &doc->nodes[dn];
            int checked = (nd->flags & DOM_F_CHECKED) != 0;
            if (c->flags == 1) { /* checkbox */
                surf_fill_round_rect(surf, sx, sy, c->w, c->h, 3, checked ? CSS_RGB(37, 99, 235) : CSS_RGB(255, 255, 255));
                surf_stroke_round_rect(surf, sx, sy, c->w, c->h, 3, 1, checked ? CSS_RGB(29, 78, 216) : CSS_RGB(148, 163, 184));
                if (checked) {
                    surf_draw_line(surf, sx + 3, sy + 8, sx + 6, sy + 12, 2, CSS_RGB(255, 255, 255));
                    surf_draw_line(surf, sx + 6, sy + 12, sx + 13, sy + 4, 2, CSS_RGB(255, 255, 255));
                }
            } else if (c->flags == 2) { /* radio */
                int r = c->w / 2;
                surf_fill_circle(surf, sx + r, sy + r, r, CSS_RGB(255, 255, 255));
                surf_stroke_circle(surf, sx + r, sy + r, r, 1, checked ? CSS_RGB(37, 99, 235) : CSS_RGB(148, 163, 184));
                if (checked) surf_fill_circle(surf, sx + r, sy + r, r - 4, CSS_RGB(37, 99, 235));
            } else if (c->flags == 3 || c->flags == 4) { /* button or select */
                const char *lbl = ls->css_str + (c->text_off & 0x7FFFFFFFu);
                int fs = c->font_size ? c->font_size : 15;
                int lw = font_measure_utf8(lbl, c->text_len, fs, c->flags == 3, 0);
                int tx = (c->flags == 3) ? (sx + (c->w - lw) / 2) : (sx + 8);
                int ty = sy + (c->h - font_line_height(fs)) / 2;
                font_draw_utf8(surf, tx, ty, lbl, c->text_len, fs, c->flags == 3, 0, 0, c->col1);
                if (c->flags == 4) {
                    char tri[4] = {(char)0xE2, (char)0x96, (char)0xBE, 0};
                    font_draw_utf8(surf, sx + c->w - 16, ty, tri, 3, fs, 0, 0, 0, CSS_RGB(100, 116, 139));
                }
            } else { /* text / password / search / textarea */
                int fs = c->font_size ? c->font_size : 15;
                const char *val = dom_input_value(doc, dn);
                const char *tp = (nd->tag == TAG_INPUT) ? dom_attr_get(doc, dn, "type") : 0;
                int is_pw = tp && cl_strcasecmp(tp, "password") == 0;
                int vlen = cl_strlen(val);

                int prev_x0 = surf->clip_x0, prev_y0 = surf->clip_y0, prev_x1 = surf->clip_x1, prev_y1 = surf->clip_y1;
                int cx0 = sx + 6 > prev_x0 ? sx + 6 : prev_x0;
                int cx1 = sx + c->w - 6 < prev_x1 ? sx + c->w - 6 : prev_x1;
                if (cx1 > cx0) {
                    surf->clip_x0 = cx0; surf->clip_x1 = cx1;
                    int ty = sy + (nd->tag == TAG_TEXTAREA ? 6 : (c->h - font_line_height(fs)) / 2);
                    if (vlen > 0) {
                        char stars[128];
                        const char *shown = val;
                        int slen = vlen;
                        if (is_pw) {
                            slen = vlen > 120 ? 120 : vlen;
                            for (int k = 0; k < slen; k++) stars[k] = '*';
                            stars[slen] = 0;
                            shown = stars;
                        }
                        int full_w = font_measure_utf8(shown, slen, fs, 0, 0);
                        int scroll_in = (dn == focused_node && full_w > (cx1 - cx0 - 6)) ? (full_w - (cx1 - cx0 - 6)) : 0;
                        font_draw_utf8(surf, sx + 8 - scroll_in, ty, shown, slen, fs, 0, 0, 0, c->col1);
                        if (dn == focused_node) {
                            int cpos = caret_pos;
                            if (cpos < 0 || cpos > slen) cpos = slen;
                            int cw = font_measure_utf8(shown, cpos, fs, 0, 0);
                            surf_fill_rect(surf, sx + 8 - scroll_in + cw, ty + 1, 2, font_line_height(fs) - 2, CSS_RGB(37, 99, 235));
                        }
                    } else {
                        const char *ph = dom_attr_get(doc, dn, "placeholder");
                        if (ph && ph[0]) {
                            font_draw_utf8(surf, sx + 8, ty, ph, cl_strlen(ph), fs, 0, 0, 0, CSS_RGB(156, 163, 175));
                        }
                        if (dn == focused_node) {
                            surf_fill_rect(surf, sx + 8, ty + 1, 2, font_line_height(fs) - 2, CSS_RGB(37, 99, 235));
                        }
                    }
                    surf->clip_x0 = prev_x0; surf->clip_y0 = prev_y0; surf->clip_x1 = prev_x1; surf->clip_y1 = prev_y1;
                }
            }
            break;
        }
        default:
            break;
        }
    }

    /* Draw focus outline ring around focused link/button/input */
    if (focused_node > 0 && (u32)focused_node < doc->node_count) {
        const struct dom_node *fn = &doc->nodes[focused_node];
        if (fn->box_w > 0 && fn->box_h > 0) {
            surf_stroke_round_rect(surf, ox + fn->box_x - 2, oy + fn->box_y - 2,
                                   fn->box_w + 4, fn->box_h + 4, 4, 2, CSS_RGB(37, 99, 235));
        }
    }
    surf_clip(surf, 0, 0, surf->w, surf->h);
}

/* ---- Hit-Testing & Keyboard Focus Traversal ---- */

const struct hit_box *css_hit_test(const struct layout_state *ls, int doc_x, int doc_y)
{
    if (!ls) return 0;
    /* Search back-to-front so topmost painted interactive element wins */
    for (int i = ls->hit_count - 1; i >= 0; i--) {
        const struct hit_box *hb = &ls->hits[i];
        if (doc_x >= hb->x && doc_x < hb->x + hb->w &&
            doc_y >= hb->y && doc_y < hb->y + hb->h)
            return hb;
    }
    return 0;
}

int css_hit_count(const struct layout_state *ls)
{
    return ls ? ls->hit_count : 0;
}

const struct hit_box *css_hit_get(const struct layout_state *ls, int idx)
{
    if (!ls || idx < 0 || idx >= ls->hit_count) return 0;
    return &ls->hits[idx];
}

int css_next_focus(const struct layout_state *ls, int cur_dom_node, int dir)
{
    if (!ls || ls->hit_count == 0) return -1;
    /* Deduplicate consecutive hit boxes belonging to the same action_node */
    s16 order[1024];
    int n = 0;
    for (int i = 0; i < ls->hit_count && n < 1024; i++) {
        s16 target = ls->hits[i].action_node > 0 ? ls->hits[i].action_node : ls->hits[i].dom_node;
        if (target <= 0) continue;
        int seen = 0;
        for (int k = 0; k < n; k++) if (order[k] == target) { seen = 1; break; }
        if (!seen) order[n++] = target;
    }
    if (n == 0) return -1;
    int pos = -1;
    for (int i = 0; i < n; i++) if (order[i] == cur_dom_node) { pos = i; break; }
    if (pos < 0) return dir >= 0 ? order[0] : order[n - 1];
    int next = (pos + (dir >= 0 ? 1 : n - 1)) % n;
    return order[next];
}

int css_node_doc_y(const struct dom_doc *doc, int dom_node)
{
    if (!doc || dom_node <= 0 || (u32)dom_node >= doc->node_count) return 0;
    return doc->nodes[dom_node].box_y;
}
