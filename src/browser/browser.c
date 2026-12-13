/* browser.c: Interactive 1280x720 Web Browser for ALi S3811 / M3801.
   Integrates web_fetch (HTTP/1.1 + BearSSL TLS 1.2 + gateway fallback),
   html_dom (HTML5 parser + live DOM), css_layout (CSS3 subset + flexbox +
   tables + Polish/Latin typography + image/canvas cache), and js_engine
   (ES6 subset + DOM events + timers + fetch + 2D canvas). */

#include "hw.h"
#include "image.h"
#include "web_fetch.h"
#include "html_dom.h"
#include "css_layout.h"
#include "js_engine.h"
#include "browser.h"
#include "av.h"

/* "ALBR", and the state's size: a build whose browser_state is laid out otherwise starts it afresh instead of
   reading the last build's (netload keeps RAM, a restart too) */
#define BR_MAGIC        (0x414C4252u ^ (u32)sizeof(struct browser_state))
#define TOP_BAR_H       46
#define STATUS_BAR_H    24
#define SCROLLBAR_W     12
#define CONSOLE_DRAWER_H 190

#define MAX_HISTORY     32
#define MAX_BOOKMARKS   24
#define MAX_EXT_CSS     24
#define MAX_EXT_JS      8
#define MAX_PAGE_IMGS   48

enum {
    EDIT_NONE = 0,
    EDIT_URL,
    EDIT_DOM_INPUT,
    EDIT_FIND,
    EDIT_JS_REPL
};

enum {
    SEC_LOCAL = 0,
    SEC_HTTP  = 1,
    SEC_PROXY_OR_UNVERIFIED = 2,
    SEC_HTTPS_VERIFIED = 3
};

struct hist_entry {
    char url[WEB_URL_MAX];
    char title[96];
    int  scroll_y;
};

struct bookmark_entry {
    u8   used;
    char title[64];
    char url[256];
};

struct browser_state {
    u32  magic;
    int  initialized;
    int  shown;

    /* Settings */
    int  js_enabled;
    int  img_enabled;
    int  check_cert;
    int  reader_mode;
    int  console_open;
    char auto_reader_host[64];          /* Reader Mode (and no JS) the browser chose for this site's pages */
    int  timing;                        /* --timing: each load's stages on the console */
    int  timing_paint;                  /* the first picture after a load still to come */
    int  reload_page;                   /* the page loaded again (its images: the video player used their RAM) */
    u64  timing_t0;                     /* the load's start (ms) */
    int  auto_js_was;                   /* js_enabled before it did */
    int  no_auto_reader;                /* the user switched Reader Mode himself: not chosen again */
    u32  parsed_text;                   /* the page's text characters as it came (before its scripts) */

    /* Navigation history & bookmarks */
    struct hist_entry     hist[MAX_HISTORY];
    int                   hist_count;
    int                   hist_pos;
    struct bookmark_entry bookmarks[MAX_BOOKMARKS];

    /* Current page metadata */
    char cur_url[WEB_URL_MAX];
    char status_msg[192];
    char hover_url[256];
    char sec_label[16];
    int  sec_level;
    int  http_status;
    u32  load_ms;
    u32  page_bytes;

    /* Viewport & interaction state */
    int  scroll_x, scroll_y;
    int  doc_h;
    u32  last_dom_gen;
    int  ui_dirty;
    int  quit_requested;
    int  cancel_load;

    int  focused_node;
    int  hovered_node;
    int  edit_mode;
    int  dom_caret;

    char url_buf[WEB_URL_MAX];
    int  url_len, url_caret;

    char find_buf[96];
    int  find_len;

    char repl_buf[256];
    int  repl_len;

    /* Pending JS / live-cancel navigation */
    int  pending_nav;
    char pending_nav_url[WEB_URL_MAX];
    int  loading_stage;
    int  abort_action;
    u32  decode_poll_seq;
    u64  net_mouse_ticks;
    u64  last_hid_poll_ticks;

    /* IR remote On-Screen Keyboard */
    int  osk_open;
    int  osk_row, osk_col;

    /* Mouse state */
    int  mx, my;
    u8   mbuttons, prev_mbuttons, raw_mbuttons;
    int  mouse_event;
    int  click_latched, click_x, click_y;
    int  hov_tb_btn;
    int  top_dirty, status_dirty, scroll_dirty;
    u64  last_move_ms, last_scroll_ms, last_eth_ms;
    int  mwheel;
    int  drag_scroll;
    int  pan_scroll, pan_start_my, pan_start_sy;
    int  drag_start_my, drag_start_sy;

    /* Escape sequence parser for UART/USB keyboard */
    int  esc_state, esc_num;

    /* Scratch buffers in high RAM (keeps MIPS 64 KB stack usage < 3 KB!) */
    char ext_css_urls[MAX_EXT_CSS][WEB_URL_MAX];
    char css_imp_urls[4][WEB_URL_MAX];
    char css_imp_tail[65536];
    s16  script_nodes[MAX_EXT_JS * 2];
    char form_body[2048];
    char bookmarks_html[8192];
    char script_file_buf[4096];
};

typedef char check_browser_state_fits[(sizeof(struct browser_state) <= BROWSER_STATE_SIZE) ? 1 : -1];
/* (browser.h: the state's 2 MB shared with tls.c's arena and web_fetch's session cache) */
typedef char check_browser_state_room[(sizeof(struct browser_state) <= BROWSER_TLS_OFFSET) ? 1 : -1];

extern void gfx_cursor_hand(int is_hand);

static struct browser_state *br_state(void)
{
    return (struct browser_state *)KSEG0(BROWSER_STATE_PHYS);
}

int browser_shown(void)
{
    const struct browser_state *bs = br_state();
    return bs->magic == BR_MAGIC && bs->shown;
}

/* ---- Small String Helpers ---- */

static int br_len(const char *s)
{
    int n = 0;
    if (!s) return 0;
    while (s[n]) n++;
    return n;
}

static int br_lo(int c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }

static void br_copy(char *dst, const char *src, int cap)
{
    if (cap <= 0) return;
    int i = 0;
    if (src) {
        while (src[i] && i + 1 < cap) { dst[i] = src[i]; i++; }
    }
    dst[i] = 0;
}

static int br_eq_ci(const char *a, const char *b)
{
    if (!a || !b) return 0;
    while (*a && *b) {
        if (br_lo((u8)*a++) != br_lo((u8)*b++)) return 0;
    }
    return *a == 0 && *b == 0;
}

static int br_starts_ci(const char *s, const char *p)
{
    while (*p) {
        if (br_lo((u8)*s++) != br_lo((u8)*p++)) return 0;
    }
    return 1;
}

static int br_ends_ci(const char *s, const char *tail)
{
    int sl = br_len(s), tl = br_len(tail);
    if (tl > sl) return 0;
    return br_eq_ci(s + sl - tl, tail);
}

static int br_contains_ci(const char *s, const char *sub)
{
    int sl = br_len(s), nl = br_len(sub);
    if (nl == 0 || sl < nl) return 0;
    for (int i = 0; i <= sl - nl; i++) {
        int ok = 1;
        for (int k = 0; k < nl; k++) {
            if (br_lo((u8)s[i + k]) != br_lo((u8)sub[k])) { ok = 0; break; }
        }
        if (ok) return 1;
    }
    return 0;
}

static int is_tracker_or_ad_url(const char *url)
{
    static const char *const skip[] = {
        "googletagmanager", "googlesyndication", "google-analytics", "doubleclick",
        "connect.facebook", "gemius.pl", "criteo", "hotjar", "clarity.ms",
        "cloudflareinsights", "chartbeat", "optimizely", "sentry.io", "scorecardresearch",
        /* ad-block "recovery" scripts: they test the page's environment and navigate away to an error page
           when it is not a desktop browser's (wykop.pl: html-load.com -> report.error-report.com, "Vital API
           blocked (eval)") -- and ad exchanges that only spend the few scripts a page gets */
        "html-load.com", "error-report.com", "btloader.com", "spolecznosci.net", "adnxs.com",
        "pubmatic.com", "rubiconproject.com", "smartadserver.com", "adform.net", "openx.net",
        /* Google's sign-in (Google Identity Services): no Google sign-in can work here, and its 80 KB client
           took elektroda.pl 3.7 s of a 13.6 s load */
        "accounts.google.com/gsi/"
    };
    for (unsigned i = 0; i < sizeof(skip) / sizeof(skip[0]); i++) {
        if (br_contains_ci(url, skip[i])) return 1;
    }
    return 0;
}

/* An inline script of an ad-block "recovery" vendor (wykop.pl carries three: they hide the page, test the
   environment and send it to an error page) -- skipped like the external ones, by the vendor's marks:
   its loader tag's data-sdk attribute (html-load.com's, data-sdk="l/1.2.13"); code hidden in zero-width
   characters (Function("ﾠ", ...) over U+200B..U+200D / U+FEFF); or both Cloudflare's and WP Rocket's
   opt-out attributes on code that starts with its string-shuffling "((...)=>{...(async()=>{" */
static int is_ad_recovery_inline(const struct dom_doc *doc, int sn)
{
    if (dom_attr_get(doc, sn, "data-sdk"))
        return 1;
    const u8 *code = 0;
    for (int c = doc->nodes[sn].first_child; c >= 0; c = doc->nodes[c].next_sib)
        if (doc->nodes[c].type == DOM_TEXT) {
            code = (const u8 *)dom_str(doc, doc->nodes[c].name_or_text);
            break;
        }
    if (!code)
        return 0;
    int zw = 0;
    for (const u8 *p = code; *p && zw < 64; p++)
        if ((p[0] == 0xE2 && p[1] == 0x80 && p[2] >= 0x8B && p[2] <= 0x8D) ||
            (p[0] == 0xEF && p[1] == 0xBB && p[2] == 0xBF))
            zw++;
    if (zw >= 64)
        return 1;
    if (dom_attr_get(doc, sn, "data-cfasync") && dom_attr_get(doc, sn, "nowprocket") &&
        code[0] == '(' && code[1] == '(') {
        static const char mark[] = "(async()=>{";
        for (int i = 0; i < 200 && code[i]; i++) {
            int k = 0;
            while (mark[k] && code[i + k] == (u8)mark[k])
                k++;
            if (!mark[k])
                return 1;
        }
    }
    return 0;
}

int browser_is_html_file(const char *name)
{
    return br_ends_ci(name, ".html") || br_ends_ci(name, ".htm") || br_ends_ci(name, ".xhtml");
}

static int clamp_i(int v, int lo, int hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

static int viewport_h(const struct browser_state *bs)
{
    int h = SCREEN_H - TOP_BAR_H - STATUS_BAR_H;
    if (bs->console_open) h -= CONSOLE_DRAWER_H;
    return h;
}

static int viewport_w(void)
{
    return SCREEN_W - SCROLLBAR_W;
}

/* ---- Fast Burst Copy from Cached Backbuffer to Uncached GMA Framebuffer ---- */

static void browser_usb_pump(void)
{
    usb_int_poll();
    (void)kbd_poll();
    (void)mouse_poll();
}

static void present_rows_to_tv(const u16 *src, int y0, int rows)
{
    if (rows <= 0) return;
    if (y0 < 0) { rows += y0; y0 = 0; }
    if (y0 + rows > SCREEN_H) rows = SCREEN_H - y0;
    if (rows <= 0) return;

    struct browser_state *bs = br_state();
    gfx_target(0);
    gfx_view(0);

    int end_y = y0 + rows;
    for (int sy = y0; sy < end_y; sy += 16) {
        int sh = (sy + 16 <= end_y) ? 16 : (end_y - sy);
        browser_usb_pump();
        uart_rx_poll();

        int cx = bs->mx, cy = bs->my;
        int cur_overlaps = mouse_active() && (cy + 18 >= sy) && (cy <= sy + sh);
        if (cur_overlaps)
            gfx_cursor(cx, cy, 0); /* erase cursor for < 0.5 ms only on its own 16-row strip */

        volatile u32 *dst = (volatile u32 *)KSEG1(FB_PHYS + (u32)sy * SCREEN_W * 2u);
        const u32 *s32 = (const u32 *)(src + sy * SCREEN_W);
        int words = sh * (SCREEN_W / 2);
        for (int i = 0; i < words; i++)
            dst[i] = s32[i];

        if (cur_overlaps)
            gfx_cursor(bs->mx, bs->my, 1); /* immediately restore arrow at live coordinates */
    }
}

static void present_backbuf_to_tv(const u16 *src)
{
    present_rows_to_tv(src, 0, SCREEN_H);
}

/* ---- Non-Blocking Mouse + Network / Watchdog Poll During Fetches ---- */

static void paint_top_chrome_buf(struct browser_state *bs, struct render_surface *sf);
static void render_viewport_scroll(struct browser_state *bs);
static void sync_hover_cursor(struct browser_state *bs);
static int  toolbar_btn_at(int x, int y);

static int browser_net_poll(void)
{
    struct browser_state *bs = br_state();
    u64 nt = now_ticks();
    u64 half_ms = (u64)(ticks_per_ms() >> 1);
    int hid_due = (nt - bs->last_hid_poll_ticks >= half_ms);
    if (hid_due) {
        bs->last_hid_poll_ticks = nt;
        (void)now_ms(); /* feeds hardware watchdog */
    }

    if (mouse_active()) {
        if (hid_due) {
            usb_int_poll();
            (void)mouse_poll();
        }
        if (usb_in_pending()) {
            if (!bs->net_mouse_ticks) {
                bs->net_mouse_ticks = nt ? nt : 1;
            }
            if (nt - bs->net_mouse_ticks >= (u64)((ticks_per_ms() * 6u) >> 2)) {
                bs->net_mouse_ticks = 0;
                if (!eth_inside()) {
                    eth_service();
                    (void)http_poll(1);
                }
            }
        } else {
            bs->net_mouse_ticks = 0;
            if (!eth_inside()) {
                eth_service();
                (void)http_poll(1);
            }
        }
    } else if (!eth_inside()) {
        eth_service();
        (void)http_poll(1);
    }

    if (bs->mouse_event) {
        bs->mouse_event = 0;
        if (bs->loading_stage == 1 && bs->hist_count > 0) {
            sync_hover_cursor(bs);
        } else {
            int tb = (bs->my < TOP_BAR_H) ? toolbar_btn_at(bs->mx, bs->my) : -1;
            gfx_cursor_hand((tb >= 2) || (tb == 0 && bs->hist_pos > 0) || (tb == 1 && bs->hist_pos + 1 < bs->hist_count));
        }
        if (bs->top_dirty) {
            u16 *bb = css_backbuf();
            struct render_surface sf;
            surf_init(&sf, bb, SCREEN_W, SCREEN_H);
            paint_top_chrome_buf(bs, &sf);
            present_rows_to_tv(bb, 0, TOP_BAR_H);
            bs->top_dirty = 0;
        }
        if (bs->loading_stage == 1 && bs->hist_count > 0 && bs->mwheel != 0 && now_ms() - bs->last_scroll_ms >= 28) {
            int vp_h = viewport_h(bs);
            int max_sy = bs->doc_h > vp_h ? bs->doc_h - vp_h : 0;
            int nsy = clamp_i(bs->scroll_y - bs->mwheel * 72, 0, max_sy);
            bs->mwheel = 0;
            if (nsy != bs->scroll_y) {
                bs->scroll_y = nsy;
                css_set_paint_poll(browser_usb_pump);
                render_viewport_scroll(bs);
            }
        }
        if (bs->click_latched) {
            int cx = bs->click_x, cy = bs->click_y;
            bs->click_latched = 0;
            bs->prev_mbuttons = bs->mbuttons;
            if (cy < TOP_BAR_H) {
                if (cx >= 8 && cx < 38)          { bs->abort_action = 1; bs->cancel_load = 1; return 1; }
                else if (cx >= 42 && cx < 72)    { bs->abort_action = 2; bs->cancel_load = 1; return 1; }
                else if (cx >= 76 && cx < 106)   { bs->abort_action = 3; bs->cancel_load = 1; return 1; }
                else if (cx >= 110 && cx < 140)  { br_copy(bs->pending_nav_url, "about:home", sizeof(bs->pending_nav_url)); bs->pending_nav = 1; bs->cancel_load = 1; return 1; }
                else if (cx >= 148 && cx < 1082) { bs->abort_action = 4; bs->cancel_load = 1; return 1; }
                else if (cx >= 1216 && cx < 1272){ bs->quit_requested = 1; bs->cancel_load = 1; return 1; }
            } else if (bs->loading_stage == 1 && bs->hist_count > 0 &&
                       cy >= TOP_BAR_H && cy < TOP_BAR_H + viewport_h(bs) && cx < viewport_w()) {
                struct dom_doc *doc = dom_arena();
                struct layout_state *ls = css_layout_arena();
                const struct hit_box *hb = css_hit_test(ls, cx + bs->scroll_x, (cy - TOP_BAR_H) + bs->scroll_y);
                if (hb && hb->kind == HIT_LINK && hb->href_off) {
                    if (web_url_resolve(doc->base_url, doc->str_pool + hb->href_off, bs->pending_nav_url, sizeof(bs->pending_nav_url))) {
                        bs->pending_nav = 1;
                        bs->cancel_load = 1;
                        return 1;
                    }
                }
            }
        }
    }

    if (!hid_due)
        return bs->cancel_load;

    int c = uart_getc();
    if (c == 3) { /* Ctrl-C aborts current load */
        bs->cancel_load = 1;
        return 1;
    } else if (c > 0 && uart_inject_room() > 0) {
        uart_inject((u8)c);
    }
    /* Poll keyboard (Endpoint D) without touching Endpoint B */
    (void)kbd_poll();
    int kc = kbd_getc();
    if (kc == 3) { /* USB keyboard Esc aborts current load */
        bs->cancel_load = 1;
        return 1;
    } else if (kc > 0 && uart_inject_room() > 0) {
        uart_inject((u8)kc);
    }
    return bs->cancel_load;
}

/* Lightweight 2 kHz poll during CPU-bound decompression, HTML/CSS parse, cascade, layout & image decode:
   keeps USB mouse arrow (both Endpoint D and USB-hub Endpoint B) gliding smoothly and toolbar
   hover/Stop [X] responsive without hammering USB MMIO registers on every loop iteration! */
static int browser_decode_poll(void)
{
    static int in_poll;
    struct browser_state *bs = br_state();
    if (in_poll)
        return bs->cancel_load;
    u64 nt = now_ticks();
    if (nt - bs->last_hid_poll_ticks < (u64)(ticks_per_ms() >> 1))
        return bs->cancel_load;
    bs->last_hid_poll_ticks = nt;
    in_poll = 1;

    if (mouse_active()) {
        usb_int_poll();
        (void)mouse_poll();
    }
    if (bs->mouse_event) {
        bs->mouse_event = 0;
        if (bs->loading_stage == 1 && bs->hist_count > 0) {
            sync_hover_cursor(bs);
        } else {
            int tb = (bs->my < TOP_BAR_H) ? toolbar_btn_at(bs->mx, bs->my) : -1;
            gfx_cursor_hand((tb >= 2) || (tb == 0 && bs->hist_pos > 0) || (tb == 1 && bs->hist_pos + 1 < bs->hist_count));
        }
        if (bs->top_dirty && bs->loading_stage > 0) {
            u16 *bb = css_backbuf();
            struct render_surface sf;
            surf_init(&sf, bb, SCREEN_W, SCREEN_H);
            paint_top_chrome_buf(bs, &sf);
            present_rows_to_tv(bb, 0, TOP_BAR_H);
            bs->top_dirty = 0;
        }
        if (bs->click_latched && bs->loading_stage > 0) {
            int cx = bs->click_x, cy = bs->click_y;
            if (cy < TOP_BAR_H) {
                bs->click_latched = 0;
                bs->prev_mbuttons = bs->mbuttons;
                if (cx >= 8 && cx < 38)          { bs->abort_action = 1; bs->cancel_load = 1; in_poll = 0; return 1; }
                else if (cx >= 42 && cx < 72)    { bs->abort_action = 2; bs->cancel_load = 1; in_poll = 0; return 1; }
                else if (cx >= 76 && cx < 106)   { bs->abort_action = 3; bs->cancel_load = 1; in_poll = 0; return 1; }
                else if (cx >= 110 && cx < 140)  { br_copy(bs->pending_nav_url, "about:home", sizeof(bs->pending_nav_url)); bs->pending_nav = 1; bs->cancel_load = 1; in_poll = 0; return 1; }
                else if (cx >= 148 && cx < 1082) { bs->abort_action = 4; bs->cancel_load = 1; in_poll = 0; return 1; }
                else if (cx >= 1216 && cx < 1272){ bs->quit_requested = 1; bs->cancel_load = 1; in_poll = 0; return 1; }
            }
        }
    }
    if ((++bs->decode_poll_seq & 7u) != 0) {
        in_poll = 0;
        return bs->cancel_load;
    }
    (void)now_ms();
    int c = uart_getc();
    if (c == 3) {
        bs->cancel_load = 1;
        in_poll = 0;
        return 1;
    } else if (c > 0 && uart_inject_room() > 0) {
        uart_inject((u8)c);
    }
    (void)kbd_poll();
    int kc = kbd_getc();
    if (kc == 3) {
        bs->cancel_load = 1;
        in_poll = 0;
        return 1;
    } else if (kc > 0 && uart_inject_room() > 0) {
        uart_inject((u8)kc);
    }
    in_poll = 0;
    return bs->cancel_load;
}

static void browser_cpu_pump(void)
{
    (void)browser_decode_poll();
}

/* Draw immediate loading banner + red Stop [X] button so user sees live progress on TV */
/* --timing: a line of the load's timeline (ms since its start) */
static void timing_mark(struct browser_state *bs, const char *what, const char *detail, u32 n)
{
    if (!bs->timing)
        return;
    uprintf("[timing] %6u ms  %s%s%s", (u32)(now_ms() - bs->timing_t0), what, detail && detail[0] ? " " : "",
            detail ? detail : "");
    if (n)
        uprintf(" (%u)", n);
    uprintf("\n");
}

static void show_loading_stage(struct browser_state *bs, const char *stage, const char *detail)
{
    timing_mark(bs, stage, detail, 0);
    usnprintf(bs->status_msg, sizeof(bs->status_msg), "%s %s", stage, detail ? detail : "");
    u16 *bb = css_backbuf();
    struct render_surface sf;
    surf_init(&sf, bb, SCREEN_W, SCREEN_H);
    paint_top_chrome_buf(bs, &sf);
    surf_fill_rect(&sf, 0, SCREEN_H - STATUS_BAR_H, SCREEN_W, STATUS_BAR_H, CSS_RGB(30, 41, 59));
    surf_fill_rect(&sf, 0, TOP_BAR_H - 2, SCREEN_W, 2, CSS_RGB(59, 130, 246));
    font_draw_utf8(&sf, 10, SCREEN_H - STATUS_BAR_H + 4, bs->status_msg, br_len(bs->status_msg),
                   13, 0, 0, 0, CSS_RGB(226, 232, 240));
    present_rows_to_tv(bb, 0, TOP_BAR_H);
    present_rows_to_tv(bb, SCREEN_H - STATUS_BAR_H, STATUS_BAR_H);
}

/* ---- Bookmarks Initialization & Dynamic `about:bookmarks` Page ---- */

static void init_default_bookmarks(struct browser_state *bs)
{
    static const struct { const char *title; const char *url; } defs[] = {
        {"AliBrowser Home",       "about:home"},
        {"Interactive JS Lab",    "about:demo"},
        {"Example Domain",        "https://example.com/"},
        {"Wikipedia (English)",   "https://en.wikipedia.org/wiki/Main_Page"},
        {"Wikipedia (Polska)",    "https://pl.wikipedia.org/wiki/Polska"},
        {"Hacker News",           "https://news.ycombinator.com/"},
        {"NPR Text News",         "https://text.npr.org/"},
        {"CNN Lite",              "https://lite.cnn.com/"},
        {"Lobsters Tech",         "https://lobste.rs/"},
        {"Elektroda.pl",          "https://www.elektroda.pl/"},
        {"Wiadomosci Onet",       "https://wiadomosci.onet.pl/"},
        {"WP.pl",                 "https://www.wp.pl/"},
        {"o2.pl",                 "https://www.o2.pl/"},
        {"DuckDuckGo Search",     "https://lite.duckduckgo.com/lite/"}
    };
    js_memset_fallback:;
    for (int i = 0; i < MAX_BOOKMARKS; i++) bs->bookmarks[i].used = 0;
    for (unsigned i = 0; i < sizeof(defs) / sizeof(defs[0]) && i < MAX_BOOKMARKS; i++) {
        bs->bookmarks[i].used = 1;
        br_copy(bs->bookmarks[i].title, defs[i].title, sizeof(bs->bookmarks[i].title));
        br_copy(bs->bookmarks[i].url, defs[i].url, sizeof(bs->bookmarks[i].url));
    }
    (void)&&js_memset_fallback;
}

static int is_bookmarked(const struct browser_state *bs, const char *url)
{
    for (int i = 0; i < MAX_BOOKMARKS; i++) {
        if (bs->bookmarks[i].used && br_eq_ci(bs->bookmarks[i].url, url)) return i;
    }
    return -1;
}

static void toggle_bookmark(struct browser_state *bs)
{
    int idx = is_bookmarked(bs, bs->cur_url);
    if (idx >= 0) {
        bs->bookmarks[idx].used = 0;
        usnprintf(bs->status_msg, sizeof(bs->status_msg), "Removed bookmark: %s", bs->cur_url);
        bs->ui_dirty = 1;
        return;
    }
    struct dom_doc *doc = dom_arena();
    for (int i = 0; i < MAX_BOOKMARKS; i++) {
        if (!bs->bookmarks[i].used) {
            bs->bookmarks[i].used = 1;
            br_copy(bs->bookmarks[i].url, bs->cur_url, sizeof(bs->bookmarks[i].url));
            br_copy(bs->bookmarks[i].title, doc->title[0] ? doc->title : bs->cur_url, sizeof(bs->bookmarks[i].title));
            usnprintf(bs->status_msg, sizeof(bs->status_msg), "Bookmarked: %s", bs->bookmarks[i].title);
            bs->ui_dirty = 1;
            return;
        }
    }
}

static void build_bookmarks_html(struct browser_state *bs)
{
    int n = usnprintf(bs->bookmarks_html, sizeof(bs->bookmarks_html),
        "<!doctype html><html><head><meta charset='utf-8'><title>Bookmarks</title>"
        "<style>body{background:#f8fafc;color:#0f172a;padding:20px 32px}"
        "h1{color:#1e3a8a;margin-bottom:6px}.card{background:#ffffff;border:1px solid #cbd5e1;"
        "border-radius:8px;padding:10px 16px;margin:8px 0;display:flex;justify-content:space-between}"
        ".u{color:#64748b;font-size:13px}</style></head><body>"
        "<h1>Saved Bookmarks</h1><p><a href='about:home'>&larr; Home</a> &middot; Press <b>Ctrl+D</b> on any page to toggle bookmark.</p>");
    for (int i = 0; i < MAX_BOOKMARKS && n + 256 < (int)sizeof(bs->bookmarks_html); i++) {
        if (!bs->bookmarks[i].used) continue;
        n += usnprintf(bs->bookmarks_html + n, (int)sizeof(bs->bookmarks_html) - n,
            "<div class='card'><a href='%s'><b>%s</b></a><span class='u'>%s</span></div>",
            bs->bookmarks[i].url, bs->bookmarks[i].title, bs->bookmarks[i].url);
    }
    usnprintf(bs->bookmarks_html + n, (int)sizeof(bs->bookmarks_html) - n, "</body></html>");
}

/* ---- JS Navigation Callback (`window.location = ...`) ---- */

static void on_js_navigate(void *ctx, const char *url)
{
    struct browser_state *bs = (struct browser_state *)ctx;
    if (!bs || !url || !url[0]) return;
    if (!web_url_resolve(bs->cur_url, url, bs->pending_nav_url, sizeof(bs->pending_nav_url)))
        br_copy(bs->pending_nav_url, url, sizeof(bs->pending_nav_url));
    if (is_tracker_or_ad_url(bs->pending_nav_url)) {
        /* a script sending the page to an ad / anti-ad-block host (wykop.pl's inline ad-recovery loader:
           report.error-report.com): refused, as a content blocker does -- the page stays */
        uprintf("[browser] script navigation to %s refused (ad / tracker host)\n", bs->pending_nav_url);
        bs->pending_nav_url[0] = 0;
        return;
    }
    bs->pending_nav = 1;
}

/* ---- Full Page Loader (HTML + External CSS + Scripts + Inline Images + Layout) ---- */

static int css_slice_has_ci(const char *s, int len, const char *sub)
{
    int nl = br_len(sub);
    if (nl <= 0 || len < nl) return 0;
    for (int i = 0; i <= len - nl; i++) {
        int ok = 1;
        for (int k = 0; k < nl; k++) {
            if (br_lo((u8)s[i + k]) != br_lo((u8)sub[k])) { ok = 0; break; }
        }
        if (ok) return 1;
    }
    return 0;
}

static int is_skippable_stylesheet_url(const char *url)
{
    if (!url || !url[0]) return 1;
    /* Pure @font-face CSS endpoints carry no layout/color rules (AliBrowser uses built-in bitmap strikes) */
    if (br_contains_ci(url, "fonts.googleapis.com/css") ||
        br_contains_ci(url, "fonts.bunny.net/css") ||
        br_contains_ci(url, "use.typekit.net") ||
        br_contains_ci(url, "rsms.me/inter"))
        return 1;
    /* Skip inactive high-contrast / dark-only multi-bundle theme variants (e.g. GitHub Primer) */
    if (br_contains_ci(url, "high_contrast") ||
        br_contains_ci(url, "/assets/dark-"))
        return 1;
    return 0;
}

static int is_unsupported_img_ext(const char *u)
{
    if (!u || !u[0]) return 1;
    if (br_starts_ci(u, "data:image/gif;") ||
        br_starts_ci(u, "data:image/svg") ||
        br_starts_ci(u, "data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAE"))
        return 1;
    if (br_ends_ci(u, ".webp") || br_ends_ci(u, ".avif") ||
        br_contains_ci(u, ".webp?") || br_contains_ci(u, ".avif?") ||
        br_contains_ci(u, "format=webp") || br_contains_ci(u, "format=avif"))
        return 1;
    return 0;
}

/* Extract best raster URL from `srcset` / `data-srcset`, preferring ~720w desktop candidates over giant 1800w+ assets */
static int pick_srcset_raster_url_ex(const char *srcset, char *out, int cap, int *out_has_w_desc)
{
    if (out_has_w_desc) *out_has_w_desc = 0;
    if (!srcset || !srcset[0] || cap <= 1) return 0;
    int best_s = -1, best_ul = 0, best_score = 0x7FFFFFFF;
    int i = 0;
    while (srcset[i]) {
        while (srcset[i] == ' ' || srcset[i] == '\t' || srcset[i] == '\r' || srcset[i] == '\n' || srcset[i] == ',') i++;
        if (!srcset[i]) break;
        int s = i;
        while (srcset[i] && srcset[i] != ' ' && srcset[i] != '\t' && srcset[i] != '\r' && srcset[i] != '\n' && srcset[i] != ',')
            i++;
        int ul = i - s;
        while (srcset[i] == ' ' || srcset[i] == '\t') i++;
        int w_desc = 0;
        if (srcset[i] >= '0' && srcset[i] <= '9') {
            int val = 0;
            while (srcset[i] >= '0' && srcset[i] <= '9') { val = val * 10 + (srcset[i] - '0'); i++; }
            if (srcset[i] == 'w' || srcset[i] == 'W') {
                w_desc = val;
                if (out_has_w_desc) *out_has_w_desc = 1;
            }
        }
        while (srcset[i] && srcset[i] != ',') i++;
        if (ul > 0 && ul < cap) {
            char cand[WEB_URL_MAX];
            int cl = ul < (int)sizeof(cand) - 1 ? ul : (int)sizeof(cand) - 1;
            for (int k = 0; k < cl; k++) cand[k] = srcset[s + k];
            cand[cl] = 0;
            if (!is_unsupported_img_ext(cand)) {
                int score = 1000;
                if (w_desc > 0) {
                    /* Target ~720w: penalize <360w blurry thumbs and >1080w multi-MB downloads */
                    score = (w_desc >= 720) ? (w_desc - 720) : ((720 - w_desc) * 2);
                    if (w_desc < 280) score += 2000;
                } else if (best_s >= 0) {
                    continue;
                }
                if (score < best_score) {
                    best_score = score;
                    best_s = s;
                    best_ul = ul;
                }
            }
        }
    }
    if (best_s >= 0 && best_ul > 0 && best_ul < cap) {
        for (int k = 0; k < best_ul; k++) out[k] = srcset[best_s + k];
        out[best_ul] = 0;
        return 1;
    }
    return 0;
}

static int pick_srcset_raster_url(const char *srcset, char *out, int cap)
{
    return pick_srcset_raster_url_ex(srcset, out, cap, 0);
}

/* Parse leading `@import` rules in a fetched stylesheet (e.g. lobste.rs `system-system.css`) */
static void load_ext_stylesheet(struct browser_state *bs, struct layout_state *ls,
                                const char *css_url, u64 t_start)
{
    show_loading_stage(bs, "Loading CSS", css_url);
    struct web_request creq;
    struct web_response cresp;
    u8 *p = (u8 *)&creq;
    for (u32 k = 0; k < sizeof(creq); k++) p[k] = 0;
    creq.url = css_url;
    creq.referer = bs->cur_url;
    creq.accept = "text/css,*/*;q=0.1";
    creq.dest = "style";
    creq.max_bytes = 960 * 1024;
    creq.check_cert = bs->check_cert;
    if (!web_fetch(&creq, &cresp) || cresp.status < 200 || cresp.status >= 400 || !cresp.data)
        return;

    const char *s = (const char *)cresp.data;
    int len = (int)cresp.len;
    const char *base = cresp.final_url[0] ? cresp.final_url : css_url;
    int i = 0, imp_n = 0;

    while (i < len && imp_n < 4) {
        while (i < len) {
            char c = s[i];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') { i++; continue; }
            if (i + 1 < len && c == '/' && s[i + 1] == '*') {
                i += 2;
                while (i + 1 < len && !(s[i] == '*' && s[i + 1] == '/')) i++;
                i = (i + 1 < len) ? i + 2 : len;
                continue;
            }
            break;
        }
        if (i + 8 <= len && br_starts_ci(s + i, "@charset")) {
            while (i < len && s[i] != ';') i++;
            if (i < len) i++;
            continue;
        }
        if (i + 7 <= len && br_starts_ci(s + i, "@import")) {
            int st = i + 7;
            int semi = st, q = 0;
            while (semi < len) {
                if (q) { if (s[semi] == q) q = 0; }
                else if (s[semi] == '"' || s[semi] == '\'') q = s[semi];
                else if (s[semi] == ';') break;
                semi++;
            }
            int u0 = st;
            while (u0 < semi && (s[u0] == ' ' || s[u0] == '\t')) u0++;
            int uend = u0;
            int mstart = u0;
            if (u0 + 4 <= semi && br_starts_ci(s + u0, "url(")) {
                u0 += 4;
                while (u0 < semi && (s[u0] == ' ' || s[u0] == '"' || s[u0] == '\'')) u0++;
                uend = u0;
                while (uend < semi && s[uend] != ')' && s[uend] != '"' && s[uend] != '\'') uend++;
                mstart = uend;
                while (mstart < semi && s[mstart] != ')') mstart++;
                if (mstart < semi && s[mstart] == ')') mstart++;
            } else if (u0 < semi && (s[u0] == '"' || s[u0] == '\'')) {
                char qc = s[u0++];
                uend = u0;
                while (uend < semi && s[uend] != qc) uend++;
                mstart = (uend < semi) ? uend + 1 : semi;
            }
            int mlen = semi - mstart;
            int skip_media = css_slice_has_ci(s + mstart, mlen, "print") ||
                             css_slice_has_ci(s + mstart, mlen, "prefers-color-scheme: dark") ||
                             css_slice_has_ci(s + mstart, mlen, "prefers-color-scheme:dark") ||
                             css_slice_has_ci(s + mstart, mlen, "prefers-contrast: more") ||
                             css_slice_has_ci(s + mstart, mlen, "prefers-contrast:more");
            if (!skip_media && uend > u0 && uend - u0 < WEB_URL_MAX - 1) {
                char rel_u[WEB_URL_MAX];
                int ul = uend - u0;
                for (int k = 0; k < ul; k++) rel_u[k] = s[u0 + k];
                rel_u[ul] = 0;
                if (web_url_resolve(base, rel_u, bs->css_imp_urls[imp_n], WEB_URL_MAX) &&
                    !is_skippable_stylesheet_url(bs->css_imp_urls[imp_n]))
                    imp_n++;
            }
            i = (semi < len) ? semi + 1 : len;
            continue;
        }
        break;
    }

    if (imp_n == 0) {
        css_add_stylesheet(ls, s, (u32)len);
        return;
    }

    int tail_len = len - i;
    if (tail_len < 0) tail_len = 0;
    if (tail_len > (int)sizeof(bs->css_imp_tail) - 1)
        tail_len = (int)sizeof(bs->css_imp_tail) - 1;
    for (int k = 0; k < tail_len; k++) bs->css_imp_tail[k] = s[i + k];
    bs->css_imp_tail[tail_len] = 0;

    for (int m = 0; m < imp_n && !bs->cancel_load && (now_ms() - t_start <= 10500); m++) {
        show_loading_stage(bs, "Loading @import", bs->css_imp_urls[m]);
        struct web_request ireq;
        struct web_response iresp;
        u8 *ip = (u8 *)&ireq;
        for (u32 k = 0; k < sizeof(ireq); k++) ip[k] = 0;
        ireq.url = bs->css_imp_urls[m];
        ireq.referer = base;
        ireq.accept = "text/css,*/*;q=0.1";
        ireq.dest = "style";
        ireq.max_bytes = 512 * 1024;
        ireq.check_cert = bs->check_cert;
        if (web_fetch(&ireq, &iresp) && iresp.status >= 200 && iresp.status < 400 && iresp.data)
            css_add_stylesheet(ls, (const char *)iresp.data, iresp.len);
    }
    if (tail_len > 0)
        css_add_stylesheet(ls, bs->css_imp_tail, (u32)tail_len);
}

/* ---- video: the box's own player ('play', av.c) for <video> and links to video files ---- */

/* a URL for the player: "play:<url>" (a <video> element's, rewrite_videos), an Invidious / YouTube video stream,
   a file the player knows by its name (.mp4 .m4v .mov .mpg .mpeg .m2ts .264) */
static int is_video_url(const char *url)
{
    if (br_starts_ci(url, "play:"))
        return 1;
    if (!br_starts_ci(url, "http://") && !br_starts_ci(url, "https://"))
        return 0;
    if ((br_contains_ci(url, "/latest_version?") && br_contains_ci(url, "itag=")) ||
        br_contains_ci(url, "/videoplayback?"))
        return 1;
    int end = 0;                        /* (the path's end: before the query and the fragment) */
    while (url[end] && url[end] != '?' && url[end] != '#')
        end++;
    static const char *const ext[] = {".mp4", ".m4v", ".mov", ".mpg", ".mpeg", ".m2ts", ".264"};
    for (u32 k = 0; k < sizeof(ext) / sizeof(ext[0]); k++) {
        int n = br_len(ext[k]);
        if (end > n + 8 && br_starts_ci(url + end - n, ext[k]))
            return 1;
    }
    return 0;
}

/* the video at `url` on the box's player (the page stays: drawn again after it) */
static void play_video(struct browser_state *bs, const char *url)
{
    const char *u = br_starts_ci(url, "play:") ? url + 5 : url;
    char *argv[3];
    argv[0] = (char *)"play";
    argv[1] = (char *)u;
    argv[2] = 0;
    uprintf("[browser] video %s: on the box's player (Esc, q or the remote's EXIT ends it)\n", u);
    show_loading_stage(bs, "Opening the video", u);
    web_fetch_close_idle();
    int r = av_play(2, argv);
    web_fetch_set_poll(browser_net_poll);       /* (tls.c's poll: the browser's again) */
    usnprintf(bs->status_msg, sizeof(bs->status_msg), r < 0 ? "The video could not be played (the console says why)"
                                                            : "The video ended");
    bs->ui_dirty = 1;
    bs->top_dirty = 1;
    bs->status_dirty = 1;
    /* the player's buffers (av.h: AV_ES_PHYS..) are the page's decoded images' RAM (BROWSER_PIXPOOL_PHYS): the
       page is loaded again (its styles and images from the session cache) -- else its pictures were garbage */
    bs->reload_page = 1;
}

/* every <video> as a link "play:<its video>" showing its poster and a play bar (the browser draws no video; the
   box's player plays it): its src, or the <source> the player takes -- an MP4 (Invidious lists DASH first) */
static void rewrite_videos(struct dom_doc *doc)
{
    static char href[WEB_URL_MAX + 8];
    u32 count = doc->node_count;
    for (u32 i = 1; i < count; i++) {
        const struct dom_node *n = &doc->nodes[i];
        if (n->type != DOM_ELEMENT || n->tag != TAG_UNKNOWN || n->parent < 0 ||
            !br_eq_ci(dom_str(doc, n->name_or_text), "video"))
            continue;
        int parent = n->parent;
        const char *best = dom_attr_get(doc, (int)i, "src");
        int score = best && best[0] ? 2 : 0;
        for (int c = n->first_child; c >= 0; c = doc->nodes[c].next_sib) {
            if (doc->nodes[c].type != DOM_ELEMENT || doc->nodes[c].tag != TAG_SOURCE)
                continue;
            const char *s = dom_attr_get(doc, c, "src");
            const char *t = dom_attr_get(doc, c, "type");
            if (!s || !s[0])
                continue;
            int sc = !t || !t[0] ? 1 : br_starts_ci(t, "video/mp4") || br_starts_ci(t, "video/mp2t") ||
                                        br_starts_ci(t, "video/quicktime") ? 3 : 0;
            if (sc > score) {
                score = sc;
                best = s;
            }
        }
        if (!score)
            continue;
        br_copy(href, "play:", sizeof(href));
        if (!web_url_resolve(doc->base_url, best, href + 5, WEB_URL_MAX))
            continue;
        const char *poster = dom_attr_get(doc, (int)i, "poster");
        int a = dom_create_element(doc, "a");
        if (a < 0)
            return;
        dom_attr_set(doc, a, "href", href);
        dom_attr_set(doc, a, "title", "Play on the box's video player");
        dom_attr_set(doc, a, "class", "aliapp-video");
        dom_attr_set(doc, a, "style", "display:block;max-width:960px;margin:0 auto;background:#000;color:#fff;"
                                      "text-decoration:none;text-align:center");
        /* the play bar first (a poster can be taller than the screen), then the poster */
        int bar = dom_create_element(doc, "div");
        if (bar > 0) {
            dom_attr_set(doc, bar, "style", "padding:10px;background:#cc0000;color:#fff;font-size:22px;"
                                            "font-weight:bold");
            int t = dom_create_text(doc, "\xE2\x96\xB6 Play video (on the box's player: Esc, q or EXIT stops it)");
            if (t > 0)
                dom_append_child(doc, bar, t);
            dom_append_child(doc, a, bar);
        }
        if (poster && poster[0]) {
            int img = dom_create_element(doc, "img");
            if (img > 0) {
                dom_attr_set(doc, img, "src", poster);
                dom_attr_set(doc, img, "alt", "video");
                dom_attr_set(doc, img, "style", "display:block;margin:0 auto;max-width:100%;max-height:400px");
                dom_append_child(doc, a, img);
            }
        }
        dom_insert_before(doc, parent, a, (int)i);
        dom_remove_node(doc, (int)i);
        uprintf("[browser] <video> -> %s\n", href);
    }
}

/* the page's text characters (no white space; not in script / style / head; not in nodes taken out of the
   document) -- shown_only: those no display:none / visibility:hidden hides */
extern int css_is_node_hidden(const struct layout_state *ls, const struct dom_doc *doc, int idx);
static u32 page_text_chars(const struct layout_state *ls, const struct dom_doc *doc, int shown_only)
{
    u32 total = 0;
    for (u32 i = 1; i < doc->node_count && total < 100000u; i++) {
        const struct dom_node *n = &doc->nodes[i];
        if (n->type != DOM_TEXT || n->parent <= 0)
            continue;
        int a = n->parent;
        while (a > 0) {
            u8 t = doc->nodes[a].tag;
            if (t == TAG_SCRIPT || t == TAG_STYLE || t == TAG_NOSCRIPT || t == TAG_TEMPLATE || t == TAG_HEAD ||
                t == TAG_TITLE)
                break;
            a = doc->nodes[a].parent;
        }
        if (a != 0)                     /* (under a script or style, or not in the document any more) */
            continue;
        if (shown_only && css_is_node_hidden(ls, doc, n->parent))
            continue;
        for (const char *c = dom_str(doc, n->name_or_text); *c; c++)
            if (*c != ' ' && *c != '\n' && *c != '\t' && *c != '\r')
                total++;
    }
    return total;
}

/* 'yt': the YouTube URL for its arguments (the browser takes it to the Invidious server): 0, -1 (usage said) */
int browser_youtube_url(int argc, char **argv, char *out, int cap)
{
    int i = 1, at;
    if (i + 1 < argc && br_eq_ci(argv[i], "-i")) {
        web_video_site_set(argv[i + 1]);
        i += 2;
    }
    if (i < argc && (br_eq_ci(argv[i], "-h") || br_eq_ci(argv[i], "--help"))) {
        uprintf("usage: yt [-i invidious-server] [search words | -v video-id | youtube / youtu.be URL]\n"
                "  YouTube through an Invidious server (now %s): its pages in the browser, a video on the box's\n"
                "  player (H.264, 360p, its AAC sound in mono)\n", web_video_site());
        return -1;
    }
    if (i >= argc) {
        br_copy(out, "https://www.youtube.com/", cap);
        return 0;
    }
    if (br_eq_ci(argv[i], "-v") && i + 1 < argc) {
        at = 0;
        br_copy(out, "https://www.youtube.com/watch?v=", cap);
        at = br_len(out);
        br_copy(out + at, argv[i + 1], cap - at);
        return 0;
    }
    if (i + 1 == argc && (br_starts_ci(argv[i], "http") || br_contains_ci(argv[i], "youtu"))) {
        if (br_starts_ci(argv[i], "http"))
            br_copy(out, argv[i], cap);
        else {
            br_copy(out, "https://", cap);
            br_copy(out + 8, argv[i], cap - 8);
        }
        return 0;
    }
    br_copy(out, "https://www.youtube.com/results?search_query=", cap);
    at = br_len(out);
    for (; i < argc && at < cap - 4; i++) {
        if (out[at - 1] != '=')
            out[at++] = '+';
        at += web_url_encode(argv[i], out + at, cap - at, 1);
    }
    out[at] = 0;
    return 0;
}

static void render_browser_ui(struct browser_state *bs);

/* Reader Mode switched by the user (R / F9 / Aa): the browser does not choose it again this session */
static void reader_toggled_by_user(struct browser_state *bs)
{
    bs->reader_mode ^= 1;
    bs->no_auto_reader = 1;
    if (bs->auto_reader_host[0]) {
        bs->js_enabled = bs->auto_js_was;
        bs->auto_reader_host[0] = 0;
    }
}

static void load_page(struct browser_state *bs, const char *target_url,
                      const char *method, const char *post_body, u32 post_len,
                      int push_history, int restore_scroll_y)
{
    struct dom_doc *doc = dom_arena();
    struct layout_state *ls = css_layout_arena();
    struct js_vm *vm = js_vm_arena();

    extern void web_fetch_set_decode_poll(int (*poll_fn)(void));
    extern void dom_set_poll(void (*fn)(void));

    net_command(1);
    web_fetch_set_poll(browser_net_poll);
    web_fetch_set_decode_poll(browser_decode_poll);
    dom_set_poll(browser_cpu_pump);
    css_set_paint_poll(browser_cpu_pump);
    bs->cancel_load = 0;
    bs->abort_action = 0;
    bs->net_mouse_ticks = 0;
    bs->pending_nav = 0;
    bs->focused_node = -1;
    bs->edit_mode = EDIT_NONE;
    bs->loading_stage = 1;

    char norm_url[WEB_URL_MAX];
    if (br_starts_ci(target_url, "http://") || br_starts_ci(target_url, "https://") ||
        br_starts_ci(target_url, "about:") || br_starts_ci(target_url, "data:") ||
        br_starts_ci(target_url, "file://") || br_starts_ci(target_url, "play:")) {
        br_copy(norm_url, target_url, sizeof(norm_url));
    } else {
        web_url_from_input(target_url, norm_url, sizeof(norm_url));
    }
    {
        char yt_url[WEB_URL_MAX];       /* (YouTube's pages are a JavaScript application: its Invidious mirror's) */
        if (web_youtube_rewrite(norm_url, yt_url, sizeof(yt_url))) {
            uprintf("[browser] YouTube: %s -> %s (Invidious)\n", norm_url, yt_url);
            br_copy(norm_url, yt_url, sizeof(norm_url));
        }
    }
    if (bs->auto_reader_host[0]) {      /* (the Reader Mode the browser chose: only while on that site) */
        char h[64];
        web_url_host(norm_url, h, sizeof(h));
        if (!br_eq_ci(h, bs->auto_reader_host)) {
            bs->reader_mode = 0;
            bs->js_enabled = bs->auto_js_was;
            bs->auto_reader_host[0] = 0;
        }
    }
    bs->parsed_text = 0;
    if (is_video_url(norm_url)) {       /* (the box's player; the page stays) */
        bs->loading_stage = 0;
        play_video(bs, norm_url);
        net_command(0);
        return;
    }

    /* Extract #hash anchor if present */
    char anchor[96];
    anchor[0] = 0;
    if (!br_starts_ci(norm_url, "data:")) {
        for (int i = 0; norm_url[i]; i++) {
            if (norm_url[i] == '#') {
                br_copy(anchor, norm_url + i + 1, sizeof(anchor));
                break;
            }
        }
    }

    br_copy(bs->url_buf, norm_url, sizeof(bs->url_buf));
    bs->url_len = br_len(bs->url_buf);
    bs->url_caret = bs->url_len;
    bs->timing_t0 = now_ms();
    show_loading_stage(bs, "Fetching", norm_url);

    u64 t_start = now_ms();
    struct web_response resp;
    int fetch_ok = 0;

    if (br_eq_ci(norm_url, "about:bookmarks")) {
        build_bookmarks_html(bs);
        u8 *p = (u8 *)&resp;
        for (u32 i = 0; i < sizeof(resp); i++) p[i] = 0;
        resp.status = 200;
        br_copy(resp.final_url, "about:bookmarks", sizeof(resp.final_url));
        br_copy(resp.content_type, "text/html", sizeof(resp.content_type));
        br_copy(resp.charset, "utf-8", sizeof(resp.charset));
        resp.data = (u8 *)bs->bookmarks_html;
        resp.len = (u32)br_len(bs->bookmarks_html);
        fetch_ok = 1;
    } else {
        struct web_request req;
        u8 *rp = (u8 *)&req;
        for (u32 i = 0; i < sizeof(req); i++) rp[i] = 0;
        req.url = norm_url;
        req.method = method ? method : "GET";
        req.referer = bs->cur_url[0] ? bs->cur_url : 0;
        req.content_type = post_body ? "application/x-www-form-urlencoded" : 0;
        req.body = (const u8 *)post_body;
        req.body_len = post_len;
        req.check_cert = bs->check_cert;
        web_fetch_set_poll(browser_net_poll);
        fetch_ok = web_fetch(&req, &resp);
    }

    /* If user cancelled main fetch (Esc / Stop [X] / clicked another link) while a page is already on screen,
       keep the current page intact on TV instead of replacing it with an error page! */
    if (!fetch_ok && bs->cancel_load && bs->hist_count > 0) {
        int kc;
        while ((kc = kbd_getc()) == 3 || kc == 0x1b) { }
        bs->cancel_load = 0;
        bs->loading_stage = 0;
        const char *keep_u = bs->hist[bs->hist_pos].url;
        br_copy(bs->cur_url, keep_u, sizeof(bs->cur_url));
        br_copy(bs->url_buf, keep_u, sizeof(bs->url_buf));
        bs->url_len = br_len(bs->url_buf);
        bs->url_caret = bs->url_len;
        usnprintf(bs->status_msg, sizeof(bs->status_msg), "Stopped loading %s", norm_url);
        if (bs->abort_action == 4) {
            bs->edit_mode = EDIT_URL;
            bs->abort_action = 0;
            bs->ui_dirty = 1;
        } else if (bs->abort_action != 2) {
            bs->abort_action = 0;
        }
        bs->top_dirty = 1;
        bs->status_dirty = 1;
        net_command(0);
        return;
    }

    timing_mark(bs, "page fetched,", fetch_ok ? "bytes" : resp.why, fetch_ok ? resp.len : 0);
    bs->loading_stage = 2;
    bs->hovered_node = -1;
    bs->hover_url[0] = 0;
    css_reset_all(ls);
    const char *eff_url = (fetch_ok && resp.final_url[0]) ? resp.final_url : norm_url;
    br_copy(bs->cur_url, eff_url, sizeof(bs->cur_url));
    br_copy(bs->url_buf, eff_url, sizeof(bs->url_buf));
    bs->url_len = br_len(bs->url_buf);
    bs->url_caret = bs->url_len;

    if (!fetch_ok) {
        /* Render a helpful, friendly error page with Retry & Gateway tips */
        char err_html[1536];
        usnprintf(err_html, sizeof(err_html),
            "<!doctype html><html><head><meta charset='utf-8'><title>Cannot Open Page</title>"
            "<style>body{background:#f8fafc;color:#1e293b;padding:32px 48px}"
            ".card{background:#ffffff;border:1px solid #fca5a5;border-left:5px solid #dc2626;"
            "border-radius:8px;padding:20px 24px;max-width:760px}"
            "h1{color:#b91c1c;font-size:22px;margin:0 0 10px 0}"
            "code{background:#f1f5f9;padding:2px 6px}</style></head><body>"
            "<div class='card'><h1>Could not load page</h1>"
            "<p><b>URL:</b> <code>%s</code></p>"
            "<p><b>Reason:</b> %s</p>"
            "<p><a href='%s'>Try Again</a> &middot; <a href='about:home'>Return Home</a></p>"
            "<p style='font-size:13px;color:#64748b'>Tip: If a server requires TLS 1.3 only, run "
            "<code>python tools/https_gateway.py</code> on your PC and start with "
            "<code>browser --proxy &lt;pc-ip&gt;:8088</code>.</p></div></body></html>",
            norm_url, resp.why[0] ? resp.why : "connection failed", norm_url);
        dom_reset(doc, norm_url);       /* (the page before goes: its links are not this page's) */
        dom_parse_html(doc, (const u8 *)err_html, (u32)br_len(err_html), "utf-8");
        bs->sec_level = SEC_LOCAL;
        br_copy(bs->sec_label, "ERR", sizeof(bs->sec_label));
        bs->http_status = 0;
        bs->page_bytes = 0;
    } else {
        bs->http_status = resp.status;
        bs->page_bytes = resp.len;
        if (br_starts_ci(eff_url, "about:") || br_starts_ci(eff_url, "data:")) {
            bs->sec_level = SEC_LOCAL;
            br_copy(bs->sec_label, "APP", sizeof(bs->sec_label));
        } else if (br_starts_ci(eff_url, "file:") || (eff_url[0] && eff_url[1] == ':')) {
            bs->sec_level = SEC_LOCAL;
            br_copy(bs->sec_label, "DISK", sizeof(bs->sec_label));
        } else if (resp.used_tls) {
            if (resp.cert_checked && !resp.used_proxy) {
                bs->sec_level = SEC_HTTPS_VERIFIED;
                br_copy(bs->sec_label, "HTTPS", sizeof(bs->sec_label));
            } else {
                bs->sec_level = SEC_PROXY_OR_UNVERIFIED;
                br_copy(bs->sec_label, resp.used_proxy ? "GW-TLS" : "TLS*", sizeof(bs->sec_label));
            }
        } else {
            bs->sec_level = SEC_HTTP;
            br_copy(bs->sec_label, "HTTP", sizeof(bs->sec_label));
        }

        /* Handle direct image URLs (`https://.../pic.png`) cleanly by wrapping in minimal HTML */
        if (br_starts_ci(resp.content_type, "image/")) {
            int islot = css_image_find_or_queue(ls, eff_url);
            if (islot >= 0) css_image_decode_into_slot(ls, islot, resp.data, resp.len, 1180, 620);
            char img_doc[768];
            usnprintf(img_doc, sizeof(img_doc),
                "<!doctype html><html><body style='background:#0f172a;text-align:center;padding:16px'>"
                "<img src='%s' alt='Image'></body></html>", eff_url);
            dom_reset(doc, eff_url);
            dom_parse_html(doc, (const u8 *)img_doc, (u32)br_len(img_doc), "utf-8");
        } else if (br_starts_ci(resp.content_type, "text/plain") || br_starts_ci(resp.content_type, "application/json")) {
            dom_reset(doc, eff_url);
            int pre = dom_create_element(doc, "pre");
            u32 cap = resp.len > 131072 ? 131072 : resp.len;
            char saved = (char)resp.data[cap];
            resp.data[cap] = 0;
            int tn = dom_create_text(doc, (const char *)resp.data);
            resp.data[cap] = (u8)saved;
            if (pre > 0 && tn > 0) {
                dom_append_child(doc, pre, tn);
                dom_append_child(doc, doc->body_node, pre);
            }
        } else {
            show_loading_stage(bs, "Parsing HTML...", eff_url);
            dom_reset(doc, eff_url);
            dom_parse_html(doc, resp.data, resp.len, resp.charset);
            rewrite_videos(doc);
            bs->parsed_text = page_text_chars(ls, doc, 0);
            if (resp.status >= 400) {
                char probe[96];
                probe[0] = 0;
                if (doc->body_node > 0)
                    dom_get_text_content(doc, doc->body_node, probe, sizeof(probe));
                int has_vis = 0;
                for (int k = 0; probe[k]; k++) {
                    u8 ch = (u8)probe[k];
                    if (ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n') { has_vis = 1; break; }
                }
                if (!has_vis) {
                    char st_html[1280];
                    usnprintf(st_html, sizeof(st_html),
                        "<!doctype html><html><head><meta charset='utf-8'><title>HTTP %d</title>"
                        "<style>body{background:#f8fafc;color:#1e293b;padding:32px 48px}"
                        ".card{background:#ffffff;border:1px solid #cbd5e1;border-left:5px solid #d97706;"
                        "border-radius:8px;padding:20px 24px;max-width:760px}"
                        "h1{color:#b45309;font-size:22px;margin:0 0 10px 0}"
                        "code{background:#f1f5f9;padding:2px 6px}</style></head><body>"
                        "<div class='card'><h1>HTTP %d Response</h1>"
                        "<p><b>URL:</b> <code>%s</code></p>"
                        "<p>The server returned HTTP status <b>%d</b> without visible page text "
                        "(access restricted or interactive verification required by server).</p>"
                        "<p><a href='%s'>Try Again</a> &middot; <a href='about:home'>Return Home</a></p>"
                        "</div></body></html>",
                        resp.status, resp.status, eff_url, resp.status, eff_url);
                    dom_reset(doc, eff_url);
                    dom_parse_html(doc, (const u8 *)st_html, (u32)br_len(st_html), "utf-8");
                }
            }
        }
    }

    /* 1. Fetch external `<link rel="stylesheet" href="...">` stylesheets (when not in Reader Mode) */
    if (fetch_ok && !bs->reader_mode && !bs->cancel_load) {
        int css_n = 0;
        for (u32 i = 1; i < doc->node_count && css_n < MAX_EXT_CSS; i++) {
            const struct dom_node *nd = &doc->nodes[i];
            if (nd->type != DOM_ELEMENT || nd->tag != TAG_LINK) continue;
            const char *rel = dom_attr_get(doc, (int)i, "rel");
            const char *href = dom_attr_get(doc, (int)i, "href");
            const char *media = dom_attr_get(doc, (int)i, "media");
            if (!rel || !href || !href[0]) continue;
            if (!br_starts_ci(rel, "stylesheet") && !br_ends_ci(rel, "stylesheet")) continue;
            if (media && (br_contains_ci(media, "print") ||
                          br_contains_ci(media, "prefers-color-scheme: dark") ||
                          br_contains_ci(media, "prefers-color-scheme:dark") ||
                          br_contains_ci(media, "prefers-contrast: more") ||
                          br_contains_ci(media, "prefers-contrast:more")))
                continue;
            if (web_url_resolve(doc->base_url, href, bs->ext_css_urls[css_n], WEB_URL_MAX) &&
                !is_skippable_stylesheet_url(bs->ext_css_urls[css_n])) {
                /* Avoid duplicate stylesheet URLs */
                int dup = 0;
                for (int k = 0; k < css_n; k++) {
                    if (br_eq_ci(bs->ext_css_urls[k], bs->ext_css_urls[css_n])) { dup = 1; break; }
                }
                if (!dup) css_n++;
            }
        }
        extern int css_tables_saturated(const struct layout_state *ls);
        for (int i = 0; i < css_n && !bs->cancel_load && (now_ms() - t_start <= 10500); i++) {
            if (i >= 4 && css_tables_saturated(ls)) break;
            load_ext_stylesheet(bs, ls, bs->ext_css_urls[i], t_start);
        }
    }

    timing_mark(bs, "HTML parsed, external styles loaded; nodes", 0, doc->node_count);
    /* 2. Collect inline `<style>` rules */
    css_collect_document_styles(ls, doc, bs->reader_mode);
    timing_mark(bs, "style rules collected", 0, 0);

    /* 3. Initialize JS VM and run `<script>` tags (inline + external) */
    js_vm_init(vm, doc, ls, 0);
    js_vm_set_poll(vm, browser_net_poll);
    js_vm_set_navigate(vm, on_js_navigate, bs);
    js_vm_set_viewport(vm, viewport_w(), viewport_h(bs), 0, 0);

    if (fetch_ok && bs->js_enabled && !bs->cancel_load) {
        int sc_n = 0, ext_loaded = 0;
        u32 orig_nodes = doc->node_count;
        for (u32 i = 1; i < orig_nodes && sc_n < MAX_EXT_JS * 2; i++) {
            if (doc->nodes[i].type == DOM_ELEMENT && doc->nodes[i].tag == TAG_SCRIPT)
                bs->script_nodes[sc_n++] = (s16)i;
        }
        /* Initial layout before scripts on interactive pages so getBoundingClientRect / offsetWidth work */
        if (sc_n > 0 && doc->node_count <= 2200)
            css_layout_document(ls, doc, viewport_w(), viewport_h(bs), bs->reader_mode);
        for (int i = 0; i < sc_n && !bs->cancel_load; i++) {
            int sn = bs->script_nodes[i];
            const char *src = dom_attr_get(doc, sn, "src");
            if (src && src[0]) {
                if (ext_loaded >= 4 || (now_ms() - t_start > 5000)) continue;
                char s_url[WEB_URL_MAX];
                if (!web_url_resolve(doc->base_url, src, s_url, sizeof(s_url))) continue;
                if (is_tracker_or_ad_url(s_url)) continue;
                show_loading_stage(bs, "Loading JS", s_url);
                struct web_request jreq; struct web_response jresp;
                u8 *p = (u8 *)&jreq; for (u32 k = 0; k < sizeof(jreq); k++) p[k] = 0;
                jreq.url = s_url; jreq.referer = bs->cur_url; jreq.dest = "script";
                jreq.max_bytes = 96 * 1024; jreq.check_cert = bs->check_cert;
                int jok = web_fetch(&jreq, &jresp);
                timing_mark(bs, "  script fetched, bytes", 0, jok ? jresp.len : 0);
                if (jok && jresp.status >= 200 && jresp.status < 400 && jresp.data && jresp.len <= 90 * 1024) {
                    js_eval_script_node(vm, sn, (const char *)jresp.data, jresp.len);
                    timing_mark(bs, "  script run", 0, 0);
                    ext_loaded++;
                }
            } else if (is_ad_recovery_inline(doc, sn)) {
                uprintf("[browser] inline ad-recovery script skipped\n");
            } else {
                js_eval_script_node(vm, sn, 0, 0);
            }
        }
        js_fire_load_events(vm);
        timing_mark(bs, "scripts run", 0, 0);
    }

    /* 4. Fetch & decode visible inline `<img>` elements (raster PNG/JPEG/GIF/BMP, with srcset fallback) -- the
       page drawn first (its text and layout do not wait for a dozen image downloads: elektroda.pl's first
       picture came after 13.6 s, 7 of them its images'), then drawn again with them by the main loop */
    if (fetch_ok && bs->img_enabled && !bs->cancel_load) {
        bs->doc_h = css_layout_document(ls, doc, viewport_w(), viewport_h(bs), bs->reader_mode);
        bs->last_dom_gen = doc->dirty_gen;
        bs->scroll_x = 0;
        bs->scroll_y = clamp_i(restore_scroll_y, 0, bs->doc_h > viewport_h(bs) ? bs->doc_h - viewport_h(bs) : 0);
        render_browser_ui(bs);
        timing_mark(bs, "page drawn before its images", 0, 0);
        extern void css_prepare_visibility(struct layout_state *ls, const struct dom_doc *doc, int vp_w, int vp_h, int reader_mode);
        extern int  css_is_node_hidden(const struct layout_state *ls, const struct dom_doc *doc, int idx);
        css_prepare_visibility(ls, doc, viewport_w(), viewport_h(bs), bs->reader_mode);
        int img_loaded = 0, pool_full = 0;
        u64 t_img_start = now_ms();
        int vp_top = bs->scroll_y, vp_bottom = bs->scroll_y + viewport_h(bs);
        image_poll = browser_decode_poll;
        /* two passes: the images in the first screen's view, then the rest -- the view drawn again between
           (what is seen is complete first; elektroda.pl's last 4 s were a 219 KB photo far down the page) */
        for (int pass = 0; pass < 2 && !pool_full && !bs->cancel_load; pass++) {
            int pass_loaded = 0;
            for (u32 i = 1; i < doc->node_count && img_loaded < MAX_PAGE_IMGS && !bs->cancel_load; i++) {
                if (now_ms() - t_img_start > 6000 || now_ms() - t_start > 15000) break;
                const struct dom_node *nd = &doc->nodes[i];
                if (nd->type != DOM_ELEMENT || nd->tag != TAG_IMG) continue;
                int in_view = nd->box_y < vp_bottom && nd->box_y + (int)nd->box_h >= vp_top;
                if (in_view != (pass == 0)) continue;
                if (css_is_node_hidden(ls, doc, (int)i)) continue;
                const char *orig_src = dom_attr_get(doc, (int)i, "src");
                const char *src = orig_src;
                if (!src || !src[0] || is_unsupported_img_ext(src)) {
                    const char *dsrc = dom_attr_get(doc, (int)i, "data-src");
                    if (!dsrc || !dsrc[0] || is_unsupported_img_ext(dsrc))
                        dsrc = dom_attr_get(doc, (int)i, "data-original");
                    if (!dsrc || !dsrc[0] || is_unsupported_img_ext(dsrc))
                        dsrc = dom_attr_get(doc, (int)i, "data-lazy-src");
                    if (dsrc && dsrc[0] && !is_unsupported_img_ext(dsrc)) src = dsrc;
                }
                char ss_cand[WEB_URL_MAX];
                const char *ss = dom_attr_get(doc, (int)i, "srcset");
                if (!ss || !ss[0]) ss = dom_attr_get(doc, (int)i, "data-srcset");
                if (ss && ss[0]) {
                    int has_w = 0;
                    if (pick_srcset_raster_url_ex(ss, ss_cand, sizeof(ss_cand), &has_w)) {
                        if (!src || !src[0] || is_unsupported_img_ext(src) || has_w)
                            src = ss_cand;
                    }
                }
                if ((!src || !src[0] || is_unsupported_img_ext(src)) &&
                    nd->parent > 0 && doc->nodes[nd->parent].tag == TAG_PICTURE) {
                    for (int sc = doc->nodes[nd->parent].first_child; sc >= 0; sc = doc->nodes[sc].next_sib) {
                        if (doc->nodes[sc].type != DOM_ELEMENT || doc->nodes[sc].tag != TAG_SOURCE) continue;
                        const char *stp = dom_attr_get(doc, sc, "type");
                        if (stp && (br_contains_ci(stp, "webp") || br_contains_ci(stp, "avif") || br_contains_ci(stp, "svg")))
                            continue;
                        const char *sss = dom_attr_get(doc, sc, "srcset");
                        if (!sss || !sss[0]) sss = dom_attr_get(doc, sc, "data-srcset");
                        if (pick_srcset_raster_url(sss, ss_cand, sizeof(ss_cand))) {
                            src = ss_cand;
                            break;
                        }
                    }
                }
                if (!src || !src[0] || is_unsupported_img_ext(src)) continue;

                char iurl[WEB_URL_MAX];
                if (!web_url_resolve(doc->base_url, src, iurl, sizeof(iurl))) continue;
                if (is_tracker_or_ad_url(iurl)) continue;
                if (!orig_src || !br_eq_ci(orig_src, iurl)) {
                    u32 saved_gen = doc->dirty_gen;
                    dom_attr_set(doc, (int)i, "src", iurl);
                    doc->dirty_gen = saved_gen;
                }
                int slot = css_image_find_or_queue(ls, iurl);
                if (slot < 0) continue;
                struct web_image_slot *im = css_image_get(ls, slot);
                if (!im || im->state != 1) continue;

                show_loading_stage(bs, "Loading image", iurl);
                struct web_request ireq; struct web_response iresp;
                u8 *p = (u8 *)&ireq; for (u32 k = 0; k < sizeof(ireq); k++) p[k] = 0;
                ireq.url = iurl; ireq.referer = bs->cur_url;
                ireq.accept = "image/png,image/jpeg,image/svg+xml,image/gif,image/*;q=0.8";
                ireq.dest = "image";
                ireq.max_bytes = 1024 * 1024;
                ireq.check_cert = bs->check_cert;
                int iok = web_fetch(&ireq, &iresp);
                timing_mark(bs, iresp.from_cache ? "  image from the cache, bytes" : "  image fetched, bytes", 0,
                            iok ? iresp.len : 0);
                if (iok && iresp.status >= 200 && iresp.status < 400 && iresp.data && iresp.len > 16) {
                    extern u32 image_hw_jpegs;  /* (css_layout.c: JPEGs the video engine decoded; why not) */
                    extern const char *image_hw_why;
                    u32 hw_before = image_hw_jpegs;
                    int drc = css_image_decode_into_slot(ls, slot, iresp.data, iresp.len, 720, 420);
                    timing_mark(bs, image_hw_jpegs != hw_before ? "  image decoded by the video engine" :
                                    image_hw_why ? "  image decoded by the CPU -- the engine:" : "  image decoded",
                                image_hw_jpegs == hw_before ? image_hw_why : 0, 0);
                    if (drc > 0) {
                        img_loaded++;
                        pass_loaded++;
                    } else if (drc < 0) {
                        pool_full = 1; /* pixel pool full: skip downloading remaining images */
                        break;
                    }
                } else {
                    im->state = 3;
                }
            }
            if (pass == 0 && pass_loaded && !bs->cancel_load) {
                bs->doc_h = css_layout_document(ls, doc, viewport_w(), viewport_h(bs), bs->reader_mode);
                bs->last_dom_gen = doc->dirty_gen;
                render_browser_ui(bs);
                timing_mark(bs, "page drawn with the images in view", 0, (u32)pass_loaded);
            }
        }
        image_poll = 0;
    }

    /* 5. Final Layout */
    timing_mark(bs, "images done; layout", 0, 0);
    bs->doc_h = css_layout_document(ls, doc, viewport_w(), viewport_h(bs), bs->reader_mode);
    timing_mark(bs, "layout done; height", 0, (u32)bs->doc_h);
    bs->timing_paint = 1;
    bs->last_dom_gen = doc->dirty_gen;
    bs->scroll_x = 0;
    bs->scroll_y = restore_scroll_y;

    /* Scroll to `#anchor` if requested */
    if (anchor[0] && restore_scroll_y == 0) {
        int target = dom_get_element_by_id(doc, anchor);
        if (target > 0) bs->scroll_y = css_node_doc_y(doc, target);
    }
    int max_sy = bs->doc_h > viewport_h(bs) ? bs->doc_h - viewport_h(bs) : 0;
    bs->scroll_y = clamp_i(bs->scroll_y, 0, max_sy);
    js_vm_set_viewport(vm, viewport_w(), viewport_h(bs), bs->scroll_x, bs->scroll_y);

    bs->load_ms = (u32)(now_ms() - t_start);

    /* Update History */
    if (push_history) {
        if (bs->hist_pos >= 0 && bs->hist_pos < bs->hist_count) {
            bs->hist_count = bs->hist_pos + 1;
        }
        if (bs->hist_count >= MAX_HISTORY) {
            for (int i = 1; i < MAX_HISTORY; i++) bs->hist[i - 1] = bs->hist[i];
            bs->hist_count = MAX_HISTORY - 1;
        }
        struct hist_entry *he = &bs->hist[bs->hist_count++];
        br_copy(he->url, bs->cur_url, sizeof(he->url));
        br_copy(he->title, doc->title[0] ? doc->title : bs->cur_url, sizeof(he->title));
        he->scroll_y = bs->scroll_y;
        bs->hist_pos = bs->hist_count - 1;
    }

    /* A page with text that shows none of it waits for its JavaScript application (wykop.pl: its CSS hides
       the server's copy of the page, its script removes it; the application itself is far beyond this
       browser): the page again in Reader Mode, without JavaScript, while the browser stays on this site */
    if (fetch_ok && !bs->reader_mode && !bs->no_auto_reader && !bs->cancel_load && bs->parsed_text >= 1500 &&
        (!method || br_eq_ci(method, "GET"))) {
        u32 shown = page_text_chars(ls, doc, 1);
        if (shown < 100) {
            uprintf("[browser] %s: %u characters of text, %u shown -- the page waits for its JavaScript "
                    "application: Reader Mode, without JavaScript, on this site (R: the page as it is)\n",
                    bs->cur_url, bs->parsed_text, shown);
            char again[WEB_URL_MAX];
            br_copy(again, bs->cur_url, sizeof(again));
            web_url_host(again, bs->auto_reader_host, sizeof(bs->auto_reader_host));
            bs->auto_js_was = bs->js_enabled;
            bs->js_enabled = 0;
            bs->reader_mode = 1;
            net_command(0);
            load_page(bs, again, "GET", 0, 0, 0, 0);
            usnprintf(bs->status_msg, sizeof(bs->status_msg),
                      "Reader Mode: this page shows nothing until its JavaScript app runs (R: as it is)");
            bs->status_dirty = 1;
            return;
        }
    }

    if (fetch_ok) {
        usnprintf(bs->status_msg, sizeof(bs->status_msg),
                  "%d %s  |  %s  |  %u.%02u s  |  %u KB%s",
                  bs->http_status,
                  bs->http_status >= 400 ? "HTTP" : "OK",
                  resp.tls_summary[0] ? resp.tls_summary : bs->sec_label,
                  bs->load_ms / 1000u, (bs->load_ms % 1000u) / 10u,
                  (bs->page_bytes + 1023u) / 1024u,
                  resp.reused_conn ? " (keep-alive)" : "");
    } else {
        usnprintf(bs->status_msg, sizeof(bs->status_msg), "Failed: %s",
                  resp.why[0] ? resp.why : "network error");
    }
    uprintf("[browser] %s -> %d (%u bytes, %u ms%s%s%s%s)\n",
            bs->cur_url, bs->http_status, bs->page_bytes, bs->load_ms,
            resp.tls_summary[0] ? ", " : "", resp.tls_summary,
            !fetch_ok && resp.why[0] ? ": " : "", !fetch_ok ? resp.why : "");

    /* If user pressed Esc to abort slow subresources, consume trailing key repeat so browser stays open */
    if (bs->cancel_load) {
        int kc;
        while ((kc = kbd_getc()) == 3 || kc == 0x1b) { }
        bs->cancel_load = 0;
    }

    bs->loading_stage = 0;
    bs->ui_dirty = 1;
    net_command(0);
}

static void nav_back(struct browser_state *bs)
{
    if (bs->hist_pos > 0) {
        bs->hist[bs->hist_pos].scroll_y = bs->scroll_y;
        bs->hist_pos--;
        load_page(bs, bs->hist[bs->hist_pos].url, "GET", 0, 0, 0, bs->hist[bs->hist_pos].scroll_y);
    }
}

static void nav_forward(struct browser_state *bs)
{
    if (bs->hist_pos + 1 < bs->hist_count) {
        bs->hist[bs->hist_pos].scroll_y = bs->scroll_y;
        bs->hist_pos++;
        load_page(bs, bs->hist[bs->hist_pos].url, "GET", 0, 0, 0, bs->hist[bs->hist_pos].scroll_y);
    }
}

/* ---- HTML Form Submission (`GET` query string or `POST` urlencoded) ---- */

static void collect_form_fields_rec(const struct dom_doc *doc, int node, char *out, int *pos, int cap, int submit_btn)
{
    const struct dom_node *n = &doc->nodes[node];
    if (n->type == DOM_ELEMENT && !(n->flags & DOM_F_DISABLED)) {
        const char *name = dom_attr_get(doc, node, "name");
        if (name && name[0]) {
            const char *val = 0;
            char opt_buf[128];
            int include = 0;

            if (n->tag == TAG_INPUT) {
                const char *tp = dom_attr_get(doc, node, "type");
                if (!tp) tp = "text";
                if (br_eq_ci(tp, "checkbox") || br_eq_ci(tp, "radio")) {
                    if (n->flags & DOM_F_CHECKED) {
                        val = dom_attr_get(doc, node, "value");
                        if (!val) val = "on";
                        include = 1;
                    }
                } else if (br_eq_ci(tp, "submit") || br_eq_ci(tp, "button") || br_eq_ci(tp, "image")) {
                    if (node == submit_btn) { val = dom_input_value(doc, node); include = 1; }
                } else if (!br_eq_ci(tp, "reset") && !br_eq_ci(tp, "file")) {
                    val = dom_input_value(doc, node);
                    include = 1;
                }
            } else if (n->tag == TAG_TEXTAREA) {
                val = dom_input_value(doc, node);
                include = 1;
            } else if (n->tag == TAG_SELECT) {
                int idx = 0;
                for (int c = n->first_child; c >= 0 && !include; c = doc->nodes[c].next_sib) {
                    if (doc->nodes[c].type != DOM_ELEMENT) continue;
                    if (doc->nodes[c].tag == TAG_OPTION) {
                        if (idx == n->selected_idx) {
                            val = dom_attr_get(doc, c, "value");
                            if (!val) { dom_get_text_content(doc, c, opt_buf, sizeof(opt_buf)); val = opt_buf; }
                            include = 1;
                            break;
                        }
                        idx++;
                    } else if (doc->nodes[c].tag == TAG_OPTGROUP) {
                        for (int og = doc->nodes[c].first_child; og >= 0; og = doc->nodes[og].next_sib) {
                            if (doc->nodes[og].type == DOM_ELEMENT && doc->nodes[og].tag == TAG_OPTION) {
                                if (idx == n->selected_idx) {
                                    val = dom_attr_get(doc, og, "value");
                                    if (!val) { dom_get_text_content(doc, og, opt_buf, sizeof(opt_buf)); val = opt_buf; }
                                    include = 1;
                                    break;
                                }
                                idx++;
                            }
                        }
                    }
                }
            } else if (n->tag == TAG_BUTTON && node == submit_btn) {
                val = dom_attr_get(doc, node, "value");
                if (val) include = 1;
            }

            if (include && *pos + 8 < cap) {
                char ek[128], ev[384];
                web_url_encode(name, ek, sizeof(ek), 1);
                web_url_encode(val ? val : "", ev, sizeof(ev), 1);
                if (*pos > 0 && *pos + 1 < cap) out[(*pos)++] = '&';
                *pos += usnprintf(out + *pos, cap - *pos, "%s=%s", ek, ev);
            }
        }
    }
    for (int c = n->first_child; c >= 0; c = doc->nodes[c].next_sib) {
        if (doc->nodes[c].tag != TAG_FORM)
            collect_form_fields_rec(doc, c, out, pos, cap, submit_btn);
    }
}

static void submit_dom_form(struct browser_state *bs, int trigger_node)
{
    struct dom_doc *doc = dom_arena();
    struct js_vm *vm = js_vm_arena();
    int form = trigger_node;
    while (form > 0 && doc->nodes[form].tag != TAG_FORM) form = doc->nodes[form].parent;
    if (form <= 0) return;

    if (js_dispatch_event(vm, form, "submit", 0, 0, 0, "", 0)) {
        bs->ui_dirty = 1;
        return; /* JS preventDefault() handled form submission */
    }

    const char *act = dom_attr_get(doc, form, "action");
    const char *mth = dom_attr_get(doc, form, "method");
    int is_post = mth && br_eq_ci(mth, "POST");

    char target[WEB_URL_MAX];
    if (act && act[0]) {
        if (!web_url_resolve(doc->base_url, act, target, sizeof(target)))
            br_copy(target, doc->base_url, sizeof(target));
    } else {
        br_copy(target, doc->base_url, sizeof(target));
    }

    int qlen = 0;
    bs->form_body[0] = 0;
    collect_form_fields_rec(doc, form, bs->form_body, &qlen, sizeof(bs->form_body), trigger_node);

    if (is_post) {
        load_page(bs, target, "POST", bs->form_body, (u32)qlen, 1, 0);
    } else {
        /* Strip existing ?query from GET action URL and append serialized query */
        for (int i = 0; target[i]; i++) {
            if (target[i] == '?' || target[i] == '#') { target[i] = 0; break; }
        }
        char get_url[WEB_URL_MAX];
        if (qlen > 0) usnprintf(get_url, sizeof(get_url), "%s?%s", target, bs->form_body);
        else          br_copy(get_url, target, sizeof(get_url));
        load_page(bs, get_url, "GET", 0, 0, 1, 0);
    }
}

/* ---- Activate a DOM Control / Link / Button ---- */

static void activate_dom_target(struct browser_state *bs, int node, int client_x, int client_y)
{
    struct dom_doc *doc = dom_arena();
    struct js_vm *vm = js_vm_arena();
    if (node <= 0 || (u32)node >= doc->node_count) return;

    struct dom_node *n = &doc->nodes[node];
    if (n->flags & DOM_F_DISABLED) return;

    /* Pre-toggle checkbox / radio before click event (matches browser standard!) */
    const char *tp = (n->tag == TAG_INPUT) ? dom_attr_get(doc, node, "type") : 0;
    if (n->tag == TAG_INPUT && tp && br_eq_ci(tp, "checkbox")) {
        n->flags ^= DOM_F_CHECKED;
        doc->dirty_gen++;
    } else if (n->tag == TAG_INPUT && tp && br_eq_ci(tp, "radio")) {
        const char *rname = dom_attr_get(doc, node, "name");
        if (rname && rname[0]) {
            for (u32 i = 1; i < doc->node_count; i++) {
                if (doc->nodes[i].type == DOM_ELEMENT && doc->nodes[i].tag == TAG_INPUT) {
                    const char *itp = dom_attr_get(doc, (int)i, "type");
                    const char *inm = dom_attr_get(doc, (int)i, "name");
                    if (itp && br_eq_ci(itp, "radio") && inm && br_eq_ci(inm, rname))
                        doc->nodes[i].flags &= (u8)~DOM_F_CHECKED;
                }
            }
        }
        n->flags |= DOM_F_CHECKED;
        doc->dirty_gen++;
    }

    int prevented = js_dispatch_event(vm, node, "click", client_x, client_y, 0, "", 0);
    if (n->tag == TAG_INPUT && tp && (br_eq_ci(tp, "checkbox") || br_eq_ci(tp, "radio"))) {
        js_dispatch_event(vm, node, "change", client_x, client_y, 0, "", 0);
    }
    bs->ui_dirty = 1;
    if (prevented || bs->pending_nav) return;

    /* Follow enclosing `<a href="...">` */
    for (int cur = node; cur > 0; cur = doc->nodes[cur].parent) {
        if (doc->nodes[cur].tag == TAG_A && dom_attr_has(doc, cur, "href")) {
            const char *href = dom_attr_get(doc, cur, "href");
            if (!href || !href[0]) return;
            if (br_starts_ci(href, "javascript:")) {
                if (bs->js_enabled) js_eval(vm, href + 11, (u32)br_len(href + 11), "javascript:");
                return;
            }
            if (href[0] == '#') {
                int tgt = dom_get_element_by_id(doc, href + 1);
                if (tgt > 0) {
                    int max_sy = bs->doc_h > viewport_h(bs) ? bs->doc_h - viewport_h(bs) : 0;
                    bs->scroll_y = clamp_i(css_node_doc_y(doc, tgt), 0, max_sy);
                }
                return;
            }
            char next_u[WEB_URL_MAX];
            if (web_url_resolve(doc->base_url, href, next_u, sizeof(next_u))) {
                doc->nodes[cur].pseudo |= DOM_PS_VISITED;
                load_page(bs, next_u, "GET", 0, 0, 1, 0);
            }
            return;
        }
        if (doc->nodes[cur].tag == TAG_SUMMARY && doc->nodes[cur].parent > 0 &&
            doc->nodes[doc->nodes[cur].parent].tag == TAG_DETAILS) {
            doc->nodes[doc->nodes[cur].parent].flags ^= DOM_F_OPEN;
            doc->dirty_gen++;
            return;
        }
    }

    /* Text input / textarea focus */
    if (n->tag == TAG_TEXTAREA ||
        (n->tag == TAG_INPUT && (!tp || (!br_eq_ci(tp, "submit") && !br_eq_ci(tp, "button") &&
         !br_eq_ci(tp, "reset") && !br_eq_ci(tp, "checkbox") && !br_eq_ci(tp, "radio"))))) {
        bs->focused_node = node;
        bs->edit_mode = EDIT_DOM_INPUT;
        bs->dom_caret = br_len(dom_input_value(doc, node));
        js_dispatch_event(vm, node, "focus", client_x, client_y, 0, "", 0);
        return;
    }

    /* `<select>` cycles to next `<option>` on click/Enter */
    if (n->tag == TAG_SELECT) {
        int opt_cnt = 0;
        for (int c = n->first_child; c >= 0; c = doc->nodes[c].next_sib) {
            if (doc->nodes[c].type != DOM_ELEMENT) continue;
            if (doc->nodes[c].tag == TAG_OPTION) opt_cnt++;
            else if (doc->nodes[c].tag == TAG_OPTGROUP) {
                for (int og = doc->nodes[c].first_child; og >= 0; og = doc->nodes[og].next_sib)
                    if (doc->nodes[og].type == DOM_ELEMENT && doc->nodes[og].tag == TAG_OPTION) opt_cnt++;
            }
        }
        if (opt_cnt > 0) {
            n->selected_idx = (s16)((n->selected_idx + 1) % opt_cnt);
            doc->dirty_gen++;
            js_dispatch_event(vm, node, "change", client_x, client_y, 0, "", 0);
        }
        return;
    }

    /* Submit or Reset button inside `<form>` */
    if (n->tag == TAG_BUTTON || (n->tag == TAG_INPUT && tp && (br_eq_ci(tp, "submit") || br_eq_ci(tp, "reset")))) {
        const char *btp = dom_attr_get(doc, node, "type");
        if (btp && br_eq_ci(btp, "button")) return; /* pure JS button */
        if (btp && br_eq_ci(btp, "reset")) {
            load_page(bs, bs->cur_url, "GET", 0, 0, 0, bs->scroll_y);
            return;
        }
        submit_dom_form(bs, node);
    }
}

/* ---- Render Full Browser Chrome + Viewport + Overlays ---- */

static const char *const osk_rows[4] = {
    "1234567890-=/",
    "qwertyuiop:?&",
    "asdfghjkl._+@",
    "zxcvbnm      "
};

static void draw_toolbar_btn(struct render_surface *sf, int x, int y, int w, int h,
                             const char *label, int enabled, int active_highlight, int mx, int my)
{
    int hov = enabled && mx >= x && mx < x + w && my >= y && my < y + h;
    u16 bg = active_highlight == 2 ? (hov ? CSS_RGB(239, 68, 68) : CSS_RGB(220, 38, 38))
           : active_highlight ? CSS_RGB(37, 99, 235)
           : (hov ? CSS_RGB(71, 85, 105) : CSS_RGB(51, 65, 85));
    u16 fg = !enabled ? CSS_RGB(100, 116, 139) : CSS_RGB(248, 250, 252);
    surf_fill_round_rect(sf, x, y, w, h, 6, bg);
    int ll = br_len(label);
    int tw = font_measure_utf8(label, ll, 14, 1, 0);
    font_draw_utf8(sf, x + (w - tw) / 2, y + (h - font_line_height(14)) / 2, label, ll, 14, 1, 0, 0, fg);
}

static int toolbar_btn_at(int x, int y)
{
    if (y < 7 || y >= 39) return -1;
    if (x >= 8    && x < 38)   return 0;
    if (x >= 42   && x < 72)   return 1;
    if (x >= 76   && x < 106)  return 2;
    if (x >= 110  && x < 140)  return 3;
    if (x >= 1090 && x < 1128) return 4;
    if (x >= 1132 && x < 1166) return 5;
    if (x >= 1170 && x < 1212) return 6;
    if (x >= 1216 && x < 1272) return 7;
    return -1;
}

static void paint_top_chrome_buf(struct browser_state *bs, struct render_surface *sf)
{
    surf_fill_rect(sf, 0, 0, SCREEN_W, TOP_BAR_H, CSS_RGB(30, 41, 59));
    surf_fill_rect(sf, 0, TOP_BAR_H - 1, SCREEN_W, 1, CSS_RGB(15, 23, 42));

    draw_toolbar_btn(sf, 8,   7, 30, 32, "<", bs->hist_pos > 0, 0, bs->mx, bs->my);
    draw_toolbar_btn(sf, 42,  7, 30, 32, ">", bs->hist_pos + 1 < bs->hist_count, 0, bs->mx, bs->my);
    draw_toolbar_btn(sf, 76,  7, 30, 32, bs->loading_stage ? "X" : "R", 1, bs->loading_stage ? 2 : 0, bs->mx, bs->my);
    draw_toolbar_btn(sf, 110, 7, 30, 32, "H", 1, 0, bs->mx, bs->my);

    int omni_x = 148, omni_y = 7, omni_w = 934, omni_h = 32;
    surf_fill_round_rect(sf, omni_x, omni_y, omni_w, omni_h, 6, CSS_RGB(255, 255, 255));
    if (bs->edit_mode == EDIT_URL) {
        surf_stroke_round_rect(sf, omni_x, omni_y, omni_w, omni_h, 6, 2, CSS_RGB(59, 130, 246));
    }

    u16 badge_bg = bs->sec_level == SEC_HTTPS_VERIFIED ? CSS_RGB(22, 163, 74)
                 : bs->sec_level == SEC_PROXY_OR_UNVERIFIED ? CSS_RGB(217, 119, 6)
                 : bs->sec_level == SEC_HTTP ? CSS_RGB(100, 116, 139) : CSS_RGB(37, 99, 235);
    int blen = br_len(bs->sec_label);
    int bw = font_measure_utf8(bs->sec_label, blen, 12, 1, 0) + 14;
    surf_fill_round_rect(sf, omni_x + 4, omni_y + 4, bw, omni_h - 8, 4, badge_bg);
    font_draw_utf8(sf, omni_x + 11, omni_y + 8, bs->sec_label, blen, 12, 1, 0, 0, CSS_RGB(255, 255, 255));

    int utx = omni_x + bw + 10;
    int utw = omni_w - bw - 18;
    surf_clip(sf, utx, omni_y + 2, utw, omni_h - 4);
    const char *shown_url = (bs->edit_mode == EDIT_URL) ? bs->url_buf : bs->cur_url;
    int su_len = br_len(shown_url);
    int caret_px = font_measure_utf8(shown_url, bs->edit_mode == EDIT_URL ? bs->url_caret : 0, 15, 0, 0);
    int u_scroll = (bs->edit_mode == EDIT_URL && caret_px > utw - 12) ? (caret_px - (utw - 12)) : 0;
    font_draw_utf8(sf, utx - u_scroll, omni_y + 6, shown_url, su_len, 15, 0, 0, 0, CSS_RGB(15, 23, 42));
    if (bs->edit_mode == EDIT_URL) {
        surf_fill_rect(sf, utx - u_scroll + caret_px, omni_y + 6, 2, 20, CSS_RGB(37, 99, 235));
    }
    surf_clip(sf, 0, 0, SCREEN_W, SCREEN_H);

    int bmarked = is_bookmarked(bs, bs->cur_url) >= 0;
    draw_toolbar_btn(sf, 1090, 7, 38, 32, "Aa", 1, bs->reader_mode, bs->mx, bs->my);
    draw_toolbar_btn(sf, 1132, 7, 34, 32, "\xE2\x98\x85", 1, bmarked, bs->mx, bs->my);
    draw_toolbar_btn(sf, 1170, 7, 42, 32, "JS", 1, bs->console_open, bs->mx, bs->my);
    draw_toolbar_btn(sf, 1216, 7, 56, 32, "Exit", 1, 0, bs->mx, bs->my);
}

static void paint_status_bar_buf(struct browser_state *bs, struct render_surface *sf)
{
    struct dom_doc *doc = dom_arena();
    struct js_vm *vm = js_vm_arena();
    int vp_h = viewport_h(bs);
    int sy = SCREEN_H - STATUS_BAR_H;

    surf_fill_rect(sf, 0, sy, SCREEN_W, STATUS_BAR_H, CSS_RGB(30, 41, 59));
    const char *alert_s = js_last_alert(vm);
    const char *left_s = (alert_s && alert_s[0]) ? alert_s
                       : (bs->hover_url[0] ? bs->hover_url : bs->status_msg);
    u16 left_col = (alert_s && alert_s[0]) ? CSS_RGB(253, 224, 71)
                 : (bs->hover_url[0] ? CSS_RGB(147, 197, 253) : CSS_RGB(203, 213, 225));
    surf_clip(sf, 8, sy, SCREEN_W - 260, STATUS_BAR_H);
    font_draw_utf8(sf, 10, sy + 4, left_s, br_len(left_s), 13, 0, 0, 0, left_col);
    surf_clip(sf, 0, 0, SCREEN_W, SCREEN_H);

    char right_s[64];
    int max_sy = bs->doc_h > vp_h ? bs->doc_h - vp_h : 0;
    int pct = max_sy > 0 ? (bs->scroll_y * 100) / max_sy : 100;
    usnprintf(right_s, sizeof(right_s), "%s  |  %d%%",
              doc->title[0] ? doc->title : "AliBrowser", pct);
    int rlen = br_len(right_s);
    if (rlen > 34) { right_s[34] = 0; rlen = 34; }
    int rw = font_measure_utf8(right_s, rlen, 13, 0, 0);
    font_draw_utf8(sf, SCREEN_W - rw - 10, sy + 4, right_s, rlen, 13, 0, 0, 0, CSS_RGB(148, 163, 184));
}

static void render_browser_ui_inner(struct browser_state *bs);
static void render_browser_ui(struct browser_state *bs)
{
    render_browser_ui_inner(bs);
    if (bs->timing_paint) {
        bs->timing_paint = 0;
        timing_mark(bs, "first picture drawn", 0, 0);
    }
}

static void render_browser_ui_inner(struct browser_state *bs)
{
    struct dom_doc *doc = dom_arena();
    struct layout_state *ls = css_layout_arena();
    struct js_vm *vm = js_vm_arena();

    /* Re-layout automatically if JS mutated DOM, attributes, styles, or form values */
    if (doc->dirty_gen != bs->last_dom_gen) {
        bs->doc_h = css_layout_document(ls, doc, viewport_w(), viewport_h(bs), bs->reader_mode);
        bs->last_dom_gen = doc->dirty_gen;
        int max_sy = bs->doc_h > viewport_h(bs) ? bs->doc_h - viewport_h(bs) : 0;
        bs->scroll_y = clamp_i(bs->scroll_y, 0, max_sy);
    }

    u16 *bb = css_backbuf();
    struct render_surface sf;
    surf_init(&sf, bb, SCREEN_W, SCREEN_H);

    int vp_w = viewport_w();
    int vp_h = viewport_h(bs);

    /* 1. Document Viewport */
    int dom_foc = (bs->edit_mode == EDIT_DOM_INPUT || bs->edit_mode == EDIT_NONE) ? bs->focused_node : -1;
    css_paint_document(ls, doc, &sf, 0, TOP_BAR_H, vp_w, vp_h,
                       bs->scroll_x, bs->scroll_y, dom_foc, bs->dom_caret,
                       bs->find_len > 0 ? bs->find_buf : 0);

    /* 2. Right Scrollbar */
    int sb_x = SCREEN_W - SCROLLBAR_W;
    surf_fill_rect(&sf, sb_x, TOP_BAR_H, SCROLLBAR_W, vp_h, CSS_RGB(226, 232, 240));
    surf_fill_rect(&sf, sb_x, TOP_BAR_H, 1, vp_h, CSS_RGB(203, 213, 225));
    if (bs->doc_h > vp_h) {
        int thumb_h = (vp_h * vp_h) / bs->doc_h;
        if (thumb_h < 28) thumb_h = 28;
        int max_sy = bs->doc_h - vp_h;
        int thumb_y = TOP_BAR_H + ((vp_h - thumb_h) * bs->scroll_y) / (max_sy > 0 ? max_sy : 1);
        u16 tcol = bs->drag_scroll ? CSS_RGB(59, 130, 246) : CSS_RGB(148, 163, 184);
        surf_fill_round_rect(&sf, sb_x + 2, thumb_y, SCROLLBAR_W - 4, thumb_h, 4, tcol);
    }

    /* 3. Top Navigation Chrome */
    paint_top_chrome_buf(bs, &sf);

    /* 4. Optional Find-in-Page Floating Pill (Ctrl+F) */
    if (bs->edit_mode == EDIT_FIND || bs->find_len > 0) {
        int fx = SCREEN_W - 320, fy = TOP_BAR_H + 8, fw = 300, fh = 32;
        surf_fill_round_rect(&sf, fx, fy, fw, fh, 6, CSS_RGB(255, 255, 255));
        surf_stroke_round_rect(&sf, fx, fy, fw, fh, 6, 2,
                               bs->edit_mode == EDIT_FIND ? CSS_RGB(37, 99, 235) : CSS_RGB(148, 163, 184));
        char flbl[128];
        usnprintf(flbl, sizeof(flbl), "Find: %s", bs->find_buf);
        font_draw_utf8(&sf, fx + 10, fy + 6, flbl, br_len(flbl), 14, 0, 0, 0, CSS_RGB(15, 23, 42));
    }

    /* 5. Optional DevTools JS Console Drawer (`F12` or `[JS]` button) */
    if (bs->console_open) {
        int cy = SCREEN_H - STATUS_BAR_H - CONSOLE_DRAWER_H;
        surf_fill_rect(&sf, 0, cy, SCREEN_W, CONSOLE_DRAWER_H, CSS_RGB(15, 23, 42));
        surf_fill_rect(&sf, 0, cy, SCREEN_W, 24, CSS_RGB(30, 41, 59));
        const char *hdr = "DevTools JavaScript Console (Click prompt or press Enter to evaluate JS; F12 closes)";
        font_draw_utf8(&sf, 12, cy + 4, hdr, br_len(hdr), 13, 1, 0, 0, CSS_RGB(148, 163, 184));

        int total_logs = js_console_count(vm);
        int max_vis = 7;
        int start_l = total_logs > max_vis ? total_logs - max_vis : 0;
        for (int i = start_l, row = 0; i < total_logs; i++, row++) {
            u8 lvl = 0;
            const char *ln = js_console_line(vm, i, &lvl);
            u16 col = lvl == 2 ? CSS_RGB(248, 113, 113) : (lvl == 1 ? CSS_RGB(250, 204, 21) : CSS_RGB(226, 232, 240));
            font_draw_utf8(&sf, 14, cy + 28 + row * 18, ln, br_len(ln), 13, 0, 0, 1, col);
        }

        /* Interactive REPL line at bottom of drawer */
        int ry = cy + CONSOLE_DRAWER_H - 28;
        surf_fill_rect(&sf, 8, ry, SCREEN_W - 16, 24, CSS_RGB(30, 41, 59));
        if (bs->edit_mode == EDIT_JS_REPL)
            surf_stroke_round_rect(&sf, 8, ry, SCREEN_W - 16, 24, 4, 1, CSS_RGB(59, 130, 246));
        char rline[280];
        usnprintf(rline, sizeof(rline), "js> %s%s", bs->repl_buf, bs->edit_mode == EDIT_JS_REPL ? "_" : "");
        font_draw_utf8(&sf, 14, ry + 4, rline, br_len(rline), 13, 0, 0, 1, CSS_RGB(134, 239, 172));
    }

    /* 6. Optional IR Remote On-Screen Keyboard */
    if (bs->osk_open) {
        int kw = 580, kh = 186;
        int kx = (SCREEN_W - kw) / 2, ky = SCREEN_H - STATUS_BAR_H - kh - 10;
        surf_fill_round_rect(&sf, kx, ky, kw, kh, 10, CSS_RGB(15, 23, 42));
        surf_stroke_round_rect(&sf, kx, ky, kw, kh, 10, 2, CSS_RGB(59, 130, 246));
        for (int r = 0; r < 4; r++) {
            for (int c = 0; c < 13; c++) {
                int bx = kx + 14 + c * 42, by = ky + 12 + r * 34;
                int sel = (bs->osk_row == r && bs->osk_col == c);
                surf_fill_round_rect(&sf, bx, by, 38, 28, 5, sel ? CSS_RGB(37, 99, 235) : CSS_RGB(51, 65, 85));
                char ch = osk_rows[r][c];
                const char *lbl = (r == 3 && c >= 7) ? (c == 7 ? "SP" : c == 9 ? "BS" : c == 11 ? "GO" : "") : 0;
                if (lbl && lbl[0]) {
                    font_draw_utf8(&sf, bx + 8, by + 6, lbl, br_len(lbl), 13, 1, 0, 0, CSS_RGB(255, 255, 255));
                } else if (ch != ' ') {
                    font_draw_utf8(&sf, bx + 14, by + 6, &ch, 1, 14, 1, 0, 0, CSS_RGB(255, 255, 255));
                }
            }
        }
        const char *oh = "Remote Arrows: select key  |  OK: type  |  RED/BACK: close keyboard";
        font_draw_utf8(&sf, kx + 20, ky + kh - 24, oh, br_len(oh), 12, 0, 0, 0, CSS_RGB(148, 163, 184));
    }

    /* 7. Bottom Status Bar */
    paint_status_bar_buf(bs, &sf);

    present_backbuf_to_tv(bb);
    bs->ui_dirty = 0;
    bs->scroll_dirty = 0;
    bs->top_dirty = 0;
    bs->status_dirty = 0;
    bs->last_scroll_ms = now_ms();
}

static void render_viewport_scroll(struct browser_state *bs)
{
    if (bs->console_open || bs->osk_open || bs->edit_mode == EDIT_FIND || bs->find_len > 0) {
        render_browser_ui(bs);
        return;
    }
    struct dom_doc *doc = dom_arena();
    struct layout_state *ls = css_layout_arena();
    struct js_vm *vm = js_vm_arena();
    int vp_w = viewport_w(), vp_h = viewport_h(bs);
    int max_sy = bs->doc_h > vp_h ? bs->doc_h - vp_h : 0;

    /* Coalesce any wheel notches that arrived right before this frame */
    if (bs->mwheel != 0) {
        bs->scroll_y = clamp_i(bs->scroll_y - bs->mwheel * 72, 0, max_sy);
        bs->mwheel = 0;
        js_vm_set_viewport(vm, vp_w, vp_h, bs->scroll_x, bs->scroll_y);
    }

    u16 *bb = css_backbuf();
    struct render_surface sf;
    surf_init(&sf, bb, SCREEN_W, SCREEN_H);

    int dom_foc = (bs->edit_mode == EDIT_DOM_INPUT || bs->edit_mode == EDIT_NONE) ? bs->focused_node : -1;
    css_paint_document(ls, doc, &sf, 0, TOP_BAR_H, vp_w, vp_h,
                       bs->scroll_x, bs->scroll_y, dom_foc, bs->dom_caret, 0);

    int sb_x = SCREEN_W - SCROLLBAR_W;
    surf_fill_rect(&sf, sb_x, TOP_BAR_H, SCROLLBAR_W, vp_h, CSS_RGB(226, 232, 240));
    surf_fill_rect(&sf, sb_x, TOP_BAR_H, 1, vp_h, CSS_RGB(203, 213, 225));
    if (bs->doc_h > vp_h) {
        int thumb_h = (vp_h * vp_h) / bs->doc_h;
        if (thumb_h < 28) thumb_h = 28;
        int thumb_y = TOP_BAR_H + ((vp_h - thumb_h) * bs->scroll_y) / (max_sy > 0 ? max_sy : 1);
        u16 tcol = bs->drag_scroll ? CSS_RGB(59, 130, 246) : CSS_RGB(148, 163, 184);
        surf_fill_round_rect(&sf, sb_x + 2, thumb_y, SCROLLBAR_W - 4, thumb_h, 4, tcol);
    }
    paint_status_bar_buf(bs, &sf);
    present_rows_to_tv(bb, TOP_BAR_H, SCREEN_H - TOP_BAR_H);

    bs->scroll_dirty = 0;
    bs->status_dirty = 0;
    bs->last_scroll_ms = now_ms();
}

/* ---- Mouse Input Handling ---- */

static void sync_hover_cursor(struct browser_state *bs)
{
    struct dom_doc *doc = dom_arena();
    struct layout_state *ls = css_layout_arena();
    int vp_h = viewport_h(bs);

    if (bs->my < TOP_BAR_H) {
        int tb = toolbar_btn_at(bs->mx, bs->my);
        int hand = (tb >= 2) || (tb == 0 && bs->hist_pos > 0) || (tb == 1 && bs->hist_pos + 1 < bs->hist_count);
        gfx_cursor_hand(hand);
        if (bs->hover_url[0]) {
            bs->hover_url[0] = 0;
            bs->status_dirty = 1;
        }
        return;
    }

    if (bs->my >= TOP_BAR_H && bs->my < TOP_BAR_H + vp_h && bs->mx < viewport_w()) {
        int doc_x = bs->mx + bs->scroll_x;
        int doc_y = (bs->my - TOP_BAR_H) + bs->scroll_y;
        const struct hit_box *hb = css_hit_test(ls, doc_x, doc_y);
        gfx_cursor_hand(hb && hb->kind != HIT_INPUT_TEXT);
        int new_hov = hb ? (hb->action_node > 0 ? hb->action_node : hb->dom_node) : -1;
        if (new_hov != bs->hovered_node) {
            if (bs->hovered_node > 0 && (u32)bs->hovered_node < doc->node_count)
                doc->nodes[bs->hovered_node].pseudo &= (u8)~DOM_PS_HOVER;
            bs->hovered_node = new_hov;
            if (new_hov > 0 && (u32)new_hov < doc->node_count)
                doc->nodes[new_hov].pseudo |= DOM_PS_HOVER;
            if (hb && hb->kind == HIT_LINK && hb->href_off)
                web_url_resolve(doc->base_url, doc->str_pool + hb->href_off, bs->hover_url, sizeof(bs->hover_url));
            else
                bs->hover_url[0] = 0;
            bs->status_dirty = 1;
        }
        return;
    }

    gfx_cursor_hand(bs->mx >= SCREEN_W - SCROLLBAR_W && bs->my >= TOP_BAR_H && bs->my < TOP_BAR_H + vp_h && bs->doc_h > vp_h);
    if (bs->hover_url[0]) {
        bs->hover_url[0] = 0;
        bs->status_dirty = 1;
    }
}

void browser_mouse(int x, int y, u8 buttons, int wheel)
{
    struct browser_state *bs = br_state();
    if (bs->magic != BR_MAGIC || !bs->shown) return;
    if (x != bs->mx || y != bs->my) {
        bs->mx = x;
        bs->my = y;
        bs->last_move_ms = now_ms();
        int tb = toolbar_btn_at(x, y);
        if (tb != bs->hov_tb_btn) {
            bs->hov_tb_btn = tb;
            bs->top_dirty = 1;
        }
    }
    if ((buttons & 1) && !(bs->raw_mbuttons & 1)) {
        bs->click_latched = 1;
        bs->click_x = x;
        bs->click_y = y;
    }
    bs->raw_mbuttons = buttons;
    bs->mbuttons = buttons;
    if (wheel != 0) bs->mwheel += wheel;
    bs->mouse_event = 1;
}

static void process_mouse_state(struct browser_state *bs)
{
    struct dom_doc *doc = dom_arena();
    struct layout_state *ls = css_layout_arena();
    struct js_vm *vm = js_vm_arena();
    int vp_h = viewport_h(bs);
    int max_sy = bs->doc_h > vp_h ? bs->doc_h - vp_h : 0;

    /* Wheel scroll */
    if (bs->mwheel != 0) {
        int nsy = clamp_i(bs->scroll_y - bs->mwheel * 72, 0, max_sy);
        bs->mwheel = 0;
        if (nsy != bs->scroll_y) {
            bs->scroll_y = nsy;
            js_vm_set_viewport(vm, viewport_w(), vp_h, bs->scroll_x, bs->scroll_y);
            bs->scroll_dirty = 1;
        }
    }

    int left_down = bs->click_latched || ((bs->mbuttons & 1) && !(bs->prev_mbuttons & 1));
    int left_held = (bs->mbuttons & 1) != 0;
    int left_up   = !(bs->mbuttons & 1) && (bs->prev_mbuttons & 1);
    int pan_down  = (bs->mbuttons & 6) && !(bs->prev_mbuttons & 6);
    int pan_held  = (bs->mbuttons & 6) != 0;
    int cx = bs->click_latched ? bs->click_x : bs->mx;
    int cy = bs->click_latched ? bs->click_y : bs->my;
    bs->click_latched = 0;
    bs->prev_mbuttons = bs->mbuttons;

    /* Right-button or Middle-button drag-to-scroll anywhere in viewport */
    if (pan_down && bs->my >= TOP_BAR_H && bs->my < TOP_BAR_H + vp_h) {
        bs->pan_scroll = 1;
        bs->pan_start_my = bs->my;
        bs->pan_start_sy = bs->scroll_y;
        return;
    }
    if (bs->pan_scroll) {
        if (!pan_held) {
            bs->pan_scroll = 0;
        } else if (bs->doc_h > vp_h) {
            int nsy = clamp_i(bs->pan_start_sy - (bs->my - bs->pan_start_my) * 2, 0, max_sy);
            if (nsy != bs->scroll_y) {
                bs->scroll_y = nsy;
                js_vm_set_viewport(vm, viewport_w(), vp_h, bs->scroll_x, bs->scroll_y);
                bs->scroll_dirty = 1;
            }
        }
        return;
    }

    /* Scrollbar thumb drag */
    if (bs->drag_scroll) {
        if (!left_held) {
            bs->drag_scroll = 0;
            bs->scroll_dirty = 1;
        } else if (bs->doc_h > vp_h) {
            int dy = bs->my - bs->drag_start_my;
            int nsy = clamp_i(bs->drag_start_sy + (dy * bs->doc_h) / vp_h, 0, max_sy);
            if (nsy != bs->scroll_y) {
                bs->scroll_y = nsy;
                js_vm_set_viewport(vm, viewport_w(), vp_h, bs->scroll_x, bs->scroll_y);
                bs->scroll_dirty = 1;
            }
        }
        return;
    }

    /* Update hover target, hand/arrow pointer shape, & status URL preview */
    sync_hover_cursor(bs);

    if (!left_down && !left_up) return;

    if (left_down) {
        bs->mx = cx;
        bs->my = cy;
        js_clear_alert(vm);

        /* Top Chrome clicks */
        if (bs->my < TOP_BAR_H) {
            int x = bs->mx;
            if (x >= 8 && x < 38)        nav_back(bs);
            else if (x >= 42 && x < 72)  nav_forward(bs);
            else if (x >= 76 && x < 106) load_page(bs, bs->cur_url, "GET", 0, 0, 0, bs->scroll_y);
            else if (x >= 110 && x < 140) load_page(bs, "about:home", "GET", 0, 0, 1, 0);
            else if (x >= 148 && x < 1082) {
                bs->edit_mode = EDIT_URL;
                br_copy(bs->url_buf, bs->cur_url, sizeof(bs->url_buf));
                bs->url_len = br_len(bs->url_buf);
                bs->url_caret = bs->url_len;
                bs->ui_dirty = 1;
            } else if (x >= 1090 && x < 1128) {
                reader_toggled_by_user(bs);
                load_page(bs, bs->cur_url, "GET", 0, 0, 0, 0);
            } else if (x >= 1132 && x < 1166) {
                toggle_bookmark(bs);
            } else if (x >= 1170 && x < 1212) {
                bs->console_open ^= 1;
                bs->edit_mode = bs->console_open ? EDIT_JS_REPL : EDIT_NONE;
                doc->dirty_gen++;
                bs->ui_dirty = 1;
            } else if (x >= 1216 && x < 1272) {
                bs->quit_requested = 1;
            }
            return;
        }

        /* DevTools JS Console Drawer click -> focus REPL */
        if (bs->console_open && bs->my >= SCREEN_H - STATUS_BAR_H - CONSOLE_DRAWER_H && bs->my < SCREEN_H - STATUS_BAR_H) {
            bs->edit_mode = EDIT_JS_REPL;
            bs->ui_dirty = 1;
            return;
        }

        /* Scrollbar click/drag */
        if (bs->mx >= SCREEN_W - SCROLLBAR_W && bs->my >= TOP_BAR_H && bs->my < TOP_BAR_H + vp_h) {
            bs->drag_scroll = 1;
            bs->drag_start_my = bs->my;
            bs->drag_start_sy = bs->scroll_y;
            if (bs->doc_h > vp_h) {
                bs->scroll_y = clamp_i(((bs->my - TOP_BAR_H) * max_sy) / vp_h, 0, max_sy);
                js_vm_set_viewport(vm, viewport_w(), vp_h, bs->scroll_x, bs->scroll_y);
            }
            bs->ui_dirty = 1;
            return;
        }

        /* Document Viewport click */
        if (bs->my >= TOP_BAR_H && bs->my < TOP_BAR_H + vp_h && bs->mx < viewport_w()) {
            bs->edit_mode = EDIT_NONE;
            int vx = bs->mx, vy = bs->my - TOP_BAR_H;
            int doc_x = vx + bs->scroll_x, doc_y = vy + bs->scroll_y;
            const struct hit_box *hb = css_hit_test(ls, doc_x, doc_y);
            if (hb) {
                int tgt = hb->action_node > 0 ? hb->action_node : hb->dom_node;
                bs->focused_node = tgt;
                js_dispatch_event(vm, hb->dom_node, "mousedown", vx, vy, 0, "", 0);
                js_dispatch_event(vm, hb->dom_node, "mouseup", vx, vy, 0, "", 0);
                activate_dom_target(bs, tgt, vx, vy);
            } else {
                bs->focused_node = -1;
                if (doc->body_node > 0)
                    js_dispatch_event(vm, doc->body_node, "click", vx, vy, 0, "", 0);
                bs->ui_dirty = 1;
            }
        }
    }
}

/* ---- Keyboard & IR Remote Input Handling ---- */

static void edit_buf_insert(char *buf, int cap, int *len, int *caret, char ch)
{
    if (*len + 1 >= cap) return;
    if (*caret < 0 || *caret > *len) *caret = *len;
    for (int i = *len; i > *caret; i--) buf[i] = buf[i - 1];
    buf[*caret] = ch;
    (*len)++;
    (*caret)++;
    buf[*len] = 0;
}

static void edit_buf_backspace(char *buf, int *len, int *caret)
{
    if (*caret <= 0 || *len <= 0) return;
    for (int i = *caret - 1; i < *len; i++) buf[i] = buf[i + 1];
    (*len)--;
    (*caret)--;
}

static void ensure_focused_visible(struct browser_state *bs)
{
    struct dom_doc *doc = dom_arena();
    if (bs->focused_node <= 0 || (u32)bs->focused_node >= doc->node_count) return;
    int ny = doc->nodes[bs->focused_node].box_y;
    int nh = doc->nodes[bs->focused_node].box_h;
    int vp_h = viewport_h(bs);
    if (ny < bs->scroll_y + 20) bs->scroll_y = ny - 20;
    else if (ny + nh > bs->scroll_y + vp_h - 20) bs->scroll_y = ny + nh - vp_h + 20;
    int max_sy = bs->doc_h > vp_h ? bs->doc_h - vp_h : 0;
    bs->scroll_y = clamp_i(bs->scroll_y, 0, max_sy);
}

static void handle_special_key(struct browser_state *bs, int key_kind)
{
    /* key_kind: 1=Up, 2=Down, 3=Right, 4=Left, 5=PgUp, 6=PgDn, 7=Home, 8=End, 9=Del, 19=F9, 24=F12, 15=F5 */
    struct dom_doc *doc = dom_arena();
    struct layout_state *ls = css_layout_arena();
    struct js_vm *vm = js_vm_arena();
    int vp_h = viewport_h(bs);
    int max_sy = bs->doc_h > vp_h ? bs->doc_h - vp_h : 0;

    if (key_kind == 15) { load_page(bs, bs->cur_url, "GET", 0, 0, 0, bs->scroll_y); return; }
    if (key_kind == 19) { reader_toggled_by_user(bs); load_page(bs, bs->cur_url, "GET", 0, 0, 0, 0); return; }
    if (key_kind == 24) {
        bs->console_open ^= 1;
        bs->edit_mode = bs->console_open ? EDIT_JS_REPL : EDIT_NONE;
        doc->dirty_gen++;
        bs->ui_dirty = 1;
        return;
    }

    if (bs->edit_mode == EDIT_URL) {
        if (key_kind == 4 && bs->url_caret > 0) bs->url_caret--;
        else if (key_kind == 3 && bs->url_caret < bs->url_len) bs->url_caret++;
        else if (key_kind == 7) bs->url_caret = 0;
        else if (key_kind == 8) bs->url_caret = bs->url_len;
        else if (key_kind == 9 && bs->url_caret < bs->url_len) {
            bs->url_caret++;
            edit_buf_backspace(bs->url_buf, &bs->url_len, &bs->url_caret);
        }
        bs->ui_dirty = 1;
        return;
    }

    if (bs->edit_mode == EDIT_DOM_INPUT && bs->focused_node > 0) {
        int cur_l = br_len(dom_input_value(doc, bs->focused_node));
        if (key_kind == 4 && bs->dom_caret > 0) bs->dom_caret--;
        else if (key_kind == 3 && bs->dom_caret < cur_l) bs->dom_caret++;
        else if (key_kind == 7) bs->dom_caret = 0;
        else if (key_kind == 8) bs->dom_caret = cur_l;
        bs->ui_dirty = 1;
        return;
    }

    if (key_kind == 1) bs->scroll_y = clamp_i(bs->scroll_y - 48, 0, max_sy);
    else if (key_kind == 2) bs->scroll_y = clamp_i(bs->scroll_y + 48, 0, max_sy);
    else if (key_kind == 5) bs->scroll_y = clamp_i(bs->scroll_y - (vp_h - 48), 0, max_sy);
    else if (key_kind == 6) bs->scroll_y = clamp_i(bs->scroll_y + (vp_h - 48), 0, max_sy);
    else if (key_kind == 7) bs->scroll_y = 0;
    else if (key_kind == 8) bs->scroll_y = max_sy;
    else if (key_kind == 3 || key_kind == 4) {
        bs->focused_node = css_next_focus(ls, bs->focused_node, key_kind == 3 ? 1 : -1);
        ensure_focused_visible(bs);
    }
    js_vm_set_viewport(vm, viewport_w(), vp_h, bs->scroll_x, bs->scroll_y);
    bs->ui_dirty = 1;
}

static void handle_char_input(struct browser_state *bs, int c)
{
    struct dom_doc *doc = dom_arena();
    struct layout_state *ls = css_layout_arena();
    struct js_vm *vm = js_vm_arena();

    /* VT100/VT220 escape sequence decoding (`ESC [ A`, `ESC [ 5 ~`, `ESC [ 24 ~` = F12) */
    if (bs->esc_state == 1) {
        if (c == '[' || c == 'O') { bs->esc_state = 2; bs->esc_num = 0; return; }
        bs->esc_state = 0;
        /* Bare ESC followed by Left/Right or non-'[' */
        if (bs->edit_mode != EDIT_NONE) { bs->edit_mode = EDIT_NONE; bs->ui_dirty = 1; return; }
        bs->quit_requested = 1;
        return;
    }
    if (bs->esc_state == 2) {
        if (c >= '0' && c <= '9') { bs->esc_num = bs->esc_num * 10 + (c - '0'); return; }
        if (c == ';') return;
        bs->esc_state = 0;
        if (c == 'A') handle_special_key(bs, 1);
        else if (c == 'B') handle_special_key(bs, 2);
        else if (c == 'C') handle_special_key(bs, 3);
        else if (c == 'D') handle_special_key(bs, 4);
        else if (c == 'H') handle_special_key(bs, 7);
        else if (c == 'F') handle_special_key(bs, 8);
        else if (c == 'Z') { /* Shift+Tab */
            bs->focused_node = css_next_focus(ls, bs->focused_node, -1);
            ensure_focused_visible(bs);
            bs->ui_dirty = 1;
        } else if (c == '~') {
            if (bs->esc_num == 5) handle_special_key(bs, 5);
            else if (bs->esc_num == 6) handle_special_key(bs, 6);
            else if (bs->esc_num == 3) handle_special_key(bs, 9);
            else if (bs->esc_num == 15) handle_special_key(bs, 15); /* F5 */
            else if (bs->esc_num == 20) handle_special_key(bs, 19); /* F9 */
            else if (bs->esc_num == 24) handle_special_key(bs, 24); /* F12 */
        }
        return;
    }
    if (c == 0x1b) { bs->esc_state = 1; return; }

    /* Ctrl-C (USB keyboard Esc also delivers 0x03!) or Ctrl-Q */
    if (c == 0x03 || c == 0x11) {
        if (bs->osk_open) { bs->osk_open = 0; bs->ui_dirty = 1; return; }
        if (bs->edit_mode != EDIT_NONE) { bs->edit_mode = EDIT_NONE; bs->ui_dirty = 1; return; }
        bs->quit_requested = 1;
        return;
    }

    /* Global Ctrl shortcuts */
    if (c == 0x0C) { /* Ctrl+L -> URL bar */
        bs->edit_mode = EDIT_URL;
        br_copy(bs->url_buf, bs->cur_url, sizeof(bs->url_buf));
        bs->url_len = br_len(bs->url_buf);
        bs->url_caret = bs->url_len;
        bs->ui_dirty = 1;
        return;
    }
    if (c == 0x06) { /* Ctrl+F -> Find in page */
        bs->edit_mode = EDIT_FIND;
        bs->ui_dirty = 1;
        return;
    }
    if (c == 0x04) { /* Ctrl+D -> Bookmark */
        toggle_bookmark(bs);
        return;
    }
    if (c == 0x12 && bs->edit_mode == EDIT_NONE) { /* Ctrl+R -> Reload */
        load_page(bs, bs->cur_url, "GET", 0, 0, 0, bs->scroll_y);
        return;
    }

    /* Active Text Editing Modes (Omnibox, DOM Input, Find Bar, JS Console REPL) */
    if (bs->edit_mode == EDIT_URL) {
        if (c == '\r' || c == '\n') {
            bs->edit_mode = EDIT_NONE;
            if (bs->url_len > 0) load_page(bs, bs->url_buf, "GET", 0, 0, 1, 0);
        } else if (c == 0x08 || c == 0x7f) {
            edit_buf_backspace(bs->url_buf, &bs->url_len, &bs->url_caret);
        } else if (c == 0x15) { /* Ctrl+U clear */
            bs->url_buf[0] = 0; bs->url_len = 0; bs->url_caret = 0;
        } else if (c >= 0x20 && c <= 0x7e) {
            edit_buf_insert(bs->url_buf, sizeof(bs->url_buf), &bs->url_len, &bs->url_caret, (char)c);
        }
        bs->ui_dirty = 1;
        return;
    }

    if (bs->edit_mode == EDIT_FIND) {
        int dc = bs->find_len;
        if (c == '\r' || c == '\n') {
            bs->edit_mode = EDIT_NONE;
        } else if (c == 0x08 || c == 0x7f) {
            edit_buf_backspace(bs->find_buf, &bs->find_len, &dc);
        } else if (c == 0x15) {
            bs->find_buf[0] = 0; bs->find_len = 0;
        } else if (c >= 0x20 && c <= 0x7e) {
            edit_buf_insert(bs->find_buf, sizeof(bs->find_buf), &bs->find_len, &dc, (char)c);
        }
        bs->ui_dirty = 1;
        return;
    }

    if (bs->edit_mode == EDIT_JS_REPL) {
        int rc = bs->repl_len;
        if (c == '\r' || c == '\n') {
            if (bs->repl_len > 0) {
                char echo[280];
                usnprintf(echo, sizeof(echo), "> %s", bs->repl_buf);
                /* Wrap expression in console.log(eval(...)) if not a statement */
                char wrapped[340];
                usnprintf(wrapped, sizeof(wrapped), "console.log(eval(%c%s%c))", '`', bs->repl_buf, '`');
                if (!js_eval(vm, wrapped, (u32)br_len(wrapped), "repl"))
                    js_eval(vm, bs->repl_buf, (u32)bs->repl_len, "repl");
                bs->repl_buf[0] = 0;
                bs->repl_len = 0;
            }
        } else if (c == 0x08 || c == 0x7f) {
            edit_buf_backspace(bs->repl_buf, &bs->repl_len, &rc);
        } else if (c == 0x15) {
            bs->repl_buf[0] = 0; bs->repl_len = 0;
        } else if (c >= 0x20 && c <= 0x7e) {
            edit_buf_insert(bs->repl_buf, sizeof(bs->repl_buf), &bs->repl_len, &rc, (char)c);
        }
        bs->ui_dirty = 1;
        return;
    }

    if (bs->edit_mode == EDIT_DOM_INPUT && bs->focused_node > 0 && (u32)bs->focused_node < doc->node_count) {
        struct dom_node *nd = &doc->nodes[bs->focused_node];
        char ibuf[512];
        br_copy(ibuf, dom_input_value(doc, bs->focused_node), sizeof(ibuf));
        int ilen = br_len(ibuf);
        if (bs->dom_caret > ilen) bs->dom_caret = ilen;

        if (c == '\t') {
            bs->edit_mode = EDIT_NONE;
            bs->focused_node = css_next_focus(ls, bs->focused_node, 1);
            ensure_focused_visible(bs);
            bs->ui_dirty = 1;
            return;
        }
        if (c == '\r' || c == '\n') {
            char ks[8] = "Enter";
            if (!js_dispatch_event(vm, bs->focused_node, "keydown", 0, 0, 0, ks, 13)) {
                if (nd->tag == TAG_TEXTAREA) {
                    edit_buf_insert(ibuf, sizeof(ibuf), &ilen, &bs->dom_caret, '\n');
                    dom_set_input_value(doc, bs->focused_node, ibuf);
                } else {
                    js_dispatch_event(vm, bs->focused_node, "change", 0, 0, 0, "", 0);
                    bs->edit_mode = EDIT_NONE;
                    submit_dom_form(bs, bs->focused_node);
                }
            }
            bs->ui_dirty = 1;
            return;
        }
        if (c == 0x08 || c == 0x7f) {
            edit_buf_backspace(ibuf, &ilen, &bs->dom_caret);
            dom_set_input_value(doc, bs->focused_node, ibuf);
            js_dispatch_event(vm, bs->focused_node, "input", 0, 0, 0, "Backspace", 8);
            bs->ui_dirty = 1;
            return;
        }
        if (c == 0x15) {
            dom_set_input_value(doc, bs->focused_node, "");
            bs->dom_caret = 0;
            js_dispatch_event(vm, bs->focused_node, "input", 0, 0, 0, "", 0);
            bs->ui_dirty = 1;
            return;
        }
        if (c >= 0x20 && c <= 0x7e) {
            char ks[2] = {(char)c, 0};
            if (!js_dispatch_event(vm, bs->focused_node, "keydown", 0, 0, 0, ks, c)) {
                edit_buf_insert(ibuf, sizeof(ibuf), &ilen, &bs->dom_caret, (char)c);
                dom_set_input_value(doc, bs->focused_node, ibuf);
                js_dispatch_event(vm, bs->focused_node, "input", 0, 0, 0, ks, c);
            }
            bs->ui_dirty = 1;
            return;
        }
        return;
    }

    /* Normal Page Navigation Shortcuts */
    char ks[2] = {(char)c, 0};
    if (bs->js_enabled && js_dispatch_event(vm, doc->body_node > 0 ? doc->body_node : -1, "keydown", 0, 0, 0, ks, c)) {
        bs->ui_dirty = 1;
        return;
    }

    int vp_h = viewport_h(bs);
    int max_sy = bs->doc_h > vp_h ? bs->doc_h - vp_h : 0;

    switch (c) {
    case 'q':
        bs->quit_requested = 1;
        break;
    case 'j':
        bs->scroll_y = clamp_i(bs->scroll_y + 56, 0, max_sy);
        bs->ui_dirty = 1;
        break;
    case 'k':
        bs->scroll_y = clamp_i(bs->scroll_y - 56, 0, max_sy);
        bs->ui_dirty = 1;
        break;
    case ' ':
        bs->scroll_y = clamp_i(bs->scroll_y + (vp_h - 56), 0, max_sy);
        bs->ui_dirty = 1;
        break;
    case '\t':
    case ']':
        bs->focused_node = css_next_focus(ls, bs->focused_node, 1);
        ensure_focused_visible(bs);
        bs->ui_dirty = 1;
        break;
    case '[':
        bs->focused_node = css_next_focus(ls, bs->focused_node, -1);
        ensure_focused_visible(bs);
        bs->ui_dirty = 1;
        break;
    case '\r':
    case '\n':
        if (bs->focused_node > 0) activate_dom_target(bs, bs->focused_node, 0, 0);
        break;
    case 0x08:
    case 0x7f:
    case 'B':
        nav_back(bs);
        break;
    case 'F':
        nav_forward(bs);
        break;
    case 'r':
        load_page(bs, bs->cur_url, "GET", 0, 0, 0, bs->scroll_y);
        break;
    case 'h':
        load_page(bs, "about:home", "GET", 0, 0, 1, 0);
        break;
    case 'b':
        load_page(bs, "about:bookmarks", "GET", 0, 0, 1, 0);
        break;
    case '/':
    case 'g':
        bs->edit_mode = EDIT_URL;
        br_copy(bs->url_buf, bs->cur_url, sizeof(bs->url_buf));
        bs->url_len = br_len(bs->url_buf);
        bs->url_caret = bs->url_len;
        bs->ui_dirty = 1;
        break;
    default:
        break;
    }
    js_vm_set_viewport(vm, viewport_w(), vp_h, bs->scroll_x, bs->scroll_y);
}

static void handle_ir_event(struct browser_state *bs, const struct ir_event *ev)
{
    if (!ev->valid) return;
    const char *k = ir_key_name(ev->code);
    if (!k) return;

    if (bs->osk_open) {
        if (ev->repeat) return;
        if (br_eq_ci(k, "UP"))         bs->osk_row = (bs->osk_row + 3) % 4;
        else if (br_eq_ci(k, "DOWN"))  bs->osk_row = (bs->osk_row + 1) % 4;
        else if (br_eq_ci(k, "LEFT"))  bs->osk_col = (bs->osk_col + 12) % 13;
        else if (br_eq_ci(k, "RIGHT")) bs->osk_col = (bs->osk_col + 1) % 13;
        else if (br_eq_ci(k, "EXIT") || br_eq_ci(k, "RED") || br_eq_ci(k, "BACK")) bs->osk_open = 0;
        else if (br_eq_ci(k, "OK")) {
            if (bs->osk_row == 3 && bs->osk_col >= 7) {
                if (bs->osk_col <= 8) handle_char_input(bs, ' ');
                else if (bs->osk_col <= 10) handle_char_input(bs, 0x08);
                else { bs->osk_open = 0; handle_char_input(bs, '\r'); }
            } else {
                handle_char_input(bs, (u8)osk_rows[bs->osk_row][bs->osk_col]);
            }
        }
        bs->ui_dirty = 1;
        return;
    }

    if (br_eq_ci(k, "UP"))         handle_special_key(bs, 1);
    else if (br_eq_ci(k, "DOWN"))  handle_special_key(bs, 2);
    else if (br_eq_ci(k, "RIGHT")) handle_special_key(bs, 3);
    else if (br_eq_ci(k, "LEFT"))  handle_special_key(bs, 4);
    else if (br_eq_ci(k, "PAGE+") || br_eq_ci(k, "CH+")) handle_special_key(bs, 5);
    else if (br_eq_ci(k, "PAGE-") || br_eq_ci(k, "CH-")) handle_special_key(bs, 6);
    else if (!ev->repeat && br_eq_ci(k, "OK")) {
        if (bs->focused_node > 0) {
            activate_dom_target(bs, bs->focused_node, 0, 0);
            if (bs->edit_mode == EDIT_DOM_INPUT) bs->osk_open = 1;
        }
    } else if (!ev->repeat && br_eq_ci(k, "MENU")) {
        bs->edit_mode = EDIT_URL;
        bs->url_buf[0] = 0; bs->url_len = 0; bs->url_caret = 0;
        bs->osk_open = 1;
        bs->ui_dirty = 1;
    } else if (!ev->repeat && br_eq_ci(k, "INFO")) {
        handle_special_key(bs, 24);
    } else if (!ev->repeat && (br_eq_ci(k, "BACK") || br_eq_ci(k, "RECALL"))) {
        nav_back(bs);
    } else if (!ev->repeat && br_eq_ci(k, "EXIT")) {
        bs->quit_requested = 1;
    }
}

/* ---- Deterministic `-k <script>` Automation Runner ---- */

struct auto_script {
    const char *p;
    int wait_frames;
};

static void step_auto_script(struct browser_state *bs, struct auto_script *as)
{
    if (!as->p || !*as->p) return;
    if (as->wait_frames > 0) {
        as->wait_frames--;
        return;
    }

    struct dom_doc *doc = dom_arena();
    struct js_vm *vm = js_vm_arena();

    while (*as->p == ';' || *as->p == ' ') as->p++;
    if (!*as->p) return;

    char cmd[256];
    int cl = 0;
    while (*as->p && *as->p != ';' && cl + 1 < (int)sizeof(cmd)) cmd[cl++] = *as->p++;
    cmd[cl] = 0;
    if (*as->p == ';') as->p++;

    if ((cmd[0] == 'w' || cmd[0] == 'W') && cmd[1] >= '0' && cmd[1] <= '9') {
        int wf = 0;
        for (int i = 1; cmd[i] >= '0' && cmd[i] <= '9'; i++) wf = wf * 10 + (cmd[i] - '0');
        as->wait_frames = wf > 0 ? wf - 1 : 0;
        return;
    }
    if (br_starts_ci(cmd, "scroll:")) {
        int sy = 0;
        for (int i = 7; cmd[i] >= '0' && cmd[i] <= '9'; i++) sy = sy * 10 + (cmd[i] - '0');
        int vp_h = viewport_h(bs);
        bs->scroll_y = clamp_i(sy, 0, bs->doc_h > vp_h ? bs->doc_h - vp_h : 0);
        bs->ui_dirty = 1;
        return;
    }
    if (br_eq_ci(cmd, "pgdn")) { handle_special_key(bs, 6); return; }
    if (br_eq_ci(cmd, "pgup")) { handle_special_key(bs, 5); return; }
    if (br_eq_ci(cmd, "back")) { nav_back(bs); return; }
    if (br_eq_ci(cmd, "forward")) { nav_forward(bs); return; }
    if (br_eq_ci(cmd, "reader")) { handle_special_key(bs, 19); return; }
    if (br_eq_ci(cmd, "console")) { handle_special_key(bs, 24); return; }

    if (br_starts_ci(cmd, "click:")) {
        int cx = 0, cy = 0, i = 6;
        while (cmd[i] >= '0' && cmd[i] <= '9') { cx = cx * 10 + (cmd[i] - '0'); i++; }
        if (cmd[i] == ',') i++;
        while (cmd[i] >= '0' && cmd[i] <= '9') { cy = cy * 10 + (cmd[i] - '0'); i++; }
        bs->mx = cx; bs->my = cy;
        bs->prev_mbuttons = 0; bs->mbuttons = 1;
        process_mouse_state(bs);
        bs->mbuttons = 0;
        process_mouse_state(bs);
        return;
    }
    if (br_starts_ci(cmd, "sel:")) {
        int el = dom_query_selector(doc, 0, cmd + 4);
        if (el > 0) activate_dom_target(bs, el, doc->nodes[el].box_x, doc->nodes[el].box_y);
        return;
    }
    if (br_starts_ci(cmd, "type:")) {
        char *eq = cmd + 5;
        int brk = 0;
        while (*eq && (brk > 0 || *eq != '=')) {
            if (*eq == '[') brk++;
            else if (*eq == ']' && brk > 0) brk--;
            eq++;
        }
        if (*eq == '=') {
            *eq = 0;
            int el = dom_query_selector(doc, 0, cmd + 5);
            if (el > 0) {
                dom_set_input_value(doc, el, eq + 1);
                js_dispatch_event(vm, el, "input", 0, 0, 0, "", 0);
                js_dispatch_event(vm, el, "change", 0, 0, 0, "", 0);
                bs->ui_dirty = 1;
            }
        }
        return;
    }
    if (br_starts_ci(cmd, "submit:")) {
        int el = dom_query_selector(doc, 0, cmd + 7);
        if (el > 0) submit_dom_form(bs, el);
        return;
    }
    if (br_starts_ci(cmd, "js:")) {
        js_eval(vm, cmd + 3, (u32)br_len(cmd + 3), "script");
        bs->ui_dirty = 1;
        return;
    }
    if (br_starts_ci(cmd, "goto:")) {
        load_page(bs, cmd + 5, "GET", 0, 0, 1, 0);
        return;
    }
}

/* ---- Main Interactive Browser Loop ---- */

static void br_usb_event(void)
{
}

static void ensure_browser_init(struct browser_state *bs)
{
    if (bs->magic == BR_MAGIC && bs->initialized) return;
    u8 *p = (u8 *)bs;
    for (u32 i = 0; i < sizeof(*bs); i++) p[i] = 0;
    bs->magic = BR_MAGIC;
    bs->initialized = 1;
    bs->js_enabled = 1;
    bs->img_enabled = 1;
    bs->check_cert = 1;
    bs->mx = SCREEN_W / 2;
    bs->my = SCREEN_H / 2;
    web_fetch_init();
    init_default_bookmarks(bs);
}

int browser_open(const char *url_or_path, u32 max_frames, const char *script)
{
    struct browser_state *bs = br_state();
    ensure_browser_init(bs);
    /* (each run: web_fetch's state starts empty after a restart or a netload, the browser's may not) */
    web_fetch_set_cache((void *)KSEG0(BROWSER_STATE_PHYS + BROWSER_CACHE_OFFSET), BROWSER_CACHE_SIZE);

    bs->quit_requested = 0;
    bs->esc_state = 0;
    bs->mwheel = 0;
    bs->click_latched = 0;
    bs->mouse_event = 0;
    bs->hov_tb_btn = -1;
    bs->top_dirty = 0;
    bs->status_dirty = 0;
    bs->scroll_dirty = 0;
    bs->last_scroll_ms = 0;
    bs->last_eth_ms = now_ms();
    bs->drag_scroll = 0;
    bs->pan_scroll = 0;
    bs->shown = 1;

    css_set_paint_poll(browser_usb_pump);
    if (mouse_active())
        mouse_set_report_mode(1);
    gfx_target(0);
    gfx_view(0);
    if (mouse_active()) gfx_cursor(bs->mx, bs->my, 1);

    const char *start_u = (url_or_path && url_or_path[0]) ? url_or_path : "about:home";
    load_page(bs, start_u, "GET", 0, 0, 1, 0);

    struct auto_script auto_s;
    auto_s.p = script ? script : "";
    auto_s.wait_frames = 0;

    struct js_vm *vm = js_vm_arena();
    u32 frames_done = 0;
    u64 last_tick_ms = now_ms(), last_hub_ms = last_tick_ms;

    while (!bs->quit_requested) {
        /* 1. Ultra-fast < 6 us USB + Network poll pass; keep Endpoint B 100% mouse-owned while moving! */
        usb_int_poll();
        if (kbd_poll() && kbd_lost() && usb_connected())
            (void)usb_set_up_again(kbd_device());
        if (!eth_inside())
            (void)eth_poll();
        (void)mouse_poll();

        int c;
        for (int ug = 0; ug < 64 && (c = uart_getc()) >= 0; ug++) {
            handle_char_input(bs, c);
            if (bs->quit_requested) break;
        }
        for (int kg = 0; kg < 64 && (c = kbd_getc()) >= 0; kg++) {
            handle_char_input(bs, c);
            if (bs->quit_requested) break;
        }
        if (bs->quit_requested) break;

        /* Only run hit-testing / scroll / click handling when an actual mouse packet arrived! */
        if (bs->mouse_event) {
            bs->mouse_event = 0;
            process_mouse_state(bs);
            if (bs->quit_requested) break;
        }

        u64 now = now_ms();
        int scroll_due = bs->scroll_dirty && (now - bs->last_scroll_ms >= 28);
        int tick_due = (max_frames > 0) || (auto_s.p && *auto_s.p) || (now - last_tick_ms >= 16);
        if (!tick_due && !scroll_due && !bs->ui_dirty && !bs->top_dirty && !bs->pending_nav &&
            dom_arena()->dirty_gen == bs->last_dom_gen) {
            gfx_cursor_refresh();
            continue;
        }
        last_tick_ms = now;

        if (now - last_hub_ms >= 250 && !mouse_moving_on_b() && !usb_in_pending()) {
            last_hub_ms = now;
            if (usb_connected()) (void)usb_hub_poll(br_usb_event);
        }

        struct ir_event irev;
        while (ir_poll(&irev)) {
            handle_ir_event(bs, &irev);
            if (bs->quit_requested) break;
        }
        if (bs->quit_requested) break;

        /* 2. Run Automated Test Script step if provided */
        if (auto_s.p && *auto_s.p) {
            step_auto_script(bs, &auto_s);
        }

        /* 3. Service JS Timers / requestAnimationFrame & JS scroll/nav requests */
        if (bs->js_enabled) {
            if (js_tick_timers(vm, (u32)now) > 0) bs->ui_dirty = 1;
            int rx = 0, ry = 0;
            if (js_vm_consume_scroll_req(vm, &rx, &ry)) {
                int vp_h = viewport_h(bs);
                bs->scroll_y = clamp_i(ry, 0, bs->doc_h > vp_h ? bs->doc_h - vp_h : 0);
                js_vm_set_viewport(vm, viewport_w(), vp_h, bs->scroll_x, bs->scroll_y);
                bs->scroll_dirty = 1;
            }
        }

        if (bs->quit_requested) break;
        if (bs->abort_action) {
            int act = bs->abort_action;
            bs->abort_action = 0;
            if (act == 1) nav_back(bs);
            else if (act == 2) nav_forward(bs);
            else if (act == 4) {
                bs->edit_mode = EDIT_URL;
                br_copy(bs->url_buf, bs->cur_url, sizeof(bs->url_buf));
                bs->url_len = br_len(bs->url_buf);
                bs->url_caret = bs->url_len;
                bs->ui_dirty = 1;
            }
        }
        if (bs->pending_nav) {
            char next_u[WEB_URL_MAX];
            br_copy(next_u, bs->pending_nav_url, sizeof(next_u));
            bs->pending_nav = 0;
            load_page(bs, next_u, "GET", 0, 0, 1, 0);
        }
        if (bs->reload_page && !bs->pending_nav) {
            char again_u[WEB_URL_MAX];
            br_copy(again_u, bs->cur_url, sizeof(again_u));
            bs->reload_page = 0;
            char msg[sizeof(bs->status_msg)];
            br_copy(msg, bs->status_msg, sizeof(msg));
            load_page(bs, again_u, "GET", 0, 0, 0, bs->scroll_y);
            br_copy(bs->status_msg, msg, sizeof(bs->status_msg));     /* (what the video did, still said) */
            bs->status_dirty = 1;
        }
        if (bs->quit_requested) break;

        /* 4. Render when dirty (sub-ms USB mouse pumping inside paint + 16-row strip blits) */
        if (bs->ui_dirty || dom_arena()->dirty_gen != bs->last_dom_gen) {
            css_set_paint_poll(browser_usb_pump);
            render_browser_ui(bs);
            if (mouse_active()) sync_hover_cursor(bs);
        } else if (bs->scroll_dirty && (max_frames > 0 || now_ms() - bs->last_scroll_ms >= 28)) {
            css_set_paint_poll(browser_usb_pump);
            render_viewport_scroll(bs);
            if (mouse_active()) sync_hover_cursor(bs);
        } else {
            if (bs->top_dirty) {
                u16 *bb = css_backbuf();
                struct render_surface sf;
                surf_init(&sf, bb, SCREEN_W, SCREEN_H);
                paint_top_chrome_buf(bs, &sf);
                present_rows_to_tv(bb, 0, TOP_BAR_H);
                bs->top_dirty = 0;
            }
            if (bs->status_dirty && now_ms() - bs->last_move_ms >= 80) {
                u16 *bb = css_backbuf();
                struct render_surface sf;
                surf_init(&sf, bb, SCREEN_W, SCREEN_H);
                paint_status_bar_buf(bs, &sf);
                present_rows_to_tv(bb, SCREEN_H - STATUS_BAR_H, STATUS_BAR_H);
                bs->status_dirty = 0;
            }
            gfx_cursor_refresh();
        }

        if (max_frames > 0 || (auto_s.p && *auto_s.p)) {
            frames_done++;
            if (max_frames > 0 && frames_done >= max_frames) break;
            while (now_ms() - now < 16) {
                usb_int_poll();
                if (!eth_inside()) (void)eth_poll();
                (void)mouse_poll();
                delay_ms(1);
            }
        }
    }

    extern void web_fetch_set_decode_poll(int (*poll_fn)(void));
    extern void dom_set_poll(void (*fn)(void));
    css_set_paint_poll(0);
    dom_set_poll(0);
    web_fetch_set_decode_poll(0);
    gfx_cursor_hand(0);
    if (mouse_active())
        mouse_set_report_mode(0);
    web_fetch_close_idle();
    web_fetch_set_poll(0);
    tls_set_poll(0);
    image_poll = 0;
    bs->cancel_load = 0;
    bs->shown = 0;
    return 0;
}

/* ---- CLI Command Entry (`browser` / `www`) ---- */

static int parse_u32_simple(const char *s, u32 *out)
{
    if (!s || !*s) return 0;
    u32 v = 0;
    for (int i = 0; s[i]; i++) {
        if (s[i] < '0' || s[i] > '9') return 0;
        v = v * 10u + (u32)(s[i] - '0');
    }
    *out = v;
    return 1;
}

void cmd_browser(int argc, char **argv)
{
    struct browser_state *bs = br_state();
    ensure_browser_init(bs);

    /* each run starts from the defaults: its options are for it alone (a '--no-js' once had kept JavaScript
       off in every later 'browser' until a '--js') */
    bs->reader_mode = 0;
    bs->console_open = 0;
    bs->js_enabled = 1;
    bs->img_enabled = 1;
    bs->check_cert = 1;
    bs->auto_reader_host[0] = 0;
    bs->no_auto_reader = 0;
    bs->timing = 0;
    bs->reload_page = 0;
    bs->osk_open = 0;

    u32 frames = 0;
    int stay_on_tv = 0;
    const char *script = "";
    const char *url = 0;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (br_eq_ci(a, "--help") || br_eq_ci(a, "-h")) {
            uprintf("usage: %s [options] [url | path | search]\n"
                    "  -f <frames>          run for N frames then return to prompt\n"
                    "  -s                   keep rendered browser picture on TV after exit\n"
                    "  -k <script>          automated actions (w10;sel:#btn;type:#q=hello;submit:#q;scroll:300)\n"
                    "  --proxy <host:port>  set HTTPS gateway (or '--proxy off' / '--proxy always:<host:port>')\n"
                    "  --insecure           skip TLS X.509 certificate verification\n"
                    "  --verify             enable TLS X.509 certificate verification (default)\n"
                    "  --no-js / --js       disable or enable JavaScript execution\n"
                    "  --no-img / --img     disable or enable inline image loading\n"
                    "  --reader             open in clean Reader Mode\n"
                    "  --console            open with JavaScript DevTools Console visible\n"
                    "  --invidious <host>   the Invidious server YouTube links go to (now %s)\n"
                    "  --timing             each page load's stages and their times on the console\n"
                    "Built-in pages: about:home, about:demo, about:bookmarks, about:help\n", argv[0],
                    web_video_site());
            return;
        }
        if (br_eq_ci(a, "-s")) { stay_on_tv = 1; continue; }
        if (br_eq_ci(a, "--insecure")) { bs->check_cert = 0; continue; }
        if (br_eq_ci(a, "--verify"))   { bs->check_cert = 1; continue; }
        if (br_eq_ci(a, "--no-js"))    { bs->js_enabled = 0; continue; }
        if (br_eq_ci(a, "--js"))       { bs->js_enabled = 1; continue; }
        if (br_eq_ci(a, "--no-img"))   { bs->img_enabled = 0; continue; }
        if (br_eq_ci(a, "--img"))      { bs->img_enabled = 1; continue; }
        if (br_eq_ci(a, "--reader"))   { bs->reader_mode = 1; continue; }
        if (br_eq_ci(a, "--console"))  { bs->console_open = 1; continue; }
        if (br_eq_ci(a, "--timing"))   { bs->timing = 1; continue; }
        if (br_eq_ci(a, "--invidious") && i + 1 < argc) {
            web_video_site_set(argv[++i]);
            uprintf("[browser] YouTube links go to %s\n", web_video_site());
            continue;
        }
        if (br_eq_ci(a, "-f") && i + 1 < argc) {
            if (!parse_u32_simple(argv[++i], &frames)) {
                uprintf("browser: invalid -f frame count\n");
                return;
            }
            continue;
        }
        if (br_eq_ci(a, "-k") && i + 1 < argc) {
            script = argv[++i];
            if (script[0] == '@') {
                u32 fsz = 0;
                int got = disk_read_head(script + 1, (u8 *)bs->script_file_buf, sizeof(bs->script_file_buf) - 1, &fsz);
                if (got >= 0) {
                    bs->script_file_buf[got] = 0;
                    script = bs->script_file_buf;
                }
            }
            continue;
        }
        if (br_eq_ci(a, "--proxy") && i + 1 < argc) {
            const char *pv = argv[++i];
            if (br_eq_ci(pv, "off") || br_eq_ci(pv, "none")) {
                web_fetch_set_proxy("", 0, WEB_PROXY_OFF);
                uprintf("[browser] HTTPS gateway disabled (direct BearSSL TLS 1.2)\n");
            } else {
                int mode = WEB_PROXY_AUTO;
                if (br_starts_ci(pv, "always:")) { mode = WEB_PROXY_ALWAYS; pv += 7; }
                char ph[64];
                int k = 0;
                while (pv[k] && pv[k] != ':' && k < 63) { ph[k] = pv[k]; k++; }
                ph[k] = 0;
                u32 port = 8088;
                if (pv[k] == ':') parse_u32_simple(pv + k + 1, &port);
                web_fetch_set_proxy(ph, (u16)port, mode);
                uprintf("[browser] HTTPS gateway set to %s:%u (%s)\n",
                        ph, port, mode == WEB_PROXY_ALWAYS ? "always" : "auto-fallback");
            }
            continue;
        }
        if (!url) url = a;
    }

    browser_open(url ? url : (bs->cur_url[0] ? bs->cur_url : "about:home"), frames, script);
    if (!stay_on_tv)
        gfx_view(1);
}
