/* svg_render.c: Freestanding integer SVG vector & Bezier <path> rasterizer
   for AliBrowser (external .svg images + inline <svg> DOM icons/logos).
   Zero float/double, zero 64-bit division, zero static .bss. */
#include "svg_render.h"
#include "css_layout.h"

typedef signed char s8;

static int sv_ws(int c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f';
}

static int sv_lo(int c)
{
    return (c >= 'A' && c <= 'Z') ? c + 32 : c;
}

static int sv_digit(int c)
{
    return c >= '0' && c <= '9';
}

static int sv_len(const char *s)
{
    int n = 0;
    if (!s) return 0;
    while (s[n]) n++;
    return n;
}

static int sv_eq_ci_n(const char *a, const char *b, int n)
{
    for (int i = 0; i < n; i++) {
        if (sv_lo((u8)a[i]) != sv_lo((u8)b[i]))
            return 0;
    }
    return 1;
}

static int sv_starts_ci(const char *s, int slen, const char *p)
{
    int pl = sv_len(p);
    if (slen < pl) return 0;
    return sv_eq_ci_n(s, p, pl);
}

/* Parse decimal number into 1/16th fixed-point units (x16). Advances *io_pos. */
static int sv_parse_num16(const char *s, int len, int *io_pos, s32 *out_v16)
{
    int i = *io_pos;
    while (i < len && (sv_ws((u8)s[i]) || s[i] == ',')) i++;
    if (i >= len) return 0;

    int neg = 0;
    if (s[i] == '+' || s[i] == '-') {
        neg = (s[i] == '-');
        i++;
    }
    int has_d = 0;
    s32 ipart = 0;
    while (i < len && sv_digit((u8)s[i])) {
        has_d = 1;
        if (ipart < 2000000)
            ipart = ipart * 10 + (s[i] - '0');
        i++;
    }
    s32 fnum = 0, fden = 1;
    if (i < len && s[i] == '.') {
        i++;
        while (i < len && sv_digit((u8)s[i])) {
            has_d = 1;
            if (fden < 10000) {
                fnum = fnum * 10 + (s[i] - '0');
                fden *= 10;
            }
            i++;
        }
    }
    if (!has_d) return 0;

    /* Optional scientific notation (e.g. 1.5e-3 in optimized SVGs) */
    if (i + 1 < len && (s[i] == 'e' || s[i] == 'E') &&
        (sv_digit((u8)s[i + 1]) || ((s[i + 1] == '+' || s[i + 1] == '-') && i + 2 < len && sv_digit((u8)s[i + 2])))) {
        i++;
        int eneg = 0;
        if (s[i] == '+' || s[i] == '-') { eneg = (s[i] == '-'); i++; }
        int expv = 0;
        while (i < len && sv_digit((u8)s[i])) {
            if (expv < 20) expv = expv * 10 + (s[i] - '0');
            i++;
        }
        if (eneg && expv >= 2) {
            ipart = 0; fnum = 0;
        } else if (!eneg) {
            while (expv-- > 0 && ipart < 200000) {
                ipart = ipart * 10 + (fden > 1 ? (fnum * 10) / fden : 0);
                fnum = (fnum * 10) % fden;
            }
        }
    }

    s32 v16 = ipart * 16 + (fnum * 16 + (fden >> 1)) / fden;
    *out_v16 = neg ? -v16 : v16;
    *io_pos = i;
    return 1;
}

static int sv_parse_flag(const char *s, int len, int *io_pos, int *out_f)
{
    int i = *io_pos;
    while (i < len && (sv_ws((u8)s[i]) || s[i] == ',')) i++;
    if (i < len && (s[i] == '0' || s[i] == '1')) {
        *out_f = (s[i] - '0');
        *io_pos = i + 1;
        return 1;
    }
    return 0;
}

static s32 sv_parse_dim_px(const char *s, int len)
{
    if (!s || len <= 0) return 0;
    int pos = 0;
    s32 v16 = 0;
    if (!sv_parse_num16(s, len, &pos, &v16) || v16 <= 0) return 0;
    while (pos < len && sv_ws((u8)s[pos])) pos++;
    int ulen = len - pos;
    if (ulen >= 1 && s[pos] == '%') return 0; /* percentage width/height defers to viewBox */
    if (ulen >= 3 && sv_eq_ci_n(s + pos, "rem", 3)) return v16; /* 16px * (v16/16) = v16 */
    if (ulen >= 2 && sv_eq_ci_n(s + pos, "em", 2)) return v16;
    if (ulen >= 2 && sv_eq_ci_n(s + pos, "pt", 2)) return (v16 * 4 + 48) / 48;
    return (v16 + 8) >> 4;
}

/* ---- Transform Matrix (2D affine in 1/256th fixed point) ---- */
struct sv_mat {
    s32 a, b, c, d; /* 2x2 linear part, 256 = 1.0 */
    s32 tx, ty;     /* translation in 1/16th user units (x16) */
};

static struct sv_mat sv_mat_ident(void)
{
    struct sv_mat m = {256, 0, 0, 256, 0, 0};
    return m;
}

static struct sv_mat sv_mat_mul(struct sv_mat p, struct sv_mat ch)
{
    struct sv_mat r;
    r.a  = (p.a * ch.a + p.c * ch.b) >> 8;
    r.b  = (p.b * ch.a + p.d * ch.b) >> 8;
    r.c  = (p.a * ch.c + p.c * ch.d) >> 8;
    r.d  = (p.b * ch.c + p.d * ch.d) >> 8;
    r.tx = p.tx + ((p.a * ch.tx + p.c * ch.ty) >> 8);
    r.ty = p.ty + ((p.b * ch.tx + p.d * ch.ty) >> 8);
    return r;
}

static struct sv_mat sv_parse_transform(const char *s, int len)
{
    struct sv_mat cur = sv_mat_ident();
    if (!s || len <= 0) return cur;
    int i = 0;
    while (i < len) {
        while (i < len && (sv_ws((u8)s[i]) || s[i] == ',')) i++;
        int ns = i;
        while (i < len && ((s[i] >= 'a' && s[i] <= 'z') || (s[i] >= 'A' && s[i] <= 'Z'))) i++;
        int nl = i - ns;
        while (i < len && sv_ws((u8)s[i])) i++;
        if (nl <= 0 || i >= len || s[i] != '(') { i++; continue; }
        i++; /* skip '(' */
        int ae = i;
        while (ae < len && s[ae] != ')') ae++;
        s32 args[6] = {0, 0, 0, 0, 0, 0};
        int na = 0, ap = i;
        while (ap < ae && na < 6) {
            if (!sv_parse_num16(s, ae, &ap, &args[na])) break;
            na++;
        }
        struct sv_mat m = sv_mat_ident();
        if (nl == 9 && sv_eq_ci_n(s + ns, "translate", 9) && na >= 1) {
            m.tx = args[0];
            m.ty = (na >= 2) ? args[1] : 0;
        } else if (nl == 5 && sv_eq_ci_n(s + ns, "scale", 5) && na >= 1) {
            m.a = args[0] * 16;
            m.d = ((na >= 2) ? args[1] : args[0]) * 16;
        } else if (nl == 6 && sv_eq_ci_n(s + ns, "matrix", 6) && na == 6) {
            m.a = args[0] * 16;
            m.b = args[1] * 16;
            m.c = args[2] * 16;
            m.d = args[3] * 16;
            m.tx = args[4];
            m.ty = args[5];
        }
        cur = sv_mat_mul(cur, m);
        i = (ae < len) ? ae + 1 : ae;
    }
    return cur;
}

/* ---- Scanline Polygon Edge Table & 2x2 Supersampled Rasterizer ---- */

struct sv_edge {
    s16 y0, y1;     /* 2x supersampled Y range [y0, y1) */
    s32 x_fp;       /* X at y0 in 16.8 fixed point (2x supersampled X * 256) */
    s32 dx_dy;      /* delta X per 2x scanline in 16.8 fixed point */
    s8  dir;        /* +1 downward, -1 upward */
    u8  pad[3];
};

struct sv_named_col {
    u32 hash;
    u16 col;
    u8  is_none;
    u8  pad;
};

#define SV_MAX_NAMED 32

struct sv_ctx {
    u16 *dst;
    int  dst_w, dst_h;
    int  sub_w, sub_h;      /* 2 * dst_w, 2 * dst_h */
    s32  vb_x16, vb_y16;
    s32  vb_w16, vb_h16;
    s32  scale_num, scale_den;
    s32  off_x_sub16, off_y_sub16;
    u16  current_color;
    u16  bg_hint;
    int  shapes_drawn;

    struct sv_edge *edges;
    int  edge_cap;
    int  edge_cnt;
    s16  min_y, max_y;

    u8  *cov_row;           /* dst_w coverage counters (0..4) per output row */

    int  named_cnt;
    struct sv_named_col named[SV_MAX_NAMED]; /* gradients #id and .class fills */
};

static u32 sv_hash(const char *s, int len)
{
    u32 h = 5381u;
    for (int i = 0; i < len; i++)
        h = ((h << 5) + h) ^ (u32)sv_lo((u8)s[i]);
    return h ? h : 1u;
}

static void sv_add_named(struct sv_ctx *c, const char *name, int len, u16 col, int is_none)
{
    if (len <= 0 || c->named_cnt >= SV_MAX_NAMED) return;
    u32 h = sv_hash(name, len);
    for (int i = 0; i < c->named_cnt; i++) {
        if (c->named[i].hash == h) {
            c->named[i].col = col;
            c->named[i].is_none = (u8)is_none;
            return;
        }
    }
    int idx = c->named_cnt++;
    c->named[idx].hash = h;
    c->named[idx].col = col;
    c->named[idx].is_none = (u8)is_none;
}

static int sv_lookup_named(const struct sv_ctx *c, const char *name, int len, u16 *out_col, int *out_none)
{
    u32 h = sv_hash(name, len);
    for (int i = 0; i < c->named_cnt; i++) {
        if (c->named[i].hash == h) {
            *out_col = c->named[i].col;
            *out_none = c->named[i].is_none;
            return 1;
        }
    }
    return 0;
}

static u16 sv_blend4(u16 fg, u16 bg, int cov)
{
    if (cov >= 4) return fg;
    if (cov <= 0) return bg;
    if ((bg & 0x8000u) == 0) {
        return (cov >= 2) ? fg : 0x0000u;
    }
    int fr = (fg >> 10) & 31, fg_g = (fg >> 5) & 31, fb = fg & 31;
    int br = (bg >> 10) & 31, bg_g = (bg >> 5) & 31, bb = bg & 31;
    int r = (fr * cov + br * (4 - cov) + 2) >> 2;
    int g = (fg_g * cov + bg_g * (4 - cov) + 2) >> 2;
    int b = (fb * cov + bb * (4 - cov) + 2) >> 2;
    return (u16)(0x8000u | (r << 10) | (g << 5) | b);
}

/* Map user-space (x16, y16) through `m` and viewBox into 2x-supersampled x16 coords */
static void sv_map_pt(const struct sv_ctx *c, struct sv_mat m, s32 ux16, s32 uy16, s32 *ox_sub16, s32 *oy_sub16)
{
    s32 tx = m.tx + ((m.a * ux16 + m.c * uy16) >> 8);
    s32 ty = m.ty + ((m.b * ux16 + m.d * uy16) >> 8);
    s32 rx = tx - c->vb_x16;
    s32 ry = ty - c->vb_y16;
    s32 den = c->scale_den;
    s32 num = c->scale_num;
    while (rx > 65535 || rx < -65535 || ry > 65535 || ry < -65535 || den > 65535) {
        rx >>= 2; ry >>= 2; den >>= 2;
        if (den < 1) { den = 1; break; }
    }
    *ox_sub16 = c->off_x_sub16 + (rx * num) / den;
    *oy_sub16 = c->off_y_sub16 + (ry * num) / den;
}

static void sv_reset_edges(struct sv_ctx *c)
{
    c->edge_cnt = 0;
    c->min_y = (s16)c->sub_h;
    c->max_y = 0;
}

/* Add a directed line segment in 2x-supersampled x16 coordinates */
static void sv_add_seg_sub16(struct sv_ctx *c, s32 x0_16, s32 y0_16, s32 x1_16, s32 y1_16)
{
    if (c->edge_cnt >= c->edge_cap) return;
    /* Round to integer 2x sub-scanlines (center sampling at +8) */
    int iy0 = (y0_16 + 8) >> 4;
    int iy1 = (y1_16 + 8) >> 4;
    if (iy0 == iy1) return;

    s8 dir = 1;
    if (iy0 > iy1) {
        int ti = iy0; iy0 = iy1; iy1 = ti;
        s32 tx = x0_16; x0_16 = x1_16; x1_16 = tx;
        s32 ty = y0_16; y0_16 = y1_16; y1_16 = ty;
        dir = -1;
    }
    if (iy1 <= 0 || iy0 >= c->sub_h) return;

    s32 dy16 = y1_16 - y0_16;
    if (dy16 < 4) dy16 = 4;
    s32 dx16 = x1_16 - x0_16;
    /* dx_dy in 16.8 fixed point per full sub-scanline (16 units of y_16) */
    s32 dx_dy = (dx16 * 256) / dy16;
    /* Advance to first sub-scanline center (iy0 * 16 + 8) */
    int clip_y0 = iy0 < 0 ? 0 : iy0;
    int clip_y1 = iy1 > c->sub_h ? c->sub_h : iy1;
    if (clip_y0 >= clip_y1) return;

    s32 start_y16 = clip_y0 * 16 + 8;
    s32 x_fp = x0_16 * 16 + ((start_y16 - y0_16) * dx_dy) / 16;

    struct sv_edge *e = &c->edges[c->edge_cnt++];
    e->y0 = (s16)clip_y0;
    e->y1 = (s16)clip_y1;
    e->x_fp = x_fp;
    e->dx_dy = dx_dy;
    e->dir = dir;
    if (clip_y0 < c->min_y) c->min_y = (s16)clip_y0;
    if (clip_y1 > c->max_y) c->max_y = (s16)clip_y1;
}

static void sv_fill_edges(struct sv_ctx *c, u16 col, int even_odd)
{
    if (c->edge_cnt <= 0 || (col & 0x8000u) == 0 || c->min_y >= c->max_y) return;

    int row_start = c->min_y >> 1;
    int row_end = (c->max_y + 1) >> 1;
    if (row_start < 0) row_start = 0;
    if (row_end > c->dst_h) row_end = c->dst_h;

    s32 xs[128];
    s8  dirs[128];

    for (int py = row_start; py < row_end; py++) {
        u8 *cov = c->cov_row;
        for (int x = 0; x < c->dst_w; x++) cov[x] = 0;

        for (int sub = 0; sub < 2; sub++) {
            int sy = py * 2 + sub;
            int n = 0;
            for (int i = 0; i < c->edge_cnt; i++) {
                struct sv_edge *e = &c->edges[i];
                if (sy >= e->y0 && sy < e->y1) {
                    if (n < 128) {
                        s32 cx = e->x_fp + (sy - e->y0) * e->dx_dy;
                        /* Insertion sort by cx */
                        int k = n - 1;
                        while (k >= 0 && xs[k] > cx) {
                            xs[k + 1] = xs[k];
                            dirs[k + 1] = dirs[k];
                            k--;
                        }
                        xs[k + 1] = cx;
                        dirs[k + 1] = e->dir;
                        n++;
                    }
                }
            }
            if (n < 2) continue;

            if (even_odd) {
                for (int i = 0; i + 1 < n; i += 2) {
                    int sx0 = (xs[i] + 128) >> 8;
                    int sx1 = (xs[i + 1] + 128) >> 8;
                    if (sx0 < 0) sx0 = 0;
                    if (sx1 > c->sub_w) sx1 = c->sub_w;
                    for (int sx = sx0; sx < sx1; sx++)
                        cov[sx >> 1]++;
                }
            } else {
                int wind = 0;
                int span_x0 = 0;
                for (int i = 0; i < n; i++) {
                    int prev = wind;
                    wind += dirs[i];
                    if (prev == 0 && wind != 0) {
                        span_x0 = (xs[i] + 128) >> 8;
                    } else if (prev != 0 && wind == 0) {
                        int sx0 = span_x0 < 0 ? 0 : span_x0;
                        int sx1 = (xs[i] + 128) >> 8;
                        if (sx1 > c->sub_w) sx1 = c->sub_w;
                        for (int sx = sx0; sx < sx1; sx++)
                            cov[sx >> 1]++;
                    }
                }
            }
        }

        u16 *drow = c->dst + py * c->dst_w;
        u16 bg_h = c->bg_hint;
        for (int x = 0; x < c->dst_w; x++) {
            int cv = cov[x];
            if (!cv) continue;
            u16 base = drow[x];
            if ((base & 0x8000u) == 0 && (bg_h & 0x8000u) != 0)
                base = bg_h;
            drow[x] = sv_blend4(col, base, cv);
        }
    }
    c->shapes_drawn++;
}

/* Draw thick stroked segment in 2x-supersampled x16 coordinates */
static void sv_stroke_seg_sub16(struct sv_ctx *c, s32 x0_16, s32 y0_16, s32 x1_16, s32 y1_16, int half_px, u16 col)
{
    if ((col & 0x8000u) == 0) return;
    int px0 = (x0_16 + 16) >> 5;
    int py0 = (y0_16 + 16) >> 5;
    int px1 = (x1_16 + 16) >> 5;
    int py1 = (y1_16 + 16) >> 5;
    int dx = px1 > px0 ? (px1 - px0) : (px0 - px1);
    int sx = px0 < px1 ? 1 : -1;
    int dy = py1 > py0 ? -(py1 - py0) : -(py0 - py1);
    int sy = py0 < py1 ? 1 : -1;
    int err = dx + dy;
    int r = half_px < 0 ? 0 : half_px;
    for (int g = 0; g < 2048; g++) {
        for (int oy = -r; oy <= r; oy++) {
            int yy = py0 + oy;
            if ((unsigned)yy >= (unsigned)c->dst_h) continue;
            for (int ox = -r; ox <= r; ox++) {
                int xx = px0 + ox;
                if ((unsigned)xx < (unsigned)c->dst_w)
                    c->dst[yy * c->dst_w + xx] = col;
            }
        }
        if (px0 == px1 && py0 == py1) break;
        int e2 = err * 2;
        if (e2 >= dy) { err += dy; px0 += sx; }
        if (e2 <= dx) { err += dx; py0 += sy; }
    }
}

/* ---- Bezier Flattening & SVG <path d="..."> Interpreter ---- */

struct sv_path_emit {
    struct sv_ctx *ctx;
    struct sv_mat  mat;
    u16            stroke_col;
    int            stroke_half;
    int            do_fill;
    int            do_stroke;
    s32            cur_sx, cur_sy;
    s32            sub_sx, sub_sy;
    int            has_sub;
};

static void sv_path_move(struct sv_path_emit *pe, s32 ux16, s32 uy16)
{
    s32 sx, sy;
    sv_map_pt(pe->ctx, pe->mat, ux16, uy16, &sx, &sy);
    pe->cur_sx = sx; pe->cur_sy = sy;
    pe->sub_sx = sx; pe->sub_sy = sy;
    pe->has_sub = 1;
}

static void sv_path_line(struct sv_path_emit *pe, s32 ux16, s32 uy16)
{
    s32 sx, sy;
    sv_map_pt(pe->ctx, pe->mat, ux16, uy16, &sx, &sy);
    if (!pe->has_sub) {
        pe->cur_sx = pe->sub_sx = sx;
        pe->cur_sy = pe->sub_sy = sy;
        pe->has_sub = 1;
        return;
    }
    if (pe->do_fill)
        sv_add_seg_sub16(pe->ctx, pe->cur_sx, pe->cur_sy, sx, sy);
    if (pe->do_stroke)
        sv_stroke_seg_sub16(pe->ctx, pe->cur_sx, pe->cur_sy, sx, sy, pe->stroke_half, pe->stroke_col);
    pe->cur_sx = sx;
    pe->cur_sy = sy;
}

static void sv_path_close(struct sv_path_emit *pe)
{
    if (!pe->has_sub) return;
    if (pe->cur_sx != pe->sub_sx || pe->cur_sy != pe->sub_sy) {
        if (pe->do_fill)
            sv_add_seg_sub16(pe->ctx, pe->cur_sx, pe->cur_sy, pe->sub_sx, pe->sub_sy);
        if (pe->do_stroke)
            sv_stroke_seg_sub16(pe->ctx, pe->cur_sx, pe->cur_sy, pe->sub_sx, pe->sub_sy, pe->stroke_half, pe->stroke_col);
        pe->cur_sx = pe->sub_sx;
        pe->cur_sy = pe->sub_sy;
    }
}

static void sv_cubic_subdiv(struct sv_path_emit *pe,
                            s32 x0, s32 y0, s32 x1, s32 y1, s32 x2, s32 y2, s32 x3, s32 y3, int depth)
{
    if (depth >= 4) {
        if (pe->do_fill) sv_add_seg_sub16(pe->ctx, pe->cur_sx, pe->cur_sy, x3, y3);
        if (pe->do_stroke) sv_stroke_seg_sub16(pe->ctx, pe->cur_sx, pe->cur_sy, x3, y3, pe->stroke_half, pe->stroke_col);
        pe->cur_sx = x3; pe->cur_sy = y3;
        return;
    }
    /* Flatness test in 2x subpixel x16 units (threshold = 12 => 0.375 dst pixel) */
    s32 dx = x3 - x0, dy = y3 - y0;
    s32 d1x = x1 * 3 - x0 * 2 - x3, d1y = y1 * 3 - y0 * 2 - y3;
    s32 d2x = x2 * 3 - x0 - x3 * 2, d2y = y2 * 3 - y0 - y3 * 2;
    if (d1x < 0) d1x = -d1x;
    if (d1y < 0) d1y = -d1y;
    if (d2x < 0) d2x = -d2x;
    if (d2y < 0) d2y = -d2y;
    (void)dx; (void)dy;
    if (d1x + d1y <= 24 && d2x + d2y <= 24) {
        if (pe->do_fill) sv_add_seg_sub16(pe->ctx, pe->cur_sx, pe->cur_sy, x3, y3);
        if (pe->do_stroke) sv_stroke_seg_sub16(pe->ctx, pe->cur_sx, pe->cur_sy, x3, y3, pe->stroke_half, pe->stroke_col);
        pe->cur_sx = x3; pe->cur_sy = y3;
        return;
    }
    s32 x01 = (x0 + x1) >> 1, y01 = (y0 + y1) >> 1;
    s32 x12 = (x1 + x2) >> 1, y12 = (y1 + y2) >> 1;
    s32 x23 = (x2 + x3) >> 1, y23 = (y2 + y3) >> 1;
    s32 x012 = (x01 + x12) >> 1, y012 = (y01 + y12) >> 1;
    s32 x123 = (x12 + x23) >> 1, y123 = (y12 + y23) >> 1;
    s32 xm = (x012 + x123) >> 1, ym = (y012 + y123) >> 1;
    sv_cubic_subdiv(pe, x0, y0, x01, y01, x012, y012, xm, ym, depth + 1);
    sv_cubic_subdiv(pe, xm, ym, x123, y123, x23, y23, x3, y3, depth + 1);
}

static void sv_path_cubic(struct sv_path_emit *pe, s32 c1x, s32 c1y, s32 c2x, s32 c2y, s32 ex, s32 ey)
{
    s32 x1, y1, x2, y2, x3, y3;
    sv_map_pt(pe->ctx, pe->mat, c1x, c1y, &x1, &y1);
    sv_map_pt(pe->ctx, pe->mat, c2x, c2y, &x2, &y2);
    sv_map_pt(pe->ctx, pe->mat, ex, ey, &x3, &y3);
    sv_cubic_subdiv(pe, pe->cur_sx, pe->cur_sy, x1, y1, x2, y2, x3, y3, 0);
}

static void sv_path_quad(struct sv_path_emit *pe, s32 qx, s32 qy, s32 ux0, s32 uy0, s32 ex, s32 ey)
{
    /* Degree-elevate quadratic Bezier to exact cubic Bezier */
    s32 c1x = ux0 + ((qx - ux0) * 2) / 3;
    s32 c1y = uy0 + ((qy - uy0) * 2) / 3;
    s32 c2x = ex + ((qx - ex) * 2) / 3;
    s32 c2y = ey + ((qy - ey) * 2) / 3;
    sv_path_cubic(pe, c1x, c1y, c2x, c2y, ex, ey);
}

/* Approximate SVG elliptical arc endpoint with smooth quadratic/cubic bulge so rounded badges & circles in <path> look crisp */
static void sv_path_arc(struct sv_path_emit *pe, s32 ux0, s32 uy0, s32 rx16, s32 ry16,
                        int large_arc, int sweep, s32 ux1, s32 uy1)
{
    if ((ux0 == ux1 && uy0 == uy1) || rx16 == 0 || ry16 == 0) {
        sv_path_line(pe, ux1, uy1);
        return;
    }
    if (rx16 < 0) rx16 = -rx16;
    if (ry16 < 0) ry16 = -ry16;
    s32 mx = (ux0 + ux1) >> 1;
    s32 my = (uy0 + uy1) >> 1;
    s32 dx = ux1 - ux0;
    s32 dy = uy1 - uy0;
    /* Perpendicular vector (-dy, dx) for sweep=0 or (dy, -dx) for sweep=1 */
    s32 px = sweep ? dy : -dy;
    s32 py = sweep ? -dx : dx;
    if (large_arc) { px = -px; py = -py; }
    /* Semicircle or quarter-circle bulge approximation */
    s32 adx = dx < 0 ? -dx : dx;
    s32 ady = dy < 0 ? -dy : dy;
    s32 chord = adx > ady ? (adx + (ady >> 1)) : (ady + (adx >> 1));
    if (chord < 1) chord = 1;
    s32 r_avg = (rx16 + ry16) >> 1;
    if (r_avg * 2 < chord) r_avg = (chord + 1) >> 1;
    /* Sagitta s ~ chord^2 / (8 * r), capped at r_avg for semicircle */
    s32 sag = (chord > 4096) ? (r_avg >> 1) : ((chord * chord) / (8 * r_avg > 0 ? 8 * r_avg : 8));
    if (large_arc) sag = r_avg + (r_avg - sag);
    if (sag > r_avg * 2) sag = r_avg * 2;
    /* Split into 2 quadratic halves via arc midpoint (mx + px * sag / chord) */
    s32 amx = mx + (px * sag) / chord;
    s32 amy = my + (py * sag) / chord;
    s32 q1x = ((ux0 + amx) >> 1) + (px * sag) / (chord * 4);
    s32 q1y = ((uy0 + amy) >> 1) + (py * sag) / (chord * 4);
    s32 q2x = ((amx + ux1) >> 1) + (px * sag) / (chord * 4);
    s32 q2y = ((amy + uy1) >> 1) + (py * sag) / (chord * 4);
    sv_path_quad(pe, q1x, q1y, ux0, uy0, amx, amy);
    sv_path_quad(pe, q2x, q2y, amx, amy, ux1, uy1);
}

static void sv_render_path_d(struct sv_ctx *c, struct sv_mat mat, const char *d, int dlen,
                             u16 fill_col, int has_fill, int even_odd,
                             u16 stroke_col, int has_stroke, int stroke_px)
{
    if (!d || dlen <= 0 || (!has_fill && !has_stroke)) return;
    sv_reset_edges(c);

    struct sv_path_emit pe;
    pe.ctx = c;
    pe.mat = mat;
    pe.stroke_col = stroke_col;
    pe.stroke_half = stroke_px > 1 ? (stroke_px / 2) : 0;
    pe.do_fill = has_fill;
    pe.do_stroke = has_stroke;
    pe.cur_sx = pe.cur_sy = pe.sub_sx = pe.sub_sy = 0;
    pe.has_sub = 0;

    s32 cx = 0, cy = 0;
    s32 sub_x = 0, sub_y = 0;
    s32 last_c2x = 0, last_c2y = 0;
    s32 last_qx = 0, last_qy = 0;
    char cmd = 0, prev_cmd = 0;
    int pos = 0;

    while (pos < dlen) {
        while (pos < dlen && (sv_ws((u8)d[pos]) || d[pos] == ',')) pos++;
        if (pos >= dlen) break;
        char ch = d[pos];
        if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z')) {
            cmd = ch;
            pos++;
        } else if (!cmd) {
            break;
        }

        if (cmd == 'Z' || cmd == 'z') {
            sv_path_close(&pe);
            cx = sub_x; cy = sub_y;
            prev_cmd = cmd;
            cmd = 0;
            continue;
        }

        int rel = (cmd >= 'a' && cmd <= 'z');
        char ucmd = (char)(rel ? (cmd - 32) : cmd);

        if (ucmd == 'M') {
            s32 x, y;
            if (!sv_parse_num16(d, dlen, &pos, &x) || !sv_parse_num16(d, dlen, &pos, &y)) break;
            if (rel) { x += cx; y += cy; }
            cx = sub_x = x; cy = sub_y = y;
            sv_path_move(&pe, cx, cy);
            prev_cmd = cmd;
            /* Subsequent coordinate pairs after M/m are implicit L/l per SVG 1.1 */
            cmd = rel ? 'l' : 'L';
        } else if (ucmd == 'L') {
            s32 x, y;
            if (!sv_parse_num16(d, dlen, &pos, &x) || !sv_parse_num16(d, dlen, &pos, &y)) break;
            if (rel) { x += cx; y += cy; }
            cx = x; cy = y;
            sv_path_line(&pe, cx, cy);
            prev_cmd = cmd;
        } else if (ucmd == 'H') {
            s32 x;
            if (!sv_parse_num16(d, dlen, &pos, &x)) break;
            if (rel) x += cx;
            cx = x;
            sv_path_line(&pe, cx, cy);
            prev_cmd = cmd;
        } else if (ucmd == 'V') {
            s32 y;
            if (!sv_parse_num16(d, dlen, &pos, &y)) break;
            if (rel) y += cy;
            cy = y;
            sv_path_line(&pe, cx, cy);
            prev_cmd = cmd;
        } else if (ucmd == 'C') {
            s32 x1, y1, x2, y2, x, y;
            if (!sv_parse_num16(d, dlen, &pos, &x1) || !sv_parse_num16(d, dlen, &pos, &y1) ||
                !sv_parse_num16(d, dlen, &pos, &x2) || !sv_parse_num16(d, dlen, &pos, &y2) ||
                !sv_parse_num16(d, dlen, &pos, &x)  || !sv_parse_num16(d, dlen, &pos, &y)) break;
            if (rel) { x1 += cx; y1 += cy; x2 += cx; y2 += cy; x += cx; y += cy; }
            sv_path_cubic(&pe, x1, y1, x2, y2, x, y);
            last_c2x = x2; last_c2y = y2;
            cx = x; cy = y;
            prev_cmd = cmd;
        } else if (ucmd == 'S') {
            s32 x2, y2, x, y;
            if (!sv_parse_num16(d, dlen, &pos, &x2) || !sv_parse_num16(d, dlen, &pos, &y2) ||
                !sv_parse_num16(d, dlen, &pos, &x)  || !sv_parse_num16(d, dlen, &pos, &y)) break;
            if (rel) { x2 += cx; y2 += cy; x += cx; y += cy; }
            s32 x1 = cx, y1 = cy;
            if (prev_cmd == 'C' || prev_cmd == 'c' || prev_cmd == 'S' || prev_cmd == 's') {
                x1 = cx * 2 - last_c2x;
                y1 = cy * 2 - last_c2y;
            }
            sv_path_cubic(&pe, x1, y1, x2, y2, x, y);
            last_c2x = x2; last_c2y = y2;
            cx = x; cy = y;
            prev_cmd = cmd;
        } else if (ucmd == 'Q') {
            s32 x1, y1, x, y;
            if (!sv_parse_num16(d, dlen, &pos, &x1) || !sv_parse_num16(d, dlen, &pos, &y1) ||
                !sv_parse_num16(d, dlen, &pos, &x)  || !sv_parse_num16(d, dlen, &pos, &y)) break;
            if (rel) { x1 += cx; y1 += cy; x += cx; y += cy; }
            sv_path_quad(&pe, x1, y1, cx, cy, x, y);
            last_qx = x1; last_qy = y1;
            cx = x; cy = y;
            prev_cmd = cmd;
        } else if (ucmd == 'T') {
            s32 x, y;
            if (!sv_parse_num16(d, dlen, &pos, &x) || !sv_parse_num16(d, dlen, &pos, &y)) break;
            if (rel) { x += cx; y += cy; }
            s32 x1 = cx, y1 = cy;
            if (prev_cmd == 'Q' || prev_cmd == 'q' || prev_cmd == 'T' || prev_cmd == 't') {
                x1 = cx * 2 - last_qx;
                y1 = cy * 2 - last_qy;
            }
            sv_path_quad(&pe, x1, y1, cx, cy, x, y);
            last_qx = x1; last_qy = y1;
            cx = x; cy = y;
            prev_cmd = cmd;
        } else if (ucmd == 'A') {
            s32 rx, ry, rot, x, y;
            int larc = 0, swp = 0;
            if (!sv_parse_num16(d, dlen, &pos, &rx) || !sv_parse_num16(d, dlen, &pos, &ry) ||
                !sv_parse_num16(d, dlen, &pos, &rot) ||
                !sv_parse_flag(d, dlen, &pos, &larc) || !sv_parse_flag(d, dlen, &pos, &swp) ||
                !sv_parse_num16(d, dlen, &pos, &x)  || !sv_parse_num16(d, dlen, &pos, &y)) break;
            (void)rot;
            if (rel) { x += cx; y += cy; }
            sv_path_arc(&pe, cx, cy, rx, ry, larc, swp, x, y);
            cx = x; cy = y;
            prev_cmd = cmd;
        } else {
            pos++;
        }
    }

    if (has_fill) {
        sv_path_close(&pe);
        sv_fill_edges(c, fill_col, even_odd);
    } else if (has_stroke) {
        c->shapes_drawn++;
    }
}

/* ---- Paint Style Helpers (fill, stroke, style="...", url(#grad), .cls) ---- */

struct sv_style {
    u16 fill_col;
    u16 stroke_col;
    u8  has_fill;
    u8  has_stroke;
    u8  even_odd;
    u8  stroke_px;
};

static void sv_apply_paint_val(const struct sv_ctx *c, const char *v, int vlen,
                               u16 current_color, u16 *io_col, u8 *io_has)
{
    while (vlen > 0 && sv_ws((u8)*v)) { v++; vlen--; }
    while (vlen > 0 && sv_ws((u8)v[vlen - 1])) vlen--;
    if (vlen <= 0) return;
    if ((vlen == 4 && sv_eq_ci_n(v, "none", 4)) ||
        (vlen == 11 && sv_eq_ci_n(v, "transparent", 11))) {
        *io_has = 0;
        return;
    }
    if (vlen >= 6 && sv_starts_ci(v, vlen, "url(")) {
        int p = 4;
        while (p < vlen && (sv_ws((u8)v[p]) || v[p] == '"' || v[p] == '\'')) p++;
        if (p < vlen && v[p] == '#') {
            p++;
            int s = p;
            while (p < vlen && v[p] != ')' && v[p] != '"' && v[p] != '\'' && !sv_ws((u8)v[p])) p++;
            u16 nc = 0; int nnone = 0;
            if (sv_lookup_named(c, v + s, p - s, &nc, &nnone)) {
                if (nnone) *io_has = 0;
                else { *io_col = nc; *io_has = 1; }
                return;
            }
        }
    }
    u16 col = css_parse_color(v, vlen, current_color);
    if (col != CSS_COLOR_NONE) {
        *io_col = col;
        *io_has = 1;
    }
}

static void sv_apply_inline_style(const struct sv_ctx *c, const char *st, int slen, struct sv_style *s)
{
    int i = 0;
    while (i < slen) {
        while (i < slen && (sv_ws((u8)st[i]) || st[i] == ';')) i++;
        int ps = i;
        while (i < slen && st[i] != ':' && st[i] != ';') i++;
        if (i >= slen || st[i] == ';') { i++; continue; }
        int pe = i++;
        while (pe > ps && sv_ws((u8)st[pe - 1])) pe--;
        int vs = i;
        while (i < slen && st[i] != ';') i++;
        int ve = i;
        int plen = pe - ps, vlen = ve - vs;
        if (plen == 4 && sv_eq_ci_n(st + ps, "fill", 4))
            sv_apply_paint_val(c, st + vs, vlen, c->current_color, &s->fill_col, &s->has_fill);
        else if (plen == 6 && sv_eq_ci_n(st + ps, "stroke", 6))
            sv_apply_paint_val(c, st + vs, vlen, c->current_color, &s->stroke_col, &s->has_stroke);
        else if (plen == 9 && sv_eq_ci_n(st + ps, "fill-rule", 9)) {
            while (vlen > 0 && sv_ws((u8)st[vs])) { vs++; vlen--; }
            if (vlen >= 7 && sv_starts_ci(st + vs, vlen, "evenodd")) s->even_odd = 1;
            else if (vlen >= 7 && sv_starts_ci(st + vs, vlen, "nonzero")) s->even_odd = 0;
        } else if (plen == 12 && sv_eq_ci_n(st + ps, "stroke-width", 12)) {
            s32 sw = sv_parse_dim_px(st + vs, vlen);
            if (sw > 0) s->stroke_px = (u8)(sw > 12 ? 12 : sw);
        } else if (plen == 7 && sv_eq_ci_n(st + ps, "display", 7)) {
            while (vlen > 0 && sv_ws((u8)st[vs])) { vs++; vlen--; }
            if (vlen >= 4 && sv_starts_ci(st + vs, vlen, "none")) { s->has_fill = 0; s->has_stroke = 0; }
        }
    }
}

static void sv_apply_class_list(const struct sv_ctx *c, const char *cls, int clen, struct sv_style *s)
{
    int i = 0;
    while (i < clen) {
        while (i < clen && sv_ws((u8)cls[i])) i++;
        int ts = i;
        while (i < clen && !sv_ws((u8)cls[i])) i++;
        if (i > ts) {
            char key[72];
            int kl = 0;
            key[kl++] = '.';
            for (int k = ts; k < i && kl < 70; k++) key[kl++] = cls[k];
            u16 nc = 0; int nnone = 0;
            if (sv_lookup_named(c, key, kl, &nc, &nnone)) {
                if (nnone) s->has_fill = 0;
                else { s->fill_col = nc; s->has_fill = 1; }
            }
        }
    }
}

extern int css_svg_draw_data_image(u16 *dst, int dst_w, int dst_h,
                                   int rx0, int ry0, int rw, int rh,
                                   const char *uri, int uri_len);

/* Render basic shapes via path / polygon primitives */
static void sv_render_rect(struct sv_ctx *c, struct sv_mat mat,
                           s32 x16, s32 y16, s32 w16, s32 h16,
                           s32 rx16, s32 ry16, const struct sv_style *st)
{
    if (w16 <= 0 || h16 <= 0 || (!st->has_fill && !st->has_stroke)) return;
    if (rx16 > 0 && ry16 <= 0) ry16 = rx16;
    else if (ry16 > 0 && rx16 <= 0) rx16 = ry16;
    if (rx16 * 2 > w16) rx16 = w16 >> 1;
    if (ry16 * 2 > h16) ry16 = h16 >> 1;

    sv_reset_edges(c);
    struct sv_path_emit pe = {c, mat, st->stroke_col, st->stroke_px / 2, st->has_fill, st->has_stroke, 0, 0, 0, 0, 0};
    if (rx16 <= 0 || ry16 <= 0) {
        sv_path_move(&pe, x16, y16);
        sv_path_line(&pe, x16 + w16, y16);
        sv_path_line(&pe, x16 + w16, y16 + h16);
        sv_path_line(&pe, x16, y16 + h16);
        sv_path_close(&pe);
    } else {
        s32 kx = (rx16 * 141) >> 8;
        s32 ky = (ry16 * 141) >> 8;
        s32 r = x16 + w16, b = y16 + h16;
        sv_path_move(&pe, x16 + rx16, y16);
        sv_path_line(&pe, r - rx16, y16);
        sv_path_cubic(&pe, r - rx16 + kx, y16, r, y16 + ry16 - ky, r, y16 + ry16);
        sv_path_line(&pe, r, b - ry16);
        sv_path_cubic(&pe, r, b - ry16 + ky, r - rx16 + kx, b, r - rx16, b);
        sv_path_line(&pe, x16 + rx16, b);
        sv_path_cubic(&pe, x16 + rx16 - kx, b, x16, b - ry16 + ky, x16, b - ry16);
        sv_path_line(&pe, x16, y16 + ry16);
        sv_path_cubic(&pe, x16, y16 + ry16 - ky, x16 + rx16 - kx, y16, x16 + rx16, y16);
        sv_path_close(&pe);
    }
    if (st->has_fill) sv_fill_edges(c, st->fill_col, 0);
    else if (st->has_stroke) c->shapes_drawn++;
}

static void sv_render_text_run(struct sv_ctx *c, struct sv_mat mat,
                               s32 x16, s32 y16, s32 fs16, int bold,
                               int anchor, int vcenter, const struct sv_style *st,
                               const char *txt, int tlen)
{
    while (tlen > 0 && sv_ws((u8)*txt)) { txt++; tlen--; }
    while (tlen > 0 && sv_ws((u8)txt[tlen - 1])) tlen--;
    if (tlen <= 0 || !st->has_fill) return;
    s32 sx_sub16, sy_sub16;
    sv_map_pt(c, mat, x16, y16, &sx_sub16, &sy_sub16);
    int px = (sx_sub16 + 16) >> 5;
    int py = (sy_sub16 + 16) >> 5;
    if (fs16 <= 0) fs16 = 12 * 16;
    s32 den = c->scale_den > 0 ? c->scale_den : 16;
    s32 fnum = fs16, snum = c->scale_num;
    while (fnum > 4096 || snum > 16384) { fnum >>= 1; den >>= 1; if (den < 1) { den = 1; break; } }
    int fs_px = (int)((fnum * snum + (den << 4)) / (den << 5));
    if (fs_px < 8) fs_px = 8;
    if (fs_px > 48) fs_px = 48;
    int tw = font_measure_utf8(txt, tlen, fs_px, bold, 0);
    int lh = font_line_height(fs_px);
    int tx = (anchor == 1) ? (px - tw / 2) : ((anchor == 2) ? (px - tw) : px);
    int ty = vcenter ? (py - lh / 2) : (py - (lh * 3) / 4);
    struct render_surface surf;
    surf_init(&surf, c->dst, c->dst_w, c->dst_h);
    font_draw_utf8(&surf, tx, ty, txt, tlen, fs_px, bold, 0, 0, st->fill_col);
    c->shapes_drawn++;
}

static void sv_render_embed_image(struct sv_ctx *c, struct sv_mat mat,
                                  s32 x16, s32 y16, s32 w16, s32 h16,
                                  const char *href, int hlen)
{
    if (w16 <= 0 || h16 <= 0 || !href || hlen < 16) return;
    while (hlen > 0 && sv_ws((u8)*href)) { href++; hlen--; }
    if (!sv_starts_ci(href, hlen, "data:image/")) return;
    s32 sx0, sy0, sx1, sy1;
    sv_map_pt(c, mat, x16, y16, &sx0, &sy0);
    sv_map_pt(c, mat, x16 + w16, y16 + h16, &sx1, &sy1);
    int px0 = (sx0 + 16) >> 5, py0 = (sy0 + 16) >> 5;
    int px1 = (sx1 + 16) >> 5, py1 = (sy1 + 16) >> 5;
    if (px1 < px0) { int t = px0; px0 = px1; px1 = t; }
    if (py1 < py0) { int t = py0; py0 = py1; py1 = t; }
    int rw = px1 - px0, rh = py1 - py0;
    if (rw < 1) rw = 1;
    if (rh < 1) rh = 1;
    if (css_svg_draw_data_image(c->dst, c->dst_w, c->dst_h, px0, py0, rw, rh, href, hlen))
        c->shapes_drawn++;
}

static void sv_render_ellipse(struct sv_ctx *c, struct sv_mat mat,
                              s32 cx16, s32 cy16, s32 rx16, s32 ry16, const struct sv_style *st)
{
    if (rx16 <= 0 || ry16 <= 0 || (!st->has_fill && !st->has_stroke)) return;
    sv_reset_edges(c);
    struct sv_path_emit pe = {c, mat, st->stroke_col, st->stroke_px / 2, st->has_fill, st->has_stroke, 0, 0, 0, 0, 0};
    /* 4-quadrant kappa = 0.5522847 (~141/256) cubic Bezier circle/ellipse */
    s32 kx = (rx16 * 141) >> 8;
    s32 ky = (ry16 * 141) >> 8;
    sv_path_move(&pe, cx16 + rx16, cy16);
    sv_path_cubic(&pe, cx16 + rx16, cy16 + ky, cx16 + kx, cy16 + ry16, cx16, cy16 + ry16);
    sv_path_cubic(&pe, cx16 - kx, cy16 + ry16, cx16 - rx16, cy16 + ky, cx16 - rx16, cy16);
    sv_path_cubic(&pe, cx16 - rx16, cy16 - ky, cx16 - kx, cy16 - ry16, cx16, cy16 - ry16);
    sv_path_cubic(&pe, cx16 + kx, cy16 - ry16, cx16 + rx16, cy16 - ky, cx16 + rx16, cy16);
    sv_path_close(&pe);
    if (st->has_fill) sv_fill_edges(c, st->fill_col, 0);
    else if (st->has_stroke) c->shapes_drawn++;
}

static void sv_render_poly(struct sv_ctx *c, struct sv_mat mat,
                           const char *pts, int plen, int close_poly, const struct sv_style *st)
{
    if (!pts || plen <= 0 || (!st->has_fill && !st->has_stroke)) return;
    sv_reset_edges(c);
    struct sv_path_emit pe = {c, mat, st->stroke_col, st->stroke_px / 2, st->has_fill && close_poly, st->has_stroke, 0, 0, 0, 0, 0};
    int pos = 0, first = 1;
    while (pos < plen) {
        s32 x16, y16;
        if (!sv_parse_num16(pts, plen, &pos, &x16) || !sv_parse_num16(pts, plen, &pos, &y16))
            break;
        if (first) { sv_path_move(&pe, x16, y16); first = 0; }
        else sv_path_line(&pe, x16, y16);
    }
    if (close_poly) {
        sv_path_close(&pe);
        if (st->has_fill) sv_fill_edges(c, st->fill_col, st->even_odd);
        else if (st->has_stroke) c->shapes_drawn++;
    } else if (st->has_stroke) {
        c->shapes_drawn++;
    }
}

/* ---- Standalone XML SVG Parser & Probe ---- */

static int sv_find_svg_tag(const char *s, int len)
{
    int i = 0;
    if (len >= 3 && (u8)s[0] == 0xEF && (u8)s[1] == 0xBB && (u8)s[2] == 0xBF) i = 3;
    while (i + 4 <= len) {
        while (i < len && s[i] != '<') i++;
        if (i + 4 > len) break;
        if (s[i + 1] == '?' || s[i + 1] == '!') {
            if (i + 4 <= len && s[i + 1] == '!' && s[i + 2] == '-' && s[i + 3] == '-') {
                i += 4;
                while (i + 3 <= len && !(s[i] == '-' && s[i + 1] == '-' && s[i + 2] == '>')) i++;
                i += 3;
            } else {
                while (i < len && s[i] != '>') i++;
                i++;
            }
            continue;
        }
        if (sv_starts_ci(s + i, len - i, "<svg") &&
            (i + 4 == len || sv_ws((u8)s[i + 4]) || s[i + 4] == '>' || s[i + 4] == '/'))
            return i;
        /* Allow <svg> inside short wrapper or namespace */
        i++;
    }
    return -1;
}

/* Scan attributes inside `<tag ...>` (from `as` to `ae`), invoking lookup for a single attribute name */
static int sv_xml_attr(const char *s, int as, int ae, const char *want, const char **out_v, int *out_vl)
{
    int wl = sv_len(want);
    int i = as;
    while (i < ae) {
        while (i < ae && (sv_ws((u8)s[i]) || s[i] == '/')) i++;
        if (i >= ae) break;
        int ns = i;
        while (i < ae && !sv_ws((u8)s[i]) && s[i] != '=' && s[i] != '/') i++;
        int nl = i - ns;
        while (i < ae && sv_ws((u8)s[i])) i++;
        const char *vs = "";
        int vl = 0;
        if (i < ae && s[i] == '=') {
            i++;
            while (i < ae && sv_ws((u8)s[i])) i++;
            if (i < ae && (s[i] == '"' || s[i] == '\'')) {
                char q = s[i++];
                vs = s + i;
                while (i < ae && s[i] != q) i++;
                vl = (int)((s + i) - vs);
                if (i < ae && s[i] == q) i++;
            } else {
                vs = s + i;
                while (i < ae && !sv_ws((u8)s[i]) && s[i] != '/') i++;
                vl = (int)((s + i) - vs);
            }
        }
        if (nl == wl && sv_eq_ci_n(s + ns, want, wl)) {
            *out_v = vs;
            *out_vl = vl;
            return 1;
        }
    }
    return 0;
}

static void sv_parse_svg_style_css(struct sv_ctx *c, const char *css, int len)
{
    int i = 0;
    while (i < len) {
        while (i < len && sv_ws((u8)css[i])) i++;
        int ss = i;
        while (i < len && css[i] != '{') i++;
        if (i >= len) break;
        int se = i++;
        int ds = i;
        while (i < len && css[i] != '}') i++;
        int de = i;
        if (i < len) i++;

        struct sv_style st = {0, 0, 0, 0, 0, 1};
        sv_apply_inline_style(c, css + ds, de - ds, &st);
        if (!st.has_fill && st.fill_col == 0) {
            /* Check explicit fill:none */
            int has_none = 0;
            for (int k = ds; k + 4 <= de; k++)
                if (sv_eq_ci_n(css + k, "none", 4)) { has_none = 1; break; }
            if (!has_none) continue;
            int p = ss;
            while (p < se) {
                while (p < se && (sv_ws((u8)css[p]) || css[p] == ',')) p++;
                int ks = p;
                while (p < se && !sv_ws((u8)css[p]) && css[p] != ',') p++;
                if (p > ks && css[ks] == '.') sv_add_named(c, css + ks, p - ks, 0, 1);
            }
        } else if (st.has_fill) {
            int p = ss;
            while (p < se) {
                while (p < se && (sv_ws((u8)css[p]) || css[p] == ',')) p++;
                int ks = p;
                while (p < se && !sv_ws((u8)css[p]) && css[p] != ',') p++;
                if (p > ks && css[ks] == '.') sv_add_named(c, css + ks, p - ks, st.fill_col, 0);
            }
        }
    }
}

int svg_probe_xml(const u8 *data, u32 len, u32 *out_w, u32 *out_h)
{
    if (!data || len < 12) return 0;
    u32 scan = len > 4096 ? 4096 : len;
    const char *s = (const char *)data;
    int pos = sv_find_svg_tag(s, (int)scan);
    if (pos < 0) return 0;

    int ae = pos + 4;
    while (ae < (int)len && s[ae] != '>') ae++;
    const char *wv = 0, *hv = 0, *vbv = 0;
    int wl = 0, hl = 0, vbl = 0;
    sv_xml_attr(s, pos + 4, ae, "width", &wv, &wl);
    sv_xml_attr(s, pos + 4, ae, "height", &hv, &hl);
    sv_xml_attr(s, pos + 4, ae, "viewBox", &vbv, &vbl);

    s32 pw = sv_parse_dim_px(wv, wl);
    s32 ph = sv_parse_dim_px(hv, hl);
    s32 vbw16 = 0, vbh16 = 0;
    if (vbv && vbl > 0) {
        int vp = 0;
        s32 vx, vy;
        if (sv_parse_num16(vbv, vbl, &vp, &vx) && sv_parse_num16(vbv, vbl, &vp, &vy) &&
            sv_parse_num16(vbv, vbl, &vp, &vbw16) && sv_parse_num16(vbv, vbl, &vp, &vbh16)) {
            (void)vx; (void)vy;
        }
    }
    if (pw <= 0 && ph > 0 && vbw16 > 0 && vbh16 > 0) pw = (ph * vbw16 + (vbh16 >> 1)) / vbh16;
    if (ph <= 0 && pw > 0 && vbw16 > 0 && vbh16 > 0) ph = (pw * vbh16 + (vbw16 >> 1)) / vbw16;
    if (pw <= 0 && vbw16 > 0) pw = (vbw16 + 8) >> 4;
    if (ph <= 0 && vbh16 > 0) ph = (vbh16 + 8) >> 4;
    if (pw <= 0) pw = 128;
    if (ph <= 0) ph = 128;
    if (pw > 2048) pw = 2048;
    if (ph > 2048) ph = 2048;
    *out_w = (u32)pw;
    *out_h = (u32)ph;
    return 1;
}

static void sv_setup_viewport(struct sv_ctx *c, u16 *dst, int dst_w, int dst_h,
                              s32 vb_x16, s32 vb_y16, s32 vb_w16, s32 vb_h16,
                              u16 current_color, u16 bg_hint, void *scratch, u32 scratch_bytes)
{
    c->dst = dst;
    c->dst_w = dst_w;
    c->dst_h = dst_h;
    c->sub_w = dst_w * 2;
    c->sub_h = dst_h * 2;
    c->vb_x16 = vb_x16;
    c->vb_y16 = vb_y16;
    c->vb_w16 = vb_w16 > 0 ? vb_w16 : (dst_w * 16);
    c->vb_h16 = vb_h16 > 0 ? vb_h16 : (dst_h * 16);
    c->current_color = (current_color & 0x8000u) ? current_color : CSS_RGB(17, 24, 39);
    c->bg_hint = bg_hint;
    c->shapes_drawn = 0;
    c->named_cnt = 0;

    /* Preserve aspect ratio (meet) in 2x supersampled x16 coordinates */
    s32 target_w_sub16 = c->sub_w * 16;
    s32 target_h_sub16 = c->sub_h * 16;
    s32 vw = c->vb_w16, vh = c->vb_h16;
    while (vw > 32767 || vh > 32767) { vw >>= 2; vh >>= 2; }
    if (vw < 1) vw = 1;
    if (vh < 1) vh = 1;
    /* Compare target_w / vw vs target_h / vh */
    if (target_w_sub16 * vh <= target_h_sub16 * vw) {
        c->scale_num = target_w_sub16;
        c->scale_den = c->vb_w16;
        s32 used_h = (vh * target_w_sub16) / vw;
        c->off_x_sub16 = 0;
        c->off_y_sub16 = (target_h_sub16 - used_h) >> 1;
    } else {
        c->scale_num = target_h_sub16;
        c->scale_den = c->vb_h16;
        s32 used_w = (vw * target_h_sub16) / vh;
        c->off_x_sub16 = (target_w_sub16 - used_w) >> 1;
        c->off_y_sub16 = 0;
    }

    u8 *sp = (u8 *)scratch;
    c->cov_row = sp;
    u32 cov_bytes = ((u32)dst_w + 7u) & ~7u;
    c->edges = (struct sv_edge *)(sp + cov_bytes);
    c->edge_cap = (scratch_bytes > cov_bytes) ? (int)((scratch_bytes - cov_bytes) / sizeof(struct sv_edge)) : 0;
    c->edge_cnt = 0;

    for (int i = 0; i < dst_w * dst_h; i++) dst[i] = 0x0000u;
}

int svg_rasterize_xml(const u8 *data, u32 len, u16 *dst, int dst_w, int dst_h,
                      u16 current_color, u16 bg_hint, void *scratch, u32 scratch_bytes)
{
    if (!data || len < 12 || !dst || dst_w <= 0 || dst_h <= 0 || !scratch || scratch_bytes < 4096)
        return 0;
    const char *s = (const char *)data;
    int svg_pos = sv_find_svg_tag(s, (int)(len > 8192 ? 8192 : len));
    if (svg_pos < 0) return 0;

    int ae = svg_pos + 4;
    while (ae < (int)len && s[ae] != '>') ae++;
    const char *wv = 0, *hv = 0, *vbv = 0;
    int wl = 0, hl = 0, vbl = 0;
    sv_xml_attr(s, svg_pos + 4, ae, "width", &wv, &wl);
    sv_xml_attr(s, svg_pos + 4, ae, "height", &hv, &hl);
    sv_xml_attr(s, svg_pos + 4, ae, "viewBox", &vbv, &vbl);

    s32 vbx = 0, vby = 0, vbw = 0, vbh = 0;
    if (vbv && vbl > 0) {
        int vp = 0;
        sv_parse_num16(vbv, vbl, &vp, &vbx);
        sv_parse_num16(vbv, vbl, &vp, &vby);
        sv_parse_num16(vbv, vbl, &vp, &vbw);
        sv_parse_num16(vbv, vbl, &vp, &vbh);
    }
    if (vbw <= 0 || vbh <= 0) {
        s32 pw = sv_parse_dim_px(wv, wl);
        s32 ph = sv_parse_dim_px(hv, hl);
        vbw = (pw > 0 ? pw : dst_w) * 16;
        vbh = (ph > 0 ? ph : dst_h) * 16;
    }

    struct sv_ctx ctx;
    sv_setup_viewport(&ctx, dst, dst_w, dst_h, vbx, vby, vbw, vbh, current_color, bg_hint, scratch, scratch_bytes);
    if (ctx.edge_cap < 16) return 0;

    /* Stack of inherited group styles & transforms */
    struct sv_mat   m_stk[16];
    struct sv_style s_stk[16];
    int sp = 0;
    m_stk[0] = sv_mat_ident();
    s_stk[0].fill_col = ctx.current_color;
    s_stk[0].stroke_col = CSS_COLOR_NONE;
    s_stk[0].has_fill = 1;
    s_stk[0].has_stroke = 0;
    s_stk[0].even_odd = 0;
    s_stk[0].stroke_px = 1;

    int skip_depth = 0; /* >0 inside <defs>, <mask>, <clipPath>, <symbol> (still scan gradients!) */
    char cur_grad_id[48];
    int cur_grad_len = 0;

    int i = svg_pos;
    int slen = (int)(len > 524288 ? 524288 : len);
    while (i < slen) {
        while (i < slen && s[i] != '<') i++;
        if (i + 2 >= slen) break;
        if (s[i + 1] == '!' || s[i + 1] == '?') {
            if (i + 4 <= slen && s[i + 1] == '!' && s[i + 2] == '-' && s[i + 3] == '-') {
                i += 4;
                while (i + 3 <= slen && !(s[i] == '-' && s[i + 1] == '-' && s[i + 2] == '>')) i++;
                i += 3;
            } else {
                while (i < slen && s[i] != '>') i++;
                i++;
            }
            continue;
        }
        if (s[i + 1] == '/') {
            int ts = i + 2;
            while (i < slen && s[i] != '>') i++;
            int te = i;
            if (i < slen) i++;
            while (te > ts && sv_ws((u8)s[te - 1])) te--;
            int tl = te - ts;
            if ((tl == 4 && sv_eq_ci_n(s + ts, "defs", 4)) ||
                (tl == 4 && sv_eq_ci_n(s + ts, "mask", 4)) ||
                (tl == 6 && sv_eq_ci_n(s + ts, "symbol", 6)) ||
                (tl == 8 && sv_eq_ci_n(s + ts, "clipPath", 8))) {
                if (skip_depth > 0) skip_depth--;
            } else if ((tl == 14 && sv_eq_ci_n(s + ts, "linearGradient", 14)) ||
                       (tl == 14 && sv_eq_ci_n(s + ts, "radialGradient", 14))) {
                cur_grad_len = 0;
            } else if ((tl == 1 && sv_eq_ci_n(s + ts, "g", 1)) ||
                       (tl == 3 && sv_eq_ci_n(s + ts, "svg", 3))) {
                if (tl == 3 && sp == 0) break;
                if (sp > 0) sp--;
            }
            continue;
        }

        int ts = i + 1;
        int p = ts;
        while (p < slen && !sv_ws((u8)s[p]) && s[p] != '>' && s[p] != '/') p++;
        int tl = p - ts;
        /* Strip XML namespace prefix like `svg:path` */
        for (int k = 0; k < tl; k++) {
            if (s[ts + k] == ':') { ts += k + 1; tl -= k + 1; break; }
        }
        int te = p;
        int q = 0;
        while (te < slen) {
            if (q) { if (s[te] == q) q = 0; }
            else if (s[te] == '"' || s[te] == '\'') q = s[te];
            else if (s[te] == '>') break;
            te++;
        }
        int self_close = (te > ts && s[te - 1] == '/');
        i = (te < slen) ? te + 1 : slen;

        /* Embedded <style> sheet */
        if (tl == 5 && sv_eq_ci_n(s + ts, "style", 5) && !self_close) {
            int cs_s = i;
            while (i + 7 <= slen && !sv_starts_ci(s + i, slen - i, "</style")) i++;
            sv_parse_svg_style_css(&ctx, s + cs_s, i - cs_s);
            continue;
        }

        /* Record <linearGradient id="..."> / <radialGradient id="..."> stop colors */
        if ((tl == 14 && sv_eq_ci_n(s + ts, "linearGradient", 14)) ||
            (tl == 14 && sv_eq_ci_n(s + ts, "radialGradient", 14))) {
            const char *idv = 0; int idl = 0;
            if (sv_xml_attr(s, p, te, "id", &idv, &idl) && idl > 0 && idl < 46) {
                for (int k = 0; k < idl; k++) cur_grad_id[k] = idv[k];
                cur_grad_len = idl;
            }
            continue;
        }
        if (tl == 4 && sv_eq_ci_n(s + ts, "stop", 4) && cur_grad_len > 0) {
            const char *scv = 0; int scl = 0;
            u16 scol = CSS_COLOR_NONE;
            if (sv_xml_attr(s, p, te, "stop-color", &scv, &scl))
                scol = css_parse_color(scv, scl, ctx.current_color);
            if (scol == CSS_COLOR_NONE && sv_xml_attr(s, p, te, "style", &scv, &scl)) {
                /* Extract stop-color:#... from style */
                for (int k = 0; k + 11 <= scl; k++) {
                    if (sv_eq_ci_n(scv + k, "stop-color:", 11)) {
                        int vs = k + 11, ve = vs;
                        while (ve < scl && scv[ve] != ';') ve++;
                        scol = css_parse_color(scv + vs, ve - vs, ctx.current_color);
                        break;
                    }
                }
            }
            if (scol != CSS_COLOR_NONE) {
                sv_add_named(&ctx, cur_grad_id, cur_grad_len, scol, 0);
                cur_grad_len = 0; /* keep first valid stop color */
            }
            continue;
        }

        if ((tl == 4 && sv_eq_ci_n(s + ts, "defs", 4)) ||
            (tl == 4 && sv_eq_ci_n(s + ts, "mask", 4)) ||
            (tl == 6 && sv_eq_ci_n(s + ts, "symbol", 6)) ||
            (tl == 8 && sv_eq_ci_n(s + ts, "clipPath", 8))) {
            if (!self_close) skip_depth++;
            continue;
        }
        if (skip_depth > 0) continue;

        /* Compute element style & transform */
        struct sv_style st = s_stk[sp];
        struct sv_mat   mt = m_stk[sp];
        const char *av = 0; int al = 0;
        if (sv_xml_attr(s, p, te, "class", &av, &al))
            sv_apply_class_list(&ctx, av, al, &st);
        if (sv_xml_attr(s, p, te, "fill", &av, &al))
            sv_apply_paint_val(&ctx, av, al, ctx.current_color, &st.fill_col, &st.has_fill);
        if (sv_xml_attr(s, p, te, "stroke", &av, &al))
            sv_apply_paint_val(&ctx, av, al, ctx.current_color, &st.stroke_col, &st.has_stroke);
        if (sv_xml_attr(s, p, te, "fill-rule", &av, &al)) {
            if (al >= 7 && sv_starts_ci(av, al, "evenodd")) st.even_odd = 1;
            else if (al >= 7 && sv_starts_ci(av, al, "nonzero")) st.even_odd = 0;
        }
        if (sv_xml_attr(s, p, te, "stroke-width", &av, &al)) {
            s32 sw = sv_parse_dim_px(av, al);
            if (sw > 0) st.stroke_px = (u8)(sw > 12 ? 12 : sw);
        }
        if (sv_xml_attr(s, p, te, "style", &av, &al))
            sv_apply_inline_style(&ctx, av, al, &st);
        if (sv_xml_attr(s, p, te, "transform", &av, &al))
            mt = sv_mat_mul(mt, sv_parse_transform(av, al));

        if ((tl == 1 && sv_eq_ci_n(s + ts, "g", 1)) ||
            (tl == 3 && sv_eq_ci_n(s + ts, "svg", 3))) {
            if (tl == 3 && ts == svg_pos + 1) {
                s_stk[0] = st;
                m_stk[0] = mt;
            } else if (!self_close && sp + 1 < 16) {
                sp++;
                s_stk[sp] = st;
                m_stk[sp] = mt;
            }
            continue;
        }

        if (tl == 4 && sv_eq_ci_n(s + ts, "path", 4)) {
            if (sv_xml_attr(s, p, te, "d", &av, &al))
                sv_render_path_d(&ctx, mt, av, al, st.fill_col, st.has_fill, st.even_odd,
                                 st.stroke_col, st.has_stroke, st.stroke_px);
        } else if (tl == 4 && sv_eq_ci_n(s + ts, "rect", 4)) {
            s32 rx = 0, ry = 0, rw = 0, rh = 0, crx = 0, cry = 0;
            int zp;
            if (sv_xml_attr(s, p, te, "x", &av, &al)) { zp = 0; sv_parse_num16(av, al, &zp, &rx); }
            if (sv_xml_attr(s, p, te, "y", &av, &al)) { zp = 0; sv_parse_num16(av, al, &zp, &ry); }
            if (sv_xml_attr(s, p, te, "width", &av, &al)) {
                if (al >= 3 && sv_starts_ci(av, al, "100")) rw = ctx.vb_w16;
                else { zp = 0; sv_parse_num16(av, al, &zp, &rw); }
            } else {
                rw = ctx.vb_w16;
            }
            if (sv_xml_attr(s, p, te, "height", &av, &al)) {
                if (al >= 3 && sv_starts_ci(av, al, "100")) rh = ctx.vb_h16;
                else { zp = 0; sv_parse_num16(av, al, &zp, &rh); }
            } else {
                rh = ctx.vb_h16;
            }
            if (sv_xml_attr(s, p, te, "rx", &av, &al)) { zp = 0; sv_parse_num16(av, al, &zp, &crx); }
            if (sv_xml_attr(s, p, te, "ry", &av, &al)) { zp = 0; sv_parse_num16(av, al, &zp, &cry); }
            sv_render_rect(&ctx, mt, rx, ry, rw, rh, crx, cry, &st);
        } else if (tl == 4 && sv_eq_ci_n(s + ts, "text", 4) && !self_close) {
            s32 tx16 = 0, ty16 = 0, fs16 = 12 * 16; int zp;
            int bold = 0, anchor = 0, vcenter = 0;
            if (sv_xml_attr(s, p, te, "x", &av, &al)) { zp = 0; sv_parse_num16(av, al, &zp, &tx16); }
            if (sv_xml_attr(s, p, te, "y", &av, &al)) { zp = 0; sv_parse_num16(av, al, &zp, &ty16); }
            if (sv_xml_attr(s, p, te, "font-size", &av, &al)) { zp = 0; sv_parse_num16(av, al, &zp, &fs16); }
            if (sv_xml_attr(s, p, te, "font-weight", &av, &al)) {
                if (sv_starts_ci(av, al, "bold") || (al >= 3 && av[0] >= '6' && av[0] <= '9')) bold = 1;
            }
            if (sv_xml_attr(s, p, te, "text-anchor", &av, &al)) {
                if (sv_starts_ci(av, al, "middle")) anchor = 1;
                else if (sv_starts_ci(av, al, "end")) anchor = 2;
            }
            if (sv_xml_attr(s, p, te, "dominant-baseline", &av, &al) ||
                sv_xml_attr(s, p, te, "alignment-baseline", &av, &al)) {
                if (sv_starts_ci(av, al, "central") || sv_starts_ci(av, al, "middle")) vcenter = 1;
            }
            int txt_s = i;
            char tbuf[128]; int tlen = 0;
            while (i + 6 <= slen && !sv_starts_ci(s + i, slen - i, "</text")) {
                if (s[i] == '<') {
                    while (i < slen && s[i] != '>') i++;
                    if (i < slen) i++;
                    continue;
                }
                if (tlen < (int)sizeof(tbuf) - 1) tbuf[tlen++] = s[i];
                i++;
            }
            (void)txt_s;
            while (i < slen && s[i] != '>') i++;
            if (i < slen) i++;
            sv_render_text_run(&ctx, mt, tx16, ty16, fs16, bold, anchor, vcenter, &st, tbuf, tlen);
        } else if (tl == 5 && sv_eq_ci_n(s + ts, "image", 5)) {
            s32 ix = 0, iy = 0, iw = ctx.vb_w16, ih = ctx.vb_h16; int zp;
            if (sv_xml_attr(s, p, te, "x", &av, &al)) { zp = 0; sv_parse_num16(av, al, &zp, &ix); }
            if (sv_xml_attr(s, p, te, "y", &av, &al)) { zp = 0; sv_parse_num16(av, al, &zp, &iy); }
            if (sv_xml_attr(s, p, te, "width", &av, &al))  { zp = 0; sv_parse_num16(av, al, &zp, &iw); }
            if (sv_xml_attr(s, p, te, "height", &av, &al)) { zp = 0; sv_parse_num16(av, al, &zp, &ih); }
            if (sv_xml_attr(s, p, te, "href", &av, &al) || sv_xml_attr(s, p, te, "xlink:href", &av, &al))
                sv_render_embed_image(&ctx, mt, ix, iy, iw, ih, av, al);
        } else if (tl == 6 && sv_eq_ci_n(s + ts, "circle", 6)) {
            s32 cx = 0, cy = 0, cr = 0; int zp;
            if (sv_xml_attr(s, p, te, "cx", &av, &al)) { zp = 0; sv_parse_num16(av, al, &zp, &cx); }
            if (sv_xml_attr(s, p, te, "cy", &av, &al)) { zp = 0; sv_parse_num16(av, al, &zp, &cy); }
            if (sv_xml_attr(s, p, te, "r", &av, &al))  { zp = 0; sv_parse_num16(av, al, &zp, &cr); }
            sv_render_ellipse(&ctx, mt, cx, cy, cr, cr, &st);
        } else if (tl == 7 && sv_eq_ci_n(s + ts, "ellipse", 7)) {
            s32 cx = 0, cy = 0, rx = 0, ry = 0; int zp;
            if (sv_xml_attr(s, p, te, "cx", &av, &al)) { zp = 0; sv_parse_num16(av, al, &zp, &cx); }
            if (sv_xml_attr(s, p, te, "cy", &av, &al)) { zp = 0; sv_parse_num16(av, al, &zp, &cy); }
            if (sv_xml_attr(s, p, te, "rx", &av, &al)) { zp = 0; sv_parse_num16(av, al, &zp, &rx); }
            if (sv_xml_attr(s, p, te, "ry", &av, &al)) { zp = 0; sv_parse_num16(av, al, &zp, &ry); }
            sv_render_ellipse(&ctx, mt, cx, cy, rx, ry, &st);
        } else if (tl == 7 && sv_eq_ci_n(s + ts, "polygon", 7)) {
            if (sv_xml_attr(s, p, te, "points", &av, &al))
                sv_render_poly(&ctx, mt, av, al, 1, &st);
        } else if (tl == 8 && sv_eq_ci_n(s + ts, "polyline", 8)) {
            if (sv_xml_attr(s, p, te, "points", &av, &al))
                sv_render_poly(&ctx, mt, av, al, 0, &st);
        } else if (tl == 4 && sv_eq_ci_n(s + ts, "line", 4)) {
            s32 x1 = 0, y1 = 0, x2 = 0, y2 = 0; int zp;
            if (sv_xml_attr(s, p, te, "x1", &av, &al)) { zp = 0; sv_parse_num16(av, al, &zp, &x1); }
            if (sv_xml_attr(s, p, te, "y1", &av, &al)) { zp = 0; sv_parse_num16(av, al, &zp, &y1); }
            if (sv_xml_attr(s, p, te, "x2", &av, &al)) { zp = 0; sv_parse_num16(av, al, &zp, &x2); }
            if (sv_xml_attr(s, p, te, "y2", &av, &al)) { zp = 0; sv_parse_num16(av, al, &zp, &y2); }
            if (st.has_stroke || st.has_fill) {
                s32 sx0, sy0, sx1, sy1;
                sv_map_pt(&ctx, mt, x1, y1, &sx0, &sy0);
                sv_map_pt(&ctx, mt, x2, y2, &sx1, &sy1);
                sv_stroke_seg_sub16(&ctx, sx0, sy0, sx1, sy1, st.stroke_px / 2,
                                    st.has_stroke ? st.stroke_col : st.fill_col);
                ctx.shapes_drawn++;
            }
        }
    }
    return ctx.shapes_drawn;
}

/* ---- Inline DOM <svg> Subtree Walker ---- */

static int sv_dom_has_rec(const struct dom_doc *doc, int node, int depth)
{
    if (depth > 8 || node <= 0) return 0;
    for (int ch = doc->nodes[node].first_child; ch >= 0; ch = doc->nodes[ch].next_sib) {
        const struct dom_node *n = &doc->nodes[ch];
        if (n->type != DOM_ELEMENT) continue;
        if (n->tag == TAG_DEFS || n->tag == TAG_SYMBOL || n->tag == TAG_MASK) continue;
        if (n->tag == TAG_PATH || n->tag == TAG_RECT || n->tag == TAG_CIRCLE ||
            n->tag == TAG_ELLIPSE || n->tag == TAG_LINE || n->tag == TAG_POLYGON ||
            n->tag == TAG_POLYLINE)
            return 1;
        const char *tn = dom_tag_name(doc, ch);
        if ((n->tag_name_len == 4 && sv_eq_ci_n(tn, "text", 4)) ||
            (n->tag_name_len == 5 && sv_eq_ci_n(tn, "image", 5)))
            return 1;
        if (n->tag == TAG_G && sv_dom_has_rec(doc, ch, depth + 1))
            return 1;
    }
    return 0;
}

int svg_dom_has_drawable(const struct dom_doc *doc, int svg_node)
{
    return sv_dom_has_rec(doc, svg_node, 0);
}

static void sv_dom_collect_defs(struct sv_ctx *c, const struct dom_doc *doc, int node, int depth)
{
    if (depth > 8 || node <= 0) return;
    for (int ch = doc->nodes[node].first_child; ch >= 0; ch = doc->nodes[ch].next_sib) {
        const struct dom_node *n = &doc->nodes[ch];
        if (n->type != DOM_ELEMENT) continue;
        if (n->tag == TAG_STYLE) {
            for (int tc = n->first_child; tc >= 0; tc = doc->nodes[tc].next_sib) {
                if (doc->nodes[tc].type == DOM_TEXT) {
                    const char *t = dom_str(doc, doc->nodes[tc].name_or_text);
                    sv_parse_svg_style_css(c, t, sv_len(t));
                }
            }
            continue;
        }
        const char *tname = dom_tag_name(doc, ch);
        if (n->id_off && (sv_eq_ci_n(tname, "lineargradient", 14) || sv_eq_ci_n(tname, "radialgradient", 14))) {
            const char *gid = dom_str(doc, n->id_off);
            for (int sc = n->first_child; sc >= 0; sc = doc->nodes[sc].next_sib) {
                if (doc->nodes[sc].type != DOM_ELEMENT) continue;
                const char *scol_s = dom_attr_get(doc, sc, "stop-color");
                u16 scol = scol_s ? css_parse_color(scol_s, sv_len(scol_s), c->current_color) : CSS_COLOR_NONE;
                if (scol != CSS_COLOR_NONE) {
                    sv_add_named(c, gid, sv_len(gid), scol, 0);
                    break;
                }
            }
        }
        sv_dom_collect_defs(c, doc, ch, depth + 1);
    }
}

static void sv_dom_walk(struct sv_ctx *c, const struct dom_doc *doc, int node,
                        struct sv_mat parent_mat, struct sv_style parent_st, int depth)
{
    if (depth > 10 || node <= 0) return;
    const struct dom_node *n = &doc->nodes[node];
    if (n->type != DOM_ELEMENT) return;
    if (n->tag == TAG_DEFS || n->tag == TAG_SYMBOL || n->tag == TAG_MASK) return;

    struct sv_style st = parent_st;
    struct sv_mat   mt = parent_mat;

    if (n->class_off) {
        const char *cls = dom_str(doc, n->class_off);
        sv_apply_class_list(c, cls, sv_len(cls), &st);
    }
    const char *fa = dom_attr_get(doc, node, "fill");
    if (fa) sv_apply_paint_val(c, fa, sv_len(fa), c->current_color, &st.fill_col, &st.has_fill);
    const char *sa = dom_attr_get(doc, node, "stroke");
    if (sa) sv_apply_paint_val(c, sa, sv_len(sa), c->current_color, &st.stroke_col, &st.has_stroke);
    const char *fra = dom_attr_get(doc, node, "fill-rule");
    if (fra) {
        if (sv_starts_ci(fra, sv_len(fra), "evenodd")) st.even_odd = 1;
        else if (sv_starts_ci(fra, sv_len(fra), "nonzero")) st.even_odd = 0;
    }
    const char *swa = dom_attr_get(doc, node, "stroke-width");
    if (swa) {
        s32 sw = sv_parse_dim_px(swa, sv_len(swa));
        if (sw > 0) st.stroke_px = (u8)(sw > 12 ? 12 : sw);
    }
    if (n->style_off) {
        const char *ist = dom_str(doc, n->style_off);
        sv_apply_inline_style(c, ist, sv_len(ist), &st);
    }
    const char *tra = dom_attr_get(doc, node, "transform");
    if (tra) mt = sv_mat_mul(mt, sv_parse_transform(tra, sv_len(tra)));

    if (n->tag == TAG_SVG || n->tag == TAG_G) {
        for (int ch = n->first_child; ch >= 0; ch = doc->nodes[ch].next_sib)
            sv_dom_walk(c, doc, ch, mt, st, depth + 1);
        return;
    }

    if (n->tag == TAG_PATH) {
        const char *d = dom_attr_get(doc, node, "d");
        if (d) sv_render_path_d(c, mt, d, sv_len(d), st.fill_col, st.has_fill, st.even_odd,
                                st.stroke_col, st.has_stroke, st.stroke_px);
    } else if (n->tag == TAG_RECT) {
        s32 rx = 0, ry = 0, rw = c->vb_w16, rh = c->vb_h16, crx = 0, cry = 0; int zp;
        const char *v;
        if ((v = dom_attr_get(doc, node, "x")) != 0) { zp = 0; sv_parse_num16(v, sv_len(v), &zp, &rx); }
        if ((v = dom_attr_get(doc, node, "y")) != 0) { zp = 0; sv_parse_num16(v, sv_len(v), &zp, &ry); }
        if ((v = dom_attr_get(doc, node, "width")) != 0 && !sv_starts_ci(v, sv_len(v), "100%")) {
            zp = 0; sv_parse_num16(v, sv_len(v), &zp, &rw);
        }
        if ((v = dom_attr_get(doc, node, "height")) != 0 && !sv_starts_ci(v, sv_len(v), "100%")) {
            zp = 0; sv_parse_num16(v, sv_len(v), &zp, &rh);
        }
        if ((v = dom_attr_get(doc, node, "rx")) != 0) { zp = 0; sv_parse_num16(v, sv_len(v), &zp, &crx); }
        if ((v = dom_attr_get(doc, node, "ry")) != 0) { zp = 0; sv_parse_num16(v, sv_len(v), &zp, &cry); }
        sv_render_rect(c, mt, rx, ry, rw, rh, crx, cry, &st);
    } else if (n->tag_name_len == 4 && sv_eq_ci_n(dom_tag_name(doc, node), "text", 4)) {
        s32 tx16 = 0, ty16 = 0, fs16 = 12 * 16; int zp;
        int bold = 0, anchor = 0, vcenter = 0;
        const char *v;
        if ((v = dom_attr_get(doc, node, "x")) != 0) { zp = 0; sv_parse_num16(v, sv_len(v), &zp, &tx16); }
        if ((v = dom_attr_get(doc, node, "y")) != 0) { zp = 0; sv_parse_num16(v, sv_len(v), &zp, &ty16); }
        if ((v = dom_attr_get(doc, node, "font-size")) != 0) { zp = 0; sv_parse_num16(v, sv_len(v), &zp, &fs16); }
        if ((v = dom_attr_get(doc, node, "font-weight")) != 0) {
            if (sv_starts_ci(v, sv_len(v), "bold") || (v[0] >= '6' && v[0] <= '9')) bold = 1;
        }
        if ((v = dom_attr_get(doc, node, "text-anchor")) != 0) {
            if (sv_starts_ci(v, sv_len(v), "middle")) anchor = 1;
            else if (sv_starts_ci(v, sv_len(v), "end")) anchor = 2;
        }
        if ((v = dom_attr_get(doc, node, "dominant-baseline")) != 0 ||
            (v = dom_attr_get(doc, node, "alignment-baseline")) != 0) {
            if (sv_starts_ci(v, sv_len(v), "central") || sv_starts_ci(v, sv_len(v), "middle")) vcenter = 1;
        }
        char tbuf[128];
        dom_get_text_content(doc, node, tbuf, sizeof(tbuf));
        sv_render_text_run(c, mt, tx16, ty16, fs16, bold, anchor, vcenter, &st, tbuf, sv_len(tbuf));
    } else if (n->tag_name_len == 5 && sv_eq_ci_n(dom_tag_name(doc, node), "image", 5)) {
        s32 ix = 0, iy = 0, iw = c->vb_w16, ih = c->vb_h16; int zp;
        const char *v;
        if ((v = dom_attr_get(doc, node, "x")) != 0) { zp = 0; sv_parse_num16(v, sv_len(v), &zp, &ix); }
        if ((v = dom_attr_get(doc, node, "y")) != 0) { zp = 0; sv_parse_num16(v, sv_len(v), &zp, &iy); }
        if ((v = dom_attr_get(doc, node, "width")) != 0)  { zp = 0; sv_parse_num16(v, sv_len(v), &zp, &iw); }
        if ((v = dom_attr_get(doc, node, "height")) != 0) { zp = 0; sv_parse_num16(v, sv_len(v), &zp, &ih); }
        v = dom_attr_get(doc, node, "href");
        if (!v) v = dom_attr_get(doc, node, "xlink:href");
        if (v) sv_render_embed_image(c, mt, ix, iy, iw, ih, v, sv_len(v));
    } else if (n->tag == TAG_CIRCLE) {
        s32 cx = 0, cy = 0, cr = 0; int zp; const char *v;
        if ((v = dom_attr_get(doc, node, "cx")) != 0) { zp = 0; sv_parse_num16(v, sv_len(v), &zp, &cx); }
        if ((v = dom_attr_get(doc, node, "cy")) != 0) { zp = 0; sv_parse_num16(v, sv_len(v), &zp, &cy); }
        if ((v = dom_attr_get(doc, node, "r")) != 0)  { zp = 0; sv_parse_num16(v, sv_len(v), &zp, &cr); }
        sv_render_ellipse(c, mt, cx, cy, cr, cr, &st);
    } else if (n->tag == TAG_ELLIPSE) {
        s32 cx = 0, cy = 0, rx = 0, ry = 0; int zp; const char *v;
        if ((v = dom_attr_get(doc, node, "cx")) != 0) { zp = 0; sv_parse_num16(v, sv_len(v), &zp, &cx); }
        if ((v = dom_attr_get(doc, node, "cy")) != 0) { zp = 0; sv_parse_num16(v, sv_len(v), &zp, &cy); }
        if ((v = dom_attr_get(doc, node, "rx")) != 0) { zp = 0; sv_parse_num16(v, sv_len(v), &zp, &rx); }
        if ((v = dom_attr_get(doc, node, "ry")) != 0) { zp = 0; sv_parse_num16(v, sv_len(v), &zp, &ry); }
        sv_render_ellipse(c, mt, cx, cy, rx, ry, &st);
    } else if (n->tag == TAG_POLYGON) {
        const char *pts = dom_attr_get(doc, node, "points");
        if (pts) sv_render_poly(c, mt, pts, sv_len(pts), 1, &st);
    } else if (n->tag == TAG_POLYLINE) {
        const char *pts = dom_attr_get(doc, node, "points");
        if (pts) sv_render_poly(c, mt, pts, sv_len(pts), 0, &st);
    } else if (n->tag == TAG_LINE) {
        s32 x1 = 0, y1 = 0, x2 = 0, y2 = 0; int zp; const char *v;
        if ((v = dom_attr_get(doc, node, "x1")) != 0) { zp = 0; sv_parse_num16(v, sv_len(v), &zp, &x1); }
        if ((v = dom_attr_get(doc, node, "y1")) != 0) { zp = 0; sv_parse_num16(v, sv_len(v), &zp, &y1); }
        if ((v = dom_attr_get(doc, node, "x2")) != 0) { zp = 0; sv_parse_num16(v, sv_len(v), &zp, &x2); }
        if ((v = dom_attr_get(doc, node, "y2")) != 0) { zp = 0; sv_parse_num16(v, sv_len(v), &zp, &y2); }
        if (st.has_stroke || st.has_fill) {
            s32 sx0, sy0, sx1, sy1;
            sv_map_pt(c, mt, x1, y1, &sx0, &sy0);
            sv_map_pt(c, mt, x2, y2, &sx1, &sy1);
            sv_stroke_seg_sub16(c, sx0, sy0, sx1, sy1, st.stroke_px / 2,
                                st.has_stroke ? st.stroke_col : st.fill_col);
            c->shapes_drawn++;
        }
    }
}

int svg_rasterize_dom(const struct dom_doc *doc, int svg_node,
                      u16 *dst, int dst_w, int dst_h,
                      u16 current_color, u16 bg_hint, void *scratch, u32 scratch_bytes)
{
    if (!doc || svg_node <= 0 || !dst || dst_w <= 0 || dst_h <= 0 || !scratch || scratch_bytes < 4096)
        return 0;
    s32 vbx = 0, vby = 0, vbw = 0, vbh = 0;
    const char *vb = dom_attr_get(doc, svg_node, "viewbox");
    if (vb && vb[0]) {
        int vp = 0, vl = sv_len(vb);
        sv_parse_num16(vb, vl, &vp, &vbx);
        sv_parse_num16(vb, vl, &vp, &vby);
        sv_parse_num16(vb, vl, &vp, &vbw);
        sv_parse_num16(vb, vl, &vp, &vbh);
    }
    if (vbw <= 0 || vbh <= 0) {
        const char *wa = dom_attr_get(doc, svg_node, "width");
        const char *ha = dom_attr_get(doc, svg_node, "height");
        s32 pw = wa ? sv_parse_dim_px(wa, sv_len(wa)) : 0;
        s32 ph = ha ? sv_parse_dim_px(ha, sv_len(ha)) : 0;
        vbw = (pw > 0 ? pw : 24) * 16;
        vbh = (ph > 0 ? ph : 24) * 16;
    }

    struct sv_ctx ctx;
    sv_setup_viewport(&ctx, dst, dst_w, dst_h, vbx, vby, vbw, vbh, current_color, bg_hint, scratch, scratch_bytes);
    if (ctx.edge_cap < 16) return 0;

    sv_dom_collect_defs(&ctx, doc, svg_node, 0);

    struct sv_style st;
    st.fill_col = ctx.current_color;
    st.stroke_col = CSS_COLOR_NONE;
    st.has_fill = 1;
    st.has_stroke = 0;
    st.even_odd = 0;
    st.stroke_px = 1;
    sv_dom_walk(&ctx, doc, svg_node, sv_mat_ident(), st, 0);
    return ctx.shapes_drawn;
}
